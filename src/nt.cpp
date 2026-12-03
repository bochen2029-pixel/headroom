// headroom · nt.cpp — see nt.h.
#include "nt.h"

#include <cstddef>

namespace headroom::nt {

static_assert(offsetof(ProcessEntry, ImageName) == offsetof(SYSTEM_PROCESS_INFORMATION, ImageName));
static_assert(offsetof(ProcessEntry, UniqueProcessId) == offsetof(SYSTEM_PROCESS_INFORMATION, UniqueProcessId));
static_assert(offsetof(ProcessEntry, HandleCount) == offsetof(SYSTEM_PROCESS_INFORMATION, HandleCount));
static_assert(offsetof(ProcessEntry, SessionId) == offsetof(SYSTEM_PROCESS_INFORMATION, SessionId));
static_assert(offsetof(ProcessEntry, WorkingSetSize) == offsetof(SYSTEM_PROCESS_INFORMATION, WorkingSetSize));
static_assert(offsetof(ProcessEntry, PagefileUsage) == offsetof(SYSTEM_PROCESS_INFORMATION, PagefileUsage));
static_assert(offsetof(ProcessEntry, PrivatePageCount) == offsetof(SYSTEM_PROCESS_INFORMATION, PrivatePageCount));
static_assert(sizeof(ProcessEntry) == sizeof(SYSTEM_PROCESS_INFORMATION), "the threads' records start right after an entry");

namespace {

// The real signatures take enum classes, which are 32 bits wide; ULONG is the same in the
// calling convention.
using QuerySystemFn = LONG(NTAPI*)(ULONG, PVOID, ULONG, PULONG);
using QueryProcessFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
using SetProcessFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG);
using QueryThreadFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
using ProcessFn = LONG(NTAPI*)(HANDLE);

QuerySystemFn g_query_system = nullptr;
QueryProcessFn g_query_process = nullptr;
SetProcessFn g_set_process = nullptr;
QueryThreadFn g_query_thread = nullptr;
ProcessFn g_suspend = nullptr;
ProcessFn g_resume = nullptr;

constexpr ULONG kSystemProcessInformation = 5;
constexpr ULONG kProcessIoPriority = 33;
constexpr ULONG kProcessCommandLineInformation = 60;
constexpr ULONG kThreadSuspendCount = 35;
constexpr LONG kInfoLengthMismatch = static_cast<LONG>(0xC0000004ul);
constexpr LONG kBufferTooSmall = static_cast<LONG>(0xC0000023ul);
constexpr LONG kBufferOverflow = static_cast<LONG>(0x80000005ul);

}  // namespace

bool init() {
    const auto all = [] {
        return g_query_system != nullptr && g_query_process != nullptr && g_set_process != nullptr && g_query_thread != nullptr &&
               g_suspend != nullptr && g_resume != nullptr;
    };
    if (all()) return true;
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll == nullptr) return false;
    g_query_system = reinterpret_cast<QuerySystemFn>(GetProcAddress(ntdll, "NtQuerySystemInformation"));
    g_query_process = reinterpret_cast<QueryProcessFn>(GetProcAddress(ntdll, "NtQueryInformationProcess"));
    g_set_process = reinterpret_cast<SetProcessFn>(GetProcAddress(ntdll, "NtSetInformationProcess"));
    g_query_thread = reinterpret_cast<QueryThreadFn>(GetProcAddress(ntdll, "NtQueryInformationThread"));
    g_suspend = reinterpret_cast<ProcessFn>(GetProcAddress(ntdll, "NtSuspendProcess"));
    g_resume = reinterpret_cast<ProcessFn>(GetProcAddress(ntdll, "NtResumeProcess"));
    return all();
}

long suspend_process(HANDLE process) { return init() ? g_suspend(process) : -1; }
long resume_process(HANDLE process) { return init() ? g_resume(process) : -1; }

bool process_table(std::vector<uint8_t>& buf) {
    if (!init()) return false;
    if (buf.size() < (1u << 20)) buf.resize(1u << 20);
    for (int tries = 0; tries < 8; ++tries) {
        ULONG need = 0;
        const LONG st = g_query_system(kSystemProcessInformation, buf.data(), static_cast<ULONG>(buf.size()), &need);
        if (st == 0) return true;
        if (st != kInfoLengthMismatch) return false;
        buf.resize(static_cast<size_t>(need) + (256u << 10));  // the table grows between calls
    }
    return false;
}

bool command_line(HANDLE process, std::wstring& out) {
    if (!init()) return false;
    std::vector<uint8_t> buf(1024);
    for (int tries = 0; tries < 4; ++tries) {
        ULONG need = 0;
        const LONG st =
            g_query_process(process, kProcessCommandLineInformation, buf.data(), static_cast<ULONG>(buf.size()), &need);
        if (st == 0) {
            const auto* us = reinterpret_cast<const UNICODE_STRING*>(buf.data());
            if (us->Buffer == nullptr)
                out.clear();
            else
                out.assign(us->Buffer, us->Length / sizeof(wchar_t));
            return true;
        }
        if (st != kInfoLengthMismatch && st != kBufferTooSmall && st != kBufferOverflow) return false;
        buf.resize(need > buf.size() ? need : buf.size() * 2);
    }
    return false;
}

