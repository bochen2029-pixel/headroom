// headroom · blow.h — the emergency blow (D52): what it would end, and what it never ends.
//
// One red control for a machine that has slowed to a crawl: everything in the user's session is
// ended at once, WSL included, and the desktop is left standing, as after a fresh logon. Unsaved
// work is lost; that is the price of having the machine back at once.
//
// This module is the part that decides what goes. It is pure, it is tested on made-up process
// tables, and it ends nothing: `headroom blow --list` shows the plan for the live machine. Firing
// it (suspend everything, then end it, in passes) is built after stage 2, and only the user's own
// hands will reach it: never the ladder (invariant 7), never a process in the bucket (D45).
//
// What survives, asked in this order:
//   1. what cannot be opened, and whatever runs as another user or in another session (D16): the
//      system, services, the window manager, security software, WSL's virtual machine;
//   2. headroom itself;
//   3. the desktop: the shell and what it needs to take a click and a key (desktop_images()).
//      That list is not the user's to clear: without it there is no desktop to come back to;
//   4. what is outside the scope, when one is given (tests: only what descends from stand-ins);
//   5. the user's exemption list, `[blow] keep`: programs by image name or by path pattern. It
//      names programs, not trees: what a kept program started is ended unless it is listed too.
// Everything else in the session is ended.
#pragma once
#include "classify.h"
#include "freeze.h"

#include <functional>
#include <string>
#include <vector>

namespace headroom {

// Hosting: it holds the console a kept program runs in (a terminal owns the pseudoconsole of what
// runs inside it, so ending the terminal ends them). Working: a tool that must not be cut off
// half-way, because what it leaves behind is worse than lost work (a disk or an image half written).
enum class Fate { End, NotOpenable, OtherUser, OtherSession, Headroom, Desktop, OutOfScope, Listed, Hosting, Working };
const char* fate_text(Fate f);

// Image names of the desktop itself. Never ended, whatever the exemption list says.
const std::vector<const wchar_t*>& desktop_images();

struct BlowRules {
    std::vector<std::wstring> keep;  // image-name globs; a pattern with a path separator is matched against the full path
    std::vector<Key> scope;          // empty: the whole session
    std::vector<DWORD> own;          // headroom's own processes by PID: the daemon, its guard, the one that asks
    std::wstring windows_dir;        // where Windows lives; empty: asked of the system (the selftest gives one)
};

// One fate per process, in the table's order.
std::vector<Fate> blow_plan(const std::vector<View>& procs, const BlowRules& rules);

// ---- firing
//
// The engine: it reads the machine, plans, suspends every process it is about to end (so the
// load stops at once and nothing can start a replacement), ends them, and reads again, until a
// reading finds nothing left or it has gone round a few times. What it suspends is listed in the
// ledger and the journal first, like every suspension (D20); if the journal cannot be written it
// skips the suspending and ends them all the same (D50). Whatever could not be ended is resumed
// and named. A process Windows marks critical is never ended: ending one stops the machine.
//
// In this build nothing calls it for the whole session: only a scoped blow can be fired
// (`headroom blow --fire --only-under PID`, which is "end this tree"), and the selftest fires it
// on a tree of its own. Three things, each on its own, keep a scoped blow inside its scope:
//   1. the extent is said outright, and an empty scope is refused, never read as "everything";
//   2. every process the plan names is checked again, by walking up from it to a scope root (the
//      same parent links, read the other way: a guard against a mistake in the plan, not against
//      a wrong link, which the table's own strict parent test is there for);
//   3. a limit on how many processes it may name in all, over every pass: above it at the first
//      reading nothing is touched, and above it later it stops there.
//
// One handle per target (the review of the blow's engine): each process to be ended is opened once,
// when it is first seen, with every right the blow needs, and its creation time is checked on that
// handle. It is suspended, ended and, if it could not be ended, resumed through that same handle,
// which is kept until the blow is over. So nothing it suspended can become unreachable, and while
// the handle is held the system cannot hand the PID to another process.
enum class BlowExtent { Scoped, Session };

// The ledger's group for what a blow suspends. Not a tree: it is empty again when the blow is over.
inline const Key kBlowGroup{0xFFFFFFF0u, 0xB10};

struct BlowOptions {
    BlowExtent extent = BlowExtent::Scoped;
    int max_targets = 0;                         // 0: no limit
    std::string by;                              // who fired it, for the log
    std::function<bool()> persist;               // writes the journal from the ledger; none, or false: no suspending
    std::function<void(const char*, Line)> log;  // one line for each process ended, and one for the whole (invariant 8)
    // For the selftest only: go through everything but the ending itself, as if no process could
    // be ended. What was suspended must then be resumed, once each, and nothing left in the ledger.
    bool no_end = false;
};

struct BlowReport {
    bool fired = false;       // it set out to end something
    std::string refused;      // why it did nothing, or why it stopped; empty otherwise
    int targets = 0;          // distinct processes it set out to end
    int ended = 0;            // gone when it was over, by its hand or by themselves
    int suspended_first = 0;  // of the targets, suspended before they were ended
    int critical = 0;         // left alone: Windows marks them critical
    int could_not = 0;        // still there: could not be opened or ended (they run on, or stay paused by someone else's pause)
    int orphans = 0;          // of the targets, taken in by their dead parent (a scoped blow only)
    bool low_commit = false;  // commit was nearly exhausted, so nothing was suspended first
    uint64_t available_before = 0, available_after = 0;  // physical memory available, bytes
    int passes = 0;
    uint64_t bytes = 0;       // private memory of what went, as last read
    double seconds = 0;
    std::vector<std::wstring> survivors;  // images of what was still there and still meant to go
};

constexpr UINT kBlowExitCode = 0xB10;  // the exit code of a process the blow ended

BlowReport blow_fire(const BlowRules& rules, const BlowOptions& options, Freezer& freezer);

// Why the roots of a scoped blow may not be fired at, or "" when they may: each must be running,
// and none may be the desktop itself, headroom, or one of `callers` or anything above one of them
// (the command that asks, and, for the daemon, the daemon too). From a fresh table.
std::string blow_roots_refused(const std::vector<Key>& scope, const std::vector<DWORD>& callers);

// Is this process, or anything above it, a coding-harness session (a rule of the kind
// "ancestor path" in `rules`, D40)? Such a caller may not fire a blow of the whole session: an
// agent must never be the one that ends everything.
bool under_harness(DWORD pid, const std::vector<Rule>& rules);

// The integrity level of a process's token: its mandatory label's last RID (0x1000 low, 0x2000
// medium, 0x3000 high, 0x4000 system). False when it cannot be read. The daemon's scoped form asks
// it of its client (the review of the blow's wiring, 6).
bool process_integrity(HANDLE process, DWORD& rid);

// headroom blow --list [--all] [--json]
// headroom blow --fire --only-under PID[,PID...] [--max N] [--daemon]
// headroom blow --fire --yes            (the whole session, by the daemon)
int cmd_blow(int argc, char** argv);
void selftest_blow(Checks& c);

}  // namespace headroom
