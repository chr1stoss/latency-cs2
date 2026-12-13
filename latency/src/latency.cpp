#include <winsock2.h>
#include <windows.h>
#include <ws2tcpip.h>
#include <MinHook.h>

typedef LONG NTSTATUS;

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <queue>
#include <vector>

#pragma comment(lib, "ws2_32.lib")

#ifndef IOCTL_AFD_SEND_DATAGRAM
#define IOCTL_AFD_SEND_DATAGRAM 0x12047
#endif

using sendto_fn    = int (WSAAPI *)(SOCKET, const char*, int, int, const sockaddr*, int);
using send_fn      = int (WSAAPI *)(SOCKET, const char*, int, int);
using WSASendToFn  = int (WSAAPI *)(SOCKET, LPWSABUF, DWORD, LPDWORD, DWORD, const sockaddr*, int, LPWSAOVERLAPPED, LPWSAOVERLAPPED_COMPLETION_ROUTINE);
using WSASendFn    = int (WSAAPI *)(SOCKET, LPWSABUF, DWORD, LPDWORD, DWORD, LPWSAOVERLAPPED, LPWSAOVERLAPPED_COMPLETION_ROUTINE);
using WSASendMsgFn = int (WSAAPI *)(SOCKET, LPWSAMSG, DWORD, LPDWORD, LPWSAOVERLAPPED, LPWSAOVERLAPPED_COMPLETION_ROUTINE);
using NtDevIoCtlFn = NTSTATUS (NTAPI *)(HANDLE, HANDLE, PVOID, PVOID, PVOID, ULONG, PVOID, ULONG, PVOID, ULONG);

static sendto_fn     Real_sendto     = nullptr;
static send_fn       Real_send       = nullptr;
static WSASendToFn   Real_WSASendTo  = nullptr;
static WSASendFn     Real_WSASend    = nullptr;
static WSASendMsgFn  Real_WSASendMsg = nullptr;
static NtDevIoCtlFn  Real_NtDevIoCtl = nullptr;

enum : int { HOOK_SENDTO = 1, HOOK_SEND = 2, HOOK_WSASENDTO = 4, HOOK_WSASEND = 8, HOOK_WSASENDMSG = 16, HOOK_NTDEVIOCTL = 32 };
static std::atomic<int>  g_hookMask{0};
static std::atomic<int>  g_enabled{0};
static std::atomic<int>  g_addedRttMs{0};
static std::atomic<bool> g_running{false};
static std::atomic<bool> g_syscallHookEnabled{false};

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
    bool operator()(const PendingSend& a, const PendingSend& b) const { return a.due > b.due; }
};
static std::priority_queue<PendingSend, std::vector<PendingSend>, PendingCmp> g_queue;
static std::mutex g_queueMtx;
static std::condition_variable g_cv;
static HANDLE g_thread = nullptr;

static bool IsUdp(SOCKET s) {
    int type = 0, len = sizeof(type);
    if (getsockopt(s, SOL_SOCKET, SO_TYPE, (char*)&type, &len) != 0) return true;
    return type == SOCK_DGRAM;
}

static void SendNow(PendingSend& p) {
    DWORD sent = 0;
    switch (p.kind) {
        case HOOK_SENDTO:
            if (Real_sendto) Real_sendto(p.s, p.buf.data(), (int)p.buf.size(), (int)p.flags, (sockaddr*)&p.to, p.toLen);
            break;
        case HOOK_SEND:
            if (Real_send) Real_send(p.s, p.buf.data(), (int)p.buf.size(), (int)p.flags);
            break;
        case HOOK_WSASENDTO: {
            WSABUF wb{ (ULONG)p.buf.size(), p.buf.data() };
            if (Real_WSASendTo) Real_WSASendTo(p.s, &wb, 1, &sent, p.flags, (sockaddr*)&p.to, p.toLen, nullptr, nullptr);
            break;
        }
        case HOOK_WSASEND: {
            WSABUF wb{ (ULONG)p.buf.size(), p.buf.data() };
            if (Real_WSASend) Real_WSASend(p.s, &wb, 1, &sent, p.flags, nullptr, nullptr);
            break;
        }
        case HOOK_WSASENDMSG: {
            WSABUF wb{ (ULONG)p.buf.size(), p.buf.data() };
            WSAMSG m{};
            m.name = p.toLen > 0 ? (sockaddr*)&p.to : nullptr;
            m.namelen = p.toLen;
            m.lpBuffers = &wb;
            m.dwBufferCount = 1;
            m.Control.buf = p.ctrl.empty() ? nullptr : p.ctrl.data();
            m.Control.len = (ULONG)p.ctrl.size();
            m.dwFlags = p.flags;
            if (Real_WSASendMsg) { DWORD s2 = 0; Real_WSASendMsg(p.s, &m, p.flags, &s2, nullptr, nullptr); }
            break;
        }
    }
}

