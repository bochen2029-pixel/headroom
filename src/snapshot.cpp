// headroom · snapshot.cpp — see snapshot.h.
#include "snapshot.h"

#include <unordered_set>

#include "nt.h"

namespace headroom {

int Table::find(DWORD pid) const {
    const auto it = by_pid.find(pid);
    return it == by_pid.end() ? -1 : it->second;
}

int Table::find(const Key& k) const {
    const int i = find(k.pid);
    return i >= 0 && procs[static_cast<size_t>(i)].key.created == k.created ? i : -1;
}

void link(Table& t) {
    t.by_pid.clear();
    t.by_pid.reserve(t.procs.size());
    for (size_t i = 0; i < t.procs.size(); ++i) {
        t.procs[i].parent = -1;
        t.procs[i].children.clear();
        t.by_pid[t.procs[i].key.pid] = static_cast<int>(i);
    }
    for (size_t i = 0; i < t.procs.size(); ++i) {
        Proc& p = t.procs[i];
        if (p.ppid == 0 || p.ppid == p.key.pid) continue;
        const auto it = t.by_pid.find(p.ppid);
        if (it == t.by_pid.end()) continue;  // the parent has exited
        Proc& q = t.procs[static_cast<size_t>(it->second)];
        // A younger process holds that PID now. One created at the very same instant is no parent
        // either: a process has to run before it can start another, and creation times are fine
        // enough to show it (F27). Strict, so that a recycled PID is never taken for a parent, even
        // at the clock's edge (the review of the blow's engine, 2).
        if (q.key.created >= p.key.created) continue;
        p.parent = it->second;
        q.children.push_back(static_cast<int>(i));
    }
}

bool take(Table& out, std::vector<uint8_t>& scratch) {
    if (!nt::process_table(scratch)) return false;
    out.t = now_s();
    out.procs.clear();
    nt::for_each_process(scratch, [&](const nt::ProcessEntry& e) {
        Proc p;
        p.key.pid = nt::pid_of(e.UniqueProcessId);
        p.key.created = static_cast<uint64_t>(e.CreateTime.QuadPart);
        p.ppid = nt::pid_of(e.InheritedFromUniqueProcessId);
        if (e.ImageName.Buffer != nullptr && e.ImageName.Length != 0)
            p.image.assign(e.ImageName.Buffer, e.ImageName.Length / sizeof(wchar_t));
        else if (p.key.pid == 0)
            p.image = L"Idle";
        p.session = e.SessionId;
        p.threads = e.NumberOfThreads;
        const uint8_t* end = e.NextEntryOffset != 0 ? reinterpret_cast<const uint8_t*>(&e) + e.NextEntryOffset
                                                    : scratch.data() + scratch.size();
        p.suspended = nt::all_threads_suspended(e, end);
        p.cpu = static_cast<uint64_t>(e.UserTime.QuadPart + e.KernelTime.QuadPart);
        p.commit = e.PagefileUsage;
        p.working_set = e.WorkingSetSize;
        p.io_read = static_cast<uint64_t>(e.ReadTransferCount.QuadPart);
        p.io_write = static_cast<uint64_t>(e.WriteTransferCount.QuadPart);
        p.io_other = static_cast<uint64_t>(e.OtherTransferCount.QuadPart);
        out.procs.push_back(std::move(p));
    });
    link(out);
    return true;
}

bool held_suspended(const std::vector<uint8_t>& scratch, const Key& k) {
    bool held = false;
    nt::for_each_process(scratch, [&](const nt::ProcessEntry& e) {
        if (nt::pid_of(e.UniqueProcessId) != k.pid || static_cast<uint64_t>(e.CreateTime.QuadPart) != k.created) return;
        const uint8_t* end = e.NextEntryOffset != 0 ? reinterpret_cast<const uint8_t*>(&e) + e.NextEntryOffset
                                                    : scratch.data() + scratch.size();
        held = nt::held_suspended(e, end);
    });
    return held;
}

void CpuHistory::add(const Table& t) {
    std::unordered_set<Key, KeyHash> live;
    live.reserve(t.procs.size());
    for (const Proc& p : t.procs) {
        live.insert(p.key);
        std::deque<Sample>& d = s_[p.key];
        d.push_back(Sample{t.t, p.cpu});
        while (d.size() > 2 && d.front().t < t.t - keep_s_) d.pop_front();
    }
    for (auto it = s_.begin(); it != s_.end();) {
        if (live.count(it->first) == 0)
            it = s_.erase(it);  // exited
        else
            ++it;
    }
}

double CpuHistory::cores(const Key& k, double window_s) const {
    const auto it = s_.find(k);
    if (it == s_.end() || it->second.size() < 2) return 0.0;
    const std::deque<Sample>& d = it->second;
    const Sample& last = d.back();
    // The earliest sample inside the window; with none older than the last, the one before it.
    size_t from = d.size() - 2;
    for (size_t i = 0; i + 1 < d.size(); ++i) {
        if (d[i].t >= last.t - window_s - 1e-3) {
            from = i;
            break;
        }
    }
    const double dt = last.t - d[from].t;
    if (dt <= 0 || last.cpu < d[from].cpu) return 0.0;
    return static_cast<double>(last.cpu - d[from].cpu) / 1e7 / dt;
}

double CpuHistory::age(const Key& k) const {
    const auto it = s_.find(k);
    if (it == s_.end() || it->second.empty()) return 0.0;
    return it->second.back().t - it->second.front().t;
}

void selftest_snapshot(Checks& c) {
    // Ancestry: a parent must have started no later than its child.
    Table t;
    const auto add = [&](DWORD pid, DWORD ppid, uint64_t created) {
        Proc p;
        p.key = Key{pid, created};
        p.ppid = ppid;
        t.procs.push_back(p);
    };
    add(10, 0, 100);   // 0: a root
    add(11, 10, 200);  // 1: its child
    add(12, 10, 50);   // 2: names PID 10, which started after it: recycled
    add(13, 99, 300);  // 3: names a PID that has exited
    add(14, 10, 100);  // 4: names PID 10, which was created at the very same instant: no parent of it
    link(t);
    check(c, t.procs[1].parent == 0 && t.procs[0].children.size() == 1, "snapshot: a parent that started first is linked");
    check(c, t.procs[2].parent == -1, "snapshot: a parent PID now held by a younger process is not linked");
    check(c, t.procs[4].parent == -1, "snapshot: nor one created at the same instant as its would-be child: a parent runs before it starts anything");
    check(c, t.procs[3].parent == -1, "snapshot: a parent that has exited is not linked");
    check(c, t.find(Key{11, 200}) == 1 && t.find(Key{11, 999}) == -1, "snapshot: lookup by PID and creation time");

    // CPU averages: one core for three seconds.
    CpuHistory h(30.0);
    Table s;
    s.procs.push_back(Proc{});
    s.procs[0].key = Key{42, 1};
    for (int i = 0; i <= 3; ++i) {
        s.t = i;
        s.procs[0].cpu = static_cast<uint64_t>(i) * 10000000ull;
        h.add(s);
    }
    check(c, h.cores(Key{42, 1}, 3.0) > 0.99 && h.cores(Key{42, 1}, 3.0) < 1.01, "snapshot: 1 core over 3 s reads as 1.0");
    check(c, h.cores(Key{42, 1}, 1.0) > 0.99 && h.cores(Key{42, 1}, 1.0) < 1.01, "snapshot: and over the last second");
    check(c, h.age(Key{42, 1}) > 2.99 && h.age(Key{42, 1}) < 3.01, "snapshot: it has been observed for 3 s");
    s.procs.clear();
    s.t = 4;
    h.add(s);
    check(c, h.cores(Key{42, 1}, 3.0) == 0.0, "snapshot: an exited process is forgotten");

    // The live table.
    std::vector<uint8_t> scratch;
    Table live;
    const bool ok = take(live, scratch);
    const int me = ok ? live.find(GetCurrentProcessId()) : -1;
    check(c, ok && me >= 0, "snapshot: the live table lists this process");
    check(c, me >= 0 && live.procs[static_cast<size_t>(me)].parent >= 0, "snapshot: this process has a validated parent");
}

}  // namespace headroom
