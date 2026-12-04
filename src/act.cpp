// headroom · act.cpp — see act.h.
#include "act.h"

#include <algorithm>
#include <cstdio>
#include <numeric>

#include "nt.h"
#include "topology.h"

namespace headroom {

namespace {

constexpr DWORD kRead = PROCESS_QUERY_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION;
constexpr DWORD kWrite = PROCESS_SET_INFORMATION | kRead;

uint64_t created_of(HANDLE h) {
    FILETIME c{}, e{}, k{}, u{};
    return GetProcessTimes(h, &c, &e, &k, &u) ? ft64(c) : 0;
}

// The process the key names, or nothing: a PID alone is never enough (A9).
HANDLE open_key(const Key& k, DWORD access) {
    const HANDLE h = OpenProcess(access, FALSE, k.pid);
    if (h == nullptr) return nullptr;
    if (created_of(h) != k.created) {
        CloseHandle(h);
        return nullptr;
    }
    return h;
}

struct Current {
    DWORD cls = 0;
    ULONG io = 2, mem = 0;
    uint64_t mask = 0;
    bool ok = false;
};

Current read_settings(HANDLE h) {
    Current c;
    c.cls = GetPriorityClass(h);
    ULONG io = 2;
    const bool io_ok = nt::io_priority(h, io);
    c.io = io;
    c.mem = memory_priority(h);
    DWORD_PTR pm = 0, sm = 0;
    if (GetProcessAffinityMask(h, &pm, &sm)) c.mask = pm;
    c.ok = c.cls != 0 && io_ok && c.mem != 0 && c.mask != 0;
    return c;
}

std::string hexmask(uint64_t m) {
    char b[24];
    std::snprintf(b, sizeof(b), "0x%llX", static_cast<unsigned long long>(m));
    return b;
}

}  // namespace

bool restore_process(const ProcRecord& r) {
    const HANDLE h = open_key(r.key, kWrite);
    if (h == nullptr) return false;
    const Current c = read_settings(h);
    bool any = false;
    if (r.set.cls != r.orig.cls && c.cls == r.set.cls && SetPriorityClass(h, r.orig.cls)) any = true;
    if (r.set.io != r.orig.io && c.io == r.set.io && nt::set_io_priority(h, r.orig.io) == 0) any = true;
    if (mem_is_headrooms(c.mem, r.orig, r.set, r.squeeze_mem)) {  // what headroom set, or its squeeze (state.h)
        set_memory_priority(h, r.orig.mem);
        any = true;
    }
    if (r.set_mask != 0 && r.set_mask != r.orig_mask && c.mask == r.set_mask &&
        SetProcessAffinityMask(h, static_cast<DWORD_PTR>(r.orig_mask)))
        any = true;
    CloseHandle(h);
    return any;
}

bool Actuator::in_scope(const Table& t, int i) const {
    if (scope_.empty()) return true;
    for (int at = i, hops = 0; at >= 0 && hops < 64; at = t.procs[static_cast<size_t>(at)].parent, ++hops)
        for (const Key& k : scope_)
            if (t.procs[static_cast<size_t>(at)].key == k) return true;
    return false;
}

Actuator::Plan Actuator::plan(const Table& t, const std::vector<Verdict>& v, const std::vector<TreeInfo>& trees,
                              const BucketSettings& b, const std::unordered_set<DWORD>& exclude) const {
    Plan p;
    std::unordered_set<Key, KeyHash> heavy_now;
    const size_t n = std::min(t.procs.size(), v.size());
    // Parents first (a validated parent started no later than its child), and what this pass plans
    // is remembered: a child born in the same second as its parent then finds its parent's record,
    // and is not recorded with the settings it inherited as its "original".
    std::vector<size_t> order(n);
    std::iota(order.begin(), order.end(), size_t{0});
    std::stable_sort(order.begin(), order.end(),
                     [&](size_t lhs, size_t rhs) { return t.procs[lhs].key.created < t.procs[rhs].key.created; });
    std::unordered_map<Key, ProcRecord, KeyHash> fresh;
    for (const size_t i : order) {
        const Verdict& x = v[i];
        if (x.cls != Class::Heavy) continue;
        const Proc& pr = t.procs[i];
        if (exclude.count(pr.key.pid) != 0 || iequals(pr.image, L"headroom.exe")) continue;
        if (!in_scope(t, static_cast<int>(i))) {
            ++p.heavy_out_of_scope;
            continue;
        }
        ++p.heavy_in_scope;
        heavy_now.insert(pr.key);
        if (demoted_.count(pr.key) != 0) continue;
        const HANDLE h = open_key(pr.key, kRead);
        if (h == nullptr) continue;
        const Current c = read_settings(h);
        CloseHandle(h);
        if (!c.ok) continue;

        ProcRecord r;
        r.key = pr.key;
        // What it has, or, for a setting it inherited from a parent headroom demoted, the parent's
        // original: that is what it would have had without headroom.
        const ProcRecord* parent = nullptr;
        if (pr.parent >= 0) {
            const Key& up = t.procs[static_cast<size_t>(pr.parent)].key;
            const auto it = demoted_.find(up);
            if (it != demoted_.end()) {
                parent = &it->second;
            } else if (const auto planned = fresh.find(up); planned != fresh.end()) {
                parent = &planned->second;
            }
        }
        r.orig.cls = parent != nullptr && c.cls == parent->set.cls ? parent->orig.cls : c.cls;
        r.orig.io = parent != nullptr && c.io == parent->set.io ? parent->orig.io : c.io;
        // A child born while its parent was squeezed (spec 9, level 2) inherited the squeeze's
        // value: its record carries the parent's two values, so lifting the squeeze reaches it too.
        const bool squeezed_at_birth = parent != nullptr && parent->squeeze_mem != 0 && parent->squeeze_mem != parent->set.mem &&
                                       c.mem == parent->squeeze_mem;
        // And one born under a squeeze that has been lifted since, first seen only now: it still
        // holds the squeeze's value, which is headroom's doing and not its original. It is recorded
        // with its parent's two values, and apply() puts it back to what was set.
        const bool born_under_lifted = parent != nullptr && !squeezed_at_birth && lifted_mem_ != 0 && c.mem == lifted_mem_ &&
                                       parent->set.mem > lifted_mem_ && pr.key.created >= squeeze_began_ &&
                                       pr.key.created <= squeeze_lifted_;
        const bool inherited_squeeze = squeezed_at_birth || born_under_lifted;
        r.orig.mem = parent != nullptr && (c.mem == parent->set.mem || inherited_squeeze) ? parent->orig.mem : c.mem;
        r.orig_mask = parent != nullptr && parent->set_mask != 0 && c.mask == parent->set_mask ? parent->orig_mask : c.mask;
        // Lowered only, and the affinity narrowed, never widened or emptied.
        r.set.cls = class_rank(c.cls) > class_rank(b.to.cls) ? b.to.cls : c.cls;
        r.set.io = c.io > b.to.io ? b.to.io : c.io;
        r.set.mem = inherited_squeeze ? parent->set.mem : c.mem > b.to.mem ? b.to.mem : c.mem;
        r.squeeze_mem = squeezed_at_birth ? parent->squeeze_mem : 0;
        const uint64_t narrowed = c.mask & b.fence;
        r.set_mask = b.fence != 0 && narrowed != 0 ? narrowed : c.mask;
        if (r.set.cls == r.orig.cls && r.set.io == r.orig.io && r.set.mem == r.orig.mem && r.set_mask == r.orig_mask &&
            r.squeeze_mem == 0)
            continue;  // nothing to change and nothing inherited: nothing to record

        fresh[r.key] = r;
        Planned pl;
        pl.rec = r;
        pl.image = pr.image;
        pl.root = x.tree >= 0 && static_cast<size_t>(x.tree) < t.procs.size() ? t.procs[static_cast<size_t>(x.tree)].key : pr.key;
        const TreeInfo* ti = nullptr;
        for (const TreeInfo& tr : trees)
            if (tr.root == pl.root) ti = &tr;
        char b2[200];
        if (ti != nullptr && ti->why == Why::Behavior)
            std::snprintf(b2, sizeof(b2), "behavior: its tree (%s) used %.1f cores over the entry window while the machine was busy",
                          utf8(ti->image).c_str(), ti->cores);
        else if (ti != nullptr)
            std::snprintf(b2, sizeof(b2), "rule \"%s\": in the tree of %s", ti->rule.c_str(), utf8(ti->image).c_str());
        else
            std::snprintf(b2, sizeof(b2), "%s", why_name(x.why));
        pl.why = b2;
        p.demote.push_back(pl);
    }
    for (const auto& [k, r] : demoted_) {
        const int i = t.find(k);
        if (i < 0) {
            p.gone.push_back(k);
            continue;
        }
        if (heavy_now.count(k) != 0) continue;
        const Verdict& x = v[static_cast<size_t>(i)];
        std::string why = x.cls == Class::Protected ? std::string("protected now: ") + why_name(x.why)
                          : x.cls == Class::Heavy   ? std::string("out of scope, or a launched tree holds it")
                                                    : std::string("its tree is no longer heavy");
        p.release.emplace_back(k, why);
    }
    return p;
}

void Actuator::apply(const Plan& p) {
    for (const Planned& pl : p.demote) {
        const ProcRecord& r = pl.rec;
        const HANDLE h = open_key(r.key, kWrite);
        if (h == nullptr) continue;  // it exited since the plan
        const Current c = read_settings(h);
        bool cls_ok = true, io_ok = true, mem_ok = true, mask_ok = true;
        if (r.set.cls != c.cls) cls_ok = SetPriorityClass(h, r.set.cls) && GetPriorityClass(h) == r.set.cls;
        if (r.set.io != c.io) {
            ULONG back = 99;
            io_ok = nt::set_io_priority(h, r.set.io) == 0 && nt::io_priority(h, back) && back == r.set.io;
        }
        // One that was born squeezed stays at the squeeze's value: nothing here ever raises.
        if (r.set.mem != c.mem && !(r.squeeze_mem != 0 && c.mem == r.squeeze_mem)) {
            set_memory_priority(h, r.set.mem);
            mem_ok = memory_priority(h) == r.set.mem;
        }
        if (r.set_mask != c.mask) mask_ok = SetProcessAffinityMask(h, static_cast<DWORD_PTR>(r.set_mask)) != FALSE;
        CloseHandle(h);
        ProcRecord kept = r;
        if (!mask_ok) kept.set_mask = 0;  // refused (a job's affinity limit): not headroom's to manage
        demoted_[r.key] = kept;
        note("demote", Line()
                           .u("pid", r.key.pid)
                           .s("image", utf8(pl.image))
                           .u("root", pl.root.pid)
                           .u("set_class", r.set.cls)
                           .u("set_io", r.set.io)
                           .u("set_mem", r.set.mem)
                           .s("set_mask", hexmask(kept.set_mask))
                           .b("took", cls_ok && io_ok && mem_ok && mask_ok)
                           .s("why", pl.why));
    }
    for (const auto& [k, why] : p.release) {
        const auto it = demoted_.find(k);
        if (it == demoted_.end()) continue;
        const bool back = restore_process(it->second);
        note("release", Line().u("pid", k.pid).b("restored", back).s("why", why));
        demoted_.erase(it);
    }
    for (const Key& k : p.gone) demoted_.erase(k);
}

int Actuator::set_fence(uint64_t fence) {
    int moved = 0;
    for (auto& [k, r] : demoted_) {
        if (r.set_mask == 0) continue;  // not managed
        const uint64_t narrowed = r.orig_mask & fence;
        const uint64_t want = fence != 0 && narrowed != 0 ? narrowed : r.orig_mask;
        if (want == r.set_mask) continue;
        const HANDLE h = open_key(k, kWrite);
        if (h == nullptr) continue;
        DWORD_PTR pm = 0, sm = 0;
        GetProcessAffinityMask(h, &pm, &sm);
        if (pm != r.set_mask)
            r.set_mask = 0;  // someone else changed it since: theirs now (D22)
        else if (SetProcessAffinityMask(h, static_cast<DWORD_PTR>(want))) {
            r.set_mask = want;
            ++moved;
        }
        CloseHandle(h);
    }
    return moved;
}

int Actuator::mark_squeezed(ULONG mem) {
    int n = 0;
    for (auto& [k, r] : demoted_) {
        if (r.squeeze_mem != 0 || mem == 0 || mem >= r.set.mem) continue;
        r.squeeze_mem = mem;
        to_squeeze_.push_back(k);
        ++n;
    }
    if (n != 0 && !squeeze_open_) {  // this squeeze begins here: children born from now on may inherit it
        squeeze_open_ = true;
        squeeze_began_ = precise_now();  // compared with creation times: the precise clock (F27)
        squeeze_value_ = mem;
    }
    return n;
}

int Actuator::apply_squeeze(int* unmarked) {
    int n = 0, cleared = 0;
    for (const Key& k : to_squeeze_) {
        const auto it = demoted_.find(k);
        if (it == demoted_.end()) continue;
        const HANDLE h = open_key(k, kWrite);
        if (h == nullptr) continue;  // it exited: its record goes with the next plan
        if (memory_priority(h) == it->second.set.mem) {  // only what headroom set moves (D22)
            set_memory_priority(h, it->second.squeeze_mem);
            ++n;
        } else {
            // It holds something else: its own choice, or someone else's. The squeeze is not its
            // affair, and the mark goes, so that neither the lift nor a restore takes the value it
            // holds for headroom's.
            it->second.squeeze_mem = 0;
            ++cleared;
        }
        CloseHandle(h);
    }
    to_squeeze_.clear();
    if (unmarked != nullptr) *unmarked = cleared;
    return n;
}

int Actuator::lift_squeeze() {
    int n = 0;
    for (auto& [k, r] : demoted_) {
        if (r.squeeze_mem == 0) continue;
        if (const HANDLE h = open_key(k, kWrite)) {
            if (r.squeeze_mem != r.set.mem && memory_priority(h) == r.squeeze_mem) {
                set_memory_priority(h, r.set.mem);
                ++n;
            }
            CloseHandle(h);
        }
        r.squeeze_mem = 0;
    }
    to_squeeze_.clear();
    if (squeeze_open_) {  // remembered for children born under it and first seen after this (plan())
        // Stamped on the precise clock. On the coarse one this moment could read earlier than the
        // creation time of a child born a few milliseconds before it (F27): that child, born at
        // very low, then counted as born after the lift and kept very low for good (problem 3 of
        // the review of stage 2's fixes).
        squeeze_open_ = false;
        squeeze_lifted_ = precise_now();
        lifted_mem_ = squeeze_value_;
    }
    return n;
}

int Actuator::restore_all(const char* why) {
    int n = 0;
    for (const auto& [k, r] : demoted_) {
        const bool back = restore_process(r);
        if (back) ++n;
        note("restore", Line().u("pid", k.pid).b("restored", back).s("why", why));
    }
    demoted_.clear();
    return n;
}

std::vector<ProcRecord> Actuator::records() const {
    std::vector<ProcRecord> out;
    out.reserve(demoted_.size());
    for (const auto& [k, r] : demoted_) out.push_back(r);
    return out;
}

std::vector<char> pause_set(const Table& t, const std::vector<Key>& members, const std::unordered_set<Key, KeyHash>& seen,
                            const std::function<bool(const Proc&)>& shielded) {
    std::vector<char> in(t.procs.size(), 0);
    for (const Key& k : members) {
        const int i = t.find(k);
        if (i >= 0) in[static_cast<size_t>(i)] = 1;
    }
    for (size_t i = 0; i < t.procs.size(); ++i) {
        const Proc& p = t.procs[i];
        if (in[i] || seen.count(p.key) != 0) continue;  // not new: the classifier judged it
        if (shielded && shielded(p)) continue;
        for (int at = p.parent, hops = 0; at >= 0 && hops < 64; at = t.procs[static_cast<size_t>(at)].parent, ++hops) {
            const Proc& up = t.procs[static_cast<size_t>(at)];
            if (in[static_cast<size_t>(at)]) {
                in[i] = 1;
                break;
            }
            // Judged and left alone, or never headroom's to hold: it shields what it starts.
            if (seen.count(up.key) != 0 || (shielded && shielded(up))) break;
        }
    }
    return in;
}

// ---- selftest: on its own child processes only, each ended at the end

namespace {

// Verdicts for a real snapshot: every process in `root`'s subtree heavy by rule, the rest neutral.
std::vector<Verdict> mark_subtree(const Table& t, const Key& root, std::vector<TreeInfo>& trees) {
    std::vector<Verdict> v(t.procs.size());
    const int r = t.find(root);
    trees.clear();
    if (r < 0) return v;
    for (size_t i = 0; i < t.procs.size(); ++i) {
        // The hidden console's host stays out, as the classifier keeps it out (never-touch by name).
        if (iequals(t.procs[i].image, L"conhost.exe")) continue;
        for (int at = static_cast<int>(i), hops = 0; at >= 0 && hops < 64; at = t.procs[static_cast<size_t>(at)].parent, ++hops)
            if (at == r) {
                v[i] = Verdict{Class::Heavy, static_cast<int>(i) == r ? Why::Rule : Why::UnderRule, r};
                break;
            }
    }
    TreeInfo ti;
    ti.root = root;
    ti.image = t.procs[static_cast<size_t>(r)].image;
    ti.why = Why::Rule;
    ti.rule = "selftest";
    trees.push_back(ti);
    return v;
}

// Always with a hidden console (CREATE_NO_WINDOW), never DETACHED_PROCESS: a cmd with no console
// gives each console program it starts (ping here) a new, visible console, and with Windows
// Terminal as the default terminal each became a tab on the operator's desktop. Reported by
// another session on 2026-11-27, three tabs per selftest run; the hidden console is inherited.
bool start_child(const wchar_t* cmdline, DWORD priority_class, PROCESS_INFORMATION& pi) {
    std::wstring cmd = cmdline;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    return CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | priority_class, nullptr, nullptr,
                          &si, &pi) != FALSE;
}

void end_tree(DWORD root_pid, std::vector<HANDLE>& extra) {
    std::vector<uint8_t> scratch;
    Table t;
    if (take(t, scratch)) {
        for (const Proc& p : t.procs) {
            for (int at = p.parent, hops = 0; at >= 0 && hops < 64; at = t.procs[static_cast<size_t>(at)].parent, ++hops)
                if (t.procs[static_cast<size_t>(at)].key.pid == root_pid) {
                    if (const HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, p.key.pid)) extra.push_back(h);
                    break;
                }
        }
    }
    for (const HANDLE h : extra) {
        TerminateProcess(h, 0);
        WaitForSingleObject(h, 2000);
        CloseHandle(h);
    }
    extra.clear();
}

}  // namespace

