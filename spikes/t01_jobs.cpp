// spikes/t01_jobs.cpp — claim T1, with A10 and A11 and the job half of F14, F17 and F19: what job
// objects actually do on this machine to a Node process tree, launched the way `headroom run`
// would launch it and tagged late the way a rule would.
//
// CLASS: quiet. Every process it touches is one it started: about a dozen node.exe processes
// running spikes/t01_tree.js, and a few sleeping copies of itself. Each node process exits by
// itself within 60 s whatever happens, and the spike ends everything it started before it exits.
// A PID read from a node record is acted on only if the image is node.exe and the process was
// created after this run began. It never opens, tags or signals a process it did not start.
//
// Cases:
//   A  wrapper path: node created suspended, assigned to a fresh job (no breakaway, no
//      kill-on-close), resumed. Two rounds of children and grandchildren, one detached child per
//      round. Who ends up in the job, what the completion port reports, what killing the root does.
//   B  the process-creation attribute PROC_THREAD_ATTRIBUTE_JOB_LIST: in the job before its first
//      instruction? (A11)
//   C  late tagging: node started outside any job of ours, round 1 spawned, the root then assigned
//      to a fresh job, round 2 spawned. Do the new children start, where do they land, and does
//      killing the root still take its children down? (A10)
//   C2 the same, but the root is tagged after it starts and before it has spawned anything, so
//      node's own kill-on-close job does not exist yet when ours is attached. Separates "tagged
//      late" from "tagged after node made its job".
//   D  breakaway: a process in a job that does not allow it asks for CREATE_BREAKAWAY_FROM_JOB;
//      then the same in a job that does.
//   E  a named job whose last handle is closed while it still has a member: can it be reopened by
//      name, do its limits stay in force, can the member's priority class be changed? (F14)
//   F  a job priority-class limit of Below Normal applied to a process its launcher started at
//      Idle: lowered, or raised? (F19)
//
// Output: a report for people, then one JSON line to paste into the lab notebook.
// Exit:   0 measured, 2 could not measure (node not found, or a case could not start).
//         --keep leaves the run folder (build\spikes\t01-run-<pid>) for inspection.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <iterator>
#include <map>
#include <string>
#include <vector>

namespace {

std::wstring g_self;
std::wstring g_node;
std::wstring g_script;
uint64_t g_start = 0;  // when this run began: a process created earlier is never ours

uint64_t ft64(const FILETIME& f) { return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; }

uint64_t now_ft() {
    FILETIME f{};
    GetSystemTimeAsFileTime(&f);
    return ft64(f);
}

std::wstring self_path() {
    std::vector<wchar_t> buf(32768);
    const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    return std::wstring(buf.data(), n);
}

std::wstring dir_of(const std::wstring& p) {
    const size_t s = p.find_last_of(L"\\/");
    return s == std::wstring::npos ? std::wstring(L".") : p.substr(0, s);
}

std::wstring full_path(const std::wstring& p) {
    std::vector<wchar_t> buf(32768);
    const DWORD n = GetFullPathNameW(p.c_str(), static_cast<DWORD>(buf.size()), buf.data(), nullptr);
    return n != 0 ? std::wstring(buf.data(), n) : p;
}

std::string utf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::string jesc(const std::string& s) {
    std::string o;
    for (const char c : s) {
        if (c == '"' || c == '\\') o += '\\';
        if (static_cast<unsigned char>(c) >= 0x20) o += c;
    }
    return o;
}

const char* jb(bool b) { return b ? "true" : "false"; }

bool exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

bool touch(const std::wstring& p) {
    const HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    return true;
}

std::string slurp(const std::wstring& p) {
    const HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    std::string s;
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(h, buf, sizeof(buf), &got, nullptr) && got != 0) s.append(buf, got);
    CloseHandle(h);
    return s;
}

// Deletes a folder this spike created, and everything in it. Never follows a reparse point.
void remove_tree(const std::wstring& dir) {
    WIN32_FIND_DATAW fd{};
    const HANDLE f = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (f != INVALID_HANDLE_VALUE) {
        do {
            const std::wstring name = fd.cFileName;
            if (name == L"." || name == L"..") continue;
            const std::wstring p = dir + L"\\" + name;
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
                (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0)
                remove_tree(p);
            else
                DeleteFileW(p.c_str());
        } while (FindNextFileW(f, &fd));
        FindClose(f);
    }
    RemoveDirectoryW(dir.c_str());
}

long long jnum(const std::string& s, const char* key) {
    const std::string k = std::string("\"") + key + "\":";
    const size_t at = s.find(k);
    if (at == std::string::npos) return -1;
    return std::strtoll(s.c_str() + at + k.size(), nullptr, 10);
}

std::string jstr(const std::string& s, const char* key) {
    const std::string k = std::string("\"") + key + "\":\"";
    const size_t at = s.find(k);
    if (at == std::string::npos) return {};
    const size_t from = at + k.size();
    const size_t to = s.find('"', from);
    return to == std::string::npos ? std::string() : s.substr(from, to - from);
}

