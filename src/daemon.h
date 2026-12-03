// headroom · daemon.h — the governor's process (spec §13.1) and the verbs that talk to it over the
// pipe. The daemon holds the bucket: tree jobs for what `headroom run` starts and, with --act, the
// per-process demotion of what the classifier calls heavy; the guard undoes its work if it dies.
#pragma once

namespace headroom {

int cmd_daemon(int argc, char** argv);
int cmd_guard(int argc, char** argv);
int cmd_status(int argc, char** argv);
int cmd_level(int argc, char** argv);
int cmd_power(int argc, char** argv);  // toggle, pause, resume
int cmd_tag(int argc, char** argv);

}  // namespace headroom
