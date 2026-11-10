#pragma once

// Drive a SQL Server Extended Events session. Build the
// CREATE/ALTER/DROP DDL, read the session's event files incrementally, parse the
// payload into typed XeEvent. Caller passes an IConn implementation
// so the library stays decoupled from any specific ODBC wrapper.
// MIT.

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace xesession {

// Host-provided connection surface.
class IConn {
public:
    virtual ~IConn() = default;
    virtual void exec(const std::string& sql) = 0;
    virtual std::string exec_scalar_text(const std::string& sql) = 0;
    // Every column of every row of every result set as text, row-major.
    // varbinary columns as "0x" followed by hex digits.
    virtual std::vector<std::string> exec_text_rows(const std::string& sql) = 0;
};

// One query_thread_profile event: one operator on one thread, written when the query ends.
struct OperatorProfile {
    uint32_t node_id   = 0;  // the plan's RelOp NodeId
    uint32_t thread_id = 0;
    uint64_t actual_rows    = 0;
    uint64_t estimated_rows = 0;
    uint64_t cpu_us         = 0;  // cpu_time_us
    uint64_t elapsed_us     = 0;  // total_time_us
    uint64_t logical_reads  = 0;
    uint64_t physical_reads = 0;
    uint64_t read_aheads    = 0;  // actual_ra_reads
    uint64_t writes         = 0;
    uint64_t rebinds        = 0;
    uint64_t rewinds        = 0;
    uint64_t batches        = 0;
    std::string execution_mode;   // "Row" or "Batch"
};

// One parsed event from the session's event file. Field set varies by event;
// unset fields stay at their defaults.
struct XeEvent {
    std::string name;
    std::string timestamp;       // ISO-8601 UTC

    // The four completions; XE already reports these in microseconds.
    int64_t cpu_us         = 0;
    int64_t duration_us    = 0;
    int64_t logical_reads  = 0;
    int64_t physical_reads = 0;
    int64_t writes         = 0;
    int64_t row_count      = 0;
    int64_t last_row_count = 0;  // statement completions: rows of the last result
    int64_t spills         = 0;  // statement completions: pages spilled to tempdb
    std::string statement;
    std::string sql_text;        // batch text via action
    std::string database_name;
    int64_t database_id    = 0;

    // Hex digits as sent, without "0x"; empty when absent.
    std::string plan_handle;

    // query_thread_profile only; its times stay here, cpu_us/duration_us stay 0.
    std::optional<OperatorProfile> op;

    // query_post_execution_showplan. A well-formed ShowPlanXML document:
    // the server's nested markup verbatim, or decoded escaped text/CDATA.
    std::string showplan_xml;

    // wait_info
    std::string wait_type;
    int64_t signal_duration_us = 0;
    std::string opcode;          // "Begin" or "End"

    // Native columns on sp_statement_completed and
    // query_post_execution_showplan. Source the "at: object" header.
    int64_t  object_id        = 0;
    std::string object_name;
    int32_t  nest_level       = 0;
    int32_t  line_number      = 0;
    int64_t  offset_bytes     = 0;
    int64_t  offset_end_bytes = 0;
    // e.g. 8272 "PROC", 20801 "ADHOC" (dynamic SQL, auto-stats: object_id is a hash).
    // 0 and empty for sql_statement_completed, which lacks the column.
    int32_t  object_type      = 0;
    std::string object_type_name;

    // Per-event identity actions added in v1.3. username / hostname /
    // app come off sqlserver.username, sqlserver.client_hostname,
    // sqlserver.client_app_name. session_id off sqlserver.session_id -
    // request_id and event_sequence distinguish concurrent/repeated executions.
    std::string username;
    std::string client_hostname;
    std::string client_app_name;
    int64_t session_id = 0;
    int64_t request_id = -1;
    int64_t event_sequence = -1;
};

// One server-side filter: the session records an event only when every
// filter passes (AND); In / NotIn match any of their values (OR). A filter
// applies to the events that carry its field and lets the others through,
// as Profiler's column filters do:
//   Login, Host, App             every event
//   Database                     every event but query_thread_profile
//   Text (statement text)        every event but login and query_thread_profile
//   Object                       rpc_completed, sp_statement_completed, showplan
//   Duration, Cpu                the four completions and showplan
//   Reads, Writes, Rows          the four completions
struct ServerFilter {
    enum class Field : std::uint8_t {
        Login, Host, App, Database, Text, Object,      // text
        Duration, Cpu, Reads, Writes, Rows,            // numeric
    };
    enum class Op : std::uint8_t {
        Equals, NotEquals, Contains, NotContains, StartsWith, EndsWith, In, NotIn,  // text
        Lt, Le, Gt, Ge, Eq, Ne, Between,                                            // numeric
    };
    Field field = Field::Text;
    Op op = Op::Contains;
    std::vector<std::string> values;  // text ops: one value; In / NotIn: one or more
    std::int64_t number = 0;          // numeric ops; Between: number..number_b, inclusive
    std::int64_t number_b = 0;
};

// Why `filter` cannot run at the server (text op on a numeric field, empty
// or missing value, negative number, reversed Between); empty when it can.
std::string server_filter_error(const ServerFilter& filter);

struct XeSessionOptions {
    // Server-wide sessions are named prefix + "<spid>_<login time digits>" of
    // the owning connection, so concurrent captures never collide. A session
    // whose owner connection no longer exists is an orphan (its capture
    // crashed or was killed) and is dropped by the next start on that server.
    // Required: the prefix must be unique to the calling application
    // (letters, digits and '_', at most 64 characters); start() rejects
    // an empty or invalid one.
    std::string owner_prefix;

    bool query_post_execution_showplan = true;
    bool rpc_completed                 = true;
    bool sql_batch_completed           = true;
    bool sp_statement_completed        = true;
    bool sql_statement_completed       = false;  // statements of ad hoc batches
    // Lightweight profiling; on a busy server, pair with target_session_id.
    bool query_thread_profile          = false;
    bool wait_info                     = true;

    // Adds sqlserver.plan_handle to the statement completions.
    bool plan_handle = false;

    // sqlserver.sql_text on statement completions; costly when only statements matter.
    bool sql_text_action = true;

    // Records only this session, on top of the filters.
    std::optional<int> target_session_id;

    // wait_info filter in microseconds. Anything lower floods the capture.
    int64_t wait_info_min_us = 1000;

    int dispatch_latency_s = 5;

    // Server-side filters, applied to the events that carry their field.
    // Values are SQL-quoted, so user input cannot break out of the DDL.
    std::vector<ServerFilter> filters;

    // When true, sets EVENT_RETENTION_MODE = NO_EVENT_LOSS. Default
    // false matches v1.2 (ALLOW_SINGLE_EVENT_LOSS) - no_event_loss
    // back-pressures workloads and is opt-in for completeness-critical
    // audits.
    bool no_event_loss = false;

    // Most events one poll() or finish() reads. A backlog on a busy server
    // is read in batches of this size, so memory stays bounded; backlog()
    // tells the caller to poll again at once. A block of the event file
    // larger than this is still read whole.
    int max_events_per_poll = 2000;

    // Decompresses one gzip member (RFC 1952), throwing on bad input; called
    // from several threads at once while reading in parallel. When set and
    // the server is SQL Server 2016 or later, event data is read COMPRESS()ed:
    // 3.5-8x less network traffic for more server CPU (measured on SQL Server
    // 2019: about 0.15 ms per event, against 0.02 ms for a plain read).
    std::function<std::string(std::string_view)> gunzip;

    // Opens one more connection with the capture's login, whose application
    // name (connection string APP) is `application_name`; every event of the
    // session excludes that application. When set, a poll() that follows a
    // poll with a backlog reads up to max_readers batches at once, one per
    // connection (the session's own plus readers it opens); once caught up it
    // closes them again. Measured reading finished files on SQL Server 2019
    // over a VPN with COMPRESS: 1 connection 3,100 events/s, 4 about 9,300,
    // 8 about 14,400; following a busy live capture, about 2x one connection.
    std::function<std::unique_ptr<IConn>(const std::string& application_name)> open_reader;
    int max_readers = 8;
};

class XeSession {
public:
    XeSession(IConn& conn, XeSessionOptions opts);
    ~XeSession();
    XeSession(const XeSession&) = delete;
    XeSession& operator=(const XeSession&) = delete;

    // Creates and starts a new server session; poll() and events_lost()
    // count from zero. Events go to event files in SQL Server's log folder
    // shared by this login's captures, one family per capture running at
    // the same time (see event_file_base): each capture reuses what SQL
    // Server's rollover left of the previous one, so a family never holds
    // more than 4 files of 32 MB. Reading the files needs VIEW SERVER STATE.
    void start();

    // Replaces the server-side filters. On a running session every event is
    // dropped and added back with the new predicates (SQL Server cannot
    // alter a predicate in place): events in between are not recorded, the
    // session keeps running and event_sequence continues. Throws
    // std::invalid_argument, changing nothing, when a filter cannot run at
    // the server; when SQL Server refuses the new predicates the previous
    // ones are put back and the error is rethrown.
    void set_filters(std::vector<ServerFilter> filters);

    // Returns each event written since the previous poll exactly once, in
    // event_sequence order. Reads continue from the last file offset read;
    // event_sequence (every event of the session carries it) guards against
    // re-reads, so an overlapping read never repeats an event. Reads at most
    // options().max_events_per_poll events (whole file blocks only).
    std::vector<XeEvent> poll();

    // True when the last poll() stopped at max_events_per_poll with more
    // events waiting in the files.
    bool backlog() const { return backlog_; }

    // Connections the last poll() read on (1, or more while catching up).
    int readers() const { return readers_active_; }

    // While backlog(): how far behind the server the newest event read so
    // far is, in milliseconds, from the server clock read at start(); -1
    // when unknown or not behind.
    int64_t ms_behind() const;

    // Events missing from the event_sequence series delivered so far:
    // dropped by SQL Server under load (ALLOW_SINGLE_EVENT_LOSS) or rolled
    // out of the files before a poll read them. Cumulative since start().
    int64_t events_lost() const { return events_lost_; }

    // The capture's file family on the server, as a path pattern
    // ("...\\<event_file_base>_*.xel"); empty until SQL Server reports the
    // file. The files stay after stop() (T-SQL cannot delete them); the next
    // capture by the same login reuses and caps them. poll() reads only the
    // files this session created.
    const std::string& event_file_pattern() const { return file_pattern_; }

    // Stops the session, which flushes SQL Server's buffers to the files,
    // returns the events that were not yet read, at most one poll()'s worth,
    // then drops the session. A reader still behind the server stops here:
    // events_unread() counts what it left. Read errors propagate (the
    // session is still dropped).
    std::vector<XeEvent> finish();

    // finish() that keeps polling past the stop until no backlog remains or
    // keep_going() returns false; the rest is counted in events_unread().
    std::vector<XeEvent> drain(const std::function<bool()>& keep_going);

    // Events still in the files when finish() or drain() stopped reading. Not part of
    // events_lost(): SQL Server recorded them; the capture did not read them.
    int64_t events_unread() const { return events_unread_; }

    // Abandons the session without reading further. Idempotent.
    void stop();

    bool is_running() const { return running_; }
    const XeSessionOptions& options() const { return opts_; }
    // The server-side session name; empty until start() succeeds.
    const std::string& name() const { return name_; }

private:
    // `limit` is "TOP (n) " or empty; `only` extra WHERE conditions.
    std::vector<std::string> read_files(const std::string& from, const std::string& limit,
                                        const std::string& only = {});
    // One batch on the session's connection: rows (event, file, offset),
    // whole blocks only. Updates the read position and backlog_.
    std::string read_batch();
    // Up to max_readers batches at once; false when it cannot (the caller
    // then reads one batch). Updates the read position and backlog_.
    bool read_parallel(std::string& events);
    std::string event_text(const std::string& cell) const;
    std::set<int> used_file_slots(const std::string& prefix, const std::string& login);
    // One (event name, "ADD EVENT ..." clause) per collected event.
    std::vector<std::pair<std::string, std::string>> event_clauses() const;
    void discover_file_pattern();

    IConn& conn_;
    std::vector<std::unique_ptr<IConn>> readers_;  // opened by opts_.open_reader
    XeSessionOptions opts_;
    std::string name_;
    std::string reader_app_;     // application name of parallel readers, excluded from events
    std::string owner_session_id_;  // the capturing connection, excluded from every event
    std::string file_base_;      // event file name without ".xel"
    std::string since_;          // file-name ticks at start: older files are not ours
    bool running_ = false;
    std::string file_pattern_;
    std::string last_file_;      // file and offset of the last block read
    std::string last_offset_;
    int64_t last_sequence_ = 0;  // highest event_sequence delivered
    bool backlog_ = false;
    bool compressed_ = false;    // event data read as COMPRESS(event_data)
    int readers_active_ = 1;
    int64_t events_lost_ = 0;
    int64_t events_unread_ = 0;
    int64_t start_server_ms_ = 0;  // server UTC at start, Unix ms
    int64_t start_local_ms_ = 0;   // local UTC at the same moment, Unix ms
    int64_t newest_event_ms_ = -1; // timestamp of the newest event delivered
};

// Exposed for tests: T-SQL that drops every owner-scoped session with
// `prefix` whose owning connection no longer exists. Runs only with VIEW
// SERVER STATE; without it other users' connections are invisible and every
// session would look orphaned. Names outside the owner format are never touched.
std::string orphan_sweep_sql(const std::string& prefix);

// The event file name (without ".xel") of `login`'s captures in `slot`
// (1 = the first capture running for that login): `prefix`, the lowercased
// login reduced to [a-z0-9_] (at most 32 characters), an 8-digit hash of the
// lowercased login, then "_s<slot>". Safe as a Windows file name.
std::string event_file_base(const std::string& prefix, const std::string& login, int slot);

// UTC creation time ("yyyy-mm-dd hh:mi:ss") of the running XE session named
// `session_name`, or empty when none is running. Read-only: the session is
// never touched. Errors from `conn` propagate.
std::string session_started_utc(IConn& conn, const std::string& session_name);

// Exposed for tests so the parser can run without a live SQL Server: every
// <event> element in `xml`, in document order.
std::vector<XeEvent> parse_event_xml(const std::string& xml);

}  // namespace xesession
