// headroom · diskwatch.cpp — see diskwatch.h.
#include "diskwatch.h"

#include <algorithm>
#include <cstring>

#include "ram.h"

namespace headroom {

namespace {

bool due(double last, double now, double every) { return now - last >= every; }

void add_once(std::vector<std::wstring>& out, const std::wstring& root) {
    if (root.empty()) return;
    for (const std::wstring& have : out)
        if (iequals(have, root)) return;
    out.push_back(root);
}

}  // namespace

// ---- the sensor

VolumeNow read_volume(const std::wstring& root) {
    VolumeNow v;
    v.root = root;
    ULARGE_INTEGER to_caller{}, total{}, all_free{};
    if (root.empty() || !GetDiskFreeSpaceExW(root.c_str(), &to_caller, &total, &all_free)) return v;
    v.total = total.QuadPart;
    v.free = to_caller.QuadPart;
    v.ok = v.total != 0;
    return v;
}

bool read_scripted_volumes(const std::wstring& file, std::vector<VolumeNow>& out) {
    std::string text;
    if (!read_small_file(file, text)) return false;
    const auto blank = [](char ch) { return ch == ' ' || ch == '\t'; };
    std::vector<VolumeNow> got;
    for (size_t at = 0; at < text.size();) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(at, end - at);
        at = end + 1;
        while (!line.empty() && (line.back() == '\r' || blank(line.back()))) line.pop_back();
        size_t lead = 0;
        while (lead < line.size() && blank(line[lead])) ++lead;
        line.erase(0, lead);
        if (line.empty() || line[0] == '#') continue;
        // One or two numbers at the right end, each set off by a blank; what is left is the root.
        uint64_t nums[2] = {0, 0};
        int n = 0;
        size_t cut = line.size();
        while (n < 2) {
            size_t e = cut;
            while (e > 0 && blank(line[e - 1])) --e;
            size_t s = e;
            while (s > 0 && line[s - 1] >= '0' && line[s - 1] <= '9') --s;
            if (s == e || s == 0 || !blank(line[s - 1])) break;
            uint64_t x = 0;
            for (size_t i = s; i < e; ++i) x = x * 10 + static_cast<uint64_t>(line[i] - '0');
            nums[n++] = x;
            cut = s;
        }
        size_t e = cut;
        while (e > 0 && blank(line[e - 1])) --e;
        if (n == 0 || e == 0) return false;
        VolumeNow v;
        v.root = wide(std::string_view(line).substr(0, e));
        if (v.root.empty()) return false;
        if (v.root.back() != L'\\') v.root += L'\\';
        v.free = n == 2 ? nums[1] : nums[0];
        v.total = n == 2 ? nums[0] : 0;
        v.ok = true;
        got.push_back(v);
    }
    out = std::move(got);
    return true;
}

std::wstring volume_of(const std::wstring& path) {
    if (path.empty()) return {};
    wchar_t root[MAX_PATH + 1] = {};
    if (!GetVolumePathNameW(path.c_str(), root, MAX_PATH)) return {};
    std::wstring r(root);
    if (!r.empty() && r.back() != L'\\') r += L'\\';
    return r;
}

std::wstring system_volume() {
    wchar_t dir[MAX_PATH + 1] = {};
    const UINT n = GetSystemWindowsDirectoryW(dir, MAX_PATH);
    return n == 0 || n >= MAX_PATH ? std::wstring() : volume_of(dir);
}

std::vector<std::wstring> watched_volumes(const Settings& s, const std::vector<std::wstring>& bucket_paths) {
    std::vector<std::wstring> out;
    if (!s.disk_volumes.empty()) {
        for (const std::wstring& v : s.disk_volumes) add_once(out, volume_of(v));
        return out;
    }
    add_once(out, system_volume());
    for (const std::wstring& p : bucket_paths) add_once(out, volume_of(p));
    return out;
}

// ---- the watch

DiskSettings disk_settings(const Settings& s, uint64_t volume_total, std::string* note) {
    DiskSettings d;
    const Settings def;
    uint64_t v = 0;
    if (parse_size(s.disk_warn_free, volume_total, v) || parse_size(def.disk_warn_free, volume_total, v)) d.warn_free = v;
    if (parse_size(s.disk_critical_free, volume_total, v) || parse_size(def.disk_critical_free, volume_total, v)) d.critical_free = v;
    if (d.warn_free <= d.critical_free) {
        d.warn_free = d.critical_free + d.critical_free / 2;
        if (note != nullptr)
            *note = "the disk warning line is not above the critical line; one and a half times the critical line is used, or "
                    "paused writers would resume at once";
    }
    return d;
}

