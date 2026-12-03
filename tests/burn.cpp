// tests/burn.cpp — CPU burner for the load tests (spec §12): N threads spinning.
//
// LOAD GENERATOR. Never run it without the owner's go-ahead for that run (D15): it slows every
// session on the machine for as long as it runs. Writing, compiling and --dry-run are fine.
//
//   burn --threads N --seconds S [--priority normal|below_normal|idle] [--affinity 0xMASK] [--mem-mb M] [--dry-run]
//
//   --then-sleep S: after burning, stay alive and idle for S more seconds (0 to 600): a tree that
//   calms down and is released while its process still runs (tests/act.ps1).
//   --mem-mb M: each thread streams through a buffer of its own, M MB (1 to 256), writing every
//   64-byte line, instead of spinning on arithmetic. It churns the caches it shares with an SMT
//   sibling, and memory bandwidth, which the arithmetic loop never touches. Threads x M is capped
//   at 4096 MB. Added for T7's cache run: with the arithmetic burner the fence bought nothing
//   that Below Normal had not already bought (lab notebook, 2026-11-27).
//
//   N from 1 to 256 and S from 1 to 3600, both required. --priority and --affinity set this
//   process's own class and mask before any thread starts, which is how T7 runs "the burner at
//   Normal with no fence" and "the burner at Below Normal on the fenced cores" without a wrapper.
//   Without them it keeps what it inherited, so under `headroom run` it stays as the wrapper and
//   the daemon put it. (The first version always set its class, Normal by default: under the
//   wrapper it would have raised itself out of the demotion.)
//   --dry-run validates the arguments, prints the plan as JSON and exits without burning anything.
//   Ctrl+C stops it early.
//
// Output: one JSON line, with the class and mask it actually ran at. Exit: 0 ran (or dry run),
// 1 bad arguments.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <string>
#include <thread>
#include <vector>

