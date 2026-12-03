// headroom spike t09 — what does suspending and resuming do to a working tool process? (T9, F15,
// A16, A17)
//
// Settles, on workloads the spike starts itself:
//   1. A worker that prints a fixed sequence (a stand-in for a build or test step): suspended for
//      each given duration, then resumed. Does it finish, with the same output as a run that was
//      never suspended?
//   2. The worker as a client of a local TCP echo server the spike also starts, with a 2 s reply
//      timeout of its own: suspend the client, and separately suspend the server. Does the
//      connection survive, and does the client see timeouts that are only the pause?
//   3. The count (F15): suspended twice and resumed once, does the process run? Read from each
//      thread's suspend count, not guessed.
// It does not settle what a real harness does when its tool is paused (T6, with the owner).
//
// NEEDS GO-AHEAD: suspension is the riskiest mechanism in the design, though here it touches only
// processes the spike starts. The safety rules of spikes/README.md, all of them:
//   - every PID is written to the ledger (t09-suspended.txt) BEFORE it is suspended, with the
//     command that resumes it (t09_suspend --resume PID);
//   - every suspension ends by itself after its stated duration, and Ctrl+C resumes everything;
//   - the workers and the server live in a job with kill-on-close, so if this spike dies they die
//     with it, and nothing it froze outlives it (the spike's own job: invariant 4 is about
//     headroom's jobs, which never kill).
//
//   build\spikes\t09_suspend.exe [--pauses 5,30,300] [--net-pauses 5,30] [--out DIR]
//   build\spikes\t09_suspend.exe --resume PID      resume a process this spike left suspended
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <mutex>
#include <string>
#include <vector>

#pragma comment(lib, "ws2_32.lib")

namespace {

using ProcessFn = LONG(NTAPI*)(HANDLE);
using QueryThreadFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
ProcessFn g_suspend = nullptr, g_resume = nullptr;
QueryThreadFn g_query_thread = nullptr;

bool resolve() {
    const HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    if (nt == nullptr) return false;
    g_suspend = reinterpret_cast<ProcessFn>(GetProcAddress(nt, "NtSuspendProcess"));
    g_resume = reinterpret_cast<ProcessFn>(GetProcAddress(nt, "NtResumeProcess"));
    g_query_thread = reinterpret_cast<QueryThreadFn>(GetProcAddress(nt, "NtQueryInformationThread"));
    return g_suspend != nullptr && g_resume != nullptr && g_query_thread != nullptr;
}

std::wstring self_path() {
    std::vector<wchar_t> b(32768);
    return std::wstring(b.data(), GetModuleFileNameW(nullptr, b.data(), static_cast<DWORD>(b.size())));
}

// ---- the worker: a fixed sequence, optionally over a TCP echo connection ----

// 40 lines, one every 50 ms; line i carries a hash of every step before it, so a skipped or
// repeated step shows. With a port, each line also goes to the echo server and must come back
// within 2 s; a late echo counts as a timeout, and the worker then waits for it without a limit.
int worker(int port) {
    SOCKET s = INVALID_SOCKET;
    if (port > 0) {
        WSADATA w{};
        WSAStartup(MAKEWORD(2, 2), &w);
        s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(static_cast<u_short>(port));
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
            std::printf("connect failed %d\n", WSAGetLastError());
            return 3;
        }
    }
    const auto set_timeout = [&](DWORD ms) {
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&ms), sizeof(ms));
    };
    if (s != INVALID_SOCKET) set_timeout(2000);
    uint64_t h = 1469598103934665603ull;
    int timeouts = 0, lost = 0;
    for (int i = 0; i < 40; ++i) {
        h = (h ^ static_cast<uint64_t>(i)) * 1099511628211ull;
        char line[64];
        const int n = std::snprintf(line, sizeof(line), "%02d %016llx\n", i, static_cast<unsigned long long>(h));
        if (s != INVALID_SOCKET) {
            send(s, line, n, 0);
            char back[64];
            if (recv(s, back, n, MSG_WAITALL) != n) {
                ++timeouts;
                set_timeout(0);  // 0: no limit
                if (recv(s, back, n, MSG_WAITALL) != n) ++lost;
                set_timeout(2000);
            }
        }
        std::fputs(line, stdout);
        std::fflush(stdout);
        Sleep(50);
    }
    std::printf("end timeouts=%d lost=%d\n", timeouts, lost);
    std::fflush(stdout);
    if (s != INVALID_SOCKET) closesocket(s);
    return 0;
}

// ---- the echo server, a child of its own so that it too can be suspended ----

