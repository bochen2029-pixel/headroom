// headroom · run.h — `headroom run -- <command>`: start a command inside the bucket (spec §5.2,
// §13.2).
#pragma once
#include "util.h"

#include <string>

namespace headroom {

// argv[1] is "run". Returns the command's exit code, or the wrapper's own: 1 bad arguments,
// 126 the command could not be started, 127 the command was not found (D31).
int cmd_run(int argc, char** argv);

// Where the command line after the first standalone `--` starts in a raw command line, or npos.
// Tokenizes the way CommandLineToArgvW does, so a `--` inside a quoted argument does not count.
size_t run_tail_offset(const std::wstring& command_line);

void selftest_run(Checks& c);

}  // namespace headroom
