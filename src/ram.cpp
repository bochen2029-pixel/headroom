// headroom · ram.cpp — see ram.h.
#include "ram.h"

#include <psapi.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace headroom {

namespace {

bool due(double last, double now, double every) { return now - last >= every; }

const char* level_reason(int level, bool up, bool commit_low) {
    if (!up) return "memory stayed clear of the level's threshold: the level falls (9)";
    switch (level) {
        case 1: return "available memory is below the margin: new heavy work waits (9, level 1)";
        case 2: return "available memory is below three quarters of the margin (9, level 2)";
        case 3: return commit_low ? "commit is nearly exhausted (9, level 3)" : "available memory stayed below half the margin (9, level 3)";
        default: return "commit is critical with every bucket tree paused (9, level 4)";
    }
}

uint64_t created_of(HANDLE h) {
    FILETIME c{}, e{}, k{}, u{};
    return GetProcessTimes(h, &c, &e, &k, &u) ? ft64(c) : 0;
}

uint64_t working_set_of(HANDLE h) {
    PROCESS_MEMORY_COUNTERS m{};
    m.cb = sizeof(m);
    return GetProcessMemoryInfo(h, &m, sizeof(m)) ? static_cast<uint64_t>(m.WorkingSetSize) : 0;
}

}  // namespace

// ---- (a) the sensor

MemoryNow read_memory() {
    MemoryNow m;
    PERFORMANCE_INFORMATION p{};
    p.cb = sizeof(p);
    if (!GetPerformanceInfo(&p, sizeof(p))) return m;
    const uint64_t page = static_cast<uint64_t>(p.PageSize);
    m.total = static_cast<uint64_t>(p.PhysicalTotal) * page;
    m.available = static_cast<uint64_t>(p.PhysicalAvailable) * page;
    m.commit_used = static_cast<uint64_t>(p.CommitTotal) * page;
    m.commit_limit = static_cast<uint64_t>(p.CommitLimit) * page;
    m.ok = m.total != 0 && m.commit_limit != 0;
    return m;
}

bool read_available(MemoryNow& m) {
    MEMORYSTATUSEX s{};
    s.dwLength = sizeof(s);
    if (!GlobalMemoryStatusEx(&s) || s.ullTotalPhys == 0) return false;
    m.total = s.ullTotalPhys;
    m.available = s.ullAvailPhys;
    return true;
}

void shift_available(MemoryNow& m, uint64_t shift) { m.available = m.available > shift ? m.available - shift : 0; }

bool parse_byte_count(const std::wstring& text, uint64_t& out) {
    if (text.empty() || text.size() > 19) return false;  // nineteen digits always fit in 64 bits
    uint64_t v = 0;
    for (const wchar_t ch : text) {
        if (ch < L'0' || ch > L'9') return false;
        v = v * 10 + static_cast<uint64_t>(ch - L'0');
    }
    out = v;
    return true;
}

bool read_small_file(const std::wstring& path, std::string& out) {
    out.clear();
    const HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    char buf[4096];
    DWORD got = 0;
    bool ok = true;
    while (ok && ReadFile(h, buf, sizeof(buf), &got, nullptr) && got != 0) {
        out.append(buf, got);
        ok = out.size() <= 65536;
    }
    CloseHandle(h);
    return ok;
}

bool read_scripted_memory(const std::wstring& file, MemoryNow& m) {
    std::string text;
    if (!read_small_file(file, text)) return false;
    uint64_t v[4] = {0, 0, 0, 0};
    int n = 0;
    for (size_t i = 0; i < text.size() && n < 4;) {
        if (text[i] < '0' || text[i] > '9') {
            if (text[i] != ' ' && text[i] != '\t' && text[i] != '\r' && text[i] != '\n') return false;  // not a number: not a script
            ++i;
            continue;
        }
        uint64_t x = 0;
        for (; i < text.size() && text[i] >= '0' && text[i] <= '9'; ++i) x = x * 10 + static_cast<uint64_t>(text[i] - '0');
        v[n++] = x;
    }
    if (n < 3) return false;
    m.available = v[0];
    m.commit_used = v[1];
    m.commit_limit = v[2];
    if (n >= 4) m.total = v[3];
    m.ok = m.total != 0 && m.commit_limit != 0;
    return true;
}

// ---- (b) the ladder

RamSettings ram_settings(const Settings& s, const MemoryNow& m, std::string* note) {
    RamSettings r;
    r.allow_kill = s.ram_allow_kill;
    const Settings def;
    uint64_t v = 0;
    if (parse_size(s.ram_margin, m.total, v) || parse_size(def.ram_margin, m.total, v)) r.margin = v;
    if (parse_size(s.ram_commit_headroom, m.commit_limit, v) || parse_size(def.ram_commit_headroom, m.commit_limit, v))
        r.commit_headroom = v;
    if (m.total != 0 && r.margin > m.total / 2) {
        r.margin = m.total / 2;
        if (note != nullptr) *note = "the RAM margin is above half of physical memory; half is used, or the gate would never open";
    }
    if (m.commit_limit != 0 && r.commit_headroom > m.commit_limit / 2) {
        r.commit_headroom = m.commit_limit / 2;
        if (note != nullptr && note->empty()) *note = "the commit headroom is above half of the commit limit; half is used";
    }
    return r;
}

