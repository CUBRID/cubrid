# src/communication/ — Network Interface Layer

Client/server request interface: the request list, the server dispatch table, request packing and unpacking, method/xs callback glue, and the byte-stream transport. Follow [src/AGENTS.md](../AGENTS.md) for build modes and CMake registration. The socket layer below this one is in [src/connection/](../connection/AGENTS.md).

## Key Files

| File | Role |
|------|------|
| `network.h` | `NET_SERVER_REQUEST_LIST` X-macro → `enum net_server_request`; capability flags |
| `network_request_def.hpp` | Server-only `net_request` (`processing_function`, `action_attribute`, `min_request_size`) and `net_req_act` flags |
| `network_common.cpp` | Request-name array, `get_net_request_name ()` |
| `network_sr.c` | `net_server_init ()` fills `net_Requests[]`; `net_server_request ()` dispatches |
| `network_interface_sr.cpp/.h` | Server handlers `s*` (unpack, call `x*`, reply) |
| `network_cl.c/.h` | Client send primitives (`net_client_request*`), capability checks |
| `network_interface_cl.c/.h` | Client wrappers, usually the worker name without `x` (`tran_server_commit ()` for `xtran_server_commit ()`); a few use a `c` prefix (`csession_*`) (CS: pack and send; SA: direct call) |
| `network_callback_cl.cpp/.hpp` | Client method/xs callbacks (`xs_queue_send`, `xs_send_queue`, `xs_pack_and_queue`) |
| `network_callback_sr.cpp/.hpp` | Server method/xs callbacks (`xs_callback_send`, `xs_callback_receive`) |
| `network_histogram.cpp/.hpp` | Client per-request histogram (`net_histo_ctx`) |
| `stream_client.c`, `stream_session.cpp`, `stream_handle.cpp` | Byte-stream transport over the `NET_SERVER_STREAM_*` requests (consumer registry: `stream_session.hpp`) |
| `stream_debug_echo.cpp` | Debug echo consumer for the stream transport |

## Build Integration

The `_cl`/`_sr` suffix is only a hint. This table (checked against `cubrid/`, `cs/`, `sa/CMakeLists.txt`) is authoritative. Code that SA mode needs must not go only into a server-only file.

| File | Server (`cubrid/`) | CS (`cs/`) | SA (`sa/`) |
|------|:--:|:--:|:--:|
| `network_common.cpp` | ✓ | ✓ | — |
| `network_sr.c` | ✓ | — | — |
| `network_interface_sr.cpp` | ✓ | — | — |
| `network_callback_sr.cpp` | ✓ | — | ✓ |
| `network_cl.c` | — | ✓ | — |
| `network_interface_cl.c` | — | ✓ | ✓ |
| `network_callback_cl.cpp` | — | ✓ | ✓ |
| `network_histogram.cpp` | — | ✓ | ✓ |
| `stream_client.c` | — | ✓ | ✓ |
| `stream_session.cpp`, `stream_handle.cpp` | ✓ | — | ✓ |
| `stream_debug_echo.cpp` | ✓ | ✓ | — |

## Adding a Server Request

Example names: request `NET_SERVER_FOO`, client `foo`, server handler `sfoo`, worker `xfoo`.

1. `network.h`: append `NET_SERVER_REQUEST_ITEM(NET_SERVER_FOO)` at the **end** of `NET_SERVER_REQUEST_LIST`. The enum ordinal is the request number sent on the wire. Inserting in the middle renumbers every later request. Clients and servers of different releases may connect when `rel_get_net_compatible ()` (`src/base/release_string.c`) allows it, so existing numbers must not move. `NET_SERVER_PING_WITH_HANDSHAKE = 999` is fixed.
2. Worker: implement `xfoo (THREAD_ENTRY *, ...)` in the owning server module and declare it in `src/base/xserver_interface.h`. It must build into `libcubridsa` as well, because the SA client calls it directly.
3. Server handler: implement `void sfoo (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)` in `network_interface_sr.cpp` and declare it in `network_interface_sr.h`. Copy the unpack and reply pattern of a similar request.
4. Dispatch: in `net_server_init ()` (`network_sr.c`), set `net_Requests[NET_SERVER_FOO].processing_function = sfoo` and, if needed, `action_attribute`. `net_server_request ()` asserts that the function is set. Flags (`net_req_act`):
   - `CHECK_DB_MODIFICATION`: reject the request when the database does not allow modification.
   - `CHECK_AUTHORIZATION`: reject a client that is not DBA (`ER_AU_DBA_ONLY`).
   - `IN_TRANSACTION` / `OUT_TRANSACTION`: set / clear `conn->in_transaction` before / after the handler. An HA server going to standby does not close a connection while it is set.
   - `SET_DIAGNOSTICS_INFO`: set on some entries, but `net_server_request ()` does not read it.
   - Many entries set `IN_TRANSACTION`, and requests that change the database usually add `CHECK_DB_MODIFICATION`. Copy the flags of the closest existing request and have a reason for every difference. Some handlers check authorization themselves.
   - `min_request_size`: the fixed part the handler reads from the start of the request before its first variable-length field (count it in `OR_*_SIZE` terms, up to and including the first length word, and add the padding `or_unpack_int64 ()` and `or_unpack_double ()` skip to align: `DB_ALIGN (<bytes before>, MAX_ALIGNMENT)`, and `or_unpack_ptr ()` to `PTR_ALIGNMENT`). Write counts with the constants the handler loops on, not their values. When the handler reads more only after a field selects a branch, count the branch every client sender takes (`NET_SERVER_REPL_INFO` reads `statement_type` and a string length after a `REPL_INFO_TYPE_SBR` type). When it unpacks fixed-size items while the pointer is before the end of the request, count one whole item: the loop test does not stop a partial first item. `net_server_request ()` rejects a shorter request with `ER_NET_DATASIZE_MISMATCH` and an abort (none for a no-reply request), after the authorization checks and without calling the handler. Leave it 0 when a normal client sends an empty request, when the handler does not read the request, when the handler checks the length itself and replies with an error, or when it unpacks the request with `cubpacking::unpacker`. The value must not exceed what every client sender packs; check each sender. Variable-length parts after it are still the handler's to check (`net_check_request_remaining ()`, `net_check_request_count ()`).
   - `NET_SERVER_PING_WITH_HANDSHAKE` is handled before this check; `server_ping_with_handshake ()` itself checks that the request holds the length word of the release string, and nothing after it.
5. Client: implement `foo (...)` (the worker name without `x`) in `network_interface_cl.c` and declare it in `network_interface_cl.h`, with both branches:
   - `#if defined (CS_MODE)`: pack the arguments, call `net_client_request*` with `NET_SERVER_FOO`, and unpack the reply.
   - `#else` (SA): `enter_server ()` → `xfoo ()` → `exit_server ()`.
6. Build `libcubrid`, `libcubridcs`, and `libcubridsa`. No unit test covers requests; verify end to end with a CS client against a server.

## Changing a Server Request

When a handler changes what it reads before its first variable-length field, or a client sender changes what it packs there, update the request's `min_request_size` in `net_server_init ()` in the same change, under the rule in step 4 above. The handler holds no check of its own that points to the value.