struct Rec {
    DWORD pid = 0;
    DWORD ppid = 0;
    std::string role;
    std::string tag;
};

std::vector<std::wstring> list_json(const std::wstring& dir, const wchar_t* prefix) {
    std::vector<std::wstring> out;
    WIN32_FIND_DATAW fd{};
    const HANDLE f = FindFirstFileW((dir + L"\\" + prefix + L"*").c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return out;
    do {
        const std::wstring n = fd.cFileName;
        if (n.size() > 5 && n.compare(n.size() - 5, 5, L".json") == 0) out.push_back(dir + L"\\" + n);
    } while (FindNextFileW(f, &fd));
    FindClose(f);
    return out;
}

std::vector<Rec> read_recs(const std::wstring& dir) {
    std::vector<Rec> out;
    for (const std::wstring& p : list_json(dir, L"rec-")) {
        const std::string s = slurp(p);
        const long long pid = jnum(s, "pid");
        const long long ppid = jnum(s, "ppid");
        if (pid <= 0) continue;
        Rec r;
        r.pid = static_cast<DWORD>(pid);
        r.ppid = ppid > 0 ? static_cast<DWORD>(ppid) : 0;
        r.role = jstr(s, "role");
        r.tag = jstr(s, "tag");
        out.push_back(r);
    }
    return out;
}

std::vector<std::string> read_errs(const std::wstring& dir) {
    std::vector<std::string> out;
    for (const std::wstring& p : list_json(dir, L"err-")) out.push_back(slurp(p));
    return out;
}

size_t wait_recs(const std::wstring& dir, size_t want, DWORD timeout_ms) {
    const ULONGLONG until = GetTickCount64() + timeout_ms;
    for (;;) {
        const size_t n = read_recs(dir).size();
        if (n >= want || GetTickCount64() >= until) return n;
        Sleep(50);
    }
}

bool alive(HANDLE h) { return WaitForSingleObject(h, 0) == WAIT_TIMEOUT; }

bool in_job(HANDLE proc, HANDLE job) {
    BOOL b = FALSE;
    return IsProcessInJob(proc, job, &b) && b;
}

// A handle to a node process this spike started, or nullptr. See the header: image must be
// node.exe and the creation time after the start of this run.
HANDLE open_ours(DWORD pid) {
    const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE | PROCESS_TERMINATE, FALSE, pid);
    if (h == nullptr) return nullptr;
    wchar_t img[2048];
    DWORD n = static_cast<DWORD>(std::size(img));
    bool ok = QueryFullProcessImageNameW(h, 0, img, &n) != FALSE && n >= 9 &&
              _wcsicmp(img + n - 9, L"\\node.exe") == 0;
    FILETIME c{}, e{}, k{}, u{};
    ok = ok && GetProcessTimes(h, &c, &e, &k, &u) && ft64(c) >= g_start;
    if (!ok) {
        CloseHandle(h);
        return nullptr;
    }
    return h;
}

std::vector<DWORD> job_pids(HANDLE job) {
    std::vector<BYTE> buf(sizeof(JOBOBJECT_BASIC_PROCESS_ID_LIST) + 512 * sizeof(ULONG_PTR));
    auto* l = reinterpret_cast<JOBOBJECT_BASIC_PROCESS_ID_LIST*>(buf.data());
    std::vector<DWORD> out;
    if (!QueryInformationJobObject(job, JobObjectBasicProcessIdList, l, static_cast<DWORD>(buf.size()), nullptr))
        return out;
    const ULONG_PTR* p = l->ProcessIdList;
    for (DWORD i = 0; i < l->NumberOfProcessIdsInList; ++i) out.push_back(static_cast<DWORD>(p[i]));
    return out;
}

struct Port {
    HANDLE port = nullptr;
    int new_proc = 0, exit_proc = 0, abnormal = 0, zero = 0, other = 0;
    std::vector<DWORD> new_pids;
};

bool attach_port(HANDLE job, Port& p) {
    p.port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
    if (p.port == nullptr) return false;
    JOBOBJECT_ASSOCIATE_COMPLETION_PORT acp{};
    acp.CompletionKey = job;
    acp.CompletionPort = p.port;
    return SetInformationJobObject(job, JobObjectAssociateCompletionPortInformation, &acp, sizeof(acp)) != FALSE;
}

void drain(Port& p) {
    DWORD msg = 0;
    ULONG_PTR key = 0;
    LPOVERLAPPED ov = nullptr;
    while (p.port != nullptr && GetQueuedCompletionStatus(p.port, &msg, &key, &ov, 0)) {
        const DWORD pid = static_cast<DWORD>(reinterpret_cast<ULONG_PTR>(ov));
        switch (msg) {
            case JOB_OBJECT_MSG_NEW_PROCESS:
                ++p.new_proc;
                p.new_pids.push_back(pid);
                break;
            case JOB_OBJECT_MSG_EXIT_PROCESS: ++p.exit_proc; break;
            case JOB_OBJECT_MSG_ABNORMAL_EXIT_PROCESS: ++p.abnormal; break;
            case JOB_OBJECT_MSG_ACTIVE_PROCESS_ZERO: ++p.zero; break;
            default: ++p.other; break;
        }
    }
}

