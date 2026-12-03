// headroom · trees.cpp — see trees.h.
#include "trees.h"

#include <algorithm>

#include "flatjson.h"
#include "nt.h"
#include "topology.h"

namespace headroom {

namespace {

// A member of `job`, opened to read and set its priorities; nullptr for anything else.
HANDLE open_member(DWORD pid, HANDLE job) {
    const HANDLE h =
        OpenProcess(PROCESS_SET_INFORMATION | PROCESS_QUERY_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (h == nullptr) return nullptr;
    BOOL in = FALSE;
    if (!IsProcessInJob(h, job, &in) || !in) {
        CloseHandle(h);
        return nullptr;
    }
    return h;
}

// Lowered only (D23): each setting moves down to `to` if it is above it, never up. Returns what it
// found before, with `changed` set when anything moved.
struct Before {
    DWORD cls = 0;
    ULONG io = 0, mem = 0;
    bool changed = false;
};

Before lower(HANDLE h, const Priorities& to) {
    Before b;
    b.cls = GetPriorityClass(h);
    if (b.cls != 0 && class_rank(b.cls) > class_rank(to.cls) && SetPriorityClass(h, to.cls)) b.changed = true;
    if (nt::io_priority(h, b.io) && b.io > to.io && nt::set_io_priority(h, to.io) == 0) b.changed = true;
    b.mem = memory_priority(h);
    if (b.mem > to.mem) {
        set_memory_priority(h, to.mem);
        b.changed = true;
    }
    return b;
}

// Compare, then restore (D22): only a setting that still holds what headroom set goes back.
// Returns whether anything was put back.
bool restore(HANDLE h, const TreeRecord& r) {
    bool any = false;
    if (GetPriorityClass(h) == r.set.cls && r.set.cls != r.orig.cls) any = SetPriorityClass(h, r.orig.cls) != FALSE || any;
    ULONG io = 0;
    if (nt::io_priority(h, io) && io == r.set.io && r.set.io != r.orig.io)
        any = nt::set_io_priority(h, r.orig.io) == 0 || any;
    if (memory_priority(h) == r.set.mem && r.set.mem != r.orig.mem) {
        set_memory_priority(h, r.orig.mem);
        any = true;
    }
    return any;
}

}  // namespace

bool set_job_affinity(HANDLE job, uint64_t mask) {
    // Only the affinity flag: no breakaway, no kill-on-close (invariant 4), no priority class (D23).
    JOBOBJECT_BASIC_LIMIT_INFORMATION b{};
    b.LimitFlags = JOB_OBJECT_LIMIT_AFFINITY;
    b.Affinity = static_cast<ULONG_PTR>(mask);
    return SetInformationJobObject(job, JobObjectBasicLimitInformation, &b, sizeof(b)) != FALSE;
}

std::vector<DWORD> job_members(HANDLE job, size_t first_guess) {
    // Asked again with more room until the list fits. The first version had room for 1024 and
    // returned nothing beyond that, which hid every member from a pause, a restore and the
    // listener check (the review of the suspend and config code, finding 8).
    std::vector<DWORD> out;
    size_t room = first_guess != 0 ? first_guess : 1;
    for (int tries = 0; tries < 12; ++tries) {
        std::vector<uint8_t> buf(sizeof(JOBOBJECT_BASIC_PROCESS_ID_LIST) + room * sizeof(ULONG_PTR));
        auto* l = reinterpret_cast<JOBOBJECT_BASIC_PROCESS_ID_LIST*>(buf.data());
        if (QueryInformationJobObject(job, JobObjectBasicProcessIdList, l, static_cast<DWORD>(buf.size()), nullptr)) {
            const ULONG_PTR* p = l->ProcessIdList;
            for (DWORD i = 0; i < l->NumberOfProcessIdsInList; ++i) out.push_back(static_cast<DWORD>(p[i]));
            return out;
        }
        if (GetLastError() != ERROR_MORE_DATA) return out;
        room = std::max<size_t>(room * 2, static_cast<size_t>(l->NumberOfAssignedProcesses) + 64);
    }
    return out;
}

int restore_job(HANDLE job, const TreeRecord& r, uint64_t full_mask) {
    set_job_affinity(job, full_mask);
    int n = 0;
    for (const DWORD pid : job_members(job)) {
        if (const HANDLE h = open_member(pid, job)) {
            if (restore(h, r)) ++n;
            CloseHandle(h);
        }
    }
    return n;
}

Trees::~Trees() {
    for (auto& [id, t] : trees_)
        if (t.job != nullptr) CloseHandle(t.job);
}

std::wstring Trees::job_name(const Key& root) {
    return L"Local\\headroom-tree-" + std::to_wstring(root.pid) + L"-" + std::to_wstring(root.created);
}

bool Trees::adopt(const Key& root, const Priorities& orig, const Priorities& set, uint64_t fence, HANDLE guard,
                  const std::function<bool(const TreeRecord&)>& journal, TreeRecord& out, std::string& err) {
    const std::wstring name = job_name(root);
    const HANDLE job = CreateJobObjectW(nullptr, name.c_str());
    if (job == nullptr) {
        err = "CreateJobObject failed (" + std::to_string(GetLastError()) + ")";
        return false;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(job);
        err = "a tree job by that name already exists";
        return false;
    }
    const ULONG_PTR id = next_++;
    JOBOBJECT_ASSOCIATE_COMPLETION_PORT acp{};
    acp.CompletionKey = reinterpret_cast<PVOID>(id);
    acp.CompletionPort = port_;
    bool ok = SetInformationJobObject(job, JobObjectAssociateCompletionPortInformation, &acp, sizeof(acp)) != FALSE &&
              set_job_affinity(job, fence);
    if (!ok) err = "could not set up the job (" + std::to_string(GetLastError()) + ")";
    // The guard's own handle, and the journal, come before the process is in the job (F14).
    TreeRecord rec{name, root, orig, set, 0};
    if (ok && guard != nullptr) {
        HANDLE remote = nullptr;
        if (DuplicateHandle(GetCurrentProcess(), job, guard, &remote, JOB_OBJECT_QUERY | JOB_OBJECT_SET_ATTRIBUTES, FALSE, 0))
            rec.guard_handle = static_cast<uint64_t>(reinterpret_cast<ULONG_PTR>(remote));
        guard_ = guard;
    }
    if (ok && journal && !journal(rec)) {
        ok = false;  // no journal entry, no fence (invariant 2): the wrapper runs the command on its own
        err = "the journal could not be written, so the tree is not adopted";
    }
    if (ok) {
        const HANDLE p = OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, root.pid);
        FILETIME c{}, e{}, k{}, u{};
        if (p == nullptr) {
            ok = false;
            err = "cannot open the process (" + std::to_string(GetLastError()) + ")";
        } else if (!GetProcessTimes(p, &c, &e, &k, &u) || ft64(c) != root.created) {
            ok = false;
            err = "the PID no longer names the process the wrapper started";
        } else if (!AssignProcessToJobObject(job, p)) {
            ok = false;
            err = "AssignProcessToJobObject failed (" + std::to_string(GetLastError()) + ")";
        }
        if (p != nullptr) CloseHandle(p);
    }
    if (!ok) {
        if (rec.guard_handle != 0) to_drop_.push_back(rec.guard_handle);  // once the journal no longer lists it
        CloseHandle(job);
        return false;
    }
    Tree t;
    t.rec = rec;
    t.job = job;
    trees_.emplace(id, t);
    fence_ = fence;
    out = t.rec;
    return true;
}

void Trees::drop_ended() {
    if (guard_ != nullptr)
        for (const uint64_t v : to_drop_)
            DuplicateHandle(guard_, reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(v)), nullptr, nullptr, 0, FALSE,
                            DUPLICATE_CLOSE_SOURCE);
    to_drop_.clear();
}