static DWORD WINAPI SchedThread(LPVOID) {
    while (g_running.load()) {
        std::unique_lock<std::mutex> lk(g_queueMtx);
        if (g_queue.empty()) {
            g_cv.wait_for(lk, std::chrono::milliseconds(20),
                          [] { return !g_queue.empty() || !g_running.load(); });
            continue;
        }
        auto now = std::chrono::steady_clock::now();
        if (g_queue.top().due > now) { g_cv.wait_until(lk, g_queue.top().due); continue; }
        PendingSend p = g_queue.top();
        g_queue.pop();
        lk.unlock();
        SendNow(p);
    }
    return 0;
}

static bool Enqueue(PendingSend&& p) {
    if (!g_running.load() || !g_enabled.load() || g_addedRttMs.load() <= 0) return false;
    p.due = std::chrono::steady_clock::now() + std::chrono::milliseconds(g_addedRttMs.load());
    {
        std::lock_guard<std::mutex> lk(g_queueMtx);
        g_queue.push(std::move(p));
    }
    g_cv.notify_one();
    return true;
}

static int WSAAPI Detour_sendto(SOCKET s, const char* buf, int len, int flags, const sockaddr* to, int tolen) {
    if (!g_enabled.load() || g_addedRttMs.load() <= 0 || !to || !buf || len <= 0
        || (to->sa_family != AF_INET && to->sa_family != AF_INET6) || !IsUdp(s))
        return Real_sendto(s, buf, len, flags, to, tolen);
    PendingSend p; p.s = s; p.kind = HOOK_SENDTO; p.flags = (DWORD)flags;
    std::memcpy(&p.to, to, tolen); p.toLen = tolen;
    p.buf.assign(buf, buf + len);
    if (!Enqueue(std::move(p))) return Real_sendto(s, buf, len, flags, to, tolen);
    return len;
}

static int WSAAPI Detour_send(SOCKET s, const char* buf, int len, int flags) {
    if (!g_enabled.load() || g_addedRttMs.load() <= 0 || !buf || len <= 0 || !IsUdp(s))
        return Real_send(s, buf, len, flags);
    PendingSend p; p.s = s; p.kind = HOOK_SEND; p.flags = (DWORD)flags;
    p.toLen = sizeof(sockaddr_storage);
    if (getpeername(s, (sockaddr*)&p.to, &p.toLen) != 0) return Real_send(s, buf, len, flags);
    p.buf.assign(buf, buf + len);
    if (!Enqueue(std::move(p))) return Real_send(s, buf, len, flags);
    return len;
}

static int WSAAPI Detour_WSASendTo(
    SOCKET s, LPWSABUF bufs, DWORD cnt, LPDWORD sent,
    DWORD flags, const sockaddr* to, int tolen,
    LPWSAOVERLAPPED ov, LPWSAOVERLAPPED_COMPLETION_ROUTINE cr)
{
    if (!g_enabled.load() || g_addedRttMs.load() <= 0 || !to
        || (to->sa_family != AF_INET && to->sa_family != AF_INET6)
        || !IsUdp(s) || cnt == 0 || cnt > 16 || ov)
        return Real_WSASendTo(s, bufs, cnt, sent, flags, to, tolen, ov, cr);
    PendingSend p; p.s = s; p.kind = HOOK_WSASENDTO; p.flags = flags;
    std::memcpy(&p.to, to, tolen); p.toLen = tolen;
    size_t total = 0; for (DWORD i = 0; i < cnt; ++i) total += bufs[i].len;
    p.buf.resize(total); size_t off = 0;
    for (DWORD i = 0; i < cnt; ++i) { std::memcpy(p.buf.data() + off, bufs[i].buf, bufs[i].len); off += bufs[i].len; }
    if (!Enqueue(std::move(p))) return Real_WSASendTo(s, bufs, cnt, sent, flags, to, tolen, ov, cr);
    if (sent) *sent = (DWORD)total;
    return 0;
}

