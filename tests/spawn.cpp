// tests/spawn.cpp — process-storm generator for the stage 1 test "a tree that spawns hundreds of
// short-lived children stays fully inside its job" (spec §15): many short-lived processes, in a tree.
//
// LOAD GENERATOR. Never run it without the owner's go-ahead for that run (D15): process creation
// is not free (antivirus looks at each one), and hundreds of it are felt. Writing, compiling and
// --dry-run are fine.
//
//   spawn --count N --depth D --lifetime-ms L [--dry-run]
//
//   Starts N chains one after another. Each process in a chain starts the next (D processes per
//   chain), lives L ms and exits, so N*D processes in all. N*D at most 2000; D from 1 to 8; L from
//   0 to 60000. --dry-run validates the arguments, prints the plan as JSON and exits without
//   starting anything.
//
//   Children start with no console at all (DETACHED_PROCESS), so none brings a console host with
//   it and a job that holds the storm counts exactly 1 + N*D processes: the root and its chains.
//   (The first version gave each child a hidden console, and with it a conhost.exe, F20.)
//
// Output: one JSON line. Exit: 0 ran (or dry run), 1 bad arguments.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <string>
#include <vector>

namespace {

std::wstring self_path() {
    std::vector<wchar_t> buf(32768);
    return std::wstring(buf.data(), GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size())));
}

bool start(const std::wstring& self, long depth, long lifetime, PROCESS_INFORMATION& pi) {
    std::wstring cmd = L"\"" + self + L"\" --child " + std::to_wstring(depth) + L" " + std::to_wstring(lifetime);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    return CreateProcessW(self.c_str(), cmd.data(), nullptr, nullptr, FALSE, DETACHED_PROCESS, nullptr, nullptr, &si,
                          &pi) != FALSE;
}

int usage(const char* why) {
    std::fprintf(stderr, "spawn: %s\nusage: spawn --count N --depth D --lifetime-ms L [--dry-run]\n", why);
    return 1;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    const std::wstring self = self_path();
    if (argc >= 4 && std::wcscmp(argv[1], L"--child") == 0) {
        const long depth = std::clamp(std::wcstol(argv[2], nullptr, 10), 1L, 8L);
        const long life = std::clamp(std::wcstol(argv[3], nullptr, 10), 0L, 60000L);
        if (depth > 1) {
            PROCESS_INFORMATION pi{};
            if (start(self, depth - 1, life, pi)) {
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
            }
        }
        Sleep(static_cast<DWORD>(life));
        return 0;
    }
    long count = 0, depth = 1, lifetime = -1;
    bool dry = false;
    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        const bool has = i + 1 < argc;
        if (a == L"--count" && has)
            count = std::wcstol(argv[++i], nullptr, 10);
        else if (a == L"--depth" && has)
            depth = std::wcstol(argv[++i], nullptr, 10);
        else if (a == L"--lifetime-ms" && has)
            lifetime = std::wcstol(argv[++i], nullptr, 10);
        else if (a == L"--dry-run")
            dry = true;
        else
            return usage("unknown or incomplete argument");
    }
    if (count < 1) return usage("--count N is required, at least 1");
    if (depth < 1 || depth > 8) return usage("--depth must be from 1 to 8");
    if (lifetime < 0 || lifetime > 60000) return usage("--lifetime-ms L is required, from 0 to 60000");
    if (static_cast<long long>(count) * depth > 2000) return usage("--count times --depth must be at most 2000");
    if (dry) {
        std::printf("{\"tool\":\"spawn\",\"dry_run\":true,\"count\":%ld,\"depth\":%ld,\"lifetime_ms\":%ld,\"processes\":%ld}\n",
                    count, depth, lifetime, count * depth);
        return 0;
    }

    LARGE_INTEGER f{}, a{}, b{};
    QueryPerformanceFrequency(&f);
    std::vector<double> ms;
    for (long i = 0; i < count; ++i) {
        PROCESS_INFORMATION pi{};
        QueryPerformanceCounter(&a);
        const bool ok = start(self, depth, lifetime, pi);
        QueryPerformanceCounter(&b);
        if (!ok) continue;
        ms.push_back(1000.0 * static_cast<double>(b.QuadPart - a.QuadPart) / static_cast<double>(f.QuadPart));
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    Sleep(static_cast<DWORD>(lifetime) * static_cast<DWORD>(depth) + 1000);  // let the chains finish
    std::sort(ms.begin(), ms.end());
    const double p50 = ms.empty() ? 0 : ms[(ms.size() - 1) / 2];
    const double p95 = ms.empty() ? 0 : ms[static_cast<size_t>(static_cast<double>(ms.size() - 1) * 0.95)];
    std::printf("{\"tool\":\"spawn\",\"chains_started\":%zu,\"of\":%ld,\"depth\":%ld,\"create_ms_p50\":%.2f,"
                "\"create_ms_p95\":%.2f}\n",
                ms.size(), count, depth, p50, p95);
    return 0;
}
