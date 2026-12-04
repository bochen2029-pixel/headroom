// headroom · daemon.cpp — `headroom daemon` and `guard`, and the verbs that talk to the daemon:
// `status`, `level`, `toggle`, `pause`, `resume`, `tag`.
//
// The daemon is the bucket. Each tree `headroom run` starts gets its own job (spec §6.1, D7) under
// the fence of the current knob level (§7); a new member above the tree's priorities is lowered,
// never raised (D23); a tree that owns the foreground or an audio session has its limits lifted
// for that time and the grace after (§6.6); while the user is away (locked, D26, or idle with no
// audio) the fence drops to level 0 (§7). With --act (or `act = true` in the config, D42) it also
// demotes, per process, every tree the classifier calls heavy by rule, tag or behavior (§5, §6.5).
//
// Safety, per spec §13 and the decisions since:
//   - The journal names every tree before it exists, every process before it is demoted, and
//     every process before it is suspended (§13.4, D19, D20); it is replaced atomically.
//   - The guard is a second process. The daemon duplicates every tree job's handle into it, so a
//     crash cannot leave a job unreachable (F14). If the daemon dies, the guard resumes everything
//     suspended, lifts every fence and restores every original that still holds what headroom set
//     (invariant 2, D19, D22).
//   - A clean exit (Ctrl+C, --seconds) does the same itself (invariant 3), and so does turning the
//     governor off (§6.7): `headroom toggle`, `pause`, the hotkey, `enabled = false`.
//   - Pipe requests are untrusted (invariant 5): a run request is honoured only for a direct child
//     of the caller, the caller running as this user in this session, and only to lower. A process
//     inside the bucket may read the status and may not turn the knob, the governor or a tag (D45).
//   - It never creates a process for a client and never elevates anything (invariant 5); the
//     processes it starts are its own guard and its own probe.
//   - It raises itself to High priority as §13.1 says, unless --no-raise (for tests on a machine
//     other sessions are using).
//   - A guard that exits while the daemon runs is replaced, and the new one is handed every tree
//     job (D37); one that keeps dying is retried less often each time.
//   - The config (config.h) is read at start and again when its file changes; a file that cannot
//     be used is refused as a whole and the settings in force stay.
//   - Every action and every refusal goes to the log, with its reason (invariant 8; log.h).
#include "daemon.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "act.h"
#include "audio.h"
#include "blow.h"
#include "classify.h"
#include "config.h"
#include "diskwatch.h"
#include "flatjson.h"
#include "focus.h"
#include "freeze.h"
#include "identity.h"
#include "log.h"
#include "pipe.h"
#include "ram.h"
#include "sense.h"
#include "snapshot.h"
#include "state.h"
#include "topology.h"
#include "trees.h"
#include "ui.h"
#include "util.h"

namespace headroom {

namespace {

std::atomic<bool> g_stop{false};
HANDLE g_restored = nullptr;  // set once a stopping daemon has restored everything and said so

// Ctrl+C and Ctrl+Break ask the main loop to stop. Closing the console ends the process as soon as
// this handler returns, so for that one the handler waits (up to 4 s of the 5 Windows allows) for
// the restore to finish; if it does not, the guard restores instead.
BOOL WINAPI on_ctrl(DWORD e) {
    if (e != CTRL_C_EVENT && e != CTRL_BREAK_EVENT && e != CTRL_CLOSE_EVENT) return FALSE;
    g_stop.store(true);
    if (e == CTRL_CLOSE_EVENT && g_restored != nullptr) WaitForSingleObject(g_restored, 4000);
    return TRUE;
}

uint64_t created_of(HANDLE h) {
    FILETIME c{}, e{}, k{}, u{};
    return GetProcessTimes(h, &c, &e, &k, &u) ? ft64(c) : 0;
}

std::string hexmask(uint64_t m) {
    char b[24];
    std::snprintf(b, sizeof(b), "0x%llX", static_cast<unsigned long long>(m));
    return b;
}

std::wstring env_text(const wchar_t* name) {
    wchar_t buf[1024];
    const DWORD n = GetEnvironmentVariableW(name, buf, 1024);
    return n > 0 && n < 1024 ? std::wstring(buf, n) : std::wstring();
}

double gib_of(uint64_t bytes) { return static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0); }

// "Idle", for the trim (spec 9, level 2): under a twentieth of a core since the last snapshot. A
// stricter line called a shell that only waits on its child busy on one tick in three.
constexpr double kIdleCores = 0.05;

// "Writing", for the disk watch (spec 11.1): a megabyte a second or more since the last snapshot.
// Which volume the bytes went to is not known (the counters are per process), so at a critical
// volume every bucket tree that is writing is paused. A tree that writes less than this would take
// over an hour to fill the 5 GiB between the critical line and a full disk.
constexpr double kWriterBytesPerSecond = 1024.0 * 1024.0;

std::wstring self_path() {
    std::vector<wchar_t> b(32768);
    const DWORD n = GetModuleFileNameW(nullptr, b.data(), static_cast<DWORD>(b.size()));
    return std::wstring(b.data(), n);
}

// The guard (D19): a second headroom process, with no window and no inherited handle, that holds
// its own handle to every tree job and restores them all if the daemon dies.
bool start_guard(const Journal& j, PROCESS_INFORMATION& out, DWORD& error) {
    const std::wstring self = self_path();
    std::wstring cmd = L"\"" + self + L"\" guard --daemon " + std::to_wstring(j.daemon_pid) + L" --created " +
                       std::to_wstring(j.daemon_created);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    out = PROCESS_INFORMATION{};
    if (!CreateProcessW(self.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &out)) {
        error = GetLastError();
        out = PROCESS_INFORMATION{};
        return false;
    }
    CloseHandle(out.hThread);
    out.hThread = nullptr;
    error = 0;
    return true;
}

// One daemon per pipe name: a test daemon on a test pipe does not block the real one.
std::wstring mutex_name() {
    const std::wstring p = pipe_name();
    const size_t slash = p.find_last_of(L'\\');
    return L"Local\\headroom-daemon-" + (slash == std::wstring::npos ? p : p.substr(slash + 1));
}

// And one daemon per state folder, whatever its pipe: two must never share a journal. The second
// would take the first one's journal for a crashed daemon's and undo its work under it (the review
// of the suspend and config code, finding 3).
std::wstring state_mutex_name() {
    std::wstring dir = state_dir();
    wchar_t full[1024];
    const DWORD n = GetFullPathNameW(dir.c_str(), 1024, full, nullptr);
    if (n > 0 && n < 1024) dir.assign(full, n);
    while (dir.size() > 3 && dir.back() == L'\\') dir.pop_back();
    uint64_t h = 1469598103934665603ull;
    for (const wchar_t ch : folded(dir)) h = (h ^ static_cast<uint64_t>(ch)) * 1099511628211ull;
    wchar_t hex[24];
    swprintf_s(hex, L"%016llX", static_cast<unsigned long long>(h));
    return std::wstring(L"Local\\headroom-state-") + hex;
}

// A test's knob, in milliseconds (at most 10 s), read only by a daemon that is not on the default
// pipe: the one a user runs never looks at it.
DWORD test_ms(const wchar_t* name) {
    if (on_default_pipe()) return 0;
    wchar_t b[16];
    const DWORD n = GetEnvironmentVariableW(name, b, 16);
    return n > 0 && n < 16 ? std::min<DWORD>(wcstoul(b, nullptr, 10), 10000) : 0;
}

// The journal, read with a little patience: a read can meet the instant a write replaces the file.
bool read_journal(Journal& j) {
    bool have = journal_read(j);
    for (int tries = 0; !have && tries < 10 && journal_exists(); ++tries) {
        Sleep(20);
        have = journal_read(j);
    }
    return have;
}

struct Options {
    double seconds = 0;  // 0: until Ctrl+C
    int level = -1;      // -1: the last run's, else the config's
    int tick_ms = -1;    // -1: the config's
    bool away = true;
    bool raise = true;
    bool guard = true;
    bool act = false;               // stage 1b: also demote what the classifier calls heavy; the config can say so too
    std::vector<DWORD> act_under;   // tests: act only on processes descended from these
    double busy_min = -1;           // tests: the behavior rule's machine-busy threshold (default §5.4's 0.70)
    int ui = -1;                    // the tray, flyout and hotkeys: 1 on, 0 off, -1 on for the default pipe only
};

const char* kUsage =
    "usage: headroom daemon [--seconds N] [--level L] [--no-away] [--no-raise] [--no-guard] [--tick-ms T]\n"
    "                       [--act [--act-only-under PID[,PID...]] [--behavior-busy-min F]] [--ui | --no-ui]\n"
    "  The bucket for trees `headroom run` starts: one job per tree under the fence, away mode, the\n"
    "  journal and the guard. --no-raise keeps it at Normal priority instead of High; --no-away keeps\n"
    "  the fence while the session is locked or idle (both for tests).\n"
    "  --act also demotes, per process, every tree the classifier calls heavy by rule, tag or\n"
    "  behavior (harness tool trees, D40; heavy background work, D41), lowered only, restored on\n"
    "  release and on exit. Off unless given here or as `act = true` in the config: it acts on\n"
    "  processes headroom did not start. --act-only-under limits it to the trees under the given\n"
    "  processes, for tests on a stand-in, whether acting comes from --act or from the config.\n"
    "  The tray icon, the flyout and the hotkeys belong to the daemon on the default pipe; a daemon on\n"
    "  another pipe (HEADROOM_PIPE, as tests use) has none unless --ui. --no-ui turns them off.\n"
    "  Settings come from the config file: `headroom config`.\n"
    "       headroom daemon --stop     ask the running daemon to exit; it restores everything first\n";

bool parse(int argc, char** argv, Options& o) {
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        const bool has = i + 1 < argc;
        if (a == "--seconds" && has)
            o.seconds = std::atof(argv[++i]);
        else if (a == "--level" && has)
            o.level = std::atoi(argv[++i]);
        else if (a == "--tick-ms" && has) {
            o.tick_ms = std::atoi(argv[++i]);
            if (o.tick_ms < 100 || o.tick_ms > 5000) return false;
        } else if (a == "--no-away")
            o.away = false;
        else if (a == "--no-raise")
            o.raise = false;
        else if (a == "--no-guard")
            o.guard = false;
        else if (a == "--ui")
            o.ui = 1;
        else if (a == "--no-ui")
            o.ui = 0;
        else if (a == "--act")
            o.act = true;
        else if (a == "--act-only-under" && has) {
            for (const char* s = argv[++i]; *s;) {
                char* end = nullptr;
                const unsigned long pid = std::strtoul(s, &end, 10);
                if (end == s || pid == 0) return false;
                o.act_under.push_back(static_cast<DWORD>(pid));
                s = *end == ',' ? end + 1 : end;
            }
        } else if (a == "--behavior-busy-min" && has)
            o.busy_min = std::atof(argv[++i]);
        else
            return false;
    }
    // --behavior-busy-min only means something with --act. A scope is taken alone: it narrows what
    // acting may touch when `act = true` in the config turns acting on (tests/ladder.ps1 turns it
    // off again that way).
    if (!o.act && o.busy_min >= 0) return false;
    return o.seconds >= 0 && o.busy_min <= 1.0;
}

// What the journal's suspend ledger lists is resumed first, by whoever finds it: the guard when the
// daemon has died, the next daemon when both have (invariant 2).
// A process that is there and will not resume is tried a few more times. What is still suspended
// after that is returned, so that its record stays in the journal for whoever comes next: a
// suspended process is never forgotten (the review of the suspend and config code, finding 7).
std::vector<FrozenRecord> thaw_listed(const Journal& j, const char* why, int& resumed) {
    std::vector<FrozenRecord> left = j.frozen;
    resumed = 0;
    for (int round = 0; round < 4 && !left.empty(); ++round) {
        if (round != 0) Sleep(50);
        std::vector<FrozenRecord> again;
        for (const FrozenRecord& z : left) {
            const Thaw t = thaw_one(z);
            if (t == Thaw::Failed) {
                again.push_back(z);
                continue;
            }
            if (t == Thaw::Resumed) ++resumed;
            log_event("thaw", Line().u("pid", z.proc.pid).u("group", z.group.pid).b("resumed", t == Thaw::Resumed).s("why", why));
        }
        left.swap(again);
    }
    for (const FrozenRecord& z : left)
        log_event("resume_failed", Line().u("pid", z.proc.pid).u("group", z.group.pid).s("why",
                  "the process is there, suspended, and could not be resumed; its record stays in the journal"));
    return left;
}

// A journal left by a daemon that did not exit cleanly: everything it suspended is resumed, every
// tree job still reachable is restored and released, every process it demoted is put back. A job
// that nobody held any more cannot be reached (F14) and is reported. Returns what is still
// suspended and would not resume, for this daemon's own ledger.
std::vector<FrozenRecord> recover(uint64_t full) {
    Journal j;
    if (!read_journal(j)) {
        if (journal_exists())
            log_event("journal_unreadable", Line().s("why", "there is a journal and it cannot be read: nothing can be recovered from it"));
        return {};
    }
    if (j.clean) return {};
    // The dead daemon's guard may be at this very work: it wakes when its daemon dies and takes a
    // tenth of a second or two. Two restorers would resume everything twice (D20), and the guard's
    // last journal write would land on top of this daemon's first. So a living guard is waited
    // for, and the journal read again; it is usually clean by then (finding 3 of the review).
    if (j.guard_pid != 0 && j.guard_created != 0) {
        if (const HANDLE guard = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, j.guard_pid)) {
            const bool is_guard = created_of(guard) == j.guard_created;
            const bool finished = is_guard && WaitForSingleObject(guard, 5000) == WAIT_OBJECT_0;
            CloseHandle(guard);
            if (is_guard) {
                log_event("recover_wait", Line().u("guard", j.guard_pid).b("guard_finished", finished).s("why",
                          "the last daemon's guard was still at work; it restores first, and this daemon reads what it left"));
                if (!read_journal(j) || j.clean) return {};
            }
        }
    }
    int resumed = 0;
    const std::vector<FrozenRecord> stuck =
        thaw_listed(j, "the last daemon did not exit cleanly; the next one resumed the process (invariant 2)", resumed);
    int restored = 0, unreachable = 0;
    for (const TreeRecord& t : j.trees) {
        const HANDLE job = OpenJobObjectW(JOB_OBJECT_QUERY | JOB_OBJECT_SET_ATTRIBUTES, FALSE, t.job.c_str());
        if (job == nullptr) {
            ++unreachable;
            log_event("unreachable", Line().u("root", t.root.pid).s("job", utf8(t.job)).s("why",
                      "the last daemon did not exit cleanly and no process holds this job any more (F14)"));
            continue;
        }
        const int n = restore_job(job, t, full);
        CloseHandle(job);
        ++restored;
        log_event("restore", Line().u("root", t.root.pid).s("job", utf8(t.job)).i("members_restored", n).s("why",
                  "the last daemon did not exit cleanly; the next one restored it"));
    }
    // Processes it demoted without starting them (stage 1b): compare, then put back.
    int procs_back = 0;
    for (const ProcRecord& p : j.procs) {
        const bool back = restore_process(p);
        if (back) ++procs_back;
        log_event("restore", Line().u("pid", p.key.pid).b("restored", back).s("why",
                  "the last daemon did not exit cleanly; the next one put the process back"));
    }
    std::fprintf(stderr, "headroom daemon: the last run did not end cleanly; resumed %d of %zu suspended process(es), restored %d "
                 "tree(s), %d unreachable, %d of %zu demoted process(es)\n", resumed, j.frozen.size(), restored, unreachable,
                 procs_back, j.procs.size());
    log_event("recover", Line().u("last_daemon", j.daemon_pid).i("restored", restored).i("unreachable", unreachable)
                             .u("processes", j.procs.size()).u("suspended", j.frozen.size()).i("resumed", resumed)
                             .s("why", "the journal says the last daemon did not exit cleanly"));
    j.clean = stuck.empty();
    j.trees.clear();
    j.procs.clear();
    j.frozen = stuck;
    j.note = "recovered by the next daemon";
    journal_write(j);
    return stuck;
}

// What validate_run saw, for the log whichever way it decides.
struct RunCheck {
    std::wstring image;
    bool waiting_suspended = false;  // the scheduler's view: every thread waits for the reason Suspended
    bool held = false;               // every thread held by a suspend count (the exact test)
    uint64_t age = 0;                // since creation, 100 ns units
};

// A run request is honoured only for a process the wrapper has just created and not yet resumed:
// a direct child of the caller, both this user in this session, every thread still suspended,
// seconds old, and not headroom itself (§5.0). The smoke test found the first version, which
// checked only the parent, adopting the daemon itself when the daemon's own parent asked. The
// handshake test found the second refusing 7 to 10 handshakes in 40 as "running, or not new": the
// age came from GetSystemTimeAsFileTime, which can read earlier than a fresh creation time, and
// the unsigned subtraction wrapped (F27). Each check now gives its own reason, and the log keeps
// the root's age and both views of "suspended".
bool validate_run(DWORD client, const Key& root, DWORD guard_pid, std::string& err, RunCheck& rc) {
    if (root.pid == GetCurrentProcessId() || (guard_pid != 0 && root.pid == guard_pid)) {
        err = "headroom's own processes are never touched";
        return false;
    }
    std::vector<uint8_t> scratch;
    Table t;
    if (!take(t, scratch)) {
        err = "the process table could not be read";
        return false;
    }
    const int i = t.find(root);
    if (i < 0) {
        err = "no such process";
        return false;
    }
    const Proc& p = t.procs[static_cast<size_t>(i)];
    rc.image = p.image;
    rc.waiting_suspended = p.suspended;
    if (p.parent < 0 || t.procs[static_cast<size_t>(p.parent)].key.pid != client) {
        err = "the process is not the caller's child";
        return false;
    }
    if (iequals(p.image, L"headroom.exe")) {
        err = "headroom's own processes are never touched";
        return false;
    }
    // A creation time is precise; GetSystemTimeAsFileTime moves only on clock ticks and can read
    // earlier than a process created a moment ago. The precise clock, and never an unsigned
    // subtraction that can wrap.
    const uint64_t stamp = precise_now();
    rc.age = stamp > p.key.created ? stamp - p.key.created : 0;
    rc.held = held_suspended(scratch, root);
    if (!rc.held) {
        err = "the process is running: not one the wrapper has just started";
        return false;
    }
    if (rc.age > 30ull * 10000000ull) {
        err = "the process is " + std::to_string(rc.age / 10000) + " ms old: not one the wrapper has just started";
        return false;
    }
    const Proc& caller = t.procs[static_cast<size_t>(p.parent)];
    Identities ids;
    const Identity& who = ids.get(caller);
    DWORD own_session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &own_session);
    if (!who.opened || !who.same_user || caller.session != own_session || p.session != own_session) {
        err = "the caller is not this user in this session";
        return false;
    }
    return true;
}

