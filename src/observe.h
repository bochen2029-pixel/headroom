// headroom · observe.h — `headroom observe`: the classifier on the live machine, printing what
// headroom would do. It changes nothing.
#pragma once

namespace headroom {

// argv[1] is "observe"; options follow. Returns the process exit code.
int cmd_observe(int argc, char** argv);

}  // namespace headroom
