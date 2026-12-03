// spikes/t08_focus.cpp — claim T8, with A2 and A5: which processes would the protected-by-activity
// rule (spec §5.1) protect right now? Once a second it prints the foreground window's owner (with
// ApplicationFrameHost unwrapped), that owner's app family, every process with an active audio
// session and the family of each, the notification state, the idle time, and the input desktop.
//
// CLASS: quiet. Read-only: window owners, audio session state, process images and start times.
// It prints process names, PIDs and image paths, never window titles.
//
//   t08_focus --seconds N [--json]      N from 1 to 3600
//
// The real T8 needs the owner at the keyboard working through the scenarios in spikes/README.md
// (browser, a call, a video on a second monitor, a UWP app, a terminal running a build, the Claude
// desktop app with a session working). Run without the owner, it is a smoke test.
//
// App family, as spec §5.1 defines it: the processes that share the anchor's executable image path
// and are connected to it by ancestry. Here: the connected component, among processes with the
// anchor's exact image path, of parent-child links whose parent started before the child.
//
// Output: one line per second (one JSON line per second with --json), then a summary JSON line.
// Exit:   0 ran, 1 bad arguments, 2 could not read the audio sessions at all.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <tlhelp32.h>
#include <shellapi.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <vector>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")

namespace {

struct Proc {
    DWORD pid = 0;
    DWORD ppid = 0;
    std::wstring exe;    // image name from the snapshot
    std::wstring path;   // full image path, read on demand
    uint64_t created = 0;
    bool path_read = false;
};

uint64_t ft64(const FILETIME& f) { return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; }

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
        if (static_cast<unsigned char>(c) >= 0x20) o += c;
    }
    return o;
}

using Table = std::map<DWORD, Proc>;

Table snapshot() {
    Table t;
    const HANDLE h = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (h == INVALID_HANDLE_VALUE) return t;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    for (BOOL ok = Process32FirstW(h, &pe); ok; ok = Process32NextW(h, &pe)) {
        Proc p;
        p.pid = pe.th32ProcessID;
        p.ppid = pe.th32ParentProcessID;
        p.exe = pe.szExeFile;
        t[p.pid] = p;
    }
    CloseHandle(h);
    return t;
}

// Image path and start time, read once per process per sample. Query access only.
void read_path(Proc& p) {
    if (p.path_read) return;
    p.path_read = true;
    const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p.pid);
    if (h == nullptr) return;
    wchar_t buf[2048];
    DWORD n = static_cast<DWORD>(std::size(buf));
    if (QueryFullProcessImageNameW(h, 0, buf, &n)) p.path.assign(buf, n);
    FILETIME c{}, e{}, k{}, u{};
    if (GetProcessTimes(h, &c, &e, &k, &u)) p.created = ft64(c);
    CloseHandle(h);
}

std::set<DWORD> family(Table& t, DWORD anchor) {
    std::set<DWORD> fam;
    const auto it = t.find(anchor);
    if (it == t.end()) return fam;
    read_path(it->second);
    const std::wstring path = it->second.path;
    fam.insert(anchor);
    if (path.empty()) return fam;
    std::vector<DWORD> same;
    for (auto& [pid, p] : t) {
        if (_wcsicmp(p.exe.c_str(), it->second.exe.c_str()) != 0) continue;
        read_path(p);
        if (!p.path.empty() && _wcsicmp(p.path.c_str(), path.c_str()) == 0) same.push_back(pid);
    }
    bool grew = true;
    while (grew) {
        grew = false;
        for (const DWORD pid : same) {
            if (fam.count(pid)) continue;
            const Proc& p = t[pid];
            const bool parent_in = fam.count(p.ppid) && t[p.ppid].created != 0 && t[p.ppid].created <= p.created;
            bool child_in = false;
            for (const DWORD f : fam) {
                const Proc& q = t[f];
                if (q.ppid == pid && p.created != 0 && p.created <= q.created) child_in = true;
            }
            if (parent_in || child_in) {
                fam.insert(pid);
                grew = true;
            }
        }
    }
    return fam;
}

struct FgFind {
    DWORD owner;
    DWORD found;
};

BOOL CALLBACK find_other(HWND w, LPARAM lp) {
    auto* f = reinterpret_cast<FgFind*>(lp);
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    if (pid != 0 && pid != f->owner) {
        f->found = pid;
        return FALSE;
    }
    return TRUE;
}

struct Audio {
    DWORD pid = 0;
    bool active = false;
    bool capture = false;
};

