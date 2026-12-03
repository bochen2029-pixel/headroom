// headroom · sense.h — the sensing half of a tick, shared by `observe` and the daemon: one snapshot
// of the process table turned into the classifier's Inputs (spec §5, §13.3). It only reads.
//
// Focus, the lock and audio are left to the caller, which reads them at its own cadence (the
// daemon every 500 ms tick, the snapshot once a second, D25).
#pragma once
#include "classify.h"
#include "identity.h"
#include "snapshot.h"

#include <cstdint>
#include <vector>

namespace headroom {

struct SysTimes {
    uint64_t idle = 0, kernel = 0, user = 0;
};
SysTimes sys_times();
double busy_between(const SysTimes& a, const SysTimes& b);  // 0..1, the whole machine

class Sensing {
public:
    // `window_s`: the behavior rule's entry window; `interval_s`: the time between ticks.
    Sensing(double window_s, double interval_s);

    // Takes the table into `table` and fills `in` with everything but focus, lock and audio: each
    // process's identity, session, CPU over the window and the last interval, and age; and the
    // machine's load since the last tick. `in.cmdline` refers to `table` and to this object, so
    // both must outlive the use of `in`. False when the snapshot failed.
    bool tick(double now, Table& table, Inputs& in);

    // A reloaded config: the behavior rule's window and the time between snapshots.
    void set_windows(double window_s, double interval_s) {
        window_s_ = window_s;
        interval_s_ = interval_s;
    }

    uint64_t last_snapshot_cycles() const { return cycles_; }  // the snapshot alone, this thread's cycles
    Identities& ids() { return ids_; }
    double busy() const { return busy_; }

private:
    double window_s_, interval_s_;
    Identities ids_;
    CpuHistory hist_{30.0};
    std::vector<uint8_t> scratch_;
    DWORD own_session_ = 0;
    SysTimes prev_;
    double busy_ = 0;
    uint64_t cycles_ = 0;
};

}  // namespace headroom
