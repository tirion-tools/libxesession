#include "xesession/xesession.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace xesession {

namespace {

// "<spid>_<login_time as yyyymmddhhmissmmm>". The same expression names a
// session and recognises its live owner in the orphan sweep.
std::string owner_key_sql(const char* session_id, const char* login_time) {
    return std::string("CONCAT(") + session_id +
           ", N'_', REPLACE(REPLACE(REPLACE(REPLACE(CONVERT(nvarchar(23), " +
           login_time + ", 121), N'-', N''), N' ', N''), N':', N''), N'.', N''))";
}

// The one SQL string-literal quoter: N'...' with embedded quotes doubled.
// Every value spliced into DDL, predicates or queries goes through it.
std::string sql_literal(const std::string& s) {
    std::string out = "N'";
    for (char c : s) {
        if (c == '\'') out += "''"; else out.push_back(c);
    }
    return out + "'";
}

// LIKE treats '_', '%' and '[' as wildcards; bracket them to match literally.
std::string like_escape(const std::string& s) {
    std::string escaped;
    for (char c : s) {
        if (c == '_' || c == '%' || c == '[') { escaped += '['; escaped += c; escaped += ']'; }
        else escaped.push_back(c);
    }
    return escaped;
}

std::string like_literal(const std::string& s) { return sql_literal(like_escape(s)); }

using Field = ServerFilter::Field;
using Op = ServerFilter::Op;

// SqlStatement has no object_name; ThreadProfile has no text, database or statement columns.
enum class EventKind : std::uint8_t {
    Rpc, Batch, Statement, SqlStatement, Login, Showplan, Wait, ThreadProfile
};

// Whether `kind` carries the field `field` filters (see ServerFilter).
bool filter_applies(Field field, EventKind kind) {
    const bool completion = kind == EventKind::Rpc || kind == EventKind::Batch ||
                            kind == EventKind::Statement || kind == EventKind::SqlStatement;
    switch (field) {
    case Field::Login: case Field::Host: case Field::App:
        return true;
    case Field::Database:
        return kind != EventKind::ThreadProfile;
    case Field::Text:
        return kind != EventKind::Login && kind != EventKind::ThreadProfile;
    case Field::Object:
        return kind == EventKind::Rpc || kind == EventKind::Statement || kind == EventKind::Showplan;
    case Field::Duration: case Field::Cpu:
        return completion || kind == EventKind::Showplan;
    case Field::Reads: case Field::Writes: case Field::Rows:
        return completion;
    }
    return false;
}

bool text_field(Field field) { return field <= Field::Object; }
bool text_op(Op op) { return op <= Op::NotIn; }

// The predicate of a valid filter (server_filter_error is empty).
std::string filter_predicate(const ServerFilter& f) {
    static constexpr const char* kSource[] = {
        "sqlserver.username", "sqlserver.client_hostname", "sqlserver.client_app_name",
        "sqlserver.database_name", "sqlserver.sql_text", "object_name",
        "duration", "cpu_time", "logical_reads", "writes", "row_count",
    };
    const std::string source = kSource[static_cast<std::size_t>(f.field)];
    if (!text_op(f.op)) {
        const std::string n = std::to_string(f.number);
        switch (f.op) {
        case Op::Lt: return source + " < " + n;
        case Op::Le: return source + " <= " + n;
        case Op::Gt: return source + " > " + n;
        case Op::Ge: return source + " >= " + n;
        case Op::Eq: return source + " = " + n;
        case Op::Ne: return source + " <> " + n;
        default:
            return "(" + source + " >= " + n + " AND " + source + " <= " +
                   std::to_string(f.number_b) + ")";
        }
    }
    const auto like = [&](const std::string& pattern) {
        return "sqlserver.like_i_sql_unicode_string(" + source + ", " + sql_literal(pattern) + ")";
    };
    const std::string& v = f.values.front();
    switch (f.op) {
    case Op::Equals: return like(like_escape(v));
    case Op::NotEquals: return "NOT (" + like(like_escape(v)) + ")";
    case Op::Contains: return like("%" + like_escape(v) + "%");
    case Op::NotContains: return "NOT (" + like("%" + like_escape(v) + "%") + ")";
    case Op::StartsWith: return like(like_escape(v) + "%");
    case Op::EndsWith: return like("%" + like_escape(v));
    default: {
        std::string any;
        for (const auto& value : f.values) {
            if (!any.empty()) any += " OR ";
            any += like(like_escape(value));
        }
        return (f.op == Op::NotIn ? "NOT (" : "(") + any + ")";
    }
    }
}

void check_filters(const std::vector<ServerFilter>& filters) {
    for (const auto& f : filters) {
        const std::string error = server_filter_error(f);
        if (!error.empty()) throw std::invalid_argument("Server filter: " + error);
    }
}

// Session names are bracket-quoted in DDL and compared as literals.
bool valid_prefix(const std::string& prefix) {
    if (prefix.empty() || prefix.size() > 64) return false;
    return std::all_of(prefix.begin(), prefix.end(), [](unsigned char c) {
        return std::isalnum(c) || c == '_';
    });
}

// The bytes of a varbinary cell, which IConn delivers as "0x" + hex digits.
std::string binary_cell(const std::string& cell) {
    if (cell.size() < 2 || cell[0] != '0' || (cell[1] != 'x' && cell[1] != 'X') || cell.size() % 2 != 0)
        throw std::runtime_error("unexpected binary event data");
    const auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        throw std::runtime_error("unexpected binary event data");
    };
    std::string out;
    out.reserve((cell.size() - 2) / 2);
    for (size_t i = 2; i < cell.size(); i += 2)
        out.push_back(static_cast<char>(nibble(cell[i]) << 4 | nibble(cell[i + 1])));
    return out;
}

