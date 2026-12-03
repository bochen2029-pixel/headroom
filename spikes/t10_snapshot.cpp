// spikes/t10_snapshot.cpp — claim T10 (the snapshot half), with A3 and A9: what one system-wide
// process snapshot costs on this machine, whether it carries the fields the tick needs, how often
// a parent PID in it is stale, and how quickly a snapshot loop sees a new process.
//
// CLASS: quiet. It reads the process table, and starts 48 short-lived copies of itself (sleep
// 50 ms or 2 s, then exit) over about 15 seconds. Nothing else is opened for change. The ETW half
// of T10 is a system-wide trace session and needs the owner's go-ahead (spikes/README.md).
//
// Settles:   the cost of NtQuerySystemInformation(SystemProcessInformation) against the Toolhelp
//            snapshot; that its CreateTime, parent PID, commit, working set and I/O figures agree
//            with the documented per-process calls (A3); how many parent PIDs on the running
//            system are stale or recycled (A9); detection latency and miss rate of a snapshot loop
//            at 500, 250 and 100 ms for processes living 50 ms and 2 s.
// Does not:  measure ETW delivery (the other half of T10).
//
// Output: a report for people, then one JSON line to paste into the lab notebook.
// Exit:   0 measured, 2 could not measure.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winternl.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

// The layout of one SystemProcessInformation entry as the community headers give it. winternl.h
// documents only some fields and calls the rest Reserved; the asserts pin the named ones to it.
struct SpiEntry {
    ULONG NextEntryOffset;
    ULONG NumberOfThreads;
    LARGE_INTEGER WorkingSetPrivateSize;
    ULONG HardFaultCount;
    ULONG NumberOfThreadsHighWatermark;
    ULONGLONG CycleTime;
    LARGE_INTEGER CreateTime;
    LARGE_INTEGER UserTime;
    LARGE_INTEGER KernelTime;
    UNICODE_STRING ImageName;
    LONG BasePriority;
    HANDLE UniqueProcessId;
    HANDLE InheritedFromUniqueProcessId;
    ULONG HandleCount;
    ULONG SessionId;
    ULONG_PTR UniqueProcessKey;
    SIZE_T PeakVirtualSize;
    SIZE_T VirtualSize;
    ULONG PageFaultCount;
    SIZE_T PeakWorkingSetSize;
    SIZE_T WorkingSetSize;
    SIZE_T QuotaPeakPagedPoolUsage;
    SIZE_T QuotaPagedPoolUsage;
    SIZE_T QuotaPeakNonPagedPoolUsage;
    SIZE_T QuotaNonPagedPoolUsage;
    SIZE_T PagefileUsage;
    SIZE_T PeakPagefileUsage;
    SIZE_T PrivatePageCount;
    LARGE_INTEGER ReadOperationCount;
    LARGE_INTEGER WriteOperationCount;
    LARGE_INTEGER OtherOperationCount;
    LARGE_INTEGER ReadTransferCount;
    LARGE_INTEGER WriteTransferCount;
    LARGE_INTEGER OtherTransferCount;
};
static_assert(offsetof(SpiEntry, ImageName) == offsetof(SYSTEM_PROCESS_INFORMATION, ImageName));
static_assert(offsetof(SpiEntry, UniqueProcessId) == offsetof(SYSTEM_PROCESS_INFORMATION, UniqueProcessId));
static_assert(offsetof(SpiEntry, HandleCount) == offsetof(SYSTEM_PROCESS_INFORMATION, HandleCount));
static_assert(offsetof(SpiEntry, WorkingSetSize) == offsetof(SYSTEM_PROCESS_INFORMATION, WorkingSetSize));
static_assert(offsetof(SpiEntry, PagefileUsage) == offsetof(SYSTEM_PROCESS_INFORMATION, PagefileUsage));
static_assert(offsetof(SpiEntry, PrivatePageCount) == offsetof(SYSTEM_PROCESS_INFORMATION, PrivatePageCount));

