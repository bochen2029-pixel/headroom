// headroom · headroom.cpp — verb dispatch and the selftest.
//
// One small exe with verbs (spec 13.5, Appendix B), built the way the author's
// vramtop and everywho are. The table below is the single list that --help, --about
// and the dispatcher all read, so a verb cannot be documented without existing, and a verb
// that is not implemented says so and names the stage that owns it instead of pretending.
//
// What works in this build: `observe` (the sensors and the classifier on the live machine,
// printing what headroom would do; it changes nothing); `run`, `daemon`, `guard`, `status` and
// `level` (stage 1a: the bucket for trees `headroom run` starts, and nothing else); `log` and
// `why` (the enforcement log, invariant 8); `selftest`.
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <string_view>

#include "act.h"
#include "audio.h"
#include "autostart.h"
#include "blow.h"
#include "classify.h"
#include "config.h"
#include "daemon.h"
#include "diskwatch.h"
#include "flatjson.h"
#include "focus.h"
#include "freeze.h"
#include "identity.h"
#include "log.h"
#include "nt.h"
#include "observe.h"
#include "pipe.h"
#include "ram.h"
#include "run.h"
#include "snapshot.h"
#include "state.h"
#include "topology.h"
#include "trees.h"
#include "ui.h"
#include "util.h"
#include "version.h"

