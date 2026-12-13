# latency

Windows x64 DLL for adding a configurable delay to outgoing UDP traffic, with an optional **visual-only ping override** for CS2. The library is intended to be called from LuaJIT-based cheat scripts through FFI.

> **Important:** network delay and visual ping are two different features. `fp_latency_set` delays outgoing UDP packets. `fp_visual_ping_set` only writes values into client-side game fields and does not delay network traffic.

## Features

- Adds a delay to supported outgoing UDP send calls: `send`, `sendto`, `WSASend`, `WSASendTo` and `WSASendMsg`.
- Handles IPv4 and IPv6 destinations in the Winsock send paths.
- Uses a scheduler thread and a queue for delayed packets.
- Provides an optional low-level AFD datagram path through `NtDeviceIoControlFile`; it is disabled by default.
- Provides a separate visual ping override for the local player.
- Exposes a small C API that can be called from LuaJIT FFI.

TCP traffic is passed through without the queued delay. Overlapped (`WSAOVERLAPPED`) Winsock sends are also passed through by the current implementation.

## Runtime requirements

- Windows x64.
- A cheat/runtime that exposes LuaJIT FFI and permits loading a native DLL into the same process.
- The DLL must be loaded in the game process in which the Lua script runs.

**Lua runtime compatibility:**

```text
The environment uses LuaJIT 2.1.1795687819 with the LUAJIT_ENABLE_LUA52COMPAT flag. LuaJIT is based on Lua 5.1 and includes some Lua 5.2 features, including rawlen and the __len metamethod for tables.
```

The native library itself is built as C++17. Lua-side random or gradually changing delay modes are implemented by the script: the DLL receives the current integer delay in milliseconds on each call.

## Build

### Requirements

- CMake 3.20 or newer.
- Visual Studio 2022 Build Tools (MSVC) or another compatible Windows x64 C/C++ toolchain.
- Git.
- MinHook 1.3.3 sources in the `minhook` directory.

From the repository root, fetch the expected MinHook version:

```powershell
git clone https://github.com/TsudaKageyu/minhook.git minhook
git -C minhook checkout v1.3.3
```

Expected project layout:

```text
latency-cs2/
├── docs/
│   └── LUA_API.md
├── examples/
│   └── latency.lua
├── latency/
│   ├── minhook/
│   │   ├── include/MinHook.h
│   │   └── src/
│   │       ├── hook.c
│   │       ├── trampoline.c
│   │       ├── buffer.c
│   │       └── hde/hde64.c
│   ├── src/
│   │   └── latency.cpp
│   ├── CMakeLists.txt
├── docs/
│   └── LUA_API.md
└── examples/
    └── latency.lua
```

The uploaded `CMakeLists.txt` expects the implementation at `src/latency.cpp`. Put `latency.cpp` there, or change the source path in `CMakeLists.txt` if your repository uses a different layout.

### Build with Visual Studio

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release
```

The resulting DLL is normally located at:

```text
build/Release/latency.dll
```

### Build with Ninja

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

The resulting DLL is normally located at `build/latency.dll`.

The current CMake target sets `OUTPUT_NAME` to `latency`, so the produced filename is **`latency.dll`**. If you rename the target output (for example, to `fakeping-v1.dll`), update the filename passed to `ffi.load` in your Lua script as well.

## Quick start from LuaJIT

The DLL exports C functions. Declare their signatures with `ffi.cdef`, then load the DLL with `ffi.load`:

```lua
local ffi = require("ffi")

ffi.cdef[[
    int  __cdecl fp_latency_set(int enabled, int added_rtt_ms);
    int  __cdecl fp_visual_ping_set(int enabled, int value);
    void __cdecl fp_visual_set_offsets(int ping_off, int smoothed_off);
    int  __cdecl fp_latency_set_syscall_hook(int enabled);
    int  __cdecl fp_shutdown(void);
]]

-- Use an absolute path if the DLL is not in the process DLL search path.
local latency = ffi.load("latency.dll")

-- Enable outgoing UDP delay. The value is in milliseconds.
local ok = latency.fp_latency_set(1, 80)
if ok == 0 then
    error("Failed to initialize latency hooks")
end

-- Disable outgoing UDP delay.
latency.fp_latency_set(0, 0)

-- Final cleanup before unloading the DLL / ending the script session.
latency.fp_shutdown()
```

See [`docs/LUA_API.md`](docs/LUA_API.md) for all exports, lifecycle rules, limitations and Lua-side delay modes. A small FFI wrapper example is available in [`examples/latency.lua`](examples/latency.lua).

## API overview

| Export | Purpose |
|---|---|
| `fp_latency_set(enabled, added_rtt_ms)` | Starts or stops queued outgoing UDP delay. |
| `fp_visual_ping_set(enabled, value)` | Starts or stops the local visual ping override. |
| `fp_visual_set_offsets(ping_off, smoothed_off)` | Changes the two controller-relative visual field offsets. |
| `fp_latency_set_syscall_hook(enabled)` | Enables or disables the optional low-level AFD datagram delay path. |
| `fp_shutdown()` | Disables hooks and stops the worker threads; treat this as final teardown. |

## Important limitations and notes

- `added_rtt_ms` is used as a **delay before an outgoing UDP packet is sent**. It is not a guarantee that the game's displayed ping or measured round-trip time will increase by exactly that amount.
- The delay is applied to outgoing UDP traffic only. It does not add delay to incoming packets or TCP traffic.
- The visual override is local memory modification. It does not affect the actual network connection or server-side ping.
- The visual override uses hardcoded CS2 offsets in the current source. The source itself marks these offsets as needing an update after a CS2 patch. Incorrect offsets can cause invalid memory access or unstable behavior; verify them for the exact game build before enabling this feature.
- The syscall hook is optional and disabled by default. Test it separately; it uses a blocking sleep in the intercepted call path and may affect timing differently from the queued Winsock path.
- Non-overlapped Winsock send paths with up to 16 buffers are handled by the current implementation. Overlapped sends and unsupported cases fall back to the original API.
- `fp_shutdown()` is intended for final teardown. Do not call it if the script expects to re-enable this same DLL instance afterwards.

## Disclaimer

Use only in environments and for testing purposes where you are authorized to modify the client process and its network behavior. The project is provided without a guarantee of compatibility with future game or cheat updates.

## Copyright

LICENSE: PolyForm Noncommercial License 1.0.0

Author: chr1stoss
