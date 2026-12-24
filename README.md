# Latency for CS2

Windows x64 native DLL with two independent modes for a LuaJIT host:

- **Ping Spike** — queues supported outgoing UDP sends and forwards them after a configurable delay.
- **Local** — writes a client-side `m_iPing` value for the local player. This is visual-only and does not change network RTT.

The DLL is designed for an in-process LuaJIT FFI integration. It is not a general-purpose network shaper and does not guarantee that the value supplied in milliseconds will appear as the same increase in the game's measured RTT.

## Features

### Ping Spike

- Hooks `send`, `sendto`, `WSASend`, `WSASendTo` and `WSASendMsg` through MinHook.
- Queues supported, non-overlapped UDP sends and releases them from a scheduler thread.
- Accepts IPv4 and IPv6 destinations.
- Bounds the queue to 4096 pending sends and 8 MiB of payload/control data. Unsupported calls and queue-overflow cases fall back to the original Winsock function without the artificial delay.
The source also contains an experimental AFD detour implementation, but the current exported enable request is not wired through the control dispatcher. Keep the AFD option disabled; it is not part of the supported Ping Spike path in this revision.

TCP traffic, overlapped Winsock sends, invalid/unsupported addresses, non-UDP sockets and unsupported buffer layouts are passed through to the original API.

### Local visual ping

- Reads the local `CCSPlayerController` through a `client.dll` module-relative pointer.
- Writes only the client-side `m_iPing` field (default field offset `0x838`).
- Captures the original value before writing and attempts to restore it when Local stops, provided the current controller pointer still matches the captured controller.
- Does not write `m_flSmoothedPing`; the second parameter of `fp_visual_set_offsets` is retained only for ABI compatibility and is ignored.

The controller and field offsets are build-dependent source constants. The comments in `latency/src/latency.cpp` identify their source and explicitly note that they have not been runtime-validated here. Verify them against the exact CS2 build before enabling Local.

## Runtime requirements

- Windows x64 and a compatible Windows x64 C++ toolchain.
- CMake 3.20 or newer.
- MinHook 1.3.3 sources.
- A same-process LuaJIT FFI host capable of loading the DLL.

The native code is C++17. The Lua host must call `fp_latency_heartbeat()` periodically while a mode is active. The native watchdog expires after 3000 ms without a heartbeat and disables the active effects. A watchdog stop does not itself imply that the DLL module has been physically unloaded.

## Repository layout

```text
latency-cs2-main/
├── README.md
├── LICENSE
├── docs/
│   └── LUA_API.md
├── examples/
│   └── latency.lua
└── latency/
    ├── CMakeLists.txt
    └── src/
        └── latency.cpp
```

MinHook is fetched into `latency/minhook/` during setup and is intentionally not vendored in this repository.

## Build

From the repository root, clone the required MinHook version:

```powershell
git clone https://github.com/TsudaKageyu/minhook.git latency/minhook
git -C latency/minhook checkout v1.3.3
```

Build with Visual Studio Build Tools 2026 (x64):

```powershell
cmake -S latency -B latency/build -G "Visual Studio 18 2026" -A x64
cmake --build latency/build --config Release --target latency --parallel
```

Or use Ninja:

```powershell
cmake -S latency -B latency/build-ninja -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build latency/build-ninja --target latency --parallel
```

Expected output:

```text
latency/build/Release/latency.dll
```

The repository does not include a prebuilt DLL. Generated build directories are ignored because a binary built from a different source revision would not be a valid substitute for the current source.

## Installation

Copy the built `latency.dll` to:

```text
%LOCALAPPDATA%\skeet\native\latency.dll
```

Load it from the Lua script using the host's supported FFI mechanism. The example in `examples/latency.lua` is a host-agnostic wrapper; menu callbacks and heartbeat scheduling must be connected to the target cheat's API.

## API summary

| Export | Purpose |
|---|---|
| `fp_latency_request(mode, value)` | Requests Off (`0`), Ping Spike (`1`) or Local (`2`). |
| `fp_latency_status()` | Reports Off, active mode, transition-pending or failure/watchdog state. |
| `fp_latency_heartbeat()` | Renews the Lua heartbeat. |
| `fp_latency_set(enabled, added_rtt_ms)` | Compatibility wrapper for Ping Spike / Off. |
| `fp_visual_ping_set(enabled, value)` | Compatibility wrapper for Local / Off. |
| `fp_visual_set_offsets(ping_off, smoothed_off)` | Sets the `m_iPing` offset when non-negative; second argument is ignored. |
| `fp_latency_set_syscall_hook(enabled)` | `0` closes the AFD behavior gate; `1` is not supported by the current request dispatcher and must not be used. |
| `fp_shutdown()` | Requests final Off transition and native cleanup. |

`fp_latency_diag_mark` and `fp_latency_diag_mode` remain exported as no-op compatibility stubs. The current source contains no file logger or diagnostic file writes.

See [`docs/LUA_API.md`](docs/LUA_API.md) for signatures, status values, heartbeat behavior and shutdown semantics.

## Lifecycle notes

A mode transition first activates the native bypass, then drains already-queued UDP sends without waiting for their former due times. The control thread joins the scheduler, stops the Local writer when applicable, and removes MinHook hooks. `fp_shutdown()` submits this cleanup asynchronously; poll `fp_latency_status()` until it returns `0` before discarding the Lua-side API references.

The DLL pins its module on the first exported call with `GET_MODULE_HANDLE_EX_FLAG_PIN`. This prevents LuaJIT/FFI garbage collection from unmapping code while hooks or workers could still refer to it. `fp_shutdown()` stops the feature and removes hooks, but does **not** physically unload the DLL from the CS2 process. The module remains resident until process exit.

## Limitations

- Delaying outgoing UDP sends is not equivalent to adding the same amount to a round-trip measurement. Incoming traffic, TCP and game/server-side timing are outside this DLL's control.
- Local is a client-memory visual override, not a network modification. Its offsets require revalidation after game updates.
- An experimental AFD detour remains in source, but its enable request is not connected to the active controller path in this revision. Do not enable it.
- Compatibility with future CS2, Windows, LuaJIT or MinHook updates is not guaranteed.

## Disclaimer

Use only where you are authorized to modify the client process and its network behavior. The project is supplied without a guarantee of compatibility with future game or runtime updates.
