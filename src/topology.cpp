// headroom · topology.cpp — see topology.h. Lifted from spikes/t04_topology.cpp.
#include "topology.h"

#include <algorithm>
#include <bit>

namespace headroom {

bool read_topology(Topology& t) {
    t = Topology{};
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || len == 0) return false;
    std::vector<uint8_t> buf(len);
    auto* first = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data());
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore, first, &len)) return false;
    for (size_t off = 0; off < buf.size();) {
        const auto* p = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buf.data() + off);
        if (p->Size == 0) break;
        if (p->Relationship == RelationProcessorCore) {
            for (WORD g = 0; g < p->Processor.GroupCount; ++g)
                if (p->Processor.GroupMask[g].Group == 0)
                    t.cores.push_back(static_cast<uint64_t>(p->Processor.GroupMask[g].Mask));
        }
        off += p->Size;
    }
    std::sort(t.cores.begin(), t.cores.end(),
              [](uint64_t a, uint64_t b) { return std::countr_zero(a) < std::countr_zero(b); });
    t.groups = GetActiveProcessorGroupCount();
    for (const uint64_t m : t.cores) {
        t.all |= m;
        const uint64_t run = m >> std::countr_zero(m);
        if ((run & (run + 1)) != 0) t.siblings_adjacent = false;
    }
    return !t.cores.empty();
}

uint64_t bucket_mask(const Topology& t, int level, bool reserve_last) {
    const int n = static_cast<int>(t.cores.size());
    level = std::clamp(level, 0, t.max_level());
    uint64_t m = t.all;
    for (int i = 0; i < level; ++i) m &= ~t.cores[static_cast<size_t>(reserve_last ? n - 1 - i : i)];
    return m;
}

void selftest_topology(Checks& c) {
    // The target machine's layout, as spec §7 tabulates it.
    Topology t;
    for (int i = 0; i < 8; ++i) t.cores.push_back(3ull << (2 * i));
    for (const uint64_t m : t.cores) t.all |= m;
    const uint64_t spec7[] = {0xFFFF, 0x3FFF, 0x0FFF, 0x03FF, 0x00FF};
    bool holds = true;
    for (int l = 0; l <= 4; ++l) holds = holds && bucket_mask(t, l, true) == spec7[l];
    check(c, holds, "topology: 8 cores with adjacent siblings give spec 7's masks, last cores reserved");
    check(c, bucket_mask(t, 2, false) == 0xFFF0, "topology: reserving the first two cores clears processors 0 to 3");
    check(c, bucket_mask(t, 9, true) == 0x00FF, "topology: a level above the maximum is clamped to it");
    const uint64_t first[] = {0xFFFF, 0xFFFC, 0xFFF0, 0xFFC0, 0xFF00};
    bool kept_first = !kReserveLast;
    for (int l = 0; l <= 4; ++l) kept_first = kept_first && bucket_mask(t, l, kReserveLast) == first[l];
    check(c, kept_first, "topology: the default keeps the FIRST cores for the user (D38): 0xFFFF, 0xFFFC, 0xFFF0, 0xFFC0, 0xFF00");

    Topology live;
    check(c, read_topology(live) && !live.cores.empty() && live.all != 0, "topology: the live core map reads");
}

}  // namespace headroom
