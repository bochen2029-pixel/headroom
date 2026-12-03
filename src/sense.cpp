// headroom · sense.cpp — see sense.h. Extracted from observe.cpp when the daemon needed the same
// inputs (stage 1b).
#include "sense.h"

#include <algorithm>

namespace headroom {

SysTimes sys_times() {
    FILETIME i{}, k{}, u{};
    GetSystemTimes(&i, &k, &u);
    return SysTimes{ft64(i), ft64(k), ft64(u)};
}

double busy_between(const SysTimes& a, const SysTimes& b) {
    const double idle = static_cast<double>(b.idle - a.idle);
    const double total = static_cast<double>((b.kernel - a.kernel) + (b.user - a.user));  // kernel includes idle
    return total > 0 ? std::clamp((total - idle) / total, 0.0, 1.0) : 0.0;
}

Sensing::Sensing(double window_s, double interval_s) : window_s_(window_s), interval_s_(interval_s) {
    ProcessIdToSessionId(GetCurrentProcessId(), &own_session_);
    prev_ = sys_times();
}

bool Sensing::tick(double now, Table& table, Inputs& in) {
    ULONG64 c0 = 0, c1 = 0;
    QueryThreadCycleTime(GetCurrentThread(), &c0);
    const bool ok = take(table, scratch_);
    QueryThreadCycleTime(GetCurrentThread(), &c1);
    cycles_ = c1 - c0;
    if (!ok) return false;
    hist_.add(table);
    ids_.prune(table);
    const SysTimes s = sys_times();
    busy_ = busy_between(prev_, s);
    prev_ = s;

    in.now = now;
    in.system_busy = busy_;
    in.procs.clear();
    in.procs.resize(table.procs.size());
    for (size_t i = 0; i < table.procs.size(); ++i) {
        const Proc& p = table.procs[i];
        const Identity& id = ids_.get(p);
        View& v = in.procs[i];
        v.key = p.key;
        v.parent = p.parent;
        v.children = p.children;
        v.image = p.image;
        v.path = id.path;
        v.openable = id.opened;
        v.same_user = id.same_user;
        v.same_session = p.session == own_session_;
        v.cores_window = hist_.cores(p.key, window_s_);
        v.cores_recent = hist_.cores(p.key, interval_s_);
        v.age_s = hist_.age(p.key);
    }
    in.cmdline = [this, &table](int i) -> const std::wstring& { return ids_.cmdline(table.procs[static_cast<size_t>(i)]); };
    return true;
}

}  // namespace headroom
