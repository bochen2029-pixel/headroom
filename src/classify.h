// headroom · classify.h — spec §5: every process's class each tick, and why.
//
// Pure: it is told about processes, focus, audio and load, and says what is never-touch,
// protected, neutral or heavy. It opens nothing and changes nothing, so it is the same code for
// `headroom observe` (which only prints) and for the daemon (which will act on it), and its
// selftest runs on synthetic tables.
//
// Precedence, first match wins (§5): never-touch (structural first, D16; then by name), protected
// by activity (foreground family, audio families, grace periods; nothing by focus while locked,
// D26), heavy by rule (by lineage, like a job; harness rules by path pattern, D18), heavy by
// behavior (the deepest demotable process whose subtree carries the load, D28, with hysteresis).
// Heavy by launch (§5.2) arrives with the wrapper.
#pragma once
#include "snapshot.h"

#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace headroom {

enum class Class : uint8_t { NeverTouch, Protected, Neutral, Heavy };

enum class Why : uint8_t {
    None,
    NotOpenable, OtherUser, OtherSession, Named,     // never-touch
    Tagged,                                          // never-touch by a "protect" tag (5.5)
    Foreground, ForegroundGrace, Audio, AudioGrace,  // protected
    Rule, UnderRule,                                 // heavy by rule
    Behavior, UnderBehavior,                         // heavy by behavior
};

const char* class_name(Class c);
const char* why_name(Why w);

struct Rule {
    enum class Kind { Image, Path, AncestorPath, CommandLine };
    std::string name;
    Kind kind = Kind::Image;
    std::wstring pattern;  // case-insensitive glob over the image name, the path or the command line
};

struct Config {
    double enter_cores = 2.0;  // §5.4 defaults
    double enter_window_s = 3.0;
    double system_busy_min = 0.70;
    double exit_cores = 0.5;
    double exit_calm_s = 15.0;
    double foreground_grace_s = 3.0;  // §5.1 defaults
    double audio_grace_s = 5.0;
    std::vector<std::wstring> never_touch;  // image-name globs for the user's own session (App. A)
    std::vector<std::wstring> protect_paths;  // full-path globs never demoted (a "protect" rule or tag)
    std::vector<Rule> rules;
};

// A manual override (spec 5.5), set at run time with `headroom tag`. By process: that process and
// everything descended from it. By image name or path: every process that matches.
struct Tag {
    enum class Target { Process, Image, Path };
    Target target = Target::Image;
    Key key;               // Process
    std::wstring pattern;  // Image or Path: a glob
    bool heavy = true;     // false: protect (never demote)
};

Config default_config();

// What the classifier is told about one process. Indices refer to Inputs::procs.
struct View {
    Key key;
    int parent = -1;  // validated parent (snapshot.h)
    std::vector<int> children;
    std::wstring image;
    std::wstring path;  // full image path; may be empty
    bool openable = true;
    bool same_user = true;
    bool same_session = true;
    double cores_window = 0;  // average cores over the entry window (or its life, if shorter)
    double cores_recent = 0;  // average cores over the last interval
    double age_s = 0;         // how long it has been observed
};

struct Inputs {
    double now = 0;  // seconds, any origin, increasing
    std::vector<View> procs;
    DWORD foreground_pid = 0;  // 0: none
    bool locked = false;
    std::vector<DWORD> audio_pids;
    double system_busy = 0;  // 0..1 over the last interval
    std::function<const std::wstring&(int)> cmdline;  // optional; only command-line rules use it
};

struct Verdict {
    Class cls = Class::Neutral;
    Why why = Why::None;
    int tree = -1;  // index of the heavy tree's root
};

struct Event {
    enum class Kind { TreeStart, TreeEnd, Foreground, Audio, Lock };
    Kind kind = Kind::TreeStart;
    Key key;            // tree root or family anchor
    std::wstring image;
    Why why = Why::None;  // trees: Rule or Behavior
    std::string rule;     // a rule tree's rule
    std::string detail;   // why a tree ended; the audio anchors; "locked"
    double cores = 0;     // the tree's cores when it started
    int members = 0;      // processes in the tree, or in the family
};

struct TreeInfo {
    Key root;
    std::wstring image;
    Why why = Why::None;  // Rule or Behavior
    std::string rule;
    double cores = 0;  // over the entry window
    int members = 0;
    double age_s = 0;
};

class Classifier {
public:
    explicit Classifier(Config c) : cfg_(std::move(c)) {}
    // A reloaded config takes effect at the next tick; trees and grace periods carry over.
    void set_config(Config c) { cfg_ = std::move(c); }
    void set_tags(std::vector<Tag> t) { tags_ = std::move(t); }
    const std::vector<Tag>& tags() const { return tags_; }
    std::vector<Verdict> tick(const Inputs& in, std::vector<Event>& events);
    const std::vector<TreeInfo>& trees() const { return trees_; }
    int foreground_members() const { return fg_members_; }
    int audio_members() const { return audio_members_; }
    const Config& config() const { return cfg_; }

private:
    struct Tracked {
        std::wstring image;
        std::string rule;
        double since = 0;
        double calm_since = -1;  // behavior trees
    };
    Config cfg_;
    std::vector<Tag> tags_;
    std::unordered_map<Key, double, KeyHash> fg_until_, audio_until_;
    std::unordered_map<Key, Tracked, KeyHash> behavior_;
    std::unordered_map<Key, Tracked, KeyHash> rule_roots_;
    std::vector<TreeInfo> trees_;
    Key last_fg_{};
    std::vector<Key> last_audio_;
    bool last_locked_ = false;
    int fg_members_ = 0;
    int audio_members_ = 0;
};

void selftest_classify(Checks& c);

}  // namespace headroom
