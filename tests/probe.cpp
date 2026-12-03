// tests/probe.cpp — the latency probe of spec §12: turn "sluggish" into a number, from the point
// of view of a Normal-priority app on the user's side.
//
// CLASS: quiet on its own. It waits on a timer and measures; with --spawn it also starts a trivial
// copy of itself every 10 s. It is the measuring stick for the load tests, which do need the
// owner's go-ahead.
//
//   probe --seconds S [--json] [--spawn] [--work]       S from 1 to 86400
//
// It first resets ITSELF to what a normal app gets: Normal priority class, every logical
// processor, normal memory and I/O priority, and no power throttling. Started from Appendix C's
// heavy shell, it would otherwise inherit Below Normal and the fence and measure the wrong side
// (spikes t02 showed all four are inherited).
//
// Scheduling: one thread waits 10 ms on a high-resolution waitable timer, again and again, and
//   records how late it wakes, in ms.
// UI: one thread owns a hidden message-only window; another sends it a message every 50 ms and
//   times the round trip.
// Spawn (--spawn): at start and every 10 s, the time from CreateProcess of `probe --noop` to its exit.
// Work (--work, --work-iters N): every 100 ms, a fixed piece of computation (a dependent chain of
//   multiplies, loads from a 64 KB table and shifts; the default 1,000,000 steps take about 2.7 ms
//   on an idle core here, and 20,000,000 about 55 ms), timed from start to end. The
//   two probes above only measure how fast a thread wakes, which Windows protects with wait-
//   completion boosts even against Normal-priority load; this one measures how fast foreground
//   work gets DONE, which is what time-slicing and a busy SMT sibling slow down. Added after T7's
//   first run, where the wakeup probes could not tell "today" from the bucket (lab notebook).
//
// Per second: p50, p95, p99 and max of each (JSON lines with --json). At the end: the same over
// the whole run, plus how busy the CPU was, as one JSON line. A number without the idle baseline
// taken the same day is not a result (tests/README.md).
//
// Note: a high-resolution timer can make the system clock interrupt run faster while it waits.
// Browsers do the same; for a run of minutes the effect is negligible, but it is system-wide.
//
// Exit: 0 ran, 1 bad arguments, 2 could not create the timer or the window.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

double g_qpc_ms = 0.0;
std::atomic<bool> g_stop{false};
std::mutex g_mu;
std::vector<double> g_sched, g_ui, g_spawn, g_work;                  // this second
std::vector<double> g_all_sched, g_all_ui, g_all_spawn, g_all_work;  // the whole run

uint64_t qpc() {
    LARGE_INTEGER v{};
    QueryPerformanceCounter(&v);
    return static_cast<uint64_t>(v.QuadPart);
}

double ms_between(uint64_t a, uint64_t b) { return static_cast<double>(b - a) * g_qpc_ms; }

uint64_t ft64(const FILETIME& f) { return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; }

struct Stats {
    size_t n = 0;
    double p50 = 0, p95 = 0, p99 = 0, max = 0;
};

Stats stats(std::vector<double> v) {
    Stats s;
    s.n = v.size();
    if (v.empty()) return s;
    std::sort(v.begin(), v.end());
    const auto at = [&](double q) { return v[static_cast<size_t>(q * static_cast<double>(v.size() - 1))]; };
    s.p50 = at(0.50);
    s.p95 = at(0.95);
    s.p99 = at(0.99);
    s.max = v.back();
    return s;
}

std::string jstats(const Stats& s) {
    char b[160];
    std::snprintf(b, sizeof(b), "{\"n\":%zu,\"p50\":%.3f,\"p95\":%.3f,\"p99\":%.3f,\"max\":%.3f}", s.n, s.p50, s.p95,
                  s.p99, s.max);
    return b;
}

void record(std::vector<double>& now, std::vector<double>& all, double v) {
    std::lock_guard<std::mutex> g(g_mu);
    now.push_back(v);
    all.push_back(v);
}

BOOL WINAPI on_ctrl(DWORD) {
    g_stop.store(true);
    return TRUE;
}

// ---- reset this process to what a normal app gets
using NtSetInformationProcessFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG);

