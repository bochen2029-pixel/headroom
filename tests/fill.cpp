// tests/fill.cpp — disk writer for the stage 2 tests (spec §12): writes into a folder at a given
// rate, holds the files, deletes them.
//
// LOAD GENERATOR. Never run it without the owner's go-ahead for that run (D15): it loads a disk
// other sessions use. Writing, compiling and --dry-run are fine. The disk-space acceptance test
// runs against a small virtual disk made for it, never against a real volume (tests/README.md).
//
//   fill --dir D --mb N --seconds S [--rate MBPS] [--min-free-gb G] [--dry-run]
//
//   Writes N MB into a new folder D\headroom-fill-<pid>, in 64 MB files written 1 MB at a time,
//   at MBPS MB/s (default: as fast as it can), holds them until S seconds after the start, then
//   deletes them. Every file is opened delete-on-close, so a crash or a kill removes it too.
//   Refuses: a folder on the system volume; a write that would leave the volume under G GiB free
//   (default 20); N above 100 GiB. G may be 0 only on a volume smaller than 4 GiB, which is what
//   the disk-space test makes for itself (tests/pressure.ps1): there the daemon's critical line is
//   the limit under test. --dry-run validates the arguments, prints the plan as JSON and exits
//   without writing.
//
// Output: one JSON line. Exit: 0 ran (or dry run), 1 bad arguments or refused, 2 a write failed.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <string>
#include <vector>

namespace {

std::atomic<bool> g_stop{false};
constexpr uint64_t kFile = 64ull << 20;
constexpr DWORD kBlock = 1u << 20;

BOOL WINAPI on_ctrl(DWORD) {
    g_stop.store(true);
    return TRUE;
}

std::wstring volume_of(const std::wstring& path) {
    wchar_t v[MAX_PATH] = {};
    return GetVolumePathNameW(path.c_str(), v, MAX_PATH) ? std::wstring(v) : std::wstring();
}

std::string utf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::string jesc(const std::string& s) {
    std::string o;
    for (const char c : s) {
        if (c == '"' || c == '\\') o += '\\';
        o += c;
    }
    return o;
}

int usage(const char* why) {
    std::fprintf(stderr, "fill: %s\nusage: fill --dir D --mb N --seconds S [--rate MBPS] [--min-free-gb G] [--dry-run]\n",
                 why);
    return 1;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    std::wstring dir;
    long long mb = 0, seconds = 0, rate = 0, min_free_gb = 20;
    bool dry = false;
    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        const bool has = i + 1 < argc;
        if (a == L"--dir" && has)
            dir = argv[++i];
        else if (a == L"--mb" && has)
            mb = std::wcstoll(argv[++i], nullptr, 10);
        else if (a == L"--seconds" && has)
            seconds = std::wcstoll(argv[++i], nullptr, 10);
        else if (a == L"--rate" && has)
            rate = std::wcstoll(argv[++i], nullptr, 10);
        else if (a == L"--min-free-gb" && has)
            min_free_gb = std::wcstoll(argv[++i], nullptr, 10);
        else if (a == L"--dry-run")
            dry = true;
        else
            return usage("unknown or incomplete argument");
    }
    if (dir.empty()) return usage("--dir D is required");
    const DWORD attrs = GetFileAttributesW(dir.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0)
        return usage("--dir must be an existing folder");
    if (mb < 1 || mb > 100 * 1024) return usage("--mb N is required, from 1 to 102400");
    if (seconds < 1 || seconds > 3600) return usage("--seconds S is required, from 1 to 3600");
    if (rate < 0 || rate > 100000) return usage("--rate must be from 1 to 100000 (0 or absent = as fast as it can)");
    if (min_free_gb < 0) return usage("--min-free-gb must not be negative");

    wchar_t sysroot[MAX_PATH] = {};
    GetEnvironmentVariableW(L"SystemRoot", sysroot, MAX_PATH);
    const std::wstring vol = volume_of(dir), sysvol = volume_of(sysroot);
    if (vol.empty()) return usage("cannot tell which volume --dir is on");
    if (_wcsicmp(vol.c_str(), sysvol.c_str()) == 0) return usage("refused: --dir is on the system volume");
    ULARGE_INTEGER free_bytes{}, total{}, total_free{};
    if (!GetDiskFreeSpaceExW(dir.c_str(), &free_bytes, &total, &total_free)) return usage("cannot read free space");
    // No floor at all is for a volume made for the test, never for one that holds anyone's files.
    if (min_free_gb == 0 && total.QuadPart >= (4ull << 30))
        return usage("refused: --min-free-gb 0 is only for a test volume smaller than 4 GiB");
    const long long free_gb = static_cast<long long>(free_bytes.QuadPart >> 30);
    const long long after_gb = static_cast<long long>((free_bytes.QuadPart - std::min<uint64_t>(free_bytes.QuadPart,
                                                                                              static_cast<uint64_t>(mb) << 20)) >> 30);
    if (after_gb < min_free_gb) return usage("refused: the write would leave the volume under --min-free-gb");
    if (dry) {
        std::printf("{\"tool\":\"fill\",\"dry_run\":true,\"dir\":\"%s\",\"volume\":\"%s\",\"mb\":%lld,\"seconds\":%lld,"
                    "\"rate_mb_s\":%lld,\"free_gb\":%lld,\"free_after_gb\":%lld,\"min_free_gb\":%lld}\n",
                    jesc(utf8(dir)).c_str(), jesc(utf8(vol)).c_str(), mb, seconds, rate, free_gb, after_gb, min_free_gb);
        return 0;
    }

    SetConsoleCtrlHandler(on_ctrl, TRUE);
    const std::wstring folder = dir + L"\\headroom-fill-" + std::to_wstring(GetCurrentProcessId());
    if (!CreateDirectoryW(folder.c_str(), nullptr)) return usage("cannot create the work folder");
    std::vector<char> block(kBlock, 'h');
    std::vector<HANDLE> files;
    const ULONGLONG t0 = GetTickCount64();
    uint64_t written = 0;
    bool failed = false;
    const uint64_t target = static_cast<uint64_t>(mb) << 20;
    while (!g_stop.load() && written < target && GetTickCount64() - t0 < static_cast<ULONGLONG>(seconds) * 1000) {
        if (written % kFile == 0) {
            const std::wstring f = folder + L"\\f" + std::to_wstring(files.size()) + L".bin";
            const HANDLE h = CreateFileW(f.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                         FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
            if (h == INVALID_HANDLE_VALUE) {
                failed = true;
                break;
            }
            files.push_back(h);
        }
        DWORD put = 0;
        if (!WriteFile(files.back(), block.data(), kBlock, &put, nullptr) || put != kBlock) {
            failed = true;
            break;
        }
        written += kBlock;
        if (rate > 0) Sleep(static_cast<DWORD>(1000 / rate));
    }
    while (!g_stop.load() && GetTickCount64() - t0 < static_cast<ULONGLONG>(seconds) * 1000) Sleep(100);
    for (const HANDLE h : files) CloseHandle(h);  // delete-on-close removes each file
    RemoveDirectoryW(folder.c_str());
    std::printf("{\"tool\":\"fill\",\"written_mb\":%llu,\"files\":%zu,\"failed\":%s,\"elapsed_s\":%.2f}\n",
                static_cast<unsigned long long>(written >> 20), files.size(), failed ? "true" : "false",
                static_cast<double>(GetTickCount64() - t0) / 1000.0);
    return failed ? 2 : 0;
}