static int WSAAPI Detour_WSASend(
    SOCKET s, LPWSABUF bufs, DWORD cnt, LPDWORD sent,
    DWORD flags, LPWSAOVERLAPPED ov, LPWSAOVERLAPPED_COMPLETION_ROUTINE cr)
{
    if (!g_enabled.load() || g_addedRttMs.load() <= 0 || !IsUdp(s) || cnt == 0 || cnt > 16 || ov)
        return Real_WSASend(s, bufs, cnt, sent, flags, ov, cr);
    PendingSend p; p.s = s; p.kind = HOOK_WSASEND; p.flags = flags;
    p.toLen = sizeof(sockaddr_storage);
    if (getpeername(s, (sockaddr*)&p.to, &p.toLen) != 0)
        return Real_WSASend(s, bufs, cnt, sent, flags, ov, cr);
    size_t total = 0; for (DWORD i = 0; i < cnt; ++i) total += bufs[i].len;
    p.buf.resize(total); size_t off = 0;
    for (DWORD i = 0; i < cnt; ++i) { std::memcpy(p.buf.data() + off, bufs[i].buf, bufs[i].len); off += bufs[i].len; }
    if (!Enqueue(std::move(p))) return Real_WSASend(s, bufs, cnt, sent, flags, ov, cr);
    if (sent) *sent = (DWORD)total;
    return 0;
}

static int WSAAPI Detour_WSASendMsg(
    SOCKET s, LPWSAMSG msg, DWORD dwFlags, LPDWORD sent,
    LPWSAOVERLAPPED ov, LPWSAOVERLAPPED_COMPLETION_ROUTINE cr)
{
    if (!g_enabled.load() || g_addedRttMs.load() <= 0 || !msg
        || msg->dwBufferCount == 0 || msg->dwBufferCount > 16 || !IsUdp(s) || ov)
        return Real_WSASendMsg(s, msg, dwFlags, sent, ov, cr);

    PendingSend p; p.s = s; p.kind = HOOK_WSASENDMSG; p.flags = msg->dwFlags;
    if (msg->name && msg->namelen > 0) {
        std::memcpy(&p.to, msg->name, msg->namelen); p.toLen = msg->namelen;
    } else {
        p.toLen = sizeof(sockaddr_storage);
        if (getpeername(s, (sockaddr*)&p.to, &p.toLen) != 0)
            return Real_WSASendMsg(s, msg, dwFlags, sent, ov, cr);
    }
    size_t total = 0;
    for (DWORD i = 0; i < msg->dwBufferCount; ++i) total += msg->lpBuffers[i].len;
    p.buf.resize(total); size_t off = 0;
    for (DWORD i = 0; i < msg->dwBufferCount; ++i) {
        std::memcpy(p.buf.data() + off, msg->lpBuffers[i].buf, msg->lpBuffers[i].len);
        off += msg->lpBuffers[i].len;
    }
    if (msg->Control.len > 0 && msg->Control.buf)
        p.ctrl.assign(msg->Control.buf, msg->Control.buf + msg->Control.len);
    if (!Enqueue(std::move(p))) return Real_WSASendMsg(s, msg, dwFlags, sent, ov, cr);
    if (sent) *sent = (DWORD)total;
    return 0;
}