const char* ram_level_name(RamLevel l) {
    switch (l) {
        case RamLevel::Ok: return "ok";
        case RamLevel::Gate: return "gate";
        case RamLevel::Squeeze: return "squeeze";
        case RamLevel::Pause: return "pause";
        case RamLevel::Kill: return "kill";
    }
    return "ok";
}

// D59, as reviewed (the review of D59, 2 and 3). Below `line`, and either nearly gone (under
// floor_at of the margin), or the three newest readings all below the line, each lower than the one
// before, falling by at least fast_fall of the margin per second over their own span, whatever the
// tick. A dip that turns back after two readings below the line does not count.
bool RamLadder::falling_fast(double line) const {
    const size_t n = recent_.size();
    if (n == 0) return false;
    const Reading& now = recent_[n - 1];
    if (now.available >= line) return false;
    const double m = static_cast<double>(s_.margin);
    const double floor = m * s_.floor_at;
    if (now.available < floor) return true;
    if (n < 2) return false;
    // D59's own wording (the review of the D59 fixes, C1): two strictly falling readings below the line whose
    // rate would reach the floor within two of their intervals.
    const Reading& before = recent_[n - 2];
    if (before.available < line && now.available < before.available && now.t > before.t) {
        const double interval = now.t - before.t;
        const double rate = (before.available - now.available) / interval;
        if ((now.available - floor) / rate <= 2 * interval) return true;
    }
    // At least three readings spanning at least min_span_s, all below the line, each lower than the
    // one before, falling by at least fast_fall of the margin per second over their span (C4).
    size_t j = n - 1;
    while (j > 0 && (n - j < 3 || now.t - recent_[j].t < s_.min_span_s)) --j;
    if (n - j < 3 || now.t - recent_[j].t < s_.min_span_s) return false;
    for (size_t i = j; i < n; ++i)
        if (recent_[i].available >= line || (i > j && recent_[i].available >= recent_[i - 1].available)) return false;
    return (recent_[j].available - now.available) / (now.t - recent_[j].t) >= s_.fast_fall * m;
}

