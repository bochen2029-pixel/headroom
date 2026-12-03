// headroom · focus.cpp — see focus.h. Lifted from spikes/t08_focus.cpp.
#include "focus.h"

#include <shellapi.h>

#include <iterator>
#include <string>

namespace headroom {

namespace {

bool is_frame_host(DWORD pid) {
    const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (h == nullptr) return false;
    wchar_t buf[1024];
    DWORD n = static_cast<DWORD>(std::size(buf));
    bool yes = false;
    if (QueryFullProcessImageNameW(h, 0, buf, &n)) {
        const std::wstring_view p(buf, n);
        const std::wstring_view tail = L"\\ApplicationFrameHost.exe";
        yes = p.size() >= tail.size() && iequals(p.substr(p.size() - tail.size()), tail);
    }
    CloseHandle(h);
    return yes;
}

struct FindOther {
    DWORD owner;
    DWORD found;
};

BOOL CALLBACK find_other(HWND w, LPARAM lp) {
    auto* f = reinterpret_cast<FindOther*>(lp);
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    if (pid != 0 && pid != f->owner) {
        f->found = pid;
        return FALSE;
    }
    return TRUE;
}

}  // namespace

Focus read_focus() {
    Focus f;
    if (const HWND w = GetForegroundWindow()) {
        DWORD pid = 0;
        GetWindowThreadProcessId(w, &pid);
        // A UWP app's frame belongs to ApplicationFrameHost; the app owns a child window.
        if (pid != 0 && is_frame_host(pid)) {
            FindOther ff{pid, 0};
            EnumChildWindows(w, find_other, reinterpret_cast<LPARAM>(&ff));
            if (ff.found != 0) {
                pid = ff.found;
                f.unwrapped = true;
            }
        }
        f.fg_pid = pid;
    }
    QUERY_USER_NOTIFICATION_STATE s{};
    f.notification = SUCCEEDED(SHQueryUserNotificationState(&s)) ? static_cast<int>(s) : -1;
    LASTINPUTINFO lii{};
    lii.cbSize = sizeof(lii);
    if (GetLastInputInfo(&lii)) f.idle_ms = GetTickCount() - lii.dwTime;
    if (const HDESK d = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS)) {
        wchar_t name[64] = {};
        DWORD need = 0;
        if (GetUserObjectInformationW(d, UOI_NAME, name, static_cast<DWORD>(sizeof(name)), &need))
            f.input_desktop_default = _wcsicmp(name, L"Default") == 0;
        CloseDesktop(d);
    } else {
        f.input_desktop_default = false;
        f.input_desktop_error = GetLastError();
    }
    return f;
}

bool LockTracker::update(const Focus& f) {
    null_streak_ = f.fg_pid == 0 ? null_streak_ + 1 : 0;
    locked_ = null_streak_ >= 2 && (f.notification == QUNS_NOT_PRESENT || !f.input_desktop_default);
    return locked_;
}

bool fullscreen_or_presentation(int n) {
    return n == QUNS_BUSY || n == QUNS_RUNNING_D3D_FULL_SCREEN || n == QUNS_PRESENTATION_MODE;
}

void selftest_focus(Checks& c) {
    Focus none;
    none.fg_pid = 0;
    none.notification = QUNS_NOT_PRESENT;
    none.input_desktop_default = false;
    Focus some;
    some.fg_pid = 1234;
    some.notification = QUNS_ACCEPTS_NOTIFICATIONS;
    LockTracker t;
    check(c, !t.update(none), "focus: one NULL read is not a lock (activation can be changing)");
    check(c, t.update(none), "focus: two NULL reads with the not-present state are a lock");
    check(c, !t.update(some), "focus: a foreground window ends it");
    Focus flicker;
    flicker.fg_pid = 0;
    flicker.notification = QUNS_ACCEPTS_NOTIFICATIONS;
    LockTracker u;
    u.update(flicker);
    check(c, !u.update(flicker), "focus: NULL reads on a usable default desktop are not a lock");
    check(c, fullscreen_or_presentation(QUNS_PRESENTATION_MODE) && !fullscreen_or_presentation(QUNS_ACCEPTS_NOTIFICATIONS),
          "focus: presentation mode counts as full screen, normal does not");
    const Focus live = read_focus();
    check(c, live.notification >= -1, "focus: the live state reads without error");
}

}  // namespace headroom
