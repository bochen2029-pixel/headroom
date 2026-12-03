// tests/eat.cpp — memory eater for the stage 2 tests (spec §12): commits and touches memory at a
// given rate, holds it, frees it.
//
// LOAD GENERATOR. Never run it without the owner's go-ahead for that run (D15): it pushes the whole
// machine towards memory pressure, and every session feels that. Writing, compiling and --dry-run
// are fine.
//
//   eat --mb N --cap-mb C --rate MBPS --seconds S [--dry-run]
//
//   Commits N MB in 16 MB chunks at MBPS MB/s, writing every page so it is really resident, holds
//   it until S seconds after the start, then frees it. Refuses N above C, and C above half of the
//   physical memory. Whatever it was told, it stops allocating as soon as system commit passes 85%
//   of the commit limit. Ctrl+C frees everything and exits. --dry-run validates the arguments,
//   prints the plan as JSON and exits without allocating.
//
// Output: one JSON line. Exit: 0 ran (or dry run), 1 bad arguments.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <string>
#include <vector>

namespace {

std::atomic<bool> g_stop{false};
constexpr uint64_t kChunk = 16ull << 20;
constexpr double kCommitCeiling = 0.85;

BOOL WINAPI on_ctrl(DWORD) {
    g_stop.store(true);
    return TRUE;
}

double commit_fraction() {
    PERFORMANCE_INFORMATION pi{};
    pi.cb = sizeof(pi);
    if (!GetPerformanceInfo(&pi, sizeof(pi)) || pi.CommitLimit == 0) return 1.0;  // unreadable: assume full
    return static_cast<double>(pi.CommitTotal) / static_cast<double>(pi.CommitLimit);
}

int usage(const char* why) {
    std::fprintf(stderr, "eat: %s\nusage: eat --mb N --cap-mb C --rate MBPS --seconds S [--dry-run]\n", why);
    return 1;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    long long mb = 0, cap = 0, rate = 0, seconds = 0;
    bool dry = false;
    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        const bool has = i + 1 < argc;
        if (a == L"--mb" && has)
            mb = std::wcstoll(argv[++i], nullptr, 10);
        else if (a == L"--cap-mb" && has)
            cap = std::wcstoll(argv[++i], nullptr, 10);
        else if (a == L"--rate" && has)
            rate = std::wcstoll(argv[++i], nullptr, 10);
        else if (a == L"--seconds" && has)
            seconds = std::wcstoll(argv[++i], nullptr, 10);
        else if (a == L"--dry-run")
            dry = true;
        else
            return usage("unknown or incomplete argument");
    }
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    GlobalMemoryStatusEx(&ms);
    const long long half_ram_mb = static_cast<long long>(ms.ullTotalPhys / 2 / (1ull << 20));
    if (mb < 16) return usage("--mb N is required, at least 16");
    if (cap < 1) return usage("--cap-mb C is required");
    if (mb > cap) return usage("--mb is above --cap-mb");
    if (cap > half_ram_mb) return usage("--cap-mb is above half of physical memory");
    if (rate < 1 || rate > 10000) return usage("--rate MBPS is required, from 1 to 10000");
    if (seconds < 1 || seconds > 3600) return usage("--seconds S is required, from 1 to 3600");
    const double commit_now = commit_fraction();
    if (dry) {
        std::printf("{\"tool\":\"eat\",\"dry_run\":true,\"mb\":%lld,\"cap_mb\":%lld,\"rate_mb_s\":%lld,\"seconds\":%lld,"
                    "\"half_ram_mb\":%lld,\"commit_now\":%.3f,\"commit_ceiling\":%.2f}\n",
                    mb, cap, rate, seconds, half_ram_mb, commit_now, kCommitCeiling);
        return 0;
    }

    SetConsoleCtrlHandler(on_ctrl, TRUE);
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    std::vector<void*> chunks;
    const ULONGLONG t0 = GetTickCount64();
    const DWORD pause_ms = static_cast<DWORD>(16000 / rate);  // one 16 MB chunk per pause
    bool stopped_by_ceiling = false;
    uint64_t held = 0;
    while (!g_stop.load() && held + kChunk <= static_cast<uint64_t>(mb) << 20 &&
           GetTickCount64() - t0 < static_cast<ULONGLONG>(seconds) * 1000) {
        if (commit_fraction() > kCommitCeiling) {
            stopped_by_ceiling = true;
            break;
        }
        auto* p = static_cast<volatile char*>(VirtualAlloc(nullptr, kChunk, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (p == nullptr) break;
        for (uint64_t off = 0; off < kChunk; off += si.dwPageSize) p[off] = 1;
        chunks.push_back(const_cast<char*>(p));
        held += kChunk;
        Sleep(pause_ms);
    }
    while (!g_stop.load() && GetTickCount64() - t0 < static_cast<ULONGLONG>(seconds) * 1000) Sleep(100);
    for (void* p : chunks) VirtualFree(p, 0, MEM_RELEASE);
    std::printf("{\"tool\":\"eat\",\"mb\":%lld,\"held_mb\":%llu,\"stopped_by_commit_ceiling\":%s,\"elapsed_s\":%.2f}\n",
                mb, static_cast<unsigned long long>(held >> 20), stopped_by_ceiling ? "true" : "false",
                static_cast<double>(GetTickCount64() - t0) / 1000.0);
    return 0;
}