static NTSTATUS NTAPI Detour_NtDeviceIoControlFile(
    HANDLE FileHandle, HANDLE Event, PVOID ApcRoutine, PVOID ApcContext,
    PVOID IoStatusBlock, ULONG IoControlCode,
    PVOID InputBuffer, ULONG InputBufferLength,
    PVOID OutputBuffer, ULONG OutputBufferLength)
{
    if (!g_syscallHookEnabled.load() || !g_enabled.load() || g_addedRttMs.load() <= 0
        || IoControlCode != IOCTL_AFD_SEND_DATAGRAM
        || Event || ApcRoutine || !InputBuffer || InputBufferLength == 0)
        return Real_NtDevIoCtl(FileHandle, Event, ApcRoutine, ApcContext,
            IoStatusBlock, IoControlCode, InputBuffer, InputBufferLength,
            OutputBuffer, OutputBufferLength);

    std::vector<char> inCopy((char*)InputBuffer, (char*)InputBuffer + InputBufferLength);
    std::vector<char> outCopy;
    if (OutputBuffer && OutputBufferLength > 0) outCopy.resize(OutputBufferLength);
    Sleep(g_addedRttMs.load());
    NTSTATUS st = Real_NtDevIoCtl(FileHandle, Event, ApcRoutine, ApcContext,
        IoStatusBlock, IoControlCode,
        inCopy.data(), InputBufferLength,
        outCopy.empty() ? nullptr : outCopy.data(), OutputBufferLength);
    if (OutputBuffer && OutputBufferLength > 0 && !outCopy.empty())
        std::memcpy(OutputBuffer, outCopy.data(), OutputBufferLength);
    return st;
}

static bool InstallHooks() {
    MH_STATUS initSt = MH_Initialize();
    if (initSt != MH_OK && initSt != MH_ERROR_ALREADY_INITIALIZED) return false;
    HMODULE ws2 = GetModuleHandleW(L"ws2_32.dll");
    if (!ws2) ws2 = LoadLibraryW(L"ws2_32.dll");
    if (!ws2) return false;
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    if (!nt) nt = LoadLibraryW(L"ntdll.dll");

    int mask = 0;
    auto try_hook = [&](void* target, void* detour, void** orig, int bit) {
        if (!target) return;
        if (MH_CreateHook(target, detour, orig) == MH_OK) {
            if (MH_EnableHook(target) == MH_OK) mask |= bit;
        }
    };
    try_hook((void*)GetProcAddress(ws2, "sendto"),    &Detour_sendto,    (void**)&Real_sendto,    HOOK_SENDTO);
    try_hook((void*)GetProcAddress(ws2, "send"),      &Detour_send,      (void**)&Real_send,      HOOK_SEND);
    try_hook((void*)GetProcAddress(ws2, "WSASendTo"), &Detour_WSASendTo, (void**)&Real_WSASendTo, HOOK_WSASENDTO);
    try_hook((void*)GetProcAddress(ws2, "WSASend"),   &Detour_WSASend,   (void**)&Real_WSASend,   HOOK_WSASEND);
    try_hook((void*)GetProcAddress(ws2, "WSASendMsg"),&Detour_WSASendMsg,(void**)&Real_WSASendMsg,HOOK_WSASENDMSG);
    if (nt) try_hook((void*)GetProcAddress(nt, "NtDeviceIoControlFile"),
                     &Detour_NtDeviceIoControlFile, (void**)&Real_NtDevIoCtl, HOOK_NTDEVIOCTL);
    g_hookMask.store(mask);
    return mask != 0;
}

// Visual ping
namespace visoff {
    // Need to update after CS2 new patch
    constexpr std::uintptr_t dwLocalPlayerController = 0x2536300;
    constexpr std::ptrdiff_t m_iPing                 = 0x838;
    constexpr std::ptrdiff_t m_flSmoothedPing        = 0x938;
}

static std::atomic<int>  g_visualEnabled{0};
static std::atomic<int>  g_visualValue{0};
static std::atomic<int>  g_pingOffset{(int)visoff::m_iPing};
static std::atomic<int>  g_smoothedOffset{(int)visoff::m_flSmoothedPing};
static HANDLE            g_visualThread = nullptr;
static uintptr_t         g_clientBase   = 0;

static bool EnsureClientBase() {
    if (g_clientBase) return true;
    HMODULE h = GetModuleHandleW(L"client.dll");
    if (!h) return false;
    g_clientBase = reinterpret_cast<uintptr_t>(h);
    return true;
}

static void StopVisualInternal() {
    if (g_visualEnabled.exchange(0)) {
        if (g_visualThread) {
            WaitForSingleObject(g_visualThread, 1000);
            CloseHandle(g_visualThread);
            g_visualThread = nullptr;
        }
    }
}

