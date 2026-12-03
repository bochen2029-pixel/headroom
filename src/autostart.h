// headroom · autostart.h — `headroom autostart on | off | status`: the daemon at logon (spec §13.1).
//
// A scheduled task, because that is how a program starts at logon with the user's full token and
// no prompt. It exists only if the user ran `headroom autostart on`: nothing else in headroom
// registers it (never as a side effect of another task). The task starts headroomw.exe, the same program linked without a
// console window, with the one word `daemon`; whether that daemon also demotes what it did not
// start is the config's `act`, never a flag frozen into the task.
//   - at this user's logon, with the highest run level, one instance, no time limit;
//   - priority 4: a task's default of 7 would start the governor at Below Normal with low I/O and
//     memory priority, the very triple it hands out (spec §8);
//   - started again, up to three times a minute apart, if it fails.
#pragma once
#include "util.h"

namespace headroom {

int cmd_autostart(int argc, char** argv);
void selftest_autostart(Checks& c);

}  // namespace headroom
