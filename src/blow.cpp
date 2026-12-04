// headroom · blow.cpp — see blow.h.
#include "blow.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <numeric>
#include <unordered_map>

#include "config.h"
#include "log.h"
#include "nt.h"
#include "pipe.h"
#include "flatjson.h"
#include "state.h"
#include "sense.h"

namespace headroom {

const char* fate_text(Fate f) {
    switch (f) {
        case Fate::End: return "would be ended";
        case Fate::NotOpenable: return "cannot be opened";
        case Fate::OtherUser: return "another user";
        case Fate::OtherSession: return "another session";
        case Fate::Headroom: return "headroom";
        case Fate::Desktop: return "the desktop";
        case Fate::OutOfScope: return "outside the scope";
        case Fate::Listed: return "on your list";
        case Fate::Hosting: return "holds a kept console";
        case Fate::Working: return "must not be cut off";
    }
    return "?";
}

const std::vector<const wchar_t*>& desktop_images() {
    // The shell, the input stack, the hosts of per-user services and of the shell's own pieces, and
    // the console hosts (which leave by themselves with their last client, and which a kept
    // console program cannot live without). Processes of other users, such as csrss, winlogon, dwm
    // and fontdrvhost, are never reached at all (D16); they are named here for a session where the
    // token check could not tell.
    static const std::vector<const wchar_t*> kImages = {
        L"explorer.exe",        L"sihost.exe",             L"ctfmon.exe",
        L"taskhostw.exe",       L"ShellHost.exe",          L"ShellExperienceHost.exe",
        L"StartMenuExperienceHost.exe", L"SearchHost.exe", L"TextInputHost.exe",
        L"RuntimeBroker.exe",   L"ApplicationFrameHost.exe", L"svchost.exe",
        L"dllhost.exe",         L"backgroundTaskHost.exe", L"SecurityHealthSystray.exe",
        L"SecurityHealthHost.exe", L"smartscreen.exe",     L"LockApp.exe",
        L"DefenderSessionHelper.exe",
        // What some people cannot use the machine without: ending these takes it away, not back.
        L"Narrator.exe",        L"Magnify.exe",            L"osk.exe",
        L"VoiceAccess.exe",     L"AtBroker.exe",
        L"conhost.exe",         L"OpenConsole.exe",        L"csrss.exe",
        L"winlogon.exe",        L"dwm.exe",                L"fontdrvhost.exe",
    };
    return kImages;
}

namespace {

bool is_headroom(const std::wstring& image) { return iequals(image, L"headroom.exe") || iequals(image, L"headroomw.exe"); }

bool is_desktop_image(const std::wstring& image) {
    for (const wchar_t* d : desktop_images())
        if (iequals(image, d)) return true;
    return false;
}

bool is_console_host(const std::wstring& image) { return iequals(image, L"conhost.exe") || iequals(image, L"OpenConsole.exe"); }

bool under(const std::wstring& path, const std::wstring& dir) {
    return !dir.empty() && path.size() > dir.size() && path[dir.size()] == L'\\' &&
           iequals(std::wstring_view(path).substr(0, dir.size()), std::wstring_view(dir));
}

// The desktop itself: a name from the list, running from the Windows folder. A program that only
// borrows such a name, from some other folder, is not it. (Windows Terminal brings a console host
// of its own; and where a path cannot be read, the name decides, on the keeping side.)
bool is_desktop(const View& p, const std::wstring& windows) {
    if (!is_desktop_image(p.image)) return false;
    if (p.path.empty() || under(p.path, windows)) return true;
    return iequals(p.image, L"OpenConsole.exe") && glob(L"*\\WindowsApps\\Microsoft.WindowsTerminal*\\OpenConsole.exe", p.path);
}

// The shell's own panes draw through helpers they start themselves (the search pane, the Start
// menu and the input panel through WebView2 processes). Everything one of these started is part
// of the desktop: a host kept without its renderer is a pane that does not come up.
bool is_experience_host(const std::wstring& image) {
    for (const wchar_t* h : {L"SearchHost.exe", L"StartMenuExperienceHost.exe", L"ShellExperienceHost.exe", L"ShellHost.exe",
                             L"TextInputHost.exe", L"LockApp.exe"})
        if (iequals(image, h)) return true;
    return false;
}

// Tools that must not be cut off half-way: what they leave behind is worse than lost work. Disk
// and image tools, Windows servicing and installers, and the programs that hold fan speeds (a fan
// left at its idle speed under load). A firmware updater belongs here too, and cannot be known by
// name: `[blow] keep` is where the owner names one. Virtual machines are not here: ending one is
// a power cut for its guest, and it is often what holds the memory.
bool is_never_interrupted(const std::wstring& image) {
    for (const wchar_t* g : {L"chkdsk.exe", L"diskpart.exe", L"format.com", L"dism.exe", L"DismHost.exe", L"msiexec.exe", L"wusa.exe",
                             L"sfc.exe", L"defrag.exe", L"rufus*.exe", L"balenaEtcher*.exe", L"Win32DiskImager.exe", L"FanControl.exe",
                             L"SpeedFan.exe", L"MSIAfterburner.exe"})
        if (glob(g, image)) return true;
    return false;
}

// An entry with a path separator is a pattern for the full path; any other names the image.
bool listed(const View& p, const std::vector<std::wstring>& keep) {
    for (const std::wstring& g : keep) {
        if (g.empty()) continue;
        const bool by_path = g.find_first_of(L"\\/:") != std::wstring::npos;
        if (by_path ? (!p.path.empty() && glob(g, p.path)) : glob(g, p.image)) return true;
    }
    return false;
}

std::string gib(uint64_t bytes) {
    char b[32];
    std::snprintf(b, sizeof(b), "%.1f GiB", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
    return b;
}

}  // namespace

std::vector<Fate> blow_plan(const std::vector<View>& P, const BlowRules& r) {
    const size_t n = P.size();
    // The scope: its roots and everything descended from them. Parents first: a validated parent
    // started no later than its child.
    std::vector<char> in_scope(n, r.scope.empty() ? 1 : 0);
    if (!r.scope.empty()) {
        std::vector<int> order(n);
        std::iota(order.begin(), order.end(), 0);
        std::stable_sort(order.begin(), order.end(),
                         [&](int a, int b) { return P[static_cast<size_t>(a)].key.created < P[static_cast<size_t>(b)].key.created; });
        for (const int i : order) {
            const View& p = P[static_cast<size_t>(i)];
            const bool root = std::find(r.scope.begin(), r.scope.end(), p.key) != r.scope.end();
            if (root || (p.parent >= 0 && in_scope[static_cast<size_t>(p.parent)])) in_scope[static_cast<size_t>(i)] = 1;
        }
    }
    std::wstring windows = r.windows_dir;
    if (windows.empty()) {
        wchar_t dir[MAX_PATH];
        const UINT len = GetWindowsDirectoryW(dir, MAX_PATH);
        if (len > 0 && len < MAX_PATH) windows.assign(dir, len);
    }
    // What each process is by itself.
    std::vector<Fate> out(n, Fate::End);
    for (size_t i = 0; i < n; ++i) {
        const View& p = P[i];
        if (!p.openable)
            out[i] = Fate::NotOpenable;
        else if (!p.same_user)
            out[i] = Fate::OtherUser;
        else if (!p.same_session)
            out[i] = Fate::OtherSession;
        else if (is_headroom(p.image) || std::find(r.own.begin(), r.own.end(), p.key.pid) != r.own.end())
            out[i] = Fate::Headroom;
        else if (is_desktop(p, windows))
            out[i] = Fate::Desktop;
        else if (p.path.empty())
            // Where it runs from cannot be read, so what it is cannot be known: protected processes
            // are like this (Defender's helper in the user's session, on the target machine). Left alone.
            out[i] = Fate::NotOpenable;
        else if (!in_scope[i])
            out[i] = Fate::OutOfScope;
        else if (is_never_interrupted(p.image))
            out[i] = Fate::Working;
        else if (listed(p, r.keep))
            out[i] = Fate::Listed;
    }

    // What hangs on what: two things a name alone cannot say (the review of the blow, findings 1 and 5).
    // Parents are looked at before their children, in the order they were started.
    std::vector<int> by_age(n);
    std::iota(by_age.begin(), by_age.end(), 0);
    std::stable_sort(by_age.begin(), by_age.end(),
                     [&](int a, int b) { return P[static_cast<size_t>(a)].key.created < P[static_cast<size_t>(b)].key.created; });
    // Everything an experience host started is part of the desktop.
    std::vector<char> of_desktop(n, 0);
    for (const int i : by_age) {
        const size_t at = static_cast<size_t>(i);
        if (out[at] == Fate::Desktop) of_desktop[at] = is_experience_host(P[at].image) ? 1 : 0;
        const int parent = P[at].parent;
        if (out[at] != Fate::End || parent < 0 || !of_desktop[static_cast<size_t>(parent)]) continue;
        out[at] = Fate::Desktop;
        of_desktop[at] = 1;
    }
    // A program that is kept and runs in a terminal ends with that terminal, because the terminal
    // holds its console. So whatever stands above a kept program and has a console host of its
    // own among its children is kept as well.
    std::vector<char> has_console(n, 0);
    for (size_t i = 0; i < n; ++i)
        if (P[i].parent >= 0 && is_console_host(P[i].image)) has_console[static_cast<size_t>(P[i].parent)] = 1;
    for (size_t i = 0; i < n; ++i) {
        if (out[i] != Fate::Listed && out[i] != Fate::Headroom && out[i] != Fate::Working) continue;
        int above = P[i].parent;
        for (int hops = 0; above >= 0 && hops < 512; ++hops) {
            const size_t a = static_cast<size_t>(above);
            if (out[a] == Fate::End && has_console[a]) out[a] = Fate::Hosting;
            above = P[a].parent;
        }
    }
    return out;
}

// ------------------------------------------------------------------ firing
namespace {

uint64_t created_of(HANDLE h) {
    FILETIME c{}, e{}, k{}, u{};
    return GetProcessTimes(h, &c, &e, &k, &u) ? ft64(c) : 0;
}

// Every right the blow needs on a process it means to end, asked for once.
constexpr DWORD kBlowAccess = PROCESS_TERMINATE | PROCESS_SUSPEND_RESUME | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE;

// Is `i` a scope root or an orphan taken in, or does a chain of validated parents lead up from it
// to one? The plan works the same links downwards from the roots: the two must agree before
// anything is touched. (A guard against a mistake in the plan. Against a wrong link there is the
// table's own test: a parent must have been created strictly before its child.)
bool descends(const std::vector<View>& P, size_t i, const std::vector<Key>& scope, const std::vector<Key>& adopted) {
    int at = static_cast<int>(i);
    for (int hops = 0; at >= 0 && hops < 512; ++hops) {
        const View& p = P[static_cast<size_t>(at)];
        if (std::find(scope.begin(), scope.end(), p.key) != scope.end()) return true;
        if (std::find(adopted.begin(), adopted.end(), p.key) != adopted.end()) return true;
        at = p.parent;
    }
    return false;
}

struct Target {
    std::wstring image;
    std::wstring started_by;  // its parent's image when it was first seen, for the report
    uint64_t bytes = 0;
    HANDLE h = nullptr;       // opened once, at first sight, with kBlowAccess; closed when the blow is over
    bool critical = false;    // Windows marks it critical: never ended
    bool suspended = false;   // by this blow, through h: resumed through h if it is still there at the end
    bool asked = false;       // its turn to be ended has come
    bool terminated = false;  // TerminateProcess took it
    bool gone = false;        // seen to be gone
    bool by_us = false;       // it went by the blow's hand
    bool stuck = false;       // there, and could not be opened with the rights to end it
    bool orphan = false;      // taken in by its dead parent
};

// One process the plan would end, as a reading of the machine saw it.
struct Seen {
    Key key;
    std::wstring image, started_by;
    uint64_t bytes = 0;
    bool orphan = false;
};

// A process with no living parent, whose parent's PID was a target's: it is that target's child if
// it was started while the target lived, strictly inside its life. A process cannot start another
// in the instant it is created, nor in the instant it exits. And while the blow holds its handle
// to the target, the system does not hand the target's PID to anyone else.
bool orphan_of(uint64_t child_created, uint64_t parent_created, uint64_t parent_exited) {
    return parent_exited != 0 && child_created > parent_created && child_created < parent_exited;
}

// True when the process may not be ended because ending it would stop Windows, or when that
// cannot be found out.
bool is_critical(HANDLE h) {
    BOOL crit = FALSE;
    return !IsProcessCritical(h, &crit) || crit != FALSE;
}

}  // namespace

BlowReport blow_fire(const BlowRules& given, const BlowOptions& o, Freezer& freezer) {
    BlowReport rep;
    const double t0 = now_s();
    const bool scoped = o.extent == BlowExtent::Scoped;
    if (scoped && given.scope.empty()) {
        rep.refused = "a scoped blow needs a scope; an empty one is never read as everything";
        return rep;
    }
    if (!scoped && !given.scope.empty()) {
        rep.refused = "a blow of the whole session takes no scope";
        return rep;
    }
    DWORD own_session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &own_session);
    if (!scoped && own_session == 0) {
        rep.refused = "a blow of the whole session is fired from inside that session, not from session 0";
        return rep;
    }
    BlowRules rules = given;
    rules.own.push_back(GetCurrentProcessId());
    MEMORYSTATUSEX mem{};
    mem.dwLength = sizeof(mem);
    GlobalMemoryStatusEx(&mem);
    rep.available_before = mem.ullAvailPhys;
    // With commit nearly gone nothing is suspended first: a daemon that then failed to allocate
    // would leave them all frozen, and its guard might fail the same way (the review of the blow, finding 15).
    rep.low_commit = mem.ullAvailPageFile < 512ull * 1024 * 1024;