// A handle value from the journal is used only if it is a job handle in this process. It cannot
// name a different tree's job: the guard never closes the daemon's handles, so a listed value is
// never reused, and the daemon closes each only after taking its tree out of the journal.
bool is_job_handle(HANDLE h) {
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION a{};
    return h != nullptr && QueryInformationJobObject(h, JobObjectBasicAccountingInformation, &a, sizeof(a), nullptr) != FALSE;
}

bool all_digits(const std::string& s) { return !s.empty() && s.find_first_not_of("0123456789") == std::string::npos; }

std::string tag_target_text(const Tag& t) {
    return t.target == Tag::Target::Process ? std::to_string(t.key.pid) : utf8(t.pattern);
}

// What follows a fired whole-session blow: WSL shut down and the restart list opened, through the
// desktop shell. Run after the daemon's lock is released, on a thread of its own with its own COM,
// never on the UI thread under the lock: a hung Explorer would hold the pipe, the main loop,
// --stop and Ctrl+C, and COM's modal wait could re-enter a hook that takes the lock again
// (the review of the blow's wiring, 5).
struct AfterBlow {
    bool wsl = false;
    std::vector<std::wstring> restart;
    bool empty() const { return !wsl && restart.empty(); }
};

// What the thread after a blow says of itself: which step is under way (1-based), and when all are
// over. The daemon's exit waits for it a bounded time and logs what it cut (the review of the wiring's fixes,
// D4). Shared with the thread, so that one cut loose at the exit holds nothing of the daemon's, which
// is gone by then (the final review of the blow, A7).
struct AfterState {
    std::atomic<int> step{0};
    std::atomic<bool> done{true};
};

void run_after_blow(const AfterBlow& after, std::atomic<int>& step, std::atomic<bool>& done) {
    const int steps = (after.wsl ? 1 : 0) + static_cast<int>(after.restart.size());
    log_event("blow_after", Line().i("steps", steps).b("wsl", after.wsl).u("restart", after.restart.size()).s("why",
              "what follows the emergency blow, after the daemon's lock, on a thread of its own"));
    int at = 0;
    if (after.wsl) {
        step.store(++at);
        const bool asked = shell_open(L"wsl.exe", L"--shutdown", true);
        log_event("blow_wsl", Line().i("step", at).b("asked", asked).s("why", "the emergency blow shuts WSL down too ([blow] wsl = true)"));
    }
    for (const std::wstring& again : after.restart) {
        step.store(++at);
        const bool opened = shell_open(again, L"", false);
        log_event("blow_restart", Line().i("step", at).s("program", utf8(again)).b("opened", opened).s("why",
                  "[blow] restart: started again after the blow"));
    }
    done.store(true);
}

// ------------------------------------------------------------------ the daemon

class Daemon {
public:
    Daemon(const Options& o, std::vector<Key> scope)
        : o_(o), scope_(std::move(scope)), port_(CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1)), trees_(port_),
          classifier_(default_config()), sensing_(3.0, 1.0) {}
    int run();

private:
    bool acting() const { return o_.act || cfg_.act; }
    int max_level() const { return std::min(cfg_.max_level, topo_.max_level()); }
    uint64_t mask_at(int lv) const { return bucket_mask(topo_, lv, cfg_.reserve_last); }

    // Everything below this line runs with mu_ held, unless it says otherwise.
    // Writes the journal from what is in force. False when it could not be written: whatever
    // would restrict a process next must then not happen (invariant 2). A write that follows a
    // release is best effort: a stale record names something already put back, which is harmless.
    bool save() {
        j_.level = level_;
        j_.enabled = enabled_;
        j_.trees = trees_.records();
        j_.procs = actuator_.records();
        j_.frozen = freezer_.records();
        return wrote(journal_write(j_));
    }
    // A journal that stops being writable is said once, and once more when it works again.
    bool wrote(bool ok) {
        if (ok == journal_ok_) return ok;
        journal_ok_ = ok;
        const char* what = ok ? "the journal can be written again"
                              : "the journal cannot be written: until it can, nothing more is suspended, demoted or adopted (invariant 2)";
        log_event(ok ? "journal_ok" : "journal_failed", Line().s("state", utf8(state_dir())).s("why", what));
        std::fprintf(stderr, "headroom daemon: %s\n", what);
        changed(true);
        return ok;
    }
    void apply_fence() {
        fence_ = mask_at(away_ ? 0 : level_);
        trees_.set_fence(fence_);
        actuator_.set_fence(fence_);
    }
    // What the user sees has changed: the tray and the flyout hear of it. `announce` shows the flyout.
    void changed(bool announce = false) {
        if (ui_on_) ui_.update(ui_state(), announce);
    }
    UiState ui_state();
    UiConfig ui_config() const;

    void apply_settings(const Settings& s, bool first, const std::vector<std::string>& warnings);
    void set_level(int want, DWORD client, const char* how);
    void set_enabled(bool on, DWORD client, const char* how);
    bool governed(DWORD client, std::string& where);
    std::string status_json();
    std::string status_text();
    std::string tags_json() const;
    std::string op_run(const Flat& f, DWORD client);
    std::string op_pause(const Flat& f, DWORD client);
    std::string op_blow(const Flat& f, DWORD client);
    // `after`: for a fired whole-session blow, what the caller runs once it has let go of mu_.
    BlowReport fire_blow(const std::vector<Key>& scope, const std::string& by, int max_targets, AfterBlow* after = nullptr);
    void fire_by_hand(const char* how, AfterBlow& after);
    UiState::Blow blow_look();
    std::string op_resume(const Flat& f, DWORD client);
    std::string op_tag(const Flat& f, DWORD client);
    std::string handle(const std::string& req, DWORD client);  // takes mu_ itself

    // Not under mu_: they take it for the part that changes state.
    void reload_config();
    void act_tick(double now, const Focus& fc, bool lk, const std::vector<DWORD>& audio_pids);
    void watch_guard(double now);
    void start_ui();
    void resources_tick(double now, DWORD fg_pid);
    // D59: the memory ladder, at every tick of the main loop rather than with the 1 s snapshot.
    void memory_tick(double now, bool snapshot);  // `snapshot`: resources_tick ran just before, in this loop

    // Stage 2 (spec 9, 11.1), under mu_.
    // The gate (level 1): while memory is short, new heavy work waits. `gate_wait_s = 0` in the
    // config means the gate holds nothing.
    bool gate_shut() const { return enabled_ && ram_last_.gate && cfg_.ram_gate_wait_s > 0; }
    std::string gate_why() const;
    std::string op_gate(const Flat& f, DWORD client);
    // The squeeze (level 2): the bucket's memory priority one step lower while memory is short, and
    // its idle and paused processes trimmed. squeeze_sync marks, journals, then lowers (D19, D22).
    int squeeze_sync();
    void squeeze_more();
    // A tree with no job is in the bucket only while headroom acts on what the classifier calls
    // heavy, and only while the classifier calls it that. Outside that it is not headroom's to hold.
    int thaw_unlaunched(const std::function<bool(const Key&)>& which, const char* why);
    void stop_acting(const char* why);
    void trim_idle(double now, const char* why);
    // Pause and resume (level 3), through the suspend ledger like `headroom pause` (D20). A bucket
    // tree is a launched tree, or a classifier tree with processes the actuator demoted. Never one
    // that owns the foreground or audio (invariant 1), never one with a listening socket (D41).
    struct BucketTree {
        Key root;
        bool launched = false;
        std::vector<Key> members;  // a classifier tree's demoted members at the last act tick
    };
    std::vector<BucketTree> bucket_trees() const;  // those not paused
    bool may_pause(const BucketTree& t, const std::unordered_set<DWORD>& listeners, std::string& why_not) const;
    int pausable(const std::vector<BucketTree>& trees) const;
    int freeze_tree(const BucketTree& t);
    void forget_thawed();
    bool pause_newest(std::vector<BucketTree> trees, const char* event, const char* why, std::vector<Key>& paused_list);
    void ladder_resume_oldest(const char* why);
    void reset_ladders();
    std::string resources_text() const;
    std::string resources_json() const;
    std::string resources_alert() const;

    Options o_;
    std::vector<Key> scope_;
    Settings cfg_;
    uint64_t cfg_stamp_ = 0;
    std::string cfg_error_;
    Topology topo_;
    uint64_t full_ = 0;
    Journal j_;
    std::mutex mu_;
    const DWORD me_ = GetCurrentProcessId();
    int level_ = 2;
    bool enabled_ = true;
    bool away_ = false, locked_ = false;
    uint64_t fence_ = 0;
    double now_ = 0;  // the main loop's clock, for handlers
    HANDLE port_;
    Trees trees_;
    Classifier classifier_;
    Sensing sensing_;
    Actuator actuator_;
    Freezer freezer_;
    BucketSettings bucket_;
    std::vector<Tag> tags_;
    PROCESS_INFORMATION guard_{};
    int heavy_in_scope_ = 0, heavy_out_of_scope_ = 0;  // the last act tick's, for status
    double guard_since_ = 0, guard_wait_ = 0.5, guard_retry_at_ = 0;
    std::string stop_why_;  // set by whoever asks the daemon to stop
    bool journal_ok_ = true;  // the last journal write succeeded (wrote())
    bool stopping_ = false;   // the final restore has begun: handle() refuses everything but a status read
    Ui ui_;
    bool ui_on_ = false;
    std::vector<UiState::Item> ui_heavy_, ui_busy_;  // what the tray's menu offers, from the last act tick

    // Stage 2: memory and free space, read at each snapshot, and what each ladder last said.
    struct Volume {
        std::wstring root;
        VolumeNow now;
        DiskWatch watch;
        DiskActions last;
        std::vector<Key> paused;  // the trees this volume's watch paused, in the order paused
        int unread = 0;           // readings in a row that this volume did not answer
    };
    int release_volume(Volume& v, const char* why);
    std::wstring test_memory_, test_disk_;  // scripted sensors: for tests, never on the default pipe
    uint64_t test_memory_shift_ = 0;        // a test: bytes taken off the real available reading; never on the default pipe
    MemoryNow mem_, scripted_mem_;
    uint64_t snap_commit_used_ = 0, snap_commit_limit_ = 0;  // commit as the last snapshot read it (D59)
    bool have_scripted_mem_ = false;
    std::vector<VolumeNow> scripted_vols_;
    RamLadder ram_;
    RamActions ram_last_;
    std::vector<Volume> volumes_;
    bool squeezed_ = false;                                       // the squeeze is in force (level 2 and above)
    bool squeeze_unapplied_ = false;                              // marked, but the journal could not be written: not lowered yet
    std::unordered_map<Key, Trees::Usage, KeyHash> usage_prev_;   // each launched tree's job accounting at the last tick
    double usage_prev_at_ = 0;
    std::vector<Key> idle_heavy_;                                 // heavy processes that used no CPU over the last act tick
    std::vector<Key> idle_launched_;                              // launched trees idle over the last snapshot (the review of D59, 1)
    std::vector<BucketTree> pausable_seen_;                       // the last snapshot's bucket, for the count between snapshots
    int pausable_last_ = 0;                                       // how many of them could be paused, as of the last snapshot
    bool pause_pending_ = false;                                  // a pause skipped a tree with no job between snapshots
    double last_ram_pause_ = -1e18;                               // when memory_tick last paused a tree (C5: the spacing)
    // From the last act tick: each classifier tree's demoted members, and every process seen, so
    // that a pause can tell a tree's new children from processes the classifier left alone.
    std::unordered_map<Key, std::vector<Key>, KeyHash> heavy_trees_;
    std::unordered_set<Key, KeyHash> act_seen_;
    // For the disk watch: the bytes each classifier tree's demoted members had written at the last
    // act tick, and which of those trees wrote since the tick before.
    std::unordered_map<Key, uint64_t, KeyHash> heavy_written_;
    double heavy_written_at_ = 0;
    std::string blow_said_;        // what the last blow did, or why it was refused, for the flyout
    double blow_said_until_ = 0;   // shown until then (now_s)
    double blow_quiet_until_ = 0;  // a blow fired: no other until then (now_s; the review of the blow's wiring, 3)
    std::thread after_thread_;     // what follows a fired blow (the review of the wiring's fixes, D4)
    std::shared_ptr<AfterState> after_state_ = std::make_shared<AfterState>();  // shared with that thread (A7)
    int after_steps_ = 0;
    std::unordered_set<Key, KeyHash> heavy_writing_;
    std::vector<Key> ladder_paused_;                         // trees the memory ladder paused, in the order paused
    std::unordered_set<Key, KeyHash> pause_passed_over_;     // trees a pause passed over, each logged once
    DWORD fg_pid_ = 0;                                       // the foreground window's process at the last tick; 0 while locked
    // Heavy trees with no job that have the foreground window's process or an audio session under
    // their root, and until when that protects them (the grace periods of 5.1), from the act tick.
    std::unordered_map<Key, double, KeyHash> heavy_exempt_until_;
    std::wstring test_foreground_;  // a test: a file holding the PID that owns the foreground; never on the default pipe
    std::wstring test_hold_;        // a test: a file holding how many ms each reading holds the lock, as a long trim would
};

void Daemon::apply_settings(const Settings& s, bool first, const std::vector<std::string>& warnings) {
    const Settings old = cfg_;
    cfg_ = s;
    Config cc = classifier_config(cfg_);
    if (o_.busy_min >= 0) cc.system_busy_min = o_.busy_min;
    classifier_.set_config(std::move(cc));
    sensing_.set_windows(cfg_.enter_seconds, cfg_.snapshot_ms / 1000.0);
    bucket_.to = cfg_.bucket;
    if (first) return;
    if (cfg_.level != old.level)
        set_level(cfg_.level, 0, "the config file");
    else if (level_ > max_level())
        set_level(max_level(), 0, "max_level in the config file");
    if (cfg_.enabled != old.enabled) set_enabled(cfg_.enabled, 0, "the config file");
    if (cfg_.reserve_last != old.reserve_last) {
        apply_fence();
        save();
    }
    if (!acting()) {
        if (actuator_.size() != 0) {
            actuator_.restore_all("acting on other processes was turned off in the config");
            save();
        }
        stop_acting("acting on other processes was turned off in the config: the tree is no longer headroom's to hold");
    }
    // What changed, in the file's own words, for the log; and whether it changes who governs what.
    std::string what;
    const auto differs = [&](bool d, const std::string& text) {
        if (d) what += (what.empty() ? "" : ", ") + text;
    };
    const auto yn = [](bool v) { return v ? "true" : "false"; };
    differs(cfg_.enabled != old.enabled, std::string("enabled = ") + yn(cfg_.enabled));
    differs(cfg_.act != old.act, std::string("act = ") + yn(cfg_.act));
    differs(cfg_.bucket_may_control != old.bucket_may_control, std::string("bucket_may_control = ") + yn(cfg_.bucket_may_control));
    differs(cfg_.level != old.level, "level = " + std::to_string(cfg_.level));
    differs(cfg_.rules.size() != old.rules.size(), std::to_string(old.rules.size()) + " -> " + std::to_string(cfg_.rules.size()) + " rules");
    differs(cfg_.never_touch.size() + cfg_.games.size() + cfg_.protect_images.size() + cfg_.protect_paths.size() !=
                old.never_touch.size() + old.games.size() + old.protect_images.size() + old.protect_paths.size(),
            "the never-touch and protect lists");
    const bool governance = cfg_.act != old.act || cfg_.bucket_may_control != old.bucket_may_control;
    log_event("config", Line()
                            .s("changed", what)
                            .u("rules", cfg_.rules.size())
                            .b("acting", acting())
                            .u("warnings", warnings.size())
                            .s("first_warning", warnings.empty() ? std::string() : warnings[0])
                            .s("why", "the config changed and was read again"));
    // The blow's key, its button and its confirmation too: unbinding the key or turning the button
    // off takes effect now, not at the next start (the review of the blow's wiring, 4).
    if (ui_on_ && (cfg_.tray != old.tray || cfg_.flyout != old.flyout || cfg_.flyout_ms != old.flyout_ms ||
                   cfg_.hotkey_up != old.hotkey_up || cfg_.hotkey_down != old.hotkey_down || cfg_.hotkey_toggle != old.hotkey_toggle ||
                   cfg_.hotkey_blow != old.hotkey_blow || cfg_.blow_button != old.blow_button || cfg_.blow_confirm != old.blow_confirm))
        ui_.configure(ui_config());
    // A change of who governs what is shown, not only logged: the config file is writable by
    // everything the user runs, the bucket included (D45's known limit).
    changed(governance);
}

void Daemon::set_level(int want, DWORD client, const char* how) {
    const int from = level_;
    level_ = std::clamp(want, 0, max_level());
    if (!away_) apply_fence();
    save();
    if (level_ != from)
        log_event("level", Line()
                           .u("client", client)
                           .s("how", how)
                           .i("from", from)
                           .i("to", level_)
                           .s("fence", hexmask(fence_))
                           .b("away", away_)
                           .u("trees", trees_.size())
                           .s("why", away_ ? "the knob was turned; it applies once the user is back" : "the knob was turned"));
    changed(true);  // also when it stopped at an end: the flyout is the knob's position
}

// §6.7. Off: everything suspended is resumed, every demoted process put back, every tree's limits
// lifted; nothing is forgotten, so on again the limits return at the next tick.
void Daemon::set_enabled(bool on, DWORD client, const char* how) {
    if (on == enabled_) return;
    enabled_ = on;
    int resumed = 0;
    const size_t released = on ? 0 : actuator_.size();
    if (!on) {
        resumed = freezer_.thaw_all("the governor was turned off (6.7)");
        actuator_.restore_all("the governor was turned off (6.7)");
        trees_.update_exemptions(0, {}, now_, 0, 0, full_, true);
        reset_ladders();  // nothing is judged while it is off; on again, both ladders start from ok
    }
    save();
    log_event(on ? "on" : "off", Line()
                                     .u("client", client)
                                     .s("how", how)
                                     .u("trees", trees_.size())
                                     .u("processes_released", released)
                                     .i("resumed", resumed)
                                     .s("why", on ? "the governor was turned on: limits return at the next tick"
                                                  : "the governor was turned off: every limit lifted, every original restored, "
                                                    "everything suspended resumed (6.7)"));
    std::fprintf(stderr, "headroom daemon: %s\n", on ? "on" : "off; every limit lifted");
    changed(true);
}

