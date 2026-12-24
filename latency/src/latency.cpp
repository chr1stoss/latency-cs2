#include <winsock2.h>
#include <windows.h>
#include <ws2tcpip.h>
#include <MinHook.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <queue>
#include <vector>
#include <limits>

#pragma comment(lib, "ws2_32.lib")

// LuaJIT ffi.load may call FreeLibrary when the Lua script is stopped or
// its library cdata is collected. Pin this DLL on its first exported call so
// the module (and any remaining hook trampolines) cannot be unmapped before
// the CS2 process exits. Normal script shutdown still calls fp_shutdown(),
// which stops workers and uninstalls MinHook hooks.
static std::atomic<bool> g_modulePinned{false};
static int g_modulePinAnchor = 0;

static void EnsureModulePinned() noexcept {
    if (g_modulePinned.load(std::memory_order_acquire))
        return;

    HMODULE module = nullptr;
    const DWORD flags = GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
        | GET_MODULE_HANDLE_EX_FLAG_PIN;
    if (GetModuleHandleExW(flags, reinterpret_cast<LPCWSTR>(&g_modulePinAnchor), &module)) {
        g_modulePinned.store(true, std::memory_order_release);
    }
}

typedef LONG NTSTATUS;

#ifndef IOCTL_AFD_SEND_DATAGRAM
#define IOCTL_AFD_SEND_DATAGRAM 0x12047
#endif

using sendto_fn    = int (WSAAPI *)(SOCKET, const char*, int, int, const sockaddr*, int);
using send_fn      = int (WSAAPI *)(SOCKET, const char*, int, int);
using WSASendToFn  = int (WSAAPI *)(SOCKET, LPWSABUF, DWORD, LPDWORD, DWORD, const sockaddr*, int, LPWSAOVERLAPPED, LPWSAOVERLAPPED_COMPLETION_ROUTINE);
using WSASendFn    = int (WSAAPI *)(SOCKET, LPWSABUF, DWORD, LPDWORD, DWORD, LPWSAOVERLAPPED, LPWSAOVERLAPPED_COMPLETION_ROUTINE);
using WSASendMsgFn = int (WSAAPI *)(SOCKET, LPWSAMSG, DWORD, LPDWORD, LPWSAOVERLAPPED, LPWSAOVERLAPPED_COMPLETION_ROUTINE);
using NtDevIoCtlFn = NTSTATUS (NTAPI *)(HANDLE, HANDLE, PVOID, PVOID, PVOID, ULONG, PVOID, ULONG, PVOID, ULONG);

static sendto_fn     Real_sendto      = nullptr;
static send_fn       Real_send        = nullptr;
static WSASendToFn   Real_WSASendTo   = nullptr;
static WSASendFn     Real_WSASend     = nullptr;
static WSASendMsgFn  Real_WSASendMsg  = nullptr;
static NtDevIoCtlFn  Real_NtDevIoCtl  = nullptr;

enum : int {
    HOOK_SENDTO      = 1,
    HOOK_SEND        = 2,
    HOOK_WSASENDTO   = 4,
    HOOK_WSASEND     = 8,
    HOOK_WSASENDMSG  = 16,
    HOOK_NTDEVIOCTL  = 32
};

static std::atomic<int>  g_hookMask{0};
static std::atomic<int>  g_enabled{0};
static std::atomic<int>  g_addedRttMs{0};
static std::atomic<bool> g_running{false};
static std::atomic<bool> g_syscallHookEnabled{false};
// Lua paint heartbeat: after script loss, stop active effects but keep the
// pinned module and hooks resident so no detour can point into unmapped code.
static std::atomic<ULONGLONG> g_lastLuaHeartbeatMs{0};
static std::atomic<bool> g_watchdogExpired{false};
static constexpr ULONGLONG kLuaHeartbeatTimeoutMs = 3000;

static void RenewLuaHeartbeat() noexcept {
    g_lastLuaHeartbeatMs.store(GetTickCount64(), std::memory_order_release);
}

static bool LuaHeartbeatExpired(ULONGLONG* observed = nullptr) noexcept {
    const ULONGLONG last = g_lastLuaHeartbeatMs.load(std::memory_order_acquire);
    if (observed) *observed = last;
    if (last == 0) return false;
    const ULONGLONG now = GetTickCount64();
    return now >= last && (now - last) > kLuaHeartbeatTimeoutMs;
}

struct PendingSend {
    std::chrono::steady_clock::time_point due;
    SOCKET s;
    std::vector<char> buf;
    std::vector<char> ctrl;
    sockaddr_storage to;
    int toLen;
    int kind;
    DWORD flags;
};

struct PendingCmp {
    bool operator()(const PendingSend& a, const PendingSend& b) const {
        return a.due > b.due;
    }
};

static std::priority_queue<PendingSend, std::vector<PendingSend>, PendingCmp> g_queue;
static std::mutex g_queueMtx;
static std::condition_variable g_cv;
static HANDLE g_thread = nullptr;

// Mode changes, worker joins and MinHook installation must never run inside
// the Lua/UI callback. A single resident controller thread serializes them.
// Status values exported to Lua: 0=off, 1=Ping Spike active, 2=Local active,
// 3=transition pending, -1=transition failed / watchdog expired.
static std::mutex g_controlMtx;
static std::condition_variable g_controlCv;
static HANDLE g_controlThread = nullptr;
static std::atomic<bool> g_controlThreadStop{false};
static std::uint64_t g_controlRequestSeq = 0;   // protected by g_controlMtx
static std::uint64_t g_controlProcessedSeq = 0; // protected by g_controlMtx
static int  g_requestedMode = 0;                // 0=off, 1=Ping Spike, 2=Local
static int  g_requestedValue = 0;
static bool g_requestedSyscallHook = false;
static bool g_requestedShutdown = false;
static std::atomic<int> g_controlStatus{0};
static std::atomic<int> g_activeMode{0};

static bool IsUdp(SOCKET s) noexcept {
    int type = 0;
    int len = sizeof(type);
    // Fail closed: an invalid/unsupported socket must never be treated as UDP.
    if (getsockopt(s, SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&type), &len) != 0)
        return false;
    return type == SOCK_DGRAM;
}

static bool IsValidUdpAddress(const sockaddr* address, int length) noexcept {
    if (!address || length <= 0
        || static_cast<std::size_t>(length) > sizeof(sockaddr_storage))
        return false;

    if (address->sa_family == AF_INET)
        return length >= static_cast<int>(sizeof(sockaddr_in));
    if (address->sa_family == AF_INET6)
        return length >= static_cast<int>(sizeof(sockaddr_in6));
    return false;
}