using NtQuerySystemInformationFn = LONG(NTAPI*)(ULONG, PVOID, ULONG, PULONG);
constexpr ULONG kSystemProcessInformation = 5;
constexpr LONG kInfoLengthMismatch = static_cast<LONG>(0xC0000004ul);
NtQuerySystemInformationFn g_qsi = nullptr;

double g_qpc_ms = 0.0;  // milliseconds per QPC tick

uint64_t qpc() {
    LARGE_INTEGER v{};
    QueryPerformanceCounter(&v);
    return static_cast<uint64_t>(v.QuadPart);
}

double ms_between(uint64_t a, uint64_t b) { return static_cast<double>(b - a) * g_qpc_ms; }

// Wall time on a busy machine includes waiting for a core. The cost that matters for the daemon's
// budget is CPU time, read as this thread's cycle count (QueryThreadCycleTime counts TSC ticks)
// and turned into milliseconds with the TSC rate measured against QPC.
double g_tsc_per_ms = 0.0;

void calibrate_tsc() {
    const uint64_t q0 = qpc();
    const uint64_t t0 = __rdtsc();
    Sleep(200);
    const uint64_t t1 = __rdtsc();
    const uint64_t q1 = qpc();
    g_tsc_per_ms = static_cast<double>(t1 - t0) / ms_between(q0, q1);
}

uint64_t thread_cycles() {
    ULONG64 c = 0;
    QueryThreadCycleTime(GetCurrentThread(), &c);
    return c;
}

double cpu_ms(uint64_t c0, uint64_t c1) { return g_tsc_per_ms > 0 ? static_cast<double>(c1 - c0) / g_tsc_per_ms : 0.0; }

uint64_t ft64(const FILETIME& f) { return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; }

DWORD pid_of(HANDLE h) { return static_cast<DWORD>(reinterpret_cast<ULONG_PTR>(h)); }

struct Snap {
    std::vector<BYTE> buf = std::vector<BYTE>(1 << 20);
};

bool take(Snap& s) {
    for (int tries = 0; tries < 8; ++tries) {
        ULONG need = 0;
        const LONG st = g_qsi(kSystemProcessInformation, s.buf.data(), static_cast<ULONG>(s.buf.size()), &need);
        if (st == 0) return true;
        if (st != kInfoLengthMismatch) return false;
        s.buf.resize(static_cast<size_t>(need) + (256u << 10));
    }
    return false;
}

template <class F>
void walk(const Snap& s, F f) {
    size_t off = 0;
    for (;;) {
        const auto* e = reinterpret_cast<const SpiEntry*>(s.buf.data() + off);
        f(*e);
        if (e->NextEntryOffset == 0) break;
        off += e->NextEntryOffset;
    }
}

std::string name_of(const SpiEntry& e) {
    if (e.ImageName.Buffer == nullptr || e.ImageName.Length == 0) return pid_of(e.UniqueProcessId) == 0 ? "Idle" : "?";
    const int wn = static_cast<int>(e.ImageName.Length / sizeof(wchar_t));
    const int n = WideCharToMultiByte(CP_UTF8, 0, e.ImageName.Buffer, wn, nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, e.ImageName.Buffer, wn, s.data(), n, nullptr, nullptr);
    return s;
}

struct Stats {
    size_t n = 0;
    double min = 0, p50 = 0, p95 = 0, max = 0;
};

Stats stats(std::vector<double> v) {
    Stats s;
    s.n = v.size();
    if (v.empty()) return s;
    std::sort(v.begin(), v.end());
    s.min = v.front();
    s.max = v.back();
    s.p50 = v[(v.size() - 1) / 2];
    s.p95 = v[static_cast<size_t>(static_cast<double>(v.size() - 1) * 0.95)];
    return s;
}

std::string jstats(const Stats& s) {
    char b[160];
    std::snprintf(b, sizeof(b), "{\"n\":%zu,\"min\":%.3f,\"p50\":%.3f,\"p95\":%.3f,\"max\":%.3f}", s.n, s.min, s.p50,
                  s.p95, s.max);
    return b;
}