// D45: is the caller, or anything above it, a member of a tree job or a process headroom demoted?
bool Daemon::governed(DWORD client, std::string& where) {
    std::vector<uint8_t> scratch;
    Table t;
    if (!take(t, scratch)) {
        // Fails closed: a caller that cannot be shown to be outside the bucket is treated as inside.
        where = "the process table could not be read, so the caller cannot be shown to be outside it";
        return true;
    }
    std::unordered_set<DWORD> members;
    for (const DWORD pid : trees_.member_pids()) members.insert(pid);
    int i = t.find(client);
    for (int hops = 0; i >= 0 && hops < 64; i = t.procs[static_cast<size_t>(i)].parent, ++hops) {
        const Proc& p = t.procs[static_cast<size_t>(i)];
        if (members.count(p.key.pid) != 0) {
            where = "a tree headroom started";
            return true;
        }
        if (actuator_.is_demoted(p.key)) {
            where = "a process headroom demoted, or under one";
            return true;
        }
    }
    return false;
}

std::string Daemon::status_text() {
    const size_t paused = freezer_.groups().size();
    std::string text = "daemon " + std::to_string(me_) + ": " + (enabled_ ? "on" : "OFF") + ", level " + std::to_string(level_) +
                       " of " + std::to_string(max_level()) + ", fence " + hexmask(fence_);
    if (away_) text += locked_ ? " (away: locked)" : " (away: idle)";
    text += ", " + std::to_string(trees_.size()) + " tree(s)";
    if (paused != 0) text += " (" + std::to_string(paused) + " paused)";
    if (acting())
        text += ", " + std::to_string(actuator_.size()) + " process(es) demoted" + (scope_.empty() ? "" : " (scoped)");
    else
        text += ", not acting on other processes";
    if (!tags_.empty()) text += ", " + std::to_string(tags_.size()) + " tag(s)";
    text += "; guard " + std::to_string(guard_.dwProcessId);
    text += resources_text();
    if (!cfg_error_.empty()) text += "; CONFIG REFUSED: " + cfg_error_;
    if (!journal_ok_) text += "; THE JOURNAL CANNOT BE WRITTEN: nothing more is restricted until it can";
    return text;
}

// Memory and free space as the last snapshot read them, and what each ladder says (spec 9, 11.1).
std::string Daemon::resources_text() const {
    std::string text;
    char b[320];
    if (mem_.ok) {
        const RamSettings& rs = ram_.settings();
        std::snprintf(b, sizeof(b), "; memory %s%s: %.1f GiB available against a margin of %.1f, commit %.1f of %.1f GiB",
                      ram_level_name(ram_last_.level), gate_shut() ? " (the gate is shut)" : "", gib_of(mem_.available),
                      gib_of(rs.margin), gib_of(mem_.commit_used), gib_of(mem_.commit_limit));
        text += b;
        if (!ladder_paused_.empty()) text += " (" + std::to_string(ladder_paused_.size()) + " tree(s) paused for it)";
        if (test_memory_.empty() && test_memory_shift_ != 0) {
            std::snprintf(b, sizeof(b), " (A TEST: %.1f GiB is taken off the real reading)", gib_of(test_memory_shift_));
            text += b;
        }
    }
    for (const Volume& v : volumes_) {
        std::snprintf(b, sizeof(b), "; %s %s: %.1f GiB free%s", utf8(v.root).c_str(), disk_level_name(v.last.level), gib_of(v.now.free),
                      v.last.writers_held ? " (writers paused)" : "");
        text += b;
    }
    if (!enabled_ && !text.empty()) text += " (not judged while the governor is off)";
    return text;
}

std::string Daemon::resources_json() const {
    const RamSettings& rs = ram_.settings();
    std::string j = "\"alert\":\"" + json_escape(resources_alert()) + "\",\"memory\":{\"read\":" + (mem_.ok ? "true" : "false") +
                    ",\"scripted\":" +
                    (test_memory_.empty() ? "false" : "true") + ",\"shift\":" +
                    std::to_string(test_memory_.empty() ? test_memory_shift_ : 0) + ",\"total\":" + std::to_string(mem_.total) +
                    ",\"available\":" +
                    std::to_string(mem_.available) + ",\"margin\":" + std::to_string(rs.margin) + ",\"commit_used\":" +
                    std::to_string(mem_.commit_used) + ",\"commit_limit\":" + std::to_string(mem_.commit_limit) +
                    ",\"commit_headroom\":" + std::to_string(rs.commit_headroom) + ",\"level\":" +
                    std::to_string(static_cast<int>(ram_last_.level)) + ",\"level_name\":\"" + ram_level_name(ram_last_.level) +
                    "\",\"gate\":" + (gate_shut() ? "true" : "false") + ",\"gate_wait_s\":" + std::to_string(cfg_.ram_gate_wait_s) +
                    ",\"squeezed\":" + (squeezed_ ? "true" : "false") + ",\"paused\":[";
    for (size_t i = 0; i < ladder_paused_.size(); ++i) j += (i ? "," : "") + std::to_string(ladder_paused_[i].pid);
    j += "]},\"volumes\":[";
    bool first = true;
    for (const Volume& v : volumes_) {
        const DiskSettings& ds = v.watch.settings();
        j += std::string(first ? "" : ",") + "{\"root\":\"" + json_escape(utf8(v.root)) + "\",\"free\":" + std::to_string(v.now.free) +
             ",\"total\":" + std::to_string(v.now.total) + ",\"warn_free\":" + std::to_string(ds.warn_free) + ",\"critical_free\":" +
             std::to_string(ds.critical_free) + ",\"level\":\"" + disk_level_name(v.last.level) + "\",\"writers_held\":" +
             (v.last.writers_held ? "true" : "false") + ",\"paused\":[";
        for (size_t i = 0; i < v.paused.size(); ++i) j += (i ? "," : "") + std::to_string(v.paused[i].pid);
        j += "]}";
        first = false;
    }
    return j + "]";
}

// What the tray should flag: memory at level 3 or above, or a volume at critical. Empty: nothing.
std::string Daemon::resources_alert() const {
    std::string alert;
    char b[200];
    if (static_cast<int>(ram_last_.level) >= static_cast<int>(RamLevel::Pause)) {
        std::snprintf(b, sizeof(b), "memory short (%s): %.1f GiB available", ram_level_name(ram_last_.level), gib_of(mem_.available));
        alert = b;
    }
    for (const Volume& v : volumes_) {
        if (v.last.level != DiskLevel::Critical) continue;
        std::snprintf(b, sizeof(b), "%s%s nearly full: %.1f GiB free", alert.empty() ? "" : "; ", utf8(v.root).c_str(), gib_of(v.now.free));
        alert += b;
    }
    return alert;
}

int Daemon::squeeze_sync() {
    const int marked = trees_.mark_squeezed(MEMORY_PRIORITY_VERY_LOW) + actuator_.mark_squeezed(MEMORY_PRIORITY_VERY_LOW);
    if (marked == 0 && !squeeze_unapplied_) return 0;
    // The journal names the squeeze before any process is lowered, so a restore knows both values.
    // If it cannot be written, nothing is lowered; the marks stand, and the next tick tries again.
    squeeze_unapplied_ = !save();
    if (squeeze_unapplied_) return 0;
    int unmarked = 0;
    const int lowered = trees_.apply_squeeze() + actuator_.apply_squeeze(&unmarked);
    // A process the squeeze left alone lost its mark: the journal should not go on naming a
    // squeeze for it. Best effort: a stale mark only matters if the daemon dies before the next write.
    if (unmarked != 0) save();
    return lowered;
}

// Resumes every paused tree that has no job and that `which` picks. Only the ladders pause such
// trees. Returns how many trees it resumed.
int Daemon::thaw_unlaunched(const std::function<bool(const Key&)>& which, const char* why) {
    std::unordered_set<Key, KeyHash> launched;
    for (const TreeRecord& r : trees_.records()) launched.insert(r.root);
    int trees = 0, resumed = 0;
    for (const Key& group : freezer_.groups()) {
        if (launched.count(group) != 0 || !which(group)) continue;
        resumed += freezer_.thaw(group, why);
        ++trees;
    }
    if (trees != 0) {
        save();
        log_event("unpause", Line().u("trees", trees).i("resumed", resumed).s("kind", "demoted").s("why", why));
        changed(true);
    }
    return trees;
}

// Acting on what the classifier calls heavy has stopped. What the last act tick knew about those
// trees is dropped, so that neither ladder can reach for them (finding 2 of the review of stage 2),
// and whichever of them is paused is resumed.
void Daemon::stop_acting(const char* why) {
    heavy_trees_.clear();
    heavy_writing_.clear();
    heavy_written_.clear();
    heavy_exempt_until_.clear();
    act_seen_.clear();
    idle_heavy_.clear();
    thaw_unlaunched([](const Key&) { return true; }, why);
}

// While a squeeze lasts, whatever has entered the bucket since is lowered with the rest, and that
// is said each time it lowers anything (invariant 8).
void Daemon::squeeze_more() {
    const int lowered = squeeze_sync();
    if (lowered != 0)
        log_event("squeeze", Line().i("processes", lowered).s("level", ram_level_name(ram_last_.level)).b("more", true).s("why",
                  "memory is still short: what has entered the bucket since is lowered to very low too (9, level 2)"));
}

// The trim (spec 9, level 2), at most as often as the ladder says: the working sets of bucket
// processes that are paused, or that have been idle since the last tick. An active one would only
// fault its pages straight back. Never a tree that owns the foreground or audio (invariant 1).
void Daemon::trim_idle(double now, const char* why) {
    int n = 0, refused = 0;
    uint64_t before = 0, after = 0;
    std::unordered_set<Key, KeyHash> done;
    std::string pids;  // which processes, for the log (invariant 8): the first 64 of them
    const auto trim = [&](const Key& k) {
        if (!done.insert(k).second) return;
        const Trimmed t = trim_working_set(k);
        if (!t.ok) {
            ++refused;  // it exited, or it is not ours to trim
            return;
        }
        if (n < 64) pids += (pids.empty() ? "" : ",") + std::to_string(k.pid);
        ++n;
        before += t.before;
        after += t.after;
    };
    for (const FrozenRecord& z : freezer_.records()) trim(z.proc);
    const int paused = n;
    (void)now;
    int idle_trees = 0;
    // Idle: under kIdleCores over the last snapshot, by the job's own accounting (resources_tick).
    for (const Key& root : idle_launched_) {
        if (freezer_.is_frozen(root) || trees_.is_exempt(root)) continue;
        ++idle_trees;
        for (const Key& k : trees_.member_keys(root)) trim(k);
    }
    const int launched = n - paused;
    for (const Key& k : idle_heavy_)
        if (actuator_.is_demoted(k)) trim(k);
    log_event("trim", Line()
                          .i("processes", n)
                          .i("paused", paused)
                          .i("in_idle_launched_trees", launched)
                          .i("idle_launched_trees", idle_trees)
                          .i("idle_demoted", n - paused - launched)
                          .i("could_not", refused)
                          .s("pids", pids)
                          .u("working_set_before", before)
                          .u("working_set_after", after)
                          .s("why", why));
}

std::vector<Daemon::BucketTree> Daemon::bucket_trees() const {
    std::vector<BucketTree> out;
    for (const TreeRecord& r : trees_.records())
        if (!freezer_.is_frozen(r.root)) out.push_back(BucketTree{r.root, true, {}});
    for (const auto& [root, members] : heavy_trees_)
        if (!members.empty() && !freezer_.is_frozen(root)) out.push_back(BucketTree{root, false, members});
    return out;
}

bool Daemon::may_pause(const BucketTree& t, const std::unordered_set<DWORD>& listeners, std::string& why_not) const {
    std::vector<DWORD> pids;
    if (t.launched) {
        if (trees_.is_exempt(t.root)) {
            why_not = "it owns the foreground window or an audio session: it is protected (invariant 1)";
            return false;
        }
        pids = trees_.members_of(t.root);
    } else {
        // The same protection a launched tree has through its job (6.6), for a tree with no job:
        // one that has the foreground window's process, or one with an audio session, anywhere under
        // its root is not paused, for the same grace period (finding 4 of the review of stage 2).
        const auto exempt = heavy_exempt_until_.find(t.root);
        if (exempt != heavy_exempt_until_.end() && now_ < exempt->second) {
            why_not = "it owns the foreground window or an audio session: it is protected (invariant 1)";
            return false;
        }
        for (const Key& k : t.members) pids.push_back(k.pid);
    }
    for (const DWORD pid : pids) {
        if (pid == fg_pid_ && pid != 0) {
            why_not = "it owns the foreground window: it is protected (invariant 1)";
            return false;
        }
        if (listeners.count(pid) != 0) {
            why_not = "process " + std::to_string(pid) + " in it holds a listening socket: others wait on it, and their requests would time out (D41)";
            return false;
        }
    }
    return true;
}

// How many of the trees could be paused now. With the table of listeners unreadable, none: a
// server must never be paused (D41).
int Daemon::pausable(const std::vector<BucketTree>& trees) const {
    std::unordered_set<DWORD> listeners;
    if (trees.empty() || !tcp_listeners(listeners)) return 0;
    int n = 0;
    std::string unused;
    for (const BucketTree& t : trees)
        if (may_pause(t, listeners, unused)) ++n;
    return n;
}

// Suspends one bucket tree through the ledger: each process at most once, the journal first (D20).
int Daemon::freeze_tree(const BucketTree& t) {
    std::string unwritten;
    // If a round could not be journalled, whatever an earlier round suspended is let go again:
    // nothing stays suspended that the journal does not name (invariant 2).
    const auto settled = [&](int n) {
        if (unwritten.empty()) return n;
        freezer_.thaw(t.root, "the pause could not be journalled");
        save();
        return 0;
    };
    if (t.launched)
        return settled(freezer_.freeze(t.root, [&] { return trees_.members_of(t.root); }, [&] { return save(); }, &unwritten));
    // A tree with no job: its demoted members, and what they have started since the act tick. A
    // process the classifier saw and left alone (a console host, something protected) stays out.
    // One it has not seen yet is judged here, as far as that can be done without it (finding 8 of
    // the review of stage 2): never headroom's own, never a never-touch image, and never what
    // descends from a process that was itself left alone or is shielded, which then shields
    // everything it starts.
    std::unordered_set<DWORD> never{me_};
    if (guard_.dwProcessId != 0) never.insert(guard_.dwProcessId);
    if (fg_pid_ != 0) never.insert(fg_pid_);
    for (const DWORD pid : trees_.member_pids()) never.insert(pid);  // a launched tree is paused as itself
    const Config judge = classifier_config(cfg_);
    const auto shielded = [&](const Proc& p) {
        if (iequals(p.image, L"headroom.exe") || iequals(p.image, L"headroomw.exe")) return true;
        for (const std::wstring& g : judge.never_touch)
            if (glob(g, p.image)) return true;
        for (const Tag& tag : tags_)
            if (!tag.heavy && tag.target == Tag::Target::Image && glob(tag.pattern, p.image)) return true;
        return false;
    };
    const auto members = [&] {
        std::vector<DWORD> out;
        std::vector<uint8_t> scratch;
        Table table;
        if (!take(table, scratch)) return out;
        const std::vector<char> in_tree = pause_set(table, t.members, act_seen_, shielded);
        for (size_t i = 0; i < table.procs.size(); ++i)
            if (in_tree[i] && never.count(table.procs[i].key.pid) == 0) out.push_back(table.procs[i].key.pid);
        return out;
    };
    // D41 over everything that would be suspended, not only over the members the act tick stored:
    // a process that joined since may listen.
    std::unordered_set<DWORD> listeners;
    if (!tcp_listeners(listeners)) return 0;
    for (const DWORD pid : members()) {
        if (listeners.count(pid) == 0) continue;
        if (pause_passed_over_.insert(t.root).second)
            log_event("pause_skipped", Line().u("root", t.root.pid).s("kind", "demoted").u("pid", pid).s("why",
                      "a process that joined the tree since the last look holds a listening socket: others wait on it (D41)"));
        return 0;
    }
    return settled(freezer_.freeze(t.root, members, [&] { return save(); }, &unwritten));
}

// What the ladders paused and something else has resumed since (the user, `headroom resume`, a
// tree's end) is no longer theirs to resume; a group whose processes have all exited is dropped.
void Daemon::forget_thawed() {
    bool dropped = false;
    for (const Key& group : freezer_.groups()) {
        bool alive = false;
        for (const FrozenRecord& z : freezer_.records()) {
            if (!(z.group == group) || alive) continue;
            if (const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, z.proc.pid)) {
                alive = created_of(h) == z.proc.created;
                CloseHandle(h);
            }
        }
        if (alive) continue;
        freezer_.thaw(group, "every process of the paused tree has exited");
        dropped = true;
    }
    if (dropped) save();
    const auto gone = [&](const Key& k) { return !freezer_.is_frozen(k); };
    ladder_paused_.erase(std::remove_if(ladder_paused_.begin(), ladder_paused_.end(), gone), ladder_paused_.end());
    for (Volume& v : volumes_) v.paused.erase(std::remove_if(v.paused.begin(), v.paused.end(), gone), v.paused.end());
}

