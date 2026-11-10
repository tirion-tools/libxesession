// Parser and session-lifecycle tests. No live SQL Server.

#include "xesession/xesession.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

// Always on: Release builds define NDEBUG, which would compile assert() out.
#define CHECK(cond) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
        std::exit(1); \
    } \
} while (0)

namespace {

// Three events covering the three dispatch paths the parser cares
// about. Numbers chosen so an off-by-one is visible.
const char* kEventsXml = R"XML(
<events>
  <event name="sp_statement_completed" package="sqlserver" timestamp="2026-05-20T15:00:00.000Z">
    <data name="cpu_time"><value>1234</value></data>
    <data name="duration"><value>5678</value></data>
    <data name="logical_reads"><value>42</value></data>
    <data name="physical_reads"><value>0</value></data>
    <data name="writes"><value>3</value></data>
    <data name="row_count"><value>7</value></data>
    <data name="object_id"><value>987654321</value></data>
    <data name="object_name"><value>dbo.MyProc</value></data>
    <data name="nest_level"><value>2</value></data>
    <data name="line_number"><value>15</value></data>
    <data name="offset"><value>120</value></data>
    <data name="offset_end"><value>240</value></data>
    <data name="statement"><value>SELECT TOP 1 col FROM t</value></data>
    <action name="sql_text" package="sqlserver"><value>EXEC dbo.MyProc @p=1</value></action>
    <action name="database_name" package="sqlserver"><value>MyDb</value></action>
    <action name="username" package="sqlserver"><value>CORP\arun</value></action>
    <action name="client_hostname" package="sqlserver"><value>WS-ARUN01</value></action>
    <action name="client_app_name" package="sqlserver"><value>SSMS 19.3</value></action>
    <action name="session_id" package="sqlserver"><value>87</value></action>
  </event>
  <event name="query_post_execution_showplan" package="sqlserver" timestamp="2026-05-20T15:00:00.001Z">
    <data name="showplan_xml"><value>&lt;ShowPlanXML xmlns=&quot;x&quot;&gt;&lt;/ShowPlanXML&gt;</value></data>
  </event>
  <event name="wait_info" package="sqlos" timestamp="2026-05-20T15:00:00.002Z">
    <data name="wait_type"><value>PAGEIOLATCH_SH</value></data>
    <data name="duration"><value>2500</value></data>
    <data name="signal_duration"><value>40</value></data>
    <data name="opcode"><value>End</value></data>
  </event>
</events>
)XML";

void check_event_dispatch() {
    auto events = xesession::parse_event_xml(kEventsXml);
    CHECK(events.size() == 3);

    // sp_statement_completed: every column.
    const auto& s = events[0];
    CHECK(s.name == "sp_statement_completed");
    CHECK(s.cpu_us == 1234);
    CHECK(s.duration_us == 5678);
    CHECK(s.logical_reads == 42);
    CHECK(s.row_count == 7);
    CHECK(s.object_id == 987654321);
    CHECK(s.object_name == "dbo.MyProc");
    CHECK(s.nest_level == 2);
    CHECK(s.line_number == 15);
    CHECK(s.offset_bytes == 120);
    CHECK(s.offset_end_bytes == 240);
    CHECK(s.statement == "SELECT TOP 1 col FROM t");
    CHECK(s.sql_text == "EXEC dbo.MyProc @p=1");
    CHECK(s.database_name == "MyDb");
    CHECK(s.username == "CORP\\arun");
    CHECK(s.client_hostname == "WS-ARUN01");
    CHECK(s.client_app_name == "SSMS 19.3");
    CHECK(s.session_id == 87);

    // query_post_execution_showplan: XML entity decoding.
    const auto& p = events[1];
    CHECK(p.name == "query_post_execution_showplan");
    CHECK(p.showplan_xml == R"(<ShowPlanXML xmlns="x"></ShowPlanXML>)");

    const auto& w = events[2];
    CHECK(w.name == "wait_info");
    CHECK(w.wait_type == "PAGEIOLATCH_SH");
    CHECK(w.duration_us == 2500000); // wait_info payload durations are milliseconds.
    CHECK(w.signal_duration_us == 40000);
    CHECK(w.opcode == "End");

    std::printf("  parsed %zu events OK\n", events.size());
}

// SQL Server emits xml-typed fields (showplan_xml) as nested markup, not
// escaped text. Its entities belong to the nested document: decoding them
// would end the attribute at the first &quot; and the plan would not parse.
void check_xml_typed_value() {
    const char* xml = R"XML(
  <event name="query_post_execution_showplan" package="sqlserver" timestamp="2026-05-20T15:00:00.001Z">
    <data name="showplan_xml"><type name="xml" package="package0"></type><value><ShowPlanXML xmlns="x"><P V="N'{&quot;k&quot;: 1} &amp; &lt;b&gt;"/></ShowPlanXML></value></data>
  </event>
)XML";
    auto events = xesession::parse_event_xml(xml);
    CHECK(events.size() == 1);
    CHECK(events[0].showplan_xml ==
          R"(<ShowPlanXML xmlns="x"><P V="N'{&quot;k&quot;: 1} &amp; &lt;b&gt;"/></ShowPlanXML>)");
    std::printf("  xml-typed value kept verbatim OK\n");
}

// Event files as SQL Server serves them to fn_xe_file_target_read_file:
// resuming after (file, offset), an exact file path from its start, TOP (n),
// one block (AND file_offset = n), and the three select lists the session
// uses (index, batch, slice). Shared by the session's and reader connections.
struct FileModel {
    struct Event { std::string file; int64_t offset; std::string xml; };
    std::vector<Event> events;  // in file order
    std::mutex mu;
    std::vector<std::string> log;  // every file read, in order
    std::string fail_once;         // the next read containing this throws

    std::vector<std::string> query(const std::string& sql) {
        {
            std::lock_guard<std::mutex> g(mu);
            log.push_back(sql);
            if (!fail_once.empty() && sql.find(fail_once) != std::string::npos) {
                fail_once.clear();
                throw std::runtime_error("read failed");
            }
        }
        const auto literal = [&](size_t at) {  // N'...' starting at `at`
            const size_t end = sql.find('\'', at + 2);
            return std::make_pair(sql.substr(at + 2, end - at - 2), end + 1);
        };
        size_t at = sql.find("fn_xe_file_target_read_file(") + 28;
        const auto [path, after_path] = literal(at);
        at = sql.find("NULL, ", after_path) + 6;
        size_t begin = 0;
        std::string only_file;
        if (path.find('*') == std::string::npos) {
            only_file = path;
            while (begin < events.size() && events[begin].file != path) ++begin;
        } else if (sql.compare(at, 2, "N'") == 0) {
            const auto [file, after_file] = literal(at);
            const int64_t offset = std::stoll(sql.substr(after_file + 2));
            bool found = false;
            for (size_t i = 0; i < events.size(); ++i)
                if (events[i].file == file && events[i].offset <= offset) { begin = i + 1; found = true; }
            if (!found) throw std::runtime_error("The system cannot find the file specified");
        }
        std::vector<size_t> picked;
        const size_t block = sql.find(" AND file_offset = ");
        for (size_t i = begin; i < events.size(); ++i) {
            if (!only_file.empty() && events[i].file != only_file) break;
            if (block != std::string::npos && events[i].offset != std::stoll(sql.substr(block + 19))) continue;
            picked.push_back(i);
        }
        const size_t top = sql.find("TOP (");
        if (top != std::string::npos && top < sql.find(" FROM ")) {
            const size_t limit = std::stoul(sql.substr(top + 5));
            if (picked.size() > limit) picked.resize(limit);
        }
        const bool index = top != std::string::npos && sql.compare(sql.find(") ", top) + 2, 9, "file_name") == 0;
        const bool batch = sql.find(", file_name, CAST(file_offset") != std::string::npos;
        std::vector<std::string> rows;
        for (const size_t i : picked) {
            if (!index) rows.push_back(events[i].xml);
            if (index || batch) {
                rows.push_back(events[i].file);
                rows.push_back(std::to_string(events[i].offset));
            }
        }
        return rows;
    }
};

