// headroom · freeze.h — suspending and resuming processes (spec §9; D20; invariant 2).
//
// The suspend ledger. Suspends count (F15, T9): two suspends need two resumes, and a process
// resumed once too often may wake threads something else had stopped. So:
//   - headroom suspends a process at most once, whatever asks for it;
//   - its key (PID and creation time) is in the journal BEFORE the call that suspends it;
//   - it is resumed exactly once: by the daemon, or by the guard if the daemon has died, or by the
//     next daemon if both have. Each finds it again by key, never by PID alone.
// Nothing here decides WHAT may be suspended; the callers do (never a protected or never-touch
// process, never one others wait on: D41, tcp_listeners()).
#pragma once
#include "flatjson.h"
#include "state.h"

#include <functional>
#include <string>
#include <unordered_set>
#include <vector>

namespace headroom {

// Resumes one journalled process, once, if it is still the process the record names. Gone: it has
// exited, or the PID names another process now. Failed: it is there and could not be resumed, so
// its record is kept and the resume tried again: a suspended process is never forgotten. For the
// daemon, and for the guard and recovery, which have only the journal.
enum class Thaw { Resumed, Gone, Failed };
Thaw thaw_one(const FrozenRecord& r);
inline bool thaw_record(const FrozenRecord& r) { return thaw_one(r) == Thaw::Resumed; }

// The PIDs that hold a listening TCP socket, IPv4 or IPv6. Others wait on such a process, and the
// clients of a paused server time out (T9), so it is never paused (D41). False when the table
// could not be read: the caller cannot then rule a listener out, and must not pause.
bool tcp_listeners(std::unordered_set<DWORD>& out);

class Freezer {
public:
    void set_log(std::function<void(const char*, Line)> f) { log_ = std::move(f); }

    // Suspends every process `members()` names, asking again until a round finds nothing new: a
    // member can start another between the listing and its own suspension, and a suspended
    // process can start nothing. `persist()` writes the journal from records() and says whether it
    // was written; it is called with each round's processes already listed, before any of them is
    // suspended. If the journal was not written, that round's processes leave the ledger and none
    // of them is suspended (invariant 2), `*err` says so, and the caller decides what becomes of
    // those suspended in earlier rounds. Returns how many processes of the group are suspended.
    // (`group` is taken by value here and in thaw: both change the ledger, and a caller may well
    // pass a key that lives in it. Taken by reference, thaw's own compaction rewrote the key it
    // was comparing against and dropped another group's records unresumed: finding 1 of
    // the review of stage 2.)
    int freeze(Key group, const std::function<std::vector<DWORD>()>& members, const std::function<bool()>& persist,
               std::string* err = nullptr);

    // As freeze, for a caller that knows each process by PID and creation time: a PID that has
    // passed to another process since is left alone. The emergency blow ends what it suspends, so
    // it must never take a newcomer for the process it meant.
    int freeze_exact(Key group, const std::function<std::vector<Key>()>& members, const std::function<bool()>& persist,
                     std::string* err = nullptr);

    // For a caller that holds a handle of its own to each process, opened once with every right it
    // will need and checked against the creation time: the emergency blow, which ends what it
    // suspends. One round, through the caller's handles, which stay the caller's: nothing is
    // opened here, so a process that was suspended cannot become unreachable before it is ended or
    // resumed (the review of the blow's engine, 1). A process the ledger already lists is left as it is
    // (at most one suspension each, D20). The journal comes first, as in freeze: if it cannot be
    // written, nothing of this round is listed or suspended and `*err` says so. Returns the
    // processes it suspended; the caller resumes each through its own handle and calls forget().
    std::vector<Key> freeze_held(Key group, const std::vector<std::pair<Key, HANDLE>>& held, const std::function<bool()>& persist,
                                 std::string* err = nullptr);

    // The caller has resumed this process through its own handle, or has seen it gone: its record
    // leaves the ledger, and nothing here resumes it again. The caller writes the journal
    // afterwards. False when the ledger did not list it.
    bool forget(const Key& proc);

    // Does the ledger list this process, and with which group was it suspended?
    bool listed(const Key& proc, Key* group = nullptr) const;

    // Forgets every record whose process is gone, and resumes nothing. Returns how many went.
    int prune();

    // Resumes the group's processes, once each, and forgets those that were resumed or are gone.
    // One that is there and could not be resumed stays in the ledger, to be tried again. The
    // caller writes the journal afterwards.
    int thaw(Key group, const char* why);
    int thaw_all(const char* why);

    // Takes over what a previous daemon left suspended and could not resume. Listed again, each
    // is tried at every later thaw, and no later freeze suspends it a second time.
    void inherit(const std::vector<FrozenRecord>& records);

    bool is_frozen(const Key& group) const;
    std::vector<Key> groups() const;
    int count(const Key& group) const;
    const std::vector<FrozenRecord>& records() const { return ledger_; }
    size_t size() const { return ledger_.size(); }

private:
    std::vector<FrozenRecord> ledger_;
    std::vector<Key> stuck_said_;  // processes whose failed resume has been logged, so it is said once
    std::function<void(const char*, Line)> log_;
};

void selftest_freeze(Checks& c);

}  // namespace headroom
