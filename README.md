# brolink

[![CI](https://github.com/wlejon/brolink/actions/workflows/ci.yml/badge.svg)](https://github.com/wlejon/brolink/actions/workflows/ci.yml)

Local IPC and SSH transport library in C++20 for [Bro ecosystem](https://github.com/wlejon/bro/blob/main/docs/ecosystem.md) services (`bromux`, `broremote`, and `bro`'s `bro-ctl` / `src/platform/control_socket.cpp`). Uses platform APIs only with zero external dependencies.

Provides length-prefixed wire framing, per-user local listeners with peer-credential checks, blocking byte streams, an `ssh host <tool> proxy` relay, and multi-lane sessions.

## Quick Start

```cpp
#include <brolink/paths.h>
#include <brolink/stream.h>
#include <brolink/wire.h>

std::string err;
std::string addr = brolink::local_address("myapp", "default", &err);
if (auto stream = brolink::connect_local(addr, &err)) {
    brolink::wire::Writer w;
    w.u32(1);
    w.str("hello");
    stream->write(brolink::wire::make_message(0x0001, w.data()));
}
```

## Components

| Header | Summary |
|--------|---------|
| `brolink/wire.h` | Bounds-checked `Writer` / `Reader` (LE fixed-width, LEB128 `varint`, zigzag `svarint`, `f32`, `str`, `bytes`), `frame_message`, `make_message`, and `MessageSplitter` (u32 length + u16 type). |
| `brolink/paths.h` | `local_address(app, name)`, `list_local(app)`, `runtime_dir(app)`, `valid_name`, `current_executable`, `current_pid`, `unix_time_ms`. |
| `brolink/peer.h` | Peer process inspection (`ProcessOrigin`, `describe_process`, `current_user`), reporting peer PID, login user, and SSH session origin (`SSH_CONNECTION` on Linux) for audit/sender identification. |
| `brolink/loop.h` | Server `EventLoop` + `LoopHandler`: nonblocking listener and connections, callbacks on `run_once` thread, queued writes, `pending_output` for flow control, and thread-safe `wake()`. |
| `brolink/stream.h` | Blocking `Stream` (`read`, `write`, `shutdown` from any thread), `connect_local`, `spawn_stream`, `stdio_stream`, `spawn_detached`, and `Process`. |
| `brolink/proxy.h` | `run_proxy` / `relay` (stdio to local server), raw pty mode for `ssh -tt` with a ready marker, and client-side `await_ready`. |
| `brolink/lanes.h` | 32-byte CSPRNG `Token`, `Grant` / `Join` bodies, and `Registry` tracking sessions, control lanes, and named lanes. |
| `brolink/random.h` | `random_bytes` via `getrandom`, `arc4random_buf`, or `BCryptGenRandom`. |

## Transport

- **Linux & macOS**: Unix socket at `$XDG_RUNTIME_DIR/<app>/<name>.sock` (fallback `${TMPDIR:-/tmp}/<app>-<uid>/`) in a private `0700` directory with socket mode `0600`.
- **Crash recovery & auth (POSIX)**: A `<socket>.lock` file held with `flock` owns the address so crashed sockets are reclaimed. Both peers verify each other's UID via `SO_PEERCRED` / `getpeereid`.
- **Windows**: Named pipe `\\.\pipe\<app>-<user SID>-<name>` using `FILE_FLAG_FIRST_PIPE_INSTANCE`, `PIPE_REJECT_REMOTE_CLIENTS`, a user-SID-only DACL, and IOCP overlapped I/O. Clients reject pipes owned by another user.
- **Remote (SSH)**: `ssh host <tool> proxy` relays raw protocol bytes end to end. With `ssh -tt` (enabling `TCP_NODELAY`), pty mode puts the terminal in raw binary mode and emits a ready marker consumed by `await_ready`.

## Lanes

A session groups independent byte streams so traffic on one lane never blocks another (e.g., viewer input never queues behind video):

- **Control lane & grant**: The first connection becomes the control lane and receives a `Grant` containing a session ID and a 32-byte OS CSPRNG token.
- **Joining named lanes**: Additional connections send the token in a `Join` as their first message to attach as a named lane, over any transport (a second local socket or a second `ssh ... proxy`).
- **Lifecycle & neutrality**: Each lane name joins at most once per session, and all lanes close when the control lane ends. `Grant` and `Join` are plain bodies embedded in the app's own message types.

## Building

```bash
# Linux / macOS (Ninja)
cmake -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-release
ctest --test-dir build-release --output-on-failure

# Windows (MSVC / Visual Studio 2022)
cmake -B build
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

### Embedding in CMake

Add brolink as a sibling checkout (or use `bro_dependency(brolink ...)` in Bro projects) and link `brolink` (or `brolink::brolink`):

```cmake
add_subdirectory(../brolink brolink)
target_link_libraries(my_service PRIVATE brolink::brolink)
```

Option: `BROLINK_BUILD_TESTS` (default `ON`, but tests are only configured and registered when `brolink` is the top-level CMake project).

## License

MIT; see [LICENSE](LICENSE).