static void SendNow(PendingSend& p) {
    DWORD sent = 0;
    switch (p.kind) {
        case HOOK_SENDTO:
            if (Real_sendto)
                Real_sendto(p.s, p.buf.data(), static_cast<int>(p.buf.size()), static_cast<int>(p.flags), reinterpret_cast<sockaddr*>(&p.to), p.toLen);
            break;
        case HOOK_SEND:
            if (Real_send)
                Real_send(p.s, p.buf.data(), static_cast<int>(p.buf.size()), static_cast<int>(p.flags));
            break;
        case HOOK_WSASENDTO: {
            WSABUF wb{ static_cast<ULONG>(p.buf.size()), p.buf.data() };
            if (Real_WSASendTo)
                Real_WSASendTo(p.s, &wb, 1, &sent, p.flags, reinterpret_cast<sockaddr*>(&p.to), p.toLen, nullptr, nullptr);
            break;
        }
        case HOOK_WSASEND: {
            WSABUF wb{ static_cast<ULONG>(p.buf.size()), p.buf.data() };
            if (Real_WSASend)
                Real_WSASend(p.s, &wb, 1, &sent, p.flags, nullptr, nullptr);
            break;
        }
        case HOOK_WSASENDMSG: {
            WSABUF wb{ static_cast<ULONG>(p.buf.size()), p.buf.data() };
            WSAMSG m{};
            m.name = p.toLen > 0 ? reinterpret_cast<sockaddr*>(&p.to) : nullptr;
            m.namelen = p.toLen;
            m.lpBuffers = &wb;
            m.dwBufferCount = 1;
            m.Control.buf = p.ctrl.empty() ? nullptr : p.ctrl.data();
            m.Control.len = static_cast<ULONG>(p.ctrl.size());
            m.dwFlags = p.flags;
            if (Real_WSASendMsg) {
                DWORD sent2 = 0;
                Real_WSASendMsg(p.s, &m, p.flags, &sent2, nullptr, nullptr);
            }
            break;
        }
    }
}

static constexpr std::size_t kMaxPendingSends = 4096;
static constexpr std::size_t kMaxQueuedBytes = 8u * 1024u * 1024u;
static std::size_t g_queuedBytes = 0; // protected by g_queueMtx
static std::size_t g_inFlightSends = 0; // protected by g_queueMtx; includes the send currently executed by SchedThread

static std::size_t PendingBytes(const PendingSend& p) noexcept {
    return p.buf.size() + p.ctrl.size();
}

static DWORD WINAPI SchedThread(LPVOID) noexcept {
    try {
        while (g_running.load()) {
            if (g_enabled.load()) {
                ULONGLONG observedHeartbeat = 0;
                if (LuaHeartbeatExpired(&observedHeartbeat)
                    && g_lastLuaHeartbeatMs.load(std::memory_order_acquire) == observedHeartbeat
                    && g_enabled.exchange(0)) {
                    g_addedRttMs.store(0);
                    g_watchdogExpired.store(true, std::memory_order_release);
                }
            }

            std::unique_lock<std::mutex> lk(g_queueMtx);
            if (g_queue.empty()) {
                const auto idleWait = g_enabled.load()
                    ? std::chrono::milliseconds(20)
                    : std::chrono::milliseconds(250);
                g_cv.wait_for(lk, idleWait, [] {
                    return !g_queue.empty() || !g_running.load();
                });
                continue;
            }

            // A disable/mode-switch request is a hard bypass: packets that were
            // already queued must not keep the old artificial delay after the
            // feature has been turned off.
            const bool flushNow = !g_enabled.load(std::memory_order_acquire)
                || g_addedRttMs.load(std::memory_order_acquire) <= 0;
            const auto now = std::chrono::steady_clock::now();
            if (!flushNow && g_queue.top().due > now) {
                g_cv.wait_until(lk, g_queue.top().due);
                continue;
            }

            PendingSend p{};
            const std::size_t queuedBytes = PendingBytes(g_queue.top());
            try {
                // priority_queue::top() is const; copying can allocate.
                p = g_queue.top();
            } catch (...) {
                // Discard the packet that could not be copied rather than letting
                // a C++ exception escape the worker thread and terminate the host.
                g_queuedBytes -= (queuedBytes <= g_queuedBytes ? queuedBytes : g_queuedBytes);
                g_queue.pop();
                g_cv.notify_all();
                continue;
            }
            g_queue.pop();
            g_queuedBytes -= (queuedBytes <= g_queuedBytes ? queuedBytes : g_queuedBytes);
            ++g_inFlightSends;
            lk.unlock();

            try {
                SendNow(p);
            } catch (...) {
                // Winsock calls should not throw, but never let a C++ exception
                // escape a native worker thread.
            }

            {
                std::lock_guard<std::mutex> drainedLock(g_queueMtx);
                if (g_inFlightSends > 0)
                    --g_inFlightSends;
            }
            // StopInternal waits for both an empty queue and completion of the
            // last send. Notify only after SendNow has returned.
            g_cv.notify_all();
        }
    } catch (...) {
        g_running.store(false);
        g_cv.notify_all();
    }
    // Also wake a StopInternal waiter when the worker exits through an
    // unexpected exception path, so its fallback queue drain can run.
    g_cv.notify_all();
    return 0;
}

static bool Enqueue(PendingSend&& p) noexcept {
    try {
        {
            std::lock_guard<std::mutex> lk(g_queueMtx);
            // Re-check the kill-switch while holding the queue lock. A detour
            // that observed the old enabled state before Off/Local must not be
            // able to enqueue a packet after the shutdown drain has completed.
            if (!g_running.load(std::memory_order_acquire)
                || !g_enabled.load(std::memory_order_acquire))
                return false;

            const int delay = g_addedRttMs.load(std::memory_order_acquire);
            if (delay <= 0)
                return false;

            // Bound memory use during packet bursts. The caller sends immediately
            // when the queue is full, preserving the original API's fallback path.
            const std::size_t bytes = PendingBytes(p);
            if (g_queue.size() >= kMaxPendingSends
                || bytes > kMaxQueuedBytes - g_queuedBytes)
                return false;

            p.due = std::chrono::steady_clock::now() + std::chrono::milliseconds(delay);
            g_queue.push(std::move(p));
            g_queuedBytes += bytes;
        }
        g_cv.notify_one();
        return true;
    } catch (...) {
        // Allocation/system errors must not cross a Winsock detour boundary.
        return false;
    }
}

static int WSAAPI Detour_sendto(SOCKET s, const char* buf, int len, int flags, const sockaddr* to, int tolen) noexcept {
    if (!Real_sendto)
        return SOCKET_ERROR;

    try {
        if (!g_enabled.load() || g_addedRttMs.load() <= 0 || !buf || len <= 0
            || !IsValidUdpAddress(to, tolen) || !IsUdp(s))
            return Real_sendto(s, buf, len, flags, to, tolen);

        PendingSend p{};
        p.s = s;
        p.kind = HOOK_SENDTO;
        p.flags = static_cast<DWORD>(flags);
        std::memcpy(&p.to, to, static_cast<std::size_t>(tolen));
        p.toLen = tolen;
        p.buf.assign(buf, buf + len);
        if (!Enqueue(std::move(p)))
            return Real_sendto(s, buf, len, flags, to, tolen);
        return len;
    } catch (...) {
        return Real_sendto(s, buf, len, flags, to, tolen);
    }
}

