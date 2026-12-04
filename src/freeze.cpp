// headroom · freeze.cpp — see freeze.h.
#include "freeze.h"

#include <winsock2.h>
#include <ws2ipdef.h>
#include <iphlpapi.h>

#include <algorithm>

#include "nt.h"

namespace headroom {

namespace {

uint64_t created_of(HANDLE h) {
    FILETIME c{}, e{}, k{}, u{};
    return GetProcessTimes(h, &c, &e, &k, &u) ? ft64(c) : 0;
}

constexpr DWORD kAccess = PROCESS_SUSPEND_RESUME | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE;

}  // namespace

Thaw thaw_one(const FrozenRecord& r) {
    const HANDLE h = OpenProcess(kAccess, FALSE, r.proc.pid);
    // A PID that names nothing is refused as an invalid parameter: the process is gone. Any other
    // refusal leaves a process that may still be suspended, so it is a failure to try again.
    if (h == nullptr) return GetLastError() == ERROR_INVALID_PARAMETER ? Thaw::Gone : Thaw::Failed;
    Thaw out = Thaw::Failed;
    if (created_of(h) != r.proc.created || WaitForSingleObject(h, 0) == WAIT_OBJECT_0)
        out = Thaw::Gone;  // the PID names another process now, or this one has exited
    else if (nt::resume_process(h) == 0)
        out = Thaw::Resumed;
    CloseHandle(h);
    return out;
}

bool tcp_listeners(std::unordered_set<DWORD>& out) {
    out.clear();
    std::vector<uint8_t> buf(1 << 16);
    for (const ULONG family : {static_cast<ULONG>(AF_INET), static_cast<ULONG>(AF_INET6)}) {
        bool read = false;
        for (int tries = 0; tries < 6 && !read; ++tries) {
            ULONG size = static_cast<ULONG>(buf.size());
            const DWORD rc = GetExtendedTcpTable(buf.data(), &size, FALSE, family, TCP_TABLE_OWNER_PID_LISTENER, 0);
            if (rc == ERROR_INSUFFICIENT_BUFFER) {
                buf.resize(static_cast<size_t>(size) + 4096);
                continue;
            }
            if (rc == ERROR_NOT_SUPPORTED && family == AF_INET6) {
                read = true;  // no IPv6 on this machine: no IPv6 listener
                continue;
            }
            if (rc != NO_ERROR) return false;
            if (family == AF_INET) {
                const auto* t = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID*>(buf.data());
                for (DWORD i = 0; i < t->dwNumEntries; ++i) out.insert(t->table[i].dwOwningPid);
            } else {
                const auto* t = reinterpret_cast<const MIB_TCP6TABLE_OWNER_PID*>(buf.data());
                for (DWORD i = 0; i < t->dwNumEntries; ++i) out.insert(t->table[i].dwOwningPid);
            }
            read = true;
        }
        if (!read) return false;  // the table kept growing: unknown, which is not "none"
    }
    return true;
}

int Freezer::freeze(Key group, const std::function<std::vector<DWORD>()>& members, const std::function<bool()>& persist,
                    std::string* err) {
    // A creation time of 0 stands for "whoever holds the PID now".
    return freeze_exact(
        group,
        [&] {
            std::vector<Key> keys;
            for (const DWORD pid : members()) keys.push_back(Key{pid, 0});
            return keys;
        },
        persist, err);
}

int Freezer::prune() {
    const auto gone = [](const FrozenRecord& r) {
        const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, r.proc.pid);
        if (h == nullptr) return GetLastError() == ERROR_INVALID_PARAMETER;  // no such PID; any other refusal proves nothing
        const bool is_gone = created_of(h) != r.proc.created || WaitForSingleObject(h, 0) == WAIT_OBJECT_0;
        CloseHandle(h);
        return is_gone;
    };
    const size_t before = ledger_.size();
    ledger_.erase(std::remove_if(ledger_.begin(), ledger_.end(), gone), ledger_.end());
    return static_cast<int>(before - ledger_.size());
}

