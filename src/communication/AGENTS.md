# src/communication/ — Network Interface Layer

Request interface: the request list, the server's request table, the client half's calls into the server, method/xs callback glue, and the byte-stream transport. Follow [src/AGENTS.md](../AGENTS.md) for build modes and CMake registration. The socket layer below this one is in [src/connection/](../connection/AGENTS.md).

## Key Files

| File | Role |
|------|------|
| `network.h` | `NET_SERVER_REQUEST_LIST` X-macro → `enum net_server_request`; capability flags |
| `network_request_def.hpp` | Server-only `net_request` (`processing_function`, `action_attribute`) and `net_req_act` flags |
| `network_common.cpp` | Request-name array, `get_net_request_name ()` |
| `network_sr.c` | `net_server_init ()` fills `net_Requests[]` (the DBA-only marks and the CDC handlers); `net_server_request ()` dispatches what a connection still sends on the wire and refuses the handshake of an earlier release's client |
| `network_interface_sr.cpp/.h` | The CDC handlers `scdc_*`, the handshake refusal, and the `x*` helpers the client half calls in the process (streams, log pages, callbacks) |
| `network_interface_cl.c/.h` | Client wrappers, usually the worker name without `x` (`tran_server_commit ()` for `xtran_server_commit ()`); a few use a `c` prefix (`csession_*`) (`enter_server ()` → `x*` → `exit_server ()`) |
| `network_callback_cl.cpp/.hpp` | Client method/xs callbacks (`xs_queue_send`, `xs_send_queue`, `xs_pack_and_queue`) |
| `network_callback_sr.cpp/.hpp` | Server method/xs callbacks (`xs_callback_send`, `xs_callback_receive`) |
| `network_histogram.cpp/.hpp` | Per-request histogram (`histo_*` over the server's statistics) |
| `stream_client.c`, `stream_session.cpp`, `stream_handle.cpp` | Byte-stream transport over the `NET_SERVER_STREAM_*` requests (consumer registry: `stream_session.hpp`) |
| `stream_debug_echo.cpp` | Debug echo consumer for the stream transport |

## Build Integration

The `_cl`/`_sr` suffix is only a hint. This table (checked against `cubrid/` and `sa/CMakeLists.txt`) is authoritative. Code that SA mode needs must not go only into a server-only file.

| File | Server (`cubrid/`) | SA (`sa/`) |
|------|:--:|:--:|
| `network_common.cpp` | ✓ | — |
| `network_sr.c` | ✓ | — |
| `network_interface_sr.cpp` | ✓ | — |
| `network_callback_sr.cpp` | ✓ | ✓ |
| `network_interface_cl.c` | ✓ | ✓ |
| `network_callback_cl.cpp` | ✓ | ✓ |
| `network_histogram.cpp` | ✓ | ✓ |
| `stream_client.c` | ✓ | ✓ |
| `stream_session.cpp`, `stream_handle.cpp` | ✓ | ✓ |
| `stream_debug_echo.cpp` | ✓ | ✓ |

## Adding a Server Request

No client of this release sends requests on the wire: a client-half function calls the server's worker in the process
(`enter_server ()` → `xfoo ()` → `exit_server ()`), in `SERVER_MODE` (a fold session) and in `SA_MODE`. A request
number names that call for the request bracket, the per-request statistics and the DBA check. Example names: request
`NET_SERVER_FOO`, client `foo`, worker `xfoo`.

1. `network.h`: append `NET_SERVER_REQUEST_ITEM(NET_SERVER_FOO)` at the **end** of `NET_SERVER_REQUEST_LIST`, so the
   numbers of the requests that remain on the wire (CDC) do not move. `NET_SERVER_PING_WITH_HANDSHAKE = 999` is fixed:
   it is the first request of a client of an earlier release, which the server refuses with `ER_NET_DIFFERENT_RELEASE`.
2. Worker: implement `xfoo (THREAD_ENTRY *, ...)` in the owning server module and declare it in
   `src/base/xserver_interface.h`. It must build into `libcubridsa` as well.
3. Client: implement `foo (...)` (the worker name without `x`) in `network_interface_cl.c` and declare it in
   `network_interface_cl.h`: `enter_server (NET_SERVER_FOO)` → `xfoo ()` → `exit_server ()`, with
   `RETURN_IF_MODIFICATION_REFUSED` for a request that changes the database.
4. A request for a DBA client only: mark it `CHECK_AUTHORIZATION` in `net_server_init ()` (`network_sr.c`) and ask
   `RETURN_IF_AUTHORIZATION_REFUSED` right after `enter_server ()`; `exit_server ()` asserts that the stub asked.
5. Build `libcubrid` and `libcubridsa`, and verify through a fold session (csql or a driver through a broker).