RamActions RamLadder::tick(const RamInputs& in) {
    RamActions a;
    const double m = static_cast<double>(s_.margin);
    const double avail = static_cast<double>(in.available);
    const bool have_commit = in.commit_limit != 0;
    const double head = static_cast<double>(s_.commit_headroom);
    const double cfree = in.commit_limit > in.commit_used ? static_cast<double>(in.commit_limit - in.commit_used) : 0.0;
    const double x = s_.exit_factor;

    const bool commit_low = have_commit && cfree < head;
    const bool commit_critical = have_commit && cfree < head * s_.kill_at;
    const bool commit_clear = !have_commit || cfree >= head * x;
    const bool below_pause = avail < m * s_.pause_at;
    if (!below_pause)
        below_since_ = -1;
    else if (below_since_ < 0)
        below_since_ = in.now;
    // D59: the readings of the last few seconds, for the fall rule.
    recent_.push_back(Reading{in.now, avail});
    while (recent_.size() > 8) recent_.pop_front();  // the rule looks at the newest three
    const bool fast = below_pause && falling_fast(m * s_.pause_at);
    const bool pause_due = below_pause && (in.now - below_since_ >= s_.pause_after_s || fast);
    const bool all_paused = in.running_trees == 0 && in.paused_trees > 0;

    // A pause counts once it is seen to have happened: the number of paused trees rose. Asking for
    // one proves nothing, since the daemon may have had no tree it was allowed to pause. One seen
    // soon after a resume means the tree that came back did not fit, and the next resume waits
    // longer: once per resume, however many trees are paused after it (invariant 9).
    if (prev_paused_ >= 0 && in.paused_trees > prev_paused_) {
        if (in.now - last_resume_ >= s_.repause_window_s) {
            backoff_ = 1.0;
        } else if (backoff_for_ != last_resume_) {
            backoff_ = std::min(backoff_ * s_.resume_backoff, s_.resume_backoff_max);
            backoff_for_ = last_resume_;
        }
        last_pause_ = in.now;
    }
    prev_paused_ = in.paused_trees;

    // What the readings ask for, entry thresholds only.
    int want = 0;
    if (avail < m) want = 1;
    if (avail < m * s_.squeeze_at) want = 2;
    if (pause_due || commit_low) want = 3;
    if (commit_critical && all_paused) want = 4;

    // What the level in force still holds: each level is left only once its entry threshold is
    // cleared by the exit factor (invariant 9).
    const int cur = static_cast<int>(level_);
    int hold = 0;
    if (cur >= 1 && avail < m * x) hold = 1;
    if (cur >= 2 && avail < m * s_.squeeze_at * x) hold = 2;
    if (cur >= 3 && (avail < m * s_.pause_at * x || !commit_clear)) hold = 3;
    if (cur >= 4 && all_paused && have_commit && cfree < head * s_.kill_at * x) hold = 4;

    const int target = std::max(want, hold);
    if (target >= cur) {  // up at once; staying resets the way down
        level_ = static_cast<RamLevel>(target);
        calm_since_ = -1;
    } else {  // down only after the exit condition has held for a while
        if (calm_since_ < 0) calm_since_ = in.now;
        if (in.now - calm_since_ >= s_.exit_after_s) {
            level_ = static_cast<RamLevel>(target);
            calm_since_ = -1;
        }
    }
    const int lv = static_cast<int>(level_);
    a.level = level_;
    a.changed = lv != cur;
    // The gate also stays shut while a tree is paused: a level falls at 1.1 margins and a paused
    // tree resumes at 1.25, and new work let in between the two would take the memory the paused
    // trees are waiting for, and could keep them paused for good.
    a.gate = lv >= 1 || in.paused_trees > 0;
    if (a.changed)
        a.why_level = lv == 3 && lv > cur && !commit_low && fast && in.now - below_since_ < s_.pause_after_s
                          ? "available memory is below half the margin and falling fast, or nearly gone (9, level 3; D59)"
                          : level_reason(lv, lv > cur, commit_low);

    // Is the pressure there now, or is the level only held by its exit condition?
    const bool pressing = below_pause || commit_low;

    if (lv >= 2 && due(last_squeeze_, in.now, s_.squeeze_every_s)) {
        a.squeeze = true;
        last_squeeze_ = in.now;
        a.why_squeeze = "memory is short: the bucket's memory priority drops and its idle processes are trimmed (9, level 2)";
    }
    if (lv >= 3 && pressing && in.running_trees > 0 && due(last_ask_, in.now, s_.pause_after_s)) {
        a.pause_newest = true;
        last_ask_ = in.now;  // asked; whether a tree was paused shows in the next reading's count
        a.why_pause = commit_low ? "commit is nearly exhausted: the newest bucket tree is paused (9, level 3)"
                      : fast && in.now - below_since_ < s_.pause_after_s
                          ? "available memory is below half the margin and falling fast, or nearly gone: the newest bucket tree is paused at once "
                            "(9, level 3; D59)"
                          : "available memory stayed below half the margin: the newest bucket tree is paused (9, level 3)";
    }
    const bool killing = lv == 4 && s_.allow_kill;
    if (killing && due(last_kill_, in.now, s_.pause_after_s)) {
        a.kill_largest = true;
        last_kill_ = in.now;
        a.why_kill = "commit is critical with every bucket tree paused, and kill is allowed: the largest tree ends (9, level 4)";
    }
    // Nothing left in the bucket to take from: it is empty or fully paused, and memory is still
    // short. What holds it is on the user's side, and a warning is all that is left (§4.5, §9). A
    // pause gets as long to help as it took to decide on it: the memory a paused and trimmed tree
    // gives back arrives over the next seconds, and until then "still short" proves nothing.
    if (lv >= 3 && pressing && in.running_trees == 0 && !killing && due(last_pause_, in.now, s_.pause_after_s) &&
        due(last_warn_, in.now, s_.warn_every_s)) {
        a.warn = true;
        last_warn_ = in.now;
        a.why_warn = lv == 4                 ? "commit is critical with every bucket tree paused, and kill is off: only a warning is left (9, level 4)"
                     : in.paused_trees == 0 ? "memory is short and the bucket holds nothing to take it from (9)"
                     // A suspended process keeps its commit: pausing stops the bucket growing, and frees nothing.
                     : commit_low && !below_pause ? "commit is still short with every bucket tree paused: a paused tree keeps its commit, "
                                                    "so only ending a tree, or closing something else, frees it (9)"
                                                  : "memory is still short with every bucket tree paused: what holds it is outside the bucket (9)";
    }

    // Resuming is its own, wider band: well above the margin, for a while, one tree at a time.
    const bool roomy = avail >= m * s_.resume_at && commit_clear;
    if (!roomy)
        roomy_since_ = -1;
    else if (roomy_since_ < 0)
        roomy_since_ = in.now;
    if (in.paused_trees > 0 && roomy &&
        in.now - std::max({roomy_since_, last_resume_, last_pause_}) >= s_.resume_after_s * backoff_) {
        a.resume_oldest = true;
        last_resume_ = in.now;
        a.why_resume = "available memory stayed above 1.25 margins: the oldest paused tree resumes (9)";
    }
    return a;
}

// ---- (c) what a tree holds

TreeMemory tree_memory(const Table& t, const std::unordered_set<DWORD>& members) {
    TreeMemory out;
    for (const Proc& p : t.procs) {
        if (members.count(p.key.pid) == 0) continue;
        out.commit += p.commit;
        out.working_set += p.working_set;
        ++out.processes;
    }
    return out;
}

// ---- (d) trimming

