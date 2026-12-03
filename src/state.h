// headroom · state.h — where headroom keeps its state, and the journal (spec §13.4, D19, D20).
//
// State lives in %LOCALAPPDATA%\headroom (HEADROOM_STATE overrides it, for tests). The journal is
// written before each change it records, replaced atomically, and holds what a restarted daemon
// or the guard needs to undo headroom's work: each tree job's name, the tree's root, and the
// priorities headroom found and set. It never names anything to execute (invariant 5).
#pragma once
#include "snapshot.h"

#include <string>
#include <vector>

namespace headroom {

std::wstring state_dir();  // created on demand
std::wstring pipe_name();  // HEADROOM_PIPE, or \\.\pipe\headroom
// Is this the pipe a user's daemon serves? Test knobs are read only when it is not, and the tray
// and hotkeys belong to the daemon on it. Pipe names ignore case, so the comparison does too.
bool on_default_pipe();

struct Priorities {
    DWORD cls = NORMAL_PRIORITY_CLASS;
    ULONG io = 2;   // IO_PRIORITY_HINT: 0 very low, 1 low, 2 normal
    ULONG mem = 5;  // MEMORY_PRIORITY_*: 1 very low .. 5 normal
};

// Higher means more urgent; for "lowered only" comparisons (D23).
int class_rank(DWORD cls);

// A process's memory priority (MEMORY_PRIORITY_*), 0 if it cannot be read; and setting it.
ULONG memory_priority(HANDLE h);
void set_memory_priority(HANDLE h, ULONG v);

struct TreeRecord {
    std::wstring job;  // the job object's name
    Key root;
    Priorities orig;   // what the root had before headroom (its caller's)
    Priorities set;    // what headroom set
    uint64_t guard_handle = 0;  // the job's handle value inside the guard, which the daemon duplicated there (D19)
};

// A process headroom demoted without having started it (stage 1b, D24): what it had and what
// headroom set, per setting. A mask of 0 means the affinity was left alone.
struct ProcRecord {
    Key key;
    Priorities orig, set;
    uint64_t orig_mask = 0, set_mask = 0;
};

// A process headroom suspended (D20): at most once each, listed here before the call that suspends
// it, resumed exactly once. `group` is the tree it was suspended with.
struct FrozenRecord {
    Key proc;
    Key group;
};

struct Journal {
    DWORD daemon_pid = 0;
    uint64_t daemon_created = 0;
    DWORD guard_pid = 0;  // the guard whose handle table the records' guard values belong to
    // A replacement guard ignores them until the daemon has handed it its own (open design point 5).
    uint64_t guard_created = 0;  // with guard_pid, exactly that process; 0 in a journal from before 0.1.1
    bool clean = true;  // true once everything headroom did has been undone
    int level = 2;
    bool enabled = true;  // the governor on or off (toggle, pause, resume); kept across restarts
    bool has_state = false;  // read back: the file carried level and enabled (a journal has, since 0.1.0)
    std::string note;
    std::vector<TreeRecord> trees;
    std::vector<ProcRecord> procs;     // one line each, "kind":"process"
    std::vector<FrozenRecord> frozen;  // one line each, "kind":"suspended"
};

bool journal_write(const Journal& j);
bool journal_read(Journal& j);  // false when there is none or it cannot be read
bool journal_exists();          // a journal file is there, whether or not it can be read just now

void selftest_state(Checks& c);

}  // namespace headroom