namespace {

std::atomic<bool> g_stop{false};
volatile uint64_t g_sink = 0;

BOOL WINAPI on_ctrl(DWORD) {
    g_stop.store(true);
    return TRUE;
}

void spin(uint64_t* rounds) {
    uint64_t x = 0x9E3779B97F4A7C15ull, n = 0;
    while (!g_stop.load(std::memory_order_relaxed)) {
        for (int i = 0; i < 100000; ++i) {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
        }
        ++n;
    }
    g_sink = x;
    *rounds = n;
}

// One pass over the buffer is one round: every 64-byte line read and written.
void stream(size_t bytes, uint64_t* rounds) {
    auto* buf = static_cast<volatile uint8_t*>(VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (buf == nullptr) return;
    uint64_t n = 0;
    while (!g_stop.load(std::memory_order_relaxed)) {
        for (size_t i = 0; i < bytes; i += 64) buf[i] = static_cast<uint8_t>(buf[i] + 1);
        ++n;
    }
    VirtualFree(const_cast<uint8_t*>(buf), 0, MEM_RELEASE);
    *rounds = n;
}

int usage(const char* why) {
    std::fprintf(stderr, "burn: %s\nusage: burn --threads N --seconds S [--priority normal|below_normal|idle] "
                         "[--affinity 0xMASK] [--mem-mb M] [--dry-run]\n", why);
    return 1;
}

const char* class_name(DWORD cls) {
    switch (cls) {
        case IDLE_PRIORITY_CLASS: return "idle";
        case BELOW_NORMAL_PRIORITY_CLASS: return "below_normal";
        case NORMAL_PRIORITY_CLASS: return "normal";
        case ABOVE_NORMAL_PRIORITY_CLASS: return "above_normal";
        case HIGH_PRIORITY_CLASS: return "high";
        default: return "other";
    }
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    long threads = 0, seconds = 0, mem_mb = 0, then_sleep = 0;
    std::wstring priority = L"inherit";
    unsigned long long affinity = 0;
    bool dry = false;
    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        const bool has = i + 1 < argc;
        if (a == L"--threads" && has)
            threads = std::wcstol(argv[++i], nullptr, 10);
        else if (a == L"--mem-mb" && has)
            mem_mb = std::wcstol(argv[++i], nullptr, 10);
        else if (a == L"--then-sleep" && has)
            then_sleep = std::wcstol(argv[++i], nullptr, 10);
        else if (a == L"--seconds" && has)
            seconds = std::wcstol(argv[++i], nullptr, 10);
        else if (a == L"--priority" && has)
            priority = argv[++i];
        else if (a == L"--affinity" && has)
            affinity = std::wcstoull(argv[++i], nullptr, 16);
        else if (a == L"--dry-run")
            dry = true;
        else
            return usage("unknown or incomplete argument");
    }
    if (threads < 1 || threads > 256) return usage("--threads N is required, N from 1 to 256");
    if (seconds < 1 || seconds > 3600) return usage("--seconds S is required, S from 1 to 3600");
    if (mem_mb < 0 || mem_mb > 256 || static_cast<long long>(mem_mb) * threads > 4096)
        return usage("--mem-mb M must be from 1 to 256, and threads x M at most 4096");
    if (then_sleep < 0 || then_sleep > 600) return usage("--then-sleep S must be from 0 to 600");
    DWORD cls = 0;  // 0: keep the inherited class
    if (priority == L"normal")
        cls = NORMAL_PRIORITY_CLASS;
    else if (priority == L"below_normal")
        cls = BELOW_NORMAL_PRIORITY_CLASS;
    else if (priority == L"idle")
        cls = IDLE_PRIORITY_CLASS;
    else if (priority != L"inherit")
        return usage("--priority must be normal, below_normal or idle");
    DWORD_PTR pm = 0, sm = 0;
    GetProcessAffinityMask(GetCurrentProcess(), &pm, &sm);
    if (affinity != 0 && (affinity & ~static_cast<unsigned long long>(sm)) != 0)
        return usage("--affinity names a logical processor this machine does not have");

    if (dry) {
        std::printf("{\"tool\":\"burn\",\"dry_run\":true,\"threads\":%ld,\"seconds\":%ld,\"priority\":\"%s\","
                    "\"affinity\":\"0x%llX\",\"mem_mb\":%ld}\n",
                    threads, seconds, cls != 0 ? class_name(cls) : "inherit",
                    affinity != 0 ? affinity : static_cast<unsigned long long>(pm), mem_mb);
        return 0;
    }

    if (cls != 0) SetPriorityClass(GetCurrentProcess(), cls);
    if (affinity != 0) SetProcessAffinityMask(GetCurrentProcess(), static_cast<DWORD_PTR>(affinity));
    SetConsoleCtrlHandler(on_ctrl, TRUE);

    std::vector<uint64_t> rounds(static_cast<size_t>(threads), 0);
    std::vector<std::thread> pool;
    const ULONGLONG t0 = GetTickCount64();
    for (long i = 0; i < threads; ++i) {
        if (mem_mb > 0)
            pool.emplace_back(stream, static_cast<size_t>(mem_mb) << 20, &rounds[static_cast<size_t>(i)]);
        else
            pool.emplace_back(spin, &rounds[static_cast<size_t>(i)]);
    }
    while (!g_stop.load() && GetTickCount64() - t0 < static_cast<ULONGLONG>(seconds) * 1000) Sleep(100);
    const bool stopped_early = g_stop.load();
    g_stop.store(true);
    for (std::thread& t : pool) t.join();
    const double elapsed = static_cast<double>(GetTickCount64() - t0) / 1000.0;
    if (!stopped_early && then_sleep > 0) {
        g_stop.store(false);  // Ctrl+C ends the sleep too
        const ULONGLONG t1 = GetTickCount64();
        while (!g_stop.load() && GetTickCount64() - t1 < static_cast<ULONGLONG>(then_sleep) * 1000) Sleep(100);
    }
    uint64_t total = 0;
    for (const uint64_t r : rounds) total += r;
    // What it actually ran at, read back at the end: a fence or a class set from outside shows here.
    DWORD_PTR now_mask = 0, sys_mask = 0;
    GetProcessAffinityMask(GetCurrentProcess(), &now_mask, &sys_mask);
    std::printf("{\"tool\":\"burn\",\"threads\":%ld,\"seconds\":%ld,\"elapsed_s\":%.2f,\"priority\":\"%s\","
                "\"affinity\":\"0x%llX\",\"mem_mb\":%ld,\"rounds_per_s\":%.0f}\n",
                threads, seconds, elapsed, class_name(GetPriorityClass(GetCurrentProcess())),
                static_cast<unsigned long long>(now_mask), mem_mb, elapsed > 0 ? static_cast<double>(total) / elapsed : 0.0);
    return 0;
}
