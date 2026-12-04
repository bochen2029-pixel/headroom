// headroom · act.h — the hands for processes headroom did not start (spec §6.5; stage 1b): the
// per-process demotion of the trees the classifier calls heavy by rule or by behavior.
//
//   - Lowered only (D23): the class, I/O priority and memory priority each move down to the
//     bucket's value if above it, never up; the affinity is narrowed to the fence, never widened.
//   - The originals are recorded, and the journal written, before anything changes (D19). A child
//     that inherited a demotion from a parent headroom demoted is recorded with the parent's
//     original, so releasing it does not "restore" the demotion it inherited.
//   - Releasing compares first (D22): only a setting that still holds what headroom set goes back.
//   - Never: a process a launched tree's job holds (its job governs it, D35), headroom itself, or
//     anything the classifier did not call heavy (never-touch and protected come first, §5). A
//     harness session's own process is never heavy (D40).
//   - A scope, for tests: only processes descended from given roots, so a test daemon can act on
//     a stand-in session and leave the operator's real sessions alone.
// A process gets no job here: D24 forbids late-tagging a running harness root, and these trees
// are already running when first seen. Later children inherit all four settings at birth (T2).
#pragma once
#include "classify.h"
#include "flatjson.h"
#include "state.h"

#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace headroom {

// The bucket's values (§8): Below Normal, low I/O, low memory; and the fence of the moment.
struct BucketSettings {
    Priorities to{BELOW_NORMAL_PRIORITY_CLASS, 1, MEMORY_PRIORITY_LOW};
    uint64_t fence = 0;
};

// Compare, then put back (D22). Used on release, on a clean exit, by the guard after the daemon
// died and by the next daemon's recovery. True when anything went back.
bool restore_process(const ProcRecord& r);

class Actuator {
public:
    void set_scope(std::vector<Key> roots) { scope_ = std::move(roots); }
    void set_log(std::function<void(const char*, Line)> f) { log_ = std::move(f); }

    struct Planned {
        ProcRecord rec;
        std::wstring image;
        Key root;         // the heavy tree's root
        std::string why;  // for the log
    };
    struct Plan {
        std::vector<Planned> demote;
        std::vector<std::pair<Key, std::string>> release;  // still running, no longer heavy; and why
        std::vector<Key> gone;                             // exited
        int heavy_in_scope = 0, heavy_out_of_scope = 0;
    };

    // One tick's plan. `exclude`: pids never acted on (launched trees' members, headroom's own).
    // It opens the processes it would demote to read their settings, and changes nothing.
    Plan plan(const Table& table, const std::vector<Verdict>& verdicts, const std::vector<TreeInfo>& trees,
              const BucketSettings& bucket, const std::unordered_set<DWORD>& exclude) const;
    // Carries a plan out; the journal must already list its demotions.
    void apply(const Plan& p);
    // A new fence (the knob, away mode) for every demoted process whose affinity headroom manages.
    // One whose affinity someone else has changed is left to them. Returns how many moved.
    int set_fence(uint64_t fence);
    // The memory squeeze (spec 9, level 2): while memory is short, every demoted process's memory
    // priority is lowered once more, to `mem`. mark_squeezed changes the records only and returns
    // how many it marked: the caller writes the journal, then calls apply_squeeze (journal first).
    // lift_squeeze puts each process back to what headroom had set and clears the marks; the caller
    // writes the journal after it. At every moment the record names both values headroom may have
    // left, so a restore that compares first (D22) puts the original back from either (state.h).
    // A marked process that does not hold what headroom set when the squeeze is applied (it lowered
    // itself, or someone changed it) is left alone and loses its mark: `unmarked` counts those, and
    // the caller writes the journal once more if there were any.
    int mark_squeezed(ULONG mem);
    int apply_squeeze(int* unmarked = nullptr);
    int lift_squeeze();
    int restore_all(const char* why);  // clean exit; returns how many had something put back
    std::vector<ProcRecord> records() const;
    size_t size() const { return demoted_.size(); }
    bool is_demoted(const Key& k) const { return demoted_.count(k) != 0; }

private:
    bool in_scope(const Table& t, int i) const;
    void note(const char* event, Line l) const {
        if (log_) log_(event, std::move(l));
    }
    std::unordered_map<Key, ProcRecord, KeyHash> demoted_;
    std::vector<Key> to_squeeze_;  // marked by mark_squeezed, not yet lowered by apply_squeeze
    // The squeeze in force, or the last one lifted: its value and its span (FILETIME). A child born
    // within that span under a demoted parent inherited the value; plan() needs this to tell.
    bool squeeze_open_ = false;
    ULONG squeeze_value_ = 0, lifted_mem_ = 0;
    uint64_t squeeze_began_ = 0, squeeze_lifted_ = 0;
    std::vector<Key> scope_;
    std::function<void(const char*, Line)> log_;
};

// Who is suspended with a heavy tree that has no job (spec 9, level 3): its recorded members, and
// the processes started since the classifier last looked (`seen`) whose nearest judged ancestor is
// a member. A process the classifier saw and left alone is out, and so is everything it has started
// since; the same for one that `shielded` names (headroom's own, a never-touch image). One flag
// per process of the table.
std::vector<char> pause_set(const Table& t, const std::vector<Key>& members, const std::unordered_set<Key, KeyHash>& seen,
                            const std::function<bool(const Proc&)>& shielded);

void selftest_act(Checks& c);

}  // namespace headroom
