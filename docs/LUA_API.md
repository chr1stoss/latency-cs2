# LuaJIT API and usage

This document describes how a Lua script can call the native exports from `latency.dll`.

## 1. Supported LuaJIT environment

The intended host is a cheat Lua runtime with FFI enabled. The required runtime description is:

```text
The environment uses LuaJIT 2.1.1795687819 with the LUAJIT_ENABLE_LUA52COMPAT flag. LuaJIT is based on Lua 5.1 and includes some Lua 5.2 features, including rawlen and the __len metamethod for tables.
```

The Lua script must execute in the same process where the DLL is loaded. The host must allow loading a native Windows x64 DLL and calling exported functions through FFI. The exact loader/path mechanism can differ between cheats.

## 2. Declare the native functions

```lua
local ffi = require("ffi")

ffi.cdef[[
    int  __cdecl fp_latency_set(int enabled, int added_rtt_ms);
    int  __cdecl fp_visual_ping_set(int enabled, int value);
    void __cdecl fp_visual_set_offsets(int ping_off, int smoothed_off);
    int  __cdecl fp_latency_set_syscall_hook(int enabled);
    int  __cdecl fp_shutdown(void);
]]

local native = ffi.load("latency.dll")
```

If the cheat's Lua environment does not support `require("ffi")` or `ffi.load`, use the cheat's documented FFI/DLL-loading mechanism instead. Do not assume that every cheat exposes the same loader API.

## 3. Network delay

### Start

```lua
local success = native.fp_latency_set(1, 100)
if success == 0 then
    -- Hook initialization failed.
    -- Handle this in the host cheat's logging/UI system.
end
```

`enabled` is an integer boolean (`1` = enable, `0` = disable). `added_rtt_ms` is clamped by the native code to the range `0..5000`:

- A negative value becomes `0`.
- A value above `5000` becomes `5000`.
- `0` produces no queued delay even while the feature is enabled.

The native code delays supported **outgoing UDP sends** before forwarding them to Winsock. It does not delay incoming traffic and does not affect TCP sends. As a result, the resulting in-game or measured ping is not guaranteed to change by exactly the supplied number.

### Stop

```lua
native.fp_latency_set(0, 0)
```

The scheduler is stopped and any packets still in its queue are sent immediately during shutdown of the scheduler. The MinHook hooks remain installed until `fp_shutdown()` is called or the DLL is detached.

### Updating the delay from a Lua menu

A menu callback can pass a new integer value whenever the user changes a slider or setting:

```lua
local function on_delay_changed(value)
    value = math.floor(tonumber(value) or 0)
    if value < 0 then value = 0 end
    if value > 5000 then value = 5000 end

    return native.fp_latency_set(1, value) ~= 0
end
```

Use the callback/event API provided by the cheat. This project does not define a universal menu API because each cheat exposes its own Lua controls and callbacks.

## 4. Fixed, random and gradually changing values

The DLL accepts one current integer delay; it does not contain a mode selector. Implement the mode in Lua and call `fp_latency_set(1, current_value)` with the value selected by the script.

A typical script-side design can provide these modes:

- **Fixed:** always send the configured integer value.
- **Random:** choose an integer between the configured minimum and maximum at the selected update interval.
- **Increasing:** increase the current integer value gradually, wrapping back to the minimum after reaching the maximum.
- **Decreasing:** decrease the current integer value gradually, wrapping back to the maximum after reaching the minimum.

The update interval, step size and time source are script/UI decisions. The example below is deliberately host-agnostic: call `controller:tick(now_ms)` from a periodic callback supplied by the cheat, passing a monotonic time value in milliseconds.

```lua
local controller = {
    mode = "fixed",       -- "fixed", "random", "increasing", "decreasing"
    fixed = 80,
    min = 20,
    max = 180,
    step = 1,
    interval_ms = 100,
    current = nil,
    next_update = nil
}

local function clamp_int(value, min_value, max_value)
    value = math.floor(tonumber(value) or 0)
    if value < min_value then return min_value end
    if value > max_value then return max_value end
    return value
end

function controller:tick(now_ms)
    local min_value = clamp_int(self.min, 0, 5000)
    local max_value = clamp_int(self.max, min_value, 5000)
    local step = math.max(1, math.floor(tonumber(self.step) or 1))
    local interval = math.max(1, math.floor(tonumber(self.interval_ms) or 100))

    if self.next_update == nil or now_ms >= self.next_update then
        if self.mode == "fixed" then
            self.current = clamp_int(self.fixed, 0, 5000)
        elseif self.mode == "random" then
            self.current = math.random(min_value, max_value)
        elseif self.mode == "increasing" then
            self.current = self.current or min_value
            self.current = self.current + step
            if self.current > max_value then self.current = min_value end
        elseif self.mode == "decreasing" then
            self.current = self.current or max_value
            self.current = self.current - step
            if self.current < min_value then self.current = max_value end
        else
            return false, "unknown mode"
        end

        self.next_update = now_ms + interval
        return native.fp_latency_set(1, clamp_int(self.current, 0, 5000)) ~= 0
    end

    return true
end
```

