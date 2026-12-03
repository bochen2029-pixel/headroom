// headroom · identity.h — who a process is: whether it can be opened, whether it runs as the
// logged-on user, its full image path, and (only when a rule asks) its command line.
//
// Read once per process and cached by Key. Every process is opened with
// PROCESS_QUERY_LIMITED_INFORMATION and its token with TOKEN_QUERY, and nothing else: this module
// only reads. A process whose creation time no longer matches its Key is treated as not opened,
// so a recycled PID never borrows another process's identity.
#pragma once
#include "snapshot.h"

#include <string>
#include <unordered_map>
#include <vector>

namespace headroom {

struct Identity {
    bool opened = false;     // opened, and its creation time matched
    bool same_user = false;  // its token user is this process's token user (D16)
    std::wstring path;       // full image path; empty when unreadable
    bool cmdline_read = false;
    std::wstring cmdline;    // read on demand, never printed
};

class Identities {
public:
    Identities();
    const Identity& get(const Proc& p);
    const std::wstring& cmdline(const Proc& p);
    void prune(const Table& t);  // forget processes that are gone
    size_t size() const { return map_.size(); }

private:
    bool is_same_user(HANDLE token) const;
    std::unordered_map<Key, Identity, KeyHash> map_;
    std::vector<uint8_t> own_user_;  // this process's TOKEN_USER
};

void selftest_identity(Checks& c);

}  // namespace headroom