// Pauses the newest of the trees that may be paused, then trims it (spec 9, level 3). A tree
// passed over is logged once, with the reason. False when nothing was paused.
bool Daemon::pause_newest(std::vector<BucketTree> trees, const char* event, const char* why, std::vector<Key>& paused_list) {
    std::unordered_set<DWORD> listeners;
    if (!journal_ok_) return false;  // nothing more is suspended while the journal cannot be written (invariant 2)
    if (!tcp_listeners(listeners)) {
        log_event("pause_skipped", Line().s("for", event).s("why",
                  "the table of listening sockets could not be read, so nothing is paused: a server must never be (D41)"));
        return false;
    }
    std::sort(trees.begin(), trees.end(), [](const BucketTree& a, const BucketTree& b) { return a.root.created > b.root.created; });
    for (const BucketTree& t : trees) {
        std::string why_not;
        if (!may_pause(t, listeners, why_not)) {
            if (pause_passed_over_.insert(t.root).second)
                log_event("pause_skipped", Line().s("for", event).u("root", t.root.pid).s("kind", t.launched ? "launched" : "demoted").s("why", why_not));
            continue;
        }
        const int n = freeze_tree(t);
        if (n == 0) continue;  // it ended meanwhile: the next newest
        paused_list.push_back(t.root);
        save();
        int trimmed = 0, listed = 0;
        uint64_t before = 0, after = 0;
        std::string pids;  // which processes were suspended, for the log (invariant 8): the first 64
        for (const FrozenRecord& z : freezer_.records()) {
            if (!(z.group == t.root)) continue;
            if (listed++ < 64) pids += (pids.empty() ? "" : ",") + std::to_string(z.proc.pid);
            const Trimmed r = trim_working_set(z.proc);
            if (!r.ok) continue;
            ++trimmed;
            before += r.before;
            after += r.after;
        }
        log_event(event, Line()
                             .u("root", t.root.pid)
                             .s("kind", t.launched ? "launched" : "demoted")
                             .i("suspended", n)
                             .s("pids", pids)
                             .i("trimmed", trimmed)
                             .u("working_set_before", before)
                             .u("working_set_after", after)
                             .s("why", why));
        std::fprintf(stderr, "headroom daemon: paused tree %lu (%d process(es)): %s\n", t.root.pid, n, why);
        return true;
    }
    return false;
}

void Daemon::ladder_resume_oldest(const char* why) {
    if (ladder_paused_.empty()) return;
    const auto oldest = std::min_element(ladder_paused_.begin(), ladder_paused_.end(),
                                         [](const Key& a, const Key& b) { return a.created < b.created; });
    const Key root = *oldest;
    const int n = freezer_.thaw(root, why);
    // One that is there and could not be resumed stays in the ledger (freeze.h): the tree then
    // stays on this list too, and the next resume tries it again.
    if (!freezer_.is_frozen(root)) ladder_paused_.erase(oldest);
    save();
    log_event("ram_resume", Line().u("root", root.pid).i("resumed", n).s("why", why));
    std::fprintf(stderr, "headroom daemon: resumed tree %lu (%d process(es)): %s\n", root.pid, n, why);
}

void Daemon::reset_ladders() {
    heavy_trees_.clear();  // what the last act tick knew does not outlive the governor being off
    heavy_writing_.clear();
    heavy_written_.clear();
    act_seen_.clear();
    idle_heavy_.clear();
    ladder_paused_.clear();  // whatever was paused has been resumed with everything else (6.7)
    pause_passed_over_.clear();
    for (Volume& v : volumes_) v.paused.clear();
    if (squeezed_) {  // the processes already have their originals back; the marks go too
        trees_.lift_squeeze();
        actuator_.lift_squeeze();
        squeezed_ = false;
    }
    ram_ = RamLadder(ram_.settings());
    ram_last_ = RamActions{};
    for (Volume& v : volumes_) {
        v.watch = DiskWatch(v.watch.settings());
        v.last = DiskActions{};
    }
}

std::string Daemon::status_json() {
    std::string paused = "[";
    for (const Key& g : freezer_.groups()) paused += (paused.size() > 1 ? "," : "") + std::to_string(g.pid);
    paused += "]";
    return "{\"ok\":true,\"daemon\":" + std::to_string(me_) + ",\"enabled\":" + (enabled_ ? "true" : "false") +
           ",\"level\":" + std::to_string(level_) + ",\"max_level\":" + std::to_string(max_level()) +
           ",\"away\":" + (away_ ? "true" : "false") + ",\"locked\":" + (locked_ ? "true" : "false") + ",\"fence\":\"" +
           hexmask(fence_) + "\",\"guard\":" + std::to_string(guard_.dwProcessId) + ",\"acting\":" +
           (acting() ? "true" : "false") + ",\"scoped\":" + (scope_.empty() ? "false" : "true") +
           ",\"demoted\":" + std::to_string(actuator_.size()) + ",\"heavy_in_scope\":" + std::to_string(heavy_in_scope_) +
           ",\"heavy_out_of_scope\":" + std::to_string(heavy_out_of_scope_) + ",\"tags\":" + std::to_string(tags_.size()) +
           ",\"suspended\":" + std::to_string(freezer_.size()) + ",\"paused\":" + paused + ",\"journal_ok\":" + (journal_ok_ ? "true" : "false") +
           ",\"config_error\":\"" +
           json_escape(cfg_error_) + "\",\"ui\":" + (ui_on_ ? "true" : "false") + ",\"tray\":" +
           (ui_on_ && ui_.tray_shown() ? "true" : "false") + ",\"hotkeys\":\"" +
           json_escape(ui_on_ ? ui_.hotkeys() : std::string()) + "\"," + resources_json() + ",\"trees\":" + trees_.status_json() +
           "}";
}

std::string Daemon::tags_json() const {
    std::string out = "{\"ok\":true,\"acting\":";
    out += acting() ? "true" : "false";
    out += ",\"list\":\"";
    std::string list;
    for (const Tag& t : tags_) list += (list.empty() ? "" : "; ") + tag_target_text(t) + " " + (t.heavy ? "heavy" : "protect");
    out += json_escape(list) + "\",\"count\":" + std::to_string(tags_.size()) + "}";
    return out;
}

std::string Daemon::op_run(const Flat& f, DWORD client) {
    const Key root{static_cast<DWORD>(f.u64("pid")), f.u64("created")};
    const Priorities orig{static_cast<DWORD>(f.u64("orig_class")), static_cast<ULONG>(f.u64("orig_io")),
                          static_cast<ULONG>(f.u64("orig_mem"))};
    const Priorities set{static_cast<DWORD>(f.u64("set_class")), static_cast<ULONG>(f.u64("set_io")),
                         static_cast<ULONG>(f.u64("set_mem"))};
    std::string why;
    RunCheck rc;
    const auto refuse = [&](const std::string& reason) {
        log_event("refused", Line()
                                 .u("client", client)
                                 .u("pid", root.pid)
                                 .s("image", utf8(rc.image))
                                 .b("waiting_suspended", rc.waiting_suspended)
                                 .b("held", rc.held)
                                 .u("age_us", rc.age / 10)
                                 .s("why", reason));
        return Line().b("ok", false).s("error", reason).str();
    };
    if (class_rank(set.cls) > class_rank(orig.cls) || set.io > orig.io || set.mem > orig.mem)
        return refuse("a request may only lower (D23)");
    // The gate (spec 9, level 1). The wrapper asks before it creates its command (op "gate"); this
    // is for the moment in between, when memory ran short after it asked. The command has not run
    // an instruction yet, so the wrapper ends it and waits again. A wrapper that has already
    // waited its full time says so, and is let in.
    const bool overdue = f.boolean("overdue");
    if (gate_shut() && !overdue) {
        const std::string held = gate_why();
        log_event("gate_wait", Line().u("client", client).u("pid", root.pid).s("why", held + ": the gate shut after the wrapper asked"));
        return Line().b("ok", false).b("wait", true).s("error", held).str();
    }
    if (!validate_run(client, root, guard_.dwProcessId, why, rc)) return refuse(why);
    // §13.4: the journal names the tree, with the guard's own handle to its job, before the
    // process is put in it (D35, F14). That write is also the record of a tree that was adopted,
    // so success needs no other; a failure rewrites the journal without it.
    const auto journal_first = [&](const TreeRecord& r) {
        j_.trees = trees_.records();
        j_.trees.push_back(r);
        return wrote(journal_write(j_));  // false: the tree is not adopted (trees.cpp)
    };
    TreeRecord rec;
    if (!trees_.adopt(root, orig, set, fence_, guard_.hProcess, journal_first, rec, why)) {
        save();
        trees_.drop_ended();
        return refuse(why);
    }
    // With the governor off the tree is held, so it can be governed once it is on again, and its
    // limits are lifted at once, like every other tree's (6.7).
    if (!enabled_) trees_.update_exemptions(0, {}, now_, 0, 0, full_, true);
    log_event("adopt", Line()
                           .u("client", client)
                           .u("pid", root.pid)
                           .s("image", utf8(rc.image))
                           .b("waiting_suspended", rc.waiting_suspended)
                           .u("age_us", rc.age / 10)
                           .s("job", utf8(rec.job))
                           .s("fence", hexmask(fence_))
                           .u("set_class", set.cls)
                           .u("set_io", set.io)
                           .u("set_mem", set.mem)
                           .b("governing", enabled_)
                           .i("waited_s", f.i64("waited_s"))
                           .b("overdue", overdue)
                           .s("why", overdue    ? "headroom run started it after waiting its full time at the gate (9): its own tree job, under the fence"
                                     : enabled_ ? "headroom run started it (6.1): its own tree job, under the fence"
                                                : "headroom run started it (6.1): its own tree job; the governor is off, so no limits"));
    changed();
    return Line()
        .b("ok", true)
        .s("job", utf8(rec.job))
        .s("fence", hexmask(fence_))
        .i("cores", std::popcount(enabled_ ? fence_ : full_))
        .b("governing", enabled_)
        .str();
}

// Why the gate is shut, in the wrapper's one line and in the log.
std::string Daemon::gate_why() const {
    char b[240];
    std::snprintf(b, sizeof(b), "memory is short (level %d, %s): %.1f GiB available against a margin of %.1f, %.1f GiB of commit free",
                  static_cast<int>(ram_last_.level), ram_level_name(ram_last_.level), gib_of(mem_.available),
                  gib_of(ram_.settings().margin), gib_of(mem_.commit_free()));
    return b;
}

// What a wrapper asks before it creates its command, and again every second while it waits
// (spec 9, level 1; 13.2 step 2). The first question at a shut gate is logged: holding a launch
// back is an enforcement action (invariant 8).
std::string Daemon::op_gate(const Flat& f, DWORD client) {
    const bool shut = gate_shut();
    const std::string held = shut ? gate_why() : std::string();
    if (shut && f.boolean("first"))
        log_event("gate_wait", Line().u("client", client).i("wait_s", cfg_.ram_gate_wait_s).s("why",
                  held + ": a `headroom run` waits before it starts its command (9, level 1)"));
    return Line().b("ok", true).b("gate", shut).i("wait_s", cfg_.ram_gate_wait_s).s("why", held).str();
}

// `headroom pause <pid>`: the tree headroom started that holds the process is suspended, each of
// its processes once, the journal first (D20). Never a tree that owns the foreground or audio
// (invariant 1), never one with a process others wait on (D41), never the caller's own.
std::string Daemon::op_pause(const Flat& f, DWORD client) {
    const DWORD pid = static_cast<DWORD>(f.u64("pid"));
    const auto refuse = [&](const std::string& reason) {
        log_event("refused", Line().u("client", client).s("op", "pause").u("pid", pid).s("why", reason));
        return Line().b("ok", false).s("error", reason).str();
    };
    Key root;
    if (!trees_.find_by_pid(pid, root))
        return refuse("process " + std::to_string(pid) + " is not in a tree `headroom run` started; only those can be paused by hand");
    if (!enabled_) return refuse("the governor is off: nothing is paused while it is");
    if (freezer_.is_frozen(root))
        return Line().b("ok", true).u("root", root.pid).i("suspended", freezer_.count(root)).b("already", true).str();
    if (trees_.is_exempt(root)) return refuse("that tree owns the foreground window or an audio session: it is protected (invariant 1)");
    // By the job's own membership, not by comparing roots: a caller in a tree started inside this
    // one is a member of this one too (the review of the suspend and config code, finding 6).
    if (trees_.in_tree(root, client))
        return refuse("the caller is in that tree: it would suspend itself, with nothing left to ask for the resume");
    std::unordered_set<DWORD> listeners;
    if (!tcp_listeners(listeners))
        return refuse("the table of listening sockets could not be read, so a server in that tree cannot be ruled out (D41)");
    const std::vector<DWORD> in_it = trees_.members_of(root);
    if (in_it.empty()) return refuse("that tree's processes could not be listed");
    for (const DWORD m : in_it)
        if (listeners.count(m) != 0)
            return refuse("process " + std::to_string(m) + " in that tree holds a listening socket: others wait on it, and their "
                          "requests would time out (D41)");
    std::string unwritten;
    const int n = freezer_.freeze(root, [&] { return trees_.members_of(root); }, [&] { return save(); }, &unwritten);
    if (!unwritten.empty()) {
        // An earlier round may have suspended part of the tree: it is let go again.
        freezer_.thaw(root, "the pause could not be journalled");
        save();
        return refuse("the journal could not be written, so nothing stays suspended (invariant 2)");
    }
    save();
    log_event("pause", Line().u("client", client).u("root", root.pid).i("suspended", n).s("why", "asked for with `headroom pause`"));
    changed(true);
    return Line().b("ok", true).u("root", root.pid).i("suspended", n).str();
}

std::string Daemon::op_resume(const Flat& f, DWORD client) {
    if (f.boolean("all")) {
        const size_t groups = freezer_.groups().size();
        const int n = freezer_.thaw_all("asked for with `headroom resume --all`");
        save();
        if (groups != 0) log_event("unpause", Line().u("client", client).u("trees", groups).i("resumed", n).s("why", "asked for with `headroom resume --all`"));
        changed(true);
        return Line().b("ok", true).u("trees", groups).i("resumed", n).str();
    }
    const DWORD pid = static_cast<DWORD>(f.u64("pid"));
    Key root;
    bool found = trees_.find_by_pid(pid, root) && freezer_.is_frozen(root);
    if (!found) {
        // A paused tree that has no job (one the ladder paused): found in the ledger, by its root
        // or by any process suspended with it.
        for (const FrozenRecord& z : freezer_.records()) {
            if (z.proc.pid != pid && z.group.pid != pid) continue;
            root = z.group;
            found = true;
            break;
        }
    }
    if (!found) return Line().b("ok", false).s("error", "process " + std::to_string(pid) + " is not in a paused tree").str();
    const int n = freezer_.thaw(root, "asked for with `headroom resume`");
    save();
    log_event("unpause", Line().u("client", client).u("root", root.pid).i("resumed", n).s("why", "asked for with `headroom resume`"));
    changed(true);
    return Line().b("ok", true).u("root", root.pid).i("resumed", n).str();
}

// `headroom tag` (§5.5): a manual override by process, image name or path; with --remember it
// becomes a rule in remembered.toml.
std::string Daemon::op_tag(const Flat& f, DWORD client) {
    const std::string target = f.str("target"), cls = f.str("class");
    const bool remember = f.boolean("remember");
    const auto refuse = [&](const std::string& reason) { return Line().b("ok", false).s("error", reason).str(); };
    if (target.empty() || (cls != "heavy" && cls != "protect" && cls != "neutral"))
        return refuse("a tag needs a target and one of heavy, protect, neutral");
    Tag t;
    t.heavy = cls == "heavy";
    Rule::Kind kind = Rule::Kind::Image;
    std::wstring pattern;  // what --remember writes
    if (all_digits(target)) {
        const DWORD pid = static_cast<DWORD>(std::strtoul(target.c_str(), nullptr, 10));
        const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (h == nullptr) return refuse("no process " + target + " that can be opened");
        t.target = Tag::Target::Process;
        t.key = Key{pid, created_of(h)};
        wchar_t path[1024];
        DWORD len = 1024;
        if (QueryFullProcessImageNameW(h, 0, path, &len)) pattern.assign(path, len);
        CloseHandle(h);
        kind = Rule::Kind::Path;
        const size_t slash = pattern.find_last_of(L'\\');
        if (pid == me_ || iequals(slash == std::wstring::npos ? pattern : pattern.substr(slash + 1), L"headroom.exe"))
            return refuse("headroom's own processes are never touched");
        if (remember && pattern.empty()) return refuse("that process's path cannot be read, so it cannot be remembered");
    } else {
        pattern = wide(target);
        const bool is_path = target.find_first_of("\\/:") != std::string::npos;
        t.target = is_path ? Tag::Target::Path : Tag::Target::Image;
        t.pattern = pattern;
        kind = is_path ? Rule::Kind::Path : Rule::Kind::Image;
    }
    const auto same = [&](const Tag& x) {
        return x.target == t.target && (t.target == Tag::Target::Process ? x.key == t.key : iequals(x.pattern, t.pattern));
    };
    tags_.erase(std::remove_if(tags_.begin(), tags_.end(), same), tags_.end());
    if (cls != "neutral") tags_.push_back(t);
    classifier_.set_tags(tags_);
    std::string note, err;
    if (remember) {
        if (cls == "neutral") {
            const int gone = forget_rule(pattern);
            note = gone < 0 ? "the remembered rules could not be rewritten" : std::to_string(gone) + " remembered rule(s) removed";
        } else if (remember_rule(kind, pattern, cls == "protect", err)) {
            note = "remembered as a rule for " + utf8(pattern);
        } else {
            note = "not remembered: " + err;
        }
    }
    if (!acting()) note += std::string(note.empty() ? "" : "; ") + "the daemon is not acting on processes it did not start, so the tag waits for --act";
    log_event("tag", Line()
                         .u("client", client)
                         .s("target", target)
                         .u("pid", t.target == Tag::Target::Process ? t.key.pid : 0)
                         .s("class", cls)
                         .b("remember", remember)
                         .s("why", "a manual override (5.5)"));
    changed(true);
    return Line().b("ok", true).u("tags", tags_.size()).s("note", note).str();
}