bool read_audio(std::vector<Audio>& out, std::string& err) {
    IMMDeviceEnumerator* en = nullptr;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                  reinterpret_cast<void**>(&en));
    if (FAILED(hr)) {
        err = "MMDeviceEnumerator";
        return false;
    }
    IMMDeviceCollection* devs = nullptr;
    hr = en->EnumAudioEndpoints(eAll, DEVICE_STATE_ACTIVE, &devs);
    if (FAILED(hr)) {
        en->Release();
        err = "EnumAudioEndpoints";
        return false;
    }
    UINT n = 0;
    devs->GetCount(&n);
    for (UINT i = 0; i < n; ++i) {
        IMMDevice* d = nullptr;
        if (FAILED(devs->Item(i, &d))) continue;
        bool capture = false;
        IMMEndpoint* ep = nullptr;
        if (SUCCEEDED(d->QueryInterface(__uuidof(IMMEndpoint), reinterpret_cast<void**>(&ep)))) {
            EDataFlow flow = eRender;
            if (SUCCEEDED(ep->GetDataFlow(&flow))) capture = flow == eCapture;
            ep->Release();
        }
        IAudioSessionManager2* m = nullptr;
        if (SUCCEEDED(d->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&m)))) {
            IAudioSessionEnumerator* se = nullptr;
            if (SUCCEEDED(m->GetSessionEnumerator(&se))) {
                int count = 0;
                se->GetCount(&count);
                for (int j = 0; j < count; ++j) {
                    IAudioSessionControl* c = nullptr;
                    if (FAILED(se->GetSession(j, &c))) continue;
                    IAudioSessionControl2* c2 = nullptr;
                    if (SUCCEEDED(c->QueryInterface(__uuidof(IAudioSessionControl2), reinterpret_cast<void**>(&c2)))) {
                        if (c2->IsSystemSoundsSession() != S_OK) {
                            AudioSessionState st = AudioSessionStateInactive;
                            c2->GetState(&st);
                            DWORD pid = 0;
                            if (c2->GetProcessId(&pid) == S_OK && pid != 0) {
                                Audio a;
                                a.pid = pid;
                                a.active = st == AudioSessionStateActive;
                                a.capture = capture;
                                out.push_back(a);
                            }
                        }
                        c2->Release();
                    }
                    c->Release();
                }
                se->Release();
            }
            m->Release();
        }
        d->Release();
    }
    devs->Release();
    en->Release();
    return true;
}

const char* notification_state() {
    QUERY_USER_NOTIFICATION_STATE s{};
    if (FAILED(SHQueryUserNotificationState(&s))) return "unreadable";
    switch (s) {
        case QUNS_NOT_PRESENT: return "not_present";
        case QUNS_BUSY: return "busy";
        case QUNS_RUNNING_D3D_FULL_SCREEN: return "d3d_full_screen";
        case QUNS_PRESENTATION_MODE: return "presentation";
        case QUNS_ACCEPTS_NOTIFICATIONS: return "accepts_notifications";
        case QUNS_QUIET_TIME: return "quiet_time";
        case QUNS_APP: return "app";
        default: return "other";
    }
}

std::string input_desktop() {
    const HDESK d = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (d == nullptr) return "unavailable (error " + std::to_string(GetLastError()) + ")";
    wchar_t name[256] = {};
    DWORD need = 0;
    std::string s =
        GetUserObjectInformationW(d, UOI_NAME, name, static_cast<DWORD>(sizeof(name)), &need) ? utf8(name) : "unnamed";
    CloseDesktop(d);
    return s;
}

std::string names(Table& t, const std::set<DWORD>& pids) {
    std::map<std::string, int> by;
    for (const DWORD pid : pids) ++by[t.count(pid) ? utf8(t[pid].exe) : std::string("?")];
    std::string s;
    for (const auto& [n, c] : by) s += (s.empty() ? "" : ", ") + n + (c > 1 ? " x" + std::to_string(c) : "");
    return s;
}