namespace headroom {

// 0-4 are the family's exit codes (vramtop, everywho); 5 is this build's. They describe
// headroom's own verbs only. `headroom run` will return the wrapped command's exit code
// (spec 13.2 step 5), so how the wrapper reports its OWN failures without colliding with the
// child's codes is still open: docs/ARCHITECTURE.md, "Open design points".
enum Exit : int {
    kOk = 0,
    kBadArgs = 1,
    kRuntimeError = 2,
    kSelftestFailed = 3,
    kNeedsElevation = 4,
    kNotImplemented = 5,
};

struct Verb {
    const char* name;
    int stage;          // the stage of docs/ROADMAP.md that implements it; 0 = works in this build
    const char* usage;  // as in spec Appendix B
    const char* what;
};

// `guard` is in spec 13.1 but not in Appendix B. `tag`, `pause`, `resume` and `log` are in
// Appendix B but not in the stage 1 scope list of spec 15; they are filed under stage 1 here
// because the sections they implement (5.5, 6.7, invariant 8) are, and `log` came first, with
// `why`, because invariant 8 is not optional for anything that acts. `observe` is not in the spec:
// it is the read-only half of the daemon, added so the classifier can be watched on the live
// machine before anything acts (D15).
constexpr Verb kVerbs[] = {
    {"observe", 0, "headroom observe [--seconds N] [--json] [--interval-ms M] [--summary-s S] [--verbose]",
     "what headroom would do on this machine, live; changes nothing"},
    {"daemon", 0, "headroom daemon [--seconds N] [--level L] [--no-away] [--no-raise] [--act [--act-only-under PID,...]]",
     "the bucket: tree jobs for what `headroom run` starts, the fence, away mode, journal, guard; with --act, also "
     "demotes per process what the classifier calls heavy (off by default, D42)"},
    {"guard", 0, "headroom guard --daemon PID --created T",
     "started by the daemon; if it dies, lifts every fence and restores what the journal lists"},
    {"run", 0, "headroom run [--quiet] [--name N] [--vram SIZE] [--no-wait] -- <command> [args...]",
     "start a command demoted, in its own tree job under the fence when a daemon runs; on its own if not"},
    {"status", 0, "headroom status [--json]", "the daemon's level, fence, away state and trees"},
    {"level", 0, "headroom level <0..4> | up | down", "how many physical cores are kept away from the bucket"},
    {"config", 0, "headroom config [--path | --defaults | --init | --check [FILE]]",
     "the settings in force; where the config file is; write the default one; validate one"},
    {"blow", 0, "headroom blow --list [--all] [--json] | --fire --only-under PID[,PID...] [--max N] [--daemon] | --fire --yes",
     "what the emergency blow would end right now, and what would survive (ends nothing); end the trees under the "
     "processes given, and nothing else; or open the tray panel at the blow of the whole session, which fires only when "
     "a person presses and holds BLOW NOW for a second"},
    {"autostart", 0, "headroom autostart on | off | status",
     "start the daemon at your logon (a scheduled task for headroomw.exe); only this command creates or removes it"},
    {"ui", 0, "headroom ui --check-hotkeys | --preview FILE.png | --demo SECONDS",
     "can the configured hotkeys be registered; draw the tray icons, the flyout and the panel to a picture; or show the "
     "tray icon and its panel by themselves, where the EMERGENCY BLOW button ends nothing"},
    {"toggle", 0, "headroom toggle", "turn the governor off or back on"},
    {"pause", 0, "headroom pause [PID]",
     "turn the governor off: every limit lifted, everything suspended resumed; with a PID, suspend that launched tree"},
    {"resume", 0, "headroom resume [PID | --all]", "turn the governor back on; with a PID or --all, let paused trees go on"},
    {"tag", 0, "headroom tag [<pid|image|path> heavy|protect|neutral [--remember]]",
     "manual override (spec 5.5): into the bucket, never demoted, or neither; with no argument, the tags in force"},
    {"why", 0, "headroom why <pid|image>", "why is this slow: what was done to one process, and the reason"},
    {"log", 0, "headroom log [--tail N] [--json] [--follow]", "the enforcement log: every action and refusal, with its reason"},
    {"mcp", 3, "headroom mcp", "stdio MCP server: headroom figures for agents"},
    {"selftest", 0, "headroom selftest", "offline checks of every module; exit 3 when one fails"},
};

const Verb* find_verb(std::string_view name) {
    for (const Verb& v : kVerbs)
        if (name == v.name) return &v;
    return nullptr;
}

std::string exe_path_utf8() {
    static wchar_t w[32768];  // the longest path Windows hands out; the manifest opts in to long paths
    const DWORD n = GetModuleFileNameW(nullptr, w, static_cast<DWORD>(std::size(w)));
    if (n == 0 || n >= std::size(w)) return {};
    return utf8(std::wstring_view(w, n));
}

void print_help(FILE* f) {
    std::fprintf(f, "headroom %s - %s\n\n", kVersion, kStage);
    std::fprintf(f, "A foreground-first resource governor for Windows 11. Design: headroom-spec-draft.md\n\n");
    for (const Verb& v : kVerbs) {
        if (v.stage == 0)
            std::fprintf(f, "  %-90s  works\n", v.usage);
        else
            std::fprintf(f, "  %-90s  stage %d, not built\n", v.usage, v.stage);
        std::fprintf(f, "      %s\n", v.what);
    }
    std::fprintf(f, "\n  headroom --about      self-description as one JSON line (the contract `peek env` reads)\n");
    std::fprintf(f, "  headroom --version    version and stage\n");
    std::fprintf(f, "  headroom --help       this text\n");
    std::fprintf(f, "\nexit codes: 0 ok, 1 bad arguments, 2 runtime error, 3 selftest failed,\n");
    std::fprintf(f, "            4 needs elevation, 5 verb not implemented in this build\n");
}

// The family's --about contract (vramtop, everywho): one JSON line, stable field names. `verbs`
// lists only what works today, so a reader that prints it as a usage card cannot be misled;
// everything else is under `planned`.
int cmd_about() {
    const std::string exe = exe_path_utf8();
    const size_t slash = exe.find_last_of("\\/");
    const std::string dir = slash == std::string::npos ? std::string() : exe.substr(0, slash + 1);

    std::string j = "{\"organ\":\"headroom\",\"version\":\"";
    j += kVersion;
    j += "\",\"path\":\"" + json_escape(exe) + "\"";
    j += ",\"purpose\":\"" + json_escape(kPurpose) + "\"";
    j += ",\"stage\":\"" + json_escape(kStage) + "\"";
    j += ",\"verbs\":[";
    bool first = true;
    for (const Verb& v : kVerbs) {
        if (v.stage != 0) continue;
        if (!first) j += ",";
        first = false;
        j += "{\"verb\":\"" + json_escape(v.usage) + "\",\"what\":\"" + json_escape(v.what) + "\",\"example\":\"" +
             json_escape(v.usage) + "\"}";
    }
    j += "],\"planned\":[";
    first = true;
    for (const Verb& v : kVerbs) {
        if (v.stage == 0) continue;
        if (!first) j += ",";
        first = false;
        j += "{\"verb\":\"" + json_escape(v.name) + "\",\"stage\":" + std::to_string(v.stage) + ",\"what\":\"" +
             json_escape(v.what) + "\"}";
    }
    j += "],\"mcp\":null";
    // Health is whether a daemon answers on the pipe; with none, `headroom run` still works (fail open).
    std::string reply;
    Flat f;
    if (pipe_call(Line().s("op", "ping").str(), reply, 500) == Call::Ok && Flat::parse(reply, f) && f.boolean("ok"))
        j += ",\"health\":{\"ok\":true,\"detail\":\"" +
             json_escape("daemon " + f.str("daemon") + ", level " + f.str("level") + ", fence " + f.str("fence")) + "\"}";
    else
        j += ",\"health\":{\"ok\":false,\"detail\":\"no daemon is running; `headroom run` still starts commands demoted\"}";
    j += ",\"docs\":\"" + json_escape(dir + "README.md") + "\"";
    j += ",\"tape\":null}";
    std::puts(j.c_str());
    return kOk;
}

// The verb table and the text helpers.
void selftest_core(Checks& c) {
    bool unique = true, sane = true;
    for (size_t i = 0; i < std::size(kVerbs); ++i) {
        if (!kVerbs[i].name[0] || kVerbs[i].stage < 0 || kVerbs[i].stage > 4) sane = false;
        for (size_t k = i + 1; k < std::size(kVerbs); ++k)
            if (std::strcmp(kVerbs[i].name, kVerbs[k].name) == 0) unique = false;
    }
    check(c, unique, "core: verb names are unique");
    check(c, sane, "core: every verb names a stage between 0 and 4");
    const Verb* st = find_verb("selftest");
    check(c, st != nullptr && st->stage == 0, "core: selftest is listed as working");
    check(c, find_verb("nonesuch") == nullptr, "core: an unknown verb is not found");
    check(c, json_escape("a\"b\\c\n\x01") == "a\\\"b\\\\c\\n\\u0001", "core: json_escape: quote, backslash, newline, control");
    check(c, json_escape("\xE2\x80\xA6") == "\xE2\x80\xA6", "core: json_escape: UTF-8 passes through");
    check(c, glob(L"*\\claude-code\\*\\claude.exe", L"C:\\Users\\u\\AppData\\Local\\X\\claude-code\\2.1.321\\abc\\Claude.EXE"),
          "core: glob: a harness path pattern matches across versions, any case");
    check(c, !glob(L"*\\claude-code\\*\\claude.exe", L"C:\\Program Files\\WindowsApps\\Claude_4\\app\\Claude.exe"),
          "core: glob: and does not match the desktop app (F5)");
    check(c, glob(L"vmmem*", L"vmmemWSL") && !glob(L"vmmem", L"vmmemWSL"), "core: glob: a trailing star, and an exact name");
    check(c, iequals(L"C:/A/b.EXE", L"c:\\a\\B.exe"), "core: paths compare without case, either slash");
    check(c, !exe_path_utf8().empty(), "core: own image path is readable");

    // precise_now() is the clock creation times are stamped with (F27). First, that it is that
    // clock at all: it moves between clock ticks, where the coarse one stands still.
    uint64_t last = 0;
    int moved = 0;
    for (const double until = now_s() + 0.005; now_s() < until;) {
        const uint64_t t = precise_now();
        if (t != last) ++moved;
        last = t;
    }
    check(c, moved >= 50, "core: precise_now() moves between clock ticks (fifty times or more in 5 ms)");
    // Then what depends on it: a moment stamped as a process is created never reads earlier than
    // that process's creation time. On the coarse clock it did, about every second time (F27), and
    // a child born just before a squeeze was lifted then counted as born after it.
    int made = 0, behind = 0;
    for (int i = 0; i < 8; ++i) {
        wchar_t line[] = L"cmd.exe /c exit 0";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(nullptr, line, nullptr, nullptr, FALSE, CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) continue;
        const uint64_t stamp = precise_now();
        FILETIME born{}, e{}, k{}, u{};
        if (GetProcessTimes(pi.hProcess, &born, &e, &k, &u)) {
            ++made;
            if (ft64(born) > stamp) ++behind;
        }
        TerminateProcess(pi.hProcess, 0);  // it never ran an instruction
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    check(c, made == 8 && behind == 0,
          "core: a moment stamped as a process is created never reads earlier than its creation time (eight processes; F27)");
}

int cmd_selftest() {
    Checks c;
    std::printf("headroom %s selftest (%s)\n", kVersion, kStage);
    selftest_core(c);
    nt::selftest(c);
    selftest_snapshot(c);
    selftest_identity(c);
    selftest_topology(c);
    selftest_focus(c);
    selftest_audio(c);
    selftest_classify(c);
    selftest_config(c);
    selftest_run(c);
    selftest_flatjson(c);
    selftest_state(c);
    selftest_pipe(c);
    selftest_trees(c);
    selftest_freeze(c);
    selftest_ram(c);
    selftest_diskwatch(c);
    selftest_ui(c);
    selftest_autostart(c);
    selftest_blow(c);
    selftest_act(c);
    selftest_log(c);
    std::printf("%d check(s), %d failed%s\n", c.run, c.failed, c.failed ? "" : " - ALL PASS");
    std::printf("note: nothing here acts on a process the selftest did not start. It sets its own I/O priority and puts\n"
                "      it back, and it adopts, fences, restores and then ends a cmd and ping of its own.\n");
    return c.failed ? kSelftestFailed : kOk;
}

}  // namespace headroom

int main(int argc, char** argv) {
    using namespace headroom;
    if (argc < 2) {
        print_help(stdout);
        return kOk;
    }
    const std::string_view a = argv[1];
    if (a == "--help" || a == "-h" || a == "help" || a == "/?") {
        print_help(stdout);
        return kOk;
    }
    if (a == "--version" || a == "version") {
        std::printf("headroom %s (%s)\n", kVersion, kStage);
        return kOk;
    }
    if (a == "--about" || a == "about") return cmd_about();
    if (a == "--selftest") return cmd_selftest();  // the family's spelling; `headroom selftest` is the spec's

    const Verb* v = find_verb(a);
    if (v == nullptr) {
        std::fprintf(stderr, "headroom: unknown verb '%s' (try: headroom --help)\n", argv[1]);
        return kBadArgs;
    }
    if (std::strcmp(v->name, "selftest") == 0) return cmd_selftest();
    if (std::strcmp(v->name, "observe") == 0) return cmd_observe(argc, argv);
    if (std::strcmp(v->name, "run") == 0) return cmd_run(argc, argv);
    if (std::strcmp(v->name, "daemon") == 0) return cmd_daemon(argc, argv);
    if (std::strcmp(v->name, "guard") == 0) return cmd_guard(argc, argv);
    if (std::strcmp(v->name, "status") == 0) return cmd_status(argc, argv);
    if (std::strcmp(v->name, "level") == 0) return cmd_level(argc, argv);
    if (std::strcmp(v->name, "config") == 0) return cmd_config(argc, argv);
    if (std::strcmp(v->name, "toggle") == 0 || std::strcmp(v->name, "pause") == 0 || std::strcmp(v->name, "resume") == 0)
        return cmd_power(argc, argv);
    if (std::strcmp(v->name, "tag") == 0) return cmd_tag(argc, argv);
    if (std::strcmp(v->name, "ui") == 0) return cmd_ui(argc, argv);
    if (std::strcmp(v->name, "autostart") == 0) return cmd_autostart(argc, argv);
    if (std::strcmp(v->name, "blow") == 0) return cmd_blow(argc, argv);
    if (std::strcmp(v->name, "log") == 0) return cmd_log(argc, argv);
    if (std::strcmp(v->name, "why") == 0) return cmd_why(argc, argv);

    std::fprintf(stderr, "headroom: '%s' is not implemented yet (planned for stage %d, see docs/ROADMAP.md).\n", v->name,
                 v->stage);
    std::fprintf(stderr, "headroom: this build governs only what `headroom run` starts.\n");
    return kNotImplemented;
}