Trimmed trim_working_set(const Key& k) {
    Trimmed r;
    if (k.pid == 0 || k.pid == GetCurrentProcessId()) return r;
    const HANDLE h = OpenProcess(PROCESS_SET_QUOTA | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, k.pid);
    if (h == nullptr) return r;
    if (k.created != 0 && created_of(h) == k.created) {
        r.before = working_set_of(h);
        // (SIZE_T)-1 for both: "remove as many pages as possible from the working set".
        r.ok = SetProcessWorkingSetSize(h, static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1)) != FALSE;
        r.after = working_set_of(h);
    }
    CloseHandle(h);
    return r;
}

// ---- selftest: the ladder on synthetic sequences; the sensor on this machine; the trim on a
// child of its own.

namespace {

constexpr double kG = 1024.0 * 1024.0 * 1024.0;
uint64_t gib(double v) { return static_cast<uint64_t>(v * kG); }

RamSettings test_settings() {
    RamSettings s;
    s.margin = gib(8);
    s.commit_headroom = gib(10);
    return s;
}

// One tick: available and free commit in GiB, against a commit limit of 100 GiB.
RamActions step(RamLadder& l, double now, double avail, double commit_free, int running, int paused) {
    RamInputs in;
    in.now = now;
    in.available = gib(avail);
    in.commit_limit = gib(100);
    in.commit_used = gib(100 - commit_free);
    in.running_trees = running;
    in.paused_trees = paused;
    return l.tick(in);
}

}  // namespace

