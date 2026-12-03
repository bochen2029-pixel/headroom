// spikes/t04_topology.cpp — claims T4 (first half) and A8: how are this machine's logical
// processors laid out, and what would the fence masks be?
//
// READ-ONLY. Asks the kernel for the core map and prints it. Changes nothing, needs no elevation.
//
// Settles:   are SMT siblings numbered adjacently? one processor group? any efficiency classes?
//            which bucket mask each level gives under reserve=last and reserve=first (spec 7),
//            and whether spec 7's illustrative table holds on this machine.
// Does not:  say WHICH end to reserve. That needs the latency probe under load; the protocol is
//            in spikes/README.md under T4.
//
// Output: a table for people, then one JSON line to paste into the lab notebook.
// Exit:   0 ok, 2 the query failed.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace {

struct Core {
    WORD group = 0;
    uint64_t mask = 0;  // this physical core's logical processors, within its group
    bool smt = false;
    int eff = 0;        // EfficiencyClass: one value everywhere on a non-hybrid CPU
};

bool query(LOGICAL_PROCESSOR_RELATIONSHIP rel, std::vector<BYTE>& buf) {
    DWORD len = 0;
    GetLogicalProcessorInformationEx(rel, nullptr, &len);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || len == 0) return false;
    buf.resize(len);
    return GetLogicalProcessorInformationEx(
               rel, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()), &len) != FALSE;
}

std::string lp_list(uint64_t mask) {
    std::string s;
    for (int i = 0; i < 64; ++i) {
        if ((mask & (1ull << i)) == 0) continue;
        if (!s.empty()) s += ',';
        s += std::to_string(i);
    }
    return s;
}

std::string hex(uint64_t v) {
    char b[32];
    std::snprintf(b, sizeof(b), "0x%04llX", static_cast<unsigned long long>(v));
    return b;
}

std::string json_hex_array(const std::vector<uint64_t>& v) {
    std::string s = "[";
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) s += ',';
        s += '"' + hex(v[i]) + '"';
    }
    return s + "]";
}

}  // namespace

