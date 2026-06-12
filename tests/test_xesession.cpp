// Parser smoke test. No live SQL Server.

#include "xesession/xesession.hpp"

#include <cassert>
#include <cstdio>
#include <string>

namespace {

// Three events covering the three dispatch paths the parser cares
// about. Numbers chosen so an off-by-one is visible.
const char* kRingBufferXml = R"XML(
<RingBufferTarget totalEventsProcessed="3" eventCount="3" droppedCount="0">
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
</RingBufferTarget>
)XML";

void check_total_processed() {
    int64_t total =
        xesession::parse_ring_buffer_total_processed(kRingBufferXml);
    assert(total == 3 && "totalEventsProcessed attribute");
    std::printf("  total_processed: %lld OK\n", static_cast<long long>(total));
}

void check_event_dispatch() {
    auto events = xesession::parse_ring_buffer_xml(kRingBufferXml);
    assert(events.size() == 3 && "three events parsed");

    // sp_statement_completed: every column.
    const auto& s = events[0];
    assert(s.name == "sp_statement_completed");
    assert(s.cpu_us == 1234);
    assert(s.duration_us == 5678);
    assert(s.logical_reads == 42);
    assert(s.row_count == 7);
    assert(s.object_id == 987654321);
    assert(s.object_name == "dbo.MyProc");
    assert(s.nest_level == 2);
    assert(s.line_number == 15);
    assert(s.offset_bytes == 120);
    assert(s.offset_end_bytes == 240);
    assert(s.statement == "SELECT TOP 1 col FROM t");
    assert(s.sql_text == "EXEC dbo.MyProc @p=1");
    assert(s.database_name == "MyDb");
    assert(s.username == "CORP\\arun");
    assert(s.client_hostname == "WS-ARUN01");
    assert(s.client_app_name == "SSMS 19.3");
    assert(s.session_id == 87);

    // query_post_execution_showplan: XML entity decoding.
    const auto& p = events[1];
    assert(p.name == "query_post_execution_showplan");
    assert(p.showplan_xml == R"(<ShowPlanXML xmlns="x"></ShowPlanXML>)");

    const auto& w = events[2];
    assert(w.name == "wait_info");
    assert(w.wait_type == "PAGEIOLATCH_SH");
    assert(w.duration_us == 2500);
    assert(w.signal_duration_us == 40);
    assert(w.opcode == "End");

    std::printf("  parsed %zu events OK\n", events.size());
}

}  // namespace

int main() {
    std::printf("libxesession smoke test\n");
    check_total_processed();
    check_event_dispatch();
    std::printf("PASS\n");
    return 0;
}
