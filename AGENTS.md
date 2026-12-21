# brolink: Agent Guide

## Role & API Surface
- **Role**: Zero-dependency C++20 local IPC, wire framing, multi-lane session registry, peer inspection, and SSH stdio proxy relay library using OS APIs only.
- **Namespace**: `brolink` (headers under `include/brolink/`).
- **JS API status**: C++-only (no `<name>_api` target or Bronze bindings).
- **Consumers**: `bro` (`bro-ctl` / `src/platform/control_socket.cpp`), `bromux`, and `broremote`.

## Build & Test
```bash
# Linux / macOS (Ninja)
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 4
ctest --test-dir build --output-on-failure

# Windows (MSVC / Visual Studio 2022)
cmake -B build
cmake --build build --config Release --parallel 4
ctest --test-dir build -C Release --output-on-failure
```
- Tests (`test_wire`, `test_lanes`, `test_link`) include internal watchdogs that fail rather than hang.

## CMake Targets & Options
- **Targets**: `brolink` (alias `brolink::brolink`, static library).
- **Options**:
  - `BROLINK_BUILD_TESTS` (`ON`, gated by `PROJECT_IS_TOP_LEVEL` so tests never build when embedded).

## Dependencies
- Zero sibling or third-party dependencies.
- System: `Threads::Threads` (`PUBLIC`); on Windows, `advapi32` and `bcrypt` (`PRIVATE`).

## Directory Map

| Path | Contents |
|------|----------|
| `include/brolink/` | Public headers (`wire.h`, `paths.h`, `peer.h`, `loop.h`, `stream.h`, `proxy.h`, `lanes.h`, `random.h`). |
| `src/` | Portable framing, lanes, proxy, paths, and cmdline (`*.cpp`); POSIX (`src/posix/`) and Windows IOCP/named-pipe (`src/win/`) backends. |
| `tests/` | `test_wire.cpp`, `test_lanes.cpp`, `test_link.cpp`, and `check.h`. |
| `.github/workflows/ci.yml` | Linux (GCC/Clang), Windows (MSVC), and macOS CI matrix. |

## Invariants
- Keep every source and documentation file strictly under 1,000 lines; decompose oversized files.
- Edit downstream consumers in their standalone sibling checkouts (`../bromux`, `../broremote`, `../bro`), never inside `_deps/<name>-src`.
- Keep `brolink` dependency-free (OS and standard library APIs only).
- Preserve strict local peer authentication: `0700` dir + `0600` socket + `flock` lock + `SO_PEERCRED`/`getpeereid()` on POSIX; `FILE_FLAG_FIRST_PIPE_INSTANCE`, `PIPE_REJECT_REMOTE_CLIENTS`, and user-SID DACL on Windows.
- `describe_process()` in `peer.h` is informational (audit/logging), never an authorization check.