void Trees::set_fence(uint64_t mask) {
    fence_ = mask;
    for (auto& [id, t] : trees_)
        if (!t.exempt) set_job_affinity(t.job, mask);
}

int Trees::give_all(HANDLE guard_process) {
    guard_ = guard_process;
    to_drop_.clear();  // values in the previous guard, which took its handles with it
    int n = 0;
    std::vector<Key> roots;
    for (const auto& [id, t] : trees_) roots.push_back(t.rec.root);
    for (const Key& k : roots)
        if (give_to(guard_process, k) != 0) ++n;
    return n;
}

void Trees::on_port(DWORD msg, ULONG_PTR key, DWORD pid, std::vector<Key>& ended) {
    const auto it = trees_.find(key);
    if (it == trees_.end()) return;
    Tree& t = it->second;
    if (msg == JOB_OBJECT_MSG_NEW_PROCESS && !t.exempt) {
        if (const HANDLE h = open_member(pid, t.job)) {
            const Before b = lower(h, t.rec.set);
            if (b.changed)
                note("member_lowered", Line()
                                           .u("pid", pid)
                                           .u("root", t.rec.root.pid)
                                           .u("from_class", b.cls)
                                           .u("from_io", b.io)
                                           .u("from_mem", b.mem)
                                           .s("why", "a new member above its tree's priorities (D23)"));
            CloseHandle(h);
        }
    } else if (msg == JOB_OBJECT_MSG_ACTIVE_PROCESS_ZERO) {
        // The job's own count of every process that was ever in it: what the tree held, escapes
        // impossible (no breakaway), short-lived ones included (spec 15, the spawn-storm item).
        JOBOBJECT_BASIC_ACCOUNTING_INFORMATION a{};
        QueryInformationJobObject(t.job, JobObjectBasicAccountingInformation, &a, sizeof(a), nullptr);
        note("tree_end", Line()
                             .u("root", t.rec.root.pid)
                             .s("job", utf8(t.rec.job))
                             .u("total_processes", a.TotalProcesses)
                             .u("cpu_ms", static_cast<uint64_t>(a.TotalUserTime.QuadPart + a.TotalKernelTime.QuadPart) / 10000)
                             .s("why", "its last process exited"));
        ended.push_back(t.rec.root);
        // Closed by drop_ended() once the journal is written without this tree. Without this the
        // guard kept a handle per ended tree: +28 in 30 (guard-handles-before.txt).
        if (t.rec.guard_handle != 0) to_drop_.push_back(t.rec.guard_handle);
        CloseHandle(t.job);
        trees_.erase(it);
    }
}