bool start_node(const std::wstring& dir, DWORD flags, PROCESS_INFORMATION& pi) {
    std::wstring cmd = L"\"" + g_node + L"\" \"" + g_script + L"\" root \"" + dir + L"\" r0";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    return CreateProcessW(g_node.c_str(), cmd.data(), nullptr, nullptr, FALSE, flags | CREATE_NO_WINDOW, nullptr,
                          nullptr, &si, &pi) != FALSE;
}

// A copy of this exe. With a job, it is created inside that job through the job-list attribute.
bool start_self(const std::wstring& args, DWORD flags, HANDLE job, PROCESS_INFORMATION& pi) {
    std::wstring cmd = L"\"" + g_self + L"\" " + args;
    if (job == nullptr) {
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        return CreateProcessW(g_self.c_str(), cmd.data(), nullptr, nullptr, FALSE, flags | CREATE_NO_WINDOW, nullptr,
                              nullptr, &si, &pi) != FALSE;
    }
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<BYTE> buf(size);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(buf.data());
    if (!InitializeProcThreadAttributeList(attrs, 1, 0, &size)) return false;
    HANDLE jobs[1] = {job};
    bool ok = UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, jobs, sizeof(jobs), nullptr,
                                        nullptr) != FALSE;
    if (ok) {
        STARTUPINFOEXW si{};
        si.StartupInfo.cb = sizeof(si);
        si.lpAttributeList = attrs;
        ok = CreateProcessW(g_self.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                            flags | CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr,
                            &si.StartupInfo, &pi) != FALSE;
    }
    const DWORD err = GetLastError();
    DeleteProcThreadAttributeList(attrs);
    SetLastError(err);
    return ok;
}

void end_process(PROCESS_INFORMATION& pi) {
    if (pi.hProcess != nullptr) {
        TerminateProcess(pi.hProcess, 0);
        WaitForSingleObject(pi.hProcess, 5000);
        CloseHandle(pi.hProcess);
    }
    if (pi.hThread != nullptr) CloseHandle(pi.hThread);
    pi = PROCESS_INFORMATION{};
}

const char* class_name(DWORD c) {
    switch (c) {
        case IDLE_PRIORITY_CLASS: return "idle";
        case BELOW_NORMAL_PRIORITY_CLASS: return "below_normal";
        case NORMAL_PRIORITY_CLASS: return "normal";
        case ABOVE_NORMAL_PRIORITY_CLASS: return "above_normal";
        case HIGH_PRIORITY_CLASS: return "high";
        case REALTIME_PRIORITY_CLASS: return "realtime";
        case 0: return "unreadable";
        default: return "other";
    }
}

std::string flag_names(DWORD f) {
    struct Name {
        DWORD bit;
        const char* name;
    };
    static const Name kNames[] = {
        {JOB_OBJECT_LIMIT_WORKINGSET, "WORKINGSET"},
        {JOB_OBJECT_LIMIT_PROCESS_TIME, "PROCESS_TIME"},
        {JOB_OBJECT_LIMIT_JOB_TIME, "JOB_TIME"},
        {JOB_OBJECT_LIMIT_ACTIVE_PROCESS, "ACTIVE_PROCESS"},
        {JOB_OBJECT_LIMIT_AFFINITY, "AFFINITY"},
        {JOB_OBJECT_LIMIT_PRIORITY_CLASS, "PRIORITY_CLASS"},
        {JOB_OBJECT_LIMIT_PRESERVE_JOB_TIME, "PRESERVE_JOB_TIME"},
        {JOB_OBJECT_LIMIT_SCHEDULING_CLASS, "SCHEDULING_CLASS"},
        {JOB_OBJECT_LIMIT_PROCESS_MEMORY, "PROCESS_MEMORY"},
        {JOB_OBJECT_LIMIT_JOB_MEMORY, "JOB_MEMORY"},
        {JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION, "DIE_ON_UNHANDLED_EXCEPTION"},
        {JOB_OBJECT_LIMIT_BREAKAWAY_OK, "BREAKAWAY_OK"},
        {JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK, "SILENT_BREAKAWAY_OK"},
        {JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE, "KILL_ON_JOB_CLOSE"},
        {JOB_OBJECT_LIMIT_SUBSET_AFFINITY, "SUBSET_AFFINITY"},
    };
    std::string s;
    DWORD rest = f;
    for (const Name& n : kNames) {
        if ((f & n.bit) == 0) continue;
        if (!s.empty()) s += '|';
        s += n.name;
        rest &= ~n.bit;
    }
    if (rest != 0) {
        char b[32];
        std::snprintf(b, sizeof(b), "%s0x%lX", s.empty() ? "" : "|", static_cast<unsigned long>(rest));
        s += b;
    }
    return s.empty() ? "none" : s;
}

