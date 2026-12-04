// tests/eat.cpp — memory eater for the stage 2 tests (spec §12): commits and touches memory at a
// given rate, holds it, frees it.
//
// LOAD GENERATOR. Never run it without the owner's go-ahead for that run (D15): it pushes the whole
// machine towards memory pressure, and every session feels that. Writing, compiling and --dry-run
// are fine.
//
//   eat --mb N --cap-mb C --rate MBPS --seconds S [--dry-run]
//
//   Commits N MB in 16 MB chunks at MBPS MB/s, paced against an absolute schedule (a chunk is due at
//   start + i x 16 MB / MBPS, with no sleep while behind), writing every page so it is really
//   resident, holds it until S seconds after the start, then frees it. Its report gives the rate it
//   reached (rate_reached_mb_s) and how far it fell behind the schedule at worst. Refuses N above C, and C above half of the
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
    // Paced against an absolute schedule: chunk i is due at t0 + i x (16 MB / rate). Behind schedule
    // it does not sleep at all. (It used to sleep 16000 / rate ms AFTER each chunk: Sleep(15) at
    // 1024 MB/s lasts until the next timer tick, 15.6 ms or more, and the touching of the chunk's
    // pages came on top, so it ate about half the rate it was asked for: F42.)
    LARGE_INTEGER freq{}, start{}, now{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&start);
    const auto elapsed_ms = [&] {
        QueryPerformanceCounter(&now);
        return static_cast<double>(now.QuadPart - start.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
    };
    const double per_chunk_ms = 16.0 * 1000.0 / static_cast<double>(rate);
    bool stopped_by_ceiling = false;
    uint64_t held = 0, done = 0;
    double filled_ms = 0, worst_behind_ms = 0, base_ms = 0, stalled_ms = 0, last_start_ms = 0;
    while (!g_stop.load() && held + kChunk <= static_cast<uint64_t>(mb) << 20 &&
           GetTickCount64() - t0 < static_cast<ULONGLONG>(seconds) * 1000) {
        const double due = base_ms + static_cast<double>(done) * per_chunk_ms, at = elapsed_ms();
        if (at < due) {
            Sleep(static_cast<DWORD>(due - at));  // under a millisecond: Sleep(0), a yield
            continue;
        }
        // One long gap between the starts of two chunks is a stall (suspended by a pause, say, while
        // it waited or while it touched a chunk's pages, where it spends most of its time near
        // capacity): booked as such, left out of the rate it reports, and the schedule starts again
        // from now instead of eating the backlog unpaced (the review of D59, 6; the final review of the blow,
        // D1). A lag that grows chunk by chunk is the eater being slower than asked: it stays in the
        // rate and in worst_behind_ms (the review of the D59 fixes, C3).
        const double gap = at - last_start_ms;
        const bool stall = done != 0 && gap > per_chunk_ms + 1000;
        // The commit ceiling every eight chunks (128 MB), not before every chunk.
        if (done % 8 == 0 && commit_fraction() > kCommitCeiling) {
            stopped_by_ceiling = true;
            break;
        }
        auto* p = static_cast<volatile char*>(VirtualAlloc(nullptr, kChunk, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (p == nullptr) break;
        // Booked only once the chunk is allocated: a loop that stops at the ceiling or on a failed
        // allocation books no gap that runs past the last chunk filled (the review of the panel check, 5).
        if (stall) {
            stalled_ms += gap - per_chunk_ms;
            base_ms += at - due;
        } else if (at - due > worst_behind_ms) {
            worst_behind_ms = at - due;
        }
        last_start_ms = at;
        for (uint64_t off = 0; off < kChunk; off += si.dwPageSize) p[off] = 1;
        chunks.push_back(const_cast<char*>(p));
        held += kChunk;
        ++done;
        filled_ms = elapsed_ms();
    }
    // A stall still in force when the loop ended (the last chunk's pages touched while suspended, and
    // no chunk after it to book the gap): booked the same way (the review of the final fixes, 3, D1).
    if (done != 0 && filled_ms - last_start_ms > per_chunk_ms + 1000) stalled_ms += filled_ms - last_start_ms - per_chunk_ms;
    const double eating_ms = filled_ms - stalled_ms;
    const double rate_reached = eating_ms > 0 ? static_cast<double>(held >> 20) / (eating_ms / 1000.0) : 0.0;
    while (!g_stop.load() && GetTickCount64() - t0 < static_cast<ULONGLONG>(seconds) * 1000) Sleep(100);
    for (void* p : chunks) VirtualFree(p, 0, MEM_RELEASE);
    std::printf("{\"tool\":\"eat\",\"mb\":%lld,\"held_mb\":%llu,\"rate_asked_mb_s\":%lld,\"rate_reached_mb_s\":%.0f,"
                "\"filled_s\":%.2f,\"stalled_s\":%.2f,\"worst_behind_ms\":%.0f,\"stopped_by_commit_ceiling\":%s,\"elapsed_s\":%.2f}\n",
                mb, static_cast<unsigned long long>(held >> 20), rate, rate_reached, filled_ms / 1000.0, stalled_ms / 1000.0,
                worst_behind_ms, stopped_by_ceiling ? "true" : "false", static_cast<double>(GetTickCount64() - t0) / 1000.0);
    return 0;
}
