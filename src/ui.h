// headroom · ui.h — the knob's hotkeys, the tray icon and the flyout (spec §14; D47).
//
// The UI is a thread of the daemon with its own message loop. It owns nothing of the bucket: the
// daemon tells it the state (update), and it tells the daemon what the user did (the hooks). The
// hooks run on the UI thread and take the daemon's lock themselves; update() only posts, so the
// two never wait on each other.
//
//   Hotkeys   three, system-wide: up, down, toggle. A burst of knob detents is drained from the
//             queue and handed over as one list of steps, so twenty turns are one change of the
//             fence and one journal write, with the right final level.
//   Tray      a disc in the state's color with the knob's level on it: green when something is
//             in the bucket, slate when it is empty, a gray ring when the governor is off, amber
//             with '!' when something needs a look (a refused config). Left click: the flyout.
//             Right click: on/off, the level, the trees, "treat as heavy", "never demote", the
//             log, the config, quit.
//   Flyout    a small topmost window that takes neither focus nor clicks, shown for about 1.5 s
//             on every knob turn and every change the user should see. A knob has no position,
//             so the flyout is the position. Not shown over a fullscreen game or a presentation.
//
// What the user opens from the menu (the log, the config) is started through the desktop shell,
// not as a child of the daemon, so it never carries the daemon's elevated token (invariant 5).
#pragma once
#include "util.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace headroom {

struct UiState {
    bool enabled = true;
    bool acting = false;  // also demoting what headroom did not start (D42)
    bool away = false, locked = false;
    int level = 2, max_level = 4;
    int trees = 0, paused = 0, demoted = 0;
    std::string alert;  // a refused config, later a ladder alarm; empty: none
    // The emergency blow, for the panel that opens from the tray icon (D53): its button is drawn
    // when the setting shows it, with what a blow would end at this moment.
    struct Blow {
        bool button = false;
        int would_end = 0;
        bool counted = true;  // false while the panel is shown and what a blow would end is still being counted
        bool fires_here = false;  // [blow] confirm = false: EMERGENCY BLOW itself fires, held a second (D61)
        double hold = 0;          // the hold's progress on the button that fires, 0 to 1: a darker fill; 1 says LET GO TO BLOW
        uint64_t bytes = 0;
    } blow;
    struct Item {
        DWORD pid = 0;
        std::string text;
    };
    std::vector<Item> launched;  // trees `headroom run` started
    std::vector<Item> heavy;     // roots of rule and behavior trees: "never demote" offers these
    std::vector<Item> busy;      // the busiest processes outside the bucket: "treat as heavy" offers these
};

struct UiHooks {
    std::function<void(const std::vector<int>& steps, int toggles, const char* how)> turn;
    std::function<void(int level)> set_level;
    std::function<void()> toggle;
    std::function<void(DWORD pid, bool heavy, bool remember)> tag;
    std::function<void()> quit;
    // The emergency blow (D53, D61). `blow` is called only once the user has pressed and held the
    // panel's BLOW NOW for a second (with confirm = false, EMERGENCY BLOW); the hotkey only opens
    // the question. `blow_look` says what a blow would end at this moment, for the panel's caption.
    std::function<void(const char* how)> blow;
    std::function<UiState::Blow()> blow_look;
    std::function<std::wstring()> config_file;  // its path; written with the defaults first if missing
    std::function<void(const char* event, const std::string& detail)> log;
};

struct UiConfig {
    bool tray = true, flyout = true;
    int flyout_ms = 1500;
    std::string up, down, toggle;  // hotkeys as the config writes them
    std::string blow = "none";     // the blow's hotkey: it opens the panel at its question; it never fires
    bool blow_button = true;       // the panel and the menu show EMERGENCY BLOW
    bool blow_confirm = true;      // one confirmation before it fires
    // Tests only, set by `headroom ui --demo --quiet` and never by the daemon: the panel is shown
    // without taking the focus, and posted clicks and blow hotkeys count, since the demo's hooks only
    // print. Everywhere else the blow takes the user's own hand only (the review of the blow's wiring, 1).
    bool quiet_panel = false;
    std::wstring log_path;
};

// The knob turned: each step applied in order and clamped, as a knob at its end stop behaves.
int turned(int level, int max_level, const std::vector<int>& steps);

// One line for the flyout, the tray's tooltip and the menu's first row.
std::string ui_status_line(const UiState& s);

class Ui {
public:
    Ui();
    ~Ui();
    Ui(const Ui&) = delete;
    Ui& operator=(const Ui&) = delete;

    bool start(const UiConfig& c, UiHooks hooks);  // false when the window could not be made
    void configure(const UiConfig& c);             // a reloaded config: hotkeys registered again
    void update(const UiState& s, bool announce);  // from any thread; announce shows the flyout
    // From any thread: shows the panel at its question (BLOW NOW and Cancel), for `headroom blow
    // --fire --yes`, which never fires by itself: a human presses and holds (D61).
    void show_blow_panel();
    void stop();                                   // never call it holding a lock a hook takes
    std::string hotkeys() const;                   // "up Ctrl+Alt+VolumeUp: ok; ..." for status and the log
    bool tray_shown() const;                       // the taskbar took the icon

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

// Opens a program as the user, through the desktop shell (Explorer starts it, with the user's
// ordinary token), never with the daemon's own (invariant 5). `hidden`: no window. Any thread;
// it takes care of COM itself. False when the shell could not be reached or refused.
bool shell_open(const std::wstring& program, const std::wstring& args, bool hidden);

// headroom ui --check-hotkeys | --preview FILE.png | --demo SECONDS [--quiet] [--no-confirm]
int cmd_ui(int argc, char** argv);
void selftest_ui(Checks& c);

}  // namespace headroom