// A reader connection opened by the session; `open` counts the live ones.
struct FakeReader final : xesession::IConn {
    FileModel& model;
    int& open;
    FakeReader(FileModel& m, int& o) : model(m), open(o) { ++open; }
    ~FakeReader() override { --open; }
    void exec(const std::string&) override {}
    std::string exec_scalar_text(const std::string&) override { return {}; }
    std::vector<std::string> exec_text_rows(const std::string& sql) override { return model.query(sql); }
};

// Records every statement; answers the owner-identity, login, clock,
// session-age, event_file and file-slot catalog queries.
struct FakeConn final : xesession::IConn {
    std::vector<std::string> executed;
    std::vector<std::string> reads;  // fn_xe_file_target_read_file queries
    std::string target_data;         // the session's event_file target_data
    std::vector<std::string> rows;   // what the next file read returns
    std::string missing_file;        // reading on from this file fails (rolled over)
    std::string owner = "87_20261003004715123";
    std::string login = "dev_admin";
    std::string now_ticks = "134355073000000000";
    std::vector<std::string> used_files;  // event_file names of defined sessions
    std::map<std::string, std::vector<std::string>> claimants;  // file -> sessions using it
    bool fail_start = false;
    std::string major_version;  // SERVERPROPERTY('ProductMajorVersion')
    int64_t remaining = 0;      // events counted after the last block read
    int fail_reads = 0;         // the next file reads that fail (a file rolled away)
    std::string fail_on;  // a statement containing this throws
    FileModel* model = nullptr;  // when set, it serves the file reads
    void exec(const std::string& sql) override {
        executed.push_back(sql);
        if (fail_start && sql.find("STATE = START") != std::string::npos)
            throw std::runtime_error("start refused");
        if (!fail_on.empty() && sql.find(fail_on) != std::string::npos)
            throw std::runtime_error("statement refused");
    }
    std::string exec_scalar_text(const std::string& sql) override {
        if (sql.find("WHERE session_id = @@SPID") != std::string::npos) return owner;
        if (sql.find("ORIGINAL_LOGIN()") != std::string::npos) return login;
        if (sql.find("16010101") != std::string::npos) return now_ticks;
        if (sql.find("N'older_session'") != std::string::npos) return "2026-10-01 16:49:48";
        if (sql.find("sys.dm_xe_session_targets") != std::string::npos) return target_data;
        if (sql.find("ProductMajorVersion") != std::string::npos) return major_version;
        if (sql.find("COUNT_BIG(*)") != std::string::npos) {
            reads.push_back(sql);
            return std::to_string(remaining);
        }
        return {};
    }
    std::vector<std::string> exec_text_rows(const std::string& sql) override {
        if (model && sql.find("fn_xe_file_target_read_file") != std::string::npos) return model->query(sql);
        if (sql.find("sys.server_event_session_fields") != std::string::npos) {
            const std::string marker = "nvarchar(260)) = N'";
            const size_t at = sql.find(marker);
            if (at == std::string::npos) return used_files;
            const size_t start = at + marker.size();
            const auto it = claimants.find(sql.substr(start, sql.find('\'', start) - start));
            return it == claimants.end() ? std::vector<std::string>{} : it->second;
        }
        reads.push_back(sql);
        if (fail_reads > 0) {
            --fail_reads;
            throw std::runtime_error("The system cannot find the file specified");
        }
        if (!missing_file.empty() && sql.find("N'" + missing_file + "'") != std::string::npos)
            throw std::runtime_error("file not found");
        // As SQL Server would: one block's rows, or the first TOP (n) events.
        std::vector<std::string> out = rows;
        const size_t only = sql.find(" AND file_offset = ");
        if (only != std::string::npos) {
            const std::string offset = sql.substr(only + 19);
            std::vector<std::string> block;
            for (size_t i = 0; i + 2 < out.size(); i += 3)
                if (out[i + 2] == offset) block.insert(block.end(), out.begin() + i, out.begin() + i + 3);
            return block;
        }
        const size_t top = sql.find("TOP (");
        if (top != std::string::npos) {
            const size_t limit = std::stoul(sql.substr(top + 5));
            if (out.size() > 3 * limit) out.resize(3 * limit);
        }
        return out;
    }
    bool any_contains(const std::string& needle) const {
        for (const auto& sql : executed)
            if (sql.find(needle) != std::string::npos) return true;
        return false;
    }
};

bool contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

xesession::XeSessionOptions options_with_prefix() {
    xesession::XeSessionOptions options;
    options.owner_prefix = "calliper_live_";
    return options;
}

void check_session_lifecycle() {
    const std::string expected = "calliper_live_87_20261003004715123";
    {
        FakeConn conn;
        xesession::XeSession session(conn, options_with_prefix());
        session.start();
        CHECK(session.is_running() && session.name() == expected);
        // Orphans are swept before this capture's own DDL, and only with
        // VIEW SERVER STATE (otherwise live owners would look absent).
        CHECK(conn.executed.size() >= 4);
        CHECK(contains(conn.executed[0], "HAS_PERMS_BY_NAME(NULL, NULL, N'VIEW SERVER STATE') = 1"));
        CHECK(contains(conn.executed[0], "LIKE N'calliper[_]live[_]' + N'[0-9]%[_]' + REPLICATE(N'[0-9]', 17)"));
        CHECK(contains(conn.executed[0], "NOT EXISTS (SELECT 1 FROM sys.dm_exec_sessions"));
        CHECK(contains(conn.executed[2], "CREATE EVENT SESSION [" + expected + "] ON SERVER"));
        CHECK(contains(conn.executed[3], "ALTER EVENT SESSION [" + expected + "] ON SERVER STATE = START"));
        // The capture's own connection (spid 87) never records its polling.
        CHECK(contains(conn.executed[2], "sqlserver.rpc_completed (ACTION"));
        CHECK(contains(conn.executed[2], "WHERE (sqlserver.session_id <> 87)"));
        CHECK(contains(conn.executed[2], "AND sqlserver.session_id <> 87))"));
        // Logon-trigger statements need the login boundary, filtered alike.
        CHECK(contains(conn.executed[2], "ADD EVENT sqlserver.login (ACTION"));
        // Another application's session is reported, never touched.
        CHECK(!conn.any_contains("[older_session]"));
        CHECK(xesession::session_started_utc(conn, "older_session") == "2026-10-01 16:49:48");
        CHECK(xesession::session_started_utc(conn, "absent").empty());
        session.stop();
        CHECK(!session.is_running());
        CHECK(conn.executed.back() == "DROP EVENT SESSION [" + expected + "] ON SERVER");
    }
    {
        // A created session that fails to start must not outlive the call.
        FakeConn conn;
        conn.fail_start = true;
        xesession::XeSession session(conn, options_with_prefix());
        bool threw = false;
        try { session.start(); } catch (const std::runtime_error&) { threw = true; }
        CHECK(threw && !session.is_running() && session.name().empty());
        CHECK(conn.executed.back() == "DROP EVENT SESSION [" + expected + "] ON SERVER");
    }
    for (const char* owner : {"", "87_2026'; DROP TABLE t; --"}) {
        // An unidentifiable or unexpected owner never reaches the DDL.
        FakeConn conn;
        conn.owner = owner;
        xesession::XeSession session(conn, options_with_prefix());
        bool threw = false;
        try { session.start(); } catch (const std::runtime_error&) { threw = true; }
        CHECK(threw && conn.executed.empty());
    }
    for (const char* prefix : {"", "bad]prefix"}) {
        // The prefix is caller policy: none, or one unsafe in DDL, is refused.
        xesession::XeSessionOptions options;
        options.owner_prefix = prefix;
        FakeConn conn;
        xesession::XeSession session(conn, options);
        bool threw = false;
        try { session.start(); } catch (const std::invalid_argument&) { threw = true; }
        CHECK(threw && conn.executed.empty());
    }
    {
        // Without a request completion nothing can adopt logon-trigger
        // statements, so the session does not collect logins.
        auto options = options_with_prefix();
        options.rpc_completed = false;
        options.sql_batch_completed = false;
        FakeConn conn;
        xesession::XeSession session(conn, options);
        session.start();
        CHECK(conn.executed.size() >= 3 && !contains(conn.executed[2], "sqlserver.login"));
        CHECK(contains(conn.executed[2], "sqlserver.sp_statement_completed"));
    }
    {
        // User-supplied filter values cannot break out of their literal.
        auto options = options_with_prefix();
        using F = xesession::ServerFilter;
        options.filters = {{F::Field::Login, F::Op::Equals, {"O'Brien"}},
                           {F::Field::App, F::Op::Equals, {"app'); DROP"}}};
        FakeConn conn;
        xesession::XeSession session(conn, options);
        session.start();
        CHECK(contains(conn.executed[2],
            "sqlserver.like_i_sql_unicode_string(sqlserver.username, N'O''Brien')"));
        CHECK(contains(conn.executed[2],
            "sqlserver.like_i_sql_unicode_string(sqlserver.client_app_name, N'app''); DROP')"));
    }
    std::printf("  session lifecycle OK\n");
}

