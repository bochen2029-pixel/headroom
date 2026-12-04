// headroom · trees.h — the bucket for launched trees (spec §6): one job per tree, the fence as the
// job's affinity, per-process priorities lowered only (D23), the focus exemption (§6.6), and
// restoring with a compare first (D22).
//
// Only processes inside a tree job are ever touched here, and a tree job only ever holds what
// `headroom run` started: every process is opened afresh and checked for membership in that job
// before anything is set on it. A job is never given kill-on-close (invariant 4) or breakaway.
// The priority class is not a job limit (D23: a job limit raises lower members).
#pragma once
#include "flatjson.h"
#include "state.h"

#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace headroom {

bool set_job_affinity(HANDLE job, uint64_t mask);
// Every member of a job, however many: the buffer grows until the list fits. (`first_guess` is how
// many it is sized for at first; the selftest passes 1.)
std::vector<DWORD> job_members(HANDLE job, size_t first_guess = 1024);

// Lifts one job's fence and restores its members' priorities where they still hold what headroom
// set. Used by the daemon on exit and by the guard when the daemon has died. Returns how many
// members had something put back.
int restore_job(HANDLE job, const TreeRecord& r, uint64_t full_mask);

class Trees {
public:
    explicit Trees(HANDLE port) : port_(port) {}
    Trees(const Trees&) = delete;
    Trees& operator=(const Trees&) = delete;
    ~Trees();  // closes the job handles; restoring is the caller's call (restore_all)

    // Every action taken on a tree is reported here (invariant 8); the daemon writes it to the log.
    void set_log(std::function<void(const char*, Line)> f) { log_ = std::move(f); }

    // A new guard gets its own handle to every tree's job (D35); returns how many it got. The
    // handles the guard holds are the daemon's to manage: each is given before its tree's process
    // is in the job, and closed once the journal no longer lists the tree (drop_ended). The guard
    // only reads their values.
    int give_all(HANDLE guard_process);

    // A job's name for a root, fixed in advance so the journal can name it before it exists.
    static std::wstring job_name(const Key& root);

    // Puts a suspended process the wrapper started into a new tree job under the fence. The
    // wrapper has already set its priorities; `orig` and `set` are recorded for restoring. Before
    // the process is put in the job, `guard` (when not null) gets its own handle to the job and
    // `journal` is called with the record that carries it, so a crash at any moment leaves no
    // fenced process in a job nobody can reach (F14, §13.4). `journal` says whether the journal
    // was written: if it was not, the tree is not adopted. On failure nothing is left behind.
    bool adopt(const Key& root, const Priorities& orig, const Priorities& set, uint64_t fence, HANDLE guard,
               const std::function<bool(const TreeRecord&)>& journal, TreeRecord& out, std::string& err);

    void set_fence(uint64_t mask);  // every tree that is not exempt
    uint64_t fence() const { return fence_; }

    // A completion-port message. A new member above the tree's priorities is lowered; a tree whose
    // last process has exited is closed, and its root is added to `ended`.
    void on_port(DWORD msg, ULONG_PTR key, DWORD pid, std::vector<Key>& ended);

    // Closes, inside the guard, its handles to trees that ended or failed to start. Call it only
    // after the journal has been written without them: a value the journal lists must stay open,
    // or the guard could meet it reused for another job.
    void drop_ended();

    // §6.6: a tree that owns the foreground or an active audio session has its limits lifted; they
    // come back once the grace period after that has passed. With `all`, every tree's limits are
    // lifted: the governor is paused (§6.7), and they come back when it resumes.
    void update_exemptions(DWORD fg_pid, const std::vector<DWORD>& audio_pids, double now, double fg_grace_s,
                           double audio_grace_s, uint64_t full_mask, bool all = false);

    // The tree whose job holds a process; its members; whether its limits are lifted just now.
    bool find_by_pid(DWORD pid, Key& root) const;
    bool in_tree(const Key& root, DWORD pid) const;  // by the job's own membership: nested trees included
    std::vector<DWORD> members_of(const Key& root) const;
    bool is_exempt(const Key& root) const;

    // The memory squeeze (spec 9, level 2): while memory is short, the members' memory priority is
    // lowered once more, to `mem`. mark_squeezed changes the records only and returns how many trees
    // it marked: the caller writes the journal, then calls apply_squeeze (journal first). Until
    // apply_squeeze has been called for a marked tree, nothing in it is lowered; after it, a member
    // that joins the tree is squeezed as it arrives (on_port). lift_squeeze puts back to what
    // headroom had set the members the squeeze lowered, and those born at its value while it was
    // in force, and clears the marks; the caller writes the journal after it. A member that sat at
    // the squeeze's value by its own choice before the squeeze is not raised by the lift.
    // At every moment the record names both values headroom may have left on a member, so a restore
    // that compares first (D22) puts the original back from either (state.h).
    int mark_squeezed(ULONG mem);
    int apply_squeeze();
    int lift_squeeze();

    // What each tree has used so far, from its job's accounting, exited members included: CPU time
    // (100 ns units) and bytes written. The difference between two ticks says whether a tree is
    // idle, and whether it is writing.
    struct Usage {
        Key root;
        uint64_t cpu = 0;
        uint64_t written = 0;
    };
    std::vector<Usage> usage() const;
    // A tree's members by PID and creation time, each one checked to be in the job.
    std::vector<Key> member_keys(const Key& root) const;

    void restore_all(uint64_t full_mask);  // every tree restored and closed

    std::vector<TreeRecord> records() const;
    std::vector<DWORD> member_pids() const;
    // Gives the guard its own handle to a tree's job (D19), so a crash of the daemon cannot leave
    // the job unreachable (F14). Returns the handle's value in the guard, or 0.
    uint64_t give_to(HANDLE guard_process, const Key& root);
    size_t size() const { return trees_.size(); }
    std::string status_json() const;  // a JSON array, one object per tree

private:
    struct Tree {
        TreeRecord rec;
        HANDLE job = nullptr;
        bool exempt = false;
        double exempt_until = 0;
        // The squeeze. `squeeze_live`: the journal names it, so members may be lowered. `squeezed`:
        // the members it lowered, and those born at its value while it was live. Only these go back
        // up when it is lifted.
        bool squeeze_live = false;
        std::unordered_set<Key, KeyHash> squeezed;
        // The last squeeze that was lifted: its value, and when (FILETIME). A member born while it
        // was in force inherited its value; if the job announces it only after the lift, on_port
        // raises it then, or it would keep very low for good.
        ULONG lifted_mem = 0;
        uint64_t lifted_at = 0;
    };
    bool squeeze_one(Tree& t, DWORD pid, HANDLE h, bool born);
    void note(const char* event, Line l) const {
        if (log_) log_(event, std::move(l));
    }
    std::unordered_map<ULONG_PTR, Tree> trees_;
    ULONG_PTR next_ = 1;  // completion keys; 0 is the daemon's own stop message
    HANDLE port_;
    HANDLE guard_ = nullptr;  // the guard the records' handles live in; the daemon owns this handle
    std::vector<uint64_t> to_drop_;  // the guard's handles to trees gone from the records, not yet closed
    uint64_t fence_ = 0;
    std::function<void(const char*, Line)> log_;
};

void selftest_trees(Checks& c);

}  // namespace headroom
