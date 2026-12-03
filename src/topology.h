// headroom · topology.h — the core map and the fence mask for each knob level (spec §7).
//
// Measured on the target machine (spikes/t04_topology): one processor group, 8 cores, core n owns
// logical processors 2n and 2n+1, no efficiency classes; spec §7's mask table holds. Masks are
// still always built from the real topology, never from that table.
#pragma once
#include "util.h"

#include <cstdint>
#include <vector>

namespace headroom {

struct Topology {
    unsigned groups = 0;
    std::vector<uint64_t> cores;  // each physical core's logical processors in group 0, lowest first
    uint64_t all = 0;             // every logical processor in group 0
    bool siblings_adjacent = true;
    int max_level() const { return static_cast<int>(cores.size() / 2); }
};

bool read_topology(Topology& t);

// The bucket's mask at a knob level: every logical processor except those of `level` reserved
// physical cores, taken from the last cores or the first. Level 0 is the whole machine.
uint64_t bucket_mask(const Topology& t, int level, bool reserve_last);

// Which cores the knob keeps for the user (D38): the FIRST. Measured with a bucket streaming
// memory at level 2: a foreground piece of work took 56 ms at the median with the first cores
// kept free and 79 ms with the last (p95 61 against 146 to 171 ms), 3 rounds of 3, because a
// waking thread here starts on the low-numbered processors and, with those busy, runs beside a
// streaming sibling until the scheduler moves it (masks-l2-cache.txt).
constexpr bool kReserveLast = false;

void selftest_topology(Checks& c);

}  // namespace headroom
