// headroom spike f27 — can the daemon tell a process's age from its creation time and
// GetSystemTimeAsFileTime?
//
// Settles F27. The handshake test refused 7 to 10 of 40 run requests as "not new" while every
// root was a few milliseconds old. The suspicion: a process's creation time is precise, while
// GetSystemTimeAsFileTime moves only on clock interrupts, so for a moment after a process is
// created the coarse clock can read EARLIER than its creation time, and an unsigned age wraps to
// an enormous number. This spike measures how often and by how much, at once and 5 ms later (the
// daemon checks a root about 5 ms after the wrapper creates it), against the precise clock.
//
// It does not settle how the clock interrupt interval varies over the day: that is set by
// whichever process on the machine asks for the finest timer, and is reported as it stands.
//
// QUIET: it creates `cmd.exe /c exit` suspended with no console (DETACHED_PROCESS), never resumes
// it, and terminates it at once; one at a time, N times (default 200).
//   build\spikes\f27_clock.exe [N]
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

long long ft(const FILETIME& f) { return static_cast<long long>((static_cast<unsigned long long>(f.dwHighDateTime) << 32) | f.dwLowDateTime); }

struct Stats {
    long long min = 0, med = 0, max = 0;
    int negative = 0;
};

Stats stats(std::vector<long long> v) {
    Stats s;
    if (v.empty()) return s;
    std::sort(v.begin(), v.end());
    s.min = v.front();
    s.med = v[v.size() / 2];
    s.max = v.back();
    for (const long long x : v)
        if (x < 0) ++s.negative;
    return s;
}

}  // namespace

int main(int argc, char** argv) {
    const int n = argc > 1 ? std::max(1, std::atoi(argv[1])) : 200;

    // The clock interrupt interval as it stands, and the range the hardware allows.
    DWORD adjustment = 0, increment = 0;
    BOOL disabled = FALSE;
    GetSystemTimeAdjustment(&adjustment, &increment, &disabled);
    using QueryTimerResolutionFn = LONG(NTAPI*)(PULONG, PULONG, PULONG);
    const auto query = reinterpret_cast<QueryTimerResolutionFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryTimerResolution"));
    ULONG coarsest = 0, finest = 0, current = 0;
    if (query != nullptr) query(&coarsest, &finest, &current);

    std::vector<long long> coarse0, precise0, coarse5, precise5;  // clock minus creation time, 100 ns units
    int failed = 0;
    for (int i = 0; i < n; ++i) {
        std::wstring cmd = L"cmd.exe /c exit";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED | DETACHED_PROCESS, nullptr, nullptr, &si,
                            &pi)) {
            ++failed;
            continue;
        }
        FILETIME c0{}, p0{}, c5{}, p5{};
        GetSystemTimeAsFileTime(&c0);
        GetSystemTimePreciseAsFileTime(&p0);
        FILETIME cr{}, ex{}, ke{}, us{};
        GetProcessTimes(pi.hProcess, &cr, &ex, &ke, &us);
        Sleep(5);
        GetSystemTimeAsFileTime(&c5);
        GetSystemTimePreciseAsFileTime(&p5);
        TerminateProcess(pi.hProcess, 0);
        WaitForSingleObject(pi.hProcess, 2000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        coarse0.push_back(ft(c0) - ft(cr));
        precise0.push_back(ft(p0) - ft(cr));
        coarse5.push_back(ft(c5) - ft(cr));
        precise5.push_back(ft(p5) - ft(cr));
    }

    const Stats a = stats(coarse0), b = stats(precise0), c = stats(coarse5), d = stats(precise5);
    const int got = static_cast<int>(coarse0.size());
    std::printf("f27: %d processes created suspended (%d failed); clock interrupt every %.3f ms (timer resolution now %.3f ms, "
                "allowed %.3f to %.3f ms)\n",
                got, failed, increment / 1e4, current / 1e4, finest / 1e4, coarsest / 1e4);
    std::printf("  clock minus creation time, microseconds    min      median   max      below zero\n");
    const auto row = [&](const char* what, const Stats& s) {
        std::printf("  %-40s %8.1f %8.1f %8.1f   %d of %d\n", what, s.min / 10.0, s.med / 10.0, s.max / 10.0, s.negative, got);
    };
    row("coarse, at once", a);
    row("precise, at once", b);
    row("coarse, 5 ms later", c);
    row("precise, 5 ms later", d);
    std::printf("{\"spike\":\"f27_clock\",\"n\":%d,\"failed\":%d,\"tick_ms\":%.4f,\"timer_ms\":%.4f,"
                "\"coarse0_neg\":%d,\"coarse0_min_us\":%.1f,\"precise0_neg\":%d,\"precise0_min_us\":%.1f,"
                "\"coarse5_neg\":%d,\"coarse5_min_us\":%.1f,\"precise5_neg\":%d,\"precise5_min_us\":%.1f}\n",
                got, failed, increment / 1e4, current / 1e4, a.negative, a.min / 10.0, b.negative, b.min / 10.0, c.negative, c.min / 10.0,
                d.negative, d.min / 10.0);
    return got > 0 ? 0 : 2;
}