std::string Daemon::handle(const std::string& req, DWORD client) {
    Flat f;
    if (!Flat::parse(req, f)) return Line().b("ok", false).s("error", "bad request").str();
    const std::string op = f.str("op");
    std::lock_guard<std::mutex> g(mu_);
    // Once the final restore has begun nothing more is adopted, suspended or changed: it would be
    // done under a journal already marked clean, and stay done (the review of the suspend and config code, finding 1).
    if (stopping_ && op != "ping" && op != "status" && op != "status_text" && op != "tags")
        return Line().b("ok", false).s("error", "the daemon is stopping").str();
    if (op == "ping")
        return Line()
            .b("ok", true)
            .u("daemon", me_)
            .i("level", level_)
            .s("fence", hexmask(fence_))
            .i("cores", std::popcount(enabled_ ? fence_ : full_))
            .b("enabled", enabled_)
            .u("bucket_class", cfg_.bucket.cls)
            .u("bucket_io", cfg_.bucket.io)
            .u("bucket_mem", cfg_.bucket.mem)
            .b("gate", gate_shut())
            .i("gate_wait_s", cfg_.ram_gate_wait_s)
            .str();
    if (op == "run") return op_run(f, client);
    if (op == "status") return status_json();
    if (op == "status_text") return Line().b("ok", true).s("text", status_text()).str();
    if (op == "tags") return tags_json();
    if (op == "gate") return op_gate(f, client);
    if (op != "level" && op != "enable" && op != "pause" && op != "resume" && op != "tag" && op != "quit" && op != "blow")
        return Line().b("ok", false).s("error", "unknown op").str();

    // Everything from here changes how the bucket is governed (D45).
    std::string where;
    if (!cfg_.bucket_may_control && governed(client, where)) {
        const std::string why = "the caller is in the bucket (" + where + "): a governed process may not change its own governance (D45)";
        log_event("refused", Line().u("client", client).s("op", op).s("why", why));
        return Line()
            .b("ok", false)
            .s("error", why + "; use the tray or the hotkeys, a terminal outside the bucket, or bucket_may_control = true in the config")
            .str();
    }
    if (op == "level") {
        const int want = f.has("value") ? static_cast<int>(f.i64("value")) : level_ + static_cast<int>(f.i64("delta"));
        set_level(want, client, "headroom level");
        return Line().b("ok", true).i("level", level_).s("fence", hexmask(fence_)).b("away", away_).b("enabled", enabled_).str();
    }
    if (op == "enable") {
        const std::string v = f.str("value");
        if (v != "on" && v != "off" && v != "toggle") return Line().b("ok", false).s("error", "enable takes on, off or toggle").str();
        set_enabled(v == "toggle" ? !enabled_ : v == "on", client, "headroom toggle, pause or resume");
        return Line().b("ok", true).b("enabled", enabled_).i("level", level_).s("fence", hexmask(fence_)).str();
    }
    if (op == "pause") return op_pause(f, client);
    if (op == "resume") return op_resume(f, client);
    if (op == "blow") return op_blow(f, client);
    if (op == "quit") {
        // A clean exit: the main loop restores everything, then the process ends (invariant 3).
        stop_why_ = "asked to stop by process " + std::to_string(client) + " (`headroom daemon --stop`)";
        g_stop.store(true);
        return Line().b("ok", true).u("daemon", me_).str();
    }
    return op_tag(f, client);
}

void Daemon::reload_config() {
    const uint64_t stamp = config_stamp();
    if (stamp == cfg_stamp_) return;
    cfg_stamp_ = stamp;
    Settings s;
    std::vector<std::string> warnings;
    std::string err;
    const bool ok = load_settings(s, warnings, err);
    std::lock_guard<std::mutex> g(mu_);
    if (!ok) {
        cfg_error_ = err;
        log_event("config_refused", Line().s("error", err).s("why", "the config changed and cannot be used; the settings in force stay"));
        std::fprintf(stderr, "headroom daemon: config refused: %s\n", err.c_str());
        changed(true);
        return;
    }
    cfg_error_.clear();
    apply_settings(s, false, warnings);
}