std::wstring self_path() {
    std::vector<wchar_t> buf(32768);
    const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    return std::wstring(buf.data(), n);
}

// ------------------------------------------------------------------ detection trials
struct Target {
    DWORD pid = 0;
    uint64_t create_ft = 0;
    uint64_t t_spawn = 0;  // QPC just before CreateProcess
    uint64_t t_seen = 0;   // QPC when a snapshot first contained it; 0 = never
    bool short_lived = false;
};

struct Trial {
    DWORD interval_ms = 0;
    std::vector<Target> targets;
    std::mutex m;
    std::atomic<bool> stop{false};
    int snapshots = 0;
    std::vector<double> snap_ms;
};

void poll(Trial& t) {
    Snap s;
    while (!t.stop.load()) {
        const uint64_t a = qpc();
        const bool ok = take(s);
        const uint64_t b = qpc();
        if (ok) {
            std::lock_guard<std::mutex> g(t.m);
            ++t.snapshots;
            t.snap_ms.push_back(ms_between(a, b));
            walk(s, [&](const SpiEntry& e) {
                const DWORD pid = pid_of(e.UniqueProcessId);
                for (Target& x : t.targets)
                    if (x.t_seen == 0 && x.pid == pid && static_cast<uint64_t>(e.CreateTime.QuadPart) == x.create_ft)
                        x.t_seen = b;
            });
        }
        Sleep(t.interval_ms);
    }
}

void run_trial(Trial& t, const std::wstring& self) {
    std::thread poller([&t] { poll(t); });
    constexpr int kCount = 16;
    for (int i = 0; i < kCount; ++i) {
        const bool short_lived = (i % 4) != 3;  // 12 short, 4 long
        std::wstring cmd = L"\"" + self + L"\" --sleep " + (short_lived ? L"50" : L"2000");
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        Target x;
        x.short_lived = short_lived;
        x.t_spawn = qpc();
        if (CreateProcessW(self.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si,
                           &pi)) {
            FILETIME c{}, e{}, k{}, u{};
            if (GetProcessTimes(pi.hProcess, &c, &e, &k, &u)) x.create_ft = ft64(c);
            x.pid = pi.dwProcessId;
            // Not held: an exited process whose handle is still open could linger in the table and
            // flatter the miss rate. Matching on PID and creation time guards against PID reuse.
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            std::lock_guard<std::mutex> g(t.m);
            t.targets.push_back(x);
        }
        Sleep(180);
    }
    Sleep(2200 + 2 * t.interval_ms);  // the long ones exit, and every poller gets two more looks
    t.stop.store(true);
    poller.join();
}

struct TrialResult {
    DWORD interval_ms = 0;
    int short_total = 0, short_seen = 0, long_total = 0, long_seen = 0;
    Stats long_latency, short_latency, snap_cost;
    int snapshots = 0;
};

TrialResult summarize(Trial& t) {
    TrialResult r;
    r.interval_ms = t.interval_ms;
    r.snapshots = t.snapshots;
    std::vector<double> lat_long, lat_short;
    for (const Target& x : t.targets) {
        if (x.short_lived) {
            ++r.short_total;
            if (x.t_seen != 0) {
                ++r.short_seen;
                lat_short.push_back(ms_between(x.t_spawn, x.t_seen));
            }
        } else {
            ++r.long_total;
            if (x.t_seen != 0) {
                ++r.long_seen;
                lat_long.push_back(ms_between(x.t_spawn, x.t_seen));
            }
        }
    }
    r.long_latency = stats(lat_long);
    r.short_latency = stats(lat_short);
    r.snap_cost = stats(t.snap_ms);
    return r;
}