// fn_xe_file_target_read_file rows (event_data, file_name, file_offset) for
// events with these event_sequence values, all in one block of `file`.
std::vector<std::string> file_rows(const std::string& file, int64_t offset,
                                   const std::vector<int64_t>& sequences) {
    std::vector<std::string> rows;
    for (const int64_t seq : sequences) {
        rows.push_back("<event name=\"sql_batch_completed\" package=\"sqlserver\">"
                       "<action name=\"event_sequence\" package=\"package0\"><value>" +
                       std::to_string(seq) + "</value></action></event>");
        rows.push_back(file);
        rows.push_back(std::to_string(offset));
    }
    return rows;
}

bool sequences_are(const std::vector<xesession::XeEvent>& events, int64_t first, int64_t last) {
    if (static_cast<int64_t>(events.size()) != last - first + 1) return false;
    for (const auto& e : events)
        if (e.event_sequence != first++) return false;
    return true;
}

// Events are read from the session's files, continuing after the last block
// read; event_sequence keeps every event delivered exactly once.
void check_poll_event_files() {
    const std::string dir = "C:\\Log\\";
    const std::string base = xesession::event_file_base("calliper_live_", "dev_admin", 1);
    const std::string first = dir + base + "_0_134355073000000001.xel";
    const std::string second = dir + base + "_0_134355073000000002.xel";
    FakeConn conn;
    xesession::XeSession session(conn, options_with_prefix());
    CHECK(session.poll().empty());  // not started
    session.start();
    CHECK(session.poll().empty() && conn.reads.empty());  // no file reported yet

    conn.target_data = "<EventFileTarget truncated=\"0\"><Buffers logged=\"0\" dropped=\"0\"/>"
                       "<File name=\"" + first + "\"/></EventFileTarget>";
    conn.rows = file_rows(first, 4096, {1, 2, 3});
    CHECK(sequences_are(session.poll(), 1, 3));
    // The login's file family; slot 1 never matches slot 10's files.
    CHECK(session.event_file_pattern() == dir + base + "_*.xel");
    CHECK(contains(conn.reads.back(), "fn_xe_file_target_read_file(N'" + dir + base +
                   "_*.xel', NULL, NULL, NULL)"));
    // Earlier captures' files share the family: every read skips files
    // created before this session started (their sequences restart at 1).
    CHECK(contains(conn.reads.back(), "WHERE RIGHT(file_name, 22) >= N'134355073000000000.xel'"));

    // The next read continues after that block; a re-read event is dropped.
    conn.rows = file_rows(first, 8192, {3, 5, 4});
    CHECK(sequences_are(session.poll(), 4, 5));
    CHECK(contains(conn.reads.back(), "NULL, N'" + first + "', 4096)"));
    CHECK(session.events_lost() == 0);

    // 6 to 8 never reached the files (dropped under load): counted lost.
    conn.rows = file_rows(first, 12288, {9, 10});
    CHECK(sequences_are(session.poll(), 9, 10));
    CHECK(session.events_lost() == 3);

    // The file read last was rolled away: read what remains, no repeats.
    conn.missing_file = first;
    conn.rows = file_rows(second, 4096, {9, 10, 11, 12});
    CHECK(sequences_are(session.poll(), 11, 12));
    CHECK(contains(conn.reads.back(), "NULL, NULL, NULL)"));
    CHECK(contains(conn.reads.back(), "WHERE RIGHT(file_name, 22) >= N'134355073000000000.xel'"));
    CHECK(session.events_lost() == 3);
    conn.missing_file.clear();
    conn.rows.clear();
    CHECK(session.poll().empty());
    CHECK(contains(conn.reads.back(), "NULL, N'" + second + "', 4096)"));

    // A restarted session starts a fresh sequence on the server.
    session.stop();
    session.start();
    conn.rows = file_rows(first, 4096, {1, 2});
    CHECK(sequences_are(session.poll(), 1, 2));
    CHECK(session.events_lost() == 0);
    std::printf("  event file reads OK\n");
}

// Every event carries event_sequence (the poll identity), and the session
// writes bounded event files to SQL Server's log folder: one family per login
// and concurrent capture, so later captures reuse (and SQL Server's rollover
// caps) the same files.
void check_session_ddl() {
    const auto base = [](int slot) {
        return xesession::event_file_base("calliper_live_", "dev_admin", slot);
    };
    const auto target = [](const std::string& file) {
        return "ADD TARGET package0.event_file (SET filename = N'" + file +
               ".xel', max_file_size = 32, max_rollover_files = 4)";
    };
    {
        FakeConn conn;
        xesession::XeSession session(conn, options_with_prefix());
        session.start();
        CHECK(conn.any_contains("ADD EVENT sqlos.wait_info (ACTION (package0.event_sequence) "));
        CHECK(conn.any_contains(target(base(1))));
    }
    {
        // Slots held by other defined sessions of the login are skipped.
        FakeConn conn;
        conn.used_files = {base(1) + ".xel", base(3) + ".xel", "unrelated.xel"};
        xesession::XeSession session(conn, options_with_prefix());
        session.start();
        CHECK(conn.any_contains(target(base(2))) && !conn.any_contains(target(base(1))));
    }
    {
        // Two captures started at once both chose slot 1: the session with
        // the lower name keeps it, this one drops its session (before START,
        // so it never writes or rolls the files) and takes slot 2.
        FakeConn conn;
        const std::string ours = "calliper_live_87_20261003004715123";
        conn.claimants[base(1) + ".xel"] = {"calliper_live_12_20261003004715999", ours};
        xesession::XeSession session(conn, options_with_prefix());
        session.start();
        CHECK(session.is_running());
        size_t create1 = 0, drop = 0, create2 = 0, start = 0;
        for (size_t i = 0; i < conn.executed.size(); ++i) {
            const auto& sql = conn.executed[i];
            if (contains(sql, target(base(1)))) create1 = i + 1;
            if (sql == "DROP EVENT SESSION [" + ours + "] ON SERVER") drop = i + 1;
            if (contains(sql, target(base(2)))) create2 = i + 1;
            if (contains(sql, "STATE = START")) start = i + 1;
        }
        CHECK(create1 && drop > create1 && create2 > drop && start > create2);

        // A higher-named claimant yields to us instead.
        FakeConn other;
        other.claimants[base(1) + ".xel"] = {ours, "calliper_live_99_20261003004715000"};
        xesession::XeSession kept(other, options_with_prefix());
        kept.start();
        CHECK(other.any_contains(target(base(1))) && !other.any_contains(target(base(2))));
    }
    std::printf("  session DDL OK\n");
}