std::vector<Key> Freezer::freeze_held(Key group, const std::vector<std::pair<Key, HANDLE>>& held, const std::function<bool()>& persist,
                                      std::string* err) {
    const DWORD self = GetCurrentProcessId();
    std::vector<size_t> fresh;  // indexes into `held`: those not yet in the ledger
    for (size_t i = 0; i < held.size(); ++i) {
        const Key& k = held[i].first;
        if (k.pid == self || k.pid == 0 || k.created == 0 || held[i].second == nullptr) continue;
        if (listed(k)) continue;  // at most once each (D20): someone's pause holds it already
        fresh.push_back(i);
    }
    std::vector<Key> done;
    if (fresh.empty()) return done;
    done.reserve(fresh.size());  // nothing below allocates once the first process is suspended
    ledger_.reserve(ledger_.size() + fresh.size());
    for (const size_t i : fresh) ledger_.push_back(FrozenRecord{held[i].first, group});
    const auto unlist = [&](const Key& k) {
        ledger_.erase(std::remove_if(ledger_.begin(), ledger_.end(), [&](const FrozenRecord& r) { return r.proc == k; }), ledger_.end());
    };
    // The journal names them before they are suspended (invariant 2). If it cannot be written, or
    // writing it runs out of memory, they come back out of the ledger and none is suspended.
    bool written = false;
    try {
        written = persist && persist();
    } catch (const std::bad_alloc&) {
        written = false;
    }
    if (!written) {
        for (const size_t i : fresh) unlist(held[i].first);
        if (err != nullptr) *err = "the journal could not be written";
        return done;
    }
    int failed = 0;
    for (const size_t i : fresh) {
        if (nt::suspend_process(held[i].second) == 0) {
            done.push_back(held[i].first);
        } else {
            ++failed;  // it was exiting: it is not suspended, so it is not listed
            unlist(held[i].first);
        }
    }
    if (log_)
        log_("freeze", Line().u("group", group.pid).u("suspended", done.size()).i("rounds", 1).i("could_not", failed)
                           .b("journal_unwritten", false));
    return done;
}

bool Freezer::forget(const Key& proc) {
    const size_t before = ledger_.size();
    ledger_.erase(std::remove_if(ledger_.begin(), ledger_.end(), [&](const FrozenRecord& r) { return r.proc == proc; }), ledger_.end());
    return ledger_.size() != before;
}

bool Freezer::listed(const Key& proc, Key* group) const {
    for (const FrozenRecord& r : ledger_)
        if (r.proc == proc) {
            if (group != nullptr) *group = r.group;
            return true;
        }
    return false;
}

int Freezer::freeze_exact(Key group, const std::function<std::vector<Key>()>& members, const std::function<bool()>& persist,
                          std::string* err) {
    struct Opened {
        HANDLE h;
        Key key;
    };
    const DWORD self = GetCurrentProcessId();
    int rounds = 0, failed = 0;
    bool unwritten = false;
    for (; rounds < 16 && !unwritten; ++rounds) {
        std::vector<Opened> fresh;
        for (const Key& want : members()) {
            if (want.pid == self || want.pid == 0) continue;
            const HANDLE h = OpenProcess(kAccess, FALSE, want.pid);
            if (h == nullptr) continue;  // gone, or not ours to open: nothing to suspend
            const Key key{want.pid, created_of(h)};
            const bool another = want.created != 0 && key.created != want.created;  // the PID has passed to someone else
            const bool already = std::any_of(ledger_.begin(), ledger_.end(), [&](const FrozenRecord& r) { return r.proc == key; });
            if (key.created == 0 || another || already) {  // at most once each (D20)
                CloseHandle(h);
                continue;
            }
            fresh.push_back(Opened{h, key});
        }
        if (fresh.empty()) break;
        for (const Opened& f : fresh) ledger_.push_back(FrozenRecord{f.key, group});
        // The journal names them before they are suspended (invariant 2). If it cannot be written,
        // they come back out of the ledger and none of them is suspended.
        if (!persist()) {
            for (const Opened& f : fresh) {
                ledger_.erase(std::remove_if(ledger_.begin(), ledger_.end(), [&](const FrozenRecord& r) { return r.proc == f.key; }),
                              ledger_.end());
                CloseHandle(f.h);
            }
            if (err != nullptr) *err = "the journal could not be written";
            unwritten = true;
            break;
        }
        for (const Opened& f : fresh) {
            if (nt::suspend_process(f.h) != 0) {
                ++failed;  // it was exiting: it is not suspended, so it is not listed
                ledger_.erase(std::remove_if(ledger_.begin(), ledger_.end(), [&](const FrozenRecord& r) { return r.proc == f.key; }),
                              ledger_.end());
            }
            CloseHandle(f.h);
        }
    }
    if (failed != 0) persist();
    const int n = count(group);
    if (log_)
        log_("freeze", Line().u("group", group.pid).i("suspended", n).i("rounds", rounds).i("could_not", failed)
                           .b("journal_unwritten", unwritten));
    return n;
}