const char* disk_level_name(DiskLevel l) {
    switch (l) {
        case DiskLevel::Ok: return "ok";
        case DiskLevel::Warn: return "warn";
        case DiskLevel::Critical: return "critical";
    }
    return "ok";
}

DiskActions DiskWatch::tick(double now, uint64_t free_bytes) {
    DiskActions a;
    const double f = static_cast<double>(free_bytes);
    const double warn = static_cast<double>(s_.warn_free);
    const double crit = static_cast<double>(s_.critical_free);
    const DiskLevel before = level_;

    if (f < crit) {  // down at once: a full disk fails writes, it does not slow them
        level_ = DiskLevel::Critical;
        calm_since_ = -1;
    } else if (level_ == DiskLevel::Critical) {  // out only once back above the WARNING line, for a while
        if (f < warn) {
            calm_since_ = -1;
        } else {
            if (calm_since_ < 0) calm_since_ = now;
            if (now - calm_since_ >= s_.exit_after_s) {
                level_ = f >= warn * s_.exit_factor ? DiskLevel::Ok : DiskLevel::Warn;
                calm_since_ = -1;
            }
        }
    } else if (level_ == DiskLevel::Warn) {
        if (f < warn * s_.exit_factor) {
            calm_since_ = -1;
        } else {
            if (calm_since_ < 0) calm_since_ = now;
            if (now - calm_since_ >= s_.exit_after_s) {
                level_ = DiskLevel::Ok;
                calm_since_ = -1;
            }
        }
    } else if (f < warn) {
        level_ = DiskLevel::Warn;
        calm_since_ = -1;
    }

    a.level = level_;
    a.changed = level_ != before;
    if (a.changed) {
        a.why_level = level_ == DiskLevel::Critical   ? "free space fell below the critical line (11.1)"
                      : before == DiskLevel::Critical ? "free space stayed above the warning line (11.1)"
                      : level_ == DiskLevel::Warn     ? "free space fell below the warning line (11.1)"
                                                      : "free space stayed clear of the warning line (11.1)";
    }
    if (level_ == DiskLevel::Critical) {
        if (before != DiskLevel::Critical) {
            held_ = true;
            a.pause_writers = true;
            a.warn = true;
            last_pause_ = last_warn_ = now;
            a.why_pause = "free space fell below the critical line: the bucket's writers on this volume are paused (11.1)";
            a.why_warn = "free space fell below the critical line (11.1)";
        } else {
            if (due(last_pause_, now, s_.repause_every_s)) {
                a.pause_writers = true;
                last_pause_ = now;
                a.why_pause = "free space has not come back above the warning line: bucket writers that started since are paused (11.1)";
            }
            if (due(last_warn_, now, s_.remind_every_s)) {
                a.warn = true;
                last_warn_ = now;
                a.why_warn = "free space has not come back above the warning line since it fell below the critical one (11.1)";
            }
        }
    } else {
        if (held_) {
            held_ = false;
            a.resume_writers = true;
            a.why_resume = "free space stayed above the warning line: the paused writers resume (11.1)";
        } else if (level_ == DiskLevel::Warn && before == DiskLevel::Ok) {
            a.warn = true;
            last_warn_ = now;
            a.why_warn = "free space fell below the warning line (11.1)";
        }
    }
    a.writers_held = held_;
    return a;
}

uint64_t tree_bytes_written(const Table& t, const std::unordered_set<DWORD>& members) {
    uint64_t sum = 0;
    for (const Proc& p : t.procs)
        if (members.count(p.key.pid) != 0) sum += p.io_write;
    return sum;
}

// ---- selftest: the watch on synthetic sequences; the sensor on this machine's system volume.

namespace {

constexpr double kG = 1024.0 * 1024.0 * 1024.0;
uint64_t gib(double v) { return static_cast<uint64_t>(v * kG); }

}  // namespace

