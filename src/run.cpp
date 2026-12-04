// headroom · run.cpp — `headroom run [--quiet] [--name N] [--vram SIZE] [--no-wait] -- <command line>`.
//
// With a daemon running, the command, still suspended, is handed to it: the daemon puts it in a
// tree job under the fence (§13.2 steps 4 and 5). Without one, the spec's fail-open path (§13.2
// step 1): the command runs anyway, demoted on its own, and one line on stderr says so (--quiet
// drops it). Either way the wrapper demotes the command itself first, as below.
// Demoted means the triple Windows gives its own background tasks (§8): Below Normal CPU priority,
// low I/O priority, low memory priority. They are set while the command is still suspended, so
// they hold from its first instruction, and everything it starts inherits them (measured, T2).
// Lowered only, never raised (D23): a caller that already runs at Idle, or at very low I/O or
// memory priority, keeps that. Each setting is read back after it is set; one that did not take
// is reported, because a call that returned success is not an effect.
//
// The command line after `--` is handed to CreateProcessW exactly as received, never rebuilt from
// parsed arguments: the callers are Git Bash and PowerShell, each with its own quoting rules.
// The command gets the wrapper's console and standard handles, and these variables (§11.2, D21):
//   HEADROOM        "fail-open" (no daemon) or, later, "daemon"
//   HEADROOM_CORES  logical processors the command may use
//   HEADROOM_WHY    the command that explains what was done to a process
// Ctrl+C and Ctrl+Break reach the command through the console; the wrapper outlives them and
// returns the command's exit code. It acts only on the process it starts.
//
// --name and --vram are accepted for the daemon (stage 3 admission) and ignored here. --no-wait is
// for the gate (spec 9, level 1): at a shut gate the command is not started, and the exit code is 75.
#include "run.h"

#include <bit>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "config.h"
#include "flatjson.h"
#include "nt.h"
#include "pipe.h"