static int WSAAPI Detour_send(SOCKET s, const char* buf, int len, int flags) noexcept {
    if (!Real_send)
        return SOCKET_ERROR;

    try {
        if (!g_enabled.load() || g_addedRttMs.load() <= 0 || !buf || len <= 0 || !IsUdp(s))
            return Real_send(s, buf, len, flags);

        PendingSend p{};
        p.s = s;
        p.kind = HOOK_SEND;
        p.flags = static_cast<DWORD>(flags);
        p.toLen = sizeof(sockaddr_storage);
        if (getpeername(s, reinterpret_cast<sockaddr*>(&p.to), &p.toLen) != 0
            || !IsValidUdpAddress(reinterpret_cast<const sockaddr*>(&p.to), p.toLen))
            return Real_send(s, buf, len, flags);
        p.buf.assign(buf, buf + len);
        if (!Enqueue(std::move(p)))
            return Real_send(s, buf, len, flags);
        return len;
    } catch (...) {
        return Real_send(s, buf, len, flags);
    }
}

static bool CopyWsabufs(LPWSABUF bufs, DWORD count, std::vector<char>& output) noexcept {
    if (!bufs || count == 0 || count > 16)
        return false;

    try {
        std::size_t total = 0;
        for (DWORD i = 0; i < count; ++i) {
            if (bufs[i].len > 0 && !bufs[i].buf)
                return false;
            const std::size_t length = static_cast<std::size_t>(bufs[i].len);
            if (length > (std::numeric_limits<std::size_t>::max)() - total)
                return false;
            total += length;
            if (total > (std::numeric_limits<DWORD>::max)())
                return false;
        }

        output.resize(total);
        std::size_t offset = 0;
        for (DWORD i = 0; i < count; ++i) {
            const std::size_t length = static_cast<std::size_t>(bufs[i].len);
            if (length != 0)
                std::memcpy(output.data() + offset, bufs[i].buf, length);
            offset += length;
        }
        return true;
    } catch (...) {
        output.clear();
        return false;
    }
}

static int WSAAPI Detour_WSASendTo(
    SOCKET s, LPWSABUF bufs, DWORD cnt, LPDWORD sent,
    DWORD flags, const sockaddr* to, int tolen,
    LPWSAOVERLAPPED ov, LPWSAOVERLAPPED_COMPLETION_ROUTINE cr) noexcept
{
    if (!Real_WSASendTo)
        return SOCKET_ERROR;

    try {
        if (!g_enabled.load() || g_addedRttMs.load() <= 0
            || !IsValidUdpAddress(to, tolen) || !IsUdp(s) || !bufs
            || cnt == 0 || cnt > 16 || ov)
            return Real_WSASendTo(s, bufs, cnt, sent, flags, to, tolen, ov, cr);

        PendingSend p{};
        p.s = s;
        p.kind = HOOK_WSASENDTO;
        p.flags = flags;
        std::memcpy(&p.to, to, static_cast<std::size_t>(tolen));
        p.toLen = tolen;
        if (!CopyWsabufs(bufs, cnt, p.buf))
            return Real_WSASendTo(s, bufs, cnt, sent, flags, to, tolen, ov, cr);

        const DWORD total = static_cast<DWORD>(p.buf.size());
        if (!Enqueue(std::move(p)))
            return Real_WSASendTo(s, bufs, cnt, sent, flags, to, tolen, ov, cr);
        if (sent)
            *sent = total;
        return 0;
    } catch (...) {
        return Real_WSASendTo(s, bufs, cnt, sent, flags, to, tolen, ov, cr);
    }
}

static int WSAAPI Detour_WSASend(
    SOCKET s, LPWSABUF bufs, DWORD cnt, LPDWORD sent,
    DWORD flags, LPWSAOVERLAPPED ov, LPWSAOVERLAPPED_COMPLETION_ROUTINE cr) noexcept
{
    if (!Real_WSASend)
        return SOCKET_ERROR;

    try {
        if (!g_enabled.load() || g_addedRttMs.load() <= 0 || !IsUdp(s)
            || !bufs || cnt == 0 || cnt > 16 || ov)
            return Real_WSASend(s, bufs, cnt, sent, flags, ov, cr);

        PendingSend p{};
        p.s = s;
        p.kind = HOOK_WSASEND;
        p.flags = flags;
        p.toLen = sizeof(sockaddr_storage);
        if (getpeername(s, reinterpret_cast<sockaddr*>(&p.to), &p.toLen) != 0
            || !IsValidUdpAddress(reinterpret_cast<const sockaddr*>(&p.to), p.toLen))
            return Real_WSASend(s, bufs, cnt, sent, flags, ov, cr);
        if (!CopyWsabufs(bufs, cnt, p.buf))
            return Real_WSASend(s, bufs, cnt, sent, flags, ov, cr);

        const DWORD total = static_cast<DWORD>(p.buf.size());
        if (!Enqueue(std::move(p)))
            return Real_WSASend(s, bufs, cnt, sent, flags, ov, cr);
        if (sent)
            *sent = total;
        return 0;
    } catch (...) {
        return Real_WSASend(s, bufs, cnt, sent, flags, ov, cr);
    }
}

static int WSAAPI Detour_WSASendMsg(
    SOCKET s, LPWSAMSG msg, DWORD dwFlags, LPDWORD sent,
    LPWSAOVERLAPPED ov, LPWSAOVERLAPPED_COMPLETION_ROUTINE cr) noexcept
{
    if (!Real_WSASendMsg)
        return SOCKET_ERROR;

    try {
        if (!g_enabled.load() || g_addedRttMs.load() <= 0 || !msg
            || !msg->lpBuffers || msg->dwBufferCount == 0
            || msg->dwBufferCount > 16 || !IsUdp(s) || ov)
            return Real_WSASendMsg(s, msg, dwFlags, sent, ov, cr);

        PendingSend p{};
        p.s = s;
        p.kind = HOOK_WSASENDMSG;
        // The API's dwFlags argument carries send flags; WSAMSG::dwFlags is
        // not the input flags parameter for this function.
        p.flags = dwFlags;
        if (msg->name && msg->namelen > 0) {
            if (!IsValidUdpAddress(msg->name, msg->namelen))
                return Real_WSASendMsg(s, msg, dwFlags, sent, ov, cr);
            std::memcpy(&p.to, msg->name, static_cast<std::size_t>(msg->namelen));
            p.toLen = msg->namelen;
        } else {
            p.toLen = sizeof(sockaddr_storage);
            if (getpeername(s, reinterpret_cast<sockaddr*>(&p.to), &p.toLen) != 0
                || !IsValidUdpAddress(reinterpret_cast<const sockaddr*>(&p.to), p.toLen))
                return Real_WSASendMsg(s, msg, dwFlags, sent, ov, cr);
        }

        if (!CopyWsabufs(msg->lpBuffers, msg->dwBufferCount, p.buf))
            return Real_WSASendMsg(s, msg, dwFlags, sent, ov, cr);
        if (msg->Control.len > 0) {
            if (!msg->Control.buf)
                return Real_WSASendMsg(s, msg, dwFlags, sent, ov, cr);
            p.ctrl.assign(msg->Control.buf, msg->Control.buf + msg->Control.len);
        }

        const DWORD total = static_cast<DWORD>(p.buf.size());
        if (!Enqueue(std::move(p)))
            return Real_WSASendMsg(s, msg, dwFlags, sent, ov, cr);
        if (sent)
            *sent = total;
        return 0;
    } catch (...) {
        return Real_WSASendMsg(s, msg, dwFlags, sent, ov, cr);
    }
}

