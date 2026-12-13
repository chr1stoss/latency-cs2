-- Minimal LuaJIT FFI wrapper for latency.dll.
-- Adapt DLL loading and callbacks to the API of the target cheat.

local ffi = require("ffi")

ffi.cdef[[
    int  __cdecl fp_latency_set(int enabled, int added_rtt_ms);
    int  __cdecl fp_visual_ping_set(int enabled, int value);
    void __cdecl fp_visual_set_offsets(int ping_off, int smoothed_off);
    int  __cdecl fp_latency_set_syscall_hook(int enabled);
    int  __cdecl fp_shutdown(void);
]]

-- Use an absolute path if the DLL is not in the process DLL search path.
local native = ffi.load("latency.dll")

local M = {}

local function integer_in_range(value, minimum, maximum)
    value = math.floor(tonumber(value) or 0)
    if value < minimum then return minimum end
    if value > maximum then return maximum end
    return value
end

function M.set_delay(enabled, milliseconds)
    if enabled then
        local value = integer_in_range(milliseconds, 0, 5000)
        return native.fp_latency_set(1, value) ~= 0
    end

    return native.fp_latency_set(0, 0) ~= 0
end

function M.set_visual_ping(enabled, value)
    if enabled then
        return native.fp_visual_ping_set(1, integer_in_range(value, 0, 5000)) ~= 0
    end

    return native.fp_visual_ping_set(0, 0) ~= 0
end

function M.set_visual_offsets(ping_offset, smoothed_offset)
    ping_offset = integer_in_range(ping_offset, 0, 0x7FFFFFFF)
    smoothed_offset = integer_in_range(smoothed_offset, 0, 0x7FFFFFFF)
    native.fp_visual_set_offsets(ping_offset, smoothed_offset)
end

function M.set_syscall_hook(enabled)
    return native.fp_latency_set_syscall_hook(enabled and 1 or 0) ~= 0
end

function M.shutdown()
    -- Final teardown. Do not use this DLL instance again after this call.
    return native.fp_shutdown() ~= 0
end

return M