    Sensing sense(3.0, 1.0);
    std::unordered_map<Key, Target, KeyHash> all;  // everything it set out to end, over all passes
    // By PID: when a target that has gone was created, and when it exited. For the orphan rule.
    std::unordered_map<DWORD, std::pair<uint64_t, uint64_t>> ended;
    std::vector<Key> adopted;  // orphans taken in: in scope by their dead parent, kept apart from the roots given
    std::string stop;          // set when a reading cannot be trusted, or the limit is passed: nothing more is touched

    // One reading of the machine: what the plan would end now. It touches nothing.
    const auto look = [&]() -> std::vector<Seen> {
        std::vector<Seen> out;
        Table table;
        Inputs in;
        if (!sense.tick(now_s(), table, in)) {
            stop = "the process table could not be read";
            return out;
        }
        // A child that a target started in its last moments has no living parent to be found
        // under. It joins the scope by its dead parent, if it was started inside that one's life.
        if (scoped)
            for (size_t i = 0; i < in.procs.size(); ++i) {
                if (in.procs[i].parent >= 0) continue;
                const auto was = ended.find(table.procs[i].ppid);
                if (was == ended.end() || !orphan_of(in.procs[i].key.created, was->second.first, was->second.second)) continue;
                if (std::find(adopted.begin(), adopted.end(), in.procs[i].key) == adopted.end()) adopted.push_back(in.procs[i].key);
            }
        BlowRules planning = rules;
        planning.scope.insert(planning.scope.end(), adopted.begin(), adopted.end());
        const std::vector<Fate> plan = blow_plan(in.procs, planning);
        for (size_t i = 0; i < plan.size(); ++i) {
            if (plan[i] != Fate::End) continue;
            const View& p = in.procs[i];
            if (scoped && !descends(in.procs, i, rules.scope, adopted)) {
                stop = "the plan named process " + std::to_string(p.key.pid) + " (" + utf8(p.image) +
                       "), which does not descend from the scope";
                return {};
            }
            Seen s;
            s.key = p.key;
            s.image = p.image;
            s.bytes = table.procs[i].commit;
            if (p.parent >= 0) s.started_by = in.procs[static_cast<size_t>(p.parent)].image;
            s.orphan = std::find(adopted.begin(), adopted.end(), p.key) != adopted.end();
            out.push_back(std::move(s));
        }
        return out;
    };
    // A target has gone: when it was created and when it exited, for the orphan rule.
    const auto note_exit = [&](const Key& k, HANDLE h) {
        FILETIME made{}, left_at{}, kernel{}, user{};
        if (GetProcessTimes(h, &made, &left_at, &kernel, &user) && ft64(left_at) != 0) ended[k.pid] = {k.created, ft64(left_at)};
    };