std::string normalize_self() {
    std::string note;
    const DWORD cls = GetPriorityClass(GetCurrentProcess());
    if (cls != NORMAL_PRIORITY_CLASS) note += "priority class was not normal; ";
    SetPriorityClass(GetCurrentProcess(), NORMAL_PRIORITY_CLASS);
    DWORD_PTR pm = 0, sm = 0;
    if (GetProcessAffinityMask(GetCurrentProcess(), &pm, &sm) && pm != sm) {
        note += "affinity was fenced; ";
        SetProcessAffinityMask(GetCurrentProcess(), sm);
    }
    MEMORY_PRIORITY_INFORMATION mpi{};
    mpi.MemoryPriority = MEMORY_PRIORITY_NORMAL;
    SetProcessInformation(GetCurrentProcess(), ProcessMemoryPriority, &mpi, sizeof(mpi));
    const auto nt_set = reinterpret_cast<NtSetInformationProcessFn>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetInformationProcess"));
    if (nt_set != nullptr) {
        ULONG io = 2;  // IoPriorityNormal; ProcessIoPriority is class 33
        nt_set(GetCurrentProcess(), 33, &io, sizeof(io));
    }
    PROCESS_POWER_THROTTLING_STATE pt{};
    pt.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    pt.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    pt.StateMask = 0;  // opt out of EcoQoS
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &pt, sizeof(pt));
    return note.empty() ? "already normal" : note;
}

// ---- scheduling probe
bool g_high_res = true;

void sched_thread() {
    HANDLE t = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (t == nullptr) {
        g_high_res = false;
        t = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    }
    if (t == nullptr) return;
    while (!g_stop.load()) {
        LARGE_INTEGER due{};
        due.QuadPart = -100000;  // 10 ms, relative, in 100 ns units
        const uint64_t a = qpc();
        if (!SetWaitableTimer(t, &due, 0, nullptr, nullptr, FALSE)) break;
        WaitForSingleObject(t, INFINITE);
        record(g_sched, g_all_sched, std::max(0.0, ms_between(a, qpc()) - 10.0));
    }
    CloseHandle(t);
}

// ---- UI probe
std::atomic<HWND> g_hwnd{nullptr};

LRESULT CALLBACK wnd_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_APP) return 1;
    return DefWindowProcW(h, m, w, l);
}

void ui_thread() {
    WNDCLASSW wc{};
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"headroom-probe";
    RegisterClassW(&wc);
    const HWND h = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
    g_hwnd.store(h);
    if (h == nullptr) return;
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);
    DestroyWindow(h);
}

void ping_thread() {
    while (g_hwnd.load() == nullptr && !g_stop.load()) Sleep(5);
    while (!g_stop.load()) {
        DWORD_PTR res = 0;
        const uint64_t a = qpc();
        if (SendMessageTimeoutW(g_hwnd.load(), WM_APP, 0, 0, SMTO_NORMAL, 2000, &res) != 0)
            record(g_ui, g_all_ui, ms_between(a, qpc()));
        Sleep(50);
    }
}

// ---- work probe
uint64_t g_table[8192];  // 64 KB
volatile uint64_t g_work_sink = 0;
long g_work_iters = 1000000;  // --work-iters: 1,000,000 is about 2.7 ms on an idle core here
// Where each piece of work ran: the processor it ended on, and how many pieces moved while
// running. Added when the same fence gave 56 ms or 79 ms depending on which cores were reserved.
unsigned g_work_cpu[64] = {};
unsigned g_work_moved = 0;

void work_thread() {
    for (size_t i = 0; i < 8192; ++i) g_table[i] = (static_cast<uint64_t>(i) + 1) * 0x9E3779B97F4A7C15ull;
    while (!g_stop.load()) {
        const DWORD cpu0 = GetCurrentProcessorNumber();
        const uint64_t a = qpc();
        uint64_t x = 0x2545F4914F6CDD1Dull;
        for (long i = 0; i < g_work_iters; ++i) {
            x = g_table[x & 8191] ^ (x * 0x9E3779B97F4A7C15ull);
            x ^= x >> 29;
        }
        g_work_sink = x;
        const double took = ms_between(a, qpc());
        const DWORD cpu1 = GetCurrentProcessorNumber();
        {
            std::lock_guard<std::mutex> g(g_mu);
            if (cpu1 < 64) ++g_work_cpu[cpu1];
            if (cpu1 != cpu0) ++g_work_moved;
        }
        record(g_work, g_all_work, took);
        Sleep(100);
    }
}