std::string jpids(const std::set<DWORD>& s) {
    std::string o = "[";
    for (const DWORD p : s) o += (o.size() > 1 ? "," : "") + std::to_string(p);
    return o + "]";
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    int seconds = 0;
    bool json = false;
    for (int i = 1; i < argc; ++i) {
        if (std::wcscmp(argv[i], L"--seconds") == 0 && i + 1 < argc)
            seconds = static_cast<int>(std::wcstol(argv[++i], nullptr, 10));
        else if (std::wcscmp(argv[i], L"--json") == 0)
            json = true;
        else {
            std::fprintf(stderr, "usage: t08_focus --seconds N [--json]   (N from 1 to 3600)\n");
            return 1;
        }
    }
    if (seconds < 1 || seconds > 3600) {
        std::fprintf(stderr, "t08_focus: --seconds N is required, N from 1 to 3600\n");
        return 1;
    }
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    DWORD last_fg = 0;
    int null_fg = 0, uwp_unwrapped = 0, audio_failures = 0, samples = 0;
    std::set<std::string> fg_seen;
    for (int s = 1; s <= seconds; ++s) {
        Table t = snapshot();

        const HWND w = GetForegroundWindow();
        DWORD fg = 0;
        bool unwrapped = false;
        if (w == nullptr) {
            ++null_fg;
            fg = last_fg;  // spec §5.1: keep the previous answer while activation is changing
        } else {
            GetWindowThreadProcessId(w, &fg);
            if (t.count(fg) && _wcsicmp(t[fg].exe.c_str(), L"ApplicationFrameHost.exe") == 0) {
                FgFind f{fg, 0};
                EnumChildWindows(w, find_other, reinterpret_cast<LPARAM>(&f));
                if (f.found != 0) {
                    fg = f.found;
                    unwrapped = true;
                    ++uwp_unwrapped;
                }
            }
        }
        last_fg = fg;
        const std::set<DWORD> fg_family = fg != 0 ? family(t, fg) : std::set<DWORD>{};
        if (fg != 0 && t.count(fg)) {
            read_path(t[fg]);
            fg_seen.insert(utf8(t[fg].exe));
        }

        std::vector<Audio> audio;
        std::string audio_err;
        if (!read_audio(audio, audio_err)) ++audio_failures;
        std::set<DWORD> audio_active, audio_family;
        for (const Audio& a : audio)
            if (a.active) audio_active.insert(a.pid);
        for (const DWORD pid : audio_active)
            for (const DWORD f : family(t, pid)) audio_family.insert(f);

        LASTINPUTINFO lii{};
        lii.cbSize = sizeof(lii);
        GetLastInputInfo(&lii);
        const DWORD idle_ms = GetTickCount() - lii.dwTime;
        const char* notif = notification_state();
        const std::string desk = input_desktop();
        ++samples;

        const std::string fg_name = fg != 0 && t.count(fg) ? utf8(t[fg].exe) : std::string("none");
        const std::string fg_path = fg != 0 && t.count(fg) ? utf8(t[fg].path) : std::string();
        if (json) {
            std::printf("{\"t\":%d,\"fg\":%lu,\"fg_image\":\"%s\",\"fg_path\":\"%s\",\"fg_null\":%s,\"uwp_unwrapped\":%s,"
                        "\"fg_family\":%s,\"audio_sessions\":%zu,\"audio_active\":%s,\"audio_family\":%s,"
                        "\"notification\":\"%s\",\"idle_ms\":%lu,\"input_desktop\":\"%s\"}\n",
                        s, fg, jesc(fg_name).c_str(), jesc(fg_path).c_str(), w == nullptr ? "true" : "false",
                        unwrapped ? "true" : "false", jpids(fg_family).c_str(), audio.size(),
                        jpids(audio_active).c_str(), jpids(audio_family).c_str(), notif, idle_ms, jesc(desk).c_str());
        } else {
            std::printf("t=%-3d fg %-6lu %-28s family %-3zu [%s]%s%s\n", s, fg, fg_name.c_str(), fg_family.size(),
                        names(t, fg_family).c_str(), w == nullptr ? "  (foreground NULL: kept previous)" : "",
                        unwrapped ? "  (unwrapped from ApplicationFrameHost)" : "");
            std::printf("      audio sessions %zu, active %zu [%s], protected by audio %zu; notification %s; idle %lu ms; "
                        "input desktop %s\n",
                        audio.size(), audio_active.size(), names(t, audio_active).c_str(), audio_family.size(), notif,
                        idle_ms, desk.c_str());
        }
        std::fflush(stdout);
        if (s < seconds) Sleep(1000);
    }
    CoUninitialize();

    std::string seen;
    for (const std::string& n : fg_seen) seen += (seen.empty() ? "\"" : ",\"") + jesc(n) + "\"";
    std::printf("{\"spike\":\"t08_focus\",\"samples\":%d,\"foreground_null\":%d,\"uwp_unwrapped\":%d,"
                "\"audio_read_failures\":%d,\"foreground_images\":[%s]}\n",
                samples, null_fg, uwp_unwrapped, audio_failures, seen.c_str());
    return audio_failures == samples ? 2 : 0;
}