namespace headroom {

namespace {

BOOL WINAPI keep_waiting(DWORD event) {
    // The command shares the console and receives these itself; the wrapper must not die first.
    return event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT ? TRUE : FALSE;
}

bool is_blank(wchar_t c) { return c == L' ' || c == L'\t'; }

// The child's environment: ours, with the hint variables replaced. Only the names being set are
// taken out: HEADROOM_PIPE, HEADROOM_STATE and HEADROOM_CONFIG pass through, so a wrapped command
// that asks `headroom status` or `headroom why` reaches the daemon its wrapper reached. (The first
// version dropped every HEADROOM* variable; under a test daemon the child then asked the wrong
// pipe, found by tests/control.ps1.)
std::vector<wchar_t> environment_with(const std::vector<std::wstring>& extra) {
    std::vector<wchar_t> block;
    const auto replaced = [&](const std::wstring& entry) {
        const size_t eq = entry.find(L'=', 1);
        for (const std::wstring& e : extra) {
            const size_t eq2 = e.find(L'=');
            if (eq != std::wstring::npos && eq == eq2 && _wcsnicmp(entry.c_str(), e.c_str(), eq) == 0) return true;
        }
        return false;
    };
    if (wchar_t* env = GetEnvironmentStringsW()) {
        for (const wchar_t* p = env; *p != L'\0'; p += std::wcslen(p) + 1) {
            const std::wstring entry(p);
            if (replaced(entry)) continue;
            block.insert(block.end(), entry.begin(), entry.end());
            block.push_back(L'\0');
        }
        FreeEnvironmentStringsW(env);
    }
    for (const std::wstring& e : extra) {
        block.insert(block.end(), e.begin(), e.end());
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

void make_inheritable(HANDLE h) {
    if (h != nullptr && h != INVALID_HANDLE_VALUE) SetHandleInformation(h, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
}

constexpr int kGateShut = 75;  // --no-wait at a shut gate: "try again later" (sysexits' EX_TEMPFAIL)

// How long the wrapper waits at a shut gate, as a decision of its own with no pipe in it, so that
// the selftest can walk it through any sequence of answers.
//   - One poll without an answer does not end the wait (finding 5 of the review of stage 2): the
//     daemon holds its lock while it trims and suspends, which is when memory is shortest and the
//     gate matters most. Five polls in a row without an answer, and the daemon is taken for gone:
//     the command starts (fail open, invariant 6).
//   - The time waited is bounded by `limit_s` on every path. The first version skipped that test
//     where it gave up on a silent daemon, and never took its patience back: with a daemon that
//     answered the launch ("wait") but was too slow for the polls, the wrapper started and ended
//     a command every second or two for ever (problem 2 of the review of stage 2's fixes).
struct GateWait {
    long long limit_s = 600;
    int silent = 0;        // polls in a row without an answer
    bool overdue = false;  // waited the limit out: the next launch is handed over as overdue, and adopted
    enum class Next { AskAgain, Start };

    // A poll of the gate came back. `shut` counts only if it was answered.
    Next polled(bool answered, bool shut, double waited_s) {
        if (answered) {
            silent = 0;
            if (!shut) return Next::Start;  // the gate is open, or the daemon is leaving
        } else if (++silent >= 5) {
            return Next::Start;  // taken for gone
        }
        if (waited_s >= static_cast<double>(limit_s)) {
            overdue = true;
            return Next::Start;
        }
        return Next::AskAgain;
    }

    // The daemon answered the launch itself with "wait": the gate shut between the question and
    // the launch, and the command was ended. It answered, so it is there: the polls get their
    // patience back. And the time already waited counts.
    void sent_back(double waited_s) {
        silent = 0;
        if (waited_s >= static_cast<double>(limit_s)) overdue = true;
    }
};

const char* kUsage =
    "usage: headroom run [--quiet] [--name N] [--vram SIZE] [--no-wait] -- <command> [args...]\n"
    "  While memory is short the daemon's gate is shut: the command waits before it starts, for at\n"
    "  most [ram] gate_wait_s, then starts anyway. --no-wait fails at once instead, with exit code 75.\n"
    "  Runs the command demoted: Below Normal CPU, low I/O and low memory priority, inherited by\n"
    "  everything it starts. Returns the command's exit code; 127 not found, 126 could not start.\n";

}  // namespace

size_t run_tail_offset(const std::wstring& cl) {
    size_t i = 0;
    const size_t n = cl.size();
    // The program name: a quoted run, or up to the first blank, with no escapes (CommandLineToArgvW).
    if (i < n && cl[i] == L'"') {
        ++i;
        while (i < n && cl[i] != L'"') ++i;
        if (i < n) ++i;
    } else {
        while (i < n && !is_blank(cl[i])) ++i;
    }
    for (;;) {
        while (i < n && is_blank(cl[i])) ++i;
        if (i >= n) return std::wstring::npos;
        std::wstring tok;
        bool quoted = false;
        while (i < n && (quoted || !is_blank(cl[i]))) {
            if (cl[i] == L'\\') {
                size_t k = 0;
                while (i < n && cl[i] == L'\\') {
                    ++k;
                    ++i;
                }
                if (i < n && cl[i] == L'"') {
                    tok.append(k / 2, L'\\');
                    if (k % 2 == 1) {  // an escaped quote
                        tok += L'"';
                        ++i;
                    }
                } else {
                    tok.append(k, L'\\');
                }
            } else if (cl[i] == L'"') {
                if (quoted && i + 1 < n && cl[i + 1] == L'"') {  // "" inside quotes is a quote
                    tok += L'"';
                    i += 2;
                } else {
                    quoted = !quoted;
                    ++i;
                }
            } else {
                tok += cl[i++];
            }
        }
        if (tok == L"--") {
            while (i < n && is_blank(cl[i])) ++i;
            return i;
        }
    }
}

int cmd_run(int argc, char** argv) {
    bool quiet = false;
    bool no_wait = false;
    bool separator = false;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--") {
            separator = true;
            break;
        }
        if (a == "--quiet") {
            quiet = true;
        } else if ((a == "--name" || a == "--vram") && i + 1 < argc) {
            ++i;  // for the daemon's admission control (stage 3); nothing to do without it
        } else if (a == "--no-wait") {
            no_wait = true;  // at a shut gate: fail at once instead of waiting (spec 9, level 1)
        } else {
            std::fprintf(stderr, "headroom run: unknown option '%s'\n%s", argv[i], kUsage);
            return 1;
        }
    }
    const std::wstring raw = GetCommandLineW();
    const size_t at = separator ? run_tail_offset(raw) : std::wstring::npos;
    if (at == std::wstring::npos || at >= raw.size()) {
        std::fprintf(stderr, "headroom run: no command after --\n%s", kUsage);
        return 1;
    }
    std::wstring command = raw.substr(at);

    // Is a daemon there? A short ping: its answer decides the hint variables and the bucket's
    // priorities, and a missing or silent daemon never holds the command up (invariant 6).
    std::string pong;
    Flat ping;
    const bool daemon = pipe_call(Line().s("op", "ping").str(), pong, 500) == Call::Ok && Flat::parse(pong, ping) &&
                        ping.boolean("ok");
    // The bucket's priorities ([bucket] in the config): the daemon's when it answers, else the
    // config file's, read here; a file that cannot be used leaves the defaults.
    Priorities want{BELOW_NORMAL_PRIORITY_CLASS, 1, MEMORY_PRIORITY_LOW};
    if (daemon && ping.has("bucket_class")) {
        want = Priorities{static_cast<DWORD>(ping.u64("bucket_class")), static_cast<ULONG>(ping.u64("bucket_io")),
                          static_cast<ULONG>(ping.u64("bucket_mem"))};
    } else if (!daemon) {
        Settings settings;
        std::vector<std::string> warnings;
        std::string refused;
        load_settings(settings, warnings, refused);
        want = settings.bucket;
    }

    // Lowered only (D23): never above what this process, and so its caller, already has.
    const DWORD own_class = GetPriorityClass(GetCurrentProcess());
    const DWORD cls = class_rank(own_class) < class_rank(want.cls) ? own_class : want.cls;
    ULONG own_io = 2;
    nt::io_priority(GetCurrentProcess(), own_io);
    const ULONG io = own_io < want.io ? own_io : want.io;  // very low stays very low
    const ULONG own_mem = memory_priority(GetCurrentProcess());
    const ULONG mem = own_mem != 0 && own_mem < want.mem ? own_mem : want.mem;
    DWORD_PTR proc_mask = 0, sys_mask = 0;
    GetProcessAffinityMask(GetCurrentProcess(), &proc_mask, &sys_mask);
    const long long cores = daemon ? ping.i64("cores") : std::popcount(static_cast<uint64_t>(proc_mask));
    std::vector<wchar_t> self(32768);
    const DWORD self_len = GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size()));
    std::vector<wchar_t> env = environment_with({
        daemon ? L"HEADROOM=daemon" : L"HEADROOM=fail-open",
        L"HEADROOM_CORES=" + std::to_wstring(cores),
        L"HEADROOM_WHY=\"" + std::wstring(self.data(), self_len) + L"\" why",
    });

