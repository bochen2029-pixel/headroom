// spikes/t02_inherit.cpp — claim T2 (and A12): when headroom demotes a process from outside, do
// the processes it starts AFTERWARDS inherit the demotion? Four settings: priority class and
// affinity (documented as inherited; checked here as controls), memory priority and I/O priority
// (the open question, spec §8).
//
// CLASS: quiet. It changes only processes it started: a child that waits for a cue, and the
// grandchild the child starts on that cue. Both only sleep, and both are ended within seconds.
//
// Settles:   whether each of the four settings, applied to a running process from outside, is
//            carried into a process that one then creates with default flags.
// Does not:  cover processes created with explicit priority flags, or settings applied through a
//            job (T1 covers jobs).
//
// Output: a table for people, then one JSON line to paste into the lab notebook.
// Exit:   0 measured, 2 could not measure.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <tlhelp32.h>

#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <string>
#include <vector>

namespace {

using NtSetInformationProcessFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG);
using NtQueryInformationProcessFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
constexpr ULONG kProcessIoPriority = 33;  // PROCESSINFOCLASS value; not in the Win32 headers

NtSetInformationProcessFn g_nt_set = nullptr;
NtQueryInformationProcessFn g_nt_query = nullptr;

bool load_ntdll() {
    const HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    if (nt == nullptr) return false;
    g_nt_set = reinterpret_cast<NtSetInformationProcessFn>(GetProcAddress(nt, "NtSetInformationProcess"));
    g_nt_query = reinterpret_cast<NtQueryInformationProcessFn>(GetProcAddress(nt, "NtQueryInformationProcess"));
    return g_nt_set != nullptr && g_nt_query != nullptr;
}

std::wstring self_path() {
    std::vector<wchar_t> buf(32768);
    const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    return std::wstring(buf.data(), n);
}

std::wstring base_name(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

// Default flags on purpose: no priority-class flag, no job flags. That is the case being tested.
bool start(const std::wstring& self, const std::wstring& args, PROCESS_INFORMATION& pi) {
    std::wstring cmd = L"\"" + self + L"\" " + args;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    return CreateProcessW(self.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si,
                          &pi) != FALSE;
}

DWORD clamp_ms(const wchar_t* s) {
    const unsigned long ms = std::wcstoul(s, nullptr, 10);
    return ms > 60000ul ? 60000ul : static_cast<DWORD>(ms);  // nothing here outlives a minute
}

struct Settings {
    DWORD priority_class = 0;  // 0 = unreadable
    bool aff_ok = false;
    DWORD_PTR affinity = 0;
    bool mem_ok = false;
    ULONG memory = 0;
    bool io_ok = false;
    ULONG io = 0;
};

Settings read_settings(HANDLE h) {
    Settings s;
    s.priority_class = GetPriorityClass(h);
    DWORD_PTR pm = 0, sm = 0;
    if (GetProcessAffinityMask(h, &pm, &sm)) {
        s.aff_ok = true;
        s.affinity = pm;
    }
    MEMORY_PRIORITY_INFORMATION mpi{};
    if (GetProcessInformation(h, ProcessMemoryPriority, &mpi, sizeof(mpi))) {
        s.mem_ok = true;
        s.memory = mpi.MemoryPriority;
    }
    ULONG io = 0, len = 0;
    if (g_nt_query(h, kProcessIoPriority, &io, sizeof(io), &len) == 0) {
        s.io_ok = true;
        s.io = io;
    }
    return s;
}

const char* class_name(DWORD c) {
    switch (c) {
        case IDLE_PRIORITY_CLASS: return "idle";
        case BELOW_NORMAL_PRIORITY_CLASS: return "below_normal";
        case NORMAL_PRIORITY_CLASS: return "normal";
        case ABOVE_NORMAL_PRIORITY_CLASS: return "above_normal";
        case HIGH_PRIORITY_CLASS: return "high";
        case REALTIME_PRIORITY_CLASS: return "realtime";
        case 0: return "unreadable";
        default: return "other";
    }
}

std::string hex(uint64_t v) {
    char b[32];
    std::snprintf(b, sizeof(b), "0x%04llX", static_cast<unsigned long long>(v));
    return b;
}

std::string cell_class(const Settings& s) { return class_name(s.priority_class); }
std::string cell_aff(const Settings& s) { return s.aff_ok ? hex(s.affinity) : "unreadable"; }
std::string cell_mem(const Settings& s) { return s.mem_ok ? std::to_string(s.memory) : "unreadable"; }
std::string cell_io(const Settings& s) { return s.io_ok ? std::to_string(s.io) : "unreadable"; }

uint64_t filetime_u64(const FILETIME& f) { return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; }

uint64_t created(HANDLE h) {
    FILETIME c{}, e{}, k{}, u{};
    return GetProcessTimes(h, &c, &e, &k, &u) ? filetime_u64(c) : 0;
}

// The grandchild is found as the process whose parent is the child and whose image is ours, and
// is accepted only if it was created after the child: a recycled PID cannot pass that test.
DWORD find_grandchild(DWORD child_pid, const std::wstring& exe, DWORD timeout_ms) {
    const ULONGLONG until = GetTickCount64() + timeout_ms;
    while (GetTickCount64() < until) {
        const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe{};
            pe.dwSize = sizeof(pe);
            for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
                if (pe.th32ParentProcessID == child_pid && _wcsicmp(pe.szExeFile, exe.c_str()) == 0) {
                    CloseHandle(snap);
                    return pe.th32ProcessID;
                }
            }
            CloseHandle(snap);
        }
        Sleep(20);
    }
    return 0;
}