int Freezer::thaw(Key group, const char* why) {
    int resumed = 0, gone = 0;
    std::vector<Key> stuck;  // there, and could not be resumed: these stay in the ledger
    for (auto it = ledger_.rbegin(); it != ledger_.rend(); ++it) {  // the last suspended first
        if (!(it->group == group)) continue;
        switch (thaw_one(*it)) {
            case Thaw::Resumed: ++resumed; break;
            case Thaw::Gone: ++gone; break;
            case Thaw::Failed: stuck.push_back(it->proc); break;
        }
    }
    const auto is_in = [](const std::vector<Key>& v, const Key& k) { return std::find(v.begin(), v.end(), k) != v.end(); };
    ledger_.erase(std::remove_if(ledger_.begin(), ledger_.end(),
                                 [&](const FrozenRecord& r) { return r.group == group && !is_in(stuck, r.proc); }),
                  ledger_.end());
    // A failed resume is tried again at every later thaw; it is logged the first time only.
    size_t news = 0;
    for (const Key& k : stuck)
        if (!is_in(stuck_said_, k)) {
            stuck_said_.push_back(k);
            ++news;
        }
    if ((resumed + gone != 0 || news != 0) && log_)
        log_("thaw", Line().u("group", group.pid).i("resumed", resumed).i("had_exited", gone).u("could_not_resume", stuck.size())
                         .s("why", why));
    return resumed;
}

int Freezer::thaw_all(const char* why) {
    int n = 0;
    for (const Key& g : groups()) n += thaw(g, why);
    return n;
}

void Freezer::inherit(const std::vector<FrozenRecord>& records) {
    for (const FrozenRecord& r : records)
        if (std::none_of(ledger_.begin(), ledger_.end(), [&](const FrozenRecord& x) { return x.proc == r.proc; }))
            ledger_.push_back(r);
}

bool Freezer::is_frozen(const Key& group) const { return count(group) != 0; }

int Freezer::count(const Key& group) const {
    return static_cast<int>(std::count_if(ledger_.begin(), ledger_.end(), [&](const FrozenRecord& r) { return r.group == group; }));
}

std::vector<Key> Freezer::groups() const {
    std::vector<Key> out;
    for (const FrozenRecord& r : ledger_)
        if (std::find(out.begin(), out.end(), r.group) == out.end()) out.push_back(r.group);
    return out;
}

// ---- selftest: on a cmd and the ping it runs, both its own, ended at the end whatever happens

namespace {

// Whether every thread of `key` is held by a suspend count, from a fresh table. -1: not found.
int held(const Key& key) {
    std::vector<uint8_t> buf;
    if (!nt::process_table(buf)) return -1;
    int found = -1;
    const uint8_t* stop = buf.data() + buf.size();
    nt::for_each_process(buf, [&](const nt::ProcessEntry& e) {
        if (nt::pid_of(e.UniqueProcessId) != key.pid || static_cast<uint64_t>(e.CreateTime.QuadPart) != key.created) return;
        const uint8_t* end = e.NextEntryOffset != 0 ? reinterpret_cast<const uint8_t*>(&e) + e.NextEntryOffset : stop;
        found = nt::held_suspended(e, end) ? 1 : 0;
    });
    return found;
}

std::vector<DWORD> children_of(DWORD parent) {
    std::vector<DWORD> out;
    std::vector<uint8_t> buf;
    if (!nt::process_table(buf)) return out;
    nt::for_each_process(buf, [&](const nt::ProcessEntry& e) {
        if (nt::pid_of(e.InheritedFromUniqueProcessId) == parent) out.push_back(nt::pid_of(e.UniqueProcessId));
    });
    return out;
}

}  // namespace