    const HANDLE in = GetStdHandle(STD_INPUT_HANDLE), out = GetStdHandle(STD_OUTPUT_HANDLE),
                 err = GetStdHandle(STD_ERROR_HANDLE);
    make_inheritable(in);
    make_inheritable(out);
    make_inheritable(err);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = in;
    si.hStdOutput = out;
    si.hStdError = err;
    PROCESS_INFORMATION pi{};
    long io_status = 0;
    BOOL mem_ok = FALSE;
    ULONG io_now = 99, mem_now = 0;
    DWORD cls_now = 0;
    bool took = false, adopted = false;
    std::string refusal;

    // The gate (spec 9, level 1; §13.2 step 2). While memory is short the daemon admits no new heavy
    // work: the command waits here, before it exists, with one line saying why, for at most the
    // config's [ram] gate_wait_s; then it starts anyway, demoted, and says so. --no-wait fails at
    // once instead. A daemon that stops answering ends the wait: with no daemon nothing ever waits
    // (invariant 6).
    bool ask_gate = daemon && ping.boolean("gate");
    bool gate_said = false, gate_first = true;
    double waited_s = 0;
    const ULONGLONG gate_t0 = GetTickCount64();
    // The wait ends when the gate opens, when the daemon is gone (no pipe, or five polls in a row
    // without an answer), or when the limit has been waited out (GateWait, above).
    GateWait wait;
    wait.limit_s = ping.has("gate_wait_s") ? ping.i64("gate_wait_s") : 600;
    std::string why = "memory is short";
    const auto say_overdue = [&] {
        std::fprintf(stderr, "headroom: waited %.0f s and %s; the command starts anyway, demoted\n", waited_s, why.c_str());
    };
    for (;;) {
        while (ask_gate && !wait.overdue) {
            std::string reply;
            Flat g;
            const Call call = pipe_call(Line().s("op", "gate").b("first", gate_first).str(), reply, 1000);
            if (call == Call::NoServer) break;
            const bool answered = call == Call::Ok && Flat::parse(reply, g);
            const bool shut = answered && g.boolean("ok") && g.boolean("gate");
            if (shut) {
                gate_first = false;
                why = g.str("why");
                if (g.has("wait_s")) wait.limit_s = g.i64("wait_s");
                if (no_wait) {
                    std::fprintf(stderr, "headroom run: not started: %s; --no-wait was given\n", why.c_str());
                    return kGateShut;
                }
            }
            waited_s = static_cast<double>(GetTickCount64() - gate_t0) / 1000.0;
            const GateWait::Next next = wait.polled(answered, shut, waited_s);
            if (wait.overdue) say_overdue();
            if (next == GateWait::Next::Start) break;
            if (answered && !gate_said) {
                std::fprintf(stderr, "headroom: %s; this command waits up to %lld s before it starts (--no-wait fails instead)\n",
                             why.c_str(), wait.limit_s);
                gate_said = true;
            }
            Sleep(1000);
        }
        if (gate_said) waited_s = static_cast<double>(GetTickCount64() - gate_t0) / 1000.0;

        pi = PROCESS_INFORMATION{};
        if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE,
                            CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT | cls, env.data(), nullptr, &si, &pi)) {
            const DWORD e = GetLastError();
            const bool missing = e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND;
            std::fprintf(stderr, "headroom run: %s (error %lu): %s\n", missing ? "command not found" : "could not start the command",
                         e, utf8(command).c_str());
            return missing ? 127 : 126;
        }

        // Before its first instruction: I/O and memory priority (the class came with creation).
        io_status = nt::set_io_priority(pi.hProcess, io);
        MEMORY_PRIORITY_INFORMATION m{};
        m.MemoryPriority = mem;
        mem_ok = SetProcessInformation(pi.hProcess, ProcessMemoryPriority, &m, sizeof(m));
        io_now = 99;
        nt::io_priority(pi.hProcess, io_now);
        cls_now = GetPriorityClass(pi.hProcess);
        mem_now = memory_priority(pi.hProcess);
        took = cls_now == cls && io_now == io && mem_now == mem;

        // With a daemon: hand the still-suspended command over, so its tree job and fence are in
        // place before its first instruction (§13.2 steps 4 and 5).
        adopted = false;
        refusal.clear();
        bool wait_again = false;
        if (daemon) {
            FILETIME c{}, e{}, k{}, u{};
            GetProcessTimes(pi.hProcess, &c, &e, &k, &u);
            std::string reply;
            Flat r;
            const Call call = pipe_call(Line()
                                            .s("op", "run")
                                            .u("pid", pi.dwProcessId)
                                            .u("created", ft64(c))
                                            .u("orig_class", own_class)
                                            .u("orig_io", own_io)
                                            .u("orig_mem", own_mem != 0 ? own_mem : MEMORY_PRIORITY_NORMAL)
                                            .u("set_class", cls)
                                            .u("set_io", io)
                                            .u("set_mem", mem)
                                            .b("overdue", wait.overdue)
                                            .i("waited_s", static_cast<long long>(waited_s))
                                            .str(),
                                        reply, 2000);
            const bool answered = call == Call::Ok && Flat::parse(reply, r);
            adopted = answered && r.boolean("ok");
            wait_again = answered && !adopted && r.boolean("wait");
            if (!adopted) refusal = call == Call::Ok ? r.str("error") : std::string("no answer");
        }
        if (!wait_again) break;
        // The gate shut between the question and the launch. The command has not run an
        // instruction: it is ended, and the wait starts over with a new one.
        TerminateProcess(pi.hProcess, 0);
        WaitForSingleObject(pi.hProcess, 2000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        if (no_wait) {
            std::fprintf(stderr, "headroom run: not started: %s; --no-wait was given\n", refusal.c_str());
            return kGateShut;
        }
        // The daemon answered, so the polls start over with their patience; and the wait so far
        // counts: past the limit the next command is handed over as overdue, which the daemon adopts.
        waited_s = static_cast<double>(GetTickCount64() - gate_t0) / 1000.0;
        const bool was_overdue = wait.overdue;
        wait.sent_back(waited_s);
        if (wait.overdue && !was_overdue) say_overdue();
        ask_gate = true;
    }

    SetConsoleCtrlHandler(keep_waiting, TRUE);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    if (!took) {
        std::fprintf(stderr, "headroom: the demotion did not fully take (class 0x%lX, I/O %lu status 0x%08lX, memory %lu %s); "
                     "the command runs anyway (pid %lu)\n",
                     cls_now, io_now, static_cast<unsigned long>(io_status), mem_now, mem_ok ? "set" : "refused",
                     pi.dwProcessId);
    } else if (daemon && !adopted) {
        std::fprintf(stderr, "headroom: the daemon did not take this command (%s); it runs on its own, demoted (pid %lu)\n",
                     refusal.c_str(), pi.dwProcessId);
    } else if (!daemon && !quiet) {
        std::fprintf(stderr, "headroom: no daemon running, so this runs on its own at %s CPU, %s I/O and %s memory priority (pid %lu)\n",
                     cls == IDLE_PRIORITY_CLASS ? "Idle" : "Below Normal", io == 0 ? "very low" : io == 1 ? "low" : "normal",
                     mem < MEMORY_PRIORITY_LOW ? "very low" : mem == MEMORY_PRIORITY_LOW ? "low" : "its own", pi.dwProcessId);
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    return static_cast<int>(code);
}