int child_mode(const std::wstring& self, const wchar_t* event_name, DWORD life_ms) {
    const HANDLE ev = OpenEventW(SYNCHRONIZE, FALSE, event_name);
    if (ev == nullptr) return 3;
    const DWORD w = WaitForSingleObject(ev, 15000);
    CloseHandle(ev);
    if (w != WAIT_OBJECT_0) return 4;
    PROCESS_INFORMATION pi{};
    if (!start(self, L"--sleep " + std::to_wstring(life_ms), pi)) return 5;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    Sleep(life_ms);
    return 0;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    const std::wstring self = self_path();
    if (argc >= 3 && std::wcscmp(argv[1], L"--sleep") == 0) {
        Sleep(clamp_ms(argv[2]));
        return 0;
    }
    if (!load_ntdll()) {
        std::printf("{\"spike\":\"t02_inherit\",\"error\":\"ntdll entry points not found\"}\n");
        return 2;
    }
    if (argc >= 4 && std::wcscmp(argv[1], L"--child") == 0) return child_mode(self, argv[2], clamp_ms(argv[3]));

    const Settings parent = read_settings(GetCurrentProcess());

    const std::wstring ev_name = L"Local\\headroom-t02-" + std::to_wstring(GetCurrentProcessId());
    const HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, ev_name.c_str());
    if (ev == nullptr) {
        std::printf("{\"spike\":\"t02_inherit\",\"error\":\"CreateEvent failed\"}\n");
        return 2;
    }
    PROCESS_INFORMATION child{};
    if (!start(self, L"--child " + ev_name + L" 15000", child)) {
        std::printf("{\"spike\":\"t02_inherit\",\"error\":\"could not start the child\"}\n");
        return 2;
    }
    CloseHandle(child.hThread);
    const Settings before = read_settings(child.hProcess);

    // The demotion headroom would apply to a bucket tree's root, from outside. The affinity is the
    // level-2 fence on this machine's layout: the last quarter of the logical processors cleared.
    DWORD_PTR pm = 0, sm = 0;
    GetProcessAffinityMask(GetCurrentProcess(), &pm, &sm);
    DWORD_PTR fence = sm;
    const int clear = std::popcount(static_cast<uint64_t>(sm)) / 4;
    for (int i = 0; i < clear; ++i) fence &= ~(static_cast<DWORD_PTR>(1) << (63 - std::countl_zero(static_cast<uint64_t>(fence))));

    const BOOL ok_class = SetPriorityClass(child.hProcess, BELOW_NORMAL_PRIORITY_CLASS);
    const BOOL ok_aff = SetProcessAffinityMask(child.hProcess, fence);
    MEMORY_PRIORITY_INFORMATION low{};
    low.MemoryPriority = MEMORY_PRIORITY_LOW;
    const BOOL ok_mem = SetProcessInformation(child.hProcess, ProcessMemoryPriority, &low, sizeof(low));
    ULONG io_low = 1;
    const LONG st_io = g_nt_set(child.hProcess, kProcessIoPriority, &io_low, sizeof(io_low));
    const Settings after = read_settings(child.hProcess);

    SetEvent(ev);
    const DWORD gpid = find_grandchild(child.dwProcessId, base_name(self), 5000);
    Settings grand;
    bool grand_ok = false;
    HANDLE gh = nullptr;
    if (gpid != 0) {
        gh = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_TERMINATE | SYNCHRONIZE, FALSE, gpid);
        if (gh != nullptr && created(gh) >= created(child.hProcess)) {
            grand = read_settings(gh);
            grand_ok = true;
        }
    }

    if (gh != nullptr) {
        TerminateProcess(gh, 0);
        WaitForSingleObject(gh, 5000);
        CloseHandle(gh);
    }
    TerminateProcess(child.hProcess, 0);
    WaitForSingleObject(child.hProcess, 5000);
    CloseHandle(child.hProcess);
    CloseHandle(ev);

    const auto verdict = [&](bool same) { return !grand_ok ? "?" : same ? "YES" : "no"; };
    const bool inh_class = grand_ok && grand.priority_class == after.priority_class;
    const bool inh_aff = grand_ok && grand.aff_ok && after.aff_ok && grand.affinity == after.affinity;
    const bool inh_mem = grand_ok && grand.mem_ok && after.mem_ok && grand.memory == after.memory;
    const bool inh_io = grand_ok && grand.io_ok && after.io_ok && grand.io == after.io;

    std::printf("T2: is a demotion applied from outside inherited by later children? (quiet)\n");
    std::printf("  applied to the child: class below_normal (%s), affinity %s (%s), memory priority 2 (%s), "
                "I/O priority 1 (status 0x%08lX)\n",
                ok_class ? "ok" : "FAILED", hex(fence).c_str(), ok_aff ? "ok" : "FAILED", ok_mem ? "ok" : "FAILED",
                static_cast<unsigned long>(st_io));
    std::printf("  grandchild: %s\n\n", grand_ok ? "found (created after the child, parent = child)" : "NOT FOUND");
    std::printf("  %-16s  %-12s  %-12s  %-14s  %-14s  %s\n", "setting", "this process", "child before",
                "child after", "grandchild", "inherited?");
    std::printf("  %-16s  %-12s  %-12s  %-14s  %-14s  %s\n", "priority class", cell_class(parent).c_str(),
                cell_class(before).c_str(), cell_class(after).c_str(), grand_ok ? cell_class(grand).c_str() : "-",
                verdict(inh_class));
    std::printf("  %-16s  %-12s  %-12s  %-14s  %-14s  %s\n", "affinity", cell_aff(parent).c_str(),
                cell_aff(before).c_str(), cell_aff(after).c_str(), grand_ok ? cell_aff(grand).c_str() : "-",
                verdict(inh_aff));
    std::printf("  %-16s  %-12s  %-12s  %-14s  %-14s  %s\n", "memory priority", cell_mem(parent).c_str(),
                cell_mem(before).c_str(), cell_mem(after).c_str(), grand_ok ? cell_mem(grand).c_str() : "-",
                verdict(inh_mem));
    std::printf("  %-16s  %-12s  %-12s  %-14s  %-14s  %s\n\n", "I/O priority", cell_io(parent).c_str(),
                cell_io(before).c_str(), cell_io(after).c_str(), grand_ok ? cell_io(grand).c_str() : "-",
                verdict(inh_io));

    const auto jset = [](const Settings& s) {
        return "{\"class\":\"" + std::string(class_name(s.priority_class)) + "\",\"affinity\":\"" + cell_aff(s) +
               "\",\"memory\":" + (s.mem_ok ? std::to_string(s.memory) : std::string("null")) +
               ",\"io\":" + (s.io_ok ? std::to_string(s.io) : std::string("null")) + "}";
    };
    std::printf("{\"spike\":\"t02_inherit\",\"parent\":%s,\"child_before\":%s,\"child_after\":%s,\"grandchild\":%s,"
                "\"inherited\":{\"class\":%s,\"affinity\":%s,\"memory\":%s,\"io\":%s}}\n",
                jset(parent).c_str(), jset(before).c_str(), jset(after).c_str(),
                grand_ok ? jset(grand).c_str() : "null", inh_class ? "true" : "false", inh_aff ? "true" : "false",
                inh_mem ? "true" : "false", inh_io ? "true" : "false");
    return grand_ok ? 0 : 2;
}