double busy_pct(const FILETIME& i0, const FILETIME& k0, const FILETIME& u0, const FILETIME& i1, const FILETIME& k1,
                const FILETIME& u1) {
    const double idle = static_cast<double>(ft64(i1) - ft64(i0));
    const double total = static_cast<double>((ft64(k1) - ft64(k0)) + (ft64(u1) - ft64(u0)));  // kernel includes idle
    return total > 0 ? 100.0 * (total - idle) / total : 0.0;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc >= 3 && std::wcscmp(argv[1], L"--sleep") == 0) {
        const unsigned long ms = std::wcstoul(argv[2], nullptr, 10);
        Sleep(ms > 60000ul ? 60000ul : static_cast<DWORD>(ms));
        return 0;
    }
    LARGE_INTEGER f{};
    QueryPerformanceFrequency(&f);
    g_qpc_ms = 1000.0 / static_cast<double>(f.QuadPart);
    g_qsi = reinterpret_cast<NtQuerySystemInformationFn>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation"));
    if (g_qsi == nullptr) {
        std::printf("{\"spike\":\"t10_snapshot\",\"error\":\"NtQuerySystemInformation not found\"}\n");
        return 2;
    }
    const std::wstring self = self_path();

    // ---- 1. cost: the native snapshot against Toolhelp, 50 each
    Snap snap;
    if (!take(snap)) {
        std::printf("{\"spike\":\"t10_snapshot\",\"error\":\"snapshot failed\"}\n");
        return 2;
    }
    calibrate_tsc();
    FILETIME ci0{}, ck0{}, cu0{}, ci1{}, ck1{}, cu1{};
    GetSystemTimes(&ci0, &ck0, &cu0);
    std::vector<double> nt_ms, nt_walk_ms, th_ms, nt_cpu, th_cpu;
    size_t procs = 0, bytes_used = 0;
    for (int i = 0; i < 50; ++i) {
        const uint64_t c0 = thread_cycles();
        const uint64_t a = qpc();
        take(snap);
        const uint64_t b = qpc();
        size_t n = 0, last = 0;
        size_t off = 0;
        walk(snap, [&](const SpiEntry& e) {
            ++n;
            last = off;
            off += e.NextEntryOffset;
        });
        const uint64_t c = qpc();
        nt_cpu.push_back(cpu_ms(c0, thread_cycles()));
        nt_ms.push_back(ms_between(a, b));
        nt_walk_ms.push_back(ms_between(a, c));
        procs = n;
        bytes_used = last;
    }
    for (int i = 0; i < 50; ++i) {
        const uint64_t c0 = thread_cycles();
        const uint64_t a = qpc();
        const HANDLE h = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (h != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe{};
            pe.dwSize = sizeof(pe);
            for (BOOL ok = Process32FirstW(h, &pe); ok; ok = Process32NextW(h, &pe)) {
            }
            CloseHandle(h);
        }
        th_ms.push_back(ms_between(a, qpc()));
        th_cpu.push_back(cpu_ms(c0, thread_cycles()));
    }
    GetSystemTimes(&ci1, &ck1, &cu1);

    // ---- 2. A3: this process's entry against the documented per-process calls
    take(snap);
    const DWORD me = GetCurrentProcessId();
    SpiEntry mine{};
    bool found_me = false;
    walk(snap, [&](const SpiEntry& e) {
        if (pid_of(e.UniqueProcessId) == me) {
            mine = e;
            found_me = true;
        }
    });
    FILETIME c{}, x{}, k{}, u{};
    GetProcessTimes(GetCurrentProcess(), &c, &x, &k, &u);
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc));
    IO_COUNTERS io{};
    GetProcessIoCounters(GetCurrentProcess(), &io);
    DWORD toolhelp_parent = 0;
    {
        const HANDLE h = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        PROCESSENTRY32W pe{};
        pe.dwSize = sizeof(pe);
        for (BOOL ok = Process32FirstW(h, &pe); ok; ok = Process32NextW(h, &pe))
            if (pe.th32ProcessID == me) toolhelp_parent = pe.th32ParentProcessID;
        CloseHandle(h);
    }
    const bool a3_create = found_me && static_cast<uint64_t>(mine.CreateTime.QuadPart) == ft64(c);
    const bool a3_parent = found_me && pid_of(mine.InheritedFromUniqueProcessId) == toolhelp_parent;
    const double commit_diff_kb =
        found_me ? (static_cast<double>(mine.PagefileUsage) - static_cast<double>(pmc.PrivateUsage)) / 1024.0 : 0.0;
    const double ws_diff_kb =
        found_me ? (static_cast<double>(mine.WorkingSetSize) - static_cast<double>(pmc.WorkingSetSize)) / 1024.0 : 0.0;
    const bool a3_io = found_me && static_cast<uint64_t>(mine.ReadOperationCount.QuadPart) <= io.ReadOperationCount;

    // ---- 3. A9: stale and recycled parent PIDs on the running system
    struct Seen {
        uint64_t created;
        std::string name;
    };
    std::map<DWORD, Seen> table;
    walk(snap, [&](const SpiEntry& e) {
        table[pid_of(e.UniqueProcessId)] = Seen{static_cast<uint64_t>(e.CreateTime.QuadPart), name_of(e)};
    });
    int total = 0, no_parent = 0, parent_gone = 0, parent_younger = 0;
    std::vector<std::string> younger_examples;
    walk(snap, [&](const SpiEntry& e) {
        const DWORD pid = pid_of(e.UniqueProcessId);
        if (pid == 0 || pid == 4) return;
        ++total;
        const DWORD pp = pid_of(e.InheritedFromUniqueProcessId);
        if (pp == 0) {
            ++no_parent;
            return;
        }
        const auto it = table.find(pp);
        if (it == table.end()) {
            ++parent_gone;
        } else if (it->second.created > static_cast<uint64_t>(e.CreateTime.QuadPart)) {
            ++parent_younger;
            if (younger_examples.size() < 4)
                younger_examples.push_back(name_of(e) + " names parent " + std::to_string(pp) + ", now " +
                                           it->second.name + ", which started later");
        }
    });

    // ---- 4. detection: a snapshot loop at three intervals
    FILETIME i0{}, k0{}, u0{}, i1{}, k1{}, u1{};
    GetSystemTimes(&i0, &k0, &u0);
    std::vector<TrialResult> results;
    for (const DWORD interval : {500u, 250u, 100u}) {
        Trial t;
        t.interval_ms = interval;
        run_trial(t, self);
        results.push_back(summarize(t));
    }
    GetSystemTimes(&i1, &k1, &u1);
    const double busy = busy_pct(i0, k0, u0, i1, k1, u1);

    // ---- report
    const Stats nt = stats(nt_ms), ntw = stats(nt_walk_ms), th = stats(th_ms);
    const Stats ntc = stats(nt_cpu), thc = stats(th_cpu);
    const double cost_busy = busy_pct(ci0, ck0, cu0, ci1, ck1, cu1);
    std::printf("T10 (snapshot half), A3, A9: the process snapshot (quiet)\n");
    std::printf("  processes in the table: %zu; buffer used: about %zu KB; TSC %.0f MHz\n\n", procs, bytes_used / 1024,
                g_tsc_per_ms / 1000.0);
    std::printf("  cost over 50 calls (ms; CPU busy %.0f%% meanwhile)    p50      p95      max\n", cost_busy);
    std::printf("  NtQuerySystemInformation, wall                 %7.3f  %7.3f  %7.3f\n", nt.p50, nt.p95, nt.max);
    std::printf("  NtQuerySystemInformation + walk, wall          %7.3f  %7.3f  %7.3f\n", ntw.p50, ntw.p95, ntw.max);
    std::printf("  NtQuerySystemInformation + walk, CPU           %7.3f  %7.3f  %7.3f\n", ntc.p50, ntc.p95, ntc.max);
    std::printf("  Toolhelp snapshot + walk, wall                 %7.3f  %7.3f  %7.3f\n", th.p50, th.p95, th.max);
    std::printf("  Toolhelp snapshot + walk, CPU                  %7.3f  %7.3f  %7.3f\n\n", thc.p50, thc.p95, thc.max);
    std::printf("  A3, this process's entry against the documented calls:\n");
    std::printf("    creation time equals GetProcessTimes:       %s\n", a3_create ? "yes" : "NO");
    std::printf("    parent PID equals Toolhelp's:               %s\n", a3_parent ? "yes" : "NO");
    std::printf("    commit (PagefileUsage) vs PrivateUsage:      %+.0f KB\n", commit_diff_kb);
    std::printf("    working set vs GetProcessMemoryInfo:         %+.0f KB\n", ws_diff_kb);
    std::printf("    read operations not ahead of GetProcessIoCounters: %s\n\n", a3_io ? "yes" : "NO");
    std::printf("  A9, parent PIDs across %d processes: %d name no parent, %d name a parent that has exited, %d name a "
                "PID now held by a younger process\n",
                total, no_parent, parent_gone, parent_younger);
    for (const std::string& s : younger_examples) std::printf("    e.g. %s\n", s.c_str());
    std::printf("\n  detection by a snapshot loop (CPU busy during the trials: %.0f%%)\n", busy);
    std::printf("    interval  snapshots  2 s processes seen  latency p50/p95/max ms    50 ms processes seen  latency p50/max ms\n");
    for (const TrialResult& r : results)
        std::printf("    %5lu ms  %9d  %8d of %-2d        %6.0f / %4.0f / %4.0f          %8d of %-2d        %6.0f / %4.0f\n",
                    r.interval_ms, r.snapshots, r.long_seen, r.long_total, r.long_latency.p50, r.long_latency.p95,
                    r.long_latency.max, r.short_seen, r.short_total, r.short_latency.p50, r.short_latency.max);
    std::printf("\n");

    std::string j = "{\"spike\":\"t10_snapshot\",\"processes\":" + std::to_string(procs) +
                    ",\"cost_ms\":{\"nt\":" + jstats(nt) + ",\"nt_walk\":" + jstats(ntw) + ",\"nt_cpu\":" + jstats(ntc) +
                    ",\"toolhelp\":" + jstats(th) + ",\"toolhelp_cpu\":" + jstats(thc) +
                    ",\"cpu_busy_pct\":" + std::to_string(static_cast<int>(cost_busy)) + "},\"a3\":{\"create_time\":" + (a3_create ? "true" : "false") +
                    ",\"parent\":" + (a3_parent ? "true" : "false") + ",\"commit_diff_kb\":" +
                    std::to_string(static_cast<long long>(commit_diff_kb)) +
                    ",\"ws_diff_kb\":" + std::to_string(static_cast<long long>(ws_diff_kb)) +
                    "},\"a9\":{\"total\":" + std::to_string(total) + ",\"no_parent\":" + std::to_string(no_parent) +
                    ",\"parent_gone\":" + std::to_string(parent_gone) + ",\"parent_younger\":" +
                    std::to_string(parent_younger) + "},\"cpu_busy_pct\":" + std::to_string(static_cast<int>(busy)) +
                    ",\"trials\":[";
    for (size_t i = 0; i < results.size(); ++i) {
        const TrialResult& r = results[i];
        if (i) j += ",";
        j += "{\"interval_ms\":" + std::to_string(r.interval_ms) + ",\"snapshots\":" + std::to_string(r.snapshots) +
             ",\"long\":{\"seen\":" + std::to_string(r.long_seen) + ",\"of\":" + std::to_string(r.long_total) +
             ",\"latency_ms\":" + jstats(r.long_latency) + "},\"short\":{\"seen\":" + std::to_string(r.short_seen) +
             ",\"of\":" + std::to_string(r.short_total) + ",\"latency_ms\":" + jstats(r.short_latency) +
             "},\"snapshot_ms\":" + jstats(r.snap_cost) + "}";
    }
    j += "]}";
    std::printf("%s\n", j.c_str());
    return 0;
}