    bool journal_ok = static_cast<bool>(o.persist) && !rep.low_commit;
    int suspended_first = 0;
    std::vector<std::pair<Key, HANDLE>> held;
    std::vector<Key> todo;
    try {  // (the passes below are not indented under it: a blow that runs out of memory stops, and resumes what it suspended)
    for (int pass = 0; pass < 4 && stop.empty(); ++pass) {
        const std::vector<Seen> seen = look();
        if (!stop.empty()) break;
        // The limit is on every process named in all, over every pass. Above it at the first
        // reading, nothing has been touched; above it later, it stops where it is.
        size_t fresh = 0;
        for (const Seen& s : seen)
            if (all.find(s.key) == all.end()) ++fresh;
        if (o.max_targets > 0 && all.size() + fresh > static_cast<size_t>(o.max_targets)) {
            stop = pass == 0 ? "the first reading named " + std::to_string(fresh) + " processes, above the limit of " +
                                   std::to_string(o.max_targets) + " this blow was given"
                             : std::to_string(all.size() + fresh) + " processes named in all, above the limit of " +
                                   std::to_string(o.max_targets) + " this blow was given: it stopped there";
            break;
        }
        // First sight: one handle each, with every right the blow will need, and the creation time
        // checked on it. From here on this process is reached through that handle only.
        for (const Seen& s : seen) {
            if (all.find(s.key) != all.end()) continue;
            Target t;
            t.image = s.image;
            t.started_by = s.started_by;
            t.bytes = s.bytes;
            t.orphan = s.orphan;
            t.h = OpenProcess(kBlowAccess, FALSE, s.key.pid);
            if (t.h == nullptr) {
                if (GetLastError() == ERROR_INVALID_PARAMETER) {
                    // It went by itself between the reading and now. What it started before that
                    // is still its own: its exit is put at this moment, which is at most a few
                    // milliseconds late.
                    t.gone = true;
                    ended[s.key.pid] = {s.key.created, precise_now()};
                } else {
                    t.stuck = true;  // there, and not to be opened with the right to end it: it is not suspended either
                }
            } else if (created_of(t.h) != s.key.created) {
                CloseHandle(t.h);  // the PID has passed to another process, which is not touched
                t.h = nullptr;
                t.gone = true;
                ended[s.key.pid] = {s.key.created, precise_now()};
            } else {
                t.critical = is_critical(t.h);
            }
            all.emplace(s.key, std::move(t));
        }
        todo.clear();
        for (const auto& [k, t] : all)
            if (t.h != nullptr && !t.gone && !t.critical && !t.asked) todo.push_back(k);
        if (todo.empty()) break;
        rep.fired = true;
        ++rep.passes;

        if (journal_ok) {
            // Suspended first: the load stops at once, and nothing in reach can start a replacement.
            // The ledger and the journal name each one before it is suspended (D20), and it is
            // suspended through the handle that will end it.
            held.clear();
            for (const Key& k : todo) held.emplace_back(k, all.find(k)->second.h);
            std::string unwritten;
            for (const Key& k : freezer.freeze_held(kBlowGroup, held, o.persist, &unwritten)) {
                all.find(k)->second.suspended = true;
                ++suspended_first;
            }
            if (!unwritten.empty()) journal_ok = false;  // from here on they are ended without being suspended (D50)
        }
        for (const Key& k : todo) {
            Target& t = all.find(k)->second;
            t.asked = true;
            if (WaitForSingleObject(t.h, 0) == WAIT_OBJECT_0) {  // it went by itself, or by someone else's hand
                t.gone = true;
                note_exit(k, t.h);
                continue;
            }
            if (is_critical(t.h)) {  // it has become critical since it was first seen
                t.critical = true;
                continue;
            }
            if (!o.no_end) t.terminated = TerminateProcess(t.h, kBlowExitCode) != FALSE;
        }
        // Ending is asked for, not instant: two seconds in all for them to go.
        const double until = now_s() + (o.no_end ? 0.0 : 2.0);
        for (auto& [k, t] : all) {
            if (!t.asked || t.gone || t.critical || t.h == nullptr) continue;
            const double left = until - now_s();
            if (WaitForSingleObject(t.h, left > 0 ? static_cast<DWORD>(left * 1000.0) : 0) != WAIT_OBJECT_0) continue;
            DWORD code = 0;
            t.gone = true;
            t.by_us = t.terminated && GetExitCodeProcess(t.h, &code) && code == kBlowExitCode;
            note_exit(k, t.h);
        }
    }
    } catch (const std::bad_alloc&) {
        stop = "memory ran out part-way: it stopped, and what it had suspended runs on";
    }

    // The blow is over. Whatever it suspended and did not end is resumed through the handle it was
    // suspended through, once, and its record leaves the ledger; then the handles go. Nothing in
    // this loop allocates or opens anything, so it cannot fail for want of memory.
    for (auto& [k, t] : all) {
        if (t.h == nullptr) continue;
        if (!t.gone && WaitForSingleObject(t.h, 0) == WAIT_OBJECT_0) {  // it went after the wait was over
            DWORD code = 0;
            t.gone = true;
            t.by_us = t.terminated && GetExitCodeProcess(t.h, &code) && code == kBlowExitCode;
        }
        if (t.suspended && (t.gone || nt::resume_process(t.h) == 0)) {
            freezer.forget(k);
            t.suspended = false;
        }
        CloseHandle(t.h);
        t.h = nullptr;
    }
    rep.suspended_first = suspended_first;
    try {
        // One it could not resume through its handle is tried once more the ledger's way, and stays
        // listed if that fails too; records of processes it ended while another pause held them
        // leave the ledger; the journal follows.
        if (freezer.count(kBlowGroup) != 0) freezer.thaw(kBlowGroup, "the blow is over: what it could not end runs on");
        freezer.prune();
        if (o.persist) o.persist();
    } catch (const std::bad_alloc&) {
        // The ledger and the journal still name them: off, a clean exit or the guard resumes them.
    }
    // What is still there and still meant to go: it could not be ended, or something that stays
    // has started it since.
    try {
        if (stop.empty() && rep.fired)
            for (const Seen& s : look()) {
                std::wstring said = s.image;
                if (all.find(s.key) == all.end())
                    said += s.started_by.empty() ? std::wstring(L" (started since)") : L" (started since, by " + s.started_by + L")";
                else if (freezer.listed(s.key))
                    said += L" (still paused: another pause of headroom's holds it)";
                else
                    said += L" (could not be ended)";
                rep.survivors.push_back(std::move(said));
            }
    } catch (const std::bad_alloc&) {
        if (stop.empty()) stop = "memory ran out while it looked at what was left";
    }