void selftest_act(Checks& c) {
    // Who joins a pause, on a made-up table: a demoted shell M with a demoted child S; Q, which the
    // classifier saw and left alone, and Q's new child P; N1, new, and its new child N2; a new
    // headroom.exe W and its new child X.
    {
        Table made;
        const auto add = [&](DWORD pid, DWORD ppid, uint64_t created, const wchar_t* image) {
            Proc p;
            p.key = Key{pid, created};
            p.ppid = ppid;
            p.image = image;
            made.procs.push_back(p);
            return p.key;
        };
        const Key m = add(10, 0, 100, L"pwsh.exe"), s = add(17, 10, 105, L"node.exe"), q = add(11, 10, 110, L"app.exe");
        add(12, 11, 200, L"helper.exe");    // P
        add(13, 10, 210, L"cmd.exe");       // N1
        add(14, 13, 220, L"cl.exe");        // N2
        add(15, 10, 230, L"headroom.exe");  // W
        add(16, 15, 240, L"tool.exe");      // X
        link(made);
        const std::vector<char> in = pause_set(made, {m, s}, {m, s, q},
                                               [](const Proc& p) { return iequals(p.image, L"headroom.exe"); });
        const auto at = [&](DWORD pid) { return in[static_cast<size_t>(made.find(pid))] != 0; };
        check(c, at(10) && at(17) && at(13) && at(14) && !at(11) && !at(12) && !at(15) && !at(16),
              "act: a pause takes a tree's members and what they started since; what was left alone, or is headroom's, shields "
              "what it starts");
    }
    Topology topo;
    read_topology(topo);
    BucketSettings b;
    b.fence = bucket_mask(topo, 2, kReserveLast);
    std::vector<uint8_t> scratch;

    // A: cmd running ping twice in a row; the second ping is born after A is demoted.
    PROCESS_INFORMATION a{};
    if (!start_child(L"cmd.exe /c ping -n 2 127.0.0.1 >nul & ping -n 4 127.0.0.1 >nul", NORMAL_PRIORITY_CLASS, a)) {
        check(c, false, "act: a test tree starts");
        return;
    }
    CloseHandle(a.hThread);
    FILETIME cr{}, ex{}, ke{}, us{};
    GetProcessTimes(a.hProcess, &cr, &ex, &ke, &us);
    const Key ka{a.dwProcessId, ft64(cr)};
    Sleep(150);

    Actuator act;
    std::vector<TreeInfo> trees;
    Table t;
    take(t, scratch);
    std::vector<Verdict> v = mark_subtree(t, ka, trees);
    Actuator::Plan p = act.plan(t, v, trees, b, {});
    check(c, GetPriorityClass(a.hProcess) == NORMAL_PRIORITY_CLASS && !p.demote.empty(),
          "act: a plan changes nothing; the journal can be written before it is carried out");
    act.apply(p);
    DWORD_PTR pm = 0, sm = 0;
    GetProcessAffinityMask(a.hProcess, &pm, &sm);
    ULONG io = 99;
    nt::io_priority(a.hProcess, io);
    check(c, GetPriorityClass(a.hProcess) == BELOW_NORMAL_PRIORITY_CLASS && io == 1 &&
                 memory_priority(a.hProcess) == MEMORY_PRIORITY_LOW && pm == b.fence,
          "act: a heavy process is lowered: Below Normal, low I/O, low memory, the fence");

    // The squeeze (spec 9, level 2): marked in the record first, then the process drops to very low.
    const int marked = act.mark_squeezed(MEMORY_PRIORITY_VERY_LOW);
    bool all_marked = act.size() != 0;
    for (const ProcRecord& r : act.records())
        if (r.squeeze_mem != MEMORY_PRIORITY_VERY_LOW) all_marked = false;
    const bool not_yet = memory_priority(a.hProcess) == MEMORY_PRIORITY_LOW;
    const int squeezed = act.apply_squeeze();
    check(c, marked >= 1 && all_marked && not_yet && squeezed >= 1 && memory_priority(a.hProcess) == MEMORY_PRIORITY_VERY_LOW &&
                 act.mark_squeezed(MEMORY_PRIORITY_VERY_LOW) == 0,
          "act: the squeeze is marked first, then drops a demoted process's memory priority to very low");

    // The second ping, born of a demoted and squeezed parent, inherits both, and the parent's original.
    Sleep(1300);
    Table t2;
    take(t2, scratch);
    v = mark_subtree(t2, ka, trees);
    p = act.plan(t2, v, trees, b, {});
    bool inherited_orig = false, inherited_squeeze = false;
    DWORD ping2 = 0;
    for (const Actuator::Planned& pl : p.demote) {
        if (!iequals(pl.image, L"PING.EXE")) continue;
        ping2 = pl.rec.key.pid;
        if (pl.rec.orig.cls == NORMAL_PRIORITY_CLASS && pl.rec.set.cls == BELOW_NORMAL_PRIORITY_CLASS && pl.rec.orig_mask == topo.all)
            inherited_orig = true;
        if (pl.rec.orig.mem == MEMORY_PRIORITY_NORMAL && pl.rec.set.mem == MEMORY_PRIORITY_LOW &&
            pl.rec.squeeze_mem == MEMORY_PRIORITY_VERY_LOW)
            inherited_squeeze = true;
    }
    check(c, inherited_orig, "act: a child born after the demotion is recorded with its parent's original, not the demotion");
    act.apply(p);
    const HANDLE hp2 =
        ping2 != 0 ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_SET_INFORMATION, FALSE, ping2) : nullptr;
    const bool born_squeezed = hp2 != nullptr && memory_priority(hp2) == MEMORY_PRIORITY_VERY_LOW;
    const int lifted = act.lift_squeeze();
    const bool lifted_both = lifted >= 2 && memory_priority(a.hProcess) == MEMORY_PRIORITY_LOW && hp2 != nullptr &&
                             memory_priority(hp2) == MEMORY_PRIORITY_LOW;
    check(c, inherited_squeeze && born_squeezed && lifted_both,
          "act: a child born during the squeeze carries both of headroom's values, and lifting the squeeze reaches it too");

    // A demoted process that then goes to very low by its own choice (the second ping, set so
    // here): the next squeeze leaves it alone and takes its mark away, and the lift does not raise it.
    if (hp2 != nullptr) set_memory_priority(hp2, MEMORY_PRIORITY_VERY_LOW);
    act.mark_squeezed(MEMORY_PRIORITY_VERY_LOW);
    int unmarked = 0;
    act.apply_squeeze(&unmarked);
    bool own_unmarked = false;
    for (const ProcRecord& r : act.records())
        if (r.key.pid == ping2) own_unmarked = r.squeeze_mem == 0;
    const bool a_squeezed = memory_priority(a.hProcess) == MEMORY_PRIORITY_VERY_LOW;
    act.lift_squeeze();
    check(c, unmarked >= 1 && own_unmarked && a_squeezed && hp2 != nullptr && memory_priority(hp2) == MEMORY_PRIORITY_VERY_LOW &&
                 memory_priority(a.hProcess) == MEMORY_PRIORITY_LOW,
          "act: a demoted process at very low by its own choice is left out of the squeeze, and the lift does not raise it");
    if (hp2 != nullptr) CloseHandle(hp2);
    act.mark_squeezed(MEMORY_PRIORITY_VERY_LOW);  // squeezed again: the release below restores from there
    act.apply_squeeze();

    // Not heavy any more: everything goes back.
    std::vector<Verdict> neutral(t2.procs.size());
    p = act.plan(t2, neutral, {}, b, {});
    act.apply(p);
    GetProcessAffinityMask(a.hProcess, &pm, &sm);
    nt::io_priority(a.hProcess, io);
    check(c, act.size() == 0 && GetPriorityClass(a.hProcess) == NORMAL_PRIORITY_CLASS && io == 2 &&
                 memory_priority(a.hProcess) == MEMORY_PRIORITY_NORMAL && pm == topo.all,
          "act: releasing puts every setting back");

    // B: cmd runs one ping, then a second cmd that runs a ping. That second cmd and its ping are
    // born in the same second, under a parent that is demoted and, at that moment, squeezed; and
    // nothing looks at them until the squeeze has been lifted. What they hold then (Below Normal,
    // very low memory priority) is headroom's doing twice over, and not their original.
    PROCESS_INFORMATION bb{};
    bool late_ok = false, late_back = false;
    if (start_child(L"cmd.exe /c ping -n 2 127.0.0.1 >nul & cmd.exe /c ping -n 4 127.0.0.1 >nul", NORMAL_PRIORITY_CLASS, bb)) {
        CloseHandle(bb.hThread);
        GetProcessTimes(bb.hProcess, &cr, &ex, &ke, &us);
        const Key kb{bb.dwProcessId, ft64(cr)};
        Sleep(150);
        Actuator act2;
        Table tb;
        take(tb, scratch);
        v = mark_subtree(tb, kb, trees);
        act2.apply(act2.plan(tb, v, trees, b, {}));
        act2.mark_squeezed(MEMORY_PRIORITY_VERY_LOW);
        act2.apply_squeeze();
        Sleep(1300);          // the first ping ends; the inner cmd and its ping are born at very low
        act2.lift_squeeze();  // B is back at low; the two new ones still hold very low, on no record
        Table tb2;
        take(tb2, scratch);
        v = mark_subtree(tb2, kb, trees);
        p = act2.plan(tb2, v, trees, b, {});
        int as_parent = 0;
        std::vector<DWORD> late;
        for (const Actuator::Planned& pl : p.demote) {
            if (pl.rec.orig.cls == NORMAL_PRIORITY_CLASS && pl.rec.orig.mem == MEMORY_PRIORITY_NORMAL &&
                pl.rec.set.mem == MEMORY_PRIORITY_LOW && pl.rec.squeeze_mem == 0)
                ++as_parent;
            late.push_back(pl.rec.key.pid);
        }
        act2.apply(p);
        bool at_low = !late.empty();
        for (const DWORD pid : late) {
            const HANDLE seen = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (seen == nullptr || memory_priority(seen) != MEMORY_PRIORITY_LOW) at_low = false;
            if (seen != nullptr) CloseHandle(seen);
        }
        late_ok = p.demote.size() == 2 && as_parent == 2 && at_low;
        const std::vector<Verdict> no_longer(tb2.procs.size());
        act2.apply(act2.plan(tb2, no_longer, {}, b, {}));
        late_back = act2.size() == 0 && !late.empty();
        for (const DWORD pid : late) {
            const HANDLE seen = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (seen == nullptr || memory_priority(seen) != MEMORY_PRIORITY_NORMAL || GetPriorityClass(seen) != NORMAL_PRIORITY_CLASS)
                late_back = false;
            if (seen != nullptr) CloseHandle(seen);
        }
        std::vector<HANDLE> extra_b{bb.hProcess};
        end_tree(bb.dwProcessId, extra_b);
    }
    check(c, late_ok,
          "act: a child and its own child, born together under a squeezed parent and first seen after the lift, are recorded "
          "with the parent's originals and put back to what was set");
    check(c, late_back, "act: and releasing them puts the originals back, not what they inherited");

    // Never raised: an Idle process stays Idle; and a scope or an exclusion keeps a process out.
    PROCESS_INFORMATION idle{};
    const bool idle_ok = start_child(L"cmd.exe /c ping -n 3 127.0.0.1 >nul", IDLE_PRIORITY_CLASS, idle);
    bool stayed_idle = false, scoped_out = false, excluded = false;
    if (idle_ok) {
        CloseHandle(idle.hThread);
        GetProcessTimes(idle.hProcess, &cr, &ex, &ke, &us);
        const Key ki{idle.dwProcessId, ft64(cr)};
        Sleep(100);
        Table t3;
        take(t3, scratch);
        v = mark_subtree(t3, ki, trees);
        Actuator a2;
        p = a2.plan(t3, v, trees, b, {});
        for (const Actuator::Planned& pl : p.demote)
            if (pl.rec.key == ki) stayed_idle = pl.rec.set.cls == IDLE_PRIORITY_CLASS;
        a2.set_scope({ka});  // A's tree, not this one
        p = a2.plan(t3, v, trees, b, {});
        scoped_out = p.demote.empty() && p.heavy_out_of_scope > 0;
        a2.set_scope({});
        p = a2.plan(t3, v, trees, b, {idle.dwProcessId});
        excluded = std::none_of(p.demote.begin(), p.demote.end(), [&](const Actuator::Planned& pl) { return pl.rec.key == ki; });
        std::vector<HANDLE> extra{idle.hProcess};
        end_tree(idle.dwProcessId, extra);
    }
    check(c, stayed_idle, "act: lowered only: a process at Idle stays at Idle");
    check(c, scoped_out, "act: a heavy process outside the scope is counted and left alone");
    check(c, excluded, "act: an excluded process (a launched tree's, headroom's own) is left alone");

    std::vector<HANDLE> extra{a.hProcess};
    end_tree(a.dwProcessId, extra);
}

}  // namespace headroom
