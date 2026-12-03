// tests/disk.cpp — the disk side of T3 part two: a bucket-like writer at a chosen I/O priority,
// and a foreground reader that times every read.
//
// LOAD GENERATOR. Never run it without the owner's go-ahead for that run (D15). Writing,
// compiling and --dry-run are fine.
//
//   disk --make FILE --mb N                   the reader's file: N MB of data (N from 64 to 4096)
//   disk --writer DIR --mb N --io very_low|low|normal --seconds S [--dry-run]
//        One file of N MB in DIR (N from 64 to 8192), written with unbuffered, write-through 1 MB
//        writes, read back the same way, again and again until S seconds (1 to 600) have passed.
//        The process sets its own I/O priority first. The file deletes itself when it is closed,
//        so a killed writer leaves nothing. Reports MB/s written and read.
//   disk --reader FILE --seconds S
//        Random 4 KB unbuffered reads from FILE, one every 5 ms, each timed; p50, p95, p99 and max
//        in ms. Normal I/O priority, as a foreground app has.
//
// Unbuffered (FILE_FLAG_NO_BUFFERING), so every I/O goes to the device and its priority to the
// device queue; through the file cache, reads would be served from RAM and the priority would
// never be tested.
//
// Limits built in: refuses the system volume (the one holding %SystemRoot%); refuses to make or
// write a file that would leave the volume under --min-free-gb GiB free (default 20).
//
// Output: one JSON line. Exit: 0 ran (or dry run), 1 bad arguments or refused, 2 an I/O failure.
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

constexpr DWORD kChunk = 1u << 20;  // 1 MB
constexpr DWORD kBlock = 4096;

int usage(const char* why) {
    std::fprintf(stderr,
                 "disk: %s\nusage: disk --make FILE --mb N | --writer DIR --mb N --io very_low|low|normal --seconds S "
                 "[--dry-run] | --reader FILE --seconds S   [--min-free-gb G]\n",
                 why);
    return 1;
}

double qpc_ms() {
    static double per_ms = 0;
    if (per_ms == 0) {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        per_ms = static_cast<double>(f.QuadPart) / 1000.0;
    }
    LARGE_INTEGER v{};
    QueryPerformanceCounter(&v);
    return static_cast<double>(v.QuadPart) / per_ms;
}

// The volume root of a path ("D:\"), or empty.
std::wstring volume_of(const std::wstring& path) {
    wchar_t root[MAX_PATH] = {};
    return GetVolumePathNameW(path.c_str(), root, MAX_PATH) ? std::wstring(root) : std::wstring();
}

// Refuses the system volume and a volume that would be left under `min_free_gb` after `bytes`.
bool allowed(const std::wstring& path, uint64_t bytes, double min_free_gb, std::string& why) {
    const std::wstring vol = volume_of(path);
    wchar_t sysroot[MAX_PATH] = {};
    GetEnvironmentVariableW(L"SystemRoot", sysroot, MAX_PATH);
    if (vol.empty()) {
        why = "the path's volume cannot be read";
        return false;
    }
    if (_wcsicmp(vol.c_str(), volume_of(sysroot).c_str()) == 0) {
        why = "the system volume is refused";
        return false;
    }
    ULARGE_INTEGER free_bytes{}, total{}, total_free{};
    if (!GetDiskFreeSpaceExW(vol.c_str(), &free_bytes, &total, &total_free)) {
        why = "free space cannot be read";
        return false;
    }
    const double after_gb = (static_cast<double>(free_bytes.QuadPart) - static_cast<double>(bytes)) / (1024.0 * 1024 * 1024);
    if (after_gb < min_free_gb) {
        char b[160];
        std::snprintf(b, sizeof(b), "it would leave %.1f GiB free, under the %.0f GiB floor", after_gb, min_free_gb);
        why = b;
        return false;
    }
    return true;
}

bool set_own_io_priority(ULONG level) {
    using SetFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG);
    const auto set = reinterpret_cast<SetFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetInformationProcess"));
    return set != nullptr && set(GetCurrentProcess(), 33 /* ProcessIoPriority */, &level, sizeof(level)) == 0;
}

struct Stats {
    double p50 = 0, p95 = 0, p99 = 0, max = 0;
    size_t n = 0;
};

