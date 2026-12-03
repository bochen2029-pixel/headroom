// headroom · focus.h — what the user is touching: the foreground window's owner, the
// notification state, idle time, and whether the session is locked (spec §5.1, §7).
//
// Measured on the target machine (spikes/t08_focus): while the session is locked,
// GetForegroundWindow returns NULL on every read, the notification state is QUNS_NOT_PRESENT,
// and the input desktop cannot be opened (error 5). A NULL that lasts two reads with either of
// those signs means locked, which is away (D26); a single NULL is the instant activation changes.
#pragma once
#include "util.h"

namespace headroom {

struct Focus {
    DWORD fg_pid = 0;                  // 0: no foreground window on this read
    bool unwrapped = false;            // the owner was found behind ApplicationFrameHost (UWP)
    int notification = -1;             // QUERY_USER_NOTIFICATION_STATE; -1 unreadable
    DWORD idle_ms = 0;                 // since the last input, this session
    bool input_desktop_default = true; // false when the input desktop is not "Default" or will not open
    DWORD input_desktop_error = 0;
};

Focus read_focus();

class LockTracker {
public:
    bool update(const Focus& f);
    bool locked() const { return locked_; }

private:
    int null_streak_ = 0;
    bool locked_ = false;
};

// Full-screen application or presentation mode: away mode must not drop the fence then.
bool fullscreen_or_presentation(int notification);

void selftest_focus(Checks& c);

}  // namespace headroom