// Stage 1b, once a snapshot (D25): sense, classify, and demote or release per process. The journal
// lists every demotion before it is made (§13.4, D19).
void Daemon::act_tick(double now, const Focus& fc, bool lk, const std::vector<DWORD>& audio_pids) {
    Table table;
    Inputs in;
    if (!sensing_.tick(now, table, in)) return;
    in.foreground_pid = lk ? 0 : fc.fg_pid;
    in.locked = lk;
    in.audio_pids = audio_pids;
    std::vector<Event> events;
    std::lock_guard<std::mutex> g(mu_);
    if (!enabled_ || !acting()) return;
    const std::vector<Verdict> verdicts = classifier_.tick(in, events);
    std::unordered_set<DWORD> exclude{me_};
    if (guard_.dwProcessId != 0) exclude.insert(guard_.dwProcessId);
    for (const DWORD pid : trees_.member_pids()) exclude.insert(pid);  // their jobs govern them
    bucket_.fence = fence_;
    Actuator::Plan plan = actuator_.plan(table, verdicts, classifier_.trees(), bucket_, exclude);
    heavy_in_scope_ = plan.heavy_in_scope;
    heavy_out_of_scope_ = plan.heavy_out_of_scope;
    if (!plan.demote.empty()) {
        j_.level = level_;
        j_.trees = trees_.records();
        j_.procs = actuator_.records();
        for (const Actuator::Planned& pl : plan.demote) j_.procs.push_back(pl.rec);
        // No journal entry, no demotion: a process demoted without one could not be put back after
        // a crash. Releases below still happen; the demotions are planned again next second.
        if (!wrote(journal_write(j_))) plan.demote.clear();
    }
    actuator_.apply(plan);
    if (!plan.demote.empty() || !plan.release.empty() || !plan.gone.empty()) save();
    // A paused tree with no job that holds something protected or never-touch now (a protect tag,
    // a rule that changed) is resumed at once: nothing protected stays suspended (invariant 1).
    // That is asked of its root and of every process the ledger lists for it: a tag may name one
    // member, which the first version, asking the root alone, left suspended (problem 1 of
    // the review of stage 2's fixes). If memory is still short the ladder pauses the tree again,
    // and what is protected is then left out of the pause.
    const auto shielded = [&](const Key& k) {
        const int at = table.find(k);
        if (at < 0 || static_cast<size_t>(at) >= verdicts.size()) return false;
        const Class cls = verdicts[static_cast<size_t>(at)].cls;
        return cls == Class::NeverTouch || cls == Class::Protected;
    };
    std::unordered_set<Key, KeyHash> holds_shielded;
    for (const FrozenRecord& z : freezer_.records())
        if (shielded(z.proc)) holds_shielded.insert(z.group);
    thaw_unlaunched([&](const Key& group) { return shielded(group) || holds_shielded.count(group) != 0; },
                    "its tree holds something protected now, and nothing protected stays suspended (invariant 1)");
    // Which heavy trees have the foreground window's process, or a process with an audio session,
    // somewhere under their root: by lineage, whatever the processes in between are called. Such a
    // tree is not paused, and one that is paused is resumed (6.6).
    {
        std::unordered_set<int> roots;
        for (const Verdict& x : verdicts)
            if (x.cls == Class::Heavy && x.tree >= 0) roots.insert(x.tree);
        const auto protect_above = [&](DWORD pid, double grace_s) {
            if (pid == 0) return;
            for (int at = table.find(pid), hops = 0; at >= 0 && hops < 64; at = in.procs[static_cast<size_t>(at)].parent, ++hops) {
                const size_t a = static_cast<size_t>(at);
                if (a >= verdicts.size()) break;
                const int root = roots.count(at) != 0 ? at : verdicts[a].cls == Class::Heavy ? verdicts[a].tree : -1;
                if (root < 0 || static_cast<size_t>(root) >= in.procs.size()) continue;
                double& until = heavy_exempt_until_[in.procs[static_cast<size_t>(root)].key];
                until = std::max(until, now + grace_s);
            }
        };
        protect_above(in.foreground_pid, cfg_.foreground_grace_s);
        for (const DWORD pid : audio_pids) protect_above(pid, cfg_.audio_grace_s);
        for (auto it = heavy_exempt_until_.begin(); it != heavy_exempt_until_.end();)
            it = it->second < now ? heavy_exempt_until_.erase(it) : std::next(it);
        thaw_unlaunched([&](const Key& group) { return heavy_exempt_until_.count(group) != 0; },
                        "its tree owns the foreground window or an audio session (6.6)");
    }
    if (squeezed_) squeeze_more();  // what was demoted just now is squeezed with the rest (spec 9, level 2)
    // For the trim: the heavy processes that used no CPU over the last interval.
    // Heavy anywhere on the machine, in scope or not: trim_idle takes only those headroom demoted.
    // One watched for under a second is not called idle yet.
    idle_heavy_.clear();
    for (size_t i = 0; i < verdicts.size() && i < in.procs.size(); ++i)
        if (verdicts[i].cls == Class::Heavy && in.procs[i].cores_recent < kIdleCores && in.procs[i].age_s >= 1.0)
            idle_heavy_.push_back(in.procs[i].key);
    // For the pause (spec 9, level 3): each heavy tree's members that headroom demoted, by the
    // tree's root; and every process this tick saw.
    heavy_trees_.clear();
    act_seen_.clear();
    for (size_t i = 0; i < verdicts.size() && i < in.procs.size(); ++i) {
        act_seen_.insert(in.procs[i].key);
        const Verdict& x = verdicts[i];
        if (x.cls != Class::Heavy || x.tree < 0 || static_cast<size_t>(x.tree) >= in.procs.size()) continue;
        if (!actuator_.is_demoted(in.procs[i].key)) continue;
        heavy_trees_[in.procs[static_cast<size_t>(x.tree)].key].push_back(in.procs[i].key);
    }
    // For the disk watch (spec 11.1): which of those trees wrote since the last act tick, by their
    // members' counters. A member that exited takes its bytes with it, so a tree of short-lived
    // writers is undercounted here; a launched tree's job counts them all.
    std::unordered_map<Key, uint64_t, KeyHash> written;
    for (const auto& [root, members] : heavy_trees_) {
        uint64_t sum = 0;
        for (const Key& k : members) {
            const int at = table.find(k);
            if (at >= 0) sum += table.procs[static_cast<size_t>(at)].io_write;
        }
        written[root] = sum;
    }
    heavy_writing_.clear();
    const double since = now - heavy_written_at_;
    for (const auto& [root, bytes] : written) {
        const auto before = heavy_written_.find(root);
        if (before != heavy_written_.end() && since > 0 && bytes > before->second &&
            static_cast<double>(bytes - before->second) >= kWriterBytesPerSecond * since)
            heavy_writing_.insert(root);
    }
    heavy_written_ = std::move(written);
    heavy_written_at_ = now;
    if (!ui_on_) return;
    // What the tray's menu offers: the heavy trees, to spare one; and the busiest processes outside
    // the bucket, to put one in.
    ui_heavy_.clear();
    ui_busy_.clear();
    char text[200];
    for (const TreeInfo& t : classifier_.trees()) {
        if (ui_heavy_.size() >= 8) break;
        std::snprintf(text, sizeof(text), "%s %lu (%s, %.1f cores)", utf8(t.image).c_str(), t.root.pid,
                      t.why == Why::Behavior ? "by behavior" : t.rule.c_str(), t.cores);
        ui_heavy_.push_back(UiState::Item{t.root.pid, text});
    }
    std::vector<std::pair<double, size_t>> busiest;
    for (size_t i = 0; i < verdicts.size() && i < in.procs.size(); ++i)
        if (verdicts[i].cls == Class::Neutral && in.procs[i].cores_window >= 0.25) busiest.emplace_back(in.procs[i].cores_window, i);
    std::sort(busiest.begin(), busiest.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (size_t k = 0; k < busiest.size() && k < 6; ++k) {
        const View& v = in.procs[busiest[k].second];
        std::snprintf(text, sizeof(text), "%s %lu (%.1f cores)", utf8(v.image).c_str(), v.key.pid, v.cores_window);
        ui_busy_.push_back(UiState::Item{v.key.pid, text});
    }
    changed();
}

// D37: the guard is watched. One that keeps dying young is retried after 1, 2, 4 ... 60 s, so a
// guard that cannot run never makes the daemon flap (invariant 9).
void Daemon::watch_guard(double now) {
    if (!o_.guard || now < guard_retry_at_) return;
    if (guard_.hProcess != nullptr && WaitForSingleObject(guard_.hProcess, 0) != WAIT_OBJECT_0) return;
    DWORD code = 0;
    if (guard_.hProcess != nullptr) GetExitCodeProcess(guard_.hProcess, &code);
    guard_wait_ = now - guard_since_ > 60 ? 1 : std::min(guard_wait_ * 2, 60.0);
    guard_retry_at_ = now + guard_wait_;
    PROCESS_INFORMATION fresh{};
    DWORD error = 0;
    if (start_guard(j_, fresh, error)) {
        int handed = 0;
        {
            std::lock_guard<std::mutex> g(mu_);
            std::swap(guard_, fresh);  // `fresh` is now the old one
            handed = trees_.give_all(guard_.hProcess);
            j_.guard_pid = guard_.dwProcessId;
            j_.guard_created = created_of(guard_.hProcess);
            save();
        }
        std::fprintf(stderr, "headroom daemon: the guard (pid %lu) was gone; started pid %lu and handed it %d tree(s)\n",
                     fresh.dwProcessId, guard_.dwProcessId, handed);
        log_event("guard_restart", Line()
                                       .u("old_guard", fresh.dwProcessId)
                                       .u("exit_code", code)
                                       .u("guard", guard_.dwProcessId)
                                       .i("trees_handed", handed)
                                       .s("why", "the guard was gone while the daemon runs (D19)"));
        // The old process handle is closed only now, so the new guard cannot have its PID.
        if (fresh.hProcess != nullptr) CloseHandle(fresh.hProcess);
        guard_since_ = now;
    } else {
        log_event("guard_failed", Line()
                                      .u("old_guard", guard_.dwProcessId)
                                      .u("error", error)
                                      .i("retry_in_s", static_cast<long long>(guard_wait_))
                                      .s("why", "the guard was gone and a new one could not be started"));
    }
}

// Stage 2, once a snapshot: memory and free space are read, never under the lock (a volume that
// has to spin up answers late); then each ladder is told, and what it says goes to the log with
// its reason (invariant 8) and to the tray. While the governor is off nothing is judged (6.7).
void Daemon::resources_tick(double now, DWORD fg_pid) {
    // Commit, once a snapshot: GetPerformanceInfo counts every process and handle, too dear for every
    // tick. Available memory is read at every tick, by memory_tick (D59).
    const MemoryNow full = read_memory();
    std::vector<VolumeNow> vols;
    std::vector<std::wstring> watched;  // every root that is watched now, whether or not it could be read
    if (!test_disk_.empty()) {
        read_scripted_volumes(test_disk_, scripted_vols_);
        vols = scripted_vols_;
        for (const VolumeNow& v : vols) watched.push_back(v.root);
    } else {
        // cfg_ is written by this thread only, so reading it here needs no lock.
        std::vector<std::wstring> paths;
        wchar_t temp[MAX_PATH + 1] = {};
        const DWORD n = GetTempPathW(MAX_PATH, temp);
        if (n > 0 && n < MAX_PATH) paths.emplace_back(temp, n);
        for (const std::wstring& root : watched_volumes(cfg_, paths)) {
            watched.push_back(root);
            const VolumeNow v = read_volume(root);
            if (v.ok) vols.push_back(v);
        }
    }

    std::lock_guard<std::mutex> g(mu_);
    if (full.ok) {
        snap_commit_used_ = full.commit_used;
        snap_commit_limit_ = full.commit_limit;
    }
    // The watched volumes: one that is still watched keeps its watch, and with it its level.
    std::vector<Volume> next;
    for (const VolumeNow& v : vols) {
        Volume vol;
        for (Volume& old : volumes_)
            if (iequals(old.root, v.root)) vol = old;
        vol.root = v.root;
        vol.now = v;
        vol.unread = 0;
        next.push_back(std::move(vol));
    }
    // A volume with no reading this time (finding 3 of the review of stage 2). Still watched: it
    // stays as it was, with what was paused for it, for up to five readings, because one failed
    // read must not lose that. No longer watched, or unread for that long: what was paused for it
    // is resumed first, and only then is it dropped.
    for (Volume& old : volumes_) {
        if (std::any_of(next.begin(), next.end(), [&](const Volume& x) { return iequals(x.root, old.root); })) continue;
        const bool still = std::any_of(watched.begin(), watched.end(), [&](const std::wstring& w) { return iequals(w, old.root); });
        if (still && ++old.unread < 5) {
            next.push_back(old);
            continue;
        }
        release_volume(old, still ? "the volume has not answered for five readings: nothing stays paused for it (11.1)"
                                  : "the volume is no longer watched: nothing stays paused for it (11.1)");
    }
    volumes_ = std::move(next);
    fg_pid_ = fg_pid;
    if (!test_hold_.empty()) {
        // A test: the lock is held here for as long as the file says (at most 5 s), as it is while a
        // large working set is trimmed. The pipe, the tray and the hotkeys wait for the same time.
        std::string text;
        std::wstring digits;
        uint64_t ms = 0;
        if (read_small_file(test_hold_, text)) {
            for (const char ch : text)
                if (ch >= '0' && ch <= '9') digits += static_cast<wchar_t>(ch);
            if (parse_byte_count(digits, ms) && ms != 0) Sleep(static_cast<DWORD>(std::min<uint64_t>(ms, 5000)));
        }
    }
    if (!enabled_) return;
    // Not acting: nothing an earlier act tick knew may stand (finding 2 of the review of stage 2).
    if (!acting() && (!heavy_trees_.empty() || !act_seen_.empty()))
        stop_acting("headroom is not acting on other processes: the tree is no longer its to hold");

    bool announce = false;
    // A paused tree the user turns to is resumed: a suspension is a limit too (6.6). The main loop
    // does it for a launched tree by its job; this is for a tree with no job, by the ledger.
    if (fg_pid != 0) {
        for (const FrozenRecord& z : freezer_.records()) {
            if (z.proc.pid != fg_pid) continue;
            freezer_.thaw(z.group, "its tree owns the foreground window (6.6)");
            save();
            announce = true;
            break;
        }
    }
    forget_thawed();
    const std::vector<BucketTree> running = bucket_trees();
    // Which bucket trees are writing: a launched tree by its job's count since the last tick, a
    // tree with no job by the last act tick.
    std::unordered_set<Key, KeyHash> writing = heavy_writing_;
    const double since_usage = now - usage_prev_at_;
    // And which launched trees were idle over the same interval, by their jobs' CPU time: the trim
    // judges idleness once per snapshot, as idle_heavy_ is judged at the act tick, not over the
    // moment since the last tick, which is nothing on a snapshot tick (the review of D59, 1).
    idle_launched_.clear();
    const std::vector<Trees::Usage> used = trees_.usage();
    for (const Trees::Usage& u : used) {
        const auto before = usage_prev_.find(u.root);
        if (before == usage_prev_.end() || since_usage <= 0) continue;
        if (u.written > before->second.written && static_cast<double>(u.written - before->second.written) >= kWriterBytesPerSecond * since_usage)
            writing.insert(u.root);
        if (static_cast<double>(u.cpu - before->second.cpu) <= kIdleCores * since_usage * 1e7) idle_launched_.push_back(u.root);
    }
    usage_prev_.clear();
    for (const Trees::Usage& u : used) usage_prev_[u.root] = u;
    usage_prev_at_ = now;
    for (Volume& v : volumes_) {
        if (v.unread != 0) continue;  // no reading this time: nothing to judge, and nothing is forgotten
        v.watch.set(disk_settings(cfg_, v.now.total));
        const DiskActions d = v.watch.tick(now, v.now.free);
        v.last = d;
        if (d.changed) {
            log_event("disk_level", Line()
                                        .s("volume", utf8(v.root))
                                        .s("level", disk_level_name(d.level))
                                        .u("free", v.now.free)
                                        .u("warn_free", v.watch.settings().warn_free)
                                        .u("critical_free", v.watch.settings().critical_free)
                                        .s("why", d.why_level));
            std::fprintf(stderr, "headroom daemon: %s %s: %.1f GiB free\n", utf8(v.root).c_str(), disk_level_name(d.level), gib_of(v.now.free));
            announce = true;
        }
        if (d.warn) {
            log_event("disk_warn", Line().s("volume", utf8(v.root)).s("level", disk_level_name(d.level)).u("free", v.now.free).s("why", d.why_warn));
            announce = true;
        }
        // (e) At critical: every bucket tree that is writing and may be paused, the newest first;
        // again every few seconds for writers that started since. Back above the warn line for a
        // while: all of them resume.
        if (d.pause_writers) {
            for (int more = 0; more < 64; ++more) {
                std::vector<BucketTree> writers;
                for (const BucketTree& t : bucket_trees())
                    if (writing.count(t.root) != 0) writers.push_back(t);
                if (!pause_newest(writers, "disk_pause", d.why_pause, v.paused)) break;
                announce = true;
            }
        }
        if (d.resume_writers) {
            release_volume(v, d.why_resume);
        } else if (!d.writers_held && !v.paused.empty()) {
            // A tree whose resume failed stayed on the list: it is tried again at every reading.
            release_volume(v, "free space is above the warning line: a paused writer that could not be resumed before is tried again (11.1)");
        }
    }
    if (announce) changed(true);
}

// D59: memory is read and the memory ladder ticks at every tick of the main loop (tick_ms, 500 ms
// unless the config says otherwise), not with the 1 s snapshot, so that a pause is decided within a
// tick or two of the reading that calls for it. Available memory is read fresh (GlobalMemoryStatusEx,
// cheap); commit is the last snapshot's. The bucket is as the last act tick saw it: a tree with no
// job that entered it since waits for the next snapshot (D59).
void Daemon::memory_tick(double now, bool snapshot) {
    MemoryNow mem;
    mem.commit_used = snap_commit_used_;  // written only by this thread (resources_tick), so read without the lock
    mem.commit_limit = snap_commit_limit_;
    mem.ok = read_available(mem);
    // The ladder's clock is the reading's own time, not the loop's start: on a snapshot tick it is
    // read after the act tick and the resources tick, and stamping it with the loop's time made the
    // intervals between readings alternate long and short, which skews the fall rule's rate
    // (the final review of the blow, D2).
    const double read_at = now_s();
    if (!test_memory_.empty()) {
        if (!have_scripted_mem_) scripted_mem_ = mem;  // the script may leave the physical total to the machine
        if (read_scripted_memory(test_memory_, scripted_mem_)) have_scripted_mem_ = true;
        if (have_scripted_mem_) mem = scripted_mem_;   // a file being rewritten: the last script stands
    } else if (test_memory_shift_ != 0) {
        shift_available(mem, test_memory_shift_);      // a test: the real reading, with less of it available
    }
    std::lock_guard<std::mutex> g(mu_);
    mem_ = mem;
    if (!enabled_ || !mem.ok) return;
    bool announce = false;
    forget_thawed();  // trees resumed or gone since: off the ladder's list before it counts (the review of D59, 5)
    const std::vector<BucketTree> running = bucket_trees();
    {
        RamSettings wanted = ram_settings(cfg_, mem);
        wanted.allow_kill = false;  // level 4's kill is not built: with it allowed in the config the ladder still only warns
        ram_.set(wanted);
        RamInputs in;
        in.now = read_at;
        in.available = mem.available;
        in.commit_used = mem.commit_used;
        in.commit_limit = mem.commit_limit;
        // Only what could be paused counts as running; the listeners are read only under pressure,
        // and once a snapshot, not at every tick under the lock (the review of D59, 7).
        // Read again when the bucket's trees changed, by their keys, not their count (C5).
        const bool same_trees = running.size() == pausable_seen_.size() &&
                                std::equal(running.begin(), running.end(), pausable_seen_.begin(),
                                           [](const BucketTree& x, const BucketTree& y) { return x.root == y.root; });
        if (snapshot || !same_trees)
            pausable_last_ = static_cast<int>(ram_last_.level) >= static_cast<int>(RamLevel::Squeeze) ? pausable(running)
                                                                                                    : static_cast<int>(running.size());
        pausable_seen_ = running;
        in.running_trees = pausable_last_;
        in.paused_trees = static_cast<int>(ladder_paused_.size());
        const RamActions a = ram_.tick(in);
        const RamLevel before = ram_last_.level;
        ram_last_ = a;
        if (a.changed) {
            const RamSettings& rs = ram_.settings();
            log_event("ram_level", Line()
                                       .i("from", static_cast<int>(before))
                                       .i("to", static_cast<int>(a.level))
                                       .s("level", ram_level_name(a.level))
                                       .b("gate", a.gate)
                                       .u("available", mem.available)
                                       .u("margin", rs.margin)
                                       .u("commit_free", mem.commit_free())
                                       .u("commit_headroom", rs.commit_headroom)
                                       .s("why", a.why_level));
            std::fprintf(stderr, "headroom daemon: memory %s: %.1f GiB available against a margin of %.1f\n", ram_level_name(a.level),
                         gib_of(mem.available), gib_of(rs.margin));
            announce = true;
        }
        if (a.warn) {
            log_event("ram_warn", Line().s("level", ram_level_name(a.level)).u("available", mem.available).u("commit_free", mem.commit_free()).s("why", a.why_warn));
            announce = true;
        }
        // (c) The squeeze, at level 2 and above: marked, journalled, then lowered; lifted when the
        // level drops. While it lasts, trees and demotions that arrived since are squeezed too.
        const bool want_squeeze = static_cast<int>(a.level) >= static_cast<int>(RamLevel::Squeeze);
        if (want_squeeze && !squeezed_) {
            squeezed_ = true;
            const int lowered = squeeze_sync();
            log_event("squeeze", Line().i("processes", lowered).s("level", ram_level_name(a.level)).s("why",
                      "memory is short: the bucket's memory priority drops to very low (9, level 2)"));
        } else if (!want_squeeze && squeezed_) {
            const int back = trees_.lift_squeeze() + actuator_.lift_squeeze();
            squeezed_ = false;
            save();  // after the processes are back: until now the journal named the squeeze
            log_event("unsqueeze", Line().i("processes", back).s("why",
                      "memory is no longer short: the bucket's memory priority is back to what was set (9)"));
        } else if (squeezed_ && snapshot && !acting()) {  // when acting, act_tick has just done it, this same snapshot (C5)
            squeeze_more();  // new demotions come with the act tick; once a snapshot is enough (the review of D59, 7)
        }
        if (a.squeeze) trim_idle(now, a.why_squeeze);
        // (d) Level 3: the newest tree that may be paused, then one more each time the ladder says;
        // and the oldest paused one back once memory has stayed clear. Between snapshots only a
        // launched tree, whose job and exemption are current: a tree with no job is as the last act
        // tick saw it (foreground, audio, protect tags), so it waits for the next snapshot, at most
        // one away (the review of D59, 4).
        // A deferred pause still needs the shortage: level 3, and available memory still below the
        // pause line at this snapshot. If memory came back meanwhile, nothing is paused.
        const RamSettings& now_rs = ram_.settings();
        // Short means below the pause line, or commit short: a commit-driven pause is deferred too
        // (the review of the D59 fixes, C2). And a deferred pause keeps the ladder's spacing between pauses (C5).
        const bool commit_short = mem.commit_limit != 0 && mem.commit_free() < now_rs.commit_headroom;
        const bool still_short = static_cast<int>(a.level) >= static_cast<int>(RamLevel::Pause) &&
                                 (static_cast<double>(mem.available) < static_cast<double>(now_rs.margin) * now_rs.pause_at || commit_short);
        if (pause_pending_ && snapshot && !still_short) pause_pending_ = false;
        const bool deferred_due = pause_pending_ && snapshot && now - last_ram_pause_ >= now_rs.pause_after_s;
        if (a.pause_newest || deferred_due) {
            std::vector<BucketTree> may = running;
            if (!snapshot) may.erase(std::remove_if(may.begin(), may.end(), [](const BucketTree& t) { return !t.launched; }), may.end());
            const bool paused = pause_newest(may, "ram_pause", a.why_pause[0] != '\0' ? a.why_pause : "memory is still short: the pause "
                                                    "deferred to this snapshot (9, level 3; D59)", ladder_paused_);
            if (paused) {
                announce = true;
                last_ram_pause_ = now;
            }
            pause_pending_ = !snapshot && !paused && may.size() < running.size() &&
                             static_cast<int>(a.level) >= static_cast<int>(RamLevel::Pause);
        }
        if (a.resume_oldest && !ladder_paused_.empty()) {
            ladder_resume_oldest(a.why_resume);
            announce = true;
        }
        if (a.changed && static_cast<int>(a.level) < static_cast<int>(RamLevel::Pause)) pause_passed_over_.clear();
    }
    if (announce) changed(true);
}

// Resumes what a volume's watch paused. A tree that could not be resumed stays on the volume's
// list, to be tried again; before, the list was cleared and such a tree was on no list at all.
// Returns how many trees it resumed.
int Daemon::release_volume(Volume& v, const char* why) {
    int trees = 0, resumed = 0;
    for (const Key& root : v.paused) {
        if (!freezer_.is_frozen(root)) continue;
        resumed += freezer_.thaw(root, why);
        ++trees;
    }
    v.paused.erase(std::remove_if(v.paused.begin(), v.paused.end(), [&](const Key& k) { return !freezer_.is_frozen(k); }), v.paused.end());
    if (trees != 0) {
        save();
        log_event("disk_resume", Line()
                                     .s("volume", utf8(v.root))
                                     .i("trees", trees)
                                     .i("resumed", resumed)
                                     .u("still_paused", v.paused.size())
                                     .s("why", why));
        std::fprintf(stderr, "headroom daemon: resumed %d tree(s) paused for %s\n", trees, utf8(v.root).c_str());
        changed(true);
    }
    return trees;
}

UiState Daemon::ui_state() {
    UiState s;
    s.enabled = enabled_;
    s.acting = acting();
    s.away = away_;
    s.locked = locked_;
    s.level = level_;
    s.max_level = max_level();
    s.trees = static_cast<int>(trees_.size());
    s.paused = static_cast<int>(freezer_.groups().size());
    s.demoted = static_cast<int>(actuator_.size());
    if (!cfg_error_.empty()) {
        const size_t at = cfg_error_.find("line ");
        s.alert = "config refused, " + (at != std::string::npos ? cfg_error_.substr(at) : cfg_error_);
    }
    if (!journal_ok_) s.alert = "the journal cannot be written: nothing more is limited until it can";
    if (now_s() < blow_said_until_ && journal_ok_) s.alert = blow_said_;  // the journal's alert wins (the review of the blow's wiring, 7)
    if (const std::string short_of = resources_alert(); !short_of.empty()) s.alert += (s.alert.empty() ? "" : "; ") + short_of;
    for (const TreeRecord& t : trees_.records())
        s.launched.push_back(UiState::Item{
            t.root.pid, "launched tree " + std::to_string(t.root.pid) + (freezer_.is_frozen(t.root) ? " (paused)" : "")});
    s.heavy = ui_heavy_;
    s.busy = ui_busy_;
    return s;
}

UiConfig Daemon::ui_config() const {
    UiConfig c;
    c.tray = cfg_.tray;
    c.flyout = cfg_.flyout;
    c.flyout_ms = cfg_.flyout_ms;
    c.up = cfg_.hotkey_up;
    c.down = cfg_.hotkey_down;
    c.toggle = cfg_.hotkey_toggle;
    c.blow = cfg_.hotkey_blow;
    c.blow_button = cfg_.blow_button;
    c.blow_confirm = cfg_.blow_confirm;
    c.log_path = state_dir() + L"\\log.jsonl";
    return c;
}

// ---- the emergency blow (D52 to D55, D60, D61)

// What a blow of the whole session would end at this moment, for the panel's line. Not under
// mu_ but for a copy of the settings; it only reads.
UiState::Blow Daemon::blow_look() {
    BlowRules r;
    {
        std::lock_guard<std::mutex> g(mu_);
        r.keep = cfg_.blow_keep;
        r.own.push_back(me_);
        if (guard_.dwProcessId != 0) r.own.push_back(guard_.dwProcessId);
    }
    UiState::Blow b;
    Sensing s(3.0, 1.0);
    Table table;
    Inputs in;
    if (!s.tick(now_s(), table, in)) return b;
    const std::vector<Fate> plan = blow_plan(in.procs, r);
    for (size_t i = 0; i < plan.size() && i < table.procs.size(); ++i)
        if (plan[i] == Fate::End) {
            ++b.would_end;
            b.bytes += table.procs[i].commit;
        }
    return b;
}

// Fires the blow: inside `scope`, or on the whole session when `scope` is empty. Under mu_, so
// that nothing else changes the ledger or the journal while it runs. The caller has decided that
// it may (op_blow, the UI hook).
BlowReport Daemon::fire_blow(const std::vector<Key>& scope, const std::string& by, int max_targets, AfterBlow* after) {
    const bool session = scope.empty();
    BlowRules rules;
    rules.scope = scope;
    if (session) rules.keep = cfg_.blow_keep;  // a tree named by hand has no exemption list
    rules.own.push_back(me_);
    if (guard_.dwProcessId != 0) rules.own.push_back(guard_.dwProcessId);
    // The daemon's own console and every process that shares it stay: a daemon started in a
    // terminal keeps the shell it was started from, and its console (the review of the blow, 16).
    // Sized by what the call says it needs: past the buffer it fills nothing and returns the count
    // (the review of the blow's wiring, 7).
    std::vector<DWORD> shared(64);
    DWORD sharing = GetConsoleProcessList(shared.data(), static_cast<DWORD>(shared.size()));
    for (int tries = 0; sharing > shared.size() && tries < 4; ++tries) {
        shared.resize(static_cast<size_t>(sharing) + 16);
        sharing = GetConsoleProcessList(shared.data(), static_cast<DWORD>(shared.size()));
    }
    for (DWORD i = 0; i < sharing && i < shared.size(); ++i) rules.own.push_back(shared[i]);
    BlowOptions o;
    o.extent = session ? BlowExtent::Session : BlowExtent::Scoped;
    o.max_targets = max_targets;
    o.by = by;
    o.persist = [this] { return save(); };
    o.log = [](const char* e, Line l) { log_event(e, std::move(l)); };
    const BlowReport r = blow_fire(rules, o, freezer_);
    char line[200];
    if (!r.refused.empty() && !r.fired) {
        std::snprintf(line, sizeof(line), "the emergency blow did nothing: %s", r.refused.c_str());
    } else {
        std::snprintf(line, sizeof(line), "the emergency blow ended %d program(s), %.1f GiB back%s", r.ended,
                      static_cast<double>(r.bytes) / (1024.0 * 1024.0 * 1024.0), r.could_not != 0 ? "; some could not be ended" : "");
    }
    blow_said_ = line;
    blow_said_until_ = now_s() + 60;
    if (session && r.fired && after != nullptr) {
        // WSL's machine runs in another session, so it is a step of its own (F37): asked to shut down,
        // through the desktop shell, as the user. Then whatever the user listed to be started again.
        // The caller runs both once it has let go of mu_ (run_after_blow).
        after->wsl = cfg_.blow_wsl;
        after->restart = cfg_.blow_restart;
    }
    changed(true);
    return r;
}

// Is the process in this daemon's session? False when that cannot be read (it may have exited).
static bool same_session(DWORD pid) {
    DWORD theirs = 0, mine = 0;
    return ProcessIdToSessionId(pid, &theirs) && ProcessIdToSessionId(GetCurrentProcessId(), &mine) && theirs == mine;
}

// The pipe's form: `headroom blow --fire --only-under PID --daemon` (scoped) and `headroom blow
// --fire --yes` (the whole session: it opens the panel and fires nothing). Under mu_; D45's check
// has already been made.
std::string Daemon::op_blow(const Flat& f, DWORD client) {
    const auto refuse = [&](const std::string& why) {
        log_event("blow_refused", Line().u("client", client).s("why", why));
        return Line().b("ok", false).s("error", why).str();
    };
    std::vector<Key> scope;
    const std::string list = f.str("scope");
    for (size_t at = 0; at < list.size();) {
        const size_t comma = list.find(',', at);
        const std::string one = list.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
        at = comma == std::string::npos ? list.size() : comma + 1;
        char* end = nullptr;
        const unsigned long pid = std::strtoul(one.c_str(), &end, 10);
        if (one.empty() || end == nullptr || *end != '\0' || pid == 0) return refuse("the scope is not a list of process ids");
        const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
        if (h == nullptr) return refuse("process " + one + " cannot be opened");
        scope.push_back(Key{static_cast<DWORD>(pid), created_of(h)});
        CloseHandle(h);
    }
    if (scope.empty()) {
        // The whole session is never fired from the command line (the review of the blow's wiring, 2):
        // no look at the caller's ancestry can tell an agent from the user, so `headroom blow
        // --fire --yes` only opens the panel at its question, and a human clicks BLOW NOW. Opening it
        // is harmless on any daemon, so a test's daemon walks every gate here too; the refusal off
        // the default pipe is at the fire itself, in fire_by_hand (the review of the wiring's fixes, E3).
        if (!f.boolean("confirm")) return refuse("the blow of the whole session needs its confirmation (--yes)");
        if (!same_session(client))
            return refuse("the caller is not in this daemon's session: the emergency blow's panel opens only for the user at this desktop");
        if (!cfg_.blow_button) return refuse("the EMERGENCY BLOW button is turned off ([blow] button = false): there is no panel to open");
        if (!ui_on_ || !ui_.tray_shown())
            return refuse("this daemon has no tray, so there is no panel to open: the emergency blow is fired from the panel, by hand");
        std::vector<Rule> rules = cfg_.rules;
        rules.push_back(Rule{"claude code session", Rule::Kind::AncestorPath, L"*\\claude-code\\*\\claude.exe"});
        if (under_harness(client, rules))
            return refuse("the caller runs under a coding-harness session: an agent never opens the emergency blow");
        ui_.show_blow_panel();
        log_event("blow_panel", Line().u("client", client).s("why",
                  "headroom blow --fire --yes: the panel opens at its question, and only pressing and holding BLOW NOW fires it (D61)"));
        return Line().b("ok", true).b("panel", true).str();
    }
    // The scoped form ends trees with the daemon's own rights: only for a client in this session
    // whose token is at least as trusted as the daemon's. An unelevated client ends its own trees
    // itself, in-process (the review of the blow's wiring, 6). A client that has exited is refused.
    if (!same_session(client))
        return refuse("the caller is not in this daemon's session: the daemon ends trees only for the user at this desktop");
    DWORD theirs = 0, mine = 0;
    const HANDLE caller = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, client);
    const bool read = caller != nullptr && process_integrity(caller, theirs) && process_integrity(GetCurrentProcess(), mine);
    if (caller != nullptr) CloseHandle(caller);
    if (!read) return refuse("the caller's integrity level cannot be read (it may have exited)");
    if (theirs < mine)
        return refuse("the caller runs with less integrity than the daemon: it ends its own trees itself, with `headroom blow "
                      "--fire --only-under PID` and no --daemon");
    const std::string why = blow_roots_refused(scope, {client, me_});
    if (!why.empty()) return refuse(why);
    const int max = static_cast<int>(std::clamp<long long>(f.has("max") ? f.i64("max") : 64, 1, 5000));
    const BlowReport r = fire_blow(scope, "headroom blow --fire --only-under --daemon", max);
    return Line()
        .b("ok", true)
        .b("fired", r.fired)
        .i("targets", r.targets)
        .i("ended", r.ended)
        .i("suspended_first", r.suspended_first)
        .i("critical", r.critical)
        .i("could_not", r.could_not)
        .i("passes", r.passes)
        .u("bytes", r.bytes)
        .i("ms", static_cast<long long>(r.seconds * 1000.0))
        .s("stopped", r.refused)
        .str();
}

