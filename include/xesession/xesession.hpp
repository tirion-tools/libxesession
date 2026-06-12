#pragma once

// Drive a SQL Server Extended Events session. Build the
// CREATE/ALTER/DROP DDL, poll the ring_buffer target, parse the
// payload into typed XeEvent. Caller passes an IConn implementation
// so the library stays decoupled from any specific ODBC wrapper.
// MIT.

#include <cstdint>
#include <string>
#include <vector>

namespace xesession {

// Host-provided connection surface. Two methods.
class IConn {
public:
    virtual ~IConn() = default;
    virtual void exec(const std::string& sql) = 0;
    virtual std::string exec_scalar_text(const std::string& sql) = 0;
};

// One parsed event from the ring buffer. Field set varies by event;
// unset fields stay at their defaults.
struct XeEvent {
    std::string name;
    std::string timestamp;       // ISO-8601 UTC

    // sp_statement_completed / sql_batch_completed / rpc_completed.
    // Times are microseconds (XE emits them in us already).
    int64_t cpu_us         = 0;
    int64_t duration_us    = 0;
    int64_t logical_reads  = 0;
    int64_t physical_reads = 0;
    int64_t writes         = 0;
    int64_t row_count      = 0;
    std::string statement;
    std::string sql_text;        // batch text via action
    std::string database_name;
    int64_t database_id    = 0;

    // query_post_execution_showplan. Already XML-entity-decoded.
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

    // Per-event identity actions added in v1.3. username / hostname /
    // app come off sqlserver.username, sqlserver.client_hostname,
    // sqlserver.client_app_name. session_id off sqlserver.session_id -
    // currently unused by livesink, reserved for correlation work.
    std::string username;
    std::string client_hostname;
    std::string client_app_name;
    int64_t session_id = 0;
};

struct XeSessionOptions {
    std::string name = "xesession_live";

    bool query_post_execution_showplan = true;
    bool rpc_completed                 = true;
    bool sql_batch_completed           = true;
    bool sp_statement_completed        = true;
    bool wait_info                     = true;

    // wait_info filter in microseconds. Anything lower drowns the
    // ring buffer.
    int64_t wait_info_min_us = 1000;

    int ring_buffer_mb = 64;
    int dispatch_latency_s = 5;

    // Server-side identity predicates added in Calliper v1.3. Folded
    // into the WHERE clause of every completion event the session
    // collects, AND-joined. Empty strings are skipped. SQL-quoted at
    // build time so user-supplied values can't break out of the DDL.
    std::string login_equals;
    std::string hostname_contains;
    std::string app_equals;

    // When true, sets EVENT_RETENTION_MODE = NO_EVENT_LOSS. Default
    // false matches v1.2 (ALLOW_SINGLE_EVENT_LOSS) - no_event_loss
    // back-pressures workloads and is opt-in for completeness-critical
    // audits.
    bool no_event_loss = false;
};

class XeSession {
public:
    XeSession(IConn& conn, XeSessionOptions opts = {});
    ~XeSession();
    XeSession(const XeSession&) = delete;
    XeSession& operator=(const XeSession&) = delete;

    void start();

    // Returns events that landed since the previous poll. Dedup is
    // against `totalEventsProcessed`, not timestamp (events sharing
    // a microsecond aren't strictly time-ordered).
    std::vector<XeEvent> poll();

    // Idempotent.
    void stop();

    bool is_running() const { return running_; }
    const XeSessionOptions& options() const { return opts_; }

private:
    IConn& conn_;
    XeSessionOptions opts_;
    bool running_ = false;
    int64_t last_total_processed_ = 0;
};

// Exposed for tests so the parser can run without a live SQL Server.
int64_t parse_ring_buffer_total_processed(const std::string& xml);
std::vector<XeEvent> parse_ring_buffer_xml(const std::string& xml);

}  // namespace xesession
