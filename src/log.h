// headroom · log.h — the enforcement log (invariant 8: every enforcement action is logged with its
// reason). One JSON line per event in <state>\log.jsonl, appended by the daemon and the guard;
// `headroom log` prints it and `headroom why` reads it for one process (spec §14).
//
// Each line is written with one append, so lines from the daemon and the guard never interleave.
// The file rolls over to log.1.jsonl past 8 MB, so it cannot grow without bound.
#pragma once
#include "flatjson.h"

#include <string>

namespace headroom {

std::string iso_now();  // local time with its UTC offset, millisecond resolution

// Appends one event. `l` must not yet have "t" (it is added first).
void log_event(const char* event, Line l);

int cmd_log(int argc, char** argv);
int cmd_why(int argc, char** argv);

void selftest_log(Checks& c);

}  // namespace headroom