    for (const auto& [k, t] : all) {
        ++rep.targets;
        if (t.orphan) ++rep.orphans;
        if (t.critical) {
            ++rep.critical;
        } else if (t.gone) {
            ++rep.ended;
            rep.bytes += t.bytes;
        } else {
            ++rep.could_not;
        }
    }
    rep.refused = stop;  // after the last reading, which can itself find a reason
    GlobalMemoryStatusEx(&mem);
    rep.available_after = mem.ullAvailPhys;
    rep.seconds = now_s() - t0;

    if (o.log) {
        for (const auto& [k, t] : all) {
            if (t.gone) {
                o.log("blow_end", Line().u("pid", k.pid).s("image", utf8(t.image)).u("bytes", t.bytes).b("by_headroom", t.by_us).s("why",
                      "the emergency blow"));
            } else {
                const char* why = t.critical          ? "Windows marks it critical: ending it would stop the machine"
                                  : freezer.listed(k) ? "it could not be ended, and another pause of headroom's still holds it"
                                                      : "it could not be ended, and runs on";
                o.log(t.critical ? "blow_spared" : "blow_survivor", Line().u("pid", k.pid).s("image", utf8(t.image)).s("why", why));
            }
        }
        o.log("blow", Line()
                          .s("extent", scoped ? "scoped" : "session")
                          .s("by", o.by)
                          .i("targets", rep.targets)
                          .i("ended", rep.ended)
                          .i("suspended_first", rep.suspended_first)
                          .i("critical", rep.critical)
                          .i("could_not", rep.could_not)
                          .i("orphans", rep.orphans)
                          .i("passes", rep.passes)
                          .u("bytes", rep.bytes)
                          .i("ms", static_cast<long long>(rep.seconds * 1000.0))
                          .b("low_commit", rep.low_commit)
                          .u("available_before", rep.available_before)
                          .u("available_after", rep.available_after)
                          .u("survivors", rep.survivors.size())
                          .s("stopped", rep.refused)
                          .s("why", "the emergency blow was fired"));
    }
    return rep;
}

std::string blow_roots_refused(const std::vector<Key>& scope, const std::vector<DWORD>& callers) {
    std::vector<uint8_t> scratch;
    Table table;
    if (!take(table, scratch)) return "the process table could not be read";
    std::vector<Key> above;  // each caller and everything above it
    for (const DWORD caller : callers)
        for (int at = table.find(caller), hops = 0; at >= 0 && hops < 512; at = table.procs[static_cast<size_t>(at)].parent, ++hops)
            above.push_back(table.procs[static_cast<size_t>(at)].key);
    for (const Key& root : scope) {
        const int i = table.find(root);
        const std::wstring image = i >= 0 ? table.procs[static_cast<size_t>(i)].image : std::wstring();
        const char* why = i < 0                                                        ? "is not running"
                          : is_headroom(image) || is_desktop_image(image)              ? "is the desktop itself or headroom: not a tree to end"
                          : std::find(above.begin(), above.end(), root) != above.end() ? "is the one that asks, or something it runs under"
                                                                                        : nullptr;
        if (why != nullptr) return "process " + std::to_string(root.pid) + " (" + utf8(image) + ") " + why;
    }
    return std::string();
}

bool under_harness(DWORD pid, const std::vector<Rule>& rules) {
    std::vector<uint8_t> scratch;
    Table table;
    if (!take(table, scratch)) return true;  // cannot be shown not to be: refused
    Identities ids;
    for (int at = table.find(pid), hops = 0; at >= 0 && hops < 512; at = table.procs[static_cast<size_t>(at)].parent, ++hops) {
        const Identity& id = ids.get(table.procs[static_cast<size_t>(at)]);
        for (const Rule& r : rules)
            if (r.kind == Rule::Kind::AncestorPath && !id.path.empty() && glob(r.pattern, id.path)) return true;
    }
    return false;
}

bool process_integrity(HANDLE process, DWORD& rid) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token)) return false;
    DWORD need = 0;
    GetTokenInformation(token, TokenIntegrityLevel, nullptr, 0, &need);
    std::vector<uint8_t> buf(need);
    bool ok = need != 0 && GetTokenInformation(token, TokenIntegrityLevel, buf.data(), need, &need) != FALSE;
    if (ok) {
        const PSID sid = reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(buf.data())->Label.Sid;
        const UCHAR parts = *GetSidSubAuthorityCount(sid);
        ok = parts != 0;
        if (ok) rid = *GetSidSubAuthority(sid, static_cast<DWORD>(parts - 1));
    }
    CloseHandle(token);
    return ok;
}

namespace {

// `headroom blow --fire --only-under PID[,PID...]`: end those trees, here, in this process. No
// daemon is asked and there is no guard, so nothing is suspended first (invariant 2): the trees
// are ended in passes until a reading finds nothing left.
int fire_under(const std::vector<Key>& scope, int max_targets) {
    // A root must be a tree to end: not the desktop, not headroom, and not something this very
    // command runs under.
    const std::string refused = blow_roots_refused(scope, {GetCurrentProcessId()});
    if (!refused.empty()) {
        std::fprintf(stderr, "headroom blow: %s; nothing was ended\n", refused.c_str());
        return refused.find("could not be read") != std::string::npos ? 2 : 1;
    }
    BlowRules rules;  // no exemption list: the tree was named by hand
    rules.scope = scope;
    BlowOptions o;
    o.extent = BlowExtent::Scoped;
    o.max_targets = max_targets;
    o.by = "headroom blow --fire --only-under";
    o.log = [](const char* e, Line l) { log_event(e, std::move(l)); };
    Freezer none;
    const BlowReport r = blow_fire(rules, o, none);
    if (!r.refused.empty()) std::fprintf(stderr, "headroom blow: %s%s\n", r.refused.c_str(), r.fired ? "" : "; nothing was ended");
    if (!r.fired) {
        if (r.refused.empty()) std::puts("nothing to end: no process of those trees is left");
        return r.refused.empty() ? 0 : 2;
    }
    std::printf("ended %d of %d process(es), %s of private memory, in %.0f ms and %d pass(es)", r.ended, r.targets, gib(r.bytes).c_str(),
                r.seconds * 1000.0, r.passes);
    if (r.critical != 0) std::printf("; %d left alone (Windows marks them critical)", r.critical);
    if (r.could_not != 0) std::printf("; %d could not be ended", r.could_not);
    if (r.orphans != 0) std::printf("; %d of them found by their dead parent", r.orphans);
    std::printf("\n");
    for (const std::wstring& s : r.survivors) std::printf("  still there: %s\n", utf8(s).c_str());
    return r.could_not == 0 && r.survivors.empty() ? 0 : 2;
}

// Asks the daemon on this pipe: a scoped blow (`scope` given), or for the whole session (none) the
// panel at its question, which only a human pressing and holding BLOW NOW for a second fires
// (the review of the blow's wiring, 2; D61). The daemon decides; this only carries the request and
// prints the answer.
int fire_by_daemon(const std::vector<Key>& scope, int max_targets) {
    std::string pids;
    for (const Key& k : scope) pids += (pids.empty() ? "" : ",") + std::to_string(k.pid);
    Line req = Line().s("op", "blow").i("max", max_targets);
    if (pids.empty())
        req.b("confirm", true);  // the session form's --yes; a scoped request carries none
    else
        req.s("scope", pids);
    std::string reply;
    const Call call = pipe_call(req.str(), reply, 60000);
    Flat r;
    if (call != Call::Ok || !Flat::parse(reply, r)) {
        std::fputs(call == Call::NoServer ? "headroom blow: no daemon answers on this pipe; a blow of the whole session is fired by the "
                                            "daemon, which holds the journal and the guard (start it, or use the tray)\n"
                                          : "headroom blow: the daemon did not answer\n",
                   stderr);
        return 2;
    }
    if (!r.boolean("ok")) {
        std::fprintf(stderr, "headroom blow: refused by the daemon: %s\n", r.str("error").c_str());
        return 1;
    }
    if (r.boolean("panel")) {
        std::puts("the emergency blow's panel is open at its question, by the tray: pressing and holding BLOW NOW for a\n"
                  "second fires it; Cancel or Escape closes it. Nothing is fired from the command line.");
        return 0;
    }
    std::printf("the daemon ended %lld of %lld process(es), %s of private memory, in %lld ms and %lld pass(es); %lld suspended first",
                static_cast<long long>(r.i64("ended")), static_cast<long long>(r.i64("targets")), gib(r.u64("bytes")).c_str(),
                static_cast<long long>(r.i64("ms")), static_cast<long long>(r.i64("passes")), static_cast<long long>(r.i64("suspended_first")));
    if (r.i64("could_not") != 0) std::printf("; %lld could not be ended", static_cast<long long>(r.i64("could_not")));
    if (!r.str("stopped").empty()) std::printf("; it stopped: %s", r.str("stopped").c_str());
    std::printf("\n");
    return r.i64("could_not") == 0 && r.str("stopped").empty() ? 0 : 2;
}

}  // namespace

