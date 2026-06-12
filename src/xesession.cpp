#include "xesession/xesession.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <sstream>
#include <string>
#include <vector>
#include <string_view>

namespace xesession {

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

// Lightweight scanner. Ring-buffer XML is well-formed but small
// enough that a real parser isn't worth pulling in.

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
// Returns the entity-decoded text. The body might be a CDATA section
// (for showplan_xml) or escaped text (for sql_text).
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
    return xml_unescape(body);
}

// ── Event field dispatch ────────────────────────────────────────────────────
void apply_field(XeEvent& ev,
                 const std::string& field_name,
                 std::string value,
                 bool /*was_cdata*/) {
    if      (field_name == "cpu_time")        ev.cpu_us         = read_int64(value);
    else if (field_name == "duration")        ev.duration_us    = read_int64(value);
    else if (field_name == "logical_reads")   ev.logical_reads  = read_int64(value);
    else if (field_name == "physical_reads")  ev.physical_reads = read_int64(value);
    else if (field_name == "writes")          ev.writes         = read_int64(value);
    else if (field_name == "row_count")       ev.row_count      = read_int64(value);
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
    else if (field_name == "nest_level")      ev.nest_level     = static_cast<int32_t>(read_int64(value));
    else if (field_name == "line_number")     ev.line_number    = static_cast<int32_t>(read_int64(value));
    else if (field_name == "offset")          ev.offset_bytes   = read_int64(value);
    else if (field_name == "offset_end")      ev.offset_end_bytes = read_int64(value);
    else if (field_name == "username")        ev.username        = std::move(value);
    else if (field_name == "client_hostname") ev.client_hostname = std::move(value);
    else if (field_name == "client_app_name") ev.client_app_name = std::move(value);
    else if (field_name == "session_id")      ev.session_id      = read_int64(value);
}

}  // namespace

int64_t parse_ring_buffer_total_processed(const std::string& xml) {
    // <RingBufferTarget ... totalEventsProcessed="N" ...> is always
    // the wrapper element. Pull the attribute without parsing the
    // rest of the document.
    size_t start = xml.find("<RingBufferTarget");
    if (start == std::string::npos) return 0;
    size_t end = xml.find('>', start);
    if (end == std::string::npos) return 0;
    std::string_view tag(xml.data() + start, end - start + 1);
    std::string v = read_attr(tag, "totalEventsProcessed");
    if (v.empty()) return 0;
    return std::strtoll(v.c_str(), nullptr, 10);
}