bool Trees::find_by_pid(DWORD pid, Key& root) const {
    const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (h == nullptr) return false;
    // A tree started inside another sits in both jobs: the innermost, the one started last, is it.
    bool found = false;
    for (const auto& [id, t] : trees_) {
        BOOL in = FALSE;
        if (IsProcessInJob(h, t.job, &in) && in && (!found || t.rec.root.created > root.created)) {
            root = t.rec.root;
            found = true;
        }
    }
    CloseHandle(h);
    return found;
}

bool Trees::in_tree(const Key& root, DWORD pid) const {
    const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (h == nullptr) return false;
    BOOL in = FALSE;
    for (const auto& [id, t] : trees_)
        if (t.rec.root == root) IsProcessInJob(h, t.job, &in);
    CloseHandle(h);
    return in != FALSE;
}

std::vector<DWORD> Trees::members_of(const Key& root) const {
    for (const auto& [id, t] : trees_)
        if (t.rec.root == root) return job_members(t.job);
    return {};
}

bool Trees::is_exempt(const Key& root) const {
    for (const auto& [id, t] : trees_)
        if (t.rec.root == root) return t.exempt;
    return false;
}

void Trees::update_exemptions(DWORD fg_pid, const std::vector<DWORD>& audio_pids, double now, double fg_grace_s,
                              double audio_grace_s, uint64_t full_mask, bool all) {
    for (auto& [id, t] : trees_) {
        double until = all ? now : -1;
        const auto touches = [&](DWORD pid) {
            if (pid == 0) return false;
            const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (h == nullptr) return false;
            BOOL in = FALSE;
            const bool yes = IsProcessInJob(h, t.job, &in) && in;
            CloseHandle(h);
            return yes;
        };
        const bool fg = touches(fg_pid);
        if (fg) until = now + fg_grace_s;
        for (const DWORD pid : audio_pids)
            if (touches(pid)) until = std::max(until, now + audio_grace_s);
        if (until >= 0) {
            t.exempt_until = std::max(t.exempt_until, until);
            if (!t.exempt) {
                const int n = restore_job(t.job, t.rec, full_mask);
                t.exempt = true;
                note("exempt", Line()
                                   .u("root", t.rec.root.pid)
                                   .s("job", utf8(t.rec.job))
                                   .i("members_restored", n)
                                   .s("why", all  ? "the governor is paused (6.7)"
                                             : fg ? "it owns the foreground window (6.6)"
                                                  : "it has an active audio session (6.6)"));
            }
        } else if (t.exempt && now >= t.exempt_until) {
            set_job_affinity(t.job, fence_);
            for (const DWORD pid : job_members(t.job)) {
                if (const HANDLE h = open_member(pid, t.job)) {
                    lower(h, t.rec.set);
                    CloseHandle(h);
                }
            }
            t.exempt = false;
            note("reapply", Line().u("root", t.rec.root.pid).s("job", utf8(t.rec.job)).s("why", "the grace period passed"));
        }
    }
}