int cmd_blow(int argc, char** argv) {
    bool list = false, all = false, json = false, fire = false, via_daemon = false, yes = false, bad = argc < 3;
    std::vector<Key> under;
    int max_targets = 64;
    for (int i = 2; i < argc && !bad; ++i) {
        const std::string a = argv[i];
        if (a == "--list")
            list = true;
        else if (a == "--all")
            all = true;
        else if (a == "--json")
            json = true;
        else if (a == "--fire")
            fire = true;
        else if (a == "--daemon")
            via_daemon = true;
        else if (a == "--yes")
            yes = true;
        else if (a == "--max" && i + 1 < argc)
            max_targets = std::atoi(argv[++i]);
        else if (a == "--only-under" && i + 1 < argc) {
            // Each tree by its root's PID. The creation time is read now, so a PID that passes to
            // another process later is not taken for it.
            for (const char* s = argv[++i]; *s != '\0';) {
                char* end = nullptr;
                const unsigned long pid = std::strtoul(s, &end, 10);
                const bool well_formed = end != s && pid != 0 && (*end == ',' || *end == '\0');
                const HANDLE h = well_formed ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid)) : nullptr;
                if (h == nullptr) {
                    std::fprintf(stderr, "headroom blow: --only-under %s: no such process that can be opened\n", s);
                    return 1;
                }
                under.push_back(Key{static_cast<DWORD>(pid), created_of(h)});
                CloseHandle(h);
                s = *end == ',' ? end + 1 : end;
            }
        } else
            bad = true;
    }
    if (bad || list == fire || max_targets < 1 || max_targets > 5000 || (fire && (json || all))) {
        std::fputs("usage: headroom blow --list [--all] [--json] [--only-under PID[,PID...]]\n"
                   "       headroom blow --fire --only-under PID[,PID...] [--max N] [--daemon]\n"
                   "       headroom blow --fire --yes\n"
                   "  --list  What the emergency blow would end right now, and what would survive it. It ends nothing.\n"
                   "          The exemption list is `[blow] keep` in the config (`headroom config`). --all prints every process.\n"
                   "  --fire --only-under  Ends those trees: each process named and everything descended from it, and nothing\n"
                   "          else. Never the desktop, headroom, or a process of another user or session. It refuses when the\n"
                   "          trees hold more than --max processes (64 unless given). With --daemon the daemon does it,\n"
                   "          suspending each first under its journal; without, this command does it alone.\n"
                   "  --fire --yes  Opens THE EMERGENCY BLOW's panel at its question; nothing is fired from here. Pressing\n"
                   "          and holding BLOW NOW for a second then ends everything in your session but the desktop,\n"
                   "          headroom and your exemption list at once, and shuts WSL down: unsaved work is lost.\n"
                   "          Refused to a process in the bucket, under a coding-harness session or in another session,\n"
                   "          and when the daemon has no tray. The tray's EMERGENCY BLOW button and the [hotkeys] blow\n"
                   "          key are the other ways to open the panel.\n",
                   stderr);
        return 1;
    }
    if (fire && under.empty() && yes) return fire_by_daemon({}, 0);  // the whole session: the daemon decides
    if (fire && !under.empty() && via_daemon) return fire_by_daemon(under, max_targets);
    if (fire) {
        if (under.empty()) {
            std::fputs("headroom blow: the emergency blow ends everything in your session but the desktop, headroom and your\n"
                       "exemption list, at once: unsaved work is lost. To open its panel at the question, add --yes (only\n"
                       "pressing and holding BLOW NOW for a second fires it); `headroom blow --list` shows what it would\n"
                       "end. `headroom blow --fire --only-under PID` ends one tree.\n",
                       stderr);
            return 5;
        }
        return fire_under(under, max_targets);
    }
    Settings settings;
    std::vector<std::string> warnings;
    std::string refused;
    const bool config_ok = load_settings(settings, warnings, refused);
    Sensing sense(3.0, 1.0);
    Table table;
    Inputs in;
    if (!sense.tick(now_s(), table, in)) {
        std::fputs("headroom blow: the process table could not be read\n", stderr);
        return 2;
    }
    BlowRules rules;
    if (under.empty())
        rules.keep = settings.blow_keep;
    else
        rules.scope = under;  // a tree named by hand: the exemption list is for the whole session only
    rules.own.push_back(GetCurrentProcessId());
    const std::vector<Fate> plan = blow_plan(in.procs, rules);

    struct Group {
        int n = 0;
        uint64_t bytes = 0;
        std::wstring name;  // as the first of them spells it
    };
    std::map<std::wstring, Group> ended, kept, desk, spared;  // by image, folded
    int count[10] = {};
    uint64_t bytes[10] = {};
    int session = 0;
    for (size_t i = 0; i < plan.size(); ++i) {
        const int f = static_cast<int>(plan[i]);
        ++count[f];
        bytes[f] += table.procs[i].commit;
        if (in.procs[i].same_session) ++session;
        std::map<std::wstring, Group>* into = plan[i] == Fate::End       ? &ended
                                              : plan[i] == Fate::Listed  ? &kept
                                              : plan[i] == Fate::Desktop ? &desk
                                              : plan[i] == Fate::Hosting || plan[i] == Fate::Working ? &spared
                                                                                                    : nullptr;
        if (into != nullptr) {
            Group& g = (*into)[folded(in.procs[i].image)];
            ++g.n;
            g.bytes += table.procs[i].commit;
            if (g.name.empty()) g.name = in.procs[i].image;
        }
    }
    const auto sorted = [](const std::map<std::wstring, Group>& m) {
        std::vector<std::pair<std::wstring, Group>> v(m.begin(), m.end());
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second.bytes > b.second.bytes; });
        return v;
    };
    const auto ended_by_size = sorted(ended), kept_by_size = sorted(kept), desk_by_size = sorted(desk), spared_by_size = sorted(spared);
    // What the kept programs would lose: everything to be ended that one of them started, at any depth.
    int orphaned = 0;
    for (size_t i = 0; i < plan.size(); ++i) {
        if (plan[i] != Fate::End) continue;
        int above = in.procs[i].parent;
        for (int hops = 0; above >= 0 && hops < 512; above = in.procs[static_cast<size_t>(above)].parent, ++hops)
            if (plan[static_cast<size_t>(above)] == Fate::Listed) {
                ++orphaned;
                break;
            }
    }
    const int hosting_i = static_cast<int>(Fate::Hosting), working_i = static_cast<int>(Fate::Working);
    const int end_i = static_cast<int>(Fate::End), listed_i = static_cast<int>(Fate::Listed), desktop_i = static_cast<int>(Fate::Desktop);

    if (json) {
        std::string j = "{\"would_end\":" + std::to_string(count[end_i]) + ",\"would_end_bytes\":" + std::to_string(bytes[end_i]) +
                        ",\"session\":" + std::to_string(session) + ",\"machine\":" + std::to_string(plan.size()) +
                        ",\"kept_listed\":" + std::to_string(count[listed_i]) + ",\"kept_listed_bytes\":" + std::to_string(bytes[listed_i]) +
                        ",\"kept_desktop\":" + std::to_string(count[desktop_i]) + ",\"kept_desktop_bytes\":" + std::to_string(bytes[desktop_i]) +
                        ",\"kept_hosting\":" + std::to_string(count[hosting_i]) + ",\"kept_working\":" + std::to_string(count[working_i]) +
                        ",\"kept_would_lose\":" + std::to_string(orphaned) + ",\"wsl\":" + (settings.blow_wsl ? "true" : "false") +
                        ",\"config_ok\":" + (config_ok ? "true" : "false") + ",\"programs\":[";
        for (size_t i = 0; i < ended_by_size.size(); ++i)
            j += std::string(i ? "," : "") + "{\"image\":\"" + json_escape(utf8(ended_by_size[i].second.name)) + "\",\"n\":" +
                 std::to_string(ended_by_size[i].second.n) + ",\"bytes\":" + std::to_string(ended_by_size[i].second.bytes) + "}";
        j += "]}";
        std::puts(j.c_str());
        return 0;
    }

    std::printf("%s would end %d of the %d processes in your session (%zu on the machine),\n"
                "holding %s of private memory. This command ends nothing.\n\n",
                under.empty() ? "The emergency blow" : "Ending the trees under the processes given", count[end_i], session, plan.size(),
                gib(bytes[end_i]).c_str());
    std::printf("  would be ended, by program:\n");
    size_t shown = 0;
    uint64_t rest_bytes = 0;
    int rest_n = 0;
    for (const auto& [image, g] : ended_by_size) {
        if (shown < 12) {
            std::printf("    %-34s x%-4d %s\n", utf8(g.name).c_str(), g.n, gib(g.bytes).c_str());
            ++shown;
        } else {
            rest_bytes += g.bytes;
            rest_n += g.n;
        }
    }
    if (rest_n != 0)
        std::printf("    ... and %zu more programs      x%-4d %s\n", ended_by_size.size() - shown, rest_n, gib(rest_bytes).c_str());
    std::printf("\n  would survive:\n");
    std::printf("    on your list ([blow] keep)       x%-4d %s", count[listed_i], gib(bytes[listed_i]).c_str());
    for (size_t i = 0; i < kept_by_size.size() && i < 4; ++i)
        std::printf("%s%s x%d", i ? ", " : "   (", utf8(kept_by_size[i].second.name).c_str(), kept_by_size[i].second.n);
    std::printf("%s\n", kept_by_size.empty() ? "" : ")");
    if (orphaned != 0)
        std::printf("        but they would lose what they started: %d of the processes above (their tools, shells and servers)\n", orphaned);
    if (count[hosting_i] + count[working_i] != 0) {
        std::printf("    holding a kept program's console, or at work that must not be cut off   x%d  ", count[hosting_i] + count[working_i]);
        for (size_t i = 0; i < spared_by_size.size() && i < 4; ++i)
            std::printf("%s%s x%d", i ? ", " : "(", utf8(spared_by_size[i].second.name).c_str(), spared_by_size[i].second.n);
        std::printf(")\n");
    }
    std::printf("    the desktop itself               x%-4d %s", count[desktop_i], gib(bytes[desktop_i]).c_str());
    for (size_t i = 0; i < desk_by_size.size() && i < 3; ++i)
        std::printf("%s%s %s", i ? ", " : "   (largest: ", utf8(desk_by_size[i].second.name).c_str(), gib(desk_by_size[i].second.bytes).c_str());
    std::printf("%s\n", desk_by_size.empty() ? "" : ")");
    std::printf("    headroom                         x%d\n", count[static_cast<int>(Fate::Headroom)]);
    std::printf("    other users, other sessions, and what cannot be opened   x%d\n",
                count[static_cast<int>(Fate::OtherUser)] + count[static_cast<int>(Fate::OtherSession)] +
                    count[static_cast<int>(Fate::NotOpenable)]);
    const bool has_file = GetFileAttributesW(config_path().c_str()) != INVALID_FILE_ATTRIBUTES;
    std::printf("\n  your exemption list (%s):\n",
                !config_ok ? "the config was refused; these are the defaults"
                : has_file ? utf8(config_path()).c_str()
                           : "the defaults; `headroom config --init` writes the file where you can change it");
    if (settings.blow_keep.empty()) std::printf("    empty: nothing of yours survives\n");
    for (const std::wstring& g : settings.blow_keep) std::printf("    %s\n", utf8(g).c_str());
    std::printf("  WSL: %s\n", settings.blow_wsl ? "would be shut down with it (wsl = true)" : "left running (wsl = false)");
    if (!config_ok) std::printf("  config refused: %s\n", refused.c_str());
    if (all) {
        std::printf("\n  every process:\n");
        for (size_t i = 0; i < plan.size(); ++i)
            std::printf("    %6lu  %-34s %-18s %s\n", in.procs[i].key.pid, utf8(in.procs[i].image).c_str(), fate_text(plan[i]),
                        plan[i] == Fate::End || plan[i] == Fate::Listed ? gib(table.procs[i].commit).c_str() : "");
    }
    return 0;
}