Stats stats(std::vector<double> v) {
    Stats s;
    s.n = v.size();
    if (v.empty()) return s;
    std::sort(v.begin(), v.end());
    const auto at = [&](double q) { return v[static_cast<size_t>(q * static_cast<double>(v.size() - 1))]; };
    s.p50 = at(0.5);
    s.p95 = at(0.95);
    s.p99 = at(0.99);
    s.max = v.back();
    return s;
}

int make(const std::wstring& file, long mb, double min_free_gb) {
    std::string why;
    if (!allowed(file, static_cast<uint64_t>(mb) << 20, min_free_gb, why)) return usage(why.c_str());
    const HANDLE h = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                 FILE_ATTRIBUTE_NORMAL | FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (h == INVALID_HANDLE_VALUE) return 2;
    auto* buf = static_cast<uint8_t*>(VirtualAlloc(nullptr, kChunk, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    for (DWORD i = 0; i < kChunk; ++i) buf[i] = static_cast<uint8_t>(i * 31 + 7);
    bool ok = true;
    for (long i = 0; i < mb && ok; ++i) {
        DWORD put = 0;
        ok = WriteFile(h, buf, kChunk, &put, nullptr) && put == kChunk;
    }
    CloseHandle(h);
    VirtualFree(buf, 0, MEM_RELEASE);
    std::printf("{\"tool\":\"disk\",\"mode\":\"make\",\"mb\":%ld,\"ok\":%s}\n", mb, ok ? "true" : "false");
    return ok ? 0 : 2;
}

int writer(const std::wstring& dir, long mb, const std::wstring& io, long seconds, double min_free_gb, bool dry) {
    ULONG level = 2;
    if (io == L"very_low")
        level = 0;
    else if (io == L"low")
        level = 1;
    else if (io != L"normal")
        return usage("--io must be very_low, low or normal");
    const std::wstring file = dir + L"\\writer-" + std::to_wstring(GetCurrentProcessId()) + L".bin";
    std::string why;
    if (!allowed(file, static_cast<uint64_t>(mb) << 20, min_free_gb, why)) return usage(why.c_str());
    if (dry) {
        std::printf("{\"tool\":\"disk\",\"mode\":\"writer\",\"dry_run\":true,\"mb\":%ld,\"io\":\"%ls\",\"seconds\":%ld}\n", mb,
                    io.c_str(), seconds);
        return 0;
    }
    const bool io_set = set_own_io_priority(level);
    const HANDLE h = CreateFileW(file.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                 FILE_ATTRIBUTE_NORMAL | FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH |
                                     FILE_FLAG_DELETE_ON_CLOSE,
                                 nullptr);
    if (h == INVALID_HANDLE_VALUE) return 2;
    auto* buf = static_cast<uint8_t*>(VirtualAlloc(nullptr, kChunk, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    for (DWORD i = 0; i < kChunk; ++i) buf[i] = static_cast<uint8_t>(i * 13 + 1);
    const double t0 = qpc_ms();
    double write_ms = 0, read_ms = 0;
    uint64_t written = 0, read = 0;
    bool ok = true;
    while (ok && qpc_ms() - t0 < seconds * 1000.0) {
        LARGE_INTEGER zero{};
        SetFilePointerEx(h, zero, nullptr, FILE_BEGIN);
        double a = qpc_ms();
        for (long i = 0; i < mb && ok && qpc_ms() - t0 < seconds * 1000.0; ++i) {
            DWORD put = 0;
            ok = WriteFile(h, buf, kChunk, &put, nullptr) && put == kChunk;
            written += put;
        }
        write_ms += qpc_ms() - a;
        SetFilePointerEx(h, zero, nullptr, FILE_BEGIN);
        a = qpc_ms();
        const uint64_t limit = written < (static_cast<uint64_t>(mb) << 20) ? written : (static_cast<uint64_t>(mb) << 20);
        for (uint64_t done = 0; done < limit && ok && qpc_ms() - t0 < seconds * 1000.0; done += kChunk) {
            DWORD got = 0;
            ok = ReadFile(h, buf, kChunk, &got, nullptr) && got == kChunk;
            read += got;
        }
        read_ms += qpc_ms() - a;
    }
    CloseHandle(h);  // and the file is gone
    VirtualFree(buf, 0, MEM_RELEASE);
    std::printf("{\"tool\":\"disk\",\"mode\":\"writer\",\"io\":\"%ls\",\"io_set\":%s,\"mb\":%ld,\"seconds\":%ld,"
                "\"write_mb_s\":%.1f,\"read_mb_s\":%.1f,\"written_mb\":%.0f,\"read_mb\":%.0f,\"ok\":%s}\n",
                io.c_str(), io_set ? "true" : "false", mb, seconds,
                write_ms > 0 ? (static_cast<double>(written) / 1048576.0) / (write_ms / 1000.0) : 0.0,
                read_ms > 0 ? (static_cast<double>(read) / 1048576.0) / (read_ms / 1000.0) : 0.0,
                static_cast<double>(written) / 1048576.0, static_cast<double>(read) / 1048576.0, ok ? "true" : "false");
    return ok ? 0 : 2;
}

int reader(const std::wstring& file, long seconds) {
    set_own_io_priority(2);  // what a foreground app has
    const HANDLE h = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL | FILE_FLAG_NO_BUFFERING | FILE_FLAG_RANDOM_ACCESS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return 2;
    LARGE_INTEGER size{};
    GetFileSizeEx(h, &size);
    const uint64_t blocks = static_cast<uint64_t>(size.QuadPart) / kBlock;
    if (blocks == 0) {
        CloseHandle(h);
        return 2;
    }
    auto* buf = static_cast<uint8_t*>(VirtualAlloc(nullptr, kBlock, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    std::vector<double> ms;
    uint64_t x = 0x9E3779B97F4A7C15ull ^ GetTickCount64();
    const double t0 = qpc_ms();
    int failed = 0;
    while (qpc_ms() - t0 < seconds * 1000.0) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        OVERLAPPED ov{};
        const uint64_t off = (x % blocks) * kBlock;
        ov.Offset = static_cast<DWORD>(off);
        ov.OffsetHigh = static_cast<DWORD>(off >> 32);
        DWORD got = 0;
        const double a = qpc_ms();
        if (ReadFile(h, buf, kBlock, &got, &ov) && got == kBlock)
            ms.push_back(qpc_ms() - a);
        else
            ++failed;
        if (timer != nullptr) {
            LARGE_INTEGER due{};
            due.QuadPart = -50000;  // 5 ms
            SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
            WaitForSingleObject(timer, INFINITE);
        } else {
            Sleep(5);
        }
    }
    if (timer != nullptr) CloseHandle(timer);
    CloseHandle(h);
    VirtualFree(buf, 0, MEM_RELEASE);
    const Stats s = stats(ms);
    std::printf("{\"tool\":\"disk\",\"mode\":\"reader\",\"seconds\":%ld,\"reads\":%zu,\"failed\":%d,\"p50\":%.3f,\"p95\":%.3f,"
                "\"p99\":%.3f,\"max\":%.3f}\n",
                seconds, s.n, failed, s.p50, s.p95, s.p99, s.max);
    return s.n > 0 ? 0 : 2;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    std::wstring make_file, writer_dir, reader_file, io = L"normal";
    long mb = 0, seconds = 0;
    double min_free_gb = 20;
    bool dry = false;
    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        const bool has = i + 1 < argc;
        if (a == L"--make" && has)
            make_file = argv[++i];
        else if (a == L"--writer" && has)
            writer_dir = argv[++i];
        else if (a == L"--reader" && has)
            reader_file = argv[++i];
        else if (a == L"--mb" && has)
            mb = std::wcstol(argv[++i], nullptr, 10);
        else if (a == L"--io" && has)
            io = argv[++i];
        else if (a == L"--seconds" && has)
            seconds = std::wcstol(argv[++i], nullptr, 10);
        else if (a == L"--min-free-gb" && has)
            min_free_gb = std::wcstod(argv[++i], nullptr);
        else if (a == L"--dry-run")
            dry = true;
        else
            return usage("unknown or incomplete argument");
    }
    if (min_free_gb < 5) return usage("--min-free-gb must be at least 5");
    if (!make_file.empty()) {
        if (mb < 64 || mb > 4096) return usage("--make needs --mb from 64 to 4096");
        return make(make_file, mb, min_free_gb);
    }
    if (!writer_dir.empty()) {
        if (mb < 64 || mb > 8192) return usage("--writer needs --mb from 64 to 8192");
        if (seconds < 1 || seconds > 600) return usage("--writer needs --seconds from 1 to 600");
        return writer(writer_dir, mb, io, seconds, min_free_gb, dry);
    }
    if (!reader_file.empty()) {
        if (seconds < 1 || seconds > 600) return usage("--reader needs --seconds from 1 to 600");
        return reader(reader_file, seconds);
    }
    return usage("one of --make, --writer or --reader is required");
}
