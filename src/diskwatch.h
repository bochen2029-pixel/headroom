// headroom · diskwatch.h — spec §11.1: free space per volume, a stock that only deleting gives
// back. Thresholds are absolute sizes (D29): warn below one, critical below the other.
//
// The watch is PURE, one per volume: fed the free space and a clock, it says which level holds and
// what is due. At critical the bucket's writers are paused and the user is told who writes; they
// resume once free space has been back above the WARNING line for a while, so the band between the
// two lines is the hysteresis (invariant 9). It pauses nothing itself: the daemon does, through
// freeze.h, and only bucket trees (§9: never a server, D41; never anything outside the bucket).
#pragma once
#include "config.h"
#include "snapshot.h"

#include <string>
#include <unordered_set>
#include <vector>

namespace headroom {

// ---- the sensor
struct VolumeNow {
    bool ok = false;
    std::wstring root;   // "C:\", as volume_of() gives it
    uint64_t total = 0;
    uint64_t free = 0;   // free to this user, which is what a write can use
};

VolumeNow read_volume(const std::wstring& root);

// Scripted readings, for quiet tests: one line per volume, "ROOT free_bytes" or "ROOT free_bytes
// total_bytes"; the root may hold spaces. The volumes in the file are then the watched ones, real
// or not ("T:\" need not exist). False, with `out` untouched, when the file cannot be read or a
// line is not of that form. The daemon reads it only when HEADROOM_TEST_DISK names the file and
// its pipe is not the default one.
bool read_scripted_volumes(const std::wstring& file, std::vector<VolumeNow>& out);

// The root of the volume a path is on ("C:\", or a mount point's folder with a trailing
// backslash); empty when it cannot be told. The path need not exist yet.
std::wstring volume_of(const std::wstring& path);
std::wstring system_volume();

// The volumes to watch: the configured ones, or, when none is configured, the system volume and
// the volume of every path given (the bucket trees' working folders and TEMP). Roots, each once.
std::vector<std::wstring> watched_volumes(const Settings& s, const std::vector<std::wstring>& bucket_paths);

// ---- the watch
struct DiskSettings {
    uint64_t warn_free = 15ull << 30;     // D29
    uint64_t critical_free = 5ull << 30;
    // Not in the spec: provisional numbers (D58).
    double exit_factor = 1.05;     // the warning is left only above the warn line times this ...
    double exit_after_s = 5;       // ... held this long; critical is left after this long above the warn line
    double repause_every_s = 5;    // while critical, writers that started since are paused this often
    double remind_every_s = 600;   // while critical, the warning is repeated this often
};

// From the config text, against the volume's size (a percentage is of the volume). A pair where
// critical is not below warn would resume writers the moment they are paused: warn is then raised
// to one and a half times critical, and `note` says so.
DiskSettings disk_settings(const Settings& s, uint64_t volume_total, std::string* note = nullptr);

enum class DiskLevel : int { Ok = 0, Warn = 1, Critical = 2 };
const char* disk_level_name(DiskLevel l);

struct DiskActions {
    DiskLevel level = DiskLevel::Ok;
    bool changed = false;         // the level moved this tick
    bool writers_held = false;    // state: the bucket's writers on this volume stay paused
    bool pause_writers = false;   // due now: pause the bucket trees writing to this volume
    bool resume_writers = false;  // due now: resume them
    bool warn = false;            // due now: tell the user (and the agents, D21), naming the top writers
    // The reason for each thing that is due, for the log (invariant 8); "" when it is not due.
    const char* why_level = "";
    const char* why_pause = "";
    const char* why_resume = "";
    const char* why_warn = "";
};

class DiskWatch {
public:
    explicit DiskWatch(const DiskSettings& s = DiskSettings{}) : s_(s) {}
    void set(const DiskSettings& s) { s_ = s; }
    const DiskSettings& settings() const { return s_; }
    DiskActions tick(double now, uint64_t free_bytes);
    DiskLevel level() const { return level_; }

private:
    DiskSettings s_;
    DiskLevel level_ = DiskLevel::Ok;
    bool held_ = false;
    double calm_since_ = -1;
    double last_pause_ = -1e18, last_warn_ = -1e18;
};

// Bytes a tree has written, summed over its members in one snapshot; the caller takes the
// difference between two snapshots to find who is writing. Members that exited between the two
// take their bytes with them, so a difference below zero means "unknown", not "nothing".
uint64_t tree_bytes_written(const Table& t, const std::unordered_set<DWORD>& members);

void selftest_diskwatch(Checks& c);

}  // namespace headroom