void Trees::restore_all(uint64_t full_mask) {
    for (auto& [id, t] : trees_) {
        const int n = restore_job(t.job, t.rec, full_mask);
        note("restore", Line().u("root", t.rec.root.pid).s("job", utf8(t.rec.job)).i("members_restored", n).s("why", "the daemon is stopping"));
        CloseHandle(t.job);
    }
    trees_.clear();
}

std::vector<TreeRecord> Trees::records() const {
    std::vector<TreeRecord> out;
    for (const auto& [id, t] : trees_) out.push_back(t.rec);
    return out;
}

uint64_t Trees::give_to(HANDLE guard_process, const Key& root) {
    for (auto& [id, t] : trees_) {
        if (!(t.rec.root == root)) continue;
        HANDLE remote = nullptr;
        if (guard_process == nullptr ||
            !DuplicateHandle(GetCurrentProcess(), t.job, guard_process, &remote, JOB_OBJECT_QUERY | JOB_OBJECT_SET_ATTRIBUTES,
                             FALSE, 0))
            return 0;
        t.rec.guard_handle = static_cast<uint64_t>(reinterpret_cast<ULONG_PTR>(remote));
        return t.rec.guard_handle;
    }
    return 0;
}

std::vector<DWORD> Trees::member_pids() const {
    std::vector<DWORD> out;
    for (const auto& [id, t] : trees_)
        for (const DWORD pid : job_members(t.job)) out.push_back(pid);
    return out;
}

std::string Trees::status_json() const {
    std::string j = "[";
    bool first = true;
    for (const auto& [id, t] : trees_) {
        if (!first) j += ",";
        first = false;
        const std::vector<DWORD> pids = job_members(t.job);
        JOBOBJECT_BASIC_ACCOUNTING_INFORMATION a{};
        QueryInformationJobObject(t.job, JobObjectBasicAccountingInformation, &a, sizeof(a), nullptr);
        std::string obj = Line()
                              .s("job", utf8(t.rec.job))
                              .u("root", t.rec.root.pid)
                              .i("members", static_cast<long long>(pids.size()))
                              .u("total_processes", a.TotalProcesses)
                              .b("exempt", t.exempt)
                              .str();
        obj.pop_back();  // reopen the object to add the member list
        obj += ",\"pids\":[";
        for (size_t i = 0; i < pids.size(); ++i) obj += (i ? "," : "") + std::to_string(pids[i]);
        j += obj + "]}";
    }
    return j + "]";
}