// ------------------------------------------------------------------ selftest
namespace {

struct Made {
    std::vector<View> v;
    int add(DWORD pid, int parent, const wchar_t* image, const wchar_t* path, bool same_user = true, bool same_session = true,
            bool openable = true) {
        View x;
        x.key = Key{pid, 5000 + v.size()};
        x.parent = parent;
        x.image = image;
        x.path = path;
        x.same_user = same_user;
        x.same_session = same_session;
        x.openable = openable;
        v.push_back(x);
        const int i = static_cast<int>(v.size() - 1);
        if (parent >= 0) v[static_cast<size_t>(parent)].children.push_back(i);
        return i;
    }
};

}  // namespace

void selftest_blow(Checks& c) {
    {
        DWORD rid = 0;
        check(c, process_integrity(GetCurrentProcess(), rid) && rid >= SECURITY_MANDATORY_LOW_RID && rid <= SECURITY_MANDATORY_PROTECTED_PROCESS_RID,
              "blow: a process's integrity level is read from its token (the daemon's scoped form compares the caller's with its own)");
    }
    Made m;
    const int system = m.add(4, -1, L"System", L"", false, false, false);
    const int service = m.add(700, -1, L"svchost.exe", L"C:\\Windows\\System32\\svchost.exe", false, false);
    const int vm = m.add(710, -1, L"vmmemWSL", L"", false, false, false);
    const int other_session = m.add(720, -1, L"python.exe", L"C:\\Python\\python.exe", true, false);
    const int explorer = m.add(1000, -1, L"explorer.exe", L"C:\\Windows\\explorer.exe");
    const int daemon = m.add(1010, -1, L"headroomw.exe", L"C:\\headroom\\headroomw.exe");
    const int app = m.add(1100, explorer, L"Claude.exe", L"C:\\Program Files\\WindowsApps\\Claude_4.2_x64__p\\app\\Claude.exe");
    const int app_child = m.add(1101, app, L"Claude.exe", L"C:\\Program Files\\WindowsApps\\Claude_4.2_x64__p\\app\\Claude.exe");
    const int cli = m.add(1200, app, L"claude.exe", L"C:\\Users\\u\\AppData\\Local\\Claude-Data\\c\\claude-code\\2.1.3\\ab\\claude.exe");
    const int shell = m.add(1201, cli, L"pwsh.exe", L"C:\\Program Files\\PowerShell\\7\\pwsh.exe");
    const int console = m.add(1202, shell, L"conhost.exe", L"C:\\Windows\\System32\\conhost.exe");
    const int build = m.add(1203, shell, L"cl.exe", L"C:\\VS\\cl.exe");
    const int impostor = m.add(1300, explorer, L"claude.exe", L"C:\\tools\\claude.exe");
    const int browser = m.add(1400, explorer, L"chrome.exe", L"C:\\Chrome\\chrome.exe");
    const int tab = m.add(1401, browser, L"chrome.exe", L"C:\\Chrome\\chrome.exe");
    const int helper = m.add(1402, tab, L"python.exe", L"C:\\Python\\python.exe");
    const int asker = m.add(1500, explorer, L"other.exe", L"C:\\x\\other.exe");

    BlowRules r;
    r.windows_dir = L"C:\\Windows";  // the made-up table's, whatever this machine's is
    r.keep = default_settings().blow_keep;
    r.own = {1500};
    std::vector<Fate> f = blow_plan(m.v, r);
    const auto is = [&](int i, Fate want) { return f[static_cast<size_t>(i)] == want; };
    check(c, is(system, Fate::NotOpenable) && is(vm, Fate::NotOpenable) && is(service, Fate::OtherUser) && is(other_session, Fate::OtherSession),
          "blow: the system, services, WSL's machine and other sessions are never in the plan (D16)");
    check(c, is(explorer, Fate::Desktop) && is(console, Fate::Desktop) && is(daemon, Fate::Headroom) && is(asker, Fate::Headroom),
          "blow: the desktop and headroom survive, and so does the process that asks");
    check(c, is(app, Fate::Listed) && is(app_child, Fate::Listed) && is(cli, Fate::Listed),
          "blow: the default exemption list keeps the Claude desktop app and its sessions, by path");
    check(c, is(shell, Fate::End) && is(build, Fate::End), "blow: what a kept program started is ended: the list names programs, not trees");
    check(c, is(impostor, Fate::End), "blow: a program that only shares a kept program's name is ended");
    check(c, is(browser, Fate::End) && is(tab, Fate::End) && is(helper, Fate::End), "blow: everything else in the session is ended");

    r.keep = {L"chrome.exe"};
    f = blow_plan(m.v, r);
    check(c, is(browser, Fate::Listed) && is(tab, Fate::Listed) && is(helper, Fate::End) && is(app, Fate::End) && is(cli, Fate::End),
          "blow: an entry without a path names an image; the list is the user's, and what is off it goes");

    r.keep.clear();
    f = blow_plan(m.v, r);
    int ends = 0;
    for (const Fate x : f) ends += x == Fate::End ? 1 : 0;
    check(c, ends == 9 && is(explorer, Fate::Desktop) && is(console, Fate::Desktop) && is(daemon, Fate::Headroom) && is(service, Fate::OtherUser),
          "blow: with the list cleared, everything of the user's goes, and the desktop still stands");

    r.keep = default_settings().blow_keep;
    r.scope = {m.v[static_cast<size_t>(shell)].key};
    f = blow_plan(m.v, r);
    check(c, is(shell, Fate::End) && is(build, Fate::End) && is(browser, Fate::OutOfScope) && is(tab, Fate::OutOfScope) &&
                 is(impostor, Fate::OutOfScope) && is(cli, Fate::OutOfScope) && is(console, Fate::Desktop),
          "blow: with a scope, only what descends from it is ended (how a test fires it)");

    const int unread = m.add(1600, explorer, L"Guarded.exe", L"");
    r.keep.clear();
    r.scope.clear();
    f = blow_plan(m.v, r);
    check(c, is(unread, Fate::NotOpenable) && is(browser, Fate::End), "blow: a process whose program cannot be read is left alone");

    // What hangs on what, and what a name alone cannot say (the review of the blow).
    const std::wstring wt = L"C:\\Program Files\\WindowsApps\\Microsoft.WindowsTerminal_1.21_x64__8wekyb\\";
    const wchar_t* shell_path = L"C:\\Program Files\\PowerShell\\7\\pwsh.exe";
    const wchar_t* view_path = L"C:\\Program Files (x86)\\Microsoft\\EdgeWebView\\msedgewebview2.exe";
    const int term = m.add(1700, explorer, L"WindowsTerminal.exe", (wt + L"WindowsTerminal.exe").c_str());
    const int term_host = m.add(1701, term, L"OpenConsole.exe", (wt + L"OpenConsole.exe").c_str());
    const int term_shell = m.add(1702, term, L"pwsh.exe", shell_path);
    const int term_cli = m.add(1703, term_shell, L"claude.exe", L"C:\\Users\\u\\AppData\\Local\\Claude-Data\\c\\claude-code\\2.1.3\\ab\\claude.exe");
    const int other_term = m.add(1710, explorer, L"WindowsTerminal.exe", (wt + L"WindowsTerminal.exe").c_str());
    const int other_host = m.add(1711, other_term, L"OpenConsole.exe", (wt + L"OpenConsole.exe").c_str());
    const int other_shell = m.add(1712, other_term, L"pwsh.exe", shell_path);
    const int borrowed = m.add(1800, explorer, L"svchost.exe", L"C:\\Users\\u\\Downloads\\svchost.exe");
    const int search = m.add(1900, -1, L"SearchHost.exe", L"C:\\Windows\\SystemApps\\Client.CBS\\SearchHost.exe");
    const int pane = m.add(1901, search, L"msedgewebview2.exe", view_path);
    const int pane_child = m.add(1902, pane, L"msedgewebview2.exe", view_path);
    const int app_view = m.add(1903, browser, L"msedgewebview2.exe", view_path);
    const int disk_tool = m.add(2000, explorer, L"chkdsk.exe", L"C:\\Windows\\System32\\chkdsk.exe");
    const int magnifier = m.add(2100, explorer, L"Magnify.exe", L"C:\\Windows\\System32\\Magnify.exe");
    r.keep = default_settings().blow_keep;
    f = blow_plan(m.v, r);
    check(c, is(term_cli, Fate::Listed) && is(term, Fate::Hosting) && is(term_host, Fate::Desktop) && is(term_shell, Fate::End) &&
                 is(other_term, Fate::End) && is(other_host, Fate::Desktop) && is(other_shell, Fate::End),
          "blow: the terminal a kept program runs in is kept with it, since it holds its console; one with nothing kept inside is ended");
    check(c, is(borrowed, Fate::End) && is(explorer, Fate::Desktop), "blow: a program that borrows a desktop name from another folder is not the desktop");
    check(c, is(pane, Fate::Desktop) && is(pane_child, Fate::Desktop) && is(app_view, Fate::End),
          "blow: what the shell's own panes started is part of the desktop; the same helper under an ordinary program is not");
    check(c, is(disk_tool, Fate::Working) && is(magnifier, Fate::Desktop),
          "blow: a disk tool at work is not cut off, and what some people need to use the machine at all stays");
    check(c, orphan_of(150, 100, 200) && !orphan_of(250, 100, 200) && !orphan_of(50, 100, 200) && !orphan_of(150, 100, 0) &&
                 !orphan_of(100, 100, 200) && !orphan_of(200, 100, 200),
          "blow: a parentless process counts as a target's child only if it was started strictly inside that target's life");

    // ---- firing, on two small trees of the selftest's own: a cmd and the ping it runs, no window.
    struct Tree {
        PROCESS_INFORMATION pi{};
        Key root, ping;
    };
    std::vector<uint8_t> scratch;
    const auto start = [&](Tree& t) {
        wchar_t line[] = L"cmd.exe /c ping -n 40 127.0.0.1 >nul";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        if (!CreateProcessW(nullptr, line, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &t.pi)) return false;
        CloseHandle(t.pi.hThread);
        t.root = Key{t.pi.dwProcessId, created_of(t.pi.hProcess)};
        for (int tries = 0; tries < 80 && t.ping.pid == 0; ++tries) {  // until cmd has started its ping
            Sleep(25);
            Table table;
            if (!take(table, scratch)) continue;
            const int at = table.find(t.root);
            if (at < 0) break;
            for (const int kid : table.procs[static_cast<size_t>(at)].children)
                if (iequals(table.procs[static_cast<size_t>(kid)].image, L"PING.EXE")) t.ping = table.procs[static_cast<size_t>(kid)].key;
        }
        return t.ping.pid != 0;
    };
    const auto alive = [](const Key& k) {
        const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, k.pid);
        if (h == nullptr) return false;
        const bool yes = created_of(h) == k.created && WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
        CloseHandle(h);
        return yes;
    };
    const auto held = [&](const Key& k) {
        Table table;
        return take(table, scratch) && held_suspended(scratch, k);
    };
    const auto end = [](Tree& t) {  // whatever is left of a test tree, ended by hand: exactly those two processes
        for (const Key& k : {t.ping, t.root}) {
            const HANDLE h = k.pid != 0 ? OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, k.pid) : nullptr;
            if (h == nullptr) continue;
            if (created_of(h) == k.created) TerminateProcess(h, 0);
            CloseHandle(h);
        }
        if (t.pi.hProcess != nullptr) CloseHandle(t.pi.hProcess);
        t.pi.hProcess = nullptr;
    };
    Tree a, b, cc;
    if (!start(a) || !start(b) || !start(cc)) {
        check(c, false, "blow: three test trees start");
        end(a);
        end(b);
        end(cc);
        return;
    }
    Freezer ledger;
    int writes = 0;
    bool listed_first = false;
    BlowOptions opt;
    opt.extent = BlowExtent::Scoped;
    opt.max_targets = 8;
    opt.by = "the selftest";
    opt.persist = [&] {
        // The first call comes with the records in place and the tree still running.
        if (writes++ == 0) listed_first = ledger.size() >= 2 && !held(a.root) && !held(a.ping);
        return true;
    };
    BlowRules ra, rb;
    ra.scope = {a.root};
    rb.scope = {b.root};
    const BlowReport fired = blow_fire(ra, opt, ledger);
    DWORD code = 0;
    const bool root_ended =
        WaitForSingleObject(a.pi.hProcess, 3000) == WAIT_OBJECT_0 && GetExitCodeProcess(a.pi.hProcess, &code) && code == kBlowExitCode;
    check(c, fired.fired && fired.refused.empty() && root_ended && !alive(a.ping) && fired.ended >= 2 && fired.could_not == 0 &&
                 fired.survivors.empty(),
          "blow: fired inside a scope, it ends every process of that tree");
    check(c, listed_first && fired.suspended_first >= 2 && writes >= 2 && ledger.size() == 0,
          "blow: what it ends is in the ledger and the journal before it is suspended, and the ledger is empty afterwards");
    check(c, alive(b.root) && alive(b.ping) && !held(b.root) && !held(b.ping), "blow: a tree outside the scope is neither ended nor suspended");

    // The three interlocks, each alone. The first is tried with an exemption list that keeps
    // everything, so that this selftest could end nothing even if all three failed at once.
    BlowRules nothing;
    nothing.keep = {L"*"};
    BlowOptions whole = opt, tight = opt;
    whole.extent = BlowExtent::Session;
    tight.max_targets = 1;
    const BlowReport no_scope = blow_fire(nothing, opt, ledger), both = blow_fire(rb, whole, ledger), over = blow_fire(rb, tight, ledger);
    check(c, !no_scope.fired && !no_scope.refused.empty() && !both.fired && !both.refused.empty() && !over.fired && !over.refused.empty() &&
                 over.targets == 0 && alive(b.root) && alive(b.ping) && !held(b.root) && ledger.size() == 0,
          "blow: an empty scope, a scope given with the whole session, and a plan above its limit each end nothing");

    // A target that cannot be ended (the selftest's stand-in for one: no_end) must come back out of
    // its suspension exactly once. The root is given a suspension of the selftest's own first, as a
    // debugger or the user might hold one: after the blow that one, and only that one, is left.
    BlowOptions spare = opt;
    spare.no_end = true;
    nt::suspend_process(b.pi.hProcess);
    const BlowReport spared = blow_fire(rb, spare, ledger);
    const bool once_only = held(b.root) && !held(b.ping);
    nt::resume_process(b.pi.hProcess);
    check(c, spared.fired && spared.suspended_first >= 2 && spared.ended == 0 && spared.could_not >= 2 && once_only && !held(b.root) &&
                 alive(b.root) && alive(b.ping) && ledger.size() == 0 && spared.survivors.size() >= 2,
          "blow: what it suspended and could not end is resumed through the same handle, exactly once, and nothing stays in the ledger");

    // A tree that another pause of headroom's holds (the memory ladder's, or `headroom pause`): the
    // blow does not suspend it a second time; what it cannot end stays with that pause, and it
    // says so; what it ends leaves that pause's records.
    BlowRules rcs;
    rcs.scope = {cc.root};
    const std::vector<DWORD> cc_pids{cc.root.pid, cc.ping.pid};
    ledger.freeze(cc.root, [&] { return cc_pids; }, [] { return true; });
    const BlowReport paused = blow_fire(rcs, spare, ledger);
    bool said = !paused.survivors.empty();
    for (const std::wstring& s : paused.survivors) said = said && s.find(L"still paused") != std::wstring::npos;
    check(c, ledger.count(cc.root) == 2 && paused.suspended_first == 0 && paused.could_not >= 2 && said && held(cc.root) && held(cc.ping),
          "blow: a tree another pause holds is not suspended again; what the blow cannot end stays paused, and it says so");
    const BlowReport through = blow_fire(rcs, opt, ledger);
    check(c, through.fired && through.suspended_first == 0 && through.ended >= 2 && WaitForSingleObject(cc.pi.hProcess, 3000) == WAIT_OBJECT_0 &&
                 !alive(cc.ping) && ledger.size() == 0,
          "blow: and when it does end such a tree, the other pause's records go with it");

    BlowOptions bare = opt;
    bare.persist = [] { return false; };
    const BlowReport plain = blow_fire(rb, bare, ledger);
    check(c, plain.fired && plain.suspended_first == 0 && plain.ended >= 2 && WaitForSingleObject(b.pi.hProcess, 3000) == WAIT_OBJECT_0 &&
                 !alive(b.ping) && ledger.size() == 0,
          "blow: with the journal unwritable it suspends nothing and still ends the tree (D50)");
    end(a);
    end(b);
    end(cc);
}

}  // namespace headroom