// ---- spawn probe
void spawn_once(const std::wstring& self) {
    std::wstring cmd = L"\"" + self + L"\" --noop";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const uint64_t a = qpc();
    if (!CreateProcessW(self.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        return;
    WaitForSingleObject(pi.hProcess, 30000);
    record(g_spawn, g_all_spawn, ms_between(a, qpc()));
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc >= 2 && std::wcscmp(argv[1], L"--noop") == 0) return 0;
    long seconds = 0;
    bool json = false, spawn = false, work = false;
    for (int i = 1; i < argc; ++i) {
        if (std::wcscmp(argv[i], L"--seconds") == 0 && i + 1 < argc)
            seconds = std::wcstol(argv[++i], nullptr, 10);
        else if (std::wcscmp(argv[i], L"--json") == 0)
            json = true;
        else if (std::wcscmp(argv[i], L"--spawn") == 0)
            spawn = true;
        else if (std::wcscmp(argv[i], L"--work") == 0)
            work = true;
        else if (std::wcscmp(argv[i], L"--work-iters") == 0 && i + 1 < argc) {
            work = true;
            g_work_iters = std::wcstol(argv[++i], nullptr, 10);
        } else {
            std::fprintf(stderr, "usage: probe --seconds S [--json] [--spawn] [--work] [--work-iters N]   (S from 1 to 86400)\n");
            return 1;
        }
    }
    if (g_work_iters < 1000 || g_work_iters > 100000000) {
        std::fprintf(stderr, "probe: --work-iters N must be from 1000 to 100000000\n");
        return 1;
    }
    if (seconds < 1 || seconds > 86400) {
        std::fprintf(stderr, "probe: --seconds S is required, S from 1 to 86400\n");
        return 1;
    }
    LARGE_INTEGER f{};
    QueryPerformanceFrequency(&f);
    g_qpc_ms = 1000.0 / static_cast<double>(f.QuadPart);
    std::vector<wchar_t> buf(32768);
    const std::wstring self(buf.data(), GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size())));

    const std::string started_as = normalize_self();
    SetConsoleCtrlHandler(on_ctrl, TRUE);
    FILETIME i0{}, k0{}, u0{}, i1{}, k1{}, u1{};
    GetSystemTimes(&i0, &k0, &u0);

    std::thread ui(ui_thread), sched(sched_thread), ping(ping_thread);
    std::thread worker;
    if (work) worker = std::thread(work_thread);
    if (!json)
        std::printf("probe: %ld s, started %s\n   sec   sched p50/p95/p99/max ms      ui p50/p95/max ms    work p50/p95/max ms   spawn ms\n",
                    seconds, started_as.c_str());
    for (long s = 1; s <= seconds && !g_stop.load(); ++s) {
        if (spawn && (s - 1) % 10 == 0) spawn_once(self);
        Sleep(1000);
        std::vector<double> a, b, c, d;
        {
            std::lock_guard<std::mutex> g(g_mu);
            a.swap(g_sched);
            b.swap(g_ui);
            c.swap(g_spawn);
            d.swap(g_work);
        }
        const Stats sa = stats(a), sb = stats(b), sc = stats(c), sd = stats(d);
        if (json)
            std::printf("{\"t\":%ld,\"sched_ms\":%s,\"ui_ms\":%s,\"work_ms\":%s,\"spawn_ms\":%s}\n", s, jstats(sa).c_str(),
                        jstats(sb).c_str(), sd.n ? jstats(sd).c_str() : "null", sc.n ? jstats(sc).c_str() : "null");
        else
            std::printf("  %4ld   %5.2f / %5.2f / %5.2f / %6.2f    %5.2f / %5.2f / %6.2f    %5.2f / %5.2f / %6.2f   %s\n", s,
                        sa.p50, sa.p95, sa.p99, sa.max, sb.p50, sb.p95, sb.max, sd.p50, sd.p95, sd.max,
                        sc.n ? std::to_string(sc.max).c_str() : "-");
        std::fflush(stdout);
    }
    g_stop.store(true);
    if (const HWND h = g_hwnd.load()) PostMessageW(h, WM_QUIT, 0, 0);
    sched.join();
    ping.join();
    ui.join();
    if (worker.joinable()) worker.join();
    GetSystemTimes(&i1, &k1, &u1);
    const double idle = static_cast<double>(ft64(i1) - ft64(i0));
    const double total = static_cast<double>((ft64(k1) - ft64(k0)) + (ft64(u1) - ft64(u0)));
    const double busy = total > 0 ? 100.0 * (total - idle) / total : 0.0;

    std::string cpus = "[";
    const DWORD n_cpu = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    for (DWORD i = 0; i < n_cpu && i < 64; ++i) cpus += (i ? "," : "") + std::to_string(g_work_cpu[i]);
    cpus += "]";
    std::printf("{\"probe\":\"headroom-probe\",\"seconds\":%ld,\"timer\":\"%s\",\"started_as\":\"%s\",\"cpu_busy_pct\":%.0f,"
                "\"sched_ms\":%s,\"ui_ms\":%s,\"work_ms\":%s,\"work_cpu\":%s,\"work_moved\":%u,\"spawn_ms\":%s}\n",
                seconds, g_high_res ? "high_resolution" : "standard", started_as.c_str(), busy,
                jstats(stats(g_all_sched)).c_str(), jstats(stats(g_all_ui)).c_str(),
                g_all_work.empty() ? "null" : jstats(stats(g_all_work)).c_str(), work ? cpus.c_str() : "null", g_work_moved,
                g_all_spawn.empty() ? "null" : jstats(stats(g_all_spawn)).c_str());
    return g_all_sched.empty() || g_all_ui.empty() ? 2 : 0;
}