int echo(const wchar_t* port_file) {
    WSADATA w{};
    WSAStartup(MAKEWORD(2, 2), &w);
    const SOCKET l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (bind(l, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || listen(l, 8) != 0) return 3;
    int len = sizeof(a);
    getsockname(l, reinterpret_cast<sockaddr*>(&a), &len);
    if (FILE* f = _wfopen(port_file, L"w")) {
        std::fprintf(f, "%d\n", ntohs(a.sin_port));
        std::fclose(f);
    }
    for (;;) {  // one client at a time is all the spike needs; it lives until its job closes
        const SOCKET c = accept(l, nullptr, nullptr);
        if (c == INVALID_SOCKET) return 0;
        char b[256];
        for (;;) {
            const int n = recv(c, b, sizeof(b), 0);
            if (n <= 0) break;
            send(c, b, n, 0);
        }
        closesocket(c);
    }
}

// ---- children in the spike's kill-on-close job, stdout to a file ----

struct Child {
    PROCESS_INFORMATION pi{};
    std::wstring out;
    bool ok = false;
};

Child start_child(HANDLE job, const std::wstring& args, const std::wstring& out_file) {
    Child c;
    c.out = out_file;
    SECURITY_ATTRIBUTES sa{static_cast<DWORD>(sizeof(SECURITY_ATTRIBUTES)), nullptr, TRUE};
    const HANDLE f = CreateFileW(out_file.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return c;
    // Only the output file is inherited, nothing else this process holds.
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<uint8_t> attrs(size);
    auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrs.data());
    HANDLE inherit[1] = {f};
    InitializeProcThreadAttributeList(list, 1, 0, &size);
    UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit), nullptr, nullptr);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdOutput = f;
    si.StartupInfo.hStdError = f;
    si.lpAttributeList = list;
    std::wstring cmd = L"\"" + self_path() + L"\" " + args;
    // Suspended until it is in the job, so nothing of it ever runs outside the job.
    c.ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                          CREATE_SUSPENDED | DETACHED_PROCESS | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr,
                          &si.StartupInfo, &c.pi) != FALSE;
    DeleteProcThreadAttributeList(list);
    CloseHandle(f);
    if (!c.ok) return c;
    if (!AssignProcessToJobObject(job, c.pi.hProcess)) {
        TerminateProcess(c.pi.hProcess, 1);
        c.ok = false;
        return c;
    }
    ResumeThread(c.pi.hThread);
    return c;
}

void close_child(Child& c) {
    if (c.pi.hThread) CloseHandle(c.pi.hThread);
    if (c.pi.hProcess) CloseHandle(c.pi.hProcess);
    c.pi = PROCESS_INFORMATION{};
}

std::string read_file(const std::wstring& path) {
    std::string s;
    if (FILE* f = _wfopen(path.c_str(), L"rb")) {
        char b[4096];
        size_t n = 0;
        while ((n = std::fread(b, 1, sizeof(b), f)) > 0) s.append(b, n);
        std::fclose(f);
    }
    return s;
}

// The sequence alone, without the worker's closing "end ..." line; and the counts from that line.
std::string sequence_of(const std::string& out, int& timeouts, int& lost) {
    timeouts = lost = -1;
    const size_t at = out.find("end timeouts=");
    if (at == std::string::npos) return out;
    std::sscanf(out.c_str() + at, "end timeouts=%d lost=%d", &timeouts, &lost);
    return out.substr(0, at);
}

// ---- suspension, with the ledger written first and the resume always due ----

std::mutex g_mu;
std::vector<HANDLE> g_frozen;  // every process this spike holds suspended, for Ctrl+C
std::wstring g_ledger;

void ledger(const char* what, DWORD pid) {
    if (FILE* f = _wfopen(g_ledger.c_str(), L"a")) {
        std::fprintf(f, "%s pid %lu; to resume it by hand: t09_suspend --resume %lu\n", what, pid, pid);
        std::fclose(f);
    }
}

BOOL WINAPI on_ctrl(DWORD) {
    std::lock_guard<std::mutex> g(g_mu);
    for (const HANDLE h : g_frozen) g_resume(h);
    g_frozen.clear();
    return FALSE;  // then the default handler ends the spike, and its job ends the children
}

void suspend(const Child& c) {
    ledger("suspending", c.pi.dwProcessId);  // written down before it happens
    std::lock_guard<std::mutex> g(g_mu);
    g_suspend(c.pi.hProcess);
    g_frozen.push_back(c.pi.hProcess);
}