std::vector<XeEvent> parse_ring_buffer_xml(const std::string& xml) {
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
            std::string value = read_value_after(
                std::string_view(xml.data() + tag_end + 1,
                                 field_end - tag_end - 1),
                0, had_cdata);
            if (!fname.empty()) {
                apply_field(ev, fname, std::move(value), had_cdata);
            }
            scan = field_end + close_needle.size();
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

void XeSession::start() {
    if (running_) return;

    // Defensive DROP. A leftover session from a prior crash would
    // otherwise make CREATE fail.
    conn_.exec(
        "IF EXISTS (SELECT 1 FROM sys.server_event_sessions WHERE name = '" +
        opts_.name + "') "
        "DROP EVENT SESSION [" + opts_.name + "] ON SERVER");

    std::ostringstream s;
    s << "CREATE EVENT SESSION [" << opts_.name << "] ON SERVER\n";
    bool first = true;
    auto add = [&](const std::string& body) {
        if (!first) s << ",\n";
        s << "  " << body;
        first = false;
    };
    // sqlserver.object_name is NOT a valid global XEvent action.
    // The events that carry object_name (sp_statement_completed,
    // query_post_execution_showplan) expose it as a native column;
    // the sink reads it off the event payload directly.
    const std::string completion_actions =
        " (ACTION (sqlserver.sql_text, sqlserver.database_name, "
        "sqlserver.client_app_name, sqlserver.username, "
        "sqlserver.client_hostname, sqlserver.session_id))";

    // Lift the per-completion-event predicate from the user-supplied
    // identity filters. SQL-quote single quotes by doubling them so
    // user input can't break out of the literal.
    auto sql_lit = [](const std::string& s) {
        std::string out = "'";
        for (char c : s) {
            if (c == '\'') out += "''"; else out.push_back(c);
        }
        out += "'";
        return out;
    };
    std::vector<std::string> completion_preds;
    if (!opts_.login_equals.empty()) {
        completion_preds.push_back(
            "sqlserver.username = " + sql_lit(opts_.login_equals));
    }
    if (!opts_.hostname_contains.empty()) {
        completion_preds.push_back(
            "sqlserver.like_i_sql_unicode_string(sqlserver.client_hostname, "
            + sql_lit("%" + opts_.hostname_contains + "%") + ")");
    }
    if (!opts_.app_equals.empty()) {
        completion_preds.push_back(
            "sqlserver.client_app_name = " + sql_lit(opts_.app_equals));
    }
    std::string completion_where;
    if (!completion_preds.empty()) {
        completion_where = " WHERE (";
        for (size_t i = 0; i < completion_preds.size(); ++i) {
            if (i) completion_where += " AND ";
            completion_where += completion_preds[i];
        }
        completion_where += ")";
    }

    if (opts_.rpc_completed)
        add("ADD EVENT sqlserver.rpc_completed" + completion_actions +
            completion_where);
    if (opts_.sql_batch_completed)
        add("ADD EVENT sqlserver.sql_batch_completed" + completion_actions +
            completion_where);
    if (opts_.sp_statement_completed)
        add("ADD EVENT sqlserver.sp_statement_completed" + completion_actions +
            completion_where);
    if (opts_.query_post_execution_showplan)
        add("ADD EVENT sqlserver.query_post_execution_showplan" +
            completion_actions + completion_where);
    if (opts_.wait_info) {
        std::ostringstream w;
        w << "ADD EVENT sqlos.wait_info ("
          << "WHERE (duration > " << opts_.wait_info_min_us;
        // Compose the identity predicates onto wait_info too so a
        // login/host/app filter narrows the same way at the server.
        for (const auto& p : completion_preds) w << " AND " << p;
        w << "))";
        add(w.str());
    }

    s << "\nADD TARGET package0.ring_buffer "
      << "(SET MAX_MEMORY = " << (opts_.ring_buffer_mb * 1024)
      << ", MAX_EVENTS_LIMIT = 0)\n"
      << "WITH (MAX_DISPATCH_LATENCY = " << opts_.dispatch_latency_s
      << " SECONDS, STARTUP_STATE = OFF, "
      << "TRACK_CAUSALITY = OFF, "
      << "EVENT_RETENTION_MODE = "
      << (opts_.no_event_loss ? "NO_EVENT_LOSS"
                              : "ALLOW_SINGLE_EVENT_LOSS")
      << ")";

    conn_.exec(s.str());
    conn_.exec("ALTER EVENT SESSION [" + opts_.name +
               "] ON SERVER STATE = START");
    running_ = true;
}

std::vector<XeEvent> XeSession::poll() {
    if (!running_) return {};

    std::string sql =
        "SELECT CAST(t.target_data AS nvarchar(max)) "
        "FROM sys.dm_xe_session_targets t "
        "INNER JOIN sys.dm_xe_sessions s "
        "  ON s.address = t.event_session_address "
        "WHERE s.name = '" + opts_.name +
        "' AND t.target_name = 'ring_buffer'";
    std::string xml = conn_.exec_scalar_text(sql);
    if (xml.empty()) return {};

    int64_t total = parse_ring_buffer_total_processed(xml);
    auto all = parse_ring_buffer_xml(xml);
    const int64_t n_visible = static_cast<int64_t>(all.size());

    // The ring buffer is a FIFO sliding window. Visible events are
    // always the latest n_visible of the total. We track the
    // totalEventsProcessed counter we last saw; new events are those
    // produced since that mark.
    int64_t new_count = total - last_total_processed_;
    if (new_count <= 0) {
        last_total_processed_ = total;
        return {};
    }
    if (new_count > n_visible) {
        // Server processed more events than fit in the visible window:
        // some were evicted before we got back here. Deliver what we
        // can see. The rest is genuinely lost. Mitigation: bigger
        // ring buffer, or switch to event_file target.
        new_count = n_visible;
    }
    std::vector<XeEvent> fresh(
        std::make_move_iterator(all.end() - new_count),
        std::make_move_iterator(all.end()));
    last_total_processed_ = total;
    return fresh;
}

void XeSession::stop() {
    if (!running_) return;
    try {
        conn_.exec("ALTER EVENT SESSION [" + opts_.name +
                   "] ON SERVER STATE = STOP");
    } catch (...) {}
    try {
        conn_.exec("DROP EVENT SESSION [" + opts_.name + "] ON SERVER");
    } catch (...) {}
    running_ = false;
}

}  // namespace xesession