int main() {
    std::vector<BYTE> buf;
    if (!query(RelationProcessorCore, buf)) {
        std::fprintf(stderr, "t04_topology: GetLogicalProcessorInformationEx failed (%lu)\n", GetLastError());
        std::printf("{\"spike\":\"t04_topology\",\"error\":\"query failed\"}\n");
        return 2;
    }

    std::vector<Core> cores;
    for (size_t off = 0; off < buf.size();) {
        const auto* p = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buf.data() + off);
        if (p->Size == 0) break;
        if (p->Relationship == RelationProcessorCore) {
            const PROCESSOR_RELATIONSHIP& r = p->Processor;
            for (WORD g = 0; g < r.GroupCount; ++g) {
                Core c;
                c.group = r.GroupMask[g].Group;
                c.mask = static_cast<uint64_t>(r.GroupMask[g].Mask);
                c.smt = (r.Flags & LTP_PC_SMT) != 0;
                c.eff = r.EfficiencyClass;
                cores.push_back(c);
            }
        }
        off += p->Size;
    }
    std::sort(cores.begin(), cores.end(), [](const Core& a, const Core& b) {
        return a.group != b.group ? a.group < b.group : std::countr_zero(a.mask) < std::countr_zero(b.mask);
    });

    const unsigned groups = GetActiveProcessorGroupCount();
    const int ncores = static_cast<int>(cores.size());
    int lps = 0, smt_cores = 0;
    bool adjacent = true;
    uint64_t all = 0;
    std::vector<int> eff_classes;
    for (const Core& c : cores) {
        lps += std::popcount(c.mask);
        if (c.smt) ++smt_cores;
        // adjacent = the core's logical processors are one unbroken run of bits (0-1, 2-3, ...)
        const uint64_t run = c.mask >> std::countr_zero(c.mask);
        if ((run & (run + 1)) != 0) adjacent = false;
        if (std::find(eff_classes.begin(), eff_classes.end(), c.eff) == eff_classes.end()) eff_classes.push_back(c.eff);
        if (c.group == 0) all |= c.mask;
    }

    // The knob stops at half the cores: 0..4 on an 8-core CPU (spec 7).
    const int max_level = ncores / 2;
    const auto mask_for = [&](int level, bool reserve_last) {
        uint64_t m = all;
        for (int i = 0; i < level; ++i) {
            const size_t at = static_cast<size_t>(reserve_last ? ncores - 1 - i : i);
            if (cores[at].group == 0) m &= ~cores[at].mask;
        }
        return m;
    };
    std::vector<uint64_t> last, first, core_masks;
    for (int l = 0; l <= max_level; ++l) {
        last.push_back(mask_for(l, true));
        first.push_back(mask_for(l, false));
    }
    for (const Core& c : cores) core_masks.push_back(c.mask);

    // Spec 7 prints a table for 8 cores / 16 logical processors with the last cores reserved.
    const uint64_t spec7[] = {0xFFFF, 0x3FFF, 0x0FFF, 0x03FF, 0x00FF};
    const bool spec7_applies = groups == 1 && ncores == 8 && lps == 16;
    bool spec7_holds = spec7_applies;
    for (size_t i = 0; spec7_holds && i < 5 && i < last.size(); ++i)
        if (last[i] != spec7[i]) spec7_holds = false;

    DWORD_PTR proc_aff = 0, sys_aff = 0;
    GetProcessAffinityMask(GetCurrentProcess(), &proc_aff, &sys_aff);

    std::printf("T4 topology (read-only)\n");
    std::printf("  processor groups %u   physical cores %d   logical processors %d   SMT cores %d   efficiency classes %d\n",
                groups, ncores, lps, smt_cores, static_cast<int>(eff_classes.size()));
    if (groups > 1)
        std::printf("  WARNING: more than one processor group. One 64-bit mask cannot describe this machine;\n"
                    "           the masks below cover group 0 only and the fence design needs rethinking.\n");
    std::printf("\n  core  group  mask    smt  eff  logical processors\n");
    for (int i = 0; i < ncores; ++i) {
        const Core& c = cores[static_cast<size_t>(i)];
        std::printf("  %4d  %5u  %s  %-3s  %3d  %s\n", i, static_cast<unsigned>(c.group), hex(c.mask).c_str(),
                    c.smt ? "yes" : "no", c.eff, lp_list(c.mask).c_str());
    }
    std::printf("\n  SMT siblings adjacent: %s\n", adjacent ? "YES (each core's logical processors are consecutive)"
                                                           : "NO  (build masks from this table, never from arithmetic)");
    std::printf("\n  level  reserved cores  bucket mask reserve=last  bucket mask reserve=first\n");
    for (int l = 0; l <= max_level; ++l)
        std::printf("  %5d  %14d  %-24s  %s\n", l, l, hex(last[static_cast<size_t>(l)]).c_str(),
                    hex(first[static_cast<size_t>(l)]).c_str());
    if (spec7_applies)
        std::printf("\n  spec 7's table (8 cores, last reserved): %s\n", spec7_holds ? "HOLDS on this machine" : "DOES NOT HOLD");
    else
        std::printf("\n  spec 7's table is for 8 cores / 16 logical processors in one group; not applicable here\n");
    std::printf("  this process: affinity %s   system %s\n\n", hex(static_cast<uint64_t>(proc_aff)).c_str(),
                hex(static_cast<uint64_t>(sys_aff)).c_str());

    std::printf("{\"spike\":\"t04_topology\",\"groups\":%u,\"cores\":%d,\"lps\":%d,\"smt_cores\":%d,"
                "\"siblings_adjacent\":%s,\"efficiency_classes\":%d,\"core_masks\":%s,"
                "\"bucket_masks_reserve_last\":%s,\"bucket_masks_reserve_first\":%s,\"spec7_table\":\"%s\","
                "\"process_affinity\":\"%s\",\"system_affinity\":\"%s\"}\n",
                groups, ncores, lps, smt_cores, adjacent ? "true" : "false", static_cast<int>(eff_classes.size()),
                json_hex_array(core_masks).c_str(), json_hex_array(last).c_str(), json_hex_array(first).c_str(),
                !spec7_applies ? "not applicable" : spec7_holds ? "holds" : "does not hold",
                hex(static_cast<uint64_t>(proc_aff)).c_str(), hex(static_cast<uint64_t>(sys_aff)).c_str());
    return 0;
}