// ------------------------------------------------------------------ the state this spike starts in
struct Own {
    BOOL in_job = FALSE;
    bool limits_ok = false;
    DWORD limits_err = 0;
    DWORD flags = 0;
    bool acct_ok = false;
    DWORD active = 0;
};

Own own_job() {
    Own o;
    IsProcessInJob(GetCurrentProcess(), nullptr, &o.in_job);
    if (!o.in_job) return o;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
    o.limits_ok = QueryInformationJobObject(nullptr, JobObjectExtendedLimitInformation, &li, sizeof(li), nullptr) != FALSE;
    if (o.limits_ok)
        o.flags = li.BasicLimitInformation.LimitFlags;
    else
        o.limits_err = GetLastError();
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION acc{};
    o.acct_ok = QueryInformationJobObject(nullptr, JobObjectBasicAccountingInformation, &acc, sizeof(acc), nullptr) != FALSE;
    if (o.acct_ok) o.active = acc.ActiveProcesses;
    return o;
}

// ------------------------------------------------------------------ cases A and C: the Node tree
struct Tracked {
    Rec rec;
    HANDLE h = nullptr;
    bool valid = false;
    bool in_ours = false;
    bool in_any = false;
    bool alive_after = false;
    DWORD exit_code = 0;  // read when it is found dead after the root was killed: who killed it
};

struct TreeResult {
    bool started = false;
    BOOL assigned = FALSE;
    DWORD assign_err = 0;
    size_t r1 = 0;  // records after round 1 (expect 6: root + five)
    size_t r2 = 0;  // records after round 2 (expect 11)
    bool root_alive_after_r2 = false;
    bool root_pid_matches = false;  // the process we created is the one that wrote the root record
    std::vector<Tracked> procs;
    std::vector<DWORD> job_list;
    std::map<std::string, int> census;  // the job's members by image name
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION acc{};
    int port_new = 0;
    size_t port_new_matching = 0;  // NEW_PROCESS messages whose PID is one of the records
    std::vector<std::string> errs;
};

// Members of a job this spike created, by image name. Query access only.
std::map<std::string, int> census(const std::vector<DWORD>& pids) {
    std::map<std::string, int> m;
    for (const DWORD pid : pids) {
        std::string name = "unreadable";
        const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (h != nullptr) {
            wchar_t img[2048];
            DWORD n = static_cast<DWORD>(std::size(img));
            if (QueryFullProcessImageNameW(h, 0, img, &n)) {
                const std::wstring p(img, n);
                const size_t s = p.find_last_of(L'\\');
                name = utf8(s == std::wstring::npos ? p : p.substr(s + 1));
            }
            CloseHandle(h);
        }
        ++m[name];
    }
    return m;
}

enum class Tag { AtBirth, AfterRound1, BeforeRound1 };

int role_rank(const std::string& r) {
    if (r == "root") return 0;
    if (r == "child") return 1;
    if (r == "grandchild") return 2;
    return 3;
}