This is an integration example, not a built-in DLL feature. Connect the controller fields to the controls exposed by the target cheat. Seed Lua's random generator once if the host runtime does not seed it automatically.

## 5. Visual ping override

```lua
-- Enable the visual override and write 75 into the configured local fields.
local success = native.fp_visual_ping_set(1, 75)

-- Disable it.
native.fp_visual_ping_set(0, 0)
```

The native implementation:

- Looks up `client.dll` in the current process.
- Reads the local player controller pointer using a hardcoded module offset.
- Repeatedly writes the integer ping field and the smoothed ping field.
- Runs the writer on a separate thread with a short sleep between updates.

This is **visual-only**. It does not delay packets or change server-side latency. The current source contains hardcoded offsets and a comment that they must be updated after a CS2 patch. Verify the offsets for the exact game version before using this feature.

### Custom field offsets

```lua
-- Offsets are relative to the local player controller pointer.
native.fp_visual_set_offsets(0x838, 0x938)
```

The current defaults are `0x838` for the integer ping field and `0x938` for the smoothed float field. These are version-dependent implementation details, not stable CS2 interfaces. The base offset used to find the local player controller is hardcoded in the C++ source and is not changed by this export.

Enabling the visual override stops the queued network-delay feature if it is currently active. Enabling network delay also stops the visual override. Treat them as mutually exclusive modes.

## 6. Optional low-level syscall hook

```lua
-- Enable the additional AFD datagram path.
native.fp_latency_set_syscall_hook(1)

-- Disable it again.
native.fp_latency_set_syscall_hook(0)
```

This switch only enables the gate for the `NtDeviceIoControlFile` detour. The main network-delay feature must also be enabled with a positive delay. The syscall path is off by default. It waits inside the intercepted call path, unlike the queued Winsock path; test it separately and do not assume the two mechanisms produce identical timing.

## 7. Exports and return values

| Function | Signature | Meaning |
|---|---|---|
| `fp_latency_set` | `int (int enabled, int added_rtt_ms)` | Returns `0` if starting the network hooks fails; otherwise returns `1`. Disabling returns `1`. |
| `fp_visual_ping_set` | `int (int enabled, int value)` | Starts/stops the visual writer. Current implementation returns `1`; it does not report thread-creation failure. |
| `fp_visual_set_offsets` | `void (int ping_off, int smoothed_off)` | Updates each offset when its argument is non-negative. |
| `fp_latency_set_syscall_hook` | `int (int enabled)` | Sets the optional syscall-hook flag and returns `1`. |
| `fp_shutdown` | `int (void)` | Stops threads, disables MinHook hooks and uninitializes MinHook; current implementation returns `1`. |

## 8. Unload and cleanup

When the script is being unloaded permanently:

```lua
native.fp_latency_set(0, 0)
native.fp_visual_ping_set(0, 0)
native.fp_shutdown()
```

Treat `fp_shutdown()` as the final call for this DLL instance. In the current implementation, MinHook is uninitialized but the hook mask is not reset, so do not expect to restart the same DLL instance after calling it. If the cheat supports script reloads without unloading the DLL, keep the library initialized and only toggle the feature functions as needed.

## 9. Troubleshooting

**`ffi.load` cannot find the DLL**

Use the full path to `latency.dll`, confirm that the file is x64, and make sure the cheat allows loading native libraries from that location.

**`fp_latency_set(1, value)` returns `0`**

Check that the DLL is running inside a Windows x64 process and that MinHook initialized successfully. Confirm that the DLL was built with the expected MinHook 1.3.3 source tree.

**The visual number does not change or the game crashes**

The visual feature depends on hardcoded CS2 offsets. Re-check the controller and field offsets for the current game build. Disable the visual override until the offsets are verified.

**The displayed ping does not increase by the configured delay**

The network feature delays outgoing UDP packets only. It does not directly set the game's displayed ping, add delay to incoming traffic, or guarantee an exact round-trip-time increase.