void selftest_ram(Checks& c) {
    // The sensor.
    const MemoryNow now = read_memory();
    check(c, now.ok && now.available <= now.total && now.commit_used <= now.commit_limit && now.commit_free() <= now.commit_limit,
          "ram: the sensor reads physical memory and commit, and they are consistent");

    // The scripted reading, for quiet tests: three numbers, or four; anything else is not a script.
    {
        wchar_t tmp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp);
        const std::wstring file = std::wstring(tmp) + L"headroom-selftest-memory-" + std::to_wstring(GetCurrentProcessId()) + L".txt";
        const auto put = [&](const char* text) {
            const HANDLE h = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE) return false;
            DWORD wrote = 0;
            const bool ok = WriteFile(h, text, static_cast<DWORD>(std::strlen(text)), &wrote, nullptr) != FALSE;
            CloseHandle(h);
            return ok;
        };
        MemoryNow s;
        s.total = 64;
        const bool three = put("1000 2000 3000\r\n") && read_scripted_memory(file, s) && s.available == 1000 && s.commit_used == 2000 &&
                           s.commit_limit == 3000 && s.total == 64 && s.ok;
        const bool four = put(" 5\t6 7\n8 ") && read_scripted_memory(file, s) && s.available == 5 && s.commit_limit == 7 && s.total == 8;
        const bool short_refused = put("5 6") && !read_scripted_memory(file, s) && s.available == 5;
        const bool text_refused = put("5 6 seven") && !read_scripted_memory(file, s);
        DeleteFileW(file.c_str());
        check(c, three && four && short_refused && text_refused && !read_scripted_memory(file, s),
              "ram: a scripted reading is three numbers, or four with the total; fewer, other text or no file leaves the reading alone");
    }

    // The cheap reading of every tick agrees with the full one on the machine's memory.
    {
        MemoryNow full = read_memory(), cheap;
        cheap.commit_used = 7;
        cheap.commit_limit = 9;
        const bool read = read_available(cheap);
        const double apart = std::fabs(static_cast<double>(cheap.available) - static_cast<double>(full.available));
        check(c, read && full.ok && cheap.total == full.total && apart < static_cast<double>(gib(2)) && cheap.commit_used == 7 &&
                     cheap.commit_limit == 9,
              "ram: the per-tick reading gives the same total and about the same available as the full one, and leaves commit alone");
    }

    // The shift, for the test under real pressure: only what is available moves, never below zero;
    // and the variable that carries it holds digits only.
    {
        MemoryNow m;
        m.total = gib(64);
        m.available = gib(41);
        m.commit_used = gib(31);
        m.commit_limit = gib(96);
        shift_available(m, gib(32));
        const bool shifted = m.available == gib(9) && m.total == gib(64) && m.commit_used == gib(31) && m.commit_limit == gib(96);
        shift_available(m, gib(32));
        uint64_t n = 7;
        check(c, shifted && m.available == 0 && parse_byte_count(L"34359738368", n) && n == gib(32) && !parse_byte_count(L"32GiB", n) &&
                     !parse_byte_count(L"", n) && !parse_byte_count(L"-1", n) && !parse_byte_count(L"12345678901234567890", n) &&
                     n == gib(32),
              "ram: a test's shift takes bytes off the available reading only, never below zero; its variable holds digits only");
    }

    // Settings from the config text, against a 64 GiB machine with a 96 GiB commit limit.
    MemoryNow box;
    box.total = gib(64);
    box.commit_limit = gib(96);
    Settings cfg;
    std::string note;
    const RamSettings from_cfg = ram_settings(cfg, box, &note);
    cfg.ram_margin = "90%";
    std::string cut;
    const RamSettings clamped = ram_settings(cfg, box, &cut);
    check(c, from_cfg.margin == gib(8) && from_cfg.commit_headroom == gib(9.6) && !from_cfg.allow_kill && note.empty() &&
                 clamped.margin == gib(32) && !cut.empty(),
          "ram: the margin is the larger of 4 GiB and 12.5% of RAM, the headroom 10% of the live limit; a margin above half of RAM is cut");

    // Levels 0 to 2: the gate closes at once below the margin; the squeeze is due at most every 10 s.
    {
        RamLadder l(test_settings());
        const RamActions a0 = step(l, 0, 20, 70, 2, 0);
        const RamActions a1 = step(l, 1, 7.9, 70, 2, 0);
        const RamActions a2 = step(l, 2, 5.9, 70, 2, 0);
        const RamActions a3 = step(l, 3, 5.9, 70, 2, 0);
        const RamActions a4 = step(l, 12.5, 5.9, 70, 2, 0);
        check(c, a0.level == RamLevel::Ok && !a0.gate && a1.level == RamLevel::Gate && a1.gate && a1.changed && !a1.squeeze &&
                     a2.level == RamLevel::Squeeze && a2.squeeze && !a3.squeeze && a4.squeeze && !a4.pause_newest,
              "ram: below the margin the gate closes at once; below three quarters the bucket is squeezed, at most every 10 s");
    }

    // Level 3 and back: pause after 3 s below half the margin, one more every 3 s; resume one at a
    // time after 10 s above 1.25 margins.
    {
        RamLadder l(test_settings());
        const RamActions b0 = step(l, 0, 3.9, 70, 2, 0);
        const RamActions b2 = step(l, 2, 3.9, 70, 2, 0);
        const RamActions b3 = step(l, 3, 3.9, 70, 2, 0);
        const RamActions b4 = step(l, 4, 3.9, 70, 1, 1);
        const RamActions b6 = step(l, 6, 3.9, 70, 1, 1);
        const RamActions b7 = step(l, 7, 3.9, 70, 0, 2);
        const RamActions b9 = step(l, 9, 3.9, 70, 0, 2);
        const RamActions b10 = step(l, 10, 3.9, 70, 0, 2);  // the second pause was seen at 7
        check(c, b0.level == RamLevel::Squeeze && !b0.pause_newest && !b2.pause_newest && b3.level == RamLevel::Pause &&
                     b3.pause_newest && !b4.pause_newest && !b4.warn && b6.pause_newest && !b7.pause_newest && !b7.warn &&
                     !b9.warn && b10.warn && !b10.pause_newest && !b10.kill_largest,
              "ram: below half the margin for 3 s the newest tree is paused, then one more every 3 s; still short 3 s after the last "
              "pause, it warns");
        const RamActions r11 = step(l, 11, 10.5, 70, 0, 2);
        const RamActions r15 = step(l, 15.9, 10.5, 70, 0, 2);
        const RamActions r16 = step(l, 16, 10.5, 70, 0, 2);
        const RamActions r20 = step(l, 20.9, 10.5, 70, 0, 2);
        const RamActions r21 = step(l, 21, 10.5, 70, 0, 2);
        const RamActions r30 = step(l, 30.9, 10.5, 70, 1, 1);
        const RamActions r31 = step(l, 31, 10.5, 70, 1, 1);
        const RamActions r43 = step(l, 43, 10.5, 70, 2, 0);
        check(c, r11.level == RamLevel::Pause && !r11.resume_oldest && r15.level == RamLevel::Pause && r16.level == RamLevel::Ok &&
                     r16.changed && !r20.resume_oldest && r21.resume_oldest && !r30.resume_oldest && r31.resume_oldest &&
                     !r43.resume_oldest,
              "ram: the level falls after 5 s clear of it; a paused tree resumes after 10 s above 1.25 margins, one at a time");
        check(c, r16.gate && r21.gate && r31.gate && !r43.gate,
              "ram: the gate stays shut while a tree is paused, though the level has fallen, and opens once none is");
    }

    // From the review of stage 2 (finding 9). Commit short with everything paused: the warning says
    // that a paused tree keeps its commit, not that the memory is held outside the bucket. And the
    // back-off is raised once per resume, however many trees are paused after it, and only by a
    // pause that was seen to happen.
    {
        RamLadder l(test_settings());
        step(l, 0, 20, 9, 1, 0);
        step(l, 1, 20, 9, 0, 1);
        const RamActions held = step(l, 4, 20, 9, 0, 1);
        check(c, held.warn && std::strstr(held.why_warn, "keeps its commit") != nullptr && held.gate && !held.resume_oldest,
              "ram: commit still short with every tree paused: the warning says a paused tree keeps its commit, and nothing resumes");
        RamLadder b(test_settings());
        step(b, 0, 3.9, 70, 1, 0);
        step(b, 3, 3.9, 70, 1, 0);    // asks for a pause
        step(b, 4, 3.9, 70, 1, 0);    // none happened: the count did not rise
        const double untouched = b.backoff();
        step(b, 6, 3.9, 70, 1, 0);    // asks again
        step(b, 7, 10.5, 70, 0, 1);   // this one happened
        step(b, 17, 10.5, 70, 0, 1);  // resumed at 17
        step(b, 18, 3.9, 70, 2, 0);   // short again; another tree has started meanwhile
        step(b, 21, 3.9, 70, 2, 0);   // asks
        step(b, 22, 3.9, 70, 1, 1);   // happened, 5 s after the resume: the back-off doubles
        const double once = b.backoff();
        step(b, 24, 3.9, 70, 1, 1);   // asks
        step(b, 25, 3.9, 70, 0, 2);   // happened, after the same resume: it does not double again
        check(c, untouched == 1.0 && once == 2.0 && b.backoff() == 2.0,
              "ram: the back-off is raised once per resume, and only by a pause that was seen to happen");
    }

    // D59: a fall, not a dip. Readings every 0.5 s against a margin of 8 GiB (the pause line at 4).
    {
        const auto run = [](const std::vector<double>& gib_seen, double tick_s, int& first_pause, int& pauses) {
            RamLadder l(test_settings());
            first_pause = -1;
            pauses = 0;
            for (size_t i = 0; i < gib_seen.size(); ++i) {
                const RamActions a = step(l, static_cast<double>(i) * tick_s, gib_seen[i], 70, 2, 0);
                if (a.pause_newest) {
                    ++pauses;
                    if (first_pause < 0) first_pause = static_cast<int>(i);
                }
            }
        };
        int at = 0, n = 0;
        // F42's eater: 0.25 GiB a tick (0.5 GiB/s); index 8 is on the line (4.0, not below it), 9 is
        // the first reading below. The hold alone paused 3 s after that (index 15); the fall rule at
        // the third reading below the line (index 11).
        std::vector<double> fall;
        for (int i = 0; i < 16; ++i) fall.push_back(6.0 - 0.25 * i);
        run(fall, 0.5, at, n);
        const int fast_at = at;
        // Dips that turn back: two readings below the line, the second not lower, then back above;
        // and the review's (the review of D59, 2): 4.3, 3.9, 3.7, 4.2, two falling readings below the line.
        run({6.0, 5.5, 5.0, 4.5, 3.9, 3.95, 4.3, 4.6, 4.6, 4.6, 4.6, 4.6, 4.6, 4.6, 4.6}, 0.5, at, n);
        const int dip_flat = n;
        run({6.0, 5.0, 4.3, 3.9, 3.7, 4.2, 4.2, 4.2, 4.2, 4.2, 4.2, 4.2, 4.2, 4.2}, 0.5, at, n);
        const bool dip_no = dip_flat == 0 && n == 0;
        // Readings a second apart (tick_ms 1000; the review of D59, 3): the rule still sees the fall, by the
        // readings' own times: 3.0 then 2.0 below the line, at 1 GiB/s, would reach the floor (0.5)
        // within two intervals: due at the second (index 4; the review of the D59 fixes, C1).
        run({6.0, 5.0, 4.0, 3.0, 2.0, 1.0, 1.0, 1.0, 1.0}, 1.0, at, n);
        const int slow_tick_at = at;
        // A wiggle at a 200 ms tick: three falling readings below the line over 0.4 s, then back. The
        // three-reading rule needs 0.5 s of them, so it does not pause (C4); the rule before this
        // fix paused at the third.
        run({4.5, 4.1, 3.95, 3.88, 3.80, 3.97, 4.1, 4.1, 4.1, 4.1}, 0.2, at, n);
        const int wiggle_n = n;
        // An eater that reaches the floor within a tick leaves flat readings: nearly gone (under a
        // sixteenth of the margin) below the line is due at once (the review of D59, 3).
        run({6.0, 5.0, 0.3, 0.3, 0.3, 0.3, 0.3, 0.3, 0.3, 0.3}, 0.5, at, n);
        const int floor_first = at;
        // A dip that sits: down fast, then flat below the line: the hold decides, 3 s after it.
        run({6.0, 5.0, 4.0, 3.9, 3.9, 3.9, 3.9, 3.9, 3.9, 3.9, 3.9, 3.9, 3.9}, 0.5, at, n);
        const int sit_at = at;
        // A creep below the line: 0.05 GiB a tick (0.1 GiB/s), under the fall rate: the hold decides.
        std::vector<double> creep;
        for (int i = 0; i < 12; ++i) creep.push_back(3.98 - 0.05 * i);
        run(creep, 0.5, at, n);
        const int creep_at = at;
        // Noise hopping across the line every tick never gives two falling readings below it.
        std::vector<double> hop;
        for (int i = 0; i < 12; ++i) hop.push_back(i % 2 == 0 ? 3.7 : 4.2);
        run(hop, 0.5, at, n);
        const int hop_n = n;
        check(c, fast_at == 11, "ram: a fall of 0.5 GiB/s through half the margin pauses at the third reading below it, not 3 s later (D59)");
        check(c, dip_no && sit_at == 9 && creep_at == 6 && hop_n == 0,
              "ram: a dip that turns back does not pause (4.3, 3.9, 3.7, 4.2 included); one that sits below the line, or creeps, waits "
              "for the 3 s hold; noise never");
        check(c, slow_tick_at == 4 && floor_first == 2,
              "ram: with readings a second apart the fall rule still fires, by their own times; nearly gone below the line pauses at once");
        // C1 as worded: 2 GiB/s at a 5 GiB margin (the pause line at 2.5, the floor at 0.3125) pauses
        // at the second reading below the line.
        RamSettings five = test_settings();
        five.margin = gib(5);
        RamLadder l5(five);
        int fast5 = -1;
        const double seen5[] = {5.0, 4.0, 3.0, 2.0, 1.0, 0.0};
        for (int i = 0; i < 6 && fast5 < 0; ++i)
            if (step(l5, i * 0.5, seen5[i], 70, 2, 0).pause_newest) fast5 = i;
        check(c, fast5 == 4 && wiggle_n == 0,
              "ram: two falling readings that would reach the floor within two ticks pause at once (2 GiB/s at a 5 GiB margin, the second "
              "reading below the line); a wiggle over 0.4 s at a 200 ms tick does not (the review of the D59 fixes, C1 and C4)");
        RamLadder l(test_settings());
        RamActions at11;
        for (size_t i = 0; i <= 11; ++i) at11 = step(l, static_cast<double>(i) * 0.5, fall[i], 70, 2, 0);
        check(c, at11.pause_newest && at11.changed && l.level() == RamLevel::Pause && std::strstr(at11.why_pause, "falling fast") != nullptr &&
                     std::strstr(at11.why_level, "falling fast") != nullptr,
              "ram: a pause for a fast fall, and the level it enters, say so in their reasons");
    }

    // No flapping (invariant 9): readings that hop across a threshold every second.
    {
        RamLadder l(test_settings());
        int changes = 0;
        bool always_gate = true;
        for (int t = 0; t < 30; ++t) {
            const RamActions a = step(l, t, t % 2 == 0 ? 7.9 : 8.1, 70, 2, 0);
            if (a.changed) ++changes;
            if (a.level != RamLevel::Gate) always_gate = false;
        }
        step(l, 30, 8.9, 70, 2, 0);
        const RamActions held = step(l, 34.9, 8.9, 70, 2, 0);  // above 1.1 margins since t = 30: not yet 5 s
        RamLadder l2(test_settings());
        int pauses = 0, top = 0;
        for (int t = 0; t < 30; ++t) {
            const RamActions a = step(l2, t, t % 2 == 0 ? 3.9 : 4.1, 70, 2, 0);
            if (a.pause_newest) ++pauses;
            top = std::max(top, static_cast<int>(a.level));
        }
        check(c, changes == 1 && always_gate && held.level == RamLevel::Gate && pauses == 0 && top == static_cast<int>(RamLevel::Squeeze),
              "ram: readings hopping across the margin or the pause line every second move the level once and pause nothing");
        RamLadder l3(test_settings());
        step(l3, 0, 7.9, 70, 2, 0);
        const RamActions e4 = step(l3, 1, 8.9, 70, 2, 0);
        const RamActions e5 = step(l3, 5.9, 8.9, 70, 2, 0);
        const RamActions e6 = step(l3, 6, 8.9, 70, 2, 0);
        const RamActions e7 = step(l3, 7, 8.5, 70, 2, 0);
        check(c, e4.level == RamLevel::Gate && e5.level == RamLevel::Gate && e6.level == RamLevel::Ok && e7.level == RamLevel::Ok,
              "ram: the gate opens only after 5 s above 1.1 margins, and stays open between 1.0 and 1.1");
    }

    // Commit: short commit pauses at once, whatever is available, and holds until clear.
    {
        RamLadder l(test_settings());
        const RamActions k0 = step(l, 0, 20, 9, 1, 0);
        const RamActions k1 = step(l, 1, 20, 10.5, 0, 1);
        const RamActions k9 = step(l, 9, 20, 10.5, 0, 1);
        const RamActions k10 = step(l, 10, 20, 11.5, 0, 1);
        const RamActions k15 = step(l, 15, 20, 11.5, 0, 1);
        check(c, k0.level == RamLevel::Pause && k0.pause_newest && k0.gate && k1.level == RamLevel::Pause && !k1.pause_newest &&
                     k9.level == RamLevel::Pause && !k9.resume_oldest && k10.level == RamLevel::Pause && k15.level == RamLevel::Ok,
              "ram: commit running short pauses at once, and the level holds until commit is clear of the headroom again");
        check(c, k0.changed && k0.squeeze && k0.why_level[0] != '\0' && k0.why_squeeze[0] != '\0' && k0.why_pause[0] != '\0' &&
                     std::strcmp(k0.why_squeeze, k0.why_pause) != 0 && k0.why_resume[0] == '\0' && k1.why_pause[0] == '\0' &&
                     k15.why_level[0] != '\0',
              "ram: everything due in one tick carries its own reason for the log, and nothing else does (invariant 8)");
    }

    // A tree that does not fit: paused again soon after it resumed, the next resume waits twice as
    // long; a pause long after a resume waits the usual time again (invariant 9).
    {
        RamLadder l(test_settings());
        step(l, 0, 3.9, 70, 1, 0);
        const RamActions p3 = step(l, 3, 3.9, 70, 1, 0);
        step(l, 4, 10.5, 70, 0, 1);
        const RamActions q13 = step(l, 13.9, 10.5, 70, 0, 1);
        const RamActions q14 = step(l, 14, 10.5, 70, 0, 1);
        step(l, 15, 3.9, 70, 1, 0);
        const RamActions p18 = step(l, 18, 3.9, 70, 1, 0);
        step(l, 19, 10.5, 70, 0, 1);
        const RamActions q29 = step(l, 29, 10.5, 70, 0, 1);
        const RamActions q38 = step(l, 38.9, 10.5, 70, 0, 1);
        const RamActions q39 = step(l, 39, 10.5, 70, 0, 1);
        step(l, 120, 3.9, 70, 1, 0);
        const RamActions p123 = step(l, 123, 3.9, 70, 1, 0);
        step(l, 124, 10.5, 70, 0, 1);
        const RamActions q133 = step(l, 133.9, 10.5, 70, 0, 1);
        const RamActions q134 = step(l, 134, 10.5, 70, 0, 1);
        check(c, p3.pause_newest && !q13.resume_oldest && q14.resume_oldest && p18.pause_newest && !q29.resume_oldest &&
                     !q38.resume_oldest && q39.resume_oldest && p123.pause_newest && !q133.resume_oldest && q134.resume_oldest,
              "ram: a tree paused again within a minute of resuming waits twice as long for the next resume; later, the usual 10 s");
    }

    // Level 4: commit critical with everything paused. Kill only if allowed (invariant 7).
    {
        RamLadder off(test_settings());
        const RamActions w0 = step(off, 0, 20, 2, 0, 3);
        const RamActions w1 = step(off, 1, 20, 2, 0, 3);
        const RamActions w61 = step(off, 61, 20, 2, 0, 3);
        RamSettings s = test_settings();
        s.allow_kill = true;
        RamLadder on(s);
        const RamActions x0 = step(on, 0, 20, 2, 0, 3);
        const RamActions x1 = step(on, 1, 20, 2, 0, 3);
        const RamActions x3 = step(on, 3, 20, 2, 0, 2);
        RamLadder some(s);
        const RamActions y0 = step(some, 0, 20, 2, 1, 2);
        check(c, w0.level == RamLevel::Kill && w0.warn && !w0.kill_largest && !w1.warn && w61.warn && !w61.kill_largest &&
                     x0.kill_largest && !x0.warn && !x1.kill_largest && x3.kill_largest && y0.level == RamLevel::Pause &&
                     y0.pause_newest && !y0.kill_largest,
              "ram: commit critical with every tree paused warns, and ends a tree only if kill is allowed; never while one still runs");
    }

    // Nothing in the bucket: a warning, once a minute, and nothing else. No commit limit: commit is left out.
    {
        RamLadder l(test_settings());
        step(l, 0, 3, 70, 0, 0);
        const RamActions n3 = step(l, 3, 3, 70, 0, 0);
        const RamActions n4 = step(l, 4, 3, 70, 0, 0);
        const RamActions n63 = step(l, 63, 3, 70, 0, 0);
        RamLadder blind(test_settings());
        RamInputs in;
        in.now = 0;
        in.available = gib(20);
        const RamActions z = blind.tick(in);
        check(c, n3.level == RamLevel::Pause && n3.warn && !n3.pause_newest && !n3.kill_largest && !n4.warn && n63.warn &&
                     z.level == RamLevel::Ok && !z.gate,
              "ram: with nothing in the bucket to take from it only warns, once a minute; an unknown commit limit decides nothing");
    }

    // What a tree holds.
    {
        Table t;
        for (int i = 0; i < 3; ++i) {
            Proc p;
            p.key = Key{static_cast<DWORD>(10 + i), 1000ull + static_cast<uint64_t>(i)};
            p.commit = gib(1) << i;
            p.working_set = gib(0.5);
            t.procs.push_back(p);
        }
        const TreeMemory tm = tree_memory(t, {10, 12, 99});
        check(c, tm.commit == gib(5) && tm.working_set == gib(1) && tm.processes == 2,
              "ram: a tree's commit and working set are summed over its members in the snapshot");
    }

    // Trimming, on a child of its own that mostly sleeps.
    {
        wchar_t cmd[] = L"ping.exe -n 8 127.0.0.1";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        bool trimmed = false, wrong_key_refused = false;
        if (CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
            CloseHandle(pi.hThread);
            Sleep(400);  // let it load and settle
            const Key key{pi.dwProcessId, created_of(pi.hProcess)};
            wrong_key_refused = !trim_working_set(Key{key.pid, key.created + 1}).ok;
            const Trimmed r = trim_working_set(key);
            trimmed = r.ok && r.before != 0 && r.after < r.before;
            TerminateProcess(pi.hProcess, 0);
            WaitForSingleObject(pi.hProcess, 2000);
            CloseHandle(pi.hProcess);
        }
        check(c, trimmed && wrong_key_refused && !trim_working_set(Key{GetCurrentProcessId(), 1}).ok,
              "ram: trimming shrinks a process's working set; a wrong creation time, or headroom itself, is refused");
    }
}

}  // namespace headroom
