// headroom · snapshot.h — the process table: one system-wide snapshot, its validated ancestry,
// and per-process CPU averaged over a window (spec §5.6, §13.3).
//
// A process is identified by its PID and its creation time together (Key), because PIDs are
// reused: on the target machine one snapshot caught a parent PID already held by a younger
// process (A9). A parent link is kept only when the parent started no later than the child.
#pragma once
#include "util.h"

#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>
#include <vector>

namespace headroom {

struct Key {
    DWORD pid = 0;
    uint64_t created = 0;  // FILETIME of process creation
    bool operator==(const Key& o) const { return pid == o.pid && created == o.created; }
};

struct KeyHash {
    size_t operator()(const Key& k) const noexcept {
        return std::hash<uint64_t>()(k.created ^ (static_cast<uint64_t>(k.pid) * 0x9E3779B97F4A7C15ull));
    }
};

struct Proc {
    Key key;
    DWORD ppid = 0;           // as the kernel reports it; may be stale or recycled
    std::wstring image;       // image name, as the kernel reports it
    ULONG session = 0;
    ULONG threads = 0;
    bool suspended = false;   // every thread waits for the reason Suspended: the scheduler's view (nt.h)
    uint64_t cpu = 0;         // user + kernel time, 100 ns units
    uint64_t commit = 0;      // private commit (PagefileUsage)
    uint64_t working_set = 0;
    uint64_t io_read = 0, io_write = 0, io_other = 0;  // bytes transferred
    int parent = -1;          // index of the validated parent; -1 if none, exited or recycled
    std::vector<int> children;
};

struct Table {
    double t = 0;             // now_s() when taken
    std::vector<Proc> procs;
    std::unordered_map<DWORD, int> by_pid;
    int find(DWORD pid) const;
    int find(const Key& k) const;
};

// One snapshot, linked. `scratch` is the raw buffer, reused across calls.
bool take(Table& out, std::vector<uint8_t>& scratch);

// Exact, for one process in the table `scratch` holds: every thread is held by a suspend count
// (nt::held_suspended), where Proc::suspended is the scheduler's view of the same thing. False
// when the process is not there.
bool held_suspended(const std::vector<uint8_t>& scratch, const Key& k);

// Rebuilds by_pid, parent and children from ppid and creation times. Exposed for the selftest.
void link(Table& t);

// CPU history per process, for averages over a window.
class CpuHistory {
public:
    explicit CpuHistory(double keep_s = 30.0) : keep_s_(keep_s) {}
    void add(const Table& t);
    // Average cores used by one process over the last window_s seconds, or since it was first
    // seen if that is shorter. 0 with fewer than two samples.
    double cores(const Key& k, double window_s) const;
    // How long a process has been observed: from its oldest kept sample to its newest (at most
    // about keep_s). A load must be seen for the whole entry window before it counts (§5.4).
    double age(const Key& k) const;

private:
    struct Sample {
        double t;
        uint64_t cpu;
    };
    std::unordered_map<Key, std::deque<Sample>, KeyHash> s_;
    double keep_s_;
};

void selftest_snapshot(Checks& c);

}  // namespace headroom
