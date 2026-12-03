// headroom · log.cpp — see log.h.
#include "log.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "nt.h"
#include "pipe.h"
#include "state.h"

namespace headroom {

namespace {

std::wstring log_path() { return state_dir() + L"\\log.jsonl"; }

std::string read_all(const std::wstring& path) {
    const HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    std::string s;
    char buf[65536];
    DWORD got = 0;
    while (ReadFile(h, buf, sizeof(buf), &got, nullptr) && got != 0) s.append(buf, got);
    CloseHandle(h);
    return s;
}

// What was appended past `offset`. A file smaller than `offset` has rolled over, so it is read
// from the start.
std::string read_from(const std::wstring& path, uint64_t& offset) {
    const HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    LARGE_INTEGER size{};
    std::string s;
    if (GetFileSizeEx(h, &size)) {
        if (static_cast<uint64_t>(size.QuadPart) < offset) offset = 0;
        LARGE_INTEGER at{};
        at.QuadPart = static_cast<LONGLONG>(offset);
        if (SetFilePointerEx(h, at, nullptr, FILE_BEGIN)) {
            char buf[65536];
            DWORD got = 0;
            while (ReadFile(h, buf, sizeof(buf), &got, nullptr) && got != 0) s.append(buf, got);
        }
    }
    CloseHandle(h);
    return s;
}

// The whole lines at the front of `s`; a line still being written stays for the next read.
std::string whole_lines(const std::string& s) {
    const size_t cut = s.rfind('\n');
    return cut == std::string::npos ? std::string() : s.substr(0, cut + 1);
}

std::vector<std::string> lines_of(const std::string& s) {
    std::vector<std::string> out;
    size_t at = 0;
    while (at < s.size()) {
        size_t end = s.find('\n', at);
        if (end == std::string::npos) end = s.size();
        size_t stop = end;
        if (stop > at && s[stop - 1] == '\r') --stop;  // headroom writes \n; a line added by another tool may end \r\n
        if (stop > at) out.emplace_back(s, at, stop - at);
        at = end + 1;
    }
    return out;
}

// "11:40:01.123  adopt  fence=0xFFF job=... pid=1234": the event, then its fields by name.
std::string human(const std::string& line) {
    Flat f;
    if (!Flat::parse(line, f)) return line;
    const std::string t = f.str("t");
    const size_t tpos = t.find('T');
    std::string out = (tpos == std::string::npos ? t : t.substr(tpos + 1, 12)) + "  " + f.str("event");
    std::vector<std::pair<std::string, std::string>> rest(f.all().begin(), f.all().end());
    std::sort(rest.begin(), rest.end());
    for (const auto& [k, v] : rest)
        if (k != "t" && k != "event") out += "  " + k + "=" + v;
    return out;
}

}  // namespace

std::string iso_now() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    TIME_ZONE_INFORMATION tz{};
    const DWORD mode = GetTimeZoneInformation(&tz);
    long bias = tz.Bias + (mode == TIME_ZONE_ID_DAYLIGHT ? tz.DaylightBias : tz.StandardBias);  // minutes west of UTC
    const char sign = bias > 0 ? '-' : '+';
    bias = bias < 0 ? -bias : bias;
    char b[40];
    std::snprintf(b, sizeof(b), "%04u-%02u-%02uT%02u:%02u:%02u.%03u%c%02ld:%02ld", st.wYear, st.wMonth, st.wDay, st.wHour,
                  st.wMinute, st.wSecond, st.wMilliseconds, sign, bias / 60, bias % 60);
    return b;
}

void log_event(const char* event, Line l) {
    std::string s = Line().s("t", iso_now()).s("event", event).str();
    const std::string more = l.str();
    if (more.size() > 2) {
        s.pop_back();
        s += "," + more.substr(1);
    }
    s += "\n";
    const std::wstring path = log_path();
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa) && fa.nFileSizeHigh == 0 &&
        fa.nFileSizeLow > 8u * 1024 * 1024)
        MoveFileExW(path.c_str(), (state_dir() + L"\\log.1.jsonl").c_str(), MOVEFILE_REPLACE_EXISTING);
    // FILE_APPEND_DATA: each write lands whole at the end, whoever else is appending.
    const HANDLE h = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD put = 0;
    WriteFile(h, s.data(), static_cast<DWORD>(s.size()), &put, nullptr);
    CloseHandle(h);
}

