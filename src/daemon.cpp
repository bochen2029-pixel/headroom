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
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "act.h"
#include "audio.h"
#include "classify.h"
#include "config.h"
#include "flatjson.h"
#include "focus.h"
#include "freeze.h"
#include "identity.h"
#include "log.h"
#include "pipe.h"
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
    "  processes, for tests on a stand-in.\n"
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
    if (!o.act && (!o.act_under.empty() || o.busy_min >= 0)) return false;  // they only mean something with --act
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
    FILETIME now{};
    GetSystemTimePreciseAsFileTime(&now);
    rc.age = ft64(now) > p.key.created ? ft64(now) - p.key.created : 0;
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
    std::string op_resume(const Flat& f, DWORD client);
    std::string op_tag(const Flat& f, DWORD client);
    std::string handle(const std::string& req, DWORD client);  // takes mu_ itself

    // Not under mu_: they take it for the part that changes state.
    void reload_config();
    void act_tick(double now, const Focus& fc, bool lk, const std::vector<DWORD>& audio_pids);
    void watch_guard(double now);
    void start_ui();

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
    if (!acting() && actuator_.size() != 0) {
        actuator_.restore_all("acting on other processes was turned off in the config");
        save();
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
    if (ui_on_ && (cfg_.tray != old.tray || cfg_.flyout != old.flyout || cfg_.flyout_ms != old.flyout_ms ||
                   cfg_.hotkey_up != old.hotkey_up || cfg_.hotkey_down != old.hotkey_down || cfg_.hotkey_toggle != old.hotkey_toggle))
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
    if (!cfg_error_.empty()) text += "; CONFIG REFUSED: " + cfg_error_;
    if (!journal_ok_) text += "; THE JOURNAL CANNOT BE WRITTEN: nothing more is restricted until it can";
    return text;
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
           json_escape(ui_on_ ? ui_.hotkeys() : std::string()) + "\",\"trees\":" + trees_.status_json() + "}";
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
                           .s("why", enabled_ ? "headroom run started it (6.1): its own tree job, under the fence"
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
    if (!trees_.find_by_pid(pid, root) || !freezer_.is_frozen(root))
        return Line().b("ok", false).s("error", "process " + std::to_string(pid) + " is not in a paused tree").str();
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
            .str();
    if (op == "run") return op_run(f, client);
    if (op == "status") return status_json();
    if (op == "status_text") return Line().b("ok", true).s("text", status_text()).str();
    if (op == "tags") return tags_json();
    if (op != "level" && op != "enable" && op != "pause" && op != "resume" && op != "tag" && op != "quit")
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
    c.log_path = state_dir() + L"\\log.jsonl";
    return c;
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
        const Focus fc = read_focus();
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
        if (now >= next_snapshot) {
            next_snapshot = now + cfg_.snapshot_ms / 1000.0;
            reload_config();
            if (acting() && governing) act_tick(now, fc, lk, audio_pids);
        }
        watch_guard(now);
        for (int slept = 0; slept < tick_ms && !g_stop.load(); slept += 50) Sleep(50);
    }

    // The UI goes first, so no hotkey or menu acts on a daemon that is leaving. Its thread may be
    // waiting for the lock inside a hook, so it is stopped with the lock released.
    {
        std::lock_guard<std::mutex> g(mu_);
        ui_on_ = false;
    }
    ui_.stop();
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
