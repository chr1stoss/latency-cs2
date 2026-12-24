-- Minimal host-agnostic LuaJIT FFI wrapper for latency.dll.
-- Connect heartbeat() to a periodic callback supplied by the target host.

local ffi = require("ffi")

ffi.cdef[[
    int  __cdecl fp_latency_heartbeat(void);
    int  __cdecl fp_latency_request(int mode, int value);
    int  __cdecl fp_latency_status(void);
    int  __cdecl fp_latency_set(int enabled, int added_rtt_ms);
    int  __cdecl fp_visual_ping_set(int enabled, int value);
    void __cdecl fp_visual_set_offsets(int ping_off, int smoothed_off);
    int  __cdecl fp_latency_set_syscall_hook(int enabled);
    int  __cdecl fp_shutdown(void);
]]

local native = ffi.load("latency.dll")
local M = {}

local function clamp_int(value, minimum, maximum)
    value = math.floor(tonumber(value) or 0)
    if value < minimum then return minimum end
    if value > maximum then return maximum end
    return value
end

function M.request(mode, value)
    mode = clamp_int(mode, 0, 2)
    value = clamp_int(value, 0, 5000)
    return native.fp_latency_request(mode, value) ~= 0
end

function M.status()
    return tonumber(native.fp_latency_status())
end

function M.heartbeat()
    return tonumber(native.fp_latency_heartbeat()) == 1
end

function M.set_delay(enabled, milliseconds)
    if enabled then
        return native.fp_latency_set(1, clamp_int(milliseconds, 0, 5000)) ~= 0
    end
    return native.fp_latency_set(0, 0) ~= 0
end

function M.set_visual_ping(enabled, value)
    if enabled then
        return native.fp_visual_ping_set(1, clamp_int(value, 0, 5000)) ~= 0
    end
    return native.fp_visual_ping_set(0, 0) ~= 0
end

function M.set_visual_offsets(ping_offset, compatibility_offset)
    native.fp_visual_set_offsets(
        clamp_int(ping_offset, 0, 0x7FFFFFFF),
        clamp_int(compatibility_offset, 0, 0x7FFFFFFF))
end

function M.shutdown()
    -- This only submits the asynchronous shutdown request. Poll M.status()
    -- from the host until it returns 0 before dropping the Lua-side API refs.
    return native.fp_shutdown() ~= 0
end

return M