// UTF-8 of UTF-16LE text (nvarchar bytes); unpaired surrogates become U+FFFD.
std::string utf8_from_utf16le(std::string_view bytes) {
    std::string out;
    out.reserve(bytes.size() / 2);
    const auto unit = [&](size_t i) {
        return static_cast<uint32_t>(static_cast<unsigned char>(bytes[i])) |
               static_cast<uint32_t>(static_cast<unsigned char>(bytes[i + 1])) << 8;
    };
    for (size_t i = 0; i + 1 < bytes.size(); i += 2) {
        uint32_t c = unit(i);
        if (c >= 0xD800 && c <= 0xDBFF && i + 3 < bytes.size() && unit(i + 2) >= 0xDC00 &&
            unit(i + 2) <= 0xDFFF) {
            c = 0x10000 + ((c - 0xD800) << 10) + (unit(i + 2) - 0xDC00);
            i += 2;
        } else if (c >= 0xD800 && c <= 0xDFFF) {
            c = 0xFFFD;
        }
        if (c < 0x80) {
            out.push_back(static_cast<char>(c));
        } else if (c < 0x800) {
            out.push_back(static_cast<char>(0xC0 | c >> 6));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else if (c < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | c >> 12));
            out.push_back(static_cast<char>(0x80 | (c >> 6 & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | c >> 18));
            out.push_back(static_cast<char>(0x80 | (c >> 12 & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c >> 6 & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        }
    }
    return out;
}

// A file_offset as SQL Server reports it; spliced into queries, so digits only.
bool is_offset(const std::string& value) {
    return !value.empty() && value.size() < 20 &&
           value.find_first_not_of("0123456789") == std::string::npos;
}

// Unix milliseconds of an XE timestamp ("2026-10-04T03:12:45.1234567Z" or
// with fewer fraction digits), or -1.
int64_t unix_ms(const std::string& t) {
    const auto digits = [&](size_t at, size_t n, int& out) {
        if (at + n > t.size()) return false;
        out = 0;
        for (size_t i = at; i < at + n; ++i) {
            if (t[i] < '0' || t[i] > '9') return false;
            out = out * 10 + (t[i] - '0');
        }
        return true;
    };
    int y, mo, d, h, mi, s;
    if (!digits(0, 4, y) || t.size() < 19 || t[4] != '-' || !digits(5, 2, mo) || t[7] != '-' ||
        !digits(8, 2, d) || t[10] != 'T' || !digits(11, 2, h) || t[13] != ':' ||
        !digits(14, 2, mi) || t[16] != ':' || !digits(17, 2, s))
        return -1;
    int ms = 0;
    if (t.size() > 20 && t[19] == '.') {
        int scale = 100;
        for (size_t i = 20; i < t.size() && t[i] >= '0' && t[i] <= '9'; ++i, scale /= 10)
            ms += (t[i] - '0') * scale;
    }
    // Days from 1970-01-01 (Howard Hinnant's days_from_civil).
    const int yy = y - (mo <= 2);
    const int era = (yy >= 0 ? yy : yy - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(yy - era * 400);
    const unsigned doy = (153 * static_cast<unsigned>(mo + (mo > 2 ? -3 : 9)) + 2) / 5 +
                         static_cast<unsigned>(d) - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const int64_t days = static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(doe) - 719468;
    return ((days * 24 + h) * 60 + mi) * 60000 + s * 1000 + ms;
}

int64_t local_unix_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

}  // namespace

std::string event_file_base(const std::string& prefix, const std::string& login, int slot) {
    // Logins compare case-insensitively on SQL Server's usual collations.
    std::string lowered;
    lowered.reserve(login.size());
    for (const unsigned char c : login)
        lowered += static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    std::string token;
    for (const unsigned char c : lowered) {
        if (token.size() == 32) break;
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) token += static_cast<char>(c);
        else if (!token.empty() && token.back() != '_') token += '_';
    }
    while (!token.empty() && token.back() == '_') token.pop_back();
    if (token.empty()) token = "login";
    // FNV-1a keeps logins that reduce to the same token apart.
    std::uint32_t hash = 2166136261u;
    for (const unsigned char c : lowered) { hash ^= c; hash *= 16777619u; }
    char hex[9];
    std::snprintf(hex, sizeof hex, "%08x", static_cast<unsigned>(hash));
    return prefix + token + "_" + hex + "_s" + std::to_string(slot);
}

std::string orphan_sweep_sql(const std::string& prefix) {
    if (!valid_prefix(prefix)) throw std::invalid_argument("invalid XE session owner prefix");
    std::ostringstream s;
    s << "IF HAS_PERMS_BY_NAME(NULL, NULL, N'VIEW SERVER STATE') = 1\n"
         "BEGIN\n"
         "    DECLARE @prefix nvarchar(128) = " << sql_literal(prefix) << ";\n"
         "    DECLARE @orphans TABLE (name sysname PRIMARY KEY);\n"
         "    INSERT @orphans (name)\n"
         "    SELECT s.name FROM sys.server_event_sessions AS s\n"
         "    WHERE s.name LIKE " << like_literal(prefix)
      << " + N'[0-9]%[_]' + REPLICATE(N'[0-9]', 17)\n"
         "      AND SUBSTRING(s.name, LEN(@prefix) + 1, 128) NOT LIKE N'%[^0-9_]%'\n"
         "      AND NOT EXISTS (SELECT 1 FROM sys.dm_exec_sessions AS x\n"
         "                      WHERE s.name = @prefix + "
      << owner_key_sql("x.session_id", "x.login_time") << ");\n"
         "    DECLARE @name sysname, @sql nvarchar(max);\n"
         "    DECLARE orphan_cursor CURSOR LOCAL FAST_FORWARD FOR SELECT name FROM @orphans;\n"
         "    OPEN orphan_cursor;\n"
         "    FETCH NEXT FROM orphan_cursor INTO @name;\n"
         "    WHILE @@FETCH_STATUS = 0\n"
         "    BEGIN\n"
         "        SET @sql = N'DROP EVENT SESSION ' + QUOTENAME(@name) + N' ON SERVER';\n"
         "        BEGIN TRY EXEC sys.sp_executesql @sql; END TRY BEGIN CATCH END CATCH;\n"
         "        FETCH NEXT FROM orphan_cursor INTO @name;\n"
         "    END\n"
         "    CLOSE orphan_cursor;\n"
         "    DEALLOCATE orphan_cursor;\n"
         "END";
    return s.str();
}

namespace {

// XML entity decode. XEvents uses the 5 standard entities; showplan
// XML payloads also carry numeric character references (&#nnn;,
// &#xHH;) that libshowplan rejects if left raw.
std::string xml_unescape(std::string_view in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size();) {
        if (in[i] != '&') { out.push_back(in[i++]); continue; }
        size_t semi = in.find(';', i + 1);
        if (semi == std::string_view::npos || semi - i > 10) {
            out.push_back(in[i++]);
            continue;
        }
        std::string_view e = in.substr(i + 1, semi - i - 1);
        if      (e == "lt")   out.push_back('<');
        else if (e == "gt")   out.push_back('>');
        else if (e == "amp")  out.push_back('&');
        else if (e == "apos") out.push_back('\'');
        else if (e == "quot") out.push_back('"');
        else if (!e.empty() && e[0] == '#') {
            // Numeric character reference. Emit as UTF-8.
            unsigned long cp = 0;
            if (e.size() > 1 && (e[1] == 'x' || e[1] == 'X')) {
                cp = std::strtoul(std::string(e.substr(2)).c_str(),
                                   nullptr, 16);
            } else {
                cp = std::strtoul(std::string(e.substr(1)).c_str(),
                                   nullptr, 10);
            }
            if (cp < 0x80) {
                out.push_back(static_cast<char>(cp));
            } else if (cp < 0x800) {
                out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            } else if (cp < 0x10000) {
                out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            } else {
                out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
        } else {
            out.push_back(in[i++]);
            continue;
        }
        i = semi + 1;
    }
    return out;
}

// Lightweight scanner. Event XML is well-formed and simple enough that a
// real parser isn't worth pulling in.

std::string read_attr(std::string_view tag, std::string_view name) {
    std::string needle = std::string(name) + "=\"";
    size_t p = tag.find(needle);
    if (p == std::string_view::npos) return {};
    p += needle.size();
    size_t end = tag.find('"', p);
    if (end == std::string_view::npos) return {};
    return std::string(tag.substr(p, end - p));
}

int64_t read_int64(std::string_view s) {
    return std::strtoll(std::string(s).c_str(), nullptr, 10);
}

// Find the body between <value>...</value> immediately following pos.
// Three encodings: a CDATA section (returned as is), nested markup for
// xml-typed fields such as showplan_xml (returned as is: its entities
// belong to the nested document), or escaped text (entity-decoded).
std::string read_value_after(std::string_view xml, size_t pos,
                             bool& had_cdata) {
    had_cdata = false;
    size_t v = xml.find("<value", pos);
    if (v == std::string_view::npos) return {};
    size_t open_end = xml.find('>', v);
    if (open_end == std::string_view::npos) return {};
    if (open_end > 0 && xml[open_end - 1] == '/') return {};  // empty
    size_t body_start = open_end + 1;
    size_t close = xml.find("</value>", body_start);
    if (close == std::string_view::npos) return {};
    std::string_view body = xml.substr(body_start, close - body_start);

    // CDATA: <value><![CDATA[ ... ]]></value>
    constexpr std::string_view cdata_open = "<![CDATA[";
    constexpr std::string_view cdata_close = "]]>";
    if (body.size() >= cdata_open.size() &&
        body.substr(0, cdata_open.size()) == cdata_open) {
        size_t end = body.find(cdata_close);
        if (end != std::string_view::npos) {
            had_cdata = true;
            return std::string(body.substr(cdata_open.size(),
                                           end - cdata_open.size()));
        }
    }
    // Nested markup: the server's own serialization of an xml-typed field.
    if (!body.empty() && body.front() == '<') return std::string(body);
    return xml_unescape(body);
}

uint64_t read_uint64(std::string_view s) {
    return std::strtoull(std::string(s).c_str(), nullptr, 10);
}

bool apply_operator_field(OperatorProfile& op, const std::string& field_name,
                          std::string& value) {
    if      (field_name == "node_id")               op.node_id = static_cast<uint32_t>(read_uint64(value));
    else if (field_name == "thread_id")             op.thread_id = static_cast<uint32_t>(read_uint64(value));
    else if (field_name == "actual_rows")           op.actual_rows = read_uint64(value);
    else if (field_name == "estimated_rows")        op.estimated_rows = read_uint64(value);
    else if (field_name == "cpu_time_us")           op.cpu_us = read_uint64(value);
    else if (field_name == "total_time_us")         op.elapsed_us = read_uint64(value);
    else if (field_name == "actual_logical_reads")  op.logical_reads = read_uint64(value);
    else if (field_name == "actual_physical_reads") op.physical_reads = read_uint64(value);
    else if (field_name == "actual_ra_reads")       op.read_aheads = read_uint64(value);
    else if (field_name == "actual_writes")         op.writes = read_uint64(value);
    else if (field_name == "actual_rebinds")        op.rebinds = read_uint64(value);
    else if (field_name == "actual_rewinds")        op.rewinds = read_uint64(value);
    else if (field_name == "actual_batches")        op.batches = read_uint64(value);
    else if (field_name == "actual_execution_mode") op.execution_mode = std::move(value);
    else return false;
    return true;
}

// ── Event field dispatch ────────────────────────────────────────────────────
void apply_field(XeEvent& ev,
                 const std::string& field_name,
                 std::string value,
                 bool /*was_cdata*/) {
    if (ev.op && apply_operator_field(*ev.op, field_name, value)) return;
    if      (field_name == "cpu_time")        ev.cpu_us         = read_int64(value);
    else if (field_name == "duration")        ev.duration_us    = read_int64(value);
    else if (field_name == "logical_reads")   ev.logical_reads  = read_int64(value);
    else if (field_name == "physical_reads")  ev.physical_reads = read_int64(value);
    else if (field_name == "writes")          ev.writes         = read_int64(value);
    else if (field_name == "row_count")       ev.row_count      = read_int64(value);
    else if (field_name == "last_row_count")  ev.last_row_count = read_int64(value);
    else if (field_name == "spills")          ev.spills         = read_int64(value);
    else if (field_name == "plan_handle")     ev.plan_handle    = std::move(value);
    else if (field_name == "statement")       ev.statement      = std::move(value);
    else if (field_name == "sql_text")        ev.sql_text       = std::move(value);
    else if (field_name == "database_name")   ev.database_name  = std::move(value);
    else if (field_name == "database_id")     ev.database_id    = read_int64(value);
    else if (field_name == "showplan_xml")    ev.showplan_xml   = std::move(value);
    else if (field_name == "wait_type")       ev.wait_type      = std::move(value);
    else if (field_name == "signal_duration") ev.signal_duration_us = read_int64(value);
    else if (field_name == "opcode")          ev.opcode         = std::move(value);
    else if (field_name == "object_id")       ev.object_id      = read_int64(value);
    else if (field_name == "object_name")     ev.object_name    = std::move(value);
    else if (field_name == "object_type")     ev.object_type    = static_cast<int32_t>(read_int64(value));
    else if (field_name == "nest_level")      ev.nest_level     = static_cast<int32_t>(read_int64(value));
    else if (field_name == "line_number")     ev.line_number    = static_cast<int32_t>(read_int64(value));
    else if (field_name == "offset")          ev.offset_bytes   = read_int64(value);
    else if (field_name == "offset_end")      ev.offset_end_bytes = read_int64(value);
    else if (field_name == "username")        ev.username        = std::move(value);
    else if (field_name == "client_hostname") ev.client_hostname = std::move(value);
    else if (field_name == "client_app_name") ev.client_app_name = std::move(value);
    else if (field_name == "session_id")      ev.session_id      = read_int64(value);
    else if (field_name == "request_id")      ev.request_id      = read_int64(value);
    else if (field_name == "event_sequence")  ev.event_sequence  = read_int64(value);
}

}  // namespace

// Each capture keeps at most this much in SQL Server's log folder: files of
// kFileMb, the oldest dropped by SQL Server beyond kFiles.
constexpr int kFileMb = 32;
constexpr int kFiles = 4;

// <EventFileTarget ...><File name="C:\...\name_0_<ticks>.xel"/> names the
// file being written; the directory is SQL Server's log folder.
static std::string event_file_path(const std::string& target_data) {
    const std::string_view marker = "<File name=\"";
    const size_t start = target_data.find(marker);
    if (start == std::string::npos) return {};
    const size_t end = target_data.find('"', start + marker.size());
    if (end == std::string::npos) return {};
    return xml_unescape(std::string_view(target_data).substr(start + marker.size(),
                                                             end - start - marker.size()));
}

std::vector<XeEvent> parse_event_xml(const std::string& xml) {
    std::vector<XeEvent> out;
    size_t pos = 0;
    while (true) {
        size_t start = xml.find("<event ", pos);
        if (start == std::string::npos) break;
        size_t open_end = xml.find('>', start);
        if (open_end == std::string::npos) break;
        std::string_view open_tag(xml.data() + start, open_end - start + 1);
        size_t event_end = xml.find("</event>", open_end + 1);
        if (event_end == std::string::npos) break;

        XeEvent ev;
        ev.name      = read_attr(open_tag, "name");
        ev.timestamp = read_attr(open_tag, "timestamp");
        if (ev.name == "query_thread_profile") ev.op.emplace();

        // Scan field blocks (data + action) inside this event.
        size_t scan = open_end + 1;
        while (scan < event_end) {
            size_t d = xml.find("<data ", scan);
            size_t a = xml.find("<action ", scan);
            size_t which = std::min(d == std::string::npos
                                        ? event_end : d,
                                    a == std::string::npos
                                        ? event_end : a);
            if (which >= event_end) break;
            size_t tag_end = xml.find('>', which);
            if (tag_end == std::string::npos || tag_end >= event_end) break;
            std::string_view tag(xml.data() + which, tag_end - which + 1);
            std::string fname = read_attr(tag, "name");

            // Find this field's </data> or </action> bound so the value
            // scan can't leak into the next field.
            constexpr std::string_view dclose = "</data>";
            constexpr std::string_view aclose = "</action>";
            std::string_view close_needle = (which == d) ? dclose : aclose;
            size_t field_end = xml.find(close_needle, tag_end + 1);
            if (field_end == std::string::npos || field_end > event_end) {
                scan = event_end;
                break;
            }
            bool had_cdata = false;
            const std::string_view field(xml.data() + tag_end + 1, field_end - tag_end - 1);
            std::string value = read_value_after(field, 0, had_cdata);
            // Enum columns carry a map key and its display text: these keep
            // the text, object_type keeps both.
            const bool shows_text = fname == "wait_type" || fname == "opcode" || fname == "actual_execution_mode";
            if (shows_text || fname == "object_type") {
                const auto begin = field.find("<text>");
                const auto end = field.find("</text>", begin == std::string_view::npos ? 0 : begin + 6);
                if (begin != std::string_view::npos && end != std::string_view::npos) {
                    auto text = field.substr(begin + 6, end - begin - 6);
                    std::string label = text.size() >= 12 && text.substr(0, 9) == "<![CDATA[" &&
                                                text.substr(text.size() - 3) == "]]>"
                                            ? std::string(text.substr(9, text.size() - 12))
                                            : xml_unescape(text);
                    if (shows_text) value = std::move(label);
                    else ev.object_type_name = std::move(label);
                }
            }
            if (!fname.empty()) {
                apply_field(ev, fname, std::move(value), had_cdata);
            }
            scan = field_end + close_needle.size();
        }
        // sqlos.wait_info differs from completion events: server durations
        // are milliseconds. XeEvent consistently exposes microseconds.
        if (ev.name == "wait_info") {
            ev.duration_us *= 1000;
            ev.signal_duration_us *= 1000;
        }
        out.push_back(std::move(ev));
        pos = event_end + std::string_view("</event>").size();
    }
    return out;
}

// ── XeSession ──────────────────────────────────────────────────────────────
XeSession::XeSession(IConn& conn, XeSessionOptions opts)
    : conn_(conn), opts_(std::move(opts)) {}

XeSession::~XeSession() {
    try { stop(); } catch (...) {}
}

std::vector<std::pair<std::string, std::string>> XeSession::event_clauses() const {
    std::vector<std::pair<std::string, std::string>> clauses;
    // sqlserver.object_name is NOT a valid global XEvent action.
    // The events that carry object_name (sp_statement_completed,
    // query_post_execution_showplan) expose it as a native column;
    // the sink reads it off the event payload directly.
    const std::string identity_actions =
        "sqlserver.session_id, sqlserver.request_id, package0.event_sequence";
    const std::string context_actions =
        "sqlserver.database_name, sqlserver.client_app_name, "
        "sqlserver.username, sqlserver.client_hostname, " + identity_actions;
    const std::string completion_actions = "sqlserver.sql_text, " + context_actions;

    // Target session first (SQL Server tests cheapest, most selective first), then exclude the
    // capture's own connection. Filter values are quoted so user input can't escape its literal.
    const auto predicates = [&](EventKind kind) {
        std::string where;
        if (opts_.target_session_id)
            where = "sqlserver.session_id = " + std::to_string(*opts_.target_session_id) + " AND ";
        where += "sqlserver.session_id <> " + owner_session_id_;
        if (!reader_app_.empty())
            where += " AND NOT (sqlserver.like_i_sql_unicode_string(sqlserver.client_app_name, " +
                     like_literal(reader_app_) + "))";
        for (const auto& f : opts_.filters)
            if (filter_applies(f.field, kind)) where += " AND " + filter_predicate(f);
        return where;
    };
    const auto add_with = [&](const std::string& event, EventKind kind, const std::string& actions) {
        clauses.emplace_back(event, "ADD EVENT " + event + " (ACTION (" + actions +
                                        ") WHERE (" + predicates(kind) + "))");
    };
    const auto add = [&](const std::string& event, EventKind kind) {
        add_with(event, kind, completion_actions);
    };
    std::string statement_actions = opts_.sql_text_action ? completion_actions : context_actions;
    if (opts_.plan_handle) statement_actions += ", sqlserver.plan_handle";
    if (opts_.rpc_completed) add("sqlserver.rpc_completed", EventKind::Rpc);
    if (opts_.sql_batch_completed) add("sqlserver.sql_batch_completed", EventKind::Batch);
    if (opts_.sp_statement_completed)
        add_with("sqlserver.sp_statement_completed", EventKind::Statement, statement_actions);
    if (opts_.sql_statement_completed)
        add_with("sqlserver.sql_statement_completed", EventKind::SqlStatement, statement_actions);
    // Logon-trigger statements complete before the session's first request,
    // at the same nest level as module statements. The login event that follows
    // them lets consumers scope them to the login instead of that request.
    if (opts_.sp_statement_completed &&
        (opts_.rpc_completed || opts_.sql_batch_completed))
        add("sqlserver.login", EventKind::Login);
    if (opts_.query_post_execution_showplan)
        add("sqlserver.query_post_execution_showplan", EventKind::Showplan);
    // Identity only: no text actions on per-operator records.
    if (opts_.query_thread_profile)
        add_with("sqlserver.query_thread_profile", EventKind::ThreadProfile, identity_actions);
    if (opts_.wait_info) {
        // wait_info's duration is the wait's, in milliseconds.
        clauses.emplace_back("sqlos.wait_info",
            "ADD EVENT sqlos.wait_info (ACTION (package0.event_sequence) WHERE (duration > " +
            std::to_string(opts_.wait_info_min_us / 1000) + " AND " +
            predicates(EventKind::Wait) + "))");
    }
    return clauses;
}

void XeSession::set_filters(std::vector<ServerFilter> filters) {
    check_filters(filters);
    if (!running_) {
        opts_.filters = std::move(filters);
        return;
    }
    const auto statement = [&](const std::vector<std::pair<std::string, std::string>>& clauses) {
        std::string sql = "ALTER EVENT SESSION [" + name_ + "] ON SERVER";
        for (size_t i = 0; i < clauses.size(); ++i)
            sql += (i ? ",\n  " : "\n  ") + clauses[i].second;
        return sql;
    };
    const auto previous_clauses = event_clauses();
    std::vector<ServerFilter> previous = std::move(opts_.filters);
    opts_.filters = std::move(filters);
    const auto clauses = event_clauses();
    // One statement cannot drop and add the same event.
    std::string drop = "ALTER EVENT SESSION [" + name_ + "] ON SERVER ";
    for (size_t i = 0; i < previous_clauses.size(); ++i)
        drop += (i ? ", DROP EVENT " : "DROP EVENT ") + previous_clauses[i].first;
    try {
        conn_.exec(drop);
    } catch (...) {
        opts_.filters = std::move(previous);
        throw;
    }
    try {
        conn_.exec(statement(clauses));
    } catch (...) {
        opts_.filters = std::move(previous);
        try { conn_.exec(statement(previous_clauses)); } catch (...) {}
        throw;
    }
}

std::string server_filter_error(const ServerFilter& f) {
    if (text_field(f.field) != text_op(f.op))
        return text_field(f.field) ? "a text column needs a text operator"
                                   : "a numeric column needs a comparison";
    if (text_op(f.op)) {
        if (f.values.empty()) return "a value is required";
        if (f.op != Op::In && f.op != Op::NotIn && f.values.size() != 1)
            return "this operator takes one value";
        for (const auto& v : f.values)
            if (v.empty()) return "a value is required";
        return {};
    }
    if (f.number < 0 || (f.op == Op::Between && f.number_b < 0)) return "values cannot be negative";
    if (f.op == Op::Between && f.number_b < f.number) return "the upper bound is below the lower bound";
    return {};
}

void XeSession::start() {
    if (running_) return;
    if (!valid_prefix(opts_.owner_prefix))
        throw std::invalid_argument("invalid XE session owner prefix");
    check_filters(opts_.filters);

    const std::string owner = conn_.exec_scalar_text(
        "SELECT " + owner_key_sql("session_id", "login_time") +
        " FROM sys.dm_exec_sessions WHERE session_id = @@SPID");
    const auto split = owner.find('_');
    if (split == 0 || split == std::string::npos || split + 1 == owner.size() ||
        owner.find_first_not_of("0123456789_") != std::string::npos ||
        owner.find('_', split + 1) != std::string::npos)
        throw std::runtime_error("Cannot identify the capture connection");
    const std::string name = opts_.owner_prefix + owner;
    const std::string owner_session_id = owner.substr(0, split);

    // Remove sessions left by crashed or killed captures. Best effort: a
    // failed sweep must not prevent this capture.
    try { conn_.exec(orphan_sweep_sql(opts_.owner_prefix)); } catch (...) {}

    // Only this connection can own `name`; a leftover from an earlier
    // start on the same connection would otherwise make CREATE fail.
    conn_.exec(
        "IF EXISTS (SELECT 1 FROM sys.server_event_sessions WHERE name = " +
        sql_literal(name) + ") DROP EVENT SESSION [" + name + "] ON SERVER");

    owner_session_id_ = owner_session_id;
    reader_app_ = opts_.open_reader ? name : std::string();
    std::ostringstream s;
    bool first = true;
    for (const auto& clause : event_clauses()) {
        if (!first) s << ",\n";
        s << "  " << clause.second;
        first = false;
    }

    // A relative file name puts the files in SQL Server's log folder.
    const auto create_sql = [&](const std::string& file_base) {
        std::ostringstream ddl;
        ddl << "CREATE EVENT SESSION [" << name << "] ON SERVER\n" << s.str()
            << "\nADD TARGET package0.event_file (SET filename = " << sql_literal(file_base + ".xel")
            << ", max_file_size = " << kFileMb << ", max_rollover_files = " << kFiles << ")\n"
            << "WITH (MAX_DISPATCH_LATENCY = " << opts_.dispatch_latency_s
            << " SECONDS, STARTUP_STATE = OFF, "
            << "TRACK_CAUSALITY = OFF, "
            << "EVENT_RETENTION_MODE = "
            << (opts_.no_event_loss ? "NO_EVENT_LOSS"
                                    : "ALLOW_SINGLE_EVENT_LOSS")
            << ")";
        return ddl.str();
    };

    // Captures by one login share a file family per concurrent capture
    // ("slot"): each starts with what SQL Server's rollover left of the
    // previous one, so a family never exceeds kFiles x kFileMb on the server.
    const std::string login = conn_.exec_scalar_text("SELECT ORIGINAL_LOGIN()");
    if (login.empty()) throw std::runtime_error("Cannot identify the capture login");
    // Files are named <base>_0_<UTC FILETIME ticks at creation>.xel; this
    // capture's files are the ones named at or after this moment.
    const std::string since = conn_.exec_scalar_text(
        "SELECT CAST(CAST(DATEDIFF(DAY, CAST('16010101' AS date), CAST(t.d AS date)) AS bigint)"
        " * 864000000000 + CAST(DATEDIFF(MILLISECOND, CAST(CAST(t.d AS date) AS datetime2), t.d)"
        " AS bigint) * 10000 AS varchar(20)) FROM (SELECT SYSUTCDATETIME() AS d) t");
    if (since.size() != 18 || since.find_first_not_of("0123456789") != std::string::npos)
        throw std::runtime_error("Cannot read the server clock");
    // COMPRESS() exists from SQL Server 2016 (major version 13). Unknown
    // versions read the event data as plain text.
    bool compressed = false;
    if (opts_.gunzip) {
        try {
            const std::string major = conn_.exec_scalar_text(
                "SELECT CAST(SERVERPROPERTY('ProductMajorVersion') AS varchar(10))");
            compressed = !major.empty() && major.size() < 6 &&
                         major.find_first_not_of("0123456789") == std::string::npos &&
                         std::stoi(major) >= 13;
        } catch (...) {}  // e.g. no SERVERPROPERTY access: plain reads
    }
    std::set<int> taken = used_file_slots(opts_.owner_prefix, login);
    std::string file_base;
    for (int attempt = 0;; ++attempt) {
        if (attempt == 16) throw std::runtime_error("No free event file name for this login");
        int slot = 1;
        while (taken.count(slot) != 0) ++slot;
        file_base = event_file_base(opts_.owner_prefix, login, slot);
        conn_.exec(create_sql(file_base));
        // Another capture of this login may have chosen the slot at the same
        // time: the session with the lower name keeps it. Checked before
        // START, which creates the file and applies the rollover.
        bool yield = false;
        try {
            for (const auto& other : conn_.exec_text_rows(
                     "SELECT s.name FROM sys.server_event_sessions s "
                     "INNER JOIN sys.server_event_session_fields f "
                     "ON f.event_session_id = s.event_session_id "
                     "WHERE f.name = 'filename' AND CAST(f.value AS nvarchar(260)) = " +
                     sql_literal(file_base + ".xel")))
                if (other < name) yield = true;
        } catch (...) {
            try { conn_.exec("DROP EVENT SESSION [" + name + "] ON SERVER"); } catch (...) {}
            throw;
        }
        if (!yield) break;
        conn_.exec("DROP EVENT SESSION [" + name + "] ON SERVER");
        taken.insert(slot);
    }
    try {
        conn_.exec("ALTER EVENT SESSION [" + name + "] ON SERVER STATE = START");
    } catch (...) {
        // A created but unstarted session would otherwise outlive us.
        try { conn_.exec("DROP EVENT SESSION [" + name + "] ON SERVER"); } catch (...) {}
        throw;
    }
    name_ = name;
    file_base_ = file_base;
    since_ = since;
    compressed_ = compressed;
    running_ = true;
    file_pattern_.clear();
    last_file_.clear();
    last_offset_.clear();
    last_sequence_ = 0;
    events_lost_ = 0;
    events_unread_ = 0;
    backlog_ = false;
    readers_active_ = 1;
    newest_event_ms_ = -1;
    // FILETIME ticks (100 ns since 1601) to Unix milliseconds.
    start_server_ms_ = (std::stoll(since) - 116444736000000000LL) / 10000;
    start_local_ms_ = local_unix_ms();
}

std::string session_started_utc(IConn& conn, const std::string& session_name) {
    return conn.exec_scalar_text(
        "SELECT CONVERT(varchar(19), create_time, 120) FROM sys.dm_xe_sessions "
        "WHERE name = " + sql_literal(session_name));
}

std::vector<std::string> XeSession::read_files(const std::string& from, const std::string& limit,
                                               const std::string& only) {
    return conn_.exec_text_rows(
        "SELECT " + limit +
        (compressed_ ? "COMPRESS(event_data)" : "CAST(event_data AS nvarchar(max))") +
        ", file_name, CAST(file_offset AS nvarchar(30)) "
        "FROM sys.fn_xe_file_target_read_file(" + sql_literal(file_pattern_) + ", NULL, " +
        from + ") WHERE RIGHT(file_name, 22) >= " + sql_literal(since_ + ".xel") + only);
}

// Slots of `login`'s file family held by defined sessions (running or not).
std::set<int> XeSession::used_file_slots(const std::string& prefix, const std::string& login) {
    std::string stem = event_file_base(prefix, login, 1);
    stem.pop_back();  // "..._s"
    std::set<int> slots;
    for (std::string file : conn_.exec_text_rows(
             "SELECT CAST(value AS nvarchar(260)) FROM sys.server_event_session_fields "
             "WHERE name = 'filename' AND CAST(value AS nvarchar(260)) LIKE N'%' + " +
             like_literal(stem) + " + N'[0-9]%'")) {
        const size_t slash = file.find_last_of("\\/");
        if (slash != std::string::npos) file.erase(0, slash + 1);
        const size_t digits = stem.size();
        const size_t end = file.size() >= 4 ? file.size() - 4 : 0;
        if (file.compare(0, digits, stem) != 0 || end <= digits ||
            file.compare(end, 4, ".xel") != 0 ||
            file.find_first_not_of("0123456789", digits) != end || end - digits > 6)
            continue;
        slots.insert(std::stoi(file.substr(digits, end - digits)));
    }
    return slots;
}

// Learns the session's file location from the server (empty until reported).
void XeSession::discover_file_pattern() {
    if (!file_pattern_.empty()) return;
    const std::string path = event_file_path(conn_.exec_scalar_text(
        "SELECT CAST(t.target_data AS nvarchar(max)) "
        "FROM sys.dm_xe_session_targets t "
        "INNER JOIN sys.dm_xe_sessions s ON s.address = t.event_session_address "
        "WHERE s.name = " + sql_literal(name_) + " AND t.target_name = 'event_file'"));
    const size_t slash = path.find_last_of("\\/");
    if (slash != std::string::npos) file_pattern_ = path.substr(0, slash + 1) + file_base_ + "_*.xel";
}

std::string XeSession::event_text(const std::string& cell) const {
    return compressed_ ? utf8_from_utf16le(opts_.gunzip(binary_cell(cell))) : cell;
}

std::string XeSession::read_batch() {
    // Continue after the last block read. SQL Server deletes the oldest file
    // on rollover, so a reader that fell behind can find its file, or a file
    // it was reading, gone: read what remains from the oldest file instead
    // (event_sequence drops the overlap; the gap counts as lost). At most
    // max_events_per_poll rows come back, so a backlog is read in bounded
    // batches.
    const int cap = std::max(1, opts_.max_events_per_poll);
    const std::string limit = "TOP (" + std::to_string(cap) + ") ";
    std::string from = last_file_.empty() ? "NULL, NULL" : sql_literal(last_file_) + ", " + last_offset_;
    std::vector<std::string> rows;
    for (int attempt = 0;; ++attempt) {
        try {
            rows = read_files(from, limit);
            break;
        } catch (const std::exception&) {
            if (attempt == 2) throw;  // not a rollover: the read keeps failing
            from = "NULL, NULL";
        }
    }
    if (rows.size() < 3) return {};
    // Rows come in (event_data, file_name, file_offset) triples; the events of
    // one block share its file and offset. A read cut off at the limit may end
    // inside a block: deliver whole blocks only and read the rest next time.
    size_t end = rows.size() - rows.size() % 3;
    if (end / 3 >= static_cast<size_t>(cap)) {
        backlog_ = true;
        const size_t last = end - 3;
        const auto in_last_block = [&](size_t row) {
            return rows[row + 1] == rows[last + 1] && rows[row + 2] == rows[last + 2];
        };
        size_t first = last;
        while (first >= 3 && in_last_block(first - 3)) first -= 3;
        if (first > 0) {
            end = first;
        } else {
            // One block holds more events than the limit: read it whole.
            if (!is_offset(rows[last + 2])) throw std::runtime_error("unexpected event file offset");
            try {
                rows = read_files(from, "", " AND file_name = " + sql_literal(rows[last + 1]) +
                                            " AND file_offset = " + rows[last + 2]);
            } catch (const std::exception&) {
                rows.clear();  // rolled away meanwhile: read on from the oldest file
            }
            end = rows.size() - rows.size() % 3;
            if (end == 0) {
                last_file_.clear();
                last_offset_.clear();
                return {};
            }
        }
    }
    last_file_ = rows[end - 2];
    last_offset_ = rows[end - 1];
    if (!is_offset(last_offset_)) throw std::runtime_error("unexpected event file offset");
    std::string events;
    for (size_t i = 0; i < end; i += 3) events += event_text(rows[i]);
    return events;
}

bool XeSession::read_parallel(std::string& events) {
    const int max_readers = std::max(1, opts_.max_readers);
    if (!opts_.open_reader || max_readers < 2) return false;
    const size_t cap = static_cast<size_t>(std::max(1, opts_.max_events_per_poll));
    const size_t limit = cap * static_cast<size_t>(max_readers);
    const std::string from = last_file_.empty() ? "NULL, NULL" : sql_literal(last_file_) + ", " + last_offset_;
    // Where the unread blocks are: files and offsets only, no event data.
    std::vector<std::string> index;
    try {
        index = conn_.exec_text_rows(
            "SELECT TOP (" + std::to_string(limit) + ") file_name, CAST(file_offset AS nvarchar(30)) "
            "FROM sys.fn_xe_file_target_read_file(" + sql_literal(file_pattern_) + ", NULL, " + from +
            ") WHERE RIGHT(file_name, 22) >= " + sql_literal(since_ + ".xel"));
    } catch (const std::exception&) {
        return false;  // e.g. its file rolled away: one batch recovers
    }
    struct Block { std::string file, offset; size_t events = 0; };
    std::vector<Block> blocks;
    for (size_t i = 0; i + 1 < index.size(); i += 2) {
        if (blocks.empty() || blocks.back().file != index[i] || blocks.back().offset != index[i + 1]) {
            if (!is_offset(index[i + 1])) throw std::runtime_error("unexpected event file offset");
            blocks.push_back({index[i], index[i + 1], 0});
        }
        ++blocks.back().events;
    }
    const bool more = index.size() / 2 >= limit;
    index.clear();
    if (more && !blocks.empty()) blocks.pop_back();  // may go on past the limit
    if (blocks.empty()) return false;               // one block over the limit: one batch reads it

    // Slices of whole blocks, about one batch each. A slice is read from just
    // after the block before it, or from the start of its file.
    struct Slice { std::string from; size_t events = 0; size_t last = 0; };
    std::vector<Slice> slices;
    for (size_t i = 0; i < blocks.size();) {
        Slice slice;
        const std::string& file = blocks[i].file;
        if (i > 0 && blocks[i - 1].file == file)
            slice.from = sql_literal(file_pattern_) + ", NULL, " + sql_literal(file) + ", " + blocks[i - 1].offset;
        else if (i == 0 && file == last_file_)
            slice.from = sql_literal(file_pattern_) + ", NULL, " + sql_literal(file) + ", " + last_offset_;
        else
            slice.from = sql_literal(file) + ", NULL, NULL, NULL";
        while (i < blocks.size() && blocks[i].file == file &&
               (slice.events == 0 || slice.events + blocks[i].events <= cap))
            slice.events += blocks[i++].events;
        slice.last = i - 1;
        slices.push_back(std::move(slice));
    }

    // One connection per slice, up to max_readers: the session's own and
    // readers opened on demand (kept while behind).
    size_t wanted = std::min(slices.size(), static_cast<size_t>(max_readers));
    while (readers_.size() + 1 < wanted) {
        try {
            readers_.push_back(opts_.open_reader(name_));
        } catch (...) {
            break;  // read on fewer connections
        }
    }
    wanted = std::min(wanted, readers_.size() + 1);
    const std::string column = compressed_ ? "COMPRESS(event_data)" : "CAST(event_data AS nvarchar(max))";
    std::vector<std::string> texts(slices.size());
    std::vector<char> done(slices.size(), 0);
    std::atomic<size_t> next{0};
    const auto work = [&](IConn& conn) {
        for (size_t i; (i = next.fetch_add(1)) < slices.size();) {
            try {
                const auto rows = conn.exec_text_rows(
                    "SELECT TOP (" + std::to_string(slices[i].events) + ") " + column +
                    " FROM sys.fn_xe_file_target_read_file(" + slices[i].from + ")");
                if (rows.size() != slices[i].events) continue;  // the files changed under the read
                std::string text;
                for (const auto& cell : rows) text += event_text(cell);
                texts[i] = std::move(text);
                done[i] = 1;
            } catch (...) {}  // the slice is read again by a later poll
        }
    };
    std::vector<std::thread> pool;
    if (wanted > 1) pool.reserve(wanted - 1);
    for (size_t r = 1; r < wanted; ++r) {
        try {
            pool.emplace_back(work, std::ref(*readers_[r - 1]));
        } catch (...) {
            break;  // no thread to spare: the started ones and this one read every slice
        }
    }
    work(conn_);
    for (auto& thread : pool) thread.join();

    // Deliver the slices read in order, up to the first one that failed.
    size_t delivered = 0;
    while (delivered < slices.size() && done[delivered]) events += texts[delivered++];
    if (delivered == 0) return false;
    const Block& last = blocks[slices[delivered - 1].last];
    last_file_ = last.file;
    last_offset_ = last.offset;
    backlog_ = more || delivered < slices.size();
    readers_active_ = static_cast<int>(wanted);
    return true;
}

std::vector<XeEvent> XeSession::poll() {
    const bool behind = backlog_;
    backlog_ = false;
    if (!running_) return {};
    discover_file_pattern();
    if (file_pattern_.empty()) return {};  // not reported yet

    // Behind the server: several connections at once. Otherwise one batch on
    // the session's connection, and readers opened while behind are closed.
    std::string events;
    if (!behind || !read_parallel(events)) {
        events = read_batch();
        readers_active_ = 1;
        if (!backlog_) readers_.clear();
    }
    if (events.empty()) return {};
    std::vector<XeEvent> fresh;
    for (auto& event : parse_event_xml(events))
        if (event.event_sequence > last_sequence_) fresh.push_back(std::move(event));
    events.clear();
    std::sort(fresh.begin(), fresh.end(), [](const XeEvent& a, const XeEvent& b) {
        return a.event_sequence < b.event_sequence;
    });
    std::vector<XeEvent> out;
    out.reserve(fresh.size());
    for (auto& event : fresh) {
        if (event.event_sequence == last_sequence_) continue;  // read twice
        events_lost_ += event.event_sequence - last_sequence_ - 1;
        last_sequence_ = event.event_sequence;
        newest_event_ms_ = std::max(newest_event_ms_, unix_ms(event.timestamp));
        out.push_back(std::move(event));
    }
    return out;
}

int64_t XeSession::ms_behind() const {
    if (!backlog_ || newest_event_ms_ < 0 || start_server_ms_ <= 0) return -1;
    const int64_t server_now = start_server_ms_ + (local_unix_ms() - start_local_ms_);
    return std::max<int64_t>(0, server_now - newest_event_ms_);
}

std::vector<XeEvent> XeSession::finish() {
    return drain([] { return false; });
}

std::vector<XeEvent> XeSession::drain(const std::function<bool()>& keep_going) {
    if (!running_) return {};
    std::vector<XeEvent> events;
    try {
        // A stopped session is no longer listed, so learn the files first.
        discover_file_pattern();
        conn_.exec("ALTER EVENT SESSION [" + name_ + "] ON SERVER STATE = STOP");
        events = poll();
        while (backlog_ && keep_going()) {
            auto batch = poll();
            events.insert(events.end(), std::make_move_iterator(batch.begin()),
                          std::make_move_iterator(batch.end()));
        }
    } catch (...) {
        stop();
        throw;
    }
    if (backlog_) {
        // Counted, not transferred: what a reader behind the server leaves.
        try {
            const std::string count = conn_.exec_scalar_text(
                "SELECT CAST(COUNT_BIG(*) AS varchar(20)) FROM sys.fn_xe_file_target_read_file(" +
                sql_literal(file_pattern_) + ", NULL, " + sql_literal(last_file_) + ", " + last_offset_ +
                ") WHERE RIGHT(file_name, 22) >= " + sql_literal(since_ + ".xel"));
            if (!count.empty() && count.size() < 19 &&
                count.find_first_not_of("0123456789") == std::string::npos)
                events_unread_ = std::stoll(count);
        } catch (...) {}  // the count is informational
        backlog_ = false;
    }
    readers_.clear();
    readers_active_ = 1;
    try {
        conn_.exec("DROP EVENT SESSION [" + name_ + "] ON SERVER");
    } catch (...) {}
    running_ = false;
    return events;
}

void XeSession::stop() {
    if (!running_) return;
    readers_.clear();
    readers_active_ = 1;
    try {
        conn_.exec("ALTER EVENT SESSION [" + name_ +
                   "] ON SERVER STATE = STOP");
    } catch (...) {}
    try {
        conn_.exec("DROP EVENT SESSION [" + name_ + "] ON SERVER");
    } catch (...) {}
    running_ = false;
}

}  // namespace xesession
