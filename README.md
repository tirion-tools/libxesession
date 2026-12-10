# libxesession

SQL Server Extended Events session driver and event XML parser (C++20, zero external dependencies). Builds `CREATE EVENT SESSION` DDL with server-side filters, polls `event_file` targets incrementally without duplicates, tracks dropped events, and parses payloads into typed structs. Maintained by [Tirion](https://tirion.tools) for [Calliper](https://github.com/tirion-tools/calliper).

## Supported events

- `sp_statement_completed` and `sql_statement_completed`
- `sql_batch_completed` and `rpc_completed`
- `query_post_execution_showplan` and `query_thread_profile`
- `sqlos.wait_info` and `login` (for logon-trigger statements)

## Usage

Implement the three-method `xesession::IConn` adapter over your SQL Server connection driver, then start and poll a session:

```cpp
#include <xesession/xesession.hpp>

xesession::XeSessionOptions options;
options.owner_prefix = "myapp_live_";
options.gunzip = [](std::string_view gz) { return my_gunzip(gz); }; // optional COMPRESS() support

xesession::XeSession session{my_conn, options};
session.start();
while (running) {
    for (const auto& e : session.poll()) { /* handle typed event */ }
    if (!session.backlog()) std::this_thread::sleep_for(std::chrono::seconds(2));
}
for (const auto& e : session.finish()) { /* flushed tail events */ }
```

## Build

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build
```

Integrate with CMake via `add_subdirectory(path/to/libxesession)` and link `xesession::xesession`.

## Reference

See [`docs/reference.md`](docs/reference.md) for server-side filtering rules, multi-reader polling, rollover file naming, orphan session cleanup, and the full API table.

## License

MIT ([`LICENSE`](LICENSE)).