TreeResult run_tree(const std::wstring& dir, Tag when) {
    TreeResult t;
    CreateDirectoryW(dir.c_str(), nullptr);
    const HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job == nullptr) return t;
    Port port;
    attach_port(job, port);

    PROCESS_INFORMATION root{};
    if (when == Tag::AtBirth) {
        // The wrapper path: created suspended, put in the job, then allowed to run.
        if (!start_node(dir, CREATE_SUSPENDED, root)) {
            CloseHandle(job);
            return t;
        }
        t.assigned = AssignProcessToJobObject(job, root.hProcess);
        if (!t.assigned) t.assign_err = GetLastError();
        ResumeThread(root.hThread);
    } else {
        if (when == Tag::BeforeRound1) touch(dir + L"\\hold1");
        if (!start_node(dir, 0, root)) {
            CloseHandle(job);
            return t;
        }
    }
    t.started = true;

    if (when == Tag::BeforeRound1) {
        // Running, but has not spawned anything yet: node has not made its own job.
        wait_recs(dir, 1, 15000);
        t.assigned = AssignProcessToJobObject(job, root.hProcess);
        if (!t.assigned) t.assign_err = GetLastError();
        touch(dir + L"\\go1");
    }
    t.r1 = wait_recs(dir, 6, 15000);
    if (when == Tag::AfterRound1) {
        // The rule path: the root has been running and has children; only now is it tagged.
        t.assigned = AssignProcessToJobObject(job, root.hProcess);
        if (!t.assigned) t.assign_err = GetLastError();
    }
    touch(dir + L"\\go2");
    t.r2 = wait_recs(dir, 11, 15000);
    Sleep(300);
    t.root_alive_after_r2 = alive(root.hProcess);

    for (const Rec& r : read_recs(dir)) {
        Tracked k;
        k.rec = r;
        k.h = open_ours(r.pid);
        k.valid = k.h != nullptr;
        if (k.valid) {
            k.in_ours = in_job(k.h, job);
            k.in_any = in_job(k.h, nullptr);
        }
        t.procs.push_back(k);
    }
    std::sort(t.procs.begin(), t.procs.end(), [](const Tracked& a, const Tracked& b) {
        if (a.rec.tag != b.rec.tag) return a.rec.tag < b.rec.tag;
        if (role_rank(a.rec.role) != role_rank(b.rec.role)) return role_rank(a.rec.role) < role_rank(b.rec.role);
        return a.rec.pid < b.rec.pid;
    });
    for (const Tracked& k : t.procs)
        if (k.rec.role == "root") t.root_pid_matches = k.rec.pid == root.dwProcessId;
    t.job_list = job_pids(job);
    t.census = census(t.job_list);
    QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &t.acc, sizeof(t.acc), nullptr);
    drain(port);
    t.port_new = port.new_proc;
    for (const Tracked& k : t.procs)
        if (std::find(port.new_pids.begin(), port.new_pids.end(), k.rec.pid) != port.new_pids.end()) ++t.port_new_matching;

    // What does killing the root take with it? Exit code 1 is the spike's own TerminateProcess
    // of the root; anything else that died was ended by something else, and its code says what.
    TerminateProcess(root.hProcess, 1);
    WaitForSingleObject(root.hProcess, 5000);
    Sleep(1500);
    for (Tracked& k : t.procs) {
        k.alive_after = k.valid && alive(k.h);
        if (k.valid && !k.alive_after) GetExitCodeProcess(k.h, &k.exit_code);
    }
    t.errs = read_errs(dir);

    // End everything this case started: the stop file, the job, then any straggler we hold.
    touch(dir + L"\\stop");
    Sleep(400);
    TerminateJobObject(job, 0);
    for (Tracked& k : t.procs)
        if (k.valid && alive(k.h)) TerminateProcess(k.h, 0);
    for (Tracked& k : t.procs) {
        if (!k.valid) continue;
        WaitForSingleObject(k.h, 3000);
        CloseHandle(k.h);
        k.h = nullptr;
    }
    CloseHandle(root.hThread);
    CloseHandle(root.hProcess);
    if (port.port != nullptr) CloseHandle(port.port);
    CloseHandle(job);
    return t;
}

// ------------------------------------------------------------------ case B: born in the job
struct BornIn {
    bool started = false;
    DWORD err = 0;
    bool in_job_while_suspended = false;
};

BornIn case_b() {
    BornIn r;
    const HANDLE job = CreateJobObjectW(nullptr, nullptr);
    PROCESS_INFORMATION pi{};
    r.started = start_self(L"--sleep 3000", CREATE_SUSPENDED, job, pi);
    if (!r.started) {
        r.err = GetLastError();
    } else {
        r.in_job_while_suspended = in_job(pi.hProcess, job);
        end_process(pi);
    }
    CloseHandle(job);
    return r;
}

// ------------------------------------------------------------------ case D: breakaway
struct Breakaway {
    bool started = false;
    DWORD result = 0xFFFFFFFFu;  // the error CreateProcess gave inside the job; 0 = it succeeded
};

Breakaway try_breakaway(DWORD job_flags) {
    Breakaway b;
    const HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job_flags != 0) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags = job_flags;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof(li));
    }
    PROCESS_INFORMATION pi{};
    b.started = start_self(L"--try-breakaway", 0, job, pi);
    if (b.started) {
        WaitForSingleObject(pi.hProcess, 10000);
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        b.result = code;
        end_process(pi);
    }
    TerminateJobObject(job, 0);
    CloseHandle(job);
    return b;
}

// ------------------------------------------------------------------ case E: the last handle closed
struct Orphaned {
    bool started = false;
    DWORD class_in_job = 0;
    BOOL set_while_open = FALSE;
    DWORD class_after_set = 0;
    bool reopen_while_open = false;
    bool reopen_after_close = false;
    DWORD reopen_err = 0;
    DWORD class_after_close = 0;
    BOOL set_after_close = FALSE;
    DWORD class_after_set_after_close = 0;
};

