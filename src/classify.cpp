// headroom · classify.cpp — see classify.h.
#include "classify.h"

#include <algorithm>
#include <numeric>
#include <unordered_set>

namespace headroom {

const char* class_name(Class c) {
    switch (c) {
        case Class::NeverTouch: return "never-touch";
        case Class::Protected: return "protected";
        case Class::Neutral: return "neutral";
        case Class::Heavy: return "heavy";
    }
    return "?";
}

const char* why_name(Why w) {
    switch (w) {
        case Why::None: return "-";
        case Why::NotOpenable: return "cannot be opened";
        case Why::OtherUser: return "another user";
        case Why::OtherSession: return "another session";
        case Why::Named: return "named";
        case Why::Tagged: return "tagged protect";
        case Why::Foreground: return "foreground";
        case Why::ForegroundGrace: return "foreground grace";
        case Why::Audio: return "audio";
        case Why::AudioGrace: return "audio grace";
        case Why::Rule: return "rule";
        case Why::UnderRule: return "under a rule";
        case Why::Behavior: return "behavior";
        case Why::UnderBehavior: return "under behavior";
    }
    return "?";
}

Config default_config() {
    Config c;
    // Spec Appendix A (v0.2): the user's own session only; other users and sessions are never
    // touched without being named (D16).
    c.never_touch = {
        L"explorer.exe",        L"sihost.exe",       L"ctfmon.exe",
        L"ShellHost.exe",       L"ShellExperienceHost.exe", L"StartMenuExperienceHost.exe",
        L"SearchHost.exe",      L"TextInputHost.exe", L"RuntimeBroker.exe",
        L"ApplicationFrameHost.exe", L"svchost.exe", L"dllhost.exe",
        L"taskhostw.exe",       L"backgroundTaskHost.exe", L"SecurityHealthHost.exe",
        L"WindowsTerminal.exe", L"Taskmgr.exe",      L"OpenConsole.exe",
        L"conhost.exe",         L"headroom.exe",     L"vramtop.exe",
    };
    c.rules = {
        {"build driver", Rule::Kind::Image, L"msbuild.exe"},
        {"build driver", Rule::Kind::Image, L"ninja.exe"},
        {"build driver", Rule::Kind::Image, L"cargo.exe"},
        {"build driver", Rule::Kind::Image, L"make.exe"},
        {"encoder", Rule::Kind::Image, L"ffmpeg.exe"},
        {"claude code session", Rule::Kind::AncestorPath, L"*\\claude-code\\*\\claude.exe"},
    };
    return c;
}

namespace {

bool key_less(const Key& a, const Key& b) { return a.pid != b.pid ? a.pid < b.pid : a.created < b.created; }

// Indices with parents first: a validated parent started no later than its child.
std::vector<int> parents_first(const std::vector<View>& v) {
    std::vector<int> o(v.size());
    std::iota(o.begin(), o.end(), 0);
    std::stable_sort(o.begin(), o.end(), [&](int a, int b) {
        return v[static_cast<size_t>(a)].key.created < v[static_cast<size_t>(b)].key.created;
    });
    return o;
}

std::string pct(double f) { return std::to_string(static_cast<int>(f * 100.0 + 0.5)) + "%"; }

}  // namespace

std::vector<Verdict> Classifier::tick(const Inputs& in, std::vector<Event>& events) {
    const std::vector<View>& P = in.procs;
    const size_t n = P.size();
    const double now = in.now;
    std::vector<Verdict> v(n);
    const auto at = [&](int i) -> const View& { return P[static_cast<size_t>(i)]; };

    std::unordered_map<DWORD, int> by_pid;
    by_pid.reserve(n);
    for (size_t i = 0; i < n; ++i) by_pid[P[i].key.pid] = static_cast<int>(i);
    const auto find_key = [&](const Key& k) {
        const auto it = by_pid.find(k.pid);
        return it != by_pid.end() && at(it->second).key.created == k.created ? it->second : -1;
    };
    std::unordered_map<std::wstring, std::vector<int>> by_path;
    for (size_t i = 0; i < n; ++i)
        if (!P[i].path.empty()) by_path[folded(P[i].path)].push_back(static_cast<int>(i));

    // ---- §5.0 never-touch: structural first (D16), then by name or path, then by a protect tag
    //      (§5.5): a tagged process and everything descended from it, or every match of a pattern.
    const std::vector<int> order = parents_first(P);
    std::vector<char> tag_protect(n, 0);
    for (const int i : order) {
        const size_t u = static_cast<size_t>(i);
        if (P[u].parent >= 0 && tag_protect[static_cast<size_t>(P[u].parent)]) {
            tag_protect[u] = 1;
            continue;
        }
        for (const Tag& t : tags_) {
            if (t.heavy) continue;
            if ((t.target == Tag::Target::Process && t.key == P[u].key) ||
                (t.target == Tag::Target::Image && glob(t.pattern, P[u].image)) ||
                (t.target == Tag::Target::Path && !P[u].path.empty() && glob(t.pattern, P[u].path)))
                tag_protect[u] = 1;
        }
    }
    for (size_t i = 0; i < n; ++i) {
        const View& p = P[i];
        Why w = Why::None;
        if (!p.openable) {
            w = Why::NotOpenable;
        } else if (!p.same_user) {
            w = Why::OtherUser;
        } else if (!p.same_session) {
            w = Why::OtherSession;
        } else {
            for (const std::wstring& g : cfg_.never_touch) {
                if (glob(g, p.image)) {
                    w = Why::Named;
                    break;
                }
            }
            if (w == Why::None && !p.path.empty())
                for (const std::wstring& g : cfg_.protect_paths)
                    if (glob(g, p.path)) w = Why::Named;
            if (w == Why::None && tag_protect[i]) w = Why::Tagged;
        }
        if (w != Why::None) v[i] = Verdict{Class::NeverTouch, w, -1};
    }

    // ---- §5.1 protected by activity. App family: the anchor's image path, connected by ancestry.
    const auto family = [&](int anchor) {
        std::vector<int> fam;
        if (anchor < 0) return fam;
        fam.push_back(anchor);
        if (at(anchor).path.empty()) return fam;
        const auto it = by_path.find(folded(at(anchor).path));
        if (it == by_path.end()) return fam;
        const std::unordered_set<int> same(it->second.begin(), it->second.end());
        std::unordered_set<int> seen{anchor};
        for (size_t k = 0; k < fam.size(); ++k) {
            const View& x = at(fam[k]);
            const auto visit = [&](int y) {
                if (y >= 0 && same.count(y) != 0 && seen.insert(y).second) fam.push_back(y);
            };
            visit(x.parent);
            for (const int ch : x.children) visit(ch);
        }
        return fam;
    };
    int fg_anchor = -1;
    if (in.foreground_pid != 0 && !in.locked) {
        const auto it = by_pid.find(in.foreground_pid);
        if (it != by_pid.end()) fg_anchor = it->second;
    }
    const std::vector<int> fg_fam = family(fg_anchor);
    std::vector<int> audio_anchors, audio_fam;
    {
        std::unordered_set<int> seen;
        for (const DWORD pid : in.audio_pids) {
            const auto it = by_pid.find(pid);
            if (it == by_pid.end()) continue;
            audio_anchors.push_back(it->second);
            for (const int i : family(it->second))
                if (seen.insert(i).second) audio_fam.push_back(i);
        }
    }
    std::vector<char> is_fg(n, 0), is_audio(n, 0);
    for (const int i : fg_fam) {
        is_fg[static_cast<size_t>(i)] = 1;
        fg_until_[at(i).key] = now + cfg_.foreground_grace_s;
    }
    for (const int i : audio_fam) {
        is_audio[static_cast<size_t>(i)] = 1;
        audio_until_[at(i).key] = now + cfg_.audio_grace_s;
    }
    for (size_t i = 0; i < n; ++i) {
        if (v[i].cls == Class::NeverTouch) continue;
        Why w = Why::None;
        if (is_fg[i]) {
            w = Why::Foreground;
        } else if (is_audio[i]) {
            w = Why::Audio;
        } else {
            const auto f = fg_until_.find(P[i].key);
            const auto a = audio_until_.find(P[i].key);
            if (f != fg_until_.end() && f->second > now)
                w = Why::ForegroundGrace;
            else if (a != audio_until_.end() && a->second > now)
                w = Why::AudioGrace;
        }
        if (w != Why::None) v[i] = Verdict{Class::Protected, w, -1};
    }
    const auto expire = [now](std::unordered_map<Key, double, KeyHash>& m) {
        for (auto it = m.begin(); it != m.end();) {
            if (it->second <= now)
                it = m.erase(it);
            else
                ++it;
        }
    };
    expire(fg_until_);
    expire(audio_until_);
    fg_members_ = static_cast<int>(fg_fam.size());
    audio_members_ = static_cast<int>(audio_fam.size());

    if (in.locked != last_locked_) {
        Event e;
        e.kind = Event::Kind::Lock;
        e.detail = in.locked ? "locked" : "unlocked";
        events.push_back(e);
        last_locked_ = in.locked;
    }
    const Key fg_key = fg_anchor >= 0 ? at(fg_anchor).key : Key{};
    if (!(fg_key == last_fg_)) {
        Event e;
        e.kind = Event::Kind::Foreground;
        e.key = fg_key;
        e.members = static_cast<int>(fg_fam.size());
        if (fg_anchor >= 0)
            e.image = at(fg_anchor).image;
        else
            e.detail = in.locked ? "none (locked)" : "none";
        events.push_back(e);
        last_fg_ = fg_key;
    }
    std::vector<Key> audio_keys;
    for (const int a : audio_anchors) audio_keys.push_back(at(a).key);
    std::sort(audio_keys.begin(), audio_keys.end(), key_less);
    if (audio_keys != last_audio_) {
        Event e;
        e.kind = Event::Kind::Audio;
        e.members = static_cast<int>(audio_fam.size());
        for (const int a : audio_anchors) e.detail += (e.detail.empty() ? "" : ", ") + utf8(at(a).image);
        if (e.detail.empty()) e.detail = "none";
        events.push_back(e);
        last_audio_ = audio_keys;
    }

    // ---- §5.3 heavy by rule, by lineage as a job would hold it: a direct match and its
    //      descendants; an ancestor-path rule covers every descendant of a matching process. A
    //      "heavy" tag (§5.5) is a rule made at run time; its trees carry the rule index -2.
    constexpr int kTagRule = -2;
    std::vector<char> covered(n, 0), anc_match(n, 0);
    std::vector<int> rule_of(n, -1), anc_rule(n, -1), root_of(n, -1);
    for (const int i : order) {
        const size_t u = static_cast<size_t>(i);
        const View& p = P[u];
        if (p.parent >= 0) {
            const size_t pu = static_cast<size_t>(p.parent);
            if (anc_match[pu]) {
                anc_match[u] = 1;
                anc_rule[u] = anc_rule[pu];
            } else if (!P[pu].path.empty()) {
                for (size_t r = 0; r < cfg_.rules.size(); ++r) {
                    const Rule& rule = cfg_.rules[r];
                    if (rule.kind == Rule::Kind::AncestorPath && glob(rule.pattern, P[pu].path)) {
                        anc_match[u] = 1;
                        anc_rule[u] = static_cast<int>(r);
                        break;
                    }
                }
            }
        }
        int direct = -1;
        for (size_t r = 0; r < cfg_.rules.size() && direct < 0; ++r) {
            const Rule& rule = cfg_.rules[r];
            switch (rule.kind) {
                case Rule::Kind::Image:
                    if (glob(rule.pattern, p.image)) direct = static_cast<int>(r);
                    break;
                case Rule::Kind::Path:
                    if (!p.path.empty() && glob(rule.pattern, p.path)) direct = static_cast<int>(r);
                    break;
                case Rule::Kind::CommandLine:
                    if (in.cmdline && v[u].cls == Class::Neutral && glob(rule.pattern, in.cmdline(i)))
                        direct = static_cast<int>(r);
                    break;
                case Rule::Kind::AncestorPath:
                    break;
            }
        }
        bool tagged = false;
        for (const Tag& t : tags_) {
            if (!t.heavy || direct >= 0) continue;
            if ((t.target == Tag::Target::Process && t.key == p.key) ||
                (t.target == Tag::Target::Image && glob(t.pattern, p.image)) ||
                (t.target == Tag::Target::Path && !p.path.empty() && glob(t.pattern, p.path)))
                tagged = true;
        }
        if (p.parent >= 0 && covered[static_cast<size_t>(p.parent)]) {
            covered[u] = 1;
            rule_of[u] = rule_of[static_cast<size_t>(p.parent)];
            root_of[u] = root_of[static_cast<size_t>(p.parent)];
        } else if ((direct >= 0 || anc_match[u] || tagged) && v[u].cls != Class::NeverTouch) {
            // A never-touch process is never the root of a tree: a rule or tag that names one
            // must not sweep up everything it started (a heavy tag on explorer, say).
            covered[u] = 1;
            rule_of[u] = direct >= 0 ? direct : anc_match[u] ? anc_rule[u] : kTagRule;
            root_of[u] = i;
        }
    }
    for (size_t i = 0; i < n; ++i) {
        if (!covered[i] || v[i].cls != Class::Neutral) continue;
        v[i] = Verdict{Class::Heavy, root_of[i] == static_cast<int>(i) ? Why::Rule : Why::UnderRule, root_of[i]};
    }

    // ---- §5.4 heavy by behavior (D28): subtree load counted through demotable processes only
    std::vector<char> demotable(n, 0);
    for (size_t i = 0; i < n; ++i) demotable[i] = v[i].cls == Class::Neutral;
    std::vector<double> sub_w(n, 0.0), sub_r(n, 0.0);
    for (auto it = order.rbegin(); it != order.rend(); ++it) {  // children before parents
        const size_t u = static_cast<size_t>(*it);
        sub_w[u] += P[u].cores_window;
        sub_r[u] += P[u].cores_recent;
        if (P[u].parent >= 0 && demotable[u]) {
            sub_w[static_cast<size_t>(P[u].parent)] += sub_w[u];
            sub_r[static_cast<size_t>(P[u].parent)] += sub_r[u];
        }
    }
    const bool busy = in.system_busy >= cfg_.system_busy_min;
    std::vector<char> candidate(n, 0);
    for (size_t i = 0; i < n; ++i)
        candidate[i] = demotable[i] && busy && sub_w[i] >= cfg_.enter_cores && P[i].age_s >= cfg_.enter_window_s - 0.25;

    for (auto it = behavior_.begin(); it != behavior_.end();) {
        const int i = find_key(it->first);
        std::string end;
        if (i < 0) {
            end = "exited";
        } else if (v[static_cast<size_t>(i)].cls == Class::Protected) {
            end = std::string("protected (") + why_name(v[static_cast<size_t>(i)].why) + ")";
        } else if (v[static_cast<size_t>(i)].cls != Class::Neutral) {
            end = covered[static_cast<size_t>(i)] ? "now under a rule" : "never-touch";
        } else if (sub_r[static_cast<size_t>(i)] < cfg_.exit_cores) {
            if (it->second.calm_since < 0)
                it->second.calm_since = now;
            else if (now - it->second.calm_since >= cfg_.exit_calm_s)
                end = "calm for " + std::to_string(static_cast<int>(cfg_.exit_calm_s)) + " s";
        } else {
            it->second.calm_since = -1;
        }
        if (!end.empty()) {
            Event e;
            e.kind = Event::Kind::TreeEnd;
            e.key = it->first;
            e.image = it->second.image;
            e.why = Why::Behavior;
            e.detail = end;
            events.push_back(e);
            it = behavior_.erase(it);
        } else {
            ++it;
        }
    }
    const auto under_behavior_root = [&](int i) {
        for (int x = i, depth = 0; x >= 0 && depth < 64; x = at(x).parent, ++depth)
            if (behavior_.count(at(x).key) != 0) return true;
        return false;
    };
    std::vector<Key> started_behavior;
    for (size_t i = 0; i < n; ++i) {
        if (!candidate[i]) continue;
        bool deeper = false;
        for (const int ch : P[i].children)
            if (candidate[static_cast<size_t>(ch)]) deeper = true;
        if (deeper || under_behavior_root(static_cast<int>(i))) continue;
        Tracked t;
        t.image = P[i].image;
        t.since = now;
        behavior_.emplace(P[i].key, t);
        started_behavior.push_back(P[i].key);
    }
    for (const auto& [key, t] : behavior_) {
        const int r = find_key(key);
        if (r < 0) continue;
        std::vector<int> stack{r};
        while (!stack.empty()) {
            const int x = stack.back();
            stack.pop_back();
            Verdict& vx = v[static_cast<size_t>(x)];
            if (vx.cls == Class::Neutral) vx = Verdict{Class::Heavy, x == r ? Why::Behavior : Why::UnderBehavior, r};
            for (const int ch : at(x).children) stack.push_back(ch);
        }
    }

    // ---- the trees, as they stand
    std::unordered_map<int, TreeInfo> by_root;
    for (size_t i = 0; i < n; ++i) {
        if (v[i].cls != Class::Heavy || v[i].tree < 0) continue;
        TreeInfo& t = by_root[v[i].tree];
        ++t.members;
        t.cores += P[i].cores_window;
    }
    std::unordered_set<Key, KeyHash> rule_roots_now;
    trees_.clear();
    for (auto& [r, t] : by_root) {
        const View& root = at(r);
        t.root = root.key;
        t.image = root.image;
        const auto b = behavior_.find(root.key);
        if (b != behavior_.end()) {
            t.why = Why::Behavior;
            t.age_s = now - b->second.since;
        } else {
            t.why = Why::Rule;
            const int ri = rule_of[static_cast<size_t>(r)];
            t.rule = ri >= 0 && static_cast<size_t>(ri) < cfg_.rules.size() ? cfg_.rules[static_cast<size_t>(ri)].name
                     : ri == kTagRule                                           ? std::string("tag")
                                                                                : std::string();
            rule_roots_now.insert(root.key);
            const auto rr = rule_roots_.find(root.key);
            t.age_s = rr != rule_roots_.end() ? now - rr->second.since : 0.0;
        }
        trees_.push_back(t);
    }
    std::sort(trees_.begin(), trees_.end(), [](const TreeInfo& a, const TreeInfo& b) { return a.cores > b.cores; });
    const auto tree_of = [&](const Key& k) -> const TreeInfo* {
        for (const TreeInfo& t : trees_)
            if (t.root == k) return &t;
        return nullptr;
    };

    // ---- tree events
    for (auto it = rule_roots_.begin(); it != rule_roots_.end();) {
        if (rule_roots_now.count(it->first) != 0) {
            ++it;
            continue;
        }
        Event e;
        e.kind = Event::Kind::TreeEnd;
        e.key = it->first;
        e.image = it->second.image;
        e.why = Why::Rule;
        e.rule = it->second.rule;
        e.detail = find_key(it->first) < 0 ? "exited" : "no longer heavy";
        events.push_back(e);
        it = rule_roots_.erase(it);
    }
    for (const Key& k : rule_roots_now) {
        if (rule_roots_.count(k) != 0) continue;
        const TreeInfo* t = tree_of(k);
        Tracked tr;
        tr.image = t != nullptr ? t->image : std::wstring();
        tr.rule = t != nullptr ? t->rule : std::string();
        tr.since = now;
        rule_roots_.emplace(k, tr);
        Event e;
        e.kind = Event::Kind::TreeStart;
        e.key = k;
        e.image = tr.image;
        e.why = Why::Rule;
        e.rule = tr.rule;
        e.cores = t != nullptr ? t->cores : 0.0;
        e.members = t != nullptr ? t->members : 0;
        events.push_back(e);
    }
    for (const Key& k : started_behavior) {
        const TreeInfo* t = tree_of(k);
        const int i = find_key(k);
        Event e;
        e.kind = Event::Kind::TreeStart;
        e.key = k;
        e.image = i >= 0 ? at(i).image : std::wstring();
        e.why = Why::Behavior;
        e.cores = i >= 0 ? sub_w[static_cast<size_t>(i)] : 0.0;
        e.members = t != nullptr ? t->members : 0;
        e.detail = "machine " + pct(in.system_busy) + " busy";
        events.push_back(e);
    }
    return v;
}

// ------------------------------------------------------------------ selftest
namespace {

struct Fake {
    std::vector<View> v;
    int add(DWORD pid, int parent, const wchar_t* image, const wchar_t* path, double cores = 0.0, bool same_user = true) {
        View x;
        x.key = Key{pid, 1000 + v.size()};
        x.parent = parent;
        x.image = image;
        x.path = path;
        x.cores_window = cores;
        x.cores_recent = cores;
        x.same_user = same_user;
        x.age_s = 60.0;
        v.push_back(x);
        const int i = static_cast<int>(v.size() - 1);
        if (parent >= 0) v[static_cast<size_t>(parent)].children.push_back(i);
        return i;
    }
    Inputs at(double now, DWORD fg, double busy) const {
        Inputs in;
        in.now = now;
        in.procs = v;
        in.foreground_pid = fg;
        in.system_busy = busy;
        return in;
    }
};

bool has_event(const std::vector<Event>& ev, Event::Kind kind, const Key& k) {
    for (const Event& e : ev)
        if (e.kind == kind && e.key == k) return true;
    return false;
}

}  // namespace

void selftest_classify(Checks& c) {
    const wchar_t* desktop = L"C:\\Program Files\\WindowsApps\\Claude_4\\app\\Claude.exe";
    const wchar_t* cli = L"C:\\Users\\u\\AppData\\Local\\Claude-Data\\x\\claude-code\\2.1.321\\abc\\claude.exe";
    const wchar_t* python = L"C:\\Python\\python.exe";
    const wchar_t* edge = L"C:\\Edge\\msedge.exe";

    Fake f;
    const int sys = f.add(4, -1, L"System", L"", 0.0, false);
    const int explorer = f.add(1000, -1, L"explorer.exe", L"C:\\Windows\\explorer.exe");
    const int desk = f.add(1100, explorer, L"claude.exe", desktop);
    const int desk_child = f.add(1101, desk, L"claude.exe", desktop);
    const int session = f.add(1200, desk, L"claude.exe", cli);
    const int shell = f.add(1201, session, L"cmd.exe", L"C:\\Windows\\System32\\cmd.exe");
    const int ninja = f.add(1202, shell, L"ninja.exe", L"C:\\tools\\ninja.exe", 0.1);
    const int compiler = f.add(1203, ninja, L"cl.exe", L"C:\\VS\\cl.exe", 0.9);
    const int console = f.add(1204, shell, L"conhost.exe", L"C:\\Windows\\System32\\conhost.exe");
    const int bash = f.add(1300, explorer, L"bash.exe", L"C:\\Git\\usr\\bin\\bash.exe", 0.05);
    const int py = f.add(1301, bash, L"python.exe", python, 0.1);
    const int w1 = f.add(1302, py, L"python.exe", python, 0.8);
    f.add(1303, py, L"python.exe", python, 0.8);
    f.add(1304, py, L"python.exe", python, 0.8);
    const int browser = f.add(1400, explorer, L"msedge.exe", edge);
    const int tab = f.add(1401, browser, L"msedge.exe", edge);
    const auto key = [&](int i) { return f.v[static_cast<size_t>(i)].key; };

    Classifier k(default_config());
    std::vector<Event> ev;
    std::vector<Verdict> r = k.tick(f.at(1.0, 1100, 0.95), ev);
    const auto& R = r;
    const auto is = [&](int i, Class cl, Why w) { return R[static_cast<size_t>(i)].cls == cl && R[static_cast<size_t>(i)].why == w; };
    check(c, is(sys, Class::NeverTouch, Why::OtherUser), "classify: another user's process is never touched (D16)");
    check(c, is(explorer, Class::NeverTouch, Why::Named), "classify: explorer is never touched, by name");
    check(c, is(desk, Class::Protected, Why::Foreground) && is(desk_child, Class::Protected, Why::Foreground),
          "classify: the foreground app and its same-image child are protected");
    check(c, r[static_cast<size_t>(session)].cls == Class::Neutral,
          "classify: the CLI shares the name claude.exe but not the path, so it is not in the family (F5)");
    check(c, is(shell, Class::Heavy, Why::Rule) && is(compiler, Class::Heavy, Why::UnderRule) &&
                 r[static_cast<size_t>(compiler)].tree == shell,
          "classify: a Claude Code session's tool tree is heavy by its ancestor-path rule");
    check(c, is(ninja, Class::Heavy, Why::UnderRule), "classify: a rule match inside a covered lineage joins that tree");
    check(c, is(console, Class::NeverTouch, Why::Named), "classify: a console host stays never-touch while there is no tree job");
    check(c, is(py, Class::Heavy, Why::Behavior) && is(w1, Class::Heavy, Why::UnderBehavior) &&
                 r[static_cast<size_t>(bash)].cls == Class::Neutral,
          "classify: behavior picks the deepest process that carries the load, not its shell (D28)");
    check(c, r[static_cast<size_t>(browser)].cls == Class::Neutral, "classify: an idle background app is neutral");
    check(c, has_event(ev, Event::Kind::TreeStart, key(shell)) && has_event(ev, Event::Kind::TreeStart, key(py)) &&
                 has_event(ev, Event::Kind::Foreground, key(desk)),
          "classify: the first tick reports both trees and the foreground");

    r = k.tick(f.at(2.0, 0, 0.95), ev);
    check(c, is(desk, Class::Protected, Why::ForegroundGrace), "classify: protection lingers for the grace period");
    r = k.tick(f.at(5.5, 0, 0.95), ev);
    check(c, r[static_cast<size_t>(desk)].cls == Class::Neutral, "classify: and ends after it (3 s)");

    Inputs locked = f.at(6.0, 1400, 0.95);
    locked.locked = true;
    r = k.tick(locked, ev);
    check(c, r[static_cast<size_t>(browser)].cls == Class::Neutral, "classify: while locked nothing is protected by focus (D26)");

    Inputs playing = f.at(7.0, 0, 0.95);
    playing.audio_pids = {1401};
    r = k.tick(playing, ev);
    check(c, is(browser, Class::Protected, Why::Audio) && is(tab, Class::Protected, Why::Audio),
          "classify: an audio session protects its whole family");
    r = k.tick(f.at(11.0, 0, 0.95), ev);
    check(c, is(browser, Class::Protected, Why::AudioGrace), "classify: audio protection lingers 5 s");
    r = k.tick(f.at(12.5, 0, 0.95), ev);
    check(c, r[static_cast<size_t>(browser)].cls == Class::Neutral, "classify: and then ends");

    Fake calm = f;
    for (const int i : {py, w1, w1 + 1, w1 + 2}) {
        calm.v[static_cast<size_t>(i)].cores_window = 0.1;
        calm.v[static_cast<size_t>(i)].cores_recent = 0.1;
    }
    r = k.tick(calm.at(13.0, 0, 0.95), ev);
    check(c, is(py, Class::Heavy, Why::Behavior), "classify: a calming tree stays heavy at first");
    r = k.tick(calm.at(20.0, 0, 0.95), ev);
    check(c, is(py, Class::Heavy, Why::Behavior), "classify: and after 7 s of calm");
    ev.clear();
    r = k.tick(calm.at(28.5, 0, 0.95), ev);
    check(c, r[static_cast<size_t>(py)].cls == Class::Neutral && has_event(ev, Event::Kind::TreeEnd, key(py)),
          "classify: and is released after 15 s of calm");

    Classifier quiet(default_config());
    r = quiet.tick(f.at(1.0, 0, 0.5), ev);
    check(c, r[static_cast<size_t>(py)].cls == Class::Neutral, "classify: no behavior demotion while the machine is not busy");

    Fake young = f;
    for (View& x : young.v) x.age_s = 1.0;
    Classifier fresh(default_config());
    r = fresh.tick(young.at(1.0, 0, 0.95), ev);
    check(c, r[static_cast<size_t>(py)].cls == Class::Neutral, "classify: a load seen for less than the window is not yet heavy");

    Classifier focus(default_config());
    focus.tick(f.at(1.0, 0, 0.95), ev);
    ev.clear();
    r = focus.tick(f.at(2.0, 1301, 0.95), ev);
    check(c, is(py, Class::Protected, Why::Foreground) && is(w1, Class::Protected, Why::Foreground) &&
                 has_event(ev, Event::Kind::TreeEnd, key(py)),
          "classify: gaining focus releases a behavior tree at once");

    // Manual overrides (5.5). A protect tag on the session's shell spares it and what it starts;
    // a heavy tag makes a tree of an app no rule names; never-touch still wins over a heavy tag.
    Classifier tagged(default_config());
    Tag spare;
    spare.target = Tag::Target::Process;
    spare.key = key(shell);
    spare.heavy = false;
    Tag make_heavy;
    make_heavy.target = Tag::Target::Image;
    make_heavy.pattern = L"msedge.exe";
    Tag on_explorer;
    on_explorer.target = Tag::Target::Process;
    on_explorer.key = key(explorer);
    tagged.set_tags({spare, make_heavy, on_explorer});
    r = tagged.tick(f.at(1.0, 0, 0.5), ev);
    check(c, is(shell, Class::NeverTouch, Why::Tagged) && is(compiler, Class::NeverTouch, Why::Tagged),
          "classify: a protect tag on a process spares it and everything descended from it");
    check(c, is(browser, Class::Heavy, Why::Rule) && is(tab, Class::Heavy, Why::UnderRule) && !tagged.trees().empty() &&
                 tagged.trees()[0].rule == "tag",
          "classify: a heavy tag by image makes a tree, named as a tag");
    check(c, is(explorer, Class::NeverTouch, Why::Named) && r[static_cast<size_t>(desk)].cls == Class::Neutral,
          "classify: a heavy tag cannot reach a never-touch process, and does not pass through it to its children");

    Config with_path = default_config();
    with_path.protect_paths.push_back(L"C:\\tools\\*");
    Classifier by_path(with_path);
    r = by_path.tick(f.at(1.0, 0, 0.95), ev);
    check(c, is(ninja, Class::NeverTouch, Why::Named) && is(shell, Class::Heavy, Why::Rule),
          "classify: a protect rule by path spares what matches, inside a heavy tree too");
}

}  // namespace headroom
