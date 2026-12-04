// headroom · config.h — the config file (spec Appendix A; D44): a TOML subset, read when the daemon
// starts and again whenever the file changes.
//
// The file is the user's. headroom reads it and never rewrites it: the knob's position and the
// on/off state live in the journal, and rules added with `headroom tag --remember` go to a second
// file beside it, written by the daemon and read after it.
//
//   <state>\headroom.toml     the config (HEADROOM_CONFIG overrides the path, for tests)
//   <state>\remembered.toml   [[rule]] tables only, appended by `headroom tag --remember`
//
// A missing file means the defaults. A file that does not parse, or holds a value out of range,
// is refused as a whole with the line number: the daemon keeps the settings it had (the defaults
// at start) and says so. Unknown tables and keys are warnings, so a typo is seen and harmless.
// Any [[rule]] in the config replaces the built-in rules; remembered rules are added to those.
#pragma once
#include "classify.h"
#include "state.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace headroom {

struct Hotkey {
    UINT mods = 0;  // MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_WIN
    UINT vk = 0;    // 0: not bound
};

struct Settings {
    // [general]
    bool enabled = true;               // the governor on or off, when no earlier state says otherwise
    bool act = false;                  // also demote what the classifier calls heavy (D42); --act forces it on
    int tick_ms = 500;
    int snapshot_ms = 1000;            // D25
    int level = 2;                     // D39; the knob's start when no earlier state says otherwise
    int max_level = 4;
    bool reserve_last = false;         // reserve = "first" | "last" (D38)
    bool bucket_may_control = false;   // may a process in the bucket turn the knob or the governor (D45)
    // [hotkeys]
    std::string hotkey_up = "Ctrl+Alt+VolumeUp";
    std::string hotkey_down = "Ctrl+Alt+VolumeDown";
    std::string hotkey_toggle = "Ctrl+Alt+VolumeMute";
    std::string hotkey_blow = "none";  // the emergency blow: unbound until the user binds it (D53)
    // [ui]
    bool tray = true;
    bool flyout = true;
    int flyout_ms = 1500;
    // [protect]
    double foreground_grace_s = 3;
    double audio_grace_s = 5;
    std::vector<std::wstring> games;        // images never demoted
    std::vector<std::wstring> never_touch;  // image-name globs, the user's own session (D16)
    std::vector<std::wstring> protect_images;  // [[rule]] class = "protect" by image
    std::vector<std::wstring> protect_paths;   // [[rule]] class = "protect" by path
    // [bucket] (D23: per process, lowered only)
    Priorities bucket{BELOW_NORMAL_PRIORITY_CLASS, 1, 2};
    // [behavior]
    double enter_cores = 2.0;
    double enter_seconds = 3;
    double system_cpu_min = 0.70;
    double exit_cores = 0.5;
    double exit_seconds = 15;
    // [away]
    double away_idle_s = 180;
    // [blow]: the emergency blow (D52)
    std::vector<std::wstring> blow_keep;  // the user's exemption list: programs that survive it; may be empty
    bool blow_wsl = true;                 // WSL is shut down with it
    std::vector<std::wstring> blow_restart;  // opened again afterwards, as a double-click would; empty: nothing (D53)
    bool blow_button = true;              // the EMERGENCY BLOW button is shown in the tray's panel and menu
    bool blow_confirm = true;             // one confirmation before it fires
    // [[rule]] class = "heavy"
    std::vector<Rule> rules;
    // [ram] [vram] [disk]: read and checked now, used from stages 2 and 3
    std::string ram_margin = "max(4GiB, 12.5%)";
    std::string ram_commit_headroom = "10%";
    bool ram_allow_kill = false;
    int ram_gate_wait_s = 600;  // a `headroom run` waits this long at a shut gate, then starts anyway; 0: the gate holds nothing
    std::string vram_margin = "1.5GiB";
    std::string disk_warn_free = "15GiB";
    std::string disk_critical_free = "5GiB";
    std::vector<std::wstring> disk_volumes;  // empty: the system volume and any a bucket tree works on
};

Settings default_settings();
std::string default_config_text();  // the commented file `headroom config --init` writes
std::string settings_text(const Settings& s);  // the effective settings as config text, every key
std::wstring config_path();
std::wstring remembered_path();

// Applies config text over `s`. False with `err` ("line N: ...") on a syntax, type or range error;
// `s` is then unspecified. `rules_only` is for the remembered file: [[rule]] tables, added.
bool parse_settings(std::string_view text, Settings& s, std::vector<std::string>& warnings, std::string& err,
                    bool rules_only = false);

// The defaults, then the config file if there is one, then the remembered rules. False when the
// config file exists and is refused: `s` then holds the defaults and `err` says why.
bool load_settings(Settings& s, std::vector<std::string>& warnings, std::string& err);

// A change stamp for both files (size and last write time), 0 for a missing file: reload when it moves.
uint64_t config_stamp();

Config classifier_config(const Settings& s);

bool parse_hotkey(std::string_view text, Hotkey& out);  // "Ctrl+Alt+VolumeUp"; "" or "none" leaves it unbound
bool parse_size(std::string_view text, uint64_t total, uint64_t& out);  // "15GiB", "10%", "max(4GiB, 12.5%)"

// One [[rule]] table for the remembered file. `kind` is Image or Path.
std::string remembered_rule_text(Rule::Kind kind, const std::wstring& pattern, bool protect);

// `headroom tag --remember`: adds one rule to the remembered file, or takes every rule with that
// pattern out of it (returns how many went; -1 when the file cannot be rewritten).
bool remember_rule(Rule::Kind kind, const std::wstring& pattern, bool protect, std::string& err);
int forget_rule(const std::wstring& pattern);

// The config file's path; when there is no file yet, the commented default one is written first
// (what `headroom config --init` does), so "open the config" always has something to open.
std::wstring ensure_config_file();

int cmd_config(int argc, char** argv);
void selftest_config(Checks& c);

}  // namespace headroom