void resume(const Child& c) {
    std::lock_guard<std::mutex> g(g_mu);
    g_resume(c.pi.hProcess);
    const auto it = std::find(g_frozen.begin(), g_frozen.end(), c.pi.hProcess);
    if (it != g_frozen.end()) g_frozen.erase(it);
    ledger("resumed", c.pi.dwProcessId);
}

// The largest suspend count among the process's threads: 0 means it runs.
long max_suspend_count(DWORD pid) {
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return -1;
    long most = -1;
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    for (BOOL more = Thread32First(snap, &te); more; more = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid) continue;
        if (const HANDLE t = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID)) {
            ULONG n = 0, len = 0;
            if (g_query_thread(t, 35 /* ThreadSuspendCount */, &n, sizeof(n), &len) == 0) most = std::max(most, static_cast<long>(n));
            CloseHandle(t);
        }
    }
    CloseHandle(snap);
    return most;
}

std::vector<int> parse_list(const wchar_t* s) {
    std::vector<int> v;
    while (*s) {
        wchar_t* end = nullptr;
        const long n = std::wcstol(s, &end, 10);
        if (end == s) break;
        if (n > 0 && n <= 600) v.push_back(static_cast<int>(n));
        s = *end == L',' ? end + 1 : end;
    }
    return v;
}

