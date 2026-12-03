// headroom · observe.cpp — `headroom observe`: the governor's eyes without its hands.
//
// Once a second it takes the process table, reads focus and audio, runs the classifier (spec §5),
// and prints what headroom would do: which trees it would put in the bucket and why, what it
// would protect, and whether away mode would drop the fence. It changes nothing. Processes are
// opened with PROCESS_QUERY_LIMITED_INFORMATION and their tokens with TOKEN_QUERY, and only read
// (identity.cpp); no call that sets anything is reachable from here. Command lines and window
// titles are never printed.
//
// Its uses: to see the classifier's false positives and negatives on the real machine before
// any enforcement exists (spec §16.3), and to measure what the sensing half of the daemon costs.
#include "observe.h"

#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unordered_map>
#include <vector>

#include "audio.h"
#include "classify.h"
#include "focus.h"
#include "identity.h"
#include "nt.h"
#include "sense.h"
#include "snapshot.h"
#include "topology.h"
#include "util.h"

namespace headroom {

namespace {

std::atomic<bool> g_stop{false};

BOOL WINAPI on_ctrl(DWORD) {
    g_stop.store(true);
    return TRUE;
}

struct Options {
    double seconds = 0;  // 0: until Ctrl+C
    int interval_ms = 1000;
    int summary_s = 10;
    int level = 2;
    bool json = false;
    bool verbose = false;
};

const char* kUsage =
    "usage: headroom observe [--seconds N] [--interval-ms M] [--summary-s S] [--level L] [--json] [--verbose]\n"
    "  Prints what headroom would do on this machine, and changes nothing.\n"
    "  --seconds N      stop after N seconds (default: run until Ctrl+C)\n"
    "  --interval-ms M  one snapshot and classification every M ms (default 1000, at least 200)\n"
    "  --summary-s S    a summary every S seconds (default 10)\n"
    "  --level L        the knob level to report the fence for (default 2)\n"
    "  --json           one JSON object per line\n"
    "  --verbose        print every rule tree at once, including the short-lived ones\n";

bool parse(int argc, char** argv, Options& o) {
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        const bool has = i + 1 < argc;
        if (a == "--seconds" && has)
            o.seconds = std::atof(argv[++i]);
        else if (a == "--interval-ms" && has)
            o.interval_ms = std::atoi(argv[++i]);
        else if (a == "--summary-s" && has)
            o.summary_s = std::atoi(argv[++i]);
        else if (a == "--level" && has)
            o.level = std::atoi(argv[++i]);
        else if (a == "--json")
            o.json = true;
        else if (a == "--verbose")
            o.verbose = true;
        else
            return false;
    }
    return o.seconds >= 0 && o.interval_ms >= 200 && o.interval_ms <= 60000 && o.summary_s >= 1 && o.level >= 0;
}

// CPU time as the thread's cycle count; the TSC rate is measured against the performance counter.
double calibrate_tsc_per_ms() {
    const double t0 = now_s();
    const uint64_t c0 = __rdtsc();
    Sleep(50);
    const uint64_t c1 = __rdtsc();
    const double dt = (now_s() - t0) * 1000.0;
    return dt > 0 ? static_cast<double>(c1 - c0) / dt : 0.0;
}

uint64_t process_cpu_100ns() {
    FILETIME c{}, e{}, k{}, u{};
    GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
    return ft64(k) + ft64(u);
}

std::string hex(uint64_t v) {
    char b[24];
    std::snprintf(b, sizeof(b), "0x%llX", static_cast<unsigned long long>(v));
    return b;
}

std::string fmt(const char* f, double x) {
    char b[32];
    std::snprintf(b, sizeof(b), f, x);
    return b;
}

std::string stamp(double t) { return "[" + fmt("%7.1f", t) + "s]"; }

struct Shown {
    double since = 0;
    bool printed = false;
};

void print_tree_start(const Options& o, double t, const Event& e, double cores, int members) {
    if (o.json) {
        std::printf("{\"t\":%.1f,\"event\":\"tree_start\",\"pid\":%lu,\"image\":\"%s\",\"why\":\"%s\",\"rule\":\"%s\","
                    "\"cores\":%.2f,\"members\":%d,\"detail\":\"%s\"}\n",
                    t, e.key.pid, json_escape(utf8(e.image)).c_str(), why_name(e.why), json_escape(e.rule).c_str(),
                    cores, members, json_escape(e.detail).c_str());
        return;
    }
    if (e.why == Why::Behavior)
        std::printf("%s + heavy  %s %lu  behavior: %.1f cores over the window, %s, %d processes\n", stamp(t).c_str(),
                    utf8(e.image).c_str(), e.key.pid, cores, e.detail.c_str(), members);
    else
        std::printf("%s + heavy  %s %lu  rule \"%s\": %.1f cores, %d processes\n", stamp(t).c_str(),
                    utf8(e.image).c_str(), e.key.pid, e.rule.c_str(), cores, members);
}

void print_event(const Options& o, double t, const Event& e) {
    switch (e.kind) {
        case Event::Kind::TreeEnd:
            if (o.json)
                std::printf("{\"t\":%.1f,\"event\":\"tree_end\",\"pid\":%lu,\"image\":\"%s\",\"why\":\"%s\",\"detail\":\"%s\"}\n",
                            t, e.key.pid, json_escape(utf8(e.image)).c_str(), why_name(e.why),
                            json_escape(e.detail).c_str());
            else
                std::printf("%s - heavy  %s %lu  %s\n", stamp(t).c_str(), utf8(e.image).c_str(), e.key.pid,
                            e.detail.c_str());
            break;
        case Event::Kind::Foreground:
            if (o.json)
                std::printf("{\"t\":%.1f,\"event\":\"foreground\",\"pid\":%lu,\"image\":\"%s\",\"members\":%d,\"detail\":\"%s\"}\n",
                            t, e.key.pid, json_escape(utf8(e.image)).c_str(), e.members, json_escape(e.detail).c_str());
            else if (e.key.pid != 0)
                std::printf("%s foreground: %s %lu, %d in its family\n", stamp(t).c_str(), utf8(e.image).c_str(),
                            e.key.pid, e.members);
            else
                std::printf("%s foreground: %s\n", stamp(t).c_str(), e.detail.c_str());
            break;
        case Event::Kind::Audio:
            if (o.json)
                std::printf("{\"t\":%.1f,\"event\":\"audio\",\"anchors\":\"%s\",\"members\":%d}\n", t,
                            json_escape(e.detail).c_str(), e.members);
            else
                std::printf("%s audio: %s; %d processes protected by it\n", stamp(t).c_str(), e.detail.c_str(),
                            e.members);
            break;
        case Event::Kind::Lock:
            if (o.json)
                std::printf("{\"t\":%.1f,\"event\":\"%s\"}\n", t, e.detail.c_str());
            else
                std::printf("%s session %s\n", stamp(t).c_str(), e.detail.c_str());
            break;
        case Event::Kind::TreeStart:
            break;  // printed by the caller, which decides when
    }
}

struct Counts {
    int by_class[4] = {0, 0, 0, 0};
    int other_user = 0, other_session = 0, named = 0, unopenable = 0;
};

Counts count(const std::vector<Verdict>& v) {
    Counts c;
    for (const Verdict& x : v) {
        ++c.by_class[static_cast<int>(x.cls)];
        if (x.why == Why::OtherUser) ++c.other_user;
        if (x.why == Why::OtherSession) ++c.other_session;
        if (x.why == Why::Named) ++c.named;
        if (x.why == Why::NotOpenable) ++c.unopenable;
    }
    return c;
}

}  // namespace