void selftest_freeze(Checks& c) {
    // A group named by a key that lives in the ledger itself, as a caller walking records() does.
    // The processes are made up and gone, so only the book-keeping is exercised: the one group
    // leaves, and the other group's three records stay.
    {
        Freezer book;
        const Key g{0x7FFFFF01, 1}, h{0x7FFFFF02, 1};
        book.inherit({FrozenRecord{Key{0x7FFFFF11, 1}, g}, FrozenRecord{Key{0x7FFFFF21, 1}, h}, FrozenRecord{Key{0x7FFFFF22, 1}, h},
                      FrozenRecord{Key{0x7FFFFF23, 1}, h}});
        book.thaw(book.records()[0].group, "selftest");
        check(c, book.size() == 3 && book.count(h) == 3 && book.count(g) == 0,
              "freeze: thawing a group named by a key inside the ledger leaves every other group's records in place");
    }
    wchar_t cmd[] = L"cmd.exe /c ping -n 8 127.0.0.1 >nul";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        check(c, false, "freeze: a test tree starts");
        return;
    }
    CloseHandle(pi.hThread);
    const Key root{pi.dwProcessId, created_of(pi.hProcess)};
    std::vector<DWORD> kids;
    for (int tries = 0; tries < 40 && kids.empty(); ++tries) {  // until cmd has started its ping
        Sleep(25);
        for (const DWORD k : children_of(root.pid)) {
            const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, k);
            if (h == nullptr) continue;
            wchar_t path[MAX_PATH];
            DWORD len = MAX_PATH;
            if (QueryFullProcessImageNameW(h, 0, path, &len) && len >= 8 && iequals(std::wstring_view(path + len - 8, 8), L"ping.exe"))
                kids.push_back(k);
            CloseHandle(h);
        }
    }
    const auto members = [&] {
        std::vector<DWORD> m{root.pid};
        m.insert(m.end(), kids.begin(), kids.end());
        return m;
    };

    Freezer fz;
    int persisted = 0;
    bool listed_before = false;
    const auto persist = [&] {
        // The first call comes with the records in place and the processes still running.
        if (persisted++ == 0) listed_before = fz.size() == members().size() && held(root) == 0;
        return true;
    };
    std::string unwritten;
    const int none = fz.freeze(root, members, [] { return false; }, &unwritten);
    check(c, !kids.empty() && none == 0 && fz.size() == 0 && !unwritten.empty() && held(root) == 0,
          "freeze: when the journal cannot be written, nothing is suspended and nothing stays in the ledger (invariant 2)");
    const int n = fz.freeze(root, members, persist);
    const Key child = !kids.empty() ? fz.records().back().proc : Key{};
    check(c, !kids.empty() && n == 2 && listed_before,
          "freeze: a tree's processes are in the ledger, and the journal asked for, before any is suspended");
    check(c, held(root) == 1 && held(child) == 1 && fz.is_frozen(root), "freeze: every thread of every process is then held");
    const int again = fz.freeze(root, members, persist);
    HANDLE th = nullptr;
    ULONG count_now = 0;
    {
        // The count on the root's first thread: one suspend from headroom, not two.
        std::vector<uint8_t> buf;
        nt::process_table(buf);
        nt::for_each_process(buf, [&](const nt::ProcessEntry& e) {
            if (nt::pid_of(e.UniqueProcessId) != root.pid || e.NumberOfThreads == 0) return;
            const auto* t = reinterpret_cast<const SYSTEM_THREAD_INFORMATION*>(reinterpret_cast<const uint8_t*>(&e) + sizeof(nt::ProcessEntry));
            th = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, nt::pid_of(t->ClientId.UniqueThread));
        });
        if (th != nullptr) {
            nt::suspend_count(th, count_now);
            CloseHandle(th);
        }
    }
    check(c, again == 2 && fz.size() == 2 && count_now == 1, "freeze: asked twice, a process is still suspended once (D20)");
    check(c, thaw_one(FrozenRecord{Key{root.pid, root.created + 1}, root}) == Thaw::Gone && held(root) == 1,
          "freeze: a record whose creation time does not match resumes nothing (a reused PID)");
    const int back = fz.thaw(root, "selftest");
    check(c, back == 2 && fz.size() == 0 && held(root) == 0 && held(child) == 0, "freeze: thawing resumes each exactly once, and they run");

    for (const DWORD k : kids)
        if (const HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, k)) {
            TerminateProcess(h, 0);
            WaitForSingleObject(h, 2000);
            CloseHandle(h);
        }
    TerminateProcess(pi.hProcess, 0);
    WaitForSingleObject(pi.hProcess, 2000);
    CloseHandle(pi.hProcess);

    // The listener table: a socket of its own shows this process, and closing it takes it away.
    WSADATA w{};
    WSAStartup(MAKEWORD(2, 2), &w);
    const SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const bool bound = s != INVALID_SOCKET && bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0 && listen(s, 1) == 0;
    std::unordered_set<DWORD> who;
    const bool seen = bound && tcp_listeners(who) && who.count(GetCurrentProcessId()) != 0;
    if (s != INVALID_SOCKET) closesocket(s);
    const bool gone = tcp_listeners(who) && who.count(GetCurrentProcessId()) == 0;
    WSACleanup();
    check(c, seen && gone, "freeze: a process with a listening TCP socket is found by it, and only while it listens (D41)");
}

}  // namespace headroom
