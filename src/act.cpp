// headroom · act.cpp — see act.h.
#include "act.h"

#include <algorithm>
#include <cstdio>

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
    if (r.set.mem != r.orig.mem && c.mem == r.set.mem) {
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
    for (size_t i = 0; i < n; ++i) {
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
            const auto it = demoted_.find(t.procs[static_cast<size_t>(pr.parent)].key);
            if (it != demoted_.end()) parent = &it->second;
        }
        r.orig.cls = parent != nullptr && c.cls == parent->set.cls ? parent->orig.cls : c.cls;
        r.orig.io = parent != nullptr && c.io == parent->set.io ? parent->orig.io : c.io;
        r.orig.mem = parent != nullptr && c.mem == parent->set.mem ? parent->orig.mem : c.mem;
        r.orig_mask = parent != nullptr && parent->set_mask != 0 && c.mask == parent->set_mask ? parent->orig_mask : c.mask;
        // Lowered only, and the affinity narrowed, never widened or emptied.
        r.set.cls = class_rank(c.cls) > class_rank(b.to.cls) ? b.to.cls : c.cls;
        r.set.io = c.io > b.to.io ? b.to.io : c.io;
        r.set.mem = c.mem > b.to.mem ? b.to.mem : c.mem;
        const uint64_t narrowed = c.mask & b.fence;
        r.set_mask = b.fence != 0 && narrowed != 0 ? narrowed : c.mask;
        if (r.set.cls == r.orig.cls && r.set.io == r.orig.io && r.set.mem == r.orig.mem && r.set_mask == r.orig_mask)
            continue;  // nothing to change and nothing inherited: nothing to record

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
        if (r.set.mem != c.mem) {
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

    // The second ping, born of a demoted parent, inherits the demotion and the parent's original.
    Sleep(1300);
    Table t2;
    take(t2, scratch);
    v = mark_subtree(t2, ka, trees);
    p = act.plan(t2, v, trees, b, {});
    bool inherited_orig = false;
    for (const Actuator::Planned& pl : p.demote)
        if (iequals(pl.image, L"PING.EXE") && pl.rec.orig.cls == NORMAL_PRIORITY_CLASS && pl.rec.set.cls == BELOW_NORMAL_PRIORITY_CLASS &&
            pl.rec.orig_mask == topo.all)
            inherited_orig = true;
    check(c, inherited_orig, "act: a child born after the demotion is recorded with its parent's original, not the demotion");
    act.apply(p);

    // Not heavy any more: everything goes back.
    std::vector<Verdict> neutral(t2.procs.size());
    p = act.plan(t2, neutral, {}, b, {});
    act.apply(p);
    GetProcessAffinityMask(a.hProcess, &pm, &sm);
    nt::io_priority(a.hProcess, io);
    check(c, act.size() == 0 && GetPriorityClass(a.hProcess) == NORMAL_PRIORITY_CLASS && io == 2 &&
                 memory_priority(a.hProcess) == MEMORY_PRIORITY_NORMAL && pm == topo.all,
          "act: releasing puts every setting back");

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