void selftest_run(Checks& c) {
    const auto tail = [](const wchar_t* cl) {
        const std::wstring s(cl);
        const size_t at = run_tail_offset(s);
        return at == std::wstring::npos ? std::wstring(L"<none>") : s.substr(at);
    };
    check(c, tail(L"C:\\h\\headroom.exe run -- cmd /c echo hi") == L"cmd /c echo hi", "run: the command after -- is taken as is");
    check(c, tail(L"\"C:\\Program Files\\h\\headroom.exe\" run --quiet -- \"C:\\x y\\t.exe\" \"a  b\"") ==
                 L"\"C:\\x y\\t.exe\" \"a  b\"",
          "run: quoting and spacing after -- are untouched");
    check(c, tail(L"headroom.exe run --name \"a -- b\" -- real") == L"real", "run: a -- inside a quoted option is not the separator");
    check(c, tail(L"headroom.exe run -- --nested -- x") == L"--nested -- x", "run: only the first -- separates");
    check(c, tail(L"headroom.exe run --") == L"", "run: nothing after -- is an empty command");
    check(c, tail(L"headroom.exe run no separator") == L"<none>", "run: no -- at all is found as none");
    check(c, tail(L"headroom.exe run x\\\"--\\\" -- y") == L"y", "run: escaped quotes do not hide or fake a separator");

    // The wait at the gate, walked through answers with no pipe.
    using Next = GateWait::Next;
    GateWait w;
    w.limit_s = 30;
    bool patient = true;
    for (int i = 0; i < 4; ++i) patient = patient && w.polled(false, false, 1.0 + i) == Next::AskAgain;
    check(c, patient && w.polled(true, true, 6.0) == Next::AskAgain && w.silent == 0 && w.polled(true, false, 7.0) == Next::Start &&
                 !w.overdue,
          "run: at the gate, four polls without an answer do not end the wait; an answered one restores the patience; an open gate starts it");
    GateWait slow;  // a daemon that answers the launch ("wait") and never a poll in time
    slow.limit_s = 30;
    int launches = 0;
    double t = 0;
    for (int cycle = 0; cycle < 50 && !slow.overdue; ++cycle) {
        Next next = Next::AskAgain;
        for (int polls = 0; next == Next::AskAgain && polls < 100; ++polls) {
            t += 2.0;  // a poll's timeout and the pause after it
            next = slow.polled(false, false, t);
        }
        if (slow.overdue) break;  // the next launch goes over as overdue, which the daemon adopts
        ++launches;               // the command is created, the daemon says "wait", it is ended
        t += 1.0;
        slow.sent_back(t);
    }
    check(c, slow.overdue && launches >= 1 && launches <= 3 && t <= 45.0,
          "run: with a daemon too slow for the polls that still answers the launch, the wait is bounded: a few commands "
          "started and ended at most, then overdue (it used to go on for ever, one every second or two)");
    GateWait gone;
    bool waited = true;
    for (int i = 0; i < 4; ++i) waited = waited && gone.polled(false, false, i) == Next::AskAgain;
    check(c, waited && gone.polled(false, false, 5.0) == Next::Start && !gone.overdue,
          "run: five polls in a row without an answer and the daemon is taken for gone: the command starts (invariant 6)");
}

}  // namespace headroom
