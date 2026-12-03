// headroom · identity.cpp — see identity.h.
#include "identity.h"

#include <iterator>
#include <unordered_set>

#include "nt.h"

namespace headroom {

namespace {

std::vector<uint8_t> token_user(HANDLE token) {
    DWORD len = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &len);
    std::vector<uint8_t> buf(len);
    if (len == 0 || !GetTokenInformation(token, TokenUser, buf.data(), len, &len)) buf.clear();
    return buf;
}

// Opens a process for query only, and only if it is still the process the Key names.
HANDLE open_query(const Key& k) {
    const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, k.pid);
    if (h == nullptr) return nullptr;
    FILETIME cr{}, ex{}, ke{}, us{};
    if (!GetProcessTimes(h, &cr, &ex, &ke, &us) || ft64(cr) != k.created) {
        CloseHandle(h);
        return nullptr;
    }
    return h;
}

}  // namespace

Identities::Identities() {
    HANDLE tok = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        own_user_ = token_user(tok);
        CloseHandle(tok);
    }
}

bool Identities::is_same_user(HANDLE token) const {
    if (own_user_.empty()) return false;
    const std::vector<uint8_t> other = token_user(token);
    if (other.empty()) return false;
    const auto* a = reinterpret_cast<const TOKEN_USER*>(own_user_.data());
    const auto* b = reinterpret_cast<const TOKEN_USER*>(other.data());
    return EqualSid(a->User.Sid, b->User.Sid) != FALSE;
}

const Identity& Identities::get(const Proc& p) {
    const auto it = map_.find(p.key);
    if (it != map_.end()) return it->second;
    Identity id;
    const HANDLE h = open_query(p.key);
    if (h != nullptr) {
        id.opened = true;
        wchar_t buf[2048];
        DWORD n = static_cast<DWORD>(std::size(buf));
        if (QueryFullProcessImageNameW(h, 0, buf, &n)) id.path.assign(buf, n);
        HANDLE tok = nullptr;
        if (OpenProcessToken(h, TOKEN_QUERY, &tok)) {
            id.same_user = is_same_user(tok);
            CloseHandle(tok);
        }
        CloseHandle(h);
    }
    return map_.emplace(p.key, std::move(id)).first->second;
}

const std::wstring& Identities::cmdline(const Proc& p) {
    Identity& id = map_[p.key];
    if (!id.cmdline_read) {
        id.cmdline_read = true;
        const HANDLE h = open_query(p.key);
        if (h != nullptr) {
            nt::command_line(h, id.cmdline);
            CloseHandle(h);
        }
    }
    return id.cmdline;
}

void Identities::prune(const Table& t) {
    std::unordered_set<Key, KeyHash> live;
    live.reserve(t.procs.size());
    for (const Proc& p : t.procs) live.insert(p.key);
    for (auto it = map_.begin(); it != map_.end();) {
        if (live.count(it->first) == 0)
            it = map_.erase(it);
        else
            ++it;
    }
}

void selftest_identity(Checks& c) {
    std::vector<uint8_t> scratch;
    Table t;
    if (!take(t, scratch)) {
        check(c, false, "identity: a live table to read from");
        return;
    }
    Identities ids;
    const int me = t.find(GetCurrentProcessId());
    const Identity* mine = me >= 0 ? &ids.get(t.procs[static_cast<size_t>(me)]) : nullptr;
    check(c, mine != nullptr && mine->opened && mine->same_user, "identity: this process opens, and runs as this user");
    check(c, mine != nullptr && mine->path.size() > 4 && iequals(mine->path.substr(mine->path.size() - 4), L".exe"),
          "identity: this process's image path is readable");
    const int system = t.find(4u);
    check(c, system >= 0 && !ids.get(t.procs[static_cast<size_t>(system)]).same_user,
          "identity: System does not count as this user");
    const int idle = t.find(0u);
    check(c, idle >= 0 && !ids.get(t.procs[static_cast<size_t>(idle)]).opened, "identity: Idle cannot be opened");
    Proc stale = me >= 0 ? t.procs[static_cast<size_t>(me)] : Proc{};
    stale.key.created += 1;  // the same PID, a different process: must not borrow this identity
    check(c, !ids.get(stale).opened, "identity: a PID whose creation time differs is not opened");
}

}  // namespace headroom
