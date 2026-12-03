// headroom · audio.h — which processes are playing or recording right now (spec §5.1): every
// process with an active, non-system audio session, on any active render or capture endpoint.
//
// The session list is enumerated afresh on each read, so sessions created after an earlier read
// are never missed (the gotcha spec §5.1 names). A daemon may switch to notifications later; at
// one read a second, enumerating is cheap enough.
#pragma once
#include "util.h"

#include <vector>

namespace headroom {

class Audio {
public:
    Audio() = default;
    Audio(const Audio&) = delete;
    Audio& operator=(const Audio&) = delete;
    ~Audio() { stop(); }

    bool start();  // initialises COM on the calling thread; call reads from that thread only
    void stop();
    bool active_pids(std::vector<DWORD>& out);  // false when the endpoints cannot be read

private:
    void* enumerator_ = nullptr;  // IMMDeviceEnumerator*, kept out of this header
    bool com_ = false;
};

void selftest_audio(Checks& c);

}  // namespace headroom