int cmd_log(int argc, char** argv) {
    bool follow = false, json = false;
    size_t tail = 50;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--follow")
            follow = true;
        else if (a == "--json")
            json = true;
        else if (a == "--tail" && i + 1 < argc)
            tail = static_cast<size_t>(std::strtoul(argv[++i], nullptr, 10));
        else {
            std::fputs("usage: headroom log [--tail N] [--json] [--follow]\n", stderr);
            return 1;
        }
    }
    const std::wstring path = log_path();
    const std::string first = whole_lines(read_all(path));
    const std::vector<std::string> all = lines_of(first);
    const size_t from = all.size() > tail ? all.size() - tail : 0;
    for (size_t i = from; i < all.size(); ++i) std::puts(json ? all[i].c_str() : human(all[i]).c_str());
    std::fflush(stdout);
    // --follow reads only what was appended since, a whole line at a time.
    uint64_t offset = first.size();
    while (follow) {
        Sleep(500);
        const std::string more = whole_lines(read_from(path, offset));
        for (const std::string& l : lines_of(more)) std::puts(json ? l.c_str() : human(l).c_str());
        offset += more.size();
        std::fflush(stdout);
    }
    return 0;
}

int cmd_why(int argc, char** argv) {
    if (argc < 3) {
        std::fputs("usage: headroom why <pid|image>\n", stderr);
        return 1;
    }
    const std::string target = argv[2];
    const bool by_pid = target.find_first_not_of("0123456789") == std::string::npos;
    const std::vector<std::string> all = lines_of(read_all(state_dir() + L"\\log.1.jsonl") + read_all(log_path()));
    std::vector<std::string> hits;
    for (const std::string& line : all) {
        Flat f;
        if (!Flat::parse(line, f)) continue;
        const bool match = by_pid ? (f.str("pid") == target || f.str("root") == target)
                                  : iequals(wide(f.str("image")), wide(target));
        if (match) hits.push_back(line);
    }
    std::printf("%s %s: %zu logged action(s)\n", by_pid ? "pid" : "image", target.c_str(), hits.size());
    for (const std::string& h : hits) std::printf("  %s\n", human(h).c_str());
    if (by_pid) {
        const DWORD pid = static_cast<DWORD>(std::strtoul(target.c_str(), nullptr, 10));
        if (const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_QUERY_INFORMATION, FALSE, pid)) {
            DWORD_PTR pm = 0, sm = 0;
            GetProcessAffinityMask(h, &pm, &sm);
            const DWORD cls = GetPriorityClass(h);
            ULONG io = 99;
            nt::io_priority(h, io);
            std::printf("  now: priority class 0x%lX, affinity 0x%llX, I/O priority %lu, memory priority %lu", cls,
                        static_cast<unsigned long long>(pm), io, memory_priority(h));
            CloseHandle(h);
            std::string reply;
            if (pipe_call(Line().s("op", "status").str(), reply, 1000) == Call::Ok)
                std::printf("; %s a headroom tree\n",
                            reply.find("," + target + ",") != std::string::npos ||
                                    reply.find("[" + target + ",") != std::string::npos ||
                                    reply.find("," + target + "]") != std::string::npos ||
                                    reply.find("[" + target + "]") != std::string::npos
                                ? "in"
                                : "not in");
            else
                std::printf("; no daemon running\n");
        } else {
            std::printf("  now: not running\n");
        }
    }
    return 0;
}

void selftest_log(Checks& c) {
    wchar_t before[1024] = {};
    const DWORD had = GetEnvironmentVariableW(L"HEADROOM_STATE", before, 1024);
    wchar_t tmp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring dir = std::wstring(tmp) + L"headroom-logtest-" + std::to_wstring(GetCurrentProcessId());
    SetEnvironmentVariableW(L"HEADROOM_STATE", dir.c_str());
    log_event("adopt", Line().u("pid", 1234).s("job", "Local\\headroom-tree-1234-5"));
    log_event("level", Line().i("from", 2).i("to", 4));
    const std::vector<std::string> lines = lines_of(read_all(dir + L"\\log.jsonl"));
    Flat a, b;
    const bool parsed = lines.size() == 2 && Flat::parse(lines[0], a) && Flat::parse(lines[1], b);
    check(c, parsed, "log: two events are two lines");
    check(c, parsed && a.str("event") == "adopt" && a.u64("pid") == 1234 && b.i64("to") == 4 && a.str("t").size() >= 23,
          "log: each carries its time, its event and its fields");
    check(c, parsed && human(lines[1]).find("level") != std::string::npos && human(lines[1]).find("to=4") != std::string::npos,
          "log: and reads as one line for people");
    const std::vector<std::string> mixed = lines_of("{\"a\":1}\r\n{\"b\":2}\n\r\n{\"c\":");
    check(c, mixed.size() == 3 && mixed[0] == "{\"a\":1}" && mixed[1] == "{\"b\":2}" &&
                 whole_lines("{\"a\":1}\n{\"c\":") == "{\"a\":1}\n",
          "log: lines split on \\n or \\r\\n, blank ones dropped, and a line still being written is held back");
    DeleteFileW((dir + L"\\log.jsonl").c_str());
    RemoveDirectoryW(dir.c_str());
    SetEnvironmentVariableW(L"HEADROOM_STATE", had > 0 && had < 1024 ? before : nullptr);
}

}  // namespace headroom
