// headroom · ram.h — spec §9: memory, a stock. The sensor, the ladder, and the two things the
// ladder's actions need (what a tree holds; trimming one process).
//
// Memory cannot be taken back the way CPU can, so the bucket is held under a floating ceiling by a
// margin, and the margin is defended in steps (§4.5, §4.6): gate, squeeze, pause, and kill only if
// the owner turned it on (invariant 7). The ladder here is PURE: it is fed what the sensor read
// and a clock, and says which level holds and which actions are due. It opens nothing, pauses
// nothing and logs nothing; the daemon does those, through freeze.h (D20, D41) and the log, with
// the reason the ladder gives (invariant 8). Its selftest runs on synthetic sequences.
//
// Nothing here decides WHAT may be squeezed or paused: only bucket trees, never a protected or
// never-touch process, never one others wait on (§9, D41). The callers hold that line.
#pragma once
#include "config.h"
#include "snapshot.h"

#include <deque>
#include <string>
#include <unordered_set>

namespace headroom {

// ---- (a) the sensor. Read fresh on every call: on the target machine the commit limit moves
// between about 96 and 128 GiB as the hand-sized pagefile grows (F3).
struct MemoryNow {
    bool ok = false;
    uint64_t total = 0;         // physical memory, bytes
    uint64_t available = 0;     // physical memory available now
    uint64_t commit_used = 0;   // the system commit charge
    uint64_t commit_limit = 0;  // RAM plus the pagefile as it is allocated now
    uint64_t commit_free() const { return commit_limit > commit_used ? commit_limit - commit_used : 0; }
};

MemoryNow read_memory();

// The cheap reading, for every tick of the daemon (D59): physical memory, total and available, from
// GlobalMemoryStatusEx, into `m`. The commit figures in `m` are left as they were: GetPerformanceInfo
// is dearer (it counts processes and handles) and GlobalMemoryStatusEx's commit is the calling
// process's own, which a job can limit. False when it could not be read; `m` is then unchanged.
bool read_available(MemoryNow& m);

// A scripted reading, for quiet tests: the file holds "available commit_used commit_limit" in
// bytes, and optionally a fourth number, the physical total. `m` keeps the total it came with
// unless the file gives one. False, with `m` untouched, when the file cannot be read or holds
// fewer than three numbers (a test may be rewriting it at that moment). The daemon reads it only
// when HEADROOM_TEST_MEMORY names the file and its pipe is not the default one: the daemon the
// user runs can never be fed a script.
bool read_scripted_memory(const std::wstring& file, MemoryNow& m);

// A test's shift of the real reading: `shift` bytes are taken off what is available (never below
// zero), and nothing else changes. With it a test daemon sees a machine that is nearly short
// while the machine is not, so a small eater crosses the ladder's lines for real
// (tests/pressure.ps1). The daemon applies it only when HEADROOM_TEST_MEMORY_SHIFT holds a byte
// count and its pipe is not the default one; a scripted reading wins over it.
void shift_available(MemoryNow& m, uint64_t shift);

// The number such a variable holds: decimal digits only. False for anything else, `out` untouched.
bool parse_byte_count(const std::wstring& text, uint64_t& out);

// A small text file, whole; false when it cannot be opened or is larger than 64 KiB. Shared with
// the scripted disk sensor.
bool read_small_file(const std::wstring& path, std::string& out);

// ---- (b) the ladder
struct RamSettings {
    uint64_t margin = 8ull << 30;           // available RAM kept clear of the bucket (§9 ram_margin)
    uint64_t commit_headroom = 8ull << 30;  // commit kept free, against the live limit (§9)
    bool allow_kill = false;                // invariant 7
    // §9's table, as fractions of the margin and seconds.
    double squeeze_at = 0.75;      // level 2 below this much of the margin
    double pause_at = 0.50;        // level 3 below this much of the margin ...
    double pause_after_s = 3;      // ... held this long; also the least time between two pauses
    double resume_at = 1.25;       // a paused tree resumes at this much of the margin ...
    double resume_after_s = 10;    // ... held this long; also the least time between two resumes
    double squeeze_every_s = 10;   // trimming, at most this often
    // Not in the spec's table: provisional numbers (D58).
    double kill_at = 0.25;         // "commit critical": free commit below this much of the headroom
    double exit_factor = 1.10;     // a level is left only above its entry threshold times this ...
    double exit_after_s = 5;       // ... held this long (invariant 9)
    double warn_every_s = 60;      // a warning is repeated at most this often
    double resume_backoff = 2.0;       // a tree paused again within repause_window_s of a resume: the next
    double resume_backoff_max = 32.0;  // resume waits this many times longer, up to this factor, so a tree
    double repause_window_s = 60;      // that cannot fit does not cycle between paused and running (invariant 9)
    // D59, as reviewed (the review of D59, 2 and 3): a fall, not a dip. The pause is due at once,
    // without the hold, when the newest reading is below the pause line and either under floor_at of
    // the margin (nearly gone: a fast eater leaves flat readings there that no rate sees), or the
    // three newest readings are all below the line, each lower than the one before, and over their
    // own span they fell by at least fast_fall of the margin per second (1/32: 0.25 GiB/s at 8 GiB).
    double fast_fall = 1.0 / 32;
    double floor_at = 1.0 / 16;
    // From the review of the D59 fixes (C1, C4): also due at once, two strictly falling readings below the line whose
    // rate would reach the floor within two of their intervals; and the three-reading rule's readings
    // must span at least this long, so a wiggle at a short tick does not pause.
    double min_span_s = 0.5;
};

// The settings from the config text, against what the sensor reads now: the margin is a share of
// physical memory, the headroom a share of the live commit limit. A margin above half of RAM is
// cut to half (a larger one would close the gate for good), and `note` says so.
RamSettings ram_settings(const Settings& s, const MemoryNow& m, std::string* note = nullptr);

enum class RamLevel : int { Ok = 0, Gate = 1, Squeeze = 2, Pause = 3, Kill = 4 };
const char* ram_level_name(RamLevel l);

struct RamInputs {
    double now = 0;             // seconds on any steady clock
    uint64_t available = 0;
    uint64_t commit_used = 0;
    uint64_t commit_limit = 0;  // 0: unknown, and commit is then left out of every decision
    int running_trees = 0;      // bucket trees that could still be paused
    int paused_trees = 0;       // bucket trees the ladder has paused
};

struct RamActions {
    RamLevel level = RamLevel::Ok;
    bool changed = false;        // the level moved this tick
    bool gate = false;           // state: new heavy work waits (`headroom run` queues)
    bool squeeze = false;        // due now: memory priority very low; trim idle or paused bucket processes
    bool pause_newest = false;   // due now: suspend the newest running bucket tree, then trim it
    bool resume_oldest = false;  // due now: resume the oldest paused tree
    bool kill_largest = false;   // due now: end the largest bucket tree; only with allow_kill
    bool warn = false;           // due now: tell the user who holds the memory; nothing else can be done
    // The reason for each thing that is due, for the log (invariant 8); "" when it is not due.
    const char* why_level = "";
    const char* why_squeeze = "";
    const char* why_pause = "";
    const char* why_resume = "";
    const char* why_kill = "";
    const char* why_warn = "";
};

class RamLadder {
public:
    explicit RamLadder(const RamSettings& s = RamSettings{}) : s_(s) {}
    // A reloaded config, or a margin recomputed against a commit limit that moved. State carries over.
    void set(const RamSettings& s) { s_ = s; }
    const RamSettings& settings() const { return s_; }
    RamActions tick(const RamInputs& in);
    RamLevel level() const { return level_; }
    double backoff() const { return backoff_; }  // how many times longer the next resume waits; 1 normally

private:
    RamSettings s_;
    RamLevel level_ = RamLevel::Ok;
    double below_since_ = -1;  // available below the pause line since
    double calm_since_ = -1;   // the current level's exit condition met since
    double roomy_since_ = -1;  // available above the resume line since
    double backoff_ = 1.0;     // how many times longer the next resume waits
    double backoff_for_ = -1e18;  // the resume that the back-off was last raised for: once per resume
    double last_ask_ = -1e18;     // when a pause was last asked for; last_pause_ is when one was seen to happen
    int prev_paused_ = -1;        // paused trees at the last reading; -1 before the first
    double last_squeeze_ = -1e18, last_pause_ = -1e18, last_resume_ = -1e18, last_kill_ = -1e18, last_warn_ = -1e18;
    // The recent readings, oldest first, for the fall rule (D59): at most the last few seconds.
    struct Reading {
        double t = 0;
        double available = 0;
    };
    std::deque<Reading> recent_;
    bool falling_fast(double line) const;
};

// ---- (c) what a tree holds: private commit and working set summed over its members, from one
// snapshot. Members are named by PID, as a job lists them; a PID the table does not hold is skipped.
struct TreeMemory {
    uint64_t commit = 0;
    uint64_t working_set = 0;
    int processes = 0;
};

TreeMemory tree_memory(const Table& t, const std::unordered_set<DWORD>& members);

// ---- (d) trimming one process's working set: its pages go to the standby list and, if memory
// stays short, to the pagefile. For idle or paused bucket processes only (§9); an active one would
// fault its pages straight back. The process is named by PID and creation time, never by PID alone.
struct Trimmed {
    bool ok = false;
    uint64_t before = 0;  // working set, bytes
    uint64_t after = 0;
};

Trimmed trim_working_set(const Key& k);

void selftest_ram(Checks& c);

}  // namespace headroom