bool io_priority(HANDLE process, ULONG& out) {
    if (!init()) return false;
    ULONG v = 0, len = 0;
    if (g_query_process(process, kProcessIoPriority, &v, sizeof(v), &len) != 0) return false;
    out = v;
    return true;
}

long set_io_priority(HANDLE process, ULONG level) {
    if (!init()) return -1;
    ULONG v = level;
    return g_set_process(process, kProcessIoPriority, &v, sizeof(v));
}

bool suspend_count(HANDLE thread, ULONG& out) {
    if (!init()) return false;
    ULONG v = 0, len = 0;
    if (g_query_thread(thread, kThreadSuspendCount, &v, sizeof(v), &len) != 0) return false;
    out = v;
    return true;
}

bool held_suspended(const ProcessEntry& e, const uint8_t* end) {
    constexpr ULONG kWaiting = 5, kSuspended = 5;
    const auto* t = reinterpret_cast<const SYSTEM_THREAD_INFORMATION*>(reinterpret_cast<const uint8_t*>(&e) + sizeof(ProcessEntry));
    if (e.NumberOfThreads == 0) return false;
    for (ULONG i = 0; i < e.NumberOfThreads; ++i, ++t) {
        if (reinterpret_cast<const uint8_t*>(t + 1) > end) return false;
        if (t->ThreadState == kWaiting && t->WaitReason == kSuspended) continue;
        const HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, pid_of(t->ClientId.UniqueThread));
        if (h == nullptr) return false;
        ULONG n = 0;
        const bool held = suspend_count(h, n) && n >= 1;
        CloseHandle(h);
        if (!held) return false;
    }
    return true;
}

namespace {
DWORD WINAPI returns_at_once(LPVOID) { return 0; }
}  // namespace

void selftest(Checks& c) {
    check(c, init(), "nt: the ntdll entry points resolve");
    std::vector<uint8_t> buf;
    const bool ok = process_table(buf);
    check(c, ok, "nt: the process table can be read");
    bool found = false, created_matches = false;
    size_t n = 0;
    if (ok) {
        FILETIME cr{}, ex{}, ke{}, us{};
        GetProcessTimes(GetCurrentProcess(), &cr, &ex, &ke, &us);
        for_each_process(buf, [&](const ProcessEntry& e) {
            ++n;
            if (pid_of(e.UniqueProcessId) == GetCurrentProcessId()) {
                found = true;
                created_matches = static_cast<uint64_t>(e.CreateTime.QuadPart) == ft64(cr);
            }
        });
    }
    check(c, found && n > 10, "nt: the table lists this process among others");
    check(c, created_matches, "nt: this process's creation time in the table equals GetProcessTimes");
    std::wstring cmd;
    check(c, command_line(GetCurrentProcess(), cmd) && !cmd.empty(), "nt: this process's command line is readable");

    // Only on itself, and put back: the module's one setter, exercised where it harms no one.
    ULONG before = 0, after = 99;
    const bool readable = io_priority(GetCurrentProcess(), before);
    check(c, readable, "nt: this process's I/O priority is readable");
    const bool set_ok = readable && set_io_priority(GetCurrentProcess(), 1) == 0 &&
                        io_priority(GetCurrentProcess(), after) && after == 1;
    if (readable) set_io_priority(GetCurrentProcess(), before);
    check(c, set_ok, "nt: own I/O priority set to low, read back, then restored");

    // Suspend counts, on a thread of its own that does nothing: created suspended it reads 1, after
    // one more suspend 2; then it is resumed twice and left to return.
    DWORD tid = 0;
    const HANDLE th = CreateThread(nullptr, 0, returns_at_once, nullptr, CREATE_SUSPENDED, &tid);
    const HANDLE q = th != nullptr ? OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid) : nullptr;
    ULONG n1 = 0, n2 = 0;
    const bool one = q != nullptr && suspend_count(q, n1) && n1 == 1;
    if (th != nullptr) SuspendThread(th);
    const bool two = q != nullptr && suspend_count(q, n2) && n2 == 2;
    if (th != nullptr) {
        ResumeThread(th);
        ResumeThread(th);
        WaitForSingleObject(th, 2000);
        CloseHandle(th);
    }
    if (q != nullptr) CloseHandle(q);
    check(c, one && two, "nt: a thread's suspend count reads 1 when created suspended and 2 after one more suspend");

    // Process suspend and resume, on a child of its own that never runs: created suspended (count
    // 1), suspended as a process (2), resumed as a process (1), then ended without a resume.
    wchar_t quick[] = L"cmd.exe /c exit 0";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    bool counted = false;
    if (CreateProcessW(nullptr, quick, nullptr, nullptr, FALSE, CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        ULONG a = 0, b = 0, d = 0;
        const bool r1 = suspend_count(pi.hThread, a);
        const bool s = suspend_process(pi.hProcess) == 0;
        const bool r2 = suspend_count(pi.hThread, b);
        const bool r = resume_process(pi.hProcess) == 0;
        const bool r3 = suspend_count(pi.hThread, d);
        counted = r1 && s && r2 && r && r3 && a == 1 && b == 2 && d == 1;
        TerminateProcess(pi.hProcess, 0);
        WaitForSingleObject(pi.hProcess, 2000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    check(c, counted, "nt: suspending a process raises its thread's count by one, and resuming it lowers it by one (F15)");
}

}  // namespace headroom::nt
