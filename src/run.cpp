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
// --name, --vram and --no-wait are accepted for the daemon (stage 3 admission) and ignored here.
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

const char* kUsage =
    "usage: headroom run [--quiet] [--name N] [--vram SIZE] [--no-wait] -- <command> [args...]\n"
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
            // likewise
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
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE,
                        CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT | cls, env.data(), nullptr, &si, &pi)) {
        const DWORD e = GetLastError();
        const bool missing = e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND;
        std::fprintf(stderr, "headroom run: %s (error %lu): %s\n", missing ? "command not found" : "could not start the command",
                     e, utf8(command).c_str());
        return missing ? 127 : 126;
    }

    // Before its first instruction: I/O and memory priority (the class came with creation).
    const long io_status = nt::set_io_priority(pi.hProcess, io);
    MEMORY_PRIORITY_INFORMATION m{};
    m.MemoryPriority = mem;
    const BOOL mem_ok = SetProcessInformation(pi.hProcess, ProcessMemoryPriority, &m, sizeof(m));
    ULONG io_now = 99;
    nt::io_priority(pi.hProcess, io_now);
    const DWORD cls_now = GetPriorityClass(pi.hProcess);
    const ULONG mem_now = memory_priority(pi.hProcess);
    const bool took = cls_now == cls && io_now == io && mem_now == mem;

    // With a daemon: hand the still-suspended command over, so its tree job and fence are in place
    // before its first instruction (§13.2 steps 4 and 5).
    bool adopted = false;
    std::string refusal;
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
                                        .str(),
                                    reply, 2000);
        adopted = call == Call::Ok && Flat::parse(reply, r) && r.boolean("ok");
        if (!adopted) refusal = call == Call::Ok ? r.str("error") : std::string("no answer");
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
}

}  // namespace headroom