// The emergency blow by the user's own hands, the whole session: the panel's button after its
// question, or the hotkey's second press (D53). Takes mu_; what follows a fired blow comes back in
// `after`, for the caller to run once the lock is let go (the review of the blow's wiring, 5).
void Daemon::fire_by_hand(const char* how, AfterBlow& after) {
    std::lock_guard<std::mutex> g(mu_);
    // stopping_ is set only after the UI thread has been joined; g_stop is set at once by Quit,
    // --stop and Ctrl+C, so a click queued before them does not fire (the review of the wiring's fixes, B3).
    if (stopping_ || g_stop.load()) {
        log_event("blow_refused", Line().s("by", how).s("why", "the daemon is stopping"));
        return;
    }
    if (!on_default_pipe()) {
        // A test's daemon never ends a session: it fires only inside a scope, which the UI never gives.
        const char* why = "a daemon that is not on the default pipe fires only inside a scope: a test's daemon never ends a session";
        log_event("blow_refused", Line().s("by", how).s("why", why));
        blow_said_ = "the emergency blow was refused: this is a test's daemon";
        blow_said_until_ = now_s() + 30;
        changed(true);
        return;
    }
    // The config in force decides, whatever the UI thread last heard (the review of the blow's wiring, 1 and 4):
    // no key bound, no blow by key; the button turned off, no blow by the panel.
    const bool by_key = std::strstr(how, "hotkey") != nullptr;
    Hotkey bound;
    if (by_key ? !(parse_hotkey(cfg_.hotkey_blow, bound) && bound.vk != 0) : !cfg_.blow_button) {
        log_event("blow_refused", Line().s("by", how).s("why", by_key ? "no blow key is bound in the config in force"
                                                                      : "the EMERGENCY BLOW button is turned off in the config in force"));
        return;
    }
    if (now_s() < blow_quiet_until_) {
        // A press queued while the last blow ran, or made just after it, is not a second blow.
        log_event("blow_refused", Line().s("by", how).s("why", "a blow fired less than 10 s ago"));
        return;
    }
    const BlowReport r = fire_blow({}, how, 0, &after);
    if (r.fired) blow_quiet_until_ = now_s() + 10;
}

// Not under mu_. The tray and the hotkeys are the user's own hands on the governor, so D45's
// question (is the caller inside the bucket?) does not arise for them. One daemon owns them: the
// one on the default pipe, unless --ui or --no-ui says otherwise (D47).
void Daemon::start_ui() {
    const bool wanted = o_.ui == 1 || (o_.ui < 0 && on_default_pipe());
    if (!wanted) return;
    UiHooks h;
    h.turn = [this](const std::vector<int>& steps, int toggles, const char* how) {
        std::lock_guard<std::mutex> g(mu_);
        if (!steps.empty()) set_level(turned(level_, max_level(), steps), 0, how);
        if (toggles % 2 != 0) set_enabled(!enabled_, 0, how);
    };
    h.set_level = [this](int level) {
        std::lock_guard<std::mutex> g(mu_);
        set_level(level, 0, "the tray");
    };
    h.toggle = [this] {
        std::lock_guard<std::mutex> g(mu_);
        set_enabled(!enabled_, 0, "the tray");
    };
    h.tag = [this](DWORD pid, bool heavy, bool remember) {
        Flat f;
        Flat::parse(Line().s("target", std::to_string(pid)).s("class", heavy ? "heavy" : "protect").b("remember", remember).str(), f);
        std::lock_guard<std::mutex> g(mu_);
        op_tag(f, 0);
    };
    h.quit = [this] {
        std::lock_guard<std::mutex> g(mu_);
        stop_why_ = "Quit, from the tray";
        g_stop.store(true);
    };
    h.config_file = [] { return ensure_config_file(); };
    h.log = [](const char* event, const std::string& detail) { log_event(event, Line().s("detail", detail)); };
    // The emergency blow, by the user's own hands: the panel's button after its one confirmation,
    // or the hotkey's second press (D53). The whole session; the UI has already asked.
    h.blow = [this](const char* how) {
        AfterBlow after;
        fire_by_hand(how, after);
        // WSL and the restart list after the lock is let go, and off this UI thread (the review of the blow's wiring, 5).
        // Tracked, not detached: the exit waits for it (D4). Only this UI thread starts it, and the exit
        // looks at it only after the UI thread is joined.
        if (after.empty()) return;
        if (after_thread_.joinable()) {
            if (!after_state_->done.load()) {
                log_event("blow_after_skipped", Line().s("why", "the last blow's steps after it are still running"));
                return;
            }
            after_thread_.join();
        }
        auto st = std::make_shared<AfterState>();
        st->done.store(false);
        after_state_ = st;
        after_steps_ = (after.wsl ? 1 : 0) + static_cast<int>(after.restart.size());
        after_thread_ = std::thread([st, after] { run_after_blow(after, st->step, st->done); });  // holds st, not the daemon
    };
    h.blow_look = [this] { return blow_look(); };
    UiConfig c;
    {
        std::lock_guard<std::mutex> g(mu_);
        c = ui_config();
    }
    const bool ok = ui_.start(c, std::move(h));
    std::lock_guard<std::mutex> g(mu_);
    ui_on_ = ok;
    if (!ok) {
        std::fprintf(stderr, "headroom daemon: the tray and the hotkeys could not be started; the CLI still works\n");
        log_event("ui_failed", Line().s("why", "the UI thread could not make its window; the daemon runs without tray, flyout and hotkeys"));
        return;
    }
    std::fprintf(stderr, "headroom daemon: tray %s, flyout %s; hotkeys: %s\n", c.tray ? "on" : "off", c.flyout ? "on" : "off",
                 ui_.hotkeys().c_str());
    changed();
}

int Daemon::run() {
    read_topology(topo_);
    full_ = topo_.all;
    const std::vector<FrozenRecord> stuck = recover(full_);
    if (o_.raise) SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);  // §13.1

    // Scripted sensors, for quiet tests of the two ladders: a file stands in for the machine's
    // memory counters, or for its volumes' free space. And a shift, for the test under real
    // pressure (tests/pressure.ps1): a number of bytes taken off the real available reading, so
    // that a small eater crosses the ladder's lines while the machine itself stays roomy. A
    // scripted memory file wins over the shift. Never for the daemon on the default pipe, which
    // is the one the user runs.
    if (!on_default_pipe()) {
        test_memory_ = env_text(L"HEADROOM_TEST_MEMORY");
        test_disk_ = env_text(L"HEADROOM_TEST_DISK");
        test_foreground_ = env_text(L"HEADROOM_TEST_FOREGROUND");  // a file with the PID that "owns the foreground window"
        test_hold_ = env_text(L"HEADROOM_TEST_TICK_HOLD");         // a file with milliseconds to hold the lock at each reading
        const std::wstring shift = env_text(L"HEADROOM_TEST_MEMORY_SHIFT");
        if (!shift.empty() && !parse_byte_count(shift, test_memory_shift_)) {
            test_memory_shift_ = 0;
            std::fprintf(stderr, "headroom daemon: HEADROOM_TEST_MEMORY_SHIFT is not a number of bytes; it is ignored\n");
        }
        // Every knob in use is said, on the console and in the log: a daemon that reads its
        // foreground from a file or holds its own lock must not look like an ordinary one
        // (problem 4 of the review of stage 2's fixes: two of them were announced nowhere).
        if (!test_memory_.empty() || !test_disk_.empty() || test_memory_shift_ != 0 || !test_foreground_.empty() || !test_hold_.empty()) {
            std::fprintf(stderr,
                         "headroom daemon: SCRIPTED SENSORS (a test): memory from \"%s\", free space from \"%s\", %llu bytes taken off "
                         "the available memory, the foreground from \"%s\", a hold on the lock from \"%s\"\n",
                         utf8(test_memory_).c_str(), utf8(test_disk_).c_str(), static_cast<unsigned long long>(test_memory_shift_),
                         utf8(test_foreground_).c_str(), utf8(test_hold_).c_str());
            log_event("scripted_sensors", Line()
                                              .s("memory", utf8(test_memory_))
                                              .s("disk", utf8(test_disk_))
                                              .u("memory_shift", test_memory_shift_)
                                              .s("foreground", utf8(test_foreground_))
                                              .s("tick_hold", utf8(test_hold_))
                                              .s("why", "a HEADROOM_TEST_ variable is set and this daemon is not on the default pipe: a test"));
        }
    }

    // The settings: the config file over the defaults; then what the last run left of the knob
    // and the on/off state, which the user sets while it runs and the config only starts.
    Settings loaded;
    std::vector<std::string> warnings;
    std::string cfg_err;
    const bool cfg_ok = load_settings(loaded, warnings, cfg_err);
    cfg_stamp_ = config_stamp();
    if (!cfg_ok) cfg_error_ = cfg_err;
    Journal last;
    const bool had = journal_read(last) && last.has_state;
    bool first_write = false;
    {
        std::lock_guard<std::mutex> g(mu_);
        apply_settings(loaded, true, warnings);
        level_ = std::clamp(o_.level >= 0 ? o_.level : had ? last.level : cfg_.level, 0, max_level());
        enabled_ = had ? last.enabled : cfg_.enabled;
        j_ = Journal{};
        j_.daemon_pid = me_;
        j_.daemon_created = created_of(GetCurrentProcess());
        j_.clean = false;
        j_.level = level_;
        j_.enabled = enabled_;
        j_.note = "running";
        // What the last run left suspended and could not resume is this daemon's to keep trying.
        freezer_.inherit(stuck);
        j_.frozen = freezer_.records();
        first_write = journal_write(j_);
    }
    if (!first_write) {
        std::fprintf(stderr, "headroom daemon: the journal cannot be written in %s. Without it nothing could be undone after a "
                     "crash, so the daemon does not start (invariant 2). Wrapped commands still run, on their own.\n",
                     utf8(state_dir()).c_str());
        log_event("journal_failed", Line().s("state", utf8(state_dir())).s("why",
                  "the first journal write failed: the daemon does not start"));
        return 2;
    }
    if (o_.guard) {
        DWORD error = 0;
        if (start_guard(j_, guard_, error)) {
            j_.guard_pid = guard_.dwProcessId;
            j_.guard_created = created_of(guard_.hProcess);
            journal_write(j_);
        } else {
            std::fprintf(stderr, "headroom daemon: the guard could not start (%lu); trying again shortly\n", error);
            log_event("guard_failed", Line().u("error", error).s("why", "the guard could not be started; the daemon tries again"));
        }
    }
    {
        std::lock_guard<std::mutex> g(mu_);
        fence_ = mask_at(level_);
        trees_.set_fence(fence_);
        trees_.set_log([](const char* e, Line l) { log_event(e, std::move(l)); });
        actuator_.set_log([](const char* e, Line l) { log_event(e, std::move(l)); });
        freezer_.set_log([](const char* e, Line l) { log_event(e, std::move(l)); });
        actuator_.set_scope(scope_);
    }

    std::thread port_thread([this] {
        for (;;) {
            DWORD msg = 0;
            ULONG_PTR key = 0;
            LPOVERLAPPED ov = nullptr;
            const BOOL ok = GetQueuedCompletionStatus(port_, &msg, &key, &ov, INFINITE);
            if ((!ok && ov == nullptr) || key == 0) break;  // key 0 is the daemon's own stop message
            std::vector<Key> ended;
            std::lock_guard<std::mutex> g(mu_);
            trees_.on_port(msg, key, static_cast<DWORD>(reinterpret_cast<ULONG_PTR>(ov)), ended);
            if (!ended.empty()) {
                for (const Key& root : ended) freezer_.thaw(root, "its tree ended");  // nothing left to resume: the ledger forgets it
                save();               // the journal no longer lists the tree ...
                trees_.drop_ended();  // ... and only then the guard's handle to it is closed
                changed();
            }
        }
    });

    PipeServer server;
    std::string err;
    const bool serving = server.start([this](const std::string& req, DWORD client) { return handle(req, client); }, err);
    if (!serving) {
        std::fprintf(stderr, "headroom daemon: %s\n", err.c_str());
        g_stop.store(true);
    } else {
        std::fprintf(stderr, "headroom daemon: pid %lu, %s, level %d, fence %s, %s priority; pipe %s; state %s; guard %lu\n", me_,
                     enabled_ ? "on" : "OFF", level_, hexmask(fence_).c_str(), o_.raise ? "High" : "Normal",
                     utf8(pipe_name()).c_str(), utf8(state_dir()).c_str(), guard_.dwProcessId);
        std::string scope_text;
        for (const Key& k : scope_) scope_text += (scope_text.empty() ? "" : ",") + std::to_string(k.pid);
        log_event("daemon_start", Line()
                                      .u("daemon", me_)
                                      .b("enabled", enabled_)
                                      .i("level", level_)
                                      .s("fence", hexmask(fence_))
                                      .s("priority", o_.raise ? "High" : "Normal")
                                      .b("away_mode", o_.away)
                                      .s("pipe", utf8(pipe_name()))
                                      .u("guard", guard_.dwProcessId)
                                      .b("acting", acting())
                                      .s("act_only_under", scope_text)
                                      .s("config", utf8(config_path()))
                                      .u("rules", cfg_.rules.size()));
        if (!cfg_ok) {
            std::fprintf(stderr, "headroom daemon: config refused, running on the defaults: %s\n", cfg_err.c_str());
            log_event("config_refused", Line().s("error", cfg_err).s("why", "the config cannot be used; the defaults are in force"));
        }
        for (const std::string& w : warnings) {
            std::fprintf(stderr, "headroom daemon: config warning: %s\n", w.c_str());
            log_event("config_warning", Line().s("warning", w));
        }
        if (acting())
            std::fprintf(stderr, "headroom daemon: acting on what the classifier calls heavy%s%s\n",
                         scope_.empty() ? "" : ", only under ", scope_text.c_str());
    }
    if (serving) start_ui();

    Audio audio;
    const bool audio_ok = audio.start();
    LockTracker lock;
    std::vector<DWORD> audio_pids;
    const double t0 = now_s();
    double next_snapshot = 0;
    std::string stop_why = serving ? "Ctrl+C, Ctrl+Break or the console closing" : "the pipe could not be served: " + err;
    for (int tick = 0; !g_stop.load(); ++tick) {
        const double now = now_s() - t0;
        if (o_.seconds > 0 && now >= o_.seconds) {
            stop_why = "--seconds " + std::to_string(static_cast<long long>(o_.seconds)) + " elapsed";
            break;
        }
        Focus fc = read_focus();
        if (!test_foreground_.empty()) {
            // A test's foreground: the PID in the file is the process that "owns the foreground
            // window"; an empty or missing file means none. The real foreground is not used then.
            std::string text;
            std::wstring digits;
            uint64_t named = 0;
            fc.fg_pid = 0;
            if (read_small_file(test_foreground_, text)) {
                for (const char ch : text) {
                    if (ch >= '0' && ch <= '9')
                        digits += static_cast<wchar_t>(ch);
                    else if (!digits.empty())
                        break;
                }
                if (parse_byte_count(digits, named)) fc.fg_pid = static_cast<DWORD>(named);
            }
        }
        const bool lk = lock.update(fc);
        if (audio_ok && tick % 2 == 0) audio.active_pids(audio_pids);
        int tick_ms = 500;
        bool governing = false;
        {
            std::lock_guard<std::mutex> g(mu_);
            now_ = now;
            governing = enabled_;
            tick_ms = o_.tick_ms > 0 ? o_.tick_ms : cfg_.tick_ms;
            const bool want_away = o_.away && !fullscreen_or_presentation(fc.notification) &&
                                   (lk || (fc.idle_ms >= static_cast<DWORD>(cfg_.away_idle_s * 1000.0) && audio_pids.empty()));
            locked_ = lk;
            if (want_away != away_) {
                away_ = want_away;
                apply_fence();
                save();
                std::fprintf(stderr, "headroom daemon: %s; fence %s\n", away_ ? "away" : "back", hexmask(fence_).c_str());
                log_event(away_ ? "away" : "back",
                          Line()
                              .s("fence", hexmask(fence_))
                              .u("trees", trees_.size())
                              .s("why", !away_ ? "the user is back: the knob's level again (7)"
                                        : lk   ? "the session is locked (7, D26): level 0"
                                               : "no input for the away time and no audio (7): level 0"));
                changed();
            }
            trees_.update_exemptions(lk ? 0 : fc.fg_pid, audio_pids, now, cfg_.foreground_grace_s, cfg_.audio_grace_s, full_,
                                     !enabled_);
            // A paused tree the user turns to is resumed: a suspension is a limit too (6.6).
            bool thawed = false;
            for (const Key& group : freezer_.groups()) {
                if (!trees_.is_exempt(group)) continue;
                freezer_.thaw(group, "its tree owns the foreground window or an audio session (6.6)");
                thawed = true;
            }
            if (thawed) {
                save();
                changed();
            }
        }
        bool snapped = false;
        if (now >= next_snapshot) {
            next_snapshot = now + cfg_.snapshot_ms / 1000.0;
            reload_config();
            if (acting() && governing) act_tick(now, fc, lk, audio_pids);
            resources_tick(now, lk ? 0 : fc.fg_pid);
            snapped = true;
        }
        memory_tick(now, snapped);  // every tick, not every snapshot: a pause decided within a tick or two (D59)
        watch_guard(now);
        server.unstick(2000);  // a client that stopped mid-call (suspended, say) does not hold the pipe for good
        for (int slept = 0; slept < tick_ms && !g_stop.load(); slept += 50) Sleep(50);
    }

    // The UI goes first, so no hotkey or menu acts on a daemon that is leaving. Its thread may be
    // waiting for the lock inside a hook, so it is stopped with the lock released.
    {
        std::lock_guard<std::mutex> g(mu_);
        ui_on_ = false;
    }
    ui_.stop();
    // What follows a fired blow (WSL, the restart list) gets 5 s to finish; what is left is cut, and
    // said (the review of the wiring's fixes, D4). The UI thread that starts it has been joined above.
    if (after_thread_.joinable()) {
        for (int waited = 0; waited < 50 && !after_state_->done.load(); ++waited) Sleep(100);
        if (after_state_->done.load()) {
            after_thread_.join();
        } else {
            log_event("blow_after_cut", Line().i("step", after_state_->step.load()).i("steps", after_steps_).s("why",
                      "the daemon is leaving: the steps after the blow were cut after waiting 5 s"));
            after_thread_.detach();  // the process ends; it cannot be joined while Explorer hangs
        }
    }
    {
        std::lock_guard<std::mutex> g(mu_);
        if (!stop_why_.empty()) stop_why = stop_why_;
        stopping_ = true;  // from here every request but a status read is refused (handle())
        const size_t n = trees_.size(), procs = actuator_.size(), frozen = freezer_.size();
        freezer_.thaw_all("the daemon is stopping");
        trees_.restore_all(full_);
        actuator_.restore_all("the daemon is stopping");
        j_.trees.clear();
        j_.procs.clear();
        j_.frozen = freezer_.records();  // empty, unless a process is there and would not resume
        j_.clean = j_.frozen.empty();
        j_.note = "clean exit";
        j_.level = level_;
        j_.enabled = enabled_;
        bool written = journal_write(j_);
        for (int tries = 0; !written && tries < 5; ++tries) {
            Sleep(50);
            written = journal_write(j_);
        }
        if (!written)
            log_event("journal_failed", Line().s("why", "the last journal write failed: the journal still lists what has "
                                                        "already been put back, and the guard goes over it once more"));
        log_event("daemon_stop", Line()
                                     .u("daemon", me_)
                                     .u("trees_restored", n)
                                     .u("processes_restored", procs)
                                     .u("resumed", frozen)
                                     .s("why", stop_why));
    }
    SetEvent(g_restored);  // a console being closed may end the process from here on
    // For tests only (never on the default pipe): keep serving the pipe for a while after the
    // restore, so a request that arrives in that window can be seen to be refused.
    if (const DWORD hold = test_ms(L"HEADROOM_TEST_STOP_HOLD_MS")) Sleep(hold);
    server.stop();
    PostQueuedCompletionStatus(port_, 0, 0, nullptr);
    port_thread.join();
    CloseHandle(port_);
    audio.stop();
    if (guard_.hProcess != nullptr) {
        WaitForSingleObject(guard_.hProcess, 3000);  // it sees the clean journal and leaves
        CloseHandle(guard_.hProcess);
    }
    std::fprintf(stderr, "headroom daemon: stopped; every tree restored\n");
    return serving ? 0 : 2;
}