static NTSTATUS NTAPI Detour_NtDeviceIoControlFile(
    HANDLE FileHandle, HANDLE Event, PVOID ApcRoutine, PVOID ApcContext,
    PVOID IoStatusBlock, ULONG IoControlCode,
    PVOID InputBuffer, ULONG InputBufferLength,
    PVOID OutputBuffer, ULONG OutputBufferLength) noexcept
{
    if (!Real_NtDevIoCtl)
        return static_cast<NTSTATUS>(0xC0000001L); // STATUS_UNSUCCESSFUL
    if (!g_syscallHookEnabled.load() || !g_enabled.load() || g_addedRttMs.load() <= 0
        || IoControlCode != IOCTL_AFD_SEND_DATAGRAM
        || Event || ApcRoutine || !InputBuffer || InputBufferLength == 0)
        return Real_NtDevIoCtl(FileHandle, Event, ApcRoutine, ApcContext,
            IoStatusBlock, IoControlCode, InputBuffer, InputBufferLength,
            OutputBuffer, OutputBufferLength);

    // Delay before entering the native call, but preserve the caller-owned
    // buffers. NtDeviceIoControlFile may complete asynchronously (including
    // STATUS_PENDING); passing temporary vector storage would leave the kernel
    // with pointers that become invalid as soon as this detour returns.
    const int delay = g_addedRttMs.load();
    if (delay > 0)
        Sleep(static_cast<DWORD>(delay));
    return Real_NtDevIoCtl(FileHandle, Event, ApcRoutine, ApcContext,
        IoStatusBlock, IoControlCode, InputBuffer, InputBufferLength,
        OutputBuffer, OutputBufferLength);
}

static constexpr int HOOK_WINSOCK_MASK =
    HOOK_SENDTO | HOOK_SEND | HOOK_WSASENDTO | HOOK_WSASEND | HOOK_WSASENDMSG;

static bool EnsureMinHookInitialized() noexcept {
    const MH_STATUS status = MH_Initialize();
    return status == MH_OK || status == MH_ERROR_ALREADY_INITIALIZED;
}

// The AFD syscall hook is deliberately NOT installed with the regular
// Winsock hooks. Patching ntdll!NtDeviceIoControlFile affects every native
// device-control request in the process, even when our AFD option is off.
// Install it only after the user explicitly enables the optional AFD mode.
static bool InstallAfdHook() noexcept {
    if (g_hookMask.load() & HOOK_NTDEVIOCTL)
        return Real_NtDevIoCtl != nullptr;

    if (!EnsureMinHookInitialized())
        return false;

    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    if (!nt)
        return false;

    void* target = reinterpret_cast<void*>(GetProcAddress(nt, "NtDeviceIoControlFile"));
    if (!target)
        return false;

    void* original = nullptr;
    if (MH_CreateHook(target,
            reinterpret_cast<void*>(&Detour_NtDeviceIoControlFile),
            &original) != MH_OK)
        return false;

    if (MH_EnableHook(target) != MH_OK) {
        MH_RemoveHook(target);
        return false;
    }

    Real_NtDevIoCtl = reinterpret_cast<NtDevIoCtlFn>(original);
    g_hookMask.fetch_or(HOOK_NTDEVIOCTL);
    return true;
}

static bool InstallHooks() {
    if (!EnsureMinHookInitialized())
        return false;

    HMODULE ws2 = GetModuleHandleW(L"ws2_32.dll");
    if (!ws2)
        ws2 = LoadLibraryW(L"ws2_32.dll");
    if (!ws2)
        return false;

    struct HookToEnable {
        void* target;
        void** original;
        int bit;
    };
    std::array<HookToEnable, 5> pending{};
    std::size_t pendingCount = 0;
    int mask = g_hookMask.load();

    auto try_hook = [&](void* target, void* detour, void** orig, int bit) {
        if (mask & bit)
            return;
        if (!target)
            return;

        const MH_STATUS createStatus = MH_CreateHook(target, detour, orig);
        if (createStatus != MH_OK)
            return;

        const MH_STATUS queueStatus = MH_QueueEnableHook(target);
        if (queueStatus != MH_OK) {
            MH_RemoveHook(target);
            if (orig) *orig = nullptr;
            return;
        }

        pending[pendingCount++] = HookToEnable{target, orig, bit};
    };

    try_hook(reinterpret_cast<void*>(GetProcAddress(ws2, "sendto")),
        reinterpret_cast<void*>(&Detour_sendto), reinterpret_cast<void**>(&Real_sendto), HOOK_SENDTO);
    try_hook(reinterpret_cast<void*>(GetProcAddress(ws2, "send")),
        reinterpret_cast<void*>(&Detour_send), reinterpret_cast<void**>(&Real_send), HOOK_SEND);
    try_hook(reinterpret_cast<void*>(GetProcAddress(ws2, "WSASendTo")),
        reinterpret_cast<void*>(&Detour_WSASendTo), reinterpret_cast<void**>(&Real_WSASendTo), HOOK_WSASENDTO);
    try_hook(reinterpret_cast<void*>(GetProcAddress(ws2, "WSASend")),
        reinterpret_cast<void*>(&Detour_WSASend), reinterpret_cast<void**>(&Real_WSASend), HOOK_WSASEND);
    try_hook(reinterpret_cast<void*>(GetProcAddress(ws2, "WSASendMsg")),
        reinterpret_cast<void*>(&Detour_WSASendMsg), reinterpret_cast<void**>(&Real_WSASendMsg), HOOK_WSASENDMSG);

    if (pendingCount > 0) {
        // MinHook's individual MH_EnableHook calls suspend/resume every other
        // process thread. Queue all five changes and apply once to minimize the
        // time the game/UI threads are suspended during Ping Spike activation.
        const MH_STATUS applyStatus = MH_ApplyQueued();
        if (applyStatus == MH_OK) {
            for (std::size_t i = 0; i < pendingCount; ++i)
                mask |= pending[i].bit;
        } else {
            for (std::size_t i = 0; i < pendingCount; ++i) {
                MH_DisableHook(pending[i].target);
                MH_RemoveHook(pending[i].target);
                if (pending[i].original)
                    *pending[i].original = nullptr;
            }
        }
    }

    g_hookMask.store(mask);
    if ((mask & HOOK_WINSOCK_MASK) == 0) {
        // Do not tear down MinHook here: the optional AFD hook may already be
        // installed independently and must remain tracked until fp_shutdown.
        if (mask == 0)
            MH_Uninitialize();
        return false;
    }
    return true;
}