void selftest_diskwatch(Checks& c) {
    // The sensor.
    const std::wstring sys = system_volume();
    const VolumeNow v = read_volume(sys);
    wchar_t windir[MAX_PATH + 1] = {};
    GetSystemWindowsDirectoryW(windir, MAX_PATH);
    const std::wstring inside = std::wstring(windir) + L"\\System32";
    const std::wstring not_there = sys + L"headroom-no-such-folder\\deeper\\file.bin";
    check(c, !sys.empty() && sys.back() == L'\\' && v.ok && v.free <= v.total && iequals(volume_of(inside), sys) &&
                 iequals(volume_of(not_there), sys) && !read_volume(L"").ok,
          "disk: the system volume is found, its free space read, and a path, existing or not, maps to its volume");
    Settings cfg;
    const std::vector<std::wstring> watched = watched_volumes(cfg, {inside, not_there, std::wstring(windir)});
    cfg.disk_volumes = {std::wstring(windir), sys};
    const std::vector<std::wstring> named = watched_volumes(cfg, {});
    check(c, watched.size() == 1 && iequals(watched[0], sys) && named.size() == 1 && iequals(named[0], sys),
          "disk: the volumes to watch are roots, each once: the configured ones, else the system volume and the bucket's");

    // Scripted readings, for quiet tests.
    {
        wchar_t tmp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp);
        const std::wstring file = std::wstring(tmp) + L"headroom-selftest-disk-" + std::to_wstring(GetCurrentProcessId()) + L".txt";
        const auto put = [&](const char* text) {
            const HANDLE h = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE) return false;
            DWORD wrote = 0;
            const bool ok = WriteFile(h, text, static_cast<DWORD>(std::strlen(text)), &wrote, nullptr) != FALSE;
            CloseHandle(h);
            return ok;
        };
        std::vector<VolumeNow> vols;
        const bool read = put("# free, then the size\r\nC:\\ 100 2000\r\nT:\\ 5\r\n  D:\\my data  7 \r\n") && read_scripted_volumes(file, vols) &&
                          vols.size() == 3 && vols[0].root == L"C:\\" && vols[0].free == 100 && vols[0].total == 2000 &&
                          vols[1].root == L"T:\\" && vols[1].free == 5 && vols[1].total == 0 && vols[1].ok &&
                          vols[2].root == L"D:\\my data\\" && vols[2].free == 7;
        const bool kept = put("C:\\ 100\r\nno number here\r\n") && !read_scripted_volumes(file, vols) && vols.size() == 3;
        const bool bare = put("12345\r\n") && !read_scripted_volumes(file, vols);
        DeleteFileW(file.c_str());
        check(c, read && kept && bare && !read_scripted_volumes(file, vols),
              "disk: scripted readings are a root and its free bytes per line; a line of another form, or no file, changes nothing");
    }

    // Settings: absolute sizes (D29), a percentage of the volume, and an inverted pair repaired.
    Settings s;
    std::string note;
    const DiskSettings d = disk_settings(s, gib(1862), &note);
    s.disk_warn_free = "5GiB";
    s.disk_critical_free = "15GiB";
    std::string fixed;
    const DiskSettings inv = disk_settings(s, gib(1862), &fixed);
    s.disk_warn_free = "10%";
    s.disk_critical_free = "5GiB";
    const DiskSettings pct = disk_settings(s, gib(100));
    check(c, d.warn_free == gib(15) && d.critical_free == gib(5) && note.empty() && inv.critical_free == gib(15) &&
                 inv.warn_free == gib(22.5) && !fixed.empty() && pct.warn_free == gib(10),
          "disk: warn 15 GiB and critical 5 GiB by default; a percentage is of the volume; a warn line not above critical is raised");

    DiskSettings ds;
    ds.warn_free = gib(15);
    ds.critical_free = gib(5);

    // Ok, warn and back, with readings hopping across the warn line.
    {
        DiskWatch w(ds);
        const DiskActions a0 = w.tick(0, gib(20));
        const DiskActions a1 = w.tick(1, gib(14.9));
        int changes = 0, warns = 0;
        bool always_warn = true;
        for (int t = 2; t < 32; ++t) {
            const DiskActions a = w.tick(t, gib(t % 2 == 0 ? 15.1 : 14.9));
            if (a.changed) ++changes;
            if (a.warn) ++warns;
            if (a.level != DiskLevel::Warn || a.writers_held || a.pause_writers) always_warn = false;
        }
        const DiskActions b0 = w.tick(40, gib(15.8));
        const DiskActions b4 = w.tick(44.9, gib(15.8));
        const DiskActions b5 = w.tick(45, gib(15.8));
        const DiskActions b6 = w.tick(46, gib(15.2));
        check(c, a0.level == DiskLevel::Ok && !a0.warn && a1.level == DiskLevel::Warn && a1.warn && a1.changed && !a1.pause_writers &&
                     changes == 0 && warns == 0 && always_warn && b0.level == DiskLevel::Warn && b4.level == DiskLevel::Warn &&
                     b5.level == DiskLevel::Ok && b5.changed && b6.level == DiskLevel::Ok,
              "disk: below the warn line it warns once; hopping across the line changes nothing; it clears after 5 s above 1.05 of it");
    }

    // Critical: writers paused at once, held through the band, resumed once after 5 s above the warn line.
    {
        DiskWatch w(ds);
        w.tick(0, gib(20));
        const DiskActions c1 = w.tick(1, gib(4.9));
        int resumes = 0, pauses = 0;
        bool always_critical = true;
        for (int t = 2; t < 32; ++t) {
            const DiskActions a = w.tick(t, gib(t % 2 == 0 ? 5.1 : 4.9));
            if (a.resume_writers) ++resumes;
            if (a.pause_writers) ++pauses;
            if (a.level != DiskLevel::Critical || !a.writers_held) always_critical = false;
        }
        const DiskActions m = w.tick(32, gib(14.9));
        const DiskActions r0 = w.tick(33, gib(15.2));
        const DiskActions r4 = w.tick(37.9, gib(15.2));
        const DiskActions r5 = w.tick(38, gib(15.2));
        const DiskActions r6 = w.tick(39, gib(15.2));
        check(c, c1.level == DiskLevel::Critical && c1.pause_writers && c1.warn && c1.writers_held && resumes == 0 &&
                     always_critical && pauses >= 5 && pauses <= 7 && m.level == DiskLevel::Critical && m.writers_held &&
                     !r0.resume_writers && r4.level == DiskLevel::Critical && r5.resume_writers && !r5.writers_held &&
                     r5.level == DiskLevel::Warn && !r5.warn && !r6.resume_writers && r6.level == DiskLevel::Warn &&
                     c1.why_level[0] != '\0' && c1.why_pause[0] != '\0' && c1.why_warn[0] != '\0' && c1.why_resume[0] == '\0' &&
                     r5.why_resume[0] != '\0' && r5.why_level[0] != '\0' && r6.why_resume[0] == '\0',
              "disk: below critical the writers are paused at once and stay so until 5 s above the WARN line; no flapping in between");
    }

    // Straight from critical to ok; the reminder; a dip during the way out starts the wait again.
    {
        DiskWatch w(ds);
        const DiskActions k0 = w.tick(0, gib(3));
        const DiskActions k1 = w.tick(300, gib(3));
        const DiskActions k2 = w.tick(600, gib(3));
        w.tick(601, gib(30));
        const DiskActions dip = w.tick(603, gib(14));
        const DiskActions up = w.tick(604, gib(30));
        const DiskActions k7 = w.tick(608.9, gib(30));
        const DiskActions k8 = w.tick(609, gib(30));
        check(c, k0.level == DiskLevel::Critical && k0.warn && k0.pause_writers && !k1.warn && k2.warn && dip.writers_held &&
                     up.writers_held && k7.level == DiskLevel::Critical && k8.level == DiskLevel::Ok && k8.resume_writers,
              "disk: critical reminds every ten minutes; a dip below the warn line restarts the wait; well above it, critical clears to ok");
    }

    Table t;
    for (int i = 0; i < 3; ++i) {
        Proc p;
        p.key = Key{static_cast<DWORD>(20 + i), 2000ull + static_cast<uint64_t>(i)};
        p.io_write = 100ull << i;
        t.procs.push_back(p);
    }
    check(c, tree_bytes_written(t, {20, 22, 77}) == 500, "disk: a tree's bytes written are summed over its members in the snapshot");
}

}  // namespace headroom