struct Result {
    std::string what;
    int pause_s = 0;
    bool finished = false, same = false;
    int timeouts = -1, lost = -1;
    double took_s = 0;
};

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc >= 3 && std::wcscmp(argv[1], L"--worker") == 0) return worker(_wtoi(argv[2]));
    if (argc >= 3 && std::wcscmp(argv[1], L"--echo") == 0) return echo(argv[2]);
    if (!resolve()) {
        std::fprintf(stderr, "t09: the ntdll entry points are missing\n");
        return 2;
    }
    if (argc >= 3 && std::wcscmp(argv[1], L"--resume") == 0) {
        const DWORD pid = static_cast<DWORD>(std::wcstoul(argv[2], nullptr, 10));
        const HANDLE h = OpenProcess(PROCESS_SUSPEND_RESUME, FALSE, pid);
        if (h == nullptr) {
            std::fprintf(stderr, "t09: cannot open pid %lu (%lu)\n", pid, GetLastError());
            return 2;
        }
        const LONG st = g_resume(h);
        CloseHandle(h);
        std::printf("t09: resumed pid %lu (status 0x%08lX)\n", pid, static_cast<unsigned long>(st));
        return 0;
    }
    std::vector<int> pauses = {5, 30, 300}, net_pauses = {5, 30};
    std::wstring out_dir;
    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        if (a == L"--pauses" && i + 1 < argc)
            pauses = parse_list(argv[++i]);
        else if (a == L"--net-pauses" && i + 1 < argc)
            net_pauses = parse_list(argv[++i]);
        else if (a == L"--out" && i + 1 < argc)
            out_dir = argv[++i];
        else {
            std::fprintf(stderr, "usage: t09_suspend [--pauses 5,30,300] [--net-pauses 5,30] [--out DIR] | --resume PID\n");
            return 1;
        }
    }
    if (out_dir.empty()) {
        const std::wstring self = self_path();
        out_dir = self.substr(0, self.find_last_of(L'\\')) + L"\\t09-out";
    }
    CreateDirectoryW(out_dir.c_str(), nullptr);
    g_ledger = out_dir + L"\\t09-suspended.txt";
    DeleteFileW(g_ledger.c_str());

    const HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION x{};
    x.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (job == nullptr || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &x, sizeof(x))) {
        std::fprintf(stderr, "t09: could not make the job\n");
        return 2;
    }
    SetConsoleCtrlHandler(on_ctrl, TRUE);
    std::wprintf(L"t09: ledger %ls (every pid is written there before it is suspended)\n", g_ledger.c_str());

    // The echo server, and its port.
    const std::wstring port_file = out_dir + L"\\port.txt";
    DeleteFileW(port_file.c_str());
    Child server = start_child(job, L"--echo \"" + port_file + L"\"", out_dir + L"\\echo.txt");
    int port = 0;
    for (int i = 0; i < 100 && port == 0 && server.ok; ++i) {
        Sleep(50);
        port = std::atoi(read_file(port_file).c_str());
    }
    if (port == 0) {
        std::fprintf(stderr, "t09: the echo server did not start\n");
        return 2;
    }

    // One run: a worker, and after 500 ms (mid-sequence) `target` suspended for `pause` s.
    int n = 0;
    const auto run = [&](const char* what, int with_port, int pause, bool pause_server, Result& r, std::string& seq) {
        r.what = what;
        r.pause_s = pause;
        const ULONGLONG t0 = GetTickCount64();
        Child w = start_child(job, L"--worker " + std::to_wstring(with_port), out_dir + L"\\run" + std::to_wstring(n++) + L".txt");
        if (!w.ok) return;
        if (pause > 0) {
            Sleep(500);
            const Child& target = pause_server ? server : w;
            suspend(target);
            Sleep(static_cast<DWORD>(pause) * 1000);
            resume(target);
        }
        r.finished = WaitForSingleObject(w.pi.hProcess, 60000) == WAIT_OBJECT_0;
        r.took_s = static_cast<double>(GetTickCount64() - t0) / 1000.0;
        if (!r.finished) TerminateProcess(w.pi.hProcess, 1);
        seq = sequence_of(read_file(w.out), r.timeouts, r.lost);
        close_child(w);
    };

    std::vector<Result> results;
    Result ref0, refn;
    std::string seq0, seqn, seq;
    run("reference, no network", 0, 0, false, ref0, seq0);
    run("reference, over the echo server", port, 0, false, refn, seqn);
    ref0.same = refn.same = !seq0.empty() && seq0 == seqn;
    results.push_back(ref0);
    results.push_back(refn);
    for (const int p : pauses) {
        Result r;
        run("worker suspended", 0, p, false, r, seq);
        r.same = r.finished && seq == seq0;
        results.push_back(r);
    }
    for (const int p : net_pauses) {
        Result r;
        run("client suspended, server running", port, p, false, r, seq);
        r.same = r.finished && seq == seq0;
        results.push_back(r);
        Result s;
        run("server suspended, client waiting", port, p, true, s, seq);
        s.same = s.finished && seq == seq0;
        results.push_back(s);
    }

    // The count: two suspends, one resume.
    Child w = start_child(job, L"--worker 0", out_dir + L"\\count.txt");
    Sleep(300);
    suspend(w);
    g_suspend(w.pi.hProcess);  // the second suspend; the ledger already names this pid
    const long after_two = max_suspend_count(w.pi.dwProcessId);
    g_resume(w.pi.hProcess);
    const long after_one = max_suspend_count(w.pi.dwProcessId);
    const size_t len_a = read_file(w.out).size();
    Sleep(1000);
    const size_t len_b = read_file(w.out).size();
    resume(w);
    const long after_both = max_suspend_count(w.pi.dwProcessId);
    const bool count_done = WaitForSingleObject(w.pi.hProcess, 30000) == WAIT_OBJECT_0;
    int ct = 0, cl = 0;
    const bool count_same = count_done && sequence_of(read_file(w.out), ct, cl) == seq0;
    close_child(w);

    std::printf("t09: %zu runs; the worker prints 40 lines over about 2 s\n", results.size());
    std::printf("  %-36s %7s %9s %9s %9s %6s %8s\n", "run", "pause", "finished", "same out", "timeouts", "lost", "took s");
    for (const Result& r : results)
        std::printf("  %-36s %6ds %9s %9s %9d %6d %8.1f\n", r.what.c_str(), r.pause_s, r.finished ? "yes" : "NO",
                    r.same ? "yes" : "NO", r.timeouts, r.lost, r.took_s);
    std::printf("  count: suspend count after two suspends %ld, after one resume %ld (it printed %s in that second), "
                "after the second resume %ld; it finished %s\n",
                after_two, after_one, len_b == len_a ? "nothing" : "MORE", after_both,
                count_same ? "with the same output" : "WRONGLY");
    std::string js = "{\"spike\":\"t09_suspend\",\"runs\":[";
    for (size_t i = 0; i < results.size(); ++i) {
        char b[256];
        std::snprintf(b, sizeof(b), "%s{\"what\":\"%s\",\"pause_s\":%d,\"finished\":%s,\"same\":%s,\"timeouts\":%d,\"lost\":%d}",
                      i ? "," : "", results[i].what.c_str(), results[i].pause_s, results[i].finished ? "true" : "false",
                      results[i].same ? "true" : "false", results[i].timeouts, results[i].lost);
        js += b;
    }
    char tail[256];
    std::snprintf(tail, sizeof(tail), "],\"count_after_two\":%ld,\"count_after_one\":%ld,\"ran_after_one\":%s,\"count_after_both\":%ld}",
                  after_two, after_one, len_b == len_a ? "false" : "true", after_both);
    std::printf("%s%s\n", js.c_str(), tail);
    CloseHandle(job);  // kill-on-close: the echo server ends here
    return 0;
}