// Visual ping offsets. Re-check these after a CS2 client.dll layout change.
namespace visoff {
    // a2x/cs2-dumper client offsets.hpp, generated 2026-12-08; not runtime-validated here.
    constexpr std::uintptr_t dwLocalPlayerController = 0x2536300;
    // client.dll schema, CS2 build 27459479 (2026-12-17).
    constexpr std::ptrdiff_t m_iPing          = 0x838; // CCSPlayerController::m_iPing (uint32)
    // m_flSmoothedPing belongs to the server.dll controller layout, not this
    // client.dll object. Client offset 0x938 is m_iPawnHealth; do not write it.
}

static std::atomic<int>  g_visualEnabled{0};
static std::atomic<int>  g_visualValue{0};
static std::atomic<int>  g_pingOffset{static_cast<int>(visoff::m_iPing)};
static HANDLE            g_visualThread = nullptr;
static std::uintptr_t    g_clientBase = 0;

// VisualThread owns this snapshot. It captures client-side m_iPing before
// the first Local-mode write, then restores it before the worker exits.
static std::uintptr_t g_visualSnapshotController = 0;
static std::uint32_t  g_visualOriginalPing = 0;
static int            g_visualSnapshotPingOffset = 0;
static bool           g_visualSnapshotPingValid = false;
static bool           g_visualSnapshotValid = false;

static bool IsReadableRange(const void* address, std::size_t size) noexcept {
    if (!address || size == 0)
        return false;

    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(address, &mbi, sizeof(mbi)) != sizeof(mbi))
        return false;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0)
        return false;

    const DWORD protection = mbi.Protect & 0xFF;
    const bool readable = protection == PAGE_READONLY
        || protection == PAGE_READWRITE
        || protection == PAGE_WRITECOPY
        || protection == PAGE_EXECUTE_READ
        || protection == PAGE_EXECUTE_READWRITE
        || protection == PAGE_EXECUTE_WRITECOPY;
    if (!readable)
        return false;

    const auto begin = reinterpret_cast<std::uintptr_t>(address);
    const auto regionBegin = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
    if (begin < regionBegin || size > (static_cast<std::uintptr_t>(-1) - begin))
        return false;
    const auto end = begin + size;
    if (mbi.RegionSize > (static_cast<std::uintptr_t>(-1) - regionBegin))
        return false;
    return end <= regionBegin + mbi.RegionSize;
}

static bool IsWritableRange(const void* address, std::size_t size) noexcept {
    if (!IsReadableRange(address, size))
        return false;

    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(address, &mbi, sizeof(mbi)) != sizeof(mbi))
        return false;
    const DWORD protection = mbi.Protect & 0xFF;
    return protection == PAGE_READWRITE
        || protection == PAGE_WRITECOPY
        || protection == PAGE_EXECUTE_READWRITE
        || protection == PAGE_EXECUTE_WRITECOPY;
}