int cmd_observe(int argc, char** argv) {
    Options o;
    if (!parse(argc, argv, o)) {
        std::fputs(kUsage, stderr);
        return 1;
    }
    if (!nt::init()) {
        std::fprintf(stderr, "headroom observe: the ntdll entry points were not found\n");
        return 2;
    }
    SetConsoleCtrlHandler(on_ctrl, TRUE);
    const double tsc_per_ms = calibrate_tsc_per_ms();

    Topology topo;
    read_topology(topo);
    const int level = std::min(o.level, topo.max_level());
    Audio audio;
    const bool audio_ok = audio.start();
    Classifier cls(default_config());
    const Config& cfg = cls.config();
    LockTracker lock;
    const double interval_s = o.interval_ms / 1000.0;
    Sensing sense(cfg.enter_window_s, interval_s);

    if (o.json) {
        std::printf("{\"observe\":{\"interval_ms\":%d,\"level\":%d,\"max_level\":%d,\"bucket_mask\":\"%s\",\"audio\":%s,"
                    "\"rules\":%zu,\"never_touch_names\":%zu,\"enter_cores\":%.1f,\"enter_window_s\":%.0f,"
                    "\"system_busy_min\":%.2f,\"exit_cores\":%.1f,\"exit_calm_s\":%.0f}}\n",
                    o.interval_ms, level, topo.max_level(), hex(bucket_mask(topo, level, kReserveLast)).c_str(),
                    audio_ok ? "true" : "false", cfg.rules.size(), cfg.never_touch.size(), cfg.enter_cores,
                    cfg.enter_window_s, cfg.system_busy_min, cfg.exit_cores, cfg.exit_calm_s);
    } else {
        std::printf("headroom observe: what headroom would do on this machine, every %.1f s. It changes nothing.\n",
                    interval_s);
        std::printf("  never-touch: other users, other sessions, processes that cannot be opened, %zu names\n",
                    cfg.never_touch.size());
        std::printf("  heavy by rule:");
        for (const Rule& r : cfg.rules) std::printf(" %s", utf8(r.pattern).c_str());
        std::printf("\n  heavy by behavior: a tree using %.1f cores or more over %.0f s while the machine is %.0f%%+ busy;"
                    " released below %.1f for %.0f s\n",
                    cfg.enter_cores, cfg.enter_window_s, cfg.system_busy_min * 100, cfg.exit_cores, cfg.exit_calm_s);
        std::printf("  fence at level %d of %d: bucket mask %s (the first cores kept for the user, D38); away mode would drop it to level 0\n",
                    level, topo.max_level(), hex(bucket_mask(topo, level, kReserveLast)).c_str());
        if (!audio_ok) std::printf("  audio sessions could not be read: nothing will be protected by audio\n");
        std::printf("  rule trees are shown once they have lived 5 s (--verbose shows all)\n\n");
    }
    std::fflush(stdout);

    const double t0 = now_s();
    double next_summary = t0 + o.summary_s;
    uint64_t own_cpu_prev = process_cpu_100ns();
    double summary_prev_t = t0;
    std::vector<double> snap_ms;
    std::unordered_map<Key, Shown, KeyHash> rule_shown;
    int iterations = 0, events_total = 0;
    size_t max_trees = 0;
    std::vector<double> all_snap_ms;

    while (!g_stop.load()) {
        const double t_iter = now_s();
        const double rel = t_iter - t0;
        if (o.seconds > 0 && rel >= o.seconds) break;

        Table table;
        Inputs in;
        if (!sense.tick(rel, table, in)) {
            std::fprintf(stderr, "headroom observe: the process snapshot failed\n");
            break;
        }
        const double ms = tsc_per_ms > 0 ? static_cast<double>(sense.last_snapshot_cycles()) / tsc_per_ms : 0.0;
        snap_ms.push_back(ms);
        all_snap_ms.push_back(ms);
        const Focus focus = read_focus();
        const bool locked = lock.update(focus);
        std::vector<DWORD> audio_pids;
        if (audio_ok) audio.active_pids(audio_pids);
        const double busy = sense.busy();
        in.foreground_pid = focus.fg_pid;
        in.locked = locked;
        in.audio_pids = audio_pids;

        std::vector<Event> events;
        const std::vector<Verdict> verdicts = cls.tick(in, events);
        ++iterations;
        max_trees = std::max(max_trees, cls.trees().size());

        for (const Event& e : events) {
            ++events_total;
            if (e.kind == Event::Kind::TreeStart) {
                if (e.why == Why::Rule && !o.json && !o.verbose) {
                    rule_shown[e.key] = Shown{rel, false};  // shown once it has lived 5 s
                } else {
                    print_tree_start(o, rel, e, e.cores, e.members);
                    if (e.why == Why::Rule) rule_shown[e.key] = Shown{rel, true};
                }
            } else if (e.kind == Event::Kind::TreeEnd && e.why == Why::Rule) {
                const auto it = rule_shown.find(e.key);
                if (it != rule_shown.end()) {
                    if (it->second.printed) print_event(o, rel, e);
                    rule_shown.erase(it);
                }
            } else {
                print_event(o, rel, e);
            }
        }
        for (const TreeInfo& t : cls.trees()) {
            if (t.why != Why::Rule) continue;
            const auto it = rule_shown.find(t.root);
            if (it == rule_shown.end() || it->second.printed || rel - it->second.since < 5.0) continue;
            Event e;
            e.key = t.root;
            e.image = t.image;
            e.why = Why::Rule;
            e.rule = t.rule;
            print_tree_start(o, rel, e, t.cores, t.members);
            it->second.printed = true;
        }

        if (t_iter >= next_summary) {
            const Counts c = count(verdicts);
            const bool fullscreen = fullscreen_or_presentation(focus.notification);
            const bool idle_away = focus.idle_ms >= 180000 && audio_pids.empty() && !fullscreen;
            const bool away = (locked || idle_away) && !fullscreen;
            const std::string why_away = locked ? "locked" : idle_away ? "idle " + std::to_string(focus.idle_ms / 1000) + " s, no audio" : "";
            const int fence = away ? 0 : level;
            const uint64_t own_cpu_now = process_cpu_100ns();
            const double span = t_iter - summary_prev_t;
            const double own_pct = span > 0 ? 100.0 * static_cast<double>(own_cpu_now - own_cpu_prev) / 1e7 / span : 0.0;
            own_cpu_prev = own_cpu_now;
            summary_prev_t = t_iter;
            std::sort(snap_ms.begin(), snap_ms.end());
            const double snap_p50 = snap_ms.empty() ? 0.0 : snap_ms[snap_ms.size() / 2];
            snap_ms.clear();
            const int heavy_trees = static_cast<int>(cls.trees().size());
            if (o.json) {
                std::printf("{\"t\":%.1f,\"summary\":{\"busy\":%.2f,\"locked\":%s,\"away\":%s,\"away_reason\":\"%s\","
                            "\"fence_level\":%d,\"bucket_mask\":\"%s\",\"never_touch\":%d,\"other_user\":%d,\"other_session\":%d,"
                            "\"named\":%d,\"unopenable\":%d,\"protected\":%d,\"foreground_family\":%d,\"audio_family\":%d,"
                            "\"neutral\":%d,\"heavy\":%d,\"trees\":%d,\"snapshot_cpu_ms\":%.1f,\"observe_cpu_pct_one_core\":%.2f,"
                            "\"processes\":%zu,\"top\":[",
                            rel, busy, locked ? "true" : "false", away ? "true" : "false", why_away.c_str(), fence,
                            hex(bucket_mask(topo, fence, kReserveLast)).c_str(), c.by_class[0], c.other_user, c.other_session,
                            c.named, c.unopenable, c.by_class[1], cls.foreground_members(), cls.audio_members(),
                            c.by_class[2], c.by_class[3], heavy_trees, snap_p50, own_pct, verdicts.size());
                size_t shown = 0;
                for (const TreeInfo& t : cls.trees()) {
                    if (shown == 5) break;
                    std::printf("%s{\"pid\":%lu,\"image\":\"%s\",\"why\":\"%s\",\"rule\":\"%s\",\"cores\":%.2f,\"members\":%d,\"age_s\":%.0f}",
                                shown ? "," : "", t.root.pid, json_escape(utf8(t.image)).c_str(), why_name(t.why),
                                json_escape(t.rule).c_str(), t.cores, t.members, t.age_s);
                    ++shown;
                }
                std::printf("]}}\n");
            } else {
                std::printf("%s machine %.0f%% busy; %s -> the fence would be at level %d (%s)\n", stamp(rel).c_str(),
                            busy * 100, away ? ("away: " + why_away).c_str() : "not away", fence,
                            hex(bucket_mask(topo, fence, kReserveLast)).c_str());
                std::printf("           %zu processes: never-touch %d (another user %d, another session %d, named %d, "
                            "cannot open %d) | protected %d (foreground family %d, audio %d) | heavy %d in %d trees | "
                            "neutral %d\n",
                            verdicts.size(), c.by_class[0], c.other_user, c.other_session, c.named, c.unopenable,
                            c.by_class[1], cls.foreground_members(), cls.audio_members(), c.by_class[3], heavy_trees,
                            c.by_class[2]);
                size_t shown = 0;
                for (const TreeInfo& t : cls.trees()) {
                    if (shown == 5) break;
                    std::printf("           %s %s %lu (%s%s%s, %.1f cores, %d processes, %.0f s)\n",
                                shown == 0 ? "heaviest:" : "         ", utf8(t.image).c_str(), t.root.pid,
                                why_name(t.why), t.rule.empty() ? "" : " ", t.rule.c_str(), t.cores, t.members,
                                t.age_s);
                    ++shown;
                }
                std::printf("           cost: snapshot %.1f ms of CPU (median); observe used %.1f%% of one core\n",
                            snap_p50, own_pct);
            }
            next_summary += o.summary_s;
        }
        std::fflush(stdout);

        const double next = t_iter + interval_s;
        while (!g_stop.load()) {
            const double left = next - now_s();
            if (left <= 0) break;
            Sleep(static_cast<DWORD>(std::min(left * 1000.0, 100.0)) + 1);
        }
    }

    std::sort(all_snap_ms.begin(), all_snap_ms.end());
    const double p50 = all_snap_ms.empty() ? 0.0 : all_snap_ms[all_snap_ms.size() / 2];
    const double p95 = all_snap_ms.empty() ? 0.0 : all_snap_ms[static_cast<size_t>(static_cast<double>(all_snap_ms.size() - 1) * 0.95)];
    std::printf("{\"observe\":\"done\",\"seconds\":%.1f,\"iterations\":%d,\"events\":%d,\"max_trees\":%zu,"
                "\"snapshot_cpu_ms_p50\":%.1f,\"snapshot_cpu_ms_p95\":%.1f,\"identities_cached\":%zu}\n",
                now_s() - t0, iterations, events_total, max_trees, p50, p95, sense.ids().size());
    audio.stop();
    return 0;
}

}  // namespace headroom
