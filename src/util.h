// headroom · util.h — helpers every module shares: the selftest counter, JSON escaping, UTF-8,
// case-insensitive matching, time. Header-only. Nothing here touches another process.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cwctype>
#include <string>
#include <string_view>

namespace headroom {

// ---- selftest
struct Checks {
    int run = 0;
    int failed = 0;
};

inline void check(Checks& c, bool ok, const char* what) {
    ++c.run;
    if (!ok) ++c.failed;
    std::printf("  %s  %s\n", ok ? "ok  " : "FAIL", what);
}

// ---- text
// JSON string body. UTF-8 passes through untouched; only what the grammar forbids is escaped.
inline std::string json_escape(std::string_view s) {
    std::string o;
    o.reserve(s.size() + 8);
    for (const char ch : s) {
        const unsigned char c = static_cast<unsigned char>(ch);
        switch (c) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    o += buf;
                } else {
                    o += ch;
                }
        }
    }
    return o;
}

inline std::string utf8(std::wstring_view w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

inline std::wstring wide(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

// Case folding for paths and image names: lower case, and '/' is the same as '\'.
inline wchar_t fold(wchar_t c) { return c == L'/' ? L'\\' : static_cast<wchar_t>(std::towlower(c)); }

inline std::wstring folded(std::wstring_view s) {
    std::wstring o(s);
    for (wchar_t& c : o) c = fold(c);
    return o;
}

inline bool iequals(std::wstring_view a, std::wstring_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (fold(a[i]) != fold(b[i])) return false;
    return true;
}

// Case-insensitive glob over the whole string: '*' matches any run (separators included), '?'
// matches one character, and '/' equals '\'.
inline bool glob(std::wstring_view pat, std::wstring_view s) {
    size_t p = 0, t = 0, star = std::wstring_view::npos, mark = 0;
    while (t < s.size()) {
        if (p < pat.size() && pat[p] == L'*') {
            star = p++;
            mark = t;
        } else if (p < pat.size() && (pat[p] == L'?' || fold(pat[p]) == fold(s[t]))) {
            ++p;
            ++t;
        } else if (star != std::wstring_view::npos) {
            p = star + 1;
            t = ++mark;
        } else {
            return false;
        }
    }
    while (p < pat.size() && pat[p] == L'*') ++p;
    return p == pat.size();
}

// ---- time
inline uint64_t ft64(const FILETIME& f) { return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; }

// The system time on the clock a process's creation time is stamped with: the precise one. The
// usual call (GetSystemTimeAsFileTime) moves only on clock ticks and can read EARLIER than the
// creation time of a process a few milliseconds old (F27). Whatever is compared with creation
// times ("born before this moment") is stamped with this.
inline uint64_t precise_now() {
    FILETIME f{};
    GetSystemTimePreciseAsFileTime(&f);
    return ft64(f);
}

// Seconds on the performance counter, from an arbitrary origin.
inline double now_s() {
    static const double per_tick = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return 1.0 / static_cast<double>(f.QuadPart);
    }();
    LARGE_INTEGER v{};
    QueryPerformanceCounter(&v);
    return static_cast<double>(v.QuadPart) * per_tick;
}

}  // namespace headroom