// Keep SEH in small POD-only helpers; this avoids propagating access violations
// from stale game pointers into the Lua/CFFI boundary.
static bool SafeReadMemory(const void* source, void* destination, std::size_t size) noexcept {
    if (!destination || !IsReadableRange(source, size))
        return false;
    __try {
        std::memcpy(destination, source, size);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool EnsureClientBase() {
    if (g_clientBase)
        return true;
    HMODULE h = GetModuleHandleW(L"client.dll");
    if (!h)
        return false;
    g_clientBase = reinterpret_cast<std::uintptr_t>(h);
    return true;
}

static std::uintptr_t ReadLocalPlayerController() noexcept {
    if (!EnsureClientBase())
        return 0;

    if (g_clientBase > (static_cast<std::uintptr_t>(-1) - visoff::dwLocalPlayerController))
        return 0;

    std::uintptr_t controller = 0;
    const auto address = reinterpret_cast<const void*>(g_clientBase + visoff::dwLocalPlayerController);
    if (!SafeReadMemory(address, &controller, sizeof(controller)))
        return 0;
    return controller;
}

static bool TryReadControllerField(
    std::uintptr_t controller, int offset, void* destination, std::size_t size) noexcept {
    if (!controller || offset <= 0
        || controller > (static_cast<std::uintptr_t>(-1) - static_cast<std::uintptr_t>(offset)))
        return false;
    return SafeReadMemory(reinterpret_cast<const void*>(controller + static_cast<std::uintptr_t>(offset)),
        destination, size);
}

// m_iPing is a 32-bit aligned field. Use an interlocked store so the UI/game
// thread can never observe a partially-written value while Local mode refreshes it.
static bool TryWriteControllerPing(
    std::uintptr_t controller, int offset, std::uint32_t value) noexcept {
    if (!controller || offset <= 0
        || controller > (static_cast<std::uintptr_t>(-1) - static_cast<std::uintptr_t>(offset)))
        return false;
    auto* destination = reinterpret_cast<void*>(controller + static_cast<std::uintptr_t>(offset));
    if ((reinterpret_cast<std::uintptr_t>(destination) & (alignof(LONG) - 1)) != 0
        || !IsWritableRange(destination, sizeof(LONG)))
        return false;
    __try {
        InterlockedExchange(reinterpret_cast<volatile LONG*>(destination),
            static_cast<LONG>(value));
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static void ClearVisualSnapshot() {
    g_visualSnapshotController = 0;
    g_visualOriginalPing = 0;
    g_visualSnapshotPingOffset = 0;
    g_visualSnapshotPingValid = false;
    g_visualSnapshotValid = false;
}

static void RestoreVisualSnapshot() {
    if (!g_visualSnapshotValid || !EnsureClientBase()) {
        ClearVisualSnapshot();
        return;
    }

    const auto currentController = ReadLocalPlayerController();
    // Do not write through a controller pointer retained across a death/map transition.
    if (currentController && currentController == g_visualSnapshotController) {
        if (g_visualSnapshotPingValid) {
            TryWriteControllerPing(currentController, g_visualSnapshotPingOffset,
                g_visualOriginalPing);
        }
    }

    ClearVisualSnapshot();
}

static void StopVisualInternal() {
    g_visualEnabled.store(0);
    g_visualValue.store(0);

    // Always join an existing worker, even if its enabled flag was cleared by
    // another shutdown path. The worker restores the snapshot before returning.
    if (g_visualThread) {
        WaitForSingleObject(g_visualThread, INFINITE);
        CloseHandle(g_visualThread);
        g_visualThread = nullptr;
    } else {
        // Normally there is no snapshot without a worker, but clear stale state defensively.
        ClearVisualSnapshot();
    }
}

static HANDLE CreateVisualRefreshTimer() noexcept {
    // Use the Windows high-resolution waitable timer when available. Resolve
    // dynamically so the DLL still loads on systems lacking this export.
    using create_timer_ex_fn = HANDLE (WINAPI *)(LPSECURITY_ATTRIBUTES, LPCWSTR, DWORD, DWORD);
    HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
    auto createEx = kernel
        ? reinterpret_cast<create_timer_ex_fn>(GetProcAddress(kernel, "CreateWaitableTimerExW"))
        : nullptr;
    if (createEx) {
        constexpr DWORD CREATE_WAITABLE_TIMER_HIGH_RESOLUTION_FLAG = 0x00000002;
        HANDLE timer = createEx(nullptr, nullptr,
            CREATE_WAITABLE_TIMER_HIGH_RESOLUTION_FLAG, TIMER_ALL_ACCESS);
        if (timer)
            return timer;
    }
    return CreateWaitableTimerW(nullptr, FALSE, nullptr);
}

static DWORD WINAPI VisualThread(LPVOID) {
    HANDLE refreshTimer = CreateVisualRefreshTimer();
    bool timerArmed = false;
    if (refreshTimer) {
        LARGE_INTEGER due{};
        due.QuadPart = -10000; // first tick after 1 ms
        timerArmed = SetWaitableTimer(refreshTimer, &due, 1, nullptr, nullptr, FALSE) != FALSE;
    }

    while (g_visualEnabled.load(std::memory_order_acquire)) {
        ULONGLONG observedHeartbeat = 0;
        if (LuaHeartbeatExpired(&observedHeartbeat)
            && g_lastLuaHeartbeatMs.load(std::memory_order_acquire) == observedHeartbeat
            && g_visualEnabled.exchange(0)) {
            g_visualValue.store(0);
            g_watchdogExpired.store(true, std::memory_order_release);
            break;
        }

        const auto ctrl = ReadLocalPlayerController();
        if (ctrl) {
            const int pOff = g_pingOffset.load();

            // A controller can be recreated after death/map transitions.
            // Take a fresh baseline for the currently active controller.
            if (!g_visualSnapshotValid || g_visualSnapshotController != ctrl) {
                ClearVisualSnapshot();
                g_visualSnapshotController = ctrl;
                g_visualSnapshotPingOffset = pOff;
                if (pOff > 0) {
                    g_visualSnapshotPingValid = TryReadControllerField(ctrl, pOff,
                        &g_visualOriginalPing, sizeof(g_visualOriginalPing));
                }
                g_visualSnapshotValid = g_visualSnapshotPingValid;
            }

            // Never modify the controller unless its original ping was captured;
            // otherwise shutdown would have no trustworthy value to restore.
            if (g_visualSnapshotValid && pOff > 0) {
                const std::uint32_t pingValue = static_cast<std::uint32_t>(g_visualValue.load());
                (void)TryWriteControllerPing(ctrl, pOff, pingValue);
            }
        }

        if (timerArmed)
            WaitForSingleObject(refreshTimer, INFINITE);
        else
            Sleep(1);
    }

    if (refreshTimer) {
        if (timerArmed)
            CancelWaitableTimer(refreshTimer);
        CloseHandle(refreshTimer);
    }
    RestoreVisualSnapshot();
    return 0;
}

static bool StartInternal() {
    if ((g_hookMask.load() & HOOK_WINSOCK_MASK) == 0) {
        if (!InstallHooks())
            return false;
    }

    if (!g_running.load()) {
        g_running.store(true);
        g_thread = CreateThread(nullptr, 0, SchedThread, nullptr, 0, nullptr);
        if (!g_thread) {
            g_running.store(false);
            return false;
        }
    }
    return true;
}

static void StopInternal() {
    // The kill-switch must be active before draining. From this point onward,
    // detours call the original Winsock APIs directly and Enqueue re-checks the
    // disabled state under g_queueMtx, so no new delayed packet can enter.
    g_enabled.store(0, std::memory_order_release);
    g_addedRttMs.store(0, std::memory_order_release);
    g_cv.notify_all();

    {
        std::unique_lock<std::mutex> lk(g_queueMtx);
        if (g_running.load(std::memory_order_acquire)) {
            // Keep the scheduler alive with g_enabled=false. Its flushNow path
            // releases queued datagrams immediately instead of waiting for the
            // original due timestamps. Do not stop the worker before this drain.
            g_cv.wait(lk, [] {
                return (g_queue.empty() && g_inFlightSends == 0)
                    || !g_running.load(std::memory_order_acquire);
            });
        }
    }

    g_running.store(false, std::memory_order_release);
    g_cv.notify_all();
    if (g_thread) {
        WaitForSingleObject(g_thread, INFINITE);
        CloseHandle(g_thread);
        g_thread = nullptr;
    }

    // Fallback for an unexpected worker exit: no worker remains, so release any
    // packets it left behind using the still-valid original Winsock trampolines.
    while (true) {
        PendingSend p{};
        {
            std::lock_guard<std::mutex> lk(g_queueMtx);
            if (g_queue.empty()) {
                g_queuedBytes = 0;
                g_inFlightSends = 0;
                break;
            }
            const std::size_t queuedBytes = PendingBytes(g_queue.top());
            try {
                p = g_queue.top();
            } catch (...) {
                g_queuedBytes -= (queuedBytes <= g_queuedBytes ? queuedBytes : g_queuedBytes);
                g_queue.pop();
                continue;
            }
            g_queue.pop();
            g_queuedBytes -= (queuedBytes <= g_queuedBytes ? queuedBytes : g_queuedBytes);
        }
        try {
            SendNow(p);
        } catch (...) {
            // Shutdown must not propagate C++ exceptions through the Lua FFI boundary.
        }
    }
}

struct ControlRequest {
    std::uint64_t sequence = 0;
    int mode = 0;
    int value = 0;
    bool syscallHook = false;
    bool shutdown = false;
};

static DWORD WINAPI ControlThread(LPVOID) noexcept;

static bool EnsureControlThread() noexcept {
    std::lock_guard<std::mutex> lock(g_controlMtx);
    if (g_controlThread) {
        const DWORD wait = WaitForSingleObject(g_controlThread, 0);
        if (wait == WAIT_TIMEOUT)
            return true;
        CloseHandle(g_controlThread);
        g_controlThread = nullptr;
    }

    g_controlThreadStop.store(false, std::memory_order_release);
    HANDLE thread = CreateThread(nullptr, 0, ControlThread, nullptr, 0, nullptr);
    if (!thread)
        return false;
    g_controlThread = thread;
    return true;
}

static int SubmitControlRequest(
    int mode, int value, bool updateSyscallHook, bool syscallHook, bool shutdown) noexcept {
    if (mode < -1 || mode > 2)
        return 0;
    if (!EnsureControlThread()) {
        g_controlStatus.store(-1, std::memory_order_release);
        return 0;
    }

    {
        std::lock_guard<std::mutex> lock(g_controlMtx);
        if (mode >= 0 || shutdown) {
            // Serialize the immediate kill-switch with the control thread's
            // final activation commit. A stale start request can never re-enable
            // effects after a newer Off/Local request has been accepted.
            g_enabled.store(0, std::memory_order_release);
            g_addedRttMs.store(0, std::memory_order_release);
            g_syscallHookEnabled.store(false, std::memory_order_release);
            g_visualEnabled.store(0, std::memory_order_release);
            g_visualValue.store(0, std::memory_order_release);
        }
        if (mode >= 0) {
            g_requestedMode = mode;
            g_requestedValue = (value < 0 ? 0 : (value > 5000 ? 5000 : value));
            if (mode == 0)
                g_requestedSyscallHook = false;
        }
        if (updateSyscallHook)
            g_requestedSyscallHook = syscallHook;
        if (shutdown) {
            g_requestedMode = 0;
            g_requestedValue = 0;
            g_requestedSyscallHook = false;
        }
        g_requestedShutdown = shutdown;
        ++g_controlRequestSeq;
        g_controlStatus.store(3, std::memory_order_release);
    }
    if (mode >= 0 || shutdown)
        g_cv.notify_all();
    g_controlCv.notify_one();
    return 1;
}

static void SetControlStatusIfCurrent(std::uint64_t sequence, int status) noexcept {
    std::lock_guard<std::mutex> lock(g_controlMtx);
    if (g_controlRequestSeq == sequence)
        g_controlStatus.store(status, std::memory_order_release);
}

static bool CommitPingSpikeStart(
    std::uint64_t sequence, int value, bool syscallHook) noexcept {
    std::lock_guard<std::mutex> lock(g_controlMtx);
    if (g_controlRequestSeq != sequence || g_requestedMode != 1 || g_requestedShutdown)
        return false;

    g_addedRttMs.store(value, std::memory_order_release);
    g_watchdogExpired.store(false, std::memory_order_release);
    RenewLuaHeartbeat();
    g_syscallHookEnabled.store(syscallHook && (g_hookMask.load() & HOOK_NTDEVIOCTL),
        std::memory_order_release);
    g_enabled.store(1, std::memory_order_release);
    g_activeMode.store(1, std::memory_order_release);
    g_controlStatus.store(1, std::memory_order_release);
    return true;
}

static bool CommitLocalStart(std::uint64_t sequence) noexcept {
    std::lock_guard<std::mutex> lock(g_controlMtx);
    if (g_controlRequestSeq != sequence || g_requestedMode != 2 || g_requestedShutdown)
        return false;

    g_watchdogExpired.store(false, std::memory_order_release);
    RenewLuaHeartbeat();
    g_visualEnabled.store(1, std::memory_order_release);
    g_activeMode.store(2, std::memory_order_release);
    g_controlStatus.store(2, std::memory_order_release);
    return true;
}

static void ClearRealFunctionPointers() noexcept {
    Real_sendto = nullptr;
    Real_send = nullptr;
    Real_WSASendTo = nullptr;
    Real_WSASend = nullptr;
    Real_WSASendMsg = nullptr;
    Real_NtDevIoCtl = nullptr;
}

static void UninstallAllLatencyHooks() noexcept {
    const int oldMask = g_hookMask.load(std::memory_order_acquire);
    if (oldMask == 0)
        return;

    // This runs only on the dedicated control thread, after g_enabled was
    // cleared and the scheduler worker has been joined/drained.
    const MH_STATUS disableStatus = MH_DisableHook(MH_ALL_HOOKS);
    const MH_STATUS uninitStatus = MH_Uninitialize();
    const bool minHookReleased = uninitStatus == MH_OK
        || uninitStatus == MH_ERROR_NOT_INITIALIZED;
    if (minHookReleased) {
        g_hookMask.store(0, std::memory_order_release);
        ClearRealFunctionPointers();
    }
    // If MinHook refuses teardown, keep the trampoline pointers and mask intact.
    // With g_enabled=false every detour is a pass-through; retaining valid
    // trampolines is safer than clearing pointers under still-installed hooks.
    (void)disableStatus;
}

static void ApplyControlRequest(const ControlRequest& request) noexcept {
    try {
        const int mode = request.mode;
        const int value = request.value;

        if (mode == 0) {
            g_enabled.store(0);
            g_addedRttMs.store(0);
            g_syscallHookEnabled.store(false);
            StopInternal();
            StopVisualInternal();
            UninstallAllLatencyHooks();
            g_activeMode.store(0, std::memory_order_release);
            g_lastLuaHeartbeatMs.store(0, std::memory_order_release);
            g_watchdogExpired.store(false, std::memory_order_release);

            SetControlStatusIfCurrent(request.sequence, 0);
            return;
        }

        if (mode == 1) {
            // If already in Ping Spike, only update the delay. Do not reinstall hooks.
            if (g_activeMode.load() != 1 || !g_running.load()) {
                g_enabled.store(0);
                g_addedRttMs.store(0);
                g_syscallHookEnabled.store(false);
                StopInternal();
                StopVisualInternal();
                UninstallAllLatencyHooks();

                if (!StartInternal()) {
                    g_enabled.store(0);
                    g_addedRttMs.store(0);
                    g_activeMode.store(0, std::memory_order_release);
                    SetControlStatusIfCurrent(request.sequence, -1);
                    return;
                }
            }

            bool afdReady = false;
            if (request.syscallHook)
                afdReady = InstallAfdHook();

            // Final activation is committed under the same mutex used by
            // SubmitControlRequest. If Off/Local arrived while hooks were being
            // installed, this stale Ping Spike request is discarded.
            if (!CommitPingSpikeStart(request.sequence, value, request.syscallHook && afdReady)) {
                g_enabled.store(0, std::memory_order_release);
                g_addedRttMs.store(0, std::memory_order_release);
                g_syscallHookEnabled.store(false, std::memory_order_release);
                StopInternal();
                StopVisualInternal();
                UninstallAllLatencyHooks();
                return;
            }
            return;
        }

        if (mode == 2) {
            // Local writes are also transitioned here so Ping Spike shutdown/join
            // never blocks the Lua callback.
            if (g_activeMode.load() != 2 || !g_visualEnabled.load()) {
                g_enabled.store(0);
                g_addedRttMs.store(0);
                g_syscallHookEnabled.store(false);
                StopInternal();
                StopVisualInternal();
                UninstallAllLatencyHooks();

                g_visualValue.store(value, std::memory_order_release);
                HANDLE thread = CreateThread(nullptr, 0, VisualThread, nullptr,
                    CREATE_SUSPENDED, nullptr);
                if (!thread) {
                    g_visualEnabled.store(0, std::memory_order_release);
                    g_activeMode.store(0, std::memory_order_release);
                    SetControlStatusIfCurrent(request.sequence, -1);
                    return;
                }

                // Do not let the worker write until the request is confirmed as
                // the newest request. A newer Off/Ping Spike request wins cleanly.
                if (!CommitLocalStart(request.sequence)) {
                    ResumeThread(thread);
                    WaitForSingleObject(thread, INFINITE);
                    CloseHandle(thread);
                    g_visualEnabled.store(0, std::memory_order_release);
                    return;
                }

                g_visualThread = thread;
                ResumeThread(thread);
            } else {
                g_visualValue.store(value, std::memory_order_release);
                RenewLuaHeartbeat();
                g_watchdogExpired.store(false, std::memory_order_release);
                SetControlStatusIfCurrent(request.sequence, 2);
            }
            return;
        }

        SetControlStatusIfCurrent(request.sequence, -1);
    } catch (...) {
        g_enabled.store(0, std::memory_order_release);
        g_addedRttMs.store(0, std::memory_order_release);
        g_syscallHookEnabled.store(false, std::memory_order_release);
        g_visualEnabled.store(0, std::memory_order_release);
        g_activeMode.store(0, std::memory_order_release);
        SetControlStatusIfCurrent(request.sequence, -1);
    }
}

static DWORD WINAPI ControlThread(LPVOID) noexcept {
    while (!g_controlThreadStop.load(std::memory_order_acquire)) {
        ControlRequest request{};
        {
            std::unique_lock<std::mutex> lock(g_controlMtx);
            g_controlCv.wait(lock, [] {
                return g_controlThreadStop.load(std::memory_order_acquire)
                    || g_controlProcessedSeq != g_controlRequestSeq;
            });
            if (g_controlThreadStop.load(std::memory_order_acquire))
                break;

            request.sequence = g_controlRequestSeq;
            request.mode = g_requestedMode;
            request.value = g_requestedValue;
            request.syscallHook = g_requestedSyscallHook;
            request.shutdown = g_requestedShutdown;
            g_controlProcessedSeq = request.sequence;
        }
        ApplyControlRequest(request);
    }
    return 0;
}

// Exports
extern "C" __declspec(dllexport)
int __cdecl fp_latency_heartbeat(void) noexcept {
    EnsureModulePinned();
    RenewLuaHeartbeat();
    return g_watchdogExpired.load(std::memory_order_acquire) ? 0 : 1;
}

// Retained as no-op exports for compatibility with Lua declarations/call sites.
extern "C" __declspec(dllexport)
int __cdecl fp_latency_diag_mark(int) noexcept {
    EnsureModulePinned();
    return 1;
}

extern "C" __declspec(dllexport)
int __cdecl fp_latency_diag_mode(int) noexcept {
    EnsureModulePinned();
    return 1;
}

extern "C" __declspec(dllexport)
int __cdecl fp_latency_request(int mode, int value) noexcept {
    EnsureModulePinned();
    if (mode < 0 || mode > 2)
        return 0;

    const int clampedValue = (value < 0 ? 0 : (value > 5000 ? 5000 : value));
    if (mode == 0) {
        // SubmitControlRequest applies the immediate bypass under the same lock
        // used by the control thread's final mode-activation commit.
        return SubmitControlRequest(0, 0, false, false, false);
    }

    RenewLuaHeartbeat();
    g_watchdogExpired.store(false, std::memory_order_release);

    if (mode == 1) {
        // Value-only updates on an active Ping Spike never enter the control
        // queue. The mode transition itself remains asynchronous.
        if (g_activeMode.load(std::memory_order_acquire) == 1
            && g_running.load(std::memory_order_acquire)
            && g_enabled.load(std::memory_order_acquire)) {
            g_addedRttMs.store(clampedValue, std::memory_order_release);
            return 1;
        }
        return SubmitControlRequest(1, clampedValue, false, false, false);
    }

    // Local value-only updates are an atomic scalar write. Do not restart the
    // Local worker or queue a control transition every frame for Ramp/Pulse.
    if (g_activeMode.load(std::memory_order_acquire) == 2
        && g_visualEnabled.load(std::memory_order_acquire)) {
        g_visualValue.store(clampedValue, std::memory_order_release);
        return 1;
    }

    // Entering Local immediately bypasses any previously installed network
    // detours and stops the previous Local writer before controller cleanup.
    return SubmitControlRequest(2, clampedValue, false, false, false);
}

extern "C" __declspec(dllexport)
int __cdecl fp_latency_status(void) noexcept {
    EnsureModulePinned();
    const int status = g_controlStatus.load(std::memory_order_acquire);
    const bool watchdogExpired = g_watchdogExpired.load(std::memory_order_acquire);
    if (watchdogExpired)
        return -1;

    if (status == 1 && !g_running.load(std::memory_order_acquire))
        return -1;
    if (status == 2 && !g_visualEnabled.load(std::memory_order_acquire))
        return -1;

    // Value updates are also queued, but they must not make an already-active
    // mode flicker to "pending" on every ramp/pulse tick. During a pending
    // request report the actually running mode; Lua compares it to selection.
    if (status == 3) {
        const int active = g_activeMode.load(std::memory_order_acquire);
        if (active == 1 && g_running.load(std::memory_order_acquire)
            && g_enabled.load(std::memory_order_acquire))
            return 1;
        if (active == 2 && g_visualEnabled.load(std::memory_order_acquire))
            return 2;
    }
    return status;
}

extern "C" __declspec(dllexport)
int __cdecl fp_latency_set(int enabled, int added_rtt_ms) noexcept {
    EnsureModulePinned();
    return fp_latency_request(enabled ? 1 : 0, enabled ? added_rtt_ms : 0);
}

extern "C" __declspec(dllexport)
int __cdecl fp_visual_ping_set(int enabled, int value) noexcept {
    EnsureModulePinned();
    return fp_latency_request(enabled ? 2 : 0, enabled ? value : 0);
}

extern "C" __declspec(dllexport)
void __cdecl fp_visual_set_offsets(int ping_off, int smoothed_off) {
    EnsureModulePinned();
    if (ping_off >= 0)
        g_pingOffset.store(ping_off);

    // Kept as a two-argument export for ABI compatibility with existing Lua.
    // The active object is a client.dll CCSPlayerController; it has no
    // m_flSmoothedPing field. Never write the server.dll layout into it.
    (void)smoothed_off;
}

extern "C" __declspec(dllexport)
int __cdecl fp_latency_set_syscall_hook(int enabled) noexcept {
    EnsureModulePinned();
    if (!enabled) {
        g_syscallHookEnabled.store(false, std::memory_order_release);
        return 1;
    }
    if (g_activeMode.load(std::memory_order_acquire) != 1)
        return 0;
    return SubmitControlRequest(-1, 0, true, true, false);
}

extern "C" __declspec(dllexport)
int __cdecl fp_shutdown(void) noexcept {
    EnsureModulePinned();
    return SubmitControlRequest(0, 0, true, false, true);
}

BOOL APIENTRY DllMain(HMODULE, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_DETACH) {
        // The module is pinned; process termination is the only expected detach.
        // Do not wait for worker threads or call MinHook while the loader lock is held.
        g_controlThreadStop.store(true, std::memory_order_release);
        g_enabled.store(0, std::memory_order_release);
        g_addedRttMs.store(0, std::memory_order_release);
        g_syscallHookEnabled.store(false, std::memory_order_release);
        g_running.store(false, std::memory_order_release);
        g_visualEnabled.store(0, std::memory_order_release);
        g_cv.notify_all();
        g_controlCv.notify_all();
    }
    return TRUE;
}