void selftest_trees(Checks& c) {
    // A tree of the selftest's own: cmd starting ping, created suspended and demoted as the
    // wrapper does, then adopted. Only these two processes are touched, and both are ended.
    Topology topo;
    read_topology(topo);
    const uint64_t full = topo.all, fence = bucket_mask(topo, 2, kReserveLast);
    const HANDLE port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
    std::wstring cmd = L"cmd.exe /c ping -n 4 127.0.0.1 >nul";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (port == nullptr || !CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE,
                                           CREATE_SUSPENDED | CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr,
                                           nullptr, &si, &pi)) {
        check(c, false, "trees: a test tree starts");
        if (port != nullptr) CloseHandle(port);
        return;
    }
    nt::set_io_priority(pi.hProcess, 1);
    set_memory_priority(pi.hProcess, MEMORY_PRIORITY_LOW);
    FILETIME cr{}, ex{}, ke{}, us{};
    GetProcessTimes(pi.hProcess, &cr, &ex, &ke, &us);
    const Key root{pi.dwProcessId, ft64(cr)};
    const Priorities orig{NORMAL_PRIORITY_CLASS, 2, MEMORY_PRIORITY_NORMAL};
    const Priorities set{BELOW_NORMAL_PRIORITY_CLASS, 1, MEMORY_PRIORITY_LOW};
    std::vector<HANDLE> mine{pi.hProcess};
    {
        std::vector<uint8_t> scratch;
        Table table;
        const int at = take(table, scratch) ? table.find(root) : -1;
        check(c, at >= 0 && held_suspended(scratch, root),
              "trees: a process created suspended is held: every thread has a suspend count");
        const int me = table.find(GetCurrentProcessId());
        check(c, me >= 0 && !table.procs[static_cast<size_t>(me)].suspended &&
                     !held_suspended(scratch, table.procs[static_cast<size_t>(me)].key),
              "trees: and a running one is not");
        Trees trees(port);
        TreeRecord rec;
        std::string err;
        const bool adopted = trees.adopt(root, orig, set, fence, nullptr, nullptr, rec, err);
        check(c, adopted, "trees: a suspended process is adopted into a new tree job");
        ResumeThread(pi.hThread);
        DWORD_PTR pm = 0, sm = 0;
        GetProcessAffinityMask(pi.hProcess, &pm, &sm);
        check(c, adopted && pm == fence, "trees: the fence is the root's affinity");
        Sleep(400);  // ping starts
        // The members are cmd, its console host (F20) and ping; ping is the child to check.
        const std::vector<DWORD> members = trees.member_pids();
        bool child_fenced = false;
        for (const DWORD pid : members) {
            if (pid == pi.dwProcessId) continue;
            const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
            if (h == nullptr) continue;
            mine.push_back(h);
            wchar_t img[1024];
            DWORD n = 1024;
            if (!QueryFullProcessImageNameW(h, 0, img, &n) || n < 9 || _wcsicmp(img + n - 9, L"\\PING.EXE") != 0) continue;
            DWORD_PTR cm = 0, cs = 0;
            child_fenced = GetProcessAffinityMask(h, &cm, &cs) && cm == fence &&
                           GetPriorityClass(h) == BELOW_NORMAL_PRIORITY_CLASS;
        }
        check(c, members.size() >= 2 && child_fenced, "trees: a child the root starts is in the tree, fenced and demoted");
        const HANDLE again = OpenJobObjectW(JOB_OBJECT_QUERY, FALSE, rec.job.c_str());
        const std::vector<DWORD> tight = again != nullptr ? job_members(again, 1) : std::vector<DWORD>();
        check(c, again != nullptr && tight.size() >= 2 && tight.size() == job_members(again).size(),
              "trees: the member list is whole when it does not fit the first buffer");
        if (again != nullptr) CloseHandle(again);
        check(c, trees.in_tree(root, pi.dwProcessId) && !trees.in_tree(root, GetCurrentProcessId()),
              "trees: who is in a tree is the job's own answer");
        trees.set_fence(full);
        GetProcessAffinityMask(pi.hProcess, &pm, &sm);
        check(c, pm == full, "trees: a new fence reaches the tree with one call");
        trees.set_fence(fence);
        ULONG io = 0;
        trees.restore_all(full);
        GetProcessAffinityMask(pi.hProcess, &pm, &sm);
        check(c, pm == full && GetPriorityClass(pi.hProcess) == NORMAL_PRIORITY_CLASS &&
                     nt::io_priority(pi.hProcess, io) && io == 2 && memory_priority(pi.hProcess) == MEMORY_PRIORITY_NORMAL,
              "trees: restoring lifts the fence and puts the priorities back");
        check(c, trees.size() == 0, "trees: and closes the tree");
    }
    for (const HANDLE h : mine) {
        TerminateProcess(h, 0);
        WaitForSingleObject(h, 2000);
        CloseHandle(h);
    }
    CloseHandle(pi.hThread);
    CloseHandle(port);

    // The guard's handle over a tree's life, with the selftest's own process standing in for the
    // guard: the journal sees the tree, carrying that handle, before its process is in the job,
    // and when the tree ends the daemon closes the handle (the guard never does). Its own port, so
    // nothing queued for the tree above is read as this one's.
    const HANDLE port2 = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
    std::wstring quick = L"cmd.exe /c exit 0";
    PROCESS_INFORMATION qi{};
    if (port2 == nullptr || !CreateProcessW(nullptr, quick.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED | CREATE_NO_WINDOW,
                                            nullptr, nullptr, &si, &qi)) {
        check(c, false, "trees: a second test tree starts");
        if (port2 != nullptr) CloseHandle(port2);
        return;
    }
    FILETIME c2{}, e2{}, k2{}, u2{};
    GetProcessTimes(qi.hProcess, &c2, &e2, &k2, &u2);
    const Key root2{qi.dwProcessId, ft64(c2)};
    bool journal_first = false;
    TreeRecord rec2;
    std::string err2;
    Trees t2(port2);
    std::string end_line;
    t2.set_log([&](const char* e, Line l) {
        if (std::string(e) == "tree_end") end_line = l.str();
    });
    TreeRecord rec0;
    std::string err0;
    const bool refused0 = !t2.adopt(root2, orig, set, full, GetCurrentProcess(), [](const TreeRecord&) { return false; }, rec0, err0);
    t2.drop_ended();  // the guard's handle to the job that was not used
    const HANDLE left = OpenJobObjectW(JOB_OBJECT_QUERY, FALSE, Trees::job_name(root2).c_str());
    check(c, refused0 && t2.size() == 0 && left == nullptr && !err0.empty(),
          "trees: when the journal cannot be written the tree is not adopted, and no job is left behind (invariant 2)");
    if (left != nullptr) CloseHandle(left);
    const bool adopted2 = t2.adopt(
        root2, orig, set, full, GetCurrentProcess(),
        [&](const TreeRecord& r) {
            BOOL in = TRUE;
            journal_first = r.guard_handle != 0 &&
                            IsProcessInJob(qi.hProcess, reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(r.guard_handle)), &in) &&
                            !in;
            return true;
        },
        rec2, err2);
    check(c, adopted2 && journal_first,
          "trees: the journal sees a new tree, with the guard's own handle to it, before its process is in the job");
    ResumeThread(qi.hThread);
    const ULONGLONG until = GetTickCount64() + 5000;
    while (t2.size() != 0 && GetTickCount64() < until) {
        DWORD msg = 0;
        ULONG_PTR key = 0;
        LPOVERLAPPED ov = nullptr;
        if (GetQueuedCompletionStatus(port2, &msg, &key, &ov, 200)) {
            std::vector<Key> ended;
            t2.on_port(msg, key, static_cast<DWORD>(reinterpret_cast<ULONG_PTR>(ov)), ended);
        }
    }
    DWORD flags = 0;
    const bool open_until_dropped =
        GetHandleInformation(reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(rec2.guard_handle)), &flags) != FALSE;
    t2.drop_ended();  // where the daemon writes the journal first
    check(c, adopted2 && open_until_dropped, "trees: an ended tree's guard handle stays open until the journal no longer lists it");
    check(c, adopted2 && t2.size() == 0 &&
                 !GetHandleInformation(reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(rec2.guard_handle)), &flags),
          "trees: when the tree ends, the daemon closes the guard's handle to it");
    Flat ended_fields;
    check(c, Flat::parse(end_line, ended_fields) && ended_fields.u64("total_processes") >= 1,
          "trees: a tree's end is logged with the job's count of every process it ever held");
    TerminateProcess(qi.hProcess, 0);
    WaitForSingleObject(qi.hProcess, 2000);
    CloseHandle(qi.hThread);
    CloseHandle(qi.hProcess);
    CloseHandle(port2);
}

}  // namespace headroom