// One request to the daemon, its answer parsed; prints the reason and returns false when there is
// no daemon or it says no.
bool ask(const Line& req, Flat& f) {
    std::string reply;
    if (pipe_call(req.str(), reply, 3000) != Call::Ok) {
        std::fprintf(stderr, "headroom: no daemon is running\n");
        return false;
    }
    if (!Flat::parse(reply, f) || !f.boolean("ok")) {
        std::fprintf(stderr, "headroom: %s\n", f.has("error") ? f.str("error").c_str() : reply.c_str());
        return false;
    }
    return true;
}

}  // namespace

int cmd_daemon(int argc, char** argv) {
    if (argc == 3 && std::string(argv[2]) == "--stop") {
        // Asks the running daemon to exit cleanly, and waits until it has: its pipe is gone.
        Flat f;
        if (!ask(Line().s("op", "quit"), f)) return 2;
        for (int waited = 0; waited < 8000; waited += 100) {
            Sleep(100);
            std::string reply;
            if (pipe_call(Line().s("op", "ping").str(), reply, 200) == Call::NoServer) {
                std::printf("daemon %s stopped; everything it changed is restored\n", f.str("daemon").c_str());
                return 0;
            }
        }
        std::fprintf(stderr, "headroom: daemon %s was asked to stop and still answers after 8 s\n", f.str("daemon").c_str());
        return 2;
    }
    Options o;
    if (!parse(argc, argv, o)) {
        std::fputs(kUsage, stderr);
        return 1;
    }
    // The scope names processes by PID and creation time, read now, so a PID reused later is not it.
    std::vector<Key> scope;
    for (const DWORD pid : o.act_under) {
        const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        const uint64_t created = h != nullptr ? created_of(h) : 0;
        if (h != nullptr) CloseHandle(h);
        if (created == 0) {
            std::fprintf(stderr, "headroom daemon: --act-only-under %lu: no such process\n", pid);
            return 1;
        }
        scope.push_back(Key{pid, created});
    }
    const HANDLE single = CreateMutexW(nullptr, FALSE, mutex_name().c_str());
    if (single == nullptr || GetLastError() == ERROR_ALREADY_EXISTS) {
        std::fprintf(stderr, "headroom daemon: one is already running on %s\n", utf8(pipe_name()).c_str());
        if (single != nullptr) CloseHandle(single);
        return 2;
    }
    const HANDLE folder = CreateMutexW(nullptr, FALSE, state_mutex_name().c_str());
    if (folder == nullptr || GetLastError() == ERROR_ALREADY_EXISTS) {
        std::fprintf(stderr, "headroom daemon: another daemon already uses the state folder %s (it runs on another pipe); "
                     "give this one a HEADROOM_STATE of its own\n", utf8(state_dir()).c_str());
        if (folder != nullptr) CloseHandle(folder);
        CloseHandle(single);
        return 2;
    }
    g_restored = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    SetConsoleCtrlHandler(on_ctrl, TRUE);
    Daemon d(o, std::move(scope));
    const int rc = d.run();
    CloseHandle(folder);
    CloseHandle(single);
    return rc;
}

int cmd_guard(int argc, char** argv) {
    DWORD pid = 0;
    uint64_t created = 0;
    for (int i = 2; i + 1 < argc; i += 2) {
        const std::string a = argv[i];
        if (a == "--daemon")
            pid = static_cast<DWORD>(std::strtoul(argv[i + 1], nullptr, 10));
        else if (a == "--created")
            created = std::strtoull(argv[i + 1], nullptr, 10);
    }
    const HANDLE d = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (d == nullptr || created_of(d) != created) {
        if (d != nullptr) CloseHandle(d);
        return 2;  // not the daemon that started it
    }
    Topology topo;
    read_topology(topo);
    const DWORD self = GetCurrentProcessId();
    // The handles the daemon gave this guard are the daemon's to manage (it closes each when its tree
    // ends); the guard reads their values from the journal and never closes one. It opens a job by
    // name itself, and closes it again, only while the journal does not list a handle of its own for
    // that tree: a replacement guard's first moments (D37), or a hand-over that failed. That way no
    // listed job is ever without a handle outside the daemon (F14).
    std::unordered_map<std::wstring, HANDLE> opened;
    const auto sync = [&](const Journal& j) {  // true once every listed tree has this guard's own handle
        const bool mine = j.guard_pid == self;
        std::unordered_set<std::wstring> need;
        for (const TreeRecord& t : j.trees)
            if (!mine || t.guard_handle == 0) need.insert(t.job);
        for (auto it = opened.begin(); it != opened.end();) {
            if (need.count(it->first) == 0) {
                CloseHandle(it->second);
                it = opened.erase(it);
            } else {
                ++it;
            }
        }
        for (const std::wstring& name : need)
            if (opened.count(name) == 0)
                if (const HANDLE h = OpenJobObjectW(JOB_OBJECT_QUERY | JOB_OBJECT_SET_ATTRIBUTES, FALSE, name.c_str()))
                    opened[name] = h;
        return mine && need.empty();
    };
    for (;;) {
        Journal j;
        if (journal_read(j) && sync(j)) {
            // Nothing to poll for: every new tree's handle arrives before its process is in the job.
            // The first version read the journal every 200 ms, about 0.17% of one core (F29).
            WaitForSingleObject(d, INFINITE);
            break;
        }
        if (WaitForSingleObject(d, 200) == WAIT_OBJECT_0) break;
    }
    CloseHandle(d);
    // For tests only (never on the default pipe): a guard that is slow to begin, so that a daemon
    // started meanwhile can be seen to wait for it.
    if (const DWORD hold = test_ms(L"HEADROOM_TEST_GUARD_HOLD_MS")) Sleep(hold);
    // The journal as the daemon left it. A read can meet the instant a write replaces the file, so
    // it is tried a few times before the guard gives up on it.
    Journal j;
    bool have = false;
    for (int tries = 0; tries < 20 && !(have = journal_read(j)); ++tries) Sleep(25);
    if (have && (j.clean || j.daemon_pid != pid || j.daemon_created != created)) {
        // Clean: the daemon restored everything itself. Another daemon's journal: a new daemon has
        // already recovered this one's work and begun its own, which is not this guard's to touch.
        for (auto& [name, h] : opened) CloseHandle(h);
        return 0;
    }
    // The daemon died. First, nothing stays suspended (invariant 2); then lift every fence and
    // restore every original it set (D19, D22).
    int resumed = 0;
    const std::vector<FrozenRecord> stuck = thaw_listed(j, "the daemon died; its guard resumed the process (invariant 2)", resumed);
    int restored = 0, unreachable = 0;
    for (const TreeRecord& t : j.trees) {
        HANDLE h = nullptr;
        bool close_after = false;
        const HANDLE given = reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(t.guard_handle));
        if (j.guard_pid == self && t.guard_handle != 0 && is_job_handle(given)) {
            h = given;
        } else if (const auto it = opened.find(t.job); it != opened.end()) {
            h = it->second;
        } else if ((h = OpenJobObjectW(JOB_OBJECT_QUERY | JOB_OBJECT_SET_ATTRIBUTES, FALSE, t.job.c_str())) != nullptr) {
            close_after = true;
        }
        if (h == nullptr) {
            ++unreachable;
            log_event("unreachable", Line().u("root", t.root.pid).s("job", utf8(t.job)).s("why",
                      "the daemon died and no handle to this job was left (F14)"));
            continue;
        }
        const int n = restore_job(h, t, topo.all);
        if (close_after) CloseHandle(h);
        ++restored;
        log_event("restore", Line().u("root", t.root.pid).s("job", utf8(t.job)).i("members_restored", n).s("why",
                  "the daemon died; its guard restored the tree (D19)"));
    }
    for (auto& [name, h] : opened) CloseHandle(h);
    // The processes it demoted without starting them (stage 1b): compare, then put back. They need
    // no handle kept in advance: each is found again by PID and creation time.
    int procs_back = 0;
    for (const ProcRecord& p : j.procs) {
        const bool back = restore_process(p);
        if (back) ++procs_back;
        log_event("restore", Line().u("pid", p.key.pid).b("restored", back).s("why",
                  "the daemon died; its guard put the process back (D19)"));
    }
    if (have) {
        const size_t procs = j.procs.size(), frozen = j.frozen.size();
        j.clean = stuck.empty();  // a process that would not resume keeps its record, for the next daemon
        j.trees.clear();
        j.procs.clear();
        j.frozen = stuck;
        j.note = "restored by the guard after the daemon died: " + std::to_string(resumed) + " of " + std::to_string(frozen) +
                 " suspended process(es) resumed, " + std::to_string(restored) + " tree(s), " + std::to_string(unreachable) +
                 " unreachable, " + std::to_string(procs_back) + " of " + std::to_string(procs) + " demoted process(es) put back";
        // If a new daemon has begun its own journal meanwhile, that one is not this guard's to replace.
        Journal now;
        if (!journal_read(now) || (now.daemon_pid == pid && now.daemon_created == created)) journal_write(j);
        log_event("guard_restore", Line().u("daemon", pid).i("restored", restored).i("unreachable", unreachable)
                                       .u("processes", procs).i("processes_back", procs_back)
                                       .u("suspended", frozen).i("resumed", resumed)
                                       .s("why", "the daemon died without a clean exit"));
    }
    return 0;
}

int cmd_status(int argc, char** argv) {
    const bool json = argc >= 3 && std::string(argv[2]) == "--json";
    std::string reply;
    const Call r = pipe_call(Line().s("op", json ? "status" : "status_text").str(), reply, 2000);
    if (r != Call::Ok) {
        if (json)
            std::puts("{\"ok\":false,\"error\":\"no daemon\"}");
        else
            std::fprintf(stderr, "headroom: no daemon is running (%s)\n", r == Call::NoServer ? "no pipe" : "no answer");
        return 2;
    }
    if (json) {
        std::puts(reply.c_str());
        return 0;
    }
    Flat f;
    std::puts(Flat::parse(reply, f) ? f.str("text").c_str() : reply.c_str());
    return 0;
}

int cmd_level(int argc, char** argv) {
    if (argc < 3) {
        std::fputs("usage: headroom level <0..4> | up | down\n", stderr);
        return 1;
    }
    const std::string a = argv[2];
    Line req;
    req.s("op", "level");
    if (a == "up") {
        req.i("delta", 1);
    } else if (a == "down") {
        req.i("delta", -1);
    } else if (all_digits(a) && a.size() < 3) {
        req.i("value", std::atoi(a.c_str()));
    } else {
        std::fputs("usage: headroom level <0..4> | up | down\n", stderr);
        return 1;
    }
    Flat f;
    if (!ask(req, f)) return 2;
    std::printf("level %lld, fence %s%s%s\n", f.i64("level"), f.str("fence").c_str(),
                f.boolean("away") ? " (away: level 0 until you are back)" : "",
                f.boolean("enabled", true) ? "" : " (the governor is off: no limits until it is on)");
    return 0;
}

// `headroom toggle`, `headroom pause [PID]`, `headroom resume [PID | --all]`. With no argument they
// turn the governor itself (§6.7); with a process, `pause` suspends the tree `headroom run` started
// that holds it, and `resume` lets it go on.
int cmd_power(int argc, char** argv) {
    const std::string verb = argv[1];
    const std::string a = argc >= 3 ? argv[2] : "";
    const char* usage = "usage: headroom toggle\n"
                        "       headroom pause            turn the governor off: every limit lifted, everything suspended resumed\n"
                        "       headroom pause PID        suspend the tree `headroom run` started that holds the process\n"
                        "       headroom resume           turn the governor back on\n"
                        "       headroom resume PID | --all   let a paused tree, or every one, go on\n";
    if (argc > 3 || (verb == "toggle" && argc > 2) || (!a.empty() && !all_digits(a) && !(verb == "resume" && a == "--all"))) {
        std::fputs(usage, stderr);
        return 1;
    }
    Flat f;
    if (a.empty()) {
        if (!ask(Line().s("op", "enable").s("value", verb == "toggle" ? "toggle" : verb == "pause" ? "off" : "on"), f)) return 2;
        std::printf("the governor is %s (level %lld, fence %s)\n", f.boolean("enabled") ? "on" : "off: no limits until it is on again",
                    f.i64("level"), f.str("fence").c_str());
        return 0;
    }
    Line req;
    req.s("op", verb);
    if (a == "--all")
        req.b("all", true);
    else
        req.u("pid", std::strtoul(a.c_str(), nullptr, 10));
    if (!ask(req, f)) return 2;
    if (verb == "pause")
        std::printf("tree %s: %lld process(es) suspended%s; `headroom resume %s` lets it go on\n", f.str("root").c_str(),
                    f.i64("suspended"), f.boolean("already") ? " (it was paused already)" : "", a.c_str());
    else if (a == "--all")
        std::printf("%s paused tree(s): %lld process(es) resumed\n", f.str("trees").c_str(), f.i64("resumed"));
    else
        std::printf("tree %s: %lld process(es) resumed\n", f.str("root").c_str(), f.i64("resumed"));
    return 0;
}

int cmd_tag(int argc, char** argv) {
    Flat f;
    if (argc == 2) {
        if (!ask(Line().s("op", "tags"), f)) return 2;
        if (f.i64("count") == 0)
            std::printf("no tags%s\n", f.boolean("acting") ? "" : " (and the daemon is not acting on processes it did not start)");
        else
            std::printf("%s\n", f.str("list").c_str());
        return 0;
    }
    const std::string cls = argc >= 4 ? argv[3] : "";
    const bool remember = argc == 5 && std::string(argv[4]) == "--remember";
    if (argc < 4 || argc > 5 || (argc == 5 && !remember) || (cls != "heavy" && cls != "protect" && cls != "neutral")) {
        std::fputs("usage: headroom tag                                    the tags in force\n"
                   "       headroom tag <pid|image|path> heavy|protect|neutral [--remember]\n"
                   "  heavy: into the bucket, with what it starts. protect: never demoted. neutral: take the tag off.\n"
                   "  A pid tags that process and its descendants; a name or a path pattern tags every match.\n"
                   "  --remember writes a rule to remembered.toml (for a pid, by its program's path).\n", stderr);
        return 1;
    }
    if (!ask(Line().s("op", "tag").s("target", argv[2]).s("class", cls).b("remember", remember), f)) return 2;
    std::printf("%s is tagged %s; %lld tag(s) in force%s%s\n", argv[2], cls.c_str(), f.i64("tags"), f.str("note").empty() ? "" : "; ",
                f.str("note").c_str());
    return 0;
}

}  // namespace headroom