static DWORD WINAPI VisualThread(LPVOID) {
    while (g_visualEnabled.load()) {
        if (EnsureClientBase()) {
            uintptr_t ctrl = *reinterpret_cast<uintptr_t*>(g_clientBase + visoff::dwLocalPlayerController);
            if (ctrl) {
                int v = g_visualValue.load();
                int pOff = g_pingOffset.load();
                int sOff = g_smoothedOffset.load();
                if (pOff > 0) *reinterpret_cast<uint32_t*>(ctrl + pOff) = (uint32_t)v;
                if (sOff > 0) *reinterpret_cast<float*>(ctrl + sOff)    = (float)v;
            }
        }
        Sleep(2);
    }
    return 0;
}

static bool StartInternal() {
    if (g_hookMask.load() == 0) {
        if (!InstallHooks()) return false;
    }
    if (!g_running.load()) {
        g_running.store(true);
        g_thread = CreateThread(nullptr, 0, SchedThread, nullptr, 0, nullptr);
    }
    return true;
}

static void StopInternal() {
    if (!g_running.exchange(false)) return;
    g_cv.notify_all();
    if (g_thread) { WaitForSingleObject(g_thread, 2000); CloseHandle(g_thread); g_thread = nullptr; }
    while (true) {
        PendingSend p;
        { std::lock_guard<std::mutex> lk(g_queueMtx); if (g_queue.empty()) break; p = g_queue.top(); g_queue.pop(); }
        SendNow(p);
    }
}

// exports
extern "C" __declspec(dllexport)
int __cdecl fp_latency_set(int enabled, int added_rtt_ms) {
    if (enabled) {
        StopVisualInternal();
        if (!StartInternal()) return 0;
        int v = added_rtt_ms < 0 ? 0 : (added_rtt_ms > 5000 ? 5000 : added_rtt_ms);
        g_addedRttMs.store(v);
        g_enabled.store(1);
    } else {
        g_enabled.store(0);
        StopInternal();
    }
    return 1;
}

extern "C" __declspec(dllexport)
int __cdecl fp_visual_ping_set(int enabled, int value) {
    if (enabled) {
        if (g_enabled.exchange(0)) StopInternal();
        g_visualValue.store(value);
        if (!g_visualEnabled.exchange(1)) {
            g_visualThread = CreateThread(nullptr, 0, VisualThread, nullptr, 0, nullptr);
        }
    } else {
        StopVisualInternal();
    }
    return 1;
}

extern "C" __declspec(dllexport)
void __cdecl fp_visual_set_offsets(int ping_off, int smoothed_off) {
    if (ping_off >= 0)     g_pingOffset.store(ping_off);
    if (smoothed_off >= 0) g_smoothedOffset.store(smoothed_off);
}

extern "C" __declspec(dllexport)
int __cdecl fp_latency_set_syscall_hook(int enabled) {
    g_syscallHookEnabled.store(enabled != 0);
    return 1;
}

extern "C" __declspec(dllexport)
int __cdecl fp_shutdown(void) {
    g_enabled.store(0);
    g_visualEnabled.store(0);
    g_running.store(false);
    g_cv.notify_all();
    if (g_thread)       { WaitForSingleObject(g_thread, 2000);       CloseHandle(g_thread);       g_thread = nullptr; }
    if (g_visualThread) { WaitForSingleObject(g_visualThread, 2000); CloseHandle(g_visualThread); g_visualThread = nullptr; }
    MH_DisableHook(MH_ALL_HOOKS);
    MH_Uninitialize();
    return 1;
}

BOOL APIENTRY DllMain(HMODULE, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_DETACH) {
        g_enabled.store(0);
        g_visualEnabled.store(0);
        g_running.store(false);
        g_cv.notify_all();
        if (g_thread)       { WaitForSingleObject(g_thread, 2000);       CloseHandle(g_thread);       g_thread = nullptr; }
        if (g_visualThread) { WaitForSingleObject(g_visualThread, 2000); CloseHandle(g_visualThread); g_visualThread = nullptr; }
        MH_DisableHook(MH_ALL_HOOKS);
        MH_Uninitialize();
    }
    return TRUE;
}