Orphaned case_e() {
    Orphaned r;
    const std::wstring name = L"Local\\headroom-t01-e-" + std::to_wstring(GetCurrentProcessId());
    const HANDLE job = CreateJobObjectW(nullptr, name.c_str());
    if (job == nullptr) return r;
    JOBOBJECT_BASIC_LIMIT_INFORMATION bli{};
    bli.LimitFlags = JOB_OBJECT_LIMIT_PRIORITY_CLASS;
    bli.PriorityClass = BELOW_NORMAL_PRIORITY_CLASS;
    SetInformationJobObject(job, JobObjectBasicLimitInformation, &bli, sizeof(bli));

    PROCESS_INFORMATION pi{};
    r.started = start_self(L"--sleep 20000", CREATE_SUSPENDED, job, pi);
    if (!r.started) {
        CloseHandle(job);
        return r;
    }
    ResumeThread(pi.hThread);
    Sleep(150);
    r.class_in_job = GetPriorityClass(pi.hProcess);
    r.set_while_open = SetPriorityClass(pi.hProcess, NORMAL_PRIORITY_CLASS);
    Sleep(50);
    r.class_after_set = GetPriorityClass(pi.hProcess);

    const HANDLE again = OpenJobObjectW(JOB_OBJECT_QUERY, FALSE, name.c_str());
    r.reopen_while_open = again != nullptr;
    if (again != nullptr) CloseHandle(again);

    CloseHandle(job);  // the last handle, while the job still has a member: what a crash leaves
    const HANDLE after = OpenJobObjectW(JOB_OBJECT_QUERY, FALSE, name.c_str());
    r.reopen_after_close = after != nullptr;
    if (after != nullptr)
        CloseHandle(after);
    else
        r.reopen_err = GetLastError();
    r.class_after_close = GetPriorityClass(pi.hProcess);
    r.set_after_close = SetPriorityClass(pi.hProcess, NORMAL_PRIORITY_CLASS);
    Sleep(50);
    r.class_after_set_after_close = GetPriorityClass(pi.hProcess);
    end_process(pi);
    return r;
}

// ------------------------------------------------------------------ case F: a job limit raises?
struct Raise {
    bool started = false;
    DWORD idle_before = 0, idle_after = 0;
    DWORD normal_before = 0, normal_after = 0;
    BOOL assigned_idle = FALSE, assigned_normal = FALSE;
};

Raise case_f() {
    Raise r;
    const HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job == nullptr) return r;
    JOBOBJECT_BASIC_LIMIT_INFORMATION bli{};
    bli.LimitFlags = JOB_OBJECT_LIMIT_PRIORITY_CLASS;
    bli.PriorityClass = BELOW_NORMAL_PRIORITY_CLASS;
    SetInformationJobObject(job, JobObjectBasicLimitInformation, &bli, sizeof(bli));

    PROCESS_INFORMATION idle{}, normal{};
    const bool a = start_self(L"--sleep 20000", IDLE_PRIORITY_CLASS, nullptr, idle);
    const bool b = start_self(L"--sleep 20000", 0, nullptr, normal);
    r.started = a && b;
    if (r.started) {
        Sleep(100);
        r.idle_before = GetPriorityClass(idle.hProcess);
        r.normal_before = GetPriorityClass(normal.hProcess);
        r.assigned_idle = AssignProcessToJobObject(job, idle.hProcess);
        r.assigned_normal = AssignProcessToJobObject(job, normal.hProcess);
        Sleep(100);
        r.idle_after = GetPriorityClass(idle.hProcess);
        r.normal_after = GetPriorityClass(normal.hProcess);
    }
    end_process(idle);
    end_process(normal);
    TerminateJobObject(job, 0);
    CloseHandle(job);
    return r;
}

// ------------------------------------------------------------------ reporting
void print_tree(const char* title, const TreeResult& t) {
    std::printf("%s\n", title);
    if (!t.started) {
        std::printf("  could not start node\n\n");
        return;
    }
    std::printf("  root assigned to the job: %s", t.assigned ? "yes" : "NO");
    if (!t.assigned) std::printf(" (error %lu)", t.assign_err);
    std::printf("\n  records: %zu after round 1 (expect 6), %zu after round 2 (expect 11); root alive after round 2: %s\n",
                t.r1, t.r2, t.root_alive_after_r2 ? "yes" : "NO");
    std::printf("  the job says: %lu active, %lu total, %lu terminated; PID list %zu; completion port NEW_PROCESS "
                "%d (%zu of them recorded PIDs)\n",
                t.acc.ActiveProcesses, t.acc.TotalProcesses, t.acc.TotalTerminatedProcesses, t.job_list.size(),
                t.port_new, t.port_new_matching);
    std::printf("  members by image:");
    for (const auto& [name, n] : t.census) std::printf(" %s %d,", name.c_str(), n);
    std::printf(" (the root record is from the process the spike created: %s)\n\n", t.root_pid_matches ? "yes" : "NO");
    std::printf("    %-7s  %-10s  %-5s  %-12s  %-10s  %s\n", "pid", "role", "round", "in this job", "in any job",
                "after the root was killed (exit code)");
    for (const Tracked& k : t.procs) {
        const bool listed = std::find(t.job_list.begin(), t.job_list.end(), k.rec.pid) != t.job_list.end();
        char after[48];
        if (!k.valid)
            std::snprintf(after, sizeof(after), "-");
        else if (k.alive_after)
            std::snprintf(after, sizeof(after), "ALIVE");
        else
            std::snprintf(after, sizeof(after), "dead (%lu)", k.exit_code);
        std::printf("    %-7lu  %-10s  %-5s  %-12s  %-10s  %s\n", k.rec.pid, k.rec.role.c_str(), k.rec.tag.c_str(),
                    !k.valid ? "-" : k.in_ours ? (listed ? "yes" : "yes, unlisted") : "NO",
                    !k.valid ? "-" : k.in_any ? "yes" : "no", after);
    }
    for (const std::string& e : t.errs) std::printf("  node reported: %s\n", e.c_str());
    std::printf("\n");
}

