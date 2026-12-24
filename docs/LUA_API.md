# LuaJIT API and lifecycle

This document describes the exports in the current `latency/src/latency.cpp` source. The DLL must be loaded in the same Windows x64 process as the Lua script.

## FFI declarations

```lua
local ffi = require("ffi")

ffi.cdef[[
    int  __cdecl fp_latency_heartbeat(void);
    int  __cdecl fp_latency_request(int mode, int value);
    int  __cdecl fp_latency_status(void);
    int  __cdecl fp_latency_set(int enabled, int added_rtt_ms);
    int  __cdecl fp_visual_ping_set(int enabled, int value);
    void __cdecl fp_visual_set_offsets(int ping_off, int smoothed_off);
    int  __cdecl fp_latency_set_syscall_hook(int enabled);
    int  __cdecl fp_latency_diag_mark(int stage);
    int  __cdecl fp_latency_diag_mode(int mode);
    int  __cdecl fp_shutdown(void);
]]

local native = ffi.load("latency.dll")
```

Use the full path if `latency.dll` is not available through the host's DLL search path.

## Modes

`fp_latency_request(mode, value)` is the primary mode API:

| `mode` | Meaning | `value` |
|---:|---|---|
| `0` | Off | Ignored |
| `1` | Ping Spike | Outgoing UDP delay in milliseconds |
| `2` | Local | Client-side `m_iPing` value |

The value is clamped to `0..5000`. A positive Ping Spike value is a delay before a supported outgoing UDP packet is forwarded. It is not a promise of an equal increase in measured RTT.

The compatibility wrappers map as follows:

```lua
native.fp_latency_set(1, 120)       -- Ping Spike, 120 ms
native.fp_latency_set(0, 0)         -- Off
native.fp_visual_ping_set(1, 75)    -- Local, visual value 75
native.fp_visual_ping_set(0, 0)     -- Off
```

Only one mode is active at a time. Switching Ping Spike to Local first disables the network delay, flushes queued packets, joins the scheduler and removes the network hooks before starting the Local writer.

## Asynchronous request and status

Mode changes are serialized by a dedicated native control thread so Lua/UI callbacks do not perform hook installation or worker joins synchronously. A return value of `1` from a request means it was accepted for processing; it does not mean the transition has already completed.

`fp_latency_status()` returns:

| Value | Meaning |
|---:|---|
| `0` | Off / cleanup completed |
| `1` | Ping Spike active |
| `2` | Local active |
| `3` | A transition is pending (the function may report the still-active previous mode while that mode remains operational) |
| `-1` | Failure or watchdog expiration |

Example:

```lua
local accepted = native.fp_latency_request(1, 120) ~= 0
if accepted then
    local status = tonumber(native.fp_latency_status())
    -- The host should poll status from its normal update callback.
end
```

Do not busy-wait in a paint/UI callback. Poll from the host's ordinary update mechanism.

## Heartbeat and watchdog

Call the heartbeat regularly while a mode is active:

```lua
native.fp_latency_heartbeat()
```

The watchdog timeout is 3000 ms. If no heartbeat arrives before the timeout, Ping Spike switches to pass-through and queued sends are flushed; Local stops writing and attempts to restore its captured value. Call the heartbeat more frequently than the timeout (for example, once per second or from a regular script tick).

The watchdog stops active effects; it is not a replacement for an explicit Off/shutdown request.

## Ping Spike details

The default path hooks `send`, `sendto`, `WSASend`, `WSASendTo` and `WSASendMsg`. Only supported outgoing UDP calls are queued. TCP, overlapped sends, unsupported/invalid arguments, buffer counts above 16 and queue-overflow cases pass through to the original API.

The queue is bounded to 4096 pending sends and 8 MiB of payload/control data. When Off or a mode switch is accepted, the native kill switch is activated immediately. The scheduler then flushes queued packets without waiting for their former artificial-delay deadlines. The control thread waits for the queue and in-flight send to drain before tearing down the hooks.

### AFD syscall hook — not supported in this revision

`fp_latency_set_syscall_hook(0)` immediately closes the AFD behavior gate and returns `1`.

Do **not** call `fp_latency_set_syscall_hook(1)` with this source revision. Although the function can accept and queue that request while Ping Spike is active, it submits an internal mode `-1` request that the current control dispatcher does not handle as an AFD-install operation. The request can therefore leave the reported status at `-1` without activating the AFD hook. The AFD detour implementation remains in the source, but its enable path must be fixed and separately tested before use.

## Local details

Local writes the client-side `CCSPlayerController::m_iPing` field. The current source uses:

- `dwLocalPlayerController = 0x2536300` relative to `client.dll`;
- `m_iPing = 0x838` relative to the controller.

These are build-specific source values and are not represented as a stable game API. The source comments state that they have not been runtime-validated here. Do not assume they remain valid after a CS2 update.

The implementation captures the original value before its first write and restores it when the Local worker exits only if the current controller pointer still matches the captured pointer. It deliberately avoids writing through an old pointer after a death/map transition. If the controller changes, the old snapshot is discarded rather than writing to an unverified object.

`fp_visual_set_offsets(ping_off, smoothed_off)` is kept for compatibility with existing Lua declarations. A non-negative `ping_off` changes the field offset; `smoothed_off` is ignored. The client-side controller object used here is not written at a server-side `m_flSmoothedPing` offset.

## Shutdown

Use `fp_shutdown()` when the script is permanently stopping or being reloaded:

```lua
local accepted = native.fp_shutdown() ~= 0
-- The shutdown request is asynchronous. Poll until:
local complete = tonumber(native.fp_latency_status()) == 0
```

The host should poll from its normal update/shutdown mechanism rather than blocking a UI callback. Release Lua references to the FFI namespace only after native cleanup has completed. The DLL is pinned in the process on its first export call; `fp_shutdown()` removes active hooks and stops workers but does not physically unmap the module. Process exit releases the pinned module.

`fp_latency_diag_mark()` and `fp_latency_diag_mode()` are retained as no-op exports for compatibility with older Lua declarations/call sites. They do not create logs.

`fp_latency_set_syscall_hook(1)` is not a supported operation in this revision; see the AFD note above. Passing `0` only disables the AFD behavior gate.

## Return values

- `fp_latency_request`, `fp_latency_set`, `fp_visual_ping_set`, `fp_latency_set_syscall_hook` and `fp_shutdown` return `1` when the request is accepted and `0` when it is rejected/invalid or cannot be queued.
- `fp_latency_heartbeat` returns `1` while the watchdog has not expired and `0` after expiration.
- `fp_latency_status` uses the status table above.
- `fp_visual_set_offsets` returns no value.