// One family per login, whatever its case or characters; distinct logins
// never share one, and the name is safe as a Windows file name.
void check_event_file_names() {
    using xesession::event_file_base;
    const std::string prefix = "calliper_live_";
    const auto domain = event_file_base(prefix, "CMRRA\\Arun", 1);
    CHECK(domain == event_file_base(prefix, "cmrra\\arun", 1));
    CHECK(domain.rfind(prefix + "cmrra_arun_", 0) == 0);
    CHECK(domain.size() > 3 && domain.compare(domain.size() - 3, 3, "_s1") == 0);
    CHECK(event_file_base(prefix, "a.b", 1) != event_file_base(prefix, "a_b", 1));
    CHECK(event_file_base(prefix, "dev", 1) != event_file_base(prefix, "dev", 2));
    for (const char* login : {"CMRRA\\Arun", "J\xC3\xBCrgen", "a b:c/d*e?f", "<local>",
                              "an_extraordinarily_long_login_name_well_over_thirty_two_chars"}) {
        const auto name = event_file_base(prefix, login, 12);
        CHECK(name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") == std::string::npos);
        CHECK(name.size() <= prefix.size() + 32 + 1 + 8 + 4);
    }
    std::printf("  event file names OK\n");
}

// Events still in SQL Server's buffers reach the file when the session
// stops; finish() reads them before dropping the session.
void check_finish_reads_flushed_events() {
    const std::string file = "C:\\Log\\" + xesession::event_file_base("calliper_live_", "dev_admin", 1) +
                             "_0_134355073000000001.xel";
    FakeConn conn;
    conn.target_data = "<EventFileTarget><File name=\"" + file + "\"/></EventFileTarget>";
    xesession::XeSession session(conn, options_with_prefix());
    session.start();
    conn.rows = file_rows(file, 4096, {1, 2});
    CHECK(sequences_are(session.poll(), 1, 2));
    conn.rows = file_rows(file, 8192, {3, 4});  // flushed by the stop
    const size_t before = conn.executed.size();
    CHECK(sequences_are(session.finish(), 3, 4));
    CHECK(!session.is_running() && session.events_unread() == 0);
    CHECK(conn.executed.size() == before + 2);
    CHECK(contains(conn.executed[before], "STATE = STOP"));
    CHECK(contains(conn.executed[before + 1], "DROP EVENT SESSION"));
    CHECK(session.finish().empty());  // already finished
    std::printf("  finish reads flushed events OK\n");
}

// A backlog is read in batches of at most max_events_per_poll events, whole
// blocks only: a block cut off by the limit is read again next time, and a
// block larger than the limit is read whole. finish() drains in batches.
void check_bounded_batches() {
    const std::string file = "C:\\Log\\" + xesession::event_file_base("calliper_live_", "dev_admin", 1) +
                             "_0_134355073000000001.xel";
    const auto blocks = [&](const std::vector<std::pair<int64_t, std::vector<int64_t>>>& parts) {
        std::vector<std::string> rows;
        for (const auto& [offset, sequences] : parts) {
            const auto block = file_rows(file, offset, sequences);
            rows.insert(rows.end(), block.begin(), block.end());
        }
        return rows;
    };
    FakeConn conn;
    conn.target_data = "<EventFileTarget><File name=\"" + file + "\"/></EventFileTarget>";
    auto options = options_with_prefix();
    options.max_events_per_poll = 3;
    xesession::XeSession session(conn, options);
    session.start();
    conn.rows = blocks({{4096, {1, 2}}, {8192, {3, 4}}});
    CHECK(sequences_are(session.poll(), 1, 2));  // block 8192 was cut off
    CHECK(session.backlog());
    CHECK(contains(conn.reads.back(), "SELECT TOP (3) "));
    conn.rows = blocks({{8192, {3, 4}}, {12288, {5}}});  // the server reads on after 4096
    CHECK(sequences_are(session.poll(), 3, 4));  // at the limit again: 12288 may go on
    CHECK(contains(conn.reads.back(), "NULL, N'" + file + "', 4096)"));
    CHECK(session.backlog());
    conn.rows = blocks({{12288, {5}}});
    CHECK(sequences_are(session.poll(), 5, 5) && !session.backlog());
    CHECK(contains(conn.reads.back(), "NULL, N'" + file + "', 8192)"));
    conn.rows.clear();
    CHECK(session.poll().empty() && !session.backlog());
    CHECK(contains(conn.reads.back(), "NULL, N'" + file + "', 12288)"));

    conn.rows = blocks({{16384, {6, 7, 8, 9, 10}}});  // one block over the limit
    CHECK(sequences_are(session.poll(), 6, 10));
    CHECK(contains(conn.reads.back(), " AND file_offset = 16384"));
    CHECK(!contains(conn.reads.back(), "TOP ("));

    // Stop ends a reader that is behind: one batch, the rest counted unread.
    conn.rows = blocks({{20480, {11, 12}}, {24576, {13}}});
    conn.remaining = 40;
    CHECK(sequences_are(session.finish(), 11, 12));
    CHECK(session.events_unread() == 40 && session.events_lost() == 0);
    CHECK(contains(conn.reads.back(), "COUNT_BIG(*)"));
    CHECK(contains(conn.reads.back(), "NULL, N'" + file + "', 20480)"));
    CHECK(!session.is_running());
    std::printf("  bounded batches OK\n");
}

// From SQL Server 2016 event data comes COMPRESS()ed when the host can
// gunzip it: varbinary hex, gzip, then UTF-16LE text, all decoded exactly.
void check_compressed_reads() {
    const std::string file = "C:\\Log\\" + xesession::event_file_base("calliper_live_", "dev_admin", 1) +
                             "_0_134355073000000001.xel";
    // Hex of "GZ" + the UTF-16LE of `text`: the fake gunzip strips "GZ".
    const auto cell = [](const std::u16string& text) {
        std::string bytes = "GZ";
        for (const char16_t c : text) {
            bytes.push_back(static_cast<char>(c & 0xFF));
            bytes.push_back(static_cast<char>(c >> 8));
        }
        static constexpr char kHex[] = "0123456789ABCDEF";
        std::string hex = "0x";
        for (const unsigned char b : bytes) {
            hex.push_back(kHex[b >> 4]);
            hex.push_back(kHex[b & 0xF]);
        }
        return hex;
    };
    const std::string utf8_event =
        "<event name=\"sql_batch_completed\" package=\"sqlserver\">"
        "<data name=\"statement\"><value>SELECT N'caf\xC3\xA9 \xF0\x9F\x98\x80'</value></data>"
        "<action name=\"event_sequence\" package=\"package0\"><value>1</value></action></event>";
    const std::u16string utf16_event =
        u"<event name=\"sql_batch_completed\" package=\"sqlserver\">"
        u"<data name=\"statement\"><value>SELECT N'caf\u00e9 \U0001F600'</value></data>"
        u"<action name=\"event_sequence\" package=\"package0\"><value>1</value></action></event>";
    for (const char* version : {"15", "12", ""}) {
        FakeConn conn;
        conn.major_version = version;
        conn.target_data = "<EventFileTarget><File name=\"" + file + "\"/></EventFileTarget>";
        auto options = options_with_prefix();
        options.gunzip = [](std::string_view in) {
            if (in.substr(0, 2) != "GZ") throw std::runtime_error("not gzip");
            return std::string(in.substr(2));
        };
        xesession::XeSession session(conn, options);
        session.start();
        // Older or unknown servers read plain text: the host's UTF-8.
        const bool compressed = std::string(version) == "15";
        conn.rows = {compressed ? cell(utf16_event) : utf8_event, file, "4096"};
        const auto events = session.poll();
        CHECK(events.size() == 1);
        CHECK(events[0].statement == "SELECT N'caf\xC3\xA9 \xF0\x9F\x98\x80'");
        CHECK(contains(conn.reads.back(), compressed ? "SELECT TOP (2000) COMPRESS(event_data), "
                                                     : "SELECT TOP (2000) CAST(event_data AS nvarchar(max)), "));
    }
    std::printf("  compressed reads OK\n");
}

// Under load SQL Server deletes the oldest file while a reader is behind,
// even during a read: the reader reads on from the oldest file left, and
// only a read that keeps failing is an error.
void check_rollover_during_reads() {
    const std::string file = "C:\\Log\\" + xesession::event_file_base("calliper_live_", "dev_admin", 1) +
                             "_0_134355073000000001.xel";
    FakeConn conn;
    conn.target_data = "<EventFileTarget><File name=\"" + file + "\"/></EventFileTarget>";
    xesession::XeSession session(conn, options_with_prefix());
    session.start();
    conn.rows = file_rows(file, 4096, {1, 2});
    CHECK(sequences_are(session.poll(), 1, 2));
    conn.fail_reads = 2;  // its file, then a file mid-scan, rolled away
    conn.rows = file_rows(file, 8192, {2, 3});
    const size_t before = conn.reads.size();
    CHECK(sequences_are(session.poll(), 3, 3));
    CHECK(conn.reads.size() == before + 3);
    CHECK(contains(conn.reads[before], "NULL, N'" + file + "', 4096)"));
    CHECK(contains(conn.reads[before + 1], "NULL, NULL, NULL)"));
    CHECK(contains(conn.reads[before + 2], "NULL, NULL, NULL)"));
    conn.fail_reads = 3;
    bool threw = false;
    try { session.poll(); } catch (const std::runtime_error&) { threw = true; }
    CHECK(threw);
    std::printf("  rollover during reads OK\n");
}

// Behind the server, a poll reads several batches at once: one index of the
// unread blocks, then a slice of whole blocks per connection, each from just
// after the block before it. Readers carry the session's name as application
// name, which every event excludes; they close once the capture caught up.
// A failed slice delivers only the slices before it; the rest is read next.
void check_parallel_reads() {
    const std::string dir = "C:\\Log\\";
    const std::string base = xesession::event_file_base("calliper_live_", "dev_admin", 1);
    const std::string a = dir + base + "_0_134355073000000001.xel";
    const std::string b = dir + base + "_0_134355073000000002.xel";
    FileModel model;
    const auto add = [&](const std::string& file, int64_t offset, int64_t sequence) {
        model.events.push_back({file, offset,
            "<event name=\"sql_batch_completed\" package=\"sqlserver\" timestamp=\"2026-10-03T00:00:00.000Z\">"
            "<action name=\"event_sequence\" package=\"package0\"><value>" + std::to_string(sequence) +
            "</value></action></event>"});
    };
    add(a, 4096, 1); add(a, 4096, 2); add(a, 8192, 3); add(a, 8192, 4); add(a, 12288, 5);
    add(b, 4096, 6); add(b, 4096, 7); add(b, 4096, 8); add(b, 8192, 9); add(b, 8192, 10);
    add(b, 12288, 11); add(b, 16384, 12); add(b, 16384, 13);
    FakeConn conn;
    conn.model = &model;
    conn.target_data = "<EventFileTarget><File name=\"" + a + "\"/></EventFileTarget>";
    auto options = options_with_prefix();
    options.max_events_per_poll = 3;
    options.max_readers = 3;
    int open = 0;
    std::vector<std::string> app_names;
    options.open_reader = [&](const std::string& app) -> std::unique_ptr<xesession::IConn> {
        app_names.push_back(app);
        return std::make_unique<FakeReader>(model, open);
    };
    xesession::XeSession session(conn, options);
    session.start();
    const std::string app = session.name();
    CHECK(contains(conn.executed[2], "AND NOT (sqlserver.like_i_sql_unicode_string("
                                     "sqlserver.client_app_name, N'calliper[_]live[_]87[_]20261003004715123'))"));

    CHECK(sequences_are(session.poll(), 1, 2));  // one batch; block 8192 was cut off
    CHECK(session.backlog() && session.readers() == 1 && open == 0);
    // The session's clock read 2026-10-03 13:21:40 UTC; the events are from midnight.
    CHECK(session.ms_behind() >= 48100000 && session.ms_behind() < 48100000 + 60000);

    // Index from (a, 4096): 9 rows = the limit, so the last block (b 12288)
    // may go on and waits. Slices of at most 3 events: a 8192+12288 | b 4096
    // (from its file's start) | b 8192, one connection each.
    size_t before = model.log.size();
    CHECK(sequences_are(session.poll(), 3, 10));
    CHECK(session.backlog() && session.readers() == 3 && open == 2);
    CHECK(app_names.size() == 2 && app_names[0] == app && app_names[1] == app);
    CHECK(model.log.size() == before + 4);
    CHECK(contains(model.log[before], "SELECT TOP (9) file_name, CAST(file_offset AS nvarchar(30)) "));
    CHECK(contains(model.log[before], "NULL, N'" + a + "', 4096)"));
    const std::vector<std::string> slices(model.log.begin() + static_cast<std::ptrdiff_t>(before) + 1,
                                          model.log.end());
    const auto read_once = [&](const std::string& query) {
        return std::count_if(slices.begin(), slices.end(),
                             [&](const std::string& sql) { return contains(sql, query); }) == 1;
    };
    const std::string slice = " CAST(event_data AS nvarchar(max)) FROM sys.fn_xe_file_target_read_file(";
    const std::string pattern = "N'" + dir + base + "_*.xel', NULL, ";
    CHECK(read_once("SELECT TOP (3)" + slice + pattern + "N'" + a + "', 4096)"));
    CHECK(read_once("SELECT TOP (3)" + slice + "N'" + b + "', NULL, NULL, NULL)"));
    CHECK(read_once("SELECT TOP (2)" + slice + pattern + "N'" + b + "', 4096)"));

    // A failed slice: only the ones before it are delivered, the rest next.
    add(b, 20480, 14); add(b, 20480, 15); add(b, 24576, 16);
    model.fail_once = "N'" + b + "', 16384)";
    CHECK(sequences_are(session.poll(), 11, 13));  // b 12288+16384; b 20480.. failed
    CHECK(session.backlog());
    CHECK(sequences_are(session.poll(), 14, 16));  // read on from b 16384
    CHECK(!session.backlog());
    CHECK(session.events_lost() == 0);

    // Caught up: one batch, and the readers are closed.
    CHECK(session.poll().empty());
    CHECK(session.readers() == 1 && open == 0 && session.ms_behind() == -1);
    std::printf("  parallel reads OK\n");
}

// The "ADD EVENT <event> ..." clause of a CREATE or ALTER statement.
std::string event_clause(const std::string& ddl, const std::string& event) {
    const std::string head = "ADD EVENT " + event + " ";
    const size_t at = ddl.find(head);
    if (at == std::string::npos) return {};
    const size_t next = ddl.find("ADD EVENT ", at + head.size());
    const size_t target = ddl.find("ADD TARGET", at + head.size());
    return ddl.substr(at, std::min(next, target) - at);
}

// Server filters become per-event predicates: a filter applies to the events
// that carry its field (Profiler's column-filter rule), AND across filters,
// OR inside In / NotIn, case-insensitive text with LIKE wildcards escaped.
void check_server_filters() {
    using F = xesession::ServerFilter;
    auto options = options_with_prefix();
    options.sql_statement_completed = true;
    options.query_thread_profile = true;
    options.filters = {
        {F::Field::App, F::Op::NotIn, {"SQLAgent - Job Manager", "sqlcmd"}},
        {F::Field::Text, F::Op::Contains, {"50%_off[x]"}},
        {F::Field::Object, F::Op::StartsWith, {"dbo.P"}},
        {F::Field::Duration, F::Op::Ge, {}, 100000},
        {F::Field::Reads, F::Op::Between, {}, 10, 20},
    };
    FakeConn conn;
    xesession::XeSession session(conn, options);
    session.start();
    const std::string& ddl = conn.executed[2];
    const std::string app =
        "NOT (sqlserver.like_i_sql_unicode_string(sqlserver.client_app_name, N'SQLAgent - Job Manager')"
        " OR sqlserver.like_i_sql_unicode_string(sqlserver.client_app_name, N'sqlcmd'))";
    const std::string text = "sqlserver.like_i_sql_unicode_string(sqlserver.sql_text, N'%50[%][_]off[[]x]%')";
    const std::string object = "sqlserver.like_i_sql_unicode_string(object_name, N'dbo.P%')";
    const std::string duration = "duration >= 100000";
    const std::string reads = "(logical_reads >= 10 AND logical_reads <= 20)";
    struct Expect { const char* event; bool text, object, duration, reads; };
    for (const Expect& e : {Expect{"sqlserver.rpc_completed", true, true, true, true},
                            Expect{"sqlserver.sql_batch_completed", true, false, true, true},
                            Expect{"sqlserver.sp_statement_completed", true, true, true, true},
                            // No object_name column: an Object filter would fail the DDL.
                            Expect{"sqlserver.sql_statement_completed", true, false, true, true},
                            Expect{"sqlserver.login", false, false, false, false},
                            Expect{"sqlserver.query_post_execution_showplan", true, true, true, false},
                            // Operator counters only: a text or counter filter would drop them all.
                            Expect{"sqlserver.query_thread_profile", false, false, false, false},
                            Expect{"sqlos.wait_info", true, false, false, false}}) {
        const std::string clause = event_clause(ddl, e.event);
        CHECK(!clause.empty());
        CHECK(contains(clause, app));  // identity filters apply to every event
        CHECK(contains(clause, "sqlserver.session_id <> 87"));
        CHECK(contains(clause, text) == e.text);
        CHECK(contains(clause, object) == e.object);
        CHECK(contains(clause, duration) == e.duration);
        CHECK(contains(clause, reads) == e.reads);
    }

    // A filter that cannot run at the server is refused before any SQL.
    for (const F& bad : {F{F::Field::Login, F::Op::Ge, {}, 1},
                         F{F::Field::Duration, F::Op::Contains, {"1"}},
                         F{F::Field::App, F::Op::In, {}},
                         F{F::Field::App, F::Op::Equals, {""}},
                         F{F::Field::App, F::Op::Equals, {"a", "b"}},
                         F{F::Field::Cpu, F::Op::Gt, {}, -1},
                         F{F::Field::Rows, F::Op::Between, {}, 5, 4}}) {
        CHECK(!xesession::server_filter_error(bad).empty());
        auto refused = options_with_prefix();
        refused.filters = {bad};
        FakeConn none;
        xesession::XeSession s(none, refused);
        bool threw = false;
        try { s.start(); } catch (const std::invalid_argument&) { threw = true; }
        CHECK(threw && none.executed.empty());
    }
    std::printf("  server filters OK\n");
}

// Filters change on a running session: SQL Server cannot alter a predicate,
// so every event is dropped, then added back with the new one. The session
// keeps running and its event_sequence continues.
void check_live_filter_change() {
    using F = xesession::ServerFilter;
    const std::string name = "calliper_live_87_20261003004715123";
    FakeConn conn;
    xesession::XeSession session(conn, options_with_prefix());
    session.set_filters({{F::Field::Login, F::Op::Equals, {"before"}}});  // not running: stored
    CHECK(conn.executed.empty() && session.options().filters.size() == 1);
    session.start();
    CHECK(contains(conn.executed[2], "sqlserver.username, N'before'"));

    size_t before = conn.executed.size();
    session.set_filters({{F::Field::App, F::Op::NotContains, {"monitor"}}});
    CHECK(conn.executed.size() == before + 2);
    const std::string& drop = conn.executed[before];
    const std::string& add = conn.executed[before + 1];
    CHECK(contains(drop, "ALTER EVENT SESSION [" + name + "] ON SERVER DROP EVENT sqlserver.rpc_completed, "));
    CHECK(contains(drop, "DROP EVENT sqlos.wait_info") && !contains(drop, "ADD EVENT"));
    CHECK(contains(add, "ALTER EVENT SESSION [" + name + "] ON SERVER\n  ADD EVENT sqlserver.rpc_completed"));
    CHECK(contains(event_clause(add, "sqlos.wait_info"),
        "NOT (sqlserver.like_i_sql_unicode_string(sqlserver.client_app_name, N'%monitor%'))"));
    CHECK(!contains(add, "N'before'"));
    CHECK(session.is_running() && session.options().filters[0].field == F::Field::App);

    // An invalid set changes nothing.
    before = conn.executed.size();
    bool threw = false;
    try { session.set_filters({{F::Field::Reads, F::Op::Equals, {"x"}}}); }
    catch (const std::invalid_argument&) { threw = true; }
    CHECK(threw && conn.executed.size() == before);
    CHECK(session.options().filters[0].field == F::Field::App);

    // SQL Server refusing the new predicate: the old events are added back.
    conn.fail_on = "N'%refused%'";
    threw = false;
    try { session.set_filters({{F::Field::Host, F::Op::Contains, {"refused"}}}); }
    catch (const std::runtime_error&) { threw = true; }
    CHECK(threw && session.is_running());
    CHECK(contains(conn.executed.back(), "ADD EVENT sqlserver.rpc_completed"));
    CHECK(contains(conn.executed.back(), "N'%monitor%'"));
    CHECK(session.options().filters[0].field == F::Field::App);
    std::printf("  live filter change OK\n");
}

// Real events from SQL Server 2019 (15.0.4490), as one event file holds them.
const char* kSpStatementSample = R"XML(<event name="sp_statement_completed" package="sqlserver" timestamp="2026-11-10T03:54:47.687Z"><data name="source_database_id"><value>7</value></data><data name="object_id"><value>1474102567</value></data><data name="object_type"><value>8272</value><text><![CDATA[PROC]]></text></data><data name="duration"><value>18</value></data><data name="cpu_time"><value>0</value></data><data name="page_server_reads"><value>0</value></data><data name="physical_reads"><value>0</value></data><data name="logical_reads"><value>1</value></data><data name="writes"><value>0</value></data><data name="spills"><value>0</value></data><data name="row_count"><value>0</value></data><data name="last_row_count"><value>1</value></data><data name="nest_level"><value>2</value></data><data name="line_number"><value>1118</value></data><data name="offset"><value>119586</value></data><data name="offset_end"><value>120500</value></data><data name="object_name"><value><![CDATA[]]></value></data><data name="statement"><value><![CDATA[FETCH NEXT FROM details_cursor                 INTO @LicenseRespDetailID, @ReleaseProductID, @ProductContentID, @RecordingProductID,                      @WorkProductID, @WorkCode, @WorkContributorID, @AgreementIPID,                      @Share, @IsBestKnowledge, @SourceTypeNo, @SetTypeNo, @LicenseReference, @RoyaltyRate, @ResponseSource,                      @RoyaltyRateCalculationTypeNo, @LicenseRespStatus, @IssuedDate, @ConfirmationDate;         ]]></value></data><action name="plan_handle" package="sqlserver"><value>050007002705dd5720b6c2389803000001000000000000000000000000000000000000000000000000000000</value></action></event>)XML";
const char* kSqlStatementSample = R"XML(<event name="sql_statement_completed" package="sqlserver" timestamp="2026-11-10T03:54:47.905Z"><data name="duration"><value>125705117</value></data><data name="cpu_time"><value>410386000</value></data><data name="page_server_reads"><value>0</value></data><data name="physical_reads"><value>3252016</value></data><data name="logical_reads"><value>74060483</value></data><data name="writes"><value>63046</value></data><data name="spills"><value>0</value></data><data name="row_count"><value>0</value></data><data name="last_row_count"><value>5</value></data><data name="line_number"><value>6</value></data><data name="offset"><value>1678</value></data><data name="offset_end"><value>1878</value></data><data name="statement"><value><![CDATA[EXEC [dbo].[LRPGENUPD.ProcessJob] @JobID = 999999, @GenerateWorkflow = 1, @MaxLicenseRequests = 10000]]></value></data><data name="parameterized_plan_handle"><value></value></data><action name="plan_handle" package="sqlserver"><value>0600070042467d1220b758181703000001000000000000000000000000000000000000000000000000000000</value></action></event>)XML";
const char* kThreadProfileSample = R"XML(<event name="query_thread_profile" package="sqlserver" timestamp="2026-11-10T03:53:53.076Z"><data name="node_id"><value>6</value></data><data name="thread_id"><value>5</value></data><data name="cpu_time_us"><value>16914</value></data><data name="estimated_rows"><value>74623</value></data><data name="total_time_us"><value>62701</value></data><data name="actual_rewinds"><value>0</value></data><data name="actual_rebinds"><value>1</value></data><data name="actual_execution_mode"><value>1</value><text><![CDATA[Batch]]></text></data><data name="actual_rows"><value>856382</value></data><data name="actual_batches"><value>961</value></data><data name="io_reported"><value>true</value></data><data name="actual_logical_reads"><value>0</value></data><data name="actual_physical_reads"><value>0</value></data><data name="actual_page_server_reads"><value>0</value></data><data name="actual_ra_reads"><value>0</value></data><data name="actual_page_server_ra_reads"><value>0</value></data><data name="actual_writes"><value>0</value></data><data name="hpc_reported"><value>false</value></data><data name="hpc_row_count"><value>0</value></data><data name="hpc_kernel_elapsed_us"><value>0</value></data><data name="hpc_host_device_bytes"><value>0</value></data><data name="hpc_device_host_bytes"><value>0</value></data></event>)XML";

// Auto-stats: an internal ADHOC statement whose object_id is a hash.
const char* kStatManSample = R"XML(<event name="sp_statement_completed" package="sqlserver" timestamp="2026-11-10T03:53:54.532Z"><data name="source_database_id"><value>2</value></data><data name="object_id"><value>867568074</value></data><data name="object_type"><value>20801</value><text><![CDATA[ADHOC]]></text></data><data name="duration"><value>262177</value></data><data name="cpu_time"><value>266000</value></data><data name="page_server_reads"><value>0</value></data><data name="physical_reads"><value>0</value></data><data name="logical_reads"><value>659</value></data><data name="writes"><value>0</value></data><data name="spills"><value>0</value></data><data name="row_count"><value>0</value></data><data name="last_row_count"><value>1</value></data><data name="nest_level"><value>3</value></data><data name="line_number"><value>1</value></data><data name="offset"><value>0</value></data><data name="offset_end"><value>582</value></data><data name="object_name"><value><![CDATA[]]></value></data><data name="statement"><value><![CDATA[SELECT StatMan([SC0]) FROM (SELECT TOP 100 PERCENT [WorkCode] AS [SC0] FROM [dbo].[#WCCache_WorkCodes__________________________________________________________________________________________________0000000485C6] WITH (READUNCOMMITTED)  ORDER BY [SC0] ) AS _MS_UPDSTATS_TBL  OPTION (MAXDOP 1)]]></value></data><action name="plan_handle" package="sqlserver"><value>06000200ca09b6331046640975030000010000004e0000000000000000000000000000000000000000000000</value></action></event>)XML";

std::string with_value(std::string xml, const std::string& name, const std::string& value) {
    const std::string head = "<data name=\"" + name + "\"><value>";
    const size_t at = xml.find(head);
    CHECK(at != std::string::npos);
    const size_t begin = at + head.size();
    return xml.replace(begin, xml.find("</value>", begin) - begin, value);
}

// Operator counters must stay apart from the statement figures.
void check_profile_events() {
    // The sample's zero counters get distinct values, so a swapped column shows.
    std::string profile = kThreadProfileSample;
    profile = with_value(profile, "actual_rewinds", "2");
    profile = with_value(profile, "actual_logical_reads", "11");
    profile = with_value(profile, "actual_physical_reads", "12");
    profile = with_value(profile, "actual_page_server_reads", "99");
    profile = with_value(profile, "actual_ra_reads", "13");
    profile = with_value(profile, "actual_page_server_ra_reads", "98");
    profile = with_value(profile, "actual_writes", "14");
    const std::string sp = with_value(kSpStatementSample, "spills", "3");
    const auto events = xesession::parse_event_xml(profile + "\n" + sp + "\n" + kSqlStatementSample + "\n" +
                                                   kStatManSample);
    CHECK(events.size() == 4);

    const auto& p = events[0];
    CHECK(p.name == "query_thread_profile" && p.op.has_value());
    const xesession::OperatorProfile& op = *p.op;
    CHECK(op.node_id == 6 && op.thread_id == 5);
    CHECK(op.cpu_us == 16914 && op.elapsed_us == 62701);
    CHECK(op.estimated_rows == 74623 && op.actual_rows == 856382);
    CHECK(op.rewinds == 2 && op.rebinds == 1 && op.batches == 961);
    CHECK(op.execution_mode == "Batch");
    CHECK(op.logical_reads == 11 && op.physical_reads == 12 && op.read_aheads == 13 && op.writes == 14);
    // Operator time is not statement time.
    CHECK(p.cpu_us == 0 && p.duration_us == 0 && p.logical_reads == 0 && p.writes == 0 &&
          p.row_count == 0);

    const auto& s = events[1];
    CHECK(s.name == "sp_statement_completed" && !s.op);
    CHECK(s.object_id == 1474102567 && s.object_name.empty());
    CHECK(s.object_type == 8272 && s.object_type_name == "PROC");
    CHECK(s.duration_us == 18 && s.cpu_us == 0 && s.logical_reads == 1);
    CHECK(s.spills == 3 && s.row_count == 0 && s.last_row_count == 1);
    CHECK(s.nest_level == 2 && s.line_number == 1118);
    CHECK(s.offset_bytes == 119586 && s.offset_end_bytes == 120500);
    CHECK(s.statement.rfind("FETCH NEXT FROM details_cursor ", 0) == 0);
    CHECK(s.plan_handle == "050007002705dd5720b6c2389803000001000000000000000000000000000000000000000000000000000000");

    const auto& q = events[2];
    CHECK(q.name == "sql_statement_completed" && !q.op);
    CHECK(q.duration_us == 125705117 && q.cpu_us == 410386000);
    CHECK(q.physical_reads == 3252016 && q.logical_reads == 74060483 && q.writes == 63046);
    CHECK(q.spills == 0 && q.row_count == 0 && q.last_row_count == 5);
    CHECK(q.line_number == 6 && q.offset_bytes == 1678 && q.offset_end_bytes == 1878);
    CHECK(q.object_id == 0 && q.nest_level == 0);
    CHECK(q.object_type == 0 && q.object_type_name.empty());  // the batch's: no object_type column
    CHECK(q.statement == "EXEC [dbo].[LRPGENUPD.ProcessJob] @JobID = 999999, @GenerateWorkflow = 1, "
                         "@MaxLicenseRequests = 10000");
    // parameterized_plan_handle (empty here) is a different column.
    CHECK(q.plan_handle == "0600070042467d1220b758181703000001000000000000000000000000000000000000000000000000000000");

    const auto& m = events[3];
    CHECK(m.name == "sp_statement_completed" && m.object_type == 20801 && m.object_type_name == "ADHOC");
    CHECK(m.object_id == 867568074 && m.nest_level == 3 && m.row_count == 0);
    CHECK(m.statement.rfind("SELECT StatMan([SC0])", 0) == 0);
    std::printf("  profile events OK\n");
}

// Profile run: every event carries the target-session predicate; operator records only identity.
void check_profile_ddl() {
    using F = xesession::ServerFilter;
    {
        FakeConn conn;
        xesession::XeSession session(conn, options_with_prefix());
        session.start();
        const std::string& ddl = conn.executed[2];
        CHECK(!contains(ddl, "sql_statement_completed") && !contains(ddl, "query_thread_profile"));
        CHECK(!contains(ddl, "plan_handle") && !contains(ddl, "sqlserver.session_id = "));
        CHECK(contains(event_clause(ddl, "sqlserver.sp_statement_completed"), "(ACTION (sqlserver.sql_text, "));
    }
    {
        // Without the batch text on statements, request completions keep it.
        auto options = options_with_prefix();
        options.sql_text_action = false;
        FakeConn conn;
        xesession::XeSession session(conn, options);
        session.start();
        const std::string& ddl = conn.executed[2];
        CHECK(contains(event_clause(ddl, "sqlserver.rpc_completed"), "(ACTION (sqlserver.sql_text, "));
        CHECK(contains(event_clause(ddl, "sqlserver.sql_batch_completed"), "(ACTION (sqlserver.sql_text, "));
        CHECK(!contains(event_clause(ddl, "sqlserver.sp_statement_completed"), "sqlserver.sql_text"));
    }
    auto options = options_with_prefix();
    options.owner_prefix = "calliper_profile_";
    options.target_session_id = 64;
    options.rpc_completed = false;
    options.sql_batch_completed = false;
    options.query_post_execution_showplan = false;
    options.sql_statement_completed = true;
    options.query_thread_profile = true;
    options.plan_handle = true;
    options.sql_text_action = false;
    options.filters = {{F::Field::Database, F::Op::Equals, {"Sales"}}};
    FakeConn conn;
    xesession::XeSession session(conn, options);
    session.start();
    const std::string& ddl = conn.executed[2];
    CHECK(!contains(ddl, "sqlserver.rpc_completed") && !contains(ddl, "sqlserver.login"));
    const std::string database = "sqlserver.like_i_sql_unicode_string(sqlserver.database_name, N'Sales')";
    for (const char* event : {"sqlserver.sp_statement_completed", "sqlserver.sql_statement_completed"}) {
        const std::string clause = event_clause(ddl, event);
        CHECK(contains(clause, "(ACTION (sqlserver.database_name, ") && !contains(clause, "sqlserver.sql_text"));
        CHECK(contains(clause, ", sqlserver.plan_handle)"));
        CHECK(contains(clause, "package0.event_sequence"));
        CHECK(contains(clause, "WHERE (sqlserver.session_id = 64 AND sqlserver.session_id <> 87 AND " + database));
    }
    const std::string profile = event_clause(ddl, "sqlserver.query_thread_profile");
    CHECK(contains(profile, "(ACTION (sqlserver.session_id, sqlserver.request_id, package0.event_sequence) "
                            "WHERE (sqlserver.session_id = 64 AND sqlserver.session_id <> 87))"));
    CHECK(contains(event_clause(ddl, "sqlos.wait_info"), "sqlserver.session_id = 64 AND "));
    std::printf("  profile DDL OK\n");
}

// drain() reads past max_events_per_poll; keep_going() can stop early, leaving the rest unread.
void check_drain() {
    const std::string file = "C:\\Log\\" + xesession::event_file_base("calliper_live_", "dev_admin", 1) +
                             "_0_134355073000000001.xel";
    FileModel model;
    for (const auto& [offset, sequence] : std::vector<std::pair<int64_t, int64_t>>{
             {4096, 1}, {4096, 2}, {8192, 3}, {8192, 4}, {12288, 5}, {12288, 6}, {16384, 7}})
        model.events.push_back({file, offset,
            "<event name=\"sp_statement_completed\" package=\"sqlserver\">"
            "<action name=\"event_sequence\" package=\"package0\"><value>" + std::to_string(sequence) +
            "</value></action></event>"});
    auto options = options_with_prefix();
    options.max_events_per_poll = 3;
    {
        FakeConn conn;
        conn.model = &model;
        conn.target_data = "<EventFileTarget><File name=\"" + file + "\"/></EventFileTarget>";
        xesession::XeSession session(conn, options);
        session.start();
        const size_t before = conn.executed.size();
        int asked = 0;
        CHECK(sequences_are(session.drain([&] { ++asked; return true; }), 1, 7));
        CHECK(asked == 3);  // before each batch after the first, while behind
        CHECK(contains(conn.executed[before], "STATE = STOP"));
        CHECK(contains(conn.executed.back(), "DROP EVENT SESSION"));
        CHECK(!session.is_running() && session.events_unread() == 0 && session.events_lost() == 0);
        CHECK(session.drain([] { return true; }).empty());  // already finished
    }
    {
        FakeConn conn;
        conn.model = &model;
        conn.target_data = "<EventFileTarget><File name=\"" + file + "\"/></EventFileTarget>";
        conn.remaining = 3;
        xesession::XeSession session(conn, options);
        session.start();
        int asked = 0;
        CHECK(sequences_are(session.drain([&] { return ++asked < 2; }), 1, 4));  // cancelled
        CHECK(asked == 2 && session.events_unread() == 3 && !session.is_running());
        CHECK(contains(conn.executed.back(), "DROP EVENT SESSION"));
    }
    std::printf("  drain OK\n");
}

}  // namespace

int main() {
    std::printf("libxesession smoke test\n");
    check_event_dispatch();
    check_xml_typed_value();
    check_session_lifecycle();
    check_poll_event_files();
    check_session_ddl();
    check_event_file_names();
    check_finish_reads_flushed_events();
    check_bounded_batches();
    check_compressed_reads();
    check_rollover_during_reads();
    check_parallel_reads();
    check_server_filters();
    check_live_filter_change();
    check_profile_events();
    check_profile_ddl();
    check_drain();
    std::printf("PASS\n");
    return 0;
}