std::string tree_json(const TreeResult& t) {
    std::string j = "{\"started\":" + std::string(jb(t.started)) + ",\"assigned\":" + jb(t.assigned != FALSE) +
                    ",\"assign_error\":" + std::to_string(t.assign_err) + ",\"records_r1\":" + std::to_string(t.r1) +
                    ",\"records_r2\":" + std::to_string(t.r2) + ",\"root_alive_after_r2\":" + jb(t.root_alive_after_r2) +
                    ",\"job_active\":" + std::to_string(t.acc.ActiveProcesses) +
                    ",\"job_total\":" + std::to_string(t.acc.TotalProcesses) +
                    ",\"job_pid_list\":" + std::to_string(t.job_list.size()) +
                    ",\"port_new_process\":" + std::to_string(t.port_new) +
                    ",\"port_new_matching\":" + std::to_string(t.port_new_matching) + ",\"procs\":[";
    for (size_t i = 0; i < t.procs.size(); ++i) {
        const Tracked& k = t.procs[i];
        if (i) j += ",";
        j += "{\"pid\":" + std::to_string(k.rec.pid) + ",\"role\":\"" + jesc(k.rec.role) + "\",\"round\":\"" +
             jesc(k.rec.tag) + "\",\"ours\":" + jb(k.valid) + ",\"in_job\":" + jb(k.in_ours) +
             ",\"in_any_job\":" + jb(k.in_any) + ",\"alive_after_root_kill\":" + jb(k.alive_after) +
             ",\"exit_code\":" + (k.valid && !k.alive_after ? std::to_string(k.exit_code) : std::string("null")) + "}";
    }
    j += "],\"members\":{";
    bool first = true;
    for (const auto& [name, n] : t.census) {
        if (!first) j += ",";
        first = false;
        j += "\"" + jesc(name) + "\":" + std::to_string(n);
    }
    j += "},\"root_pid_matches\":" + std::string(jb(t.root_pid_matches)) +
         ",\"node_errors\":" + std::to_string(t.errs.size()) + "}";
    return j;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    g_self = self_path();
    if (argc >= 3 && std::wcscmp(argv[1], L"--sleep") == 0) {
        const unsigned long ms = std::wcstoul(argv[2], nullptr, 10);
        Sleep(ms > 60000ul ? 60000ul : static_cast<DWORD>(ms));
        return 0;
    }
    if (argc >= 2 && std::wcscmp(argv[1], L"--try-breakaway") == 0) {
        // Ask to leave the job. Exit code: 0 if CreateProcess allowed it, otherwise its error.
        std::wstring cmd = L"\"" + g_self + L"\" --sleep 2000";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(g_self.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                            CREATE_BREAKAWAY_FROM_JOB | CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
            return static_cast<int>(GetLastError());
        end_process(pi);  // it left the job: end it here, nothing else would
        return 0;
    }
    const bool keep = argc >= 2 && std::wcscmp(argv[1], L"--keep") == 0;

    // No crash dialog for anything this spike starts; children inherit the error mode.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    g_start = now_ft();
    const Own own = own_job();

    wchar_t nodebuf[MAX_PATH] = {};
    if (SearchPathW(nullptr, L"node.exe", nullptr, MAX_PATH, nodebuf, nullptr) != 0) g_node = nodebuf;
    const std::wstring here = dir_of(g_self);
    g_script = full_path(here + L"\\..\\..\\spikes\\t01_tree.js");
    const bool can_tree = !g_node.empty() && exists(g_script);

    const std::wstring run = here + L"\\t01-run-" + std::to_wstring(GetCurrentProcessId());
    CreateDirectoryW(run.c_str(), nullptr);

    TreeResult a, c, c2;
    if (can_tree) {
        a = run_tree(run + L"\\A", Tag::AtBirth);
        c = run_tree(run + L"\\C", Tag::AfterRound1);
        c2 = run_tree(run + L"\\C2", Tag::BeforeRound1);
    }
    const BornIn b = case_b();
    const Breakaway d_denied = try_breakaway(0);
    const Breakaway d_allowed = try_breakaway(JOB_OBJECT_LIMIT_BREAKAWAY_OK);
    const Orphaned e = case_e();
    const Raise f = case_f();
    if (!keep) remove_tree(run);

    // ---------------------------------------------------------------- report
    std::printf("T1: job objects and a Node tree (quiet)\n");
    std::printf("  node: %s\n", g_node.empty() ? "NOT FOUND" : utf8(g_node).c_str());
    std::printf("  this spike starts inside a job: %s", own.in_job ? "yes" : "no");
    if (own.in_job) {
        if (own.limits_ok)
            std::printf("; its immediate job's limits: %s", flag_names(own.flags).c_str());
        else
            std::printf("; its limits could not be read (error %lu)", own.limits_err);
        if (own.acct_ok) std::printf("; %lu active processes in it", own.active);
    }
    std::printf("\n\n");
    if (!can_tree) std::printf("A and C skipped: node.exe or spikes\\t01_tree.js not found\n\n");
    print_tree("A  wrapper path: created suspended, assigned, resumed", a);
    print_tree("C  late tagging: root assigned after it had children", c);
    print_tree("C2 late tagging before node made its own job: root assigned before it had children", c2);
    std::printf("B  born in the job (PROC_THREAD_ATTRIBUTE_JOB_LIST): %s",
                !b.started ? "creation FAILED" : b.in_job_while_suspended ? "in the job before its first instruction" : "NOT in the job");
    if (!b.started) std::printf(" (error %lu)", b.err);
    std::printf("\n\n");
    std::printf("D  breakaway from a job that does not allow it: %s\n",
                !d_denied.started ? "could not start" : d_denied.result == 0 ? "ALLOWED" : "refused");
    if (d_denied.started && d_denied.result != 0) std::printf("     CreateProcess error %lu\n", d_denied.result);
    std::printf("   breakaway from a job with BREAKAWAY_OK: %s\n\n",
                !d_allowed.started ? "could not start" : d_allowed.result == 0 ? "allowed" : "REFUSED");
    std::printf("E  a job with a Below Normal limit, its last handle closed while it has a member\n");
    if (!e.started) {
        std::printf("  could not start\n\n");
    } else {
        std::printf("  member's class in the job: %s; SetPriorityClass(normal) %s -> %s\n", class_name(e.class_in_job),
                    e.set_while_open ? "returned TRUE" : "returned FALSE", class_name(e.class_after_set));
        std::printf("  reopen by name while a handle is open: %s\n", e.reopen_while_open ? "yes" : "no");
        std::printf("  reopen by name after the last handle closed: %s", e.reopen_after_close ? "yes" : "NO");
        if (!e.reopen_after_close) std::printf(" (error %lu)", e.reopen_err);
        std::printf("\n  member's class after the close: %s; SetPriorityClass(normal) %s -> %s\n\n",
                    class_name(e.class_after_close), e.set_after_close ? "returned TRUE" : "returned FALSE",
                    class_name(e.class_after_set_after_close));
    }
    std::printf("F  a job priority limit of below_normal applied to running processes\n");
    if (!f.started) {
        std::printf("  could not start\n\n");
    } else {
        std::printf("  started idle:   %s -> %s (assign %s)\n", class_name(f.idle_before), class_name(f.idle_after),
                    f.assigned_idle ? "ok" : "failed");
        std::printf("  started normal: %s -> %s (assign %s)\n\n", class_name(f.normal_before),
                    class_name(f.normal_after), f.assigned_normal ? "ok" : "failed");
    }

    std::string j = "{\"spike\":\"t01_jobs\",\"node\":\"" + jesc(utf8(g_node)) + "\",\"own_job\":{\"in_job\":" +
                    jb(own.in_job != FALSE) + ",\"flags\":\"" + (own.limits_ok ? flag_names(own.flags) : "") +
                    "\",\"active\":" + std::to_string(own.active) + "}";
    j += ",\"A\":" + (can_tree ? tree_json(a) : std::string("null"));
    j += ",\"C\":" + (can_tree ? tree_json(c) : std::string("null"));
    j += ",\"C2\":" + (can_tree ? tree_json(c2) : std::string("null"));
    j += ",\"B\":{\"started\":" + std::string(jb(b.started)) + ",\"in_job_while_suspended\":" +
         jb(b.in_job_while_suspended) + "}";
    j += ",\"D\":{\"denied_job\":" + std::to_string(d_denied.result) + ",\"breakaway_ok_job\":" +
         std::to_string(d_allowed.result) + "}";
    j += ",\"E\":{\"class_in_job\":\"" + std::string(class_name(e.class_in_job)) + "\",\"class_after_set\":\"" +
         class_name(e.class_after_set) + "\",\"reopen_while_open\":" + jb(e.reopen_while_open) +
         ",\"reopen_after_close\":" + jb(e.reopen_after_close) + ",\"reopen_error\":" + std::to_string(e.reopen_err) +
         ",\"class_after_close\":\"" + class_name(e.class_after_close) + "\",\"class_after_set_after_close\":\"" +
         class_name(e.class_after_set_after_close) + "\"}";
    j += ",\"F\":{\"idle\":[\"" + std::string(class_name(f.idle_before)) + "\",\"" + class_name(f.idle_after) +
         "\"],\"normal\":[\"" + class_name(f.normal_before) + "\",\"" + class_name(f.normal_after) + "\"]}}";
    std::printf("%s\n", j.c_str());
    return can_tree && a.started && c.started && c2.started ? 0 : 2;
}
