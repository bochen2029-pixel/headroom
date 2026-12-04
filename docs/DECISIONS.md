# Decisions

Short records of the choices that shape the tool. Change one by adding a record that supersedes
it, not by editing history. D1 to D10 are the seed from spec §16.5, copied unchanged. Records
after that are added as work proceeds; each says who made it and on what evidence.

Things that are still open are not here. They are in [CLAIMS.md](CLAIMS.md) (findings and
proposals) and the owner's question list (kept private).

## From the spec (design conversation, 2026-11-26)

| # | Decision | Reason |
|---|---|---|
| D1 | User-mode only | All needed controls are reachable without a driver; drivers add signing and crash risk |
| D2 | No ML classifier | The question is behavioral and measurable; must work offline and deterministically |
| D3 | Ceilings on the bucket, not reservations | A single-pool reserve is just a smaller machine |
| D4 | Priority and fence together | Priority fixes queueing; the fence covers hyperthread, cache and heat |
| D5 | Knob value = reserved physical cores | Tactile, exact, matches the hardware's granularity |
| D6 | Elevated app in the user session, not a service | Session isolation hides focus, input and UI from services |
| D7 | One job per tree, no shared bucket job | Nesting rules; per-tree focus exemption, pause and accounting |
| D8 | Jobs only for launched or rule-tagged work | Association is permanent; arbitrary apps use jobs themselves |
| D9 | One governor, modular sensors, vramtop separate | One classifier; a read-only viewer should not inherit privileges |
| D10 | Kill off by default | Trust first |

## Scaffold session (2026-11-27)

Made while laying out the repo, before any governing code. All three are cheap to reverse.

### D11 · Build the way the sibling tools build
C++20, MSVC through `build.bat`, `/W4 /WX`, static CRT, OS libraries only, one exe with verbs,
no installer. This takes up the default spec §13.5 offers, and it was checked against the real
repos rather than the README: vramtop and everywho build this way,
which is what lets the VRAM collector be shared as source (the spec's reason). Two local
differences: objects go to `build\` instead of the repo root, and spikes and tests are one
`.cpp` per exe, picked up by wildcard.

### D12 · The manifest is `asInvoker`, always
The same exe is the wrapper, the CLI and the daemon. The wrapper and CLI must run at whatever
level the caller has; the daemon gets its elevation from how it is started. A manifest that
demanded elevation would put a UAC prompt in front of every `headroom run`. Invariant 5
("never elevates anything") is thereby true of the binary, not only of its code paths.

### D13 · The spec stays the one design document
`headroom-spec-draft.md` is where intent lives. The files in `docs/` hold only what it does not:
the claims ledger, the measured machine, prior art on this box, the module map, the roadmap as
a checklist, the lab notebook. When the machine contradicts the spec, the finding goes in
CLAIMS.md first and the spec is amended once the owner accepts it. The scaffold session edited
nothing in the spec.

## Owner (2026-11-27)

Stated by the owner after reading the scaffold session's first report.

### D14 · The earlier governor is not a source
An earlier governor found on the development machine was written by another coding harness, was buggy and did
not work well. Nothing is lifted from it, it is not run, and its logs and README are not
evidence for any claim. It stays in the prior-art notes (kept private) only as a list of failures to
avoid. This reverses the scaffold session's first draft, which had proposed lifting its
collector and helpers.

### D15 · Nothing that can disturb the machine runs without the owner's go-ahead
The machine runs many live sessions. A session working in this repo may build, run
`headroom selftest`, and run experiments classed *quiet*: read-only, or touching only short-lived
processes the experiment started, with negligible load. Everything else waits for the owner to
approve that specific run at a time of their choosing: load generators, anything that suspends,
any priority, affinity or job change on a process the experiment did not start, hotkeys and
hooks, trace sessions, and memory, disk or VRAM pressure. The owner's words were to make sure
nothing done is "live testing that might crash or otherwise interfere"; making that a standing
rule for the repo, and the quiet class, are the scaffold session's reading of it. The classes
are in [`spikes/README.md`](../spikes/README.md).

## Delegated decisions (2026-11-27)

After the quiet half of stage 0, the owner said to proceed "at your own best recommendation for
everything else". The records below are technical calls taken under that delegation, each
resting on a measurement or a documented behaviour. The owner can reverse any of them. The
questions that are the owner's by nature stay open in the owner's question list (kept private):
the name, the licence, the games list, the keyboard, the kill policy, the config format, which
volumes to watch, and whether to pin the resident services. Load tests still wait for a time the
owner picks (D15); a general go-ahead does not override that specific instruction.

These records changed the spec; it is now draft v0.2, with a list of the changes at its end.

### D16 · Never-touch is structural first (P1)
Headroom acts only on processes whose token user is the logged-on user and which run in that
user's session. Everything else is never touched, with no name list needed: on the target
machine that was 140 of 377 processes, all of session 0 included (F8). The named list shrinks to
the user-session plumbing in Appendix A.

### D17 · The probe is a separate Normal-priority process (P2)
`tests/probe.exe`. A thread of the High-class daemon cannot sit at priority 8, so it would
measure the wrong band (F6).

### D18 · Rules match full paths or path patterns (P3)
A bare image name is accepted only for tools whose names nothing else shares. Harness rules
always use a path pattern that survives version bumps, for example
`*\claude-code\*\claude.exe` (F5).

### D19 · Limits survive the daemon (P4)
The guard holds a handle to every tree job, and the journal records each job's name and every
original per-process setting headroom changed. Measured: once a job's last handle closes, it
cannot be reopened by name and its limits cannot be lifted (F14).

### D20 · A suspend ledger (P5)
At most one suspend per process, written to the journal before it happens and undone exactly
once (F15).

### D21 · Tell the agent (P6)
When a wrapped tree was paused or killed, the wrapper says so on stderr as the command returns,
and bucket trees get a hint variable that names `headroom why` (F16).
*As built (0.1.10): the notice on stderr is not built yet; `headroom log` and `headroom why` record pauses and kills.*

### D22 · Compare, then restore (P7)
Headroom restores a setting only if its current value is still the one headroom set. Otherwise
it leaves the value alone and logs that it did (F18).

### D23 · Priority per process and only ever lowered; jobs for membership, accounting and the fence (P8)
Tree jobs carry no priority-class limit by default: measured, such a limit raises members that
were lower and makes `SetPriorityClass` silently do nothing (F19). The class is set per process
on the root and the existing members, and later children inherit it (T2). On each
`NEW_PROCESS` event, a member whose class is above the tree's is lowered to it, and nothing is
ever raised. Jobs keep what they are measured to do well: membership, accounting, the completion
port, the fence and the opt-in caps. Accepted trade-off: a member can set its own class back up;
the event catches new processes and `status` shows the rest.

### D24 · A running Node root is never late-tagged into a job (P9)
Harnesses enter the bucket through `headroom run`. A rule that matches a harness root that is
already running demotes it and its existing descendants per process (§6.5), with no job.
Measured: late-tagging a Node root after its first spawn tied the tree job to its lifetime,
detached children included (F22).

### D25 · The snapshot runs every second; the tick stays at 500 ms (P10)
The full process snapshot runs every second by default; job ports deliver tree membership in
between, and focus and audio are read every tick. Measured: about 18 ms of CPU per snapshot under
load, so about 1.8% of one core, 0.11% of the machine, at one per second (F21). To be measured
again on an idle machine before stage 1's acceptance.

### D26 · Locked is away
A foreground of NULL that lasts two ticks, with the notification state `not_present` or an
input desktop other than `Default`, means the session is locked: away mode applies and nothing
is protected by focus. Audio still protects (F24).

### D27 · A console host that serves a bucket tree belongs to it
The console hosts on the never-touch list (`conhost.exe`, `OpenConsole.exe`) are exempt from it
while they are members of a tree job, which means their console was created for a bucket
process (F20). A console the user's terminal owns is never in a tree job.

### D28 · The catch-all demotes the deepest process that carries the load
For the behaviour rule (§5.4), the tree demoted is rooted at the deepest process whose subtree
sustains the entry threshold and which may itself be demoted (not never-touch, not protected):
the build driver, not the shell, the harness or the desktop app above it. Parallel drivers
become separate trees. Demoting upward would reach processes doing no work, such as a harness's
UI or a terminal; demoting each worker would miss the short-lived ones.

### D29 · Disk thresholds are absolute (provisional)
Warn below 15 GiB free, critical below 5 GiB. No percentage: every volume on the target machine
is well under 10% free, so the spec's 10% would warn from the first tick, for good (F1). Watched by
default: the system volume and any volume that holds a bucket tree's working folder or `TEMP`.
Owner question 12 settles the list.

### D30 · Built for this machine first; the privilege split is kept (provisional)
UAC is off here, so every piece runs elevated (F4). The design keeps the split between the
elevated daemon and a wrapper at the caller's level, and validates callers either way. A machine
with UAC on is tested when owner question 11 says it matters.

### D31 · The wrapper's own failures use 126 and 127
`headroom run` returns the command's exit code, so its own failures need codes a command is
unlikely to mean: 127 when the command is not found, 126 when it could not be started, 1 for bad
arguments, each with one line on stderr. These are the codes POSIX shells and `env` use for the
same two cases. Resolves open design point 3 in `ARCHITECTURE.md`.

### D32 · Fail-open demotes with the full triple, lowered only
With no daemon, the spec's fail-open path runs the command "at Below Normal" (§13.2 step 1).
`headroom run` applies the whole triple of §8 instead (Below Normal CPU, low I/O priority, low
memory priority), because §8 says the three go together. It sets them while the command is
suspended, reads each back and says so on stderr if one did not take. Lowered only (D23): a caller
already at Idle, or at very low I/O or memory priority, keeps that; measured on 2026-11-27 with a
caller at Idle.

### D33 · State lives in %LOCALAPPDATA%\headroom
The journal (and later the log, history and config) live in `%LOCALAPPDATA%\headroom`, per user;
`HEADROOM_STATE` and `HEADROOM_PIPE` override the folder and the pipe name, so tests never touch a
real daemon's state. Nothing in there names a thing to execute (invariant 5). Resolves open design
point 4.

### D34 · A run request names a process the wrapper has just created, or nothing
The daemon adopts a process only if it is a direct child of the caller, both run as this user in
this session, every thread of it is still suspended, it is under 30 s old, and it is not headroom
(the daemon, its guard, or any `headroom.exe`). The first version checked only the parent, and
the smoke test caught it adopting the daemon itself when the daemon's own parent asked. "Every
thread suspended" is read from the process snapshot's thread records (state Waiting, reason
Suspended), so it costs nothing extra.

*Amended 2026-11-27.* The age is measured with the precise clock and never by an unsigned
subtraction: the coarse clock can read earlier than a fresh creation time, and the wrapped age
refused 7 to 10 handshakes in 40 (F27). "Every thread suspended" is backed by each thread's
suspend count where the thread records do not already settle it. Each check refuses with its own
reason, and the log keeps the root's age and both views of "suspended".

### D35 · The daemon hands the guard its own handle to every tree job
At adoption the daemon duplicates the job handle into the guard and records its value in the
journal; the guard checks it is the tree's job (the tree's root is a member) before using it and
opens by name only as a fallback. Without that, a tree adopted less than one guard poll (200 ms)
before a crash would have had no handle left anywhere, and a job without a handle cannot be
reached (F14). This is how D19 is carried out.

*Amended 2026-11-27.* The daemon owns the handles it gives the guard. It gives one **before** the
tree's process is put in the job and writes the journal with it at that moment, so there is no
instant at which a fenced process sits in a job only the daemon can reach. It closes the guard's
handle (`DUPLICATE_CLOSE_SOURCE`) once the journal no longer lists the tree, never before, so a
listed value is always open in the guard and cannot have been reused for another job. The guard
never closes a handle it was given; it opens jobs by name only while the journal lists none of its
own for them, and once it does, it blocks on the daemon's process handle with no polling.
Measured before: the guard kept one handle per ended tree (+28 after 30 short trees) and read the
journal every 200 ms (0.17% of one core). After: +0, and 0% of one core. A successful adoption now
writes the journal once instead of twice.

### D36 · The enforcement log is JSON lines, appended by the daemon and the guard
Invariant 8, carried out: `<state>\log.jsonl`, one flat JSON object per line with `t` (local time
with its UTC offset, to the millisecond), `event`, the fields that name what was acted on (`pid`,
`root`, `job`, `image`, `client`) and `why`. Each line is one `FILE_APPEND_DATA` write, so the
daemon and the guard never interleave; past 8 MB it rolls to `log.1.jsonl`, one generation kept.
Refusals are logged as well as actions, because "why did the daemon not take my command" is the
first question a fail-open run raises. `headroom log` and `headroom why` read it; `why` matches a
PID against `pid` and `root`, or an image name against `image`. The format is the same flat JSON
as the journal and the pipe (`src/flatjson.h`), so one parser reads all three.

### D37 · The daemon watches its guard and replaces one that dies
Resolves open design point 5. Each tick the daemon checks the guard's process handle. When the
guard has exited, the daemon starts a new one, duplicates every tree job's handle into it, and
writes the journal with the new guard's PID (`guard_pid`). A guard trusts the handle values in
the journal only when `guard_pid` is its own; until then it opens the jobs by name, which works
because the living daemon holds them. The old guard's process handle is closed only after the
new guard exists, so the new one cannot be given the old PID. A guard that keeps dying is retried
after 1, 2, 4 ... 60 s and logged each time, so a broken guard cannot make the daemon flap
(invariant 9).

### D38 · The knob keeps the first cores for the user
T4b settled, the other way from spec §7's draft. With an arithmetic burner, reserving the first or
the last cores made no difference. With a burner that streams memory, the realistic bucket load,
it made a large one: at level 2 a 55 ms piece of foreground work took 56 ms at the median and
61 ms at p95 with the first cores kept free, against 78 to 79 ms and 146 to 171 ms with the last,
in three rounds of each (`masks-l2-cache.txt`). The probe recorded why: a waking thread here
starts on the low-numbered processors; with those busy it runs beside a streaming sibling until
the scheduler moves it to a free core, mid-burst, in about 88% of bursts. So the bucket is fenced
off the first cores: level 2 is `0xFFF0`, not `0x0FFF`. The first core takes the most interrupts
(26 to 30% of them), but that costs a few tenths of a percent of its time. `kReserveLast` in
`src/topology.h` holds the choice; `reserve = last` stays available for the config.

*A first version of this record, written an hour earlier from the arithmetic burner alone, kept
the last cores, reading the interrupt figures as a reason to keep the user on the quieter cores.
The memory burner reversed it before it was committed (lab notebook).*

### D39 · The default level stays 2
T7's question was the default level and whether level 0 is enough. Against an arithmetic burner,
level 0 is enough: wakeups beat idle and a 55 ms piece of foreground work lost 1%. Against a burner
that streams memory, which is what compilers, linkers and test runners do, level 0 left that work
2.2 to 2.8 times slower than idle at p95 while protecting wakeups completely, and level 2 with the
first cores kept brought it to 1.23 times (T7f), against 3.57 times for the same load unmanaged.
Level 2 keeps a quarter of the machine from the bucket: with the arithmetic burner the machine
measured 76 to 77% busy at level 2 against 100% at level 0. Levels
3 and 4 were only measured with the last cores kept, where they gave no gain at the median over
level 2; with the first cores kept there is little left to gain. So 2 stays the default, and the
knob is there for the user who wants more.

### D40 · Harness sessions enter the bucket by rule, not by alias (owner question 3)
*Decided under the owner's delegation of 2026-11-27 ("both, or write your own best
recommendation"); provisional, the owner can reverse it.* On this machine every live Claude Code
session was started by the Claude desktop app: `bash.exe` ← the CLI `claude.exe`
(`…\claude-code\2.1.321\…`) ← the desktop app's `Claude.exe` ← `explorer.exe`. There is no shell
and no launch command to alias, so §5.2's "alias the harness launch command" does not apply.
Sessions enter by rule (§5.3, D18): the pattern `*\claude-code\*\claude.exe` marks each session
process, and what it launches is bucketed per process (D24: a running harness root is never put
in a job), exactly the rule trees `headroom observe` shows (F25). The session process itself
keeps its priority: it is the agent loop, mostly waiting on the network, and demoting it would
slow every turn the agent takes for little CPU saved. A new tool shell runs at Normal until the
snapshot first sees it, about a second at most (T10); what it starts inherits the demotion at
birth (T2). `headroom run` stays the way into a job for work started from a shell.

### D41 · Resident services are not pinned; servers are never paused (owner question 10)
*Decided under the same delegation; provisional.* The resident services (a local model server, the `node.exe` listeners and two of the owner's own
background tools) are servers:
other processes wait on them. T9 measured what a pause does there: the clients of a paused server
timed out once per pause, while a paused worker or client lost nothing. Demotion is a different
matter: Below Normal, low I/O and memory priority and the fence only slow a process, and the ones
waiting on these services are background agents, not the user's foreground, which stays
protected either way. So: (1) nothing is pinned by default, and a resident service that turns
into heavy background load (Everything rebuilding its index, F10) is demoted by the behavior rule
like any other tree; (2) a process holding a listening TCP socket is never paused, found
structurally (`GetExtendedTcpTable`), not by name; (3) kill stays off, as the earlier governor's record with
these very processes argues (it killed Everything 17 times). Pinning a service is the owner's
call, per process, through `tag` or the config. Whether a session's MCP servers yield with its
builds stays question 16; that they are never paused follows from this record.

### D42 · Acting on processes headroom did not start is opt-in, and tests scope it
Stage 1b's actuator (`src/act.cpp`) demotes, per process, every tree the classifier calls heavy by
rule or behavior: the harness tool trees of D40 and heavy background work. On this machine that
means the operator's live sessions, so the daemon does it only when started with `--act`; without
it, the daemon governs only what `headroom run` starts, as before. Turning `--act` on for the real
sessions is the operator's call, not a side effect of a test. Tests use
`--act-only-under PID[,PID]`: only processes descended from those roots, identified by PID and
creation time, are ever acted on, and stand-ins are started through a parent that exits at once so
no real session is their ancestor. `--behavior-busy-min` lowers the behavior rule's machine-busy
threshold for tests only. Three rules carry the safety: settings are only lowered and the affinity
only narrowed (D23); a child that inherited a demotion is recorded with its parent's original, so
a release cannot "restore" the demotion; and the journal holds each demoted process (`"kind":
"process"`) before the change, so the guard and the next daemon can put it back. Measured on
stand-ins: demotion on the first tick, the behavior rule in 3.9 s, release after 15 s calm while
running, the guard's restore in 226 ms, and 23 real-session processes unchanged.

### D43 · No kernel process trace in stage 1; the snapshot stays at one second
T10's open half asked whether process starts should come from an ETW session instead of the
snapshot's diff. The fleet test (F33, F34) answers for stage 1: with sixteen sessions whose
compilers start within milliseconds of their shells, 2 to 5% of compiler samples ran un-demoted
and foreground work was no worse for it. A real-time kernel trace is a system-wide session that
can leak, lag by seconds and needs its own recovery story, for a gap that does not show. T10's
ETW half stays unrun; it comes back only if a workload of sub-second calls is ever shown to hurt.

### D44 · The config is a TOML subset the user owns; headroom never rewrites it (owner question 8)
*Decided under the owner's delegation; provisional.* `%LOCALAPPDATA%\headroom\headroom.toml`, the
format spec Appendix A sketches, parsed by a subset written here (`src/config.cpp`: tables, arrays
of tables, strings, numbers, booleans, arrays, inline tables; no dependency). Read at start and
again when the file changes. A file that does not parse or holds a value out of range is refused
as a whole, with the line number, and the settings in force stay; unknown keys are warnings.
Any `[[rule]]` in the file replaces the built-in rules. headroom never writes this file (as built, one exception: `headroom config --init`, and the tray's "Open the config" when there is no file yet, write the default file; nothing ever rewrites one): the
knob's position and the on/off state persist in the journal (the config only gives their first
values, and a later edit of `level` or `enabled` applies as a turn of the knob), and rules made
with `headroom tag --remember` go to `remembered.toml` beside it, read after it. `headroom config`
prints the settings in force; `--init` writes the commented default file; `--check` validates.

### D45 · A process in the bucket may not change its own governance
The pipe is open to every process of the user, and the bucket is full of agents that would like
their builds faster. So the operations that change governance (`level`, `toggle`, `pause`,
`resume`, `tag`, `daemon --stop`) are refused when the caller, or anything above it, is a member
of a tree job or a process headroom demoted; reading (`status`, `why`, `log`) and `run` stay open.
The refusal is logged and names the ways that remain: the tray and hotkeys, a terminal outside the
bucket, or `bucket_may_control = true` in the config, which is the user's file and so the user's
word. Not a security boundary (the same user can kill the daemon); a guard against the helpful
agent that finds itself demoted and "fixes" it.
*Known limits, from the review of the suspend and config code (finding 5):* the config file and `remembered.toml`
are writable by everything the user runs, so a bucket process can set `act`, `enabled` or
`bucket_may_control` there; a reload that changes one of them is logged with what changed, and a
change of `act` or `bucket_may_control` shows the flyout. Lineage is by parent, so a process
re-parented through a scheduled task or WMI is outside its tree: neither demoted nor refused. The
check itself fails closed: when the process table cannot be read, the caller counts as inside.

### D46 · `pause` and `resume`: the governor without an argument, a tree with one
Appendix B lists `toggle | pause | resume` and §6.7 says what off means; §15 needs a paused tree
in stage 1. Both are served: with no argument the three verbs turn the governor (off: everything
suspended resumed, every demoted process put back, every tree's limits lifted, the trees kept so
the limits return when it is on again; a tree started meanwhile is held in a job with no limits).
With a PID, `pause` suspends the tree `headroom run` started that holds it and `resume PID | --all`
lets it go on. Suspension goes through one ledger (`src/freeze.cpp`, D20): each process at most
once, its key in the journal before the call, resumed once by the daemon, the guard or the next
daemon. Refused: a tree that owns the foreground or audio (invariant 1), a tree with a process
holding a listening TCP socket (D41, found with `GetExtendedTcpTable`), the caller's own tree. A
paused tree the user turns to is resumed (a suspension is a limit, §6.6). Rule and behavior trees
are paused by stage 2's ladder, not by hand. `headroom daemon --stop` asks for a clean exit.

### D47 · The tray, the flyout and the hotkeys: one daemon owns them, and they are the user's own hands
Spec §14, built as a thread of the daemon (`src/ui.cpp`). The choices in it:
- **One owner.** A tray icon and system-wide hotkeys exist once per desktop, so the daemon on the
  default pipe has them and a daemon on any other pipe (every test) has none, unless `--ui`;
  `--no-ui` turns them off. A hotkey that cannot be registered is logged and shown in `status --json` (as built, not in the text form of `status`),
  and the daemon runs on.
- **A burst is one change.** Every knob detent still in the queue is taken with the first and the
  steps are applied in order, stopping at the ends as a knob does (`turned()`): twenty turns are
  one move of the fence and one journal write.
- **The flyout** shows on every knob turn (also one that stopped at an end: it is the knob's
  position), on off and on, on a tree paused or resumed, on a tag and on a refused config. Not on
  demotions, and never over a fullscreen game or a presentation.
- **Not a pipe client.** The tray and the hotkeys are the user's hands, so D45's question does not
  arise for them. The menu's "treat as heavy" and "never demote" tag one process and its
  descendants; "remember" is a checkbox beside them.
- **Nothing is opened with the daemon's token** (invariant 5). The log and the config open in
  Notepad started through the desktop shell (`IShellDispatch2`, reached from Explorer's desktop
  view), so the process is Explorer's child with the user's ordinary token. With no shell,
  nothing opens.
- **The icon is drawn, not shipped:** a disc in the state's color with the level on it (green:
  something is in the bucket; slate: empty; gray ring: off; amber `!`: needs a look).
  `headroom ui --preview FILE.png` draws every state without a daemon; `headroom ui
  --check-hotkeys` registers and releases each configured hotkey (T5).
- **The default binding stands** (measured, T5): `Ctrl+Alt+VolumeUp`, `VolumeDown` and
  `VolumeMute` can be registered, a real press turns the knob, and the volume does not move. So
  the bare knob stays the volume and the knob with Ctrl+Alt held is headroom's, as §14 preferred.

### D48 · Autostart is a scheduled task that only `headroom autostart on` creates
The daemon starts at logon through a scheduled task (`src/autostart.cpp`, the Task Scheduler's
COM interface, no `schtasks.exe`): this user's logon, highest run level, one instance, no time
limit, started again up to three times a minute apart if it fails, and **priority 4**: a task's
default priority 7 starts its process at Below Normal with low I/O and memory priority, the triple
headroom hands out, and a governor must not begin there. The task runs `headroomw.exe daemon`:
the same objects linked for the Windows subsystem, so no console window opens at logon. Nothing is
frozen into the task: whether the daemon also demotes what it did not start is `act` in the
config. Only this verb registers or removes the task (never as a side effect of another task); `--name` and `--disabled`
exist so a test can register a task that never runs, under a name of its own, and remove it.

### D49 · The probe stays a separate program until something in the product reads it
The spec's stage 1 scope names the probe, and D17 made it a separate Normal-priority process. It
is `tests/probe.exe`, and every latency number in this repo came from it. A `headroom probe` verb
and a readout in the daemon would have exactly one reader, stage 4's closed loop, so they are
built with it. A `[probe]` key the config carried for a few hours is gone: a setting that does
nothing is a false statement in the user's file.

### D50 · No journal entry, no restriction; nothing is taken on while stopping
From the helper session's review of the suspend and config code (findings 1 and 2). The
journal is what lets a guard or the next daemon undo headroom's work, so a journal write that
precedes a restricting action now gates it. If the journal cannot be written (a full disk is the
likely cause, and the very case in which stage 2 will want to pause): nothing is suspended (the
round's processes leave the ledger again), nothing is demoted (the plan is dropped and made again
the next second), no tree is adopted (the wrapper runs the command on its own, demoted), and a
daemon whose first journal write fails does not start. A write that follows a release is best
effort: a stale record names something already put back, and restoring compares first (D22). The
daemon says once that the journal failed and once that it works again: in the log, in `status`
and on the tray. And once the final restore has begun, every request but a status read is
refused: what it did would be done under a journal already marked clean, and would stay done.

### D51 · One daemon per state folder, one restorer at a time, and no suspended process forgotten
Findings 3 and 7 of the same review. The single-instance mutex was per pipe name and the journal
per state folder, so a daemon on another pipe took a live daemon's journal for a crashed one's
and undid its work under it: there is now a second mutex, named by the state folder. A daemon
started while the dead daemon's guard is still restoring waits for that guard (the journal
carries the guard's creation time) and reads what it left; the guard, for its part, touches only
a journal that still names its own daemon. A process that is there, suspended, and will not
resume is never dropped: its record stays in the ledger and the journal, a clean exit is then not
marked clean, and whoever comes next (a later thaw, the guard, the next daemon) tries again.

### D52 · The emergency blow: scheduled after stage 2, with an exemption list the owner can clear
*The owner's decision, 2026-12-02*: build it right after stage 2; the helper session may help; "for
the test, [the Claude desktop app] should probably survive. You can have an exemption list ... For
the real thing, I would just clear the list if I want." What follows from it, decided here and
provisional:
- **What it ends** is structural, like D16: processes of this user, in this session, that can be
  opened. Never headroom itself, and never the desktop (the shell, the input stack, the hosts of
  per-user services, console hosts): that list is in the code and is not the owner's to clear,
  because without it there is no desktop to come back to. WSL's machine is in another session,
  so WSL is a step of its own (`wsl = true`: `wsl --shutdown`, F37).
- **The exemption list** is `[blow] keep` in the config: programs by image name, or by path
  pattern when the entry has a separator. It starts with the Claude desktop app and its sessions,
  and may be emptied. It names programs, not trees: what a kept program started is ended unless
  it is listed too, so with the default list the sessions survive and whatever they were running
  does not.
- **`headroom blow --list`** shows what would go and what would stay, with the memory each holds,
  and ends nothing. It is built (0.1.2, `src/blow.cpp`) so the list can be chosen with open eyes.
- **Firing** comes after stage 2: every target suspended first where the journal can be written
  (D50), ended in any case, in passes until none is left; launched trees through their jobs. By
  the owner's hands only (tray, hotkey; a CLI form is refused to anything in the bucket or under
  a harness session). Never by the ladder: invariant 7 stands.
- **Tests fire it only inside a scope** (`BlowRules::scope`: what descends from stand-ins), and a
  daemon that is not on the default pipe will refuse to fire without one.
Still the owner's: the arming gesture, and whether anything is started again afterwards.
(Both answered the same evening: D53.)

### D53 · The blow's controls: a button with one confirmation, a hotkey the owner binds, a restart list
*The owner's answers, 2026-12-02* (owner questions 18 and 19), and what follows from them:
- **A button that says EMERGENCY BLOW**, "where you can click on it", with "a single confirm, and
  then that's it". headroom has no window of its own, so it gets a small panel that opens from
  the tray icon: the flyout's two lines and, under them, the red button; a click turns it into
  BLOW NOW and Cancel in the same place. The same entry sits in the tray's right-click menu.
  `[blow] button` shows or hides it and `[blow] confirm` is the one confirmation. The confirmation
  is drawn by headroom's own high-priority UI thread, not by a system dialog, so it appears on a
  machine that is struggling. `headroom ui --preview` draws the panel (0.1.3); the window and its
  clicks come with the firing, after stage 2.
- **The hotkey is the owner's to bind**, "arbitrarily set and reset": `[hotkeys] blow`, unbound
  (`"none"`) until they bind it, in the config that is read again whenever it changes. Its second
  press within two seconds is the confirmation. The key names grew for it: Backspace, Delete,
  Escape, Tab, Enter.
- **Afterwards nothing is started, unless the owner lists it**: `[blow] restart`, a list like the
  exemption list, empty to begin with: programs or shortcuts by full path, opened as a
  double-click would open them. They are started through the desktop shell, as Explorer's
  children with the user's ordinary token, never by the elevated daemon itself (invariant 5).
- Nothing about the blow is hard-coded that the owner might want otherwise, except the desktop
  itself: what survives, what comes back, the key, the button and the confirmation are settings.
- *Confirmed by the owner from the picture (2026-12-02, 21:40):* the button is right where it is
  drawn, in the panel that opens from the tray icon, and two clicks to reach it are fine. No
  separate button on the desktop. With the confirmation on, that is three clicks in all: the
  icon, EMERGENCY BLOW, BLOW NOW.

### D54 · The blow's engine: suspend first under the journal, three interlocks, never a critical process
Built ahead of the daemon's part of it (`src/blow.cpp`, `blow_fire`), because it is the part that
can do harm and so the part to get right and reviewed first.
- **Suspend, then end, then read again.** Each pass reads the process table, plans, suspends every
  process it is about to end and then ends them; it stops when a reading finds none left, or
  after four passes. Suspending first stops the load at once and leaves nothing running that
  could start a replacement. What it suspends goes through the ledger and the journal first, like
  every suspension (D20), by PID and creation time (`Freezer::freeze_exact`): a PID that has
  passed to another process is left alone. With no journal, or one that cannot be written, it
  suspends nothing and ends them all the same (D50). Whatever could not be ended is resumed, and
  named in the log; nothing is left frozen.
- **Three interlocks for a scoped blow**, each enough alone: the extent is said outright and an
  empty scope is refused, never read as "everything"; every process the plan names is checked a
  second way, by walking up from it to a scope root, and one disagreement stops the blow before
  anything is touched; and a limit on how many processes the first reading may name.
- **Never a process Windows marks critical** (`IsProcessCritical`): ending one stops the machine,
  which is the opposite of what the blow is for. Never one whose program cannot be read, either:
  what it is cannot be known (protected processes; Defender's helper in the user's session here).
- **`headroom blow --fire --only-under PID[,PID]`** ends those trees in the command's own process:
  no daemon is asked and there is no guard, so nothing is suspended first (invariant 2). It is
  the "end one tree" of stage 2b, and what tests fire. It gives nothing `taskkill /T` does not,
  and it refuses what is likely a mistake: the desktop or headroom as a root, a root the command
  itself runs under, and a tree of more than `--max` processes (64 unless given). The exemption
  list does not apply to a tree named by hand. Each process it ends exits with code 0xB10.
- **The whole session cannot be fired by this build.** That comes with the daemon (the tray and
  the hotkey), after stage 2, and after another reader has gone through this file.

### D55 · What the helper's review of the blow changed
Twenty-two points, written before the engine existed; most were right. Taken, in `src/blow.cpp`:
- **A kept program keeps the terminal it runs in** (`Fate::Hosting`). A terminal holds the
  pseudoconsole of what runs inside it, so ending Windows Terminal ends a kept program in one of
  its tabs. Whatever stands above a kept program (on the list, headroom itself, or a tool at work)
  and has a console host among its own children is kept.
- **Tools that must not be cut off** (`Fate::Working`): disk and image tools, Windows servicing
  and installers, fan controllers. What they leave half done is worse than lost work. A firmware
  updater belongs here and cannot be known by name: `[blow] keep` is where the owner names one.
  Virtual machines are not in the class: ending one is a power cut for its guest, and it is
  often what holds the memory; WSL has its own step.
- **The desktop is a name and a place.** A desktop image must run from the Windows folder (or be
  Windows Terminal's own console host); a program that borrows `svchost.exe` as its name from
  another folder is ended. What the shell's own panes started (the search pane's and the Start
  menu's WebView2 processes) is part of the desktop. The accessibility tools are on the list.
- **The engine.** It never suspends what it cannot open with the right to end. With less than
  512 MiB of commit free it suspends nothing: a daemon that failed to allocate mid-blow would
  leave hundreds of processes frozen, and its guard might fail the same way. Running out of
  memory part-way stops the blow and resumes what it suspended. A process whose parent was a
  target this blow ended, started while that target lived, joins the scope (an orphan has no
  living parent to be found under). The whole session is refused from session 0.
- **`--list` says more**: the desktop's memory and its three largest, since the cause may be on
  the list that never goes; how many processes the kept programs would lose (their tools, shells
  and servers); what is spared as hosting or at work.
Left for the daemon's part: letting go of the console before firing; a line in the flyout about
locks left behind; whether the hotkey's two seconds hold on a struggling machine (untested). Not
taken: the user's own processes in session 0 stay out of reach (D16), by design.

### D56 · The tray icon is a letterform on a disc, and idle is light
The owner, 2026-12-02: the icon in the tray is what they will see most of the time, and it must
look as good as the rest. The first icon drew its digit from a 3 by 5 pattern of blocks, which at
36 pixels (this display, at 225%) looked like a calculator. Now (`icon_pixels`, `glyph_coverage`
in `src/ui.cpp`): the digit is Segoe UI Bold, drawn eight times too large and averaged down, so
its edges are smooth at 16, 24 and 36 pixels alike, and centred by its own ink; the disc is a
shade lighter at the top and has a slightly darker rim, for definition on a dark taskbar and a
light one. Idle is a light disc with a dark digit: the flyout's slate was lost on the owner's
navy taskbar. Green: something is being held back; light: on and idle; a gray ring with a dash:
off; amber with `!`: needs a look. `headroom ui --icon FILE.png SIZE [LEVEL] [idle|off|alert]`
writes one icon with its transparency.
Windows 11 puts every new tray icon behind the "hidden icons" arrow (F40): the owner drags it out
once, or turns it on under Settings, Personalisation, Taskbar, Other system tray icons. headroom
does not promote itself: that is a registry write nobody documented.

### D57 · The name is Headroom; it is published like Tape; the first release is 0.2.0
*The owner's decisions, 2026-12-02, about 23:45 and at 23:52*.
The tool is published as a public, MIT-licensed repository `headroom` under the owner's
account, patterned on their repository `tape`, and gets an entry after Tape on their site with a
page of its own that features, among the rest, the emergency blow with its screenshot. The
repository and the page go up first; the first packaged release comes with 0.2.0, when stage 2 is
merged and has passed under real pressure. What is published is a cleaned copy with a history of
its own: this working repository's notebook (the lab notebook, the machine, the owner's questions, the
reviews, the raw runs, the session rules) stays private, and the public tree is rebuilt from a
commit by a written procedure, so that each release is cleansed the same way. The page and the
README say what is built and what is not, with measured numbers and their conditions.

### D58 · Stage 2 is merged with its limits written down
Merged on 2026-12-03 as 0.1.8 after two independent reviews (the review of stage 2,
the review of stage 2's fixes). The numbers the helper chose where the spec gives none (the exit factor
of 1.10 held 5 s, the commit thresholds, one pause per 3 s and one resume per 10 s, the back-off,
1 MiB/s as "writing") are in the stage 2 notes (kept private) and stand as provisional until the pressure tests
have run. What is known and not fixed, each a choice to revisit:
- **The daemon trims and suspends while it holds its lock** (the other half of finding 5), so the
  pipe, the tray and the hotkeys stall for as long as that takes; unmeasured. A wrapper no longer
  takes that silence for an open gate, but its first ping is a single 500 ms try: a command that
  arrives in such a moment starts at once, demoted, in no job.
- **A shortage of commit**: suspending frees no commit, so if the bucket holds it, pausing stops
  the growth and nothing more; the ladder then only warns, with no time bound. Getting commit
  back means ending something: the ladder never does (invariant 7); "end one tree" and the
  emergency blow are the user's (stage 2b). How long a paused tree may wait is owner question 6.
- **The back-off never decays**: after a burst of pauses each remaining tree can wait 320 s.
- **A coding session's MCP servers** that talk over stdio hold no listening socket, so D41 does
  not see them and the ladder may pause them (finding 11; owner question 16).
- **A harness started through `headroom run`** is a launched tree and would be paused whole.
- **Watched volumes** are the system volume and the daemon's TEMP unless `[disk] volumes` says
  otherwise; a bucket tree's own working folder is not looked up.
- **`PipeServer::unstick`** does not run once the main loop has ended: a client stalled at that
  moment holds up the daemon's exit (everything has been restored by then).
- **Quiet tests read the machine's real memory** (F41): to be given scripted readings.

### D59 · The pause is too slow by the design's own numbers; cut the latency, keep the 5 s
From F42. The acceptance item stays as written (an eater cannot hold available memory below half
the margin for more than 5 s) and is not met: 8.0 s. It is not relaxed to fit the result, because
the result shows what the number protects against: from the pause line an eater at 1 GiB/s has
four seconds to zero, and the ladder took five to decide. What changes, in this order, each
measured again with `tests/pressure.ps1` and with a faster eater:
1. **Read memory at the daemon's tick, not with the process snapshot.** Two counters cost
   nothing, and waiting up to a second to see a crossing and up to another to act on it is two of
   the five seconds.
2. **Pause on the rate, not only on the clock.** The 3 s hold is the guard against pausing on a
   dip (invariant 9), and it is right for a value that sits below the line. A value that is below
   the line and still falling fast enough to reach zero within the hold has nothing left to wait
   for: the pause is due at once. The hold stays for everything else.
3. If it is still short after both: the per-tree commit cap, which the falsifier names, from
   opt-in to default for launched trees.
Provisional, taken under the owner's delegation; the helper wrote the ladder and makes the
change, and a reader who did not write it checks it, as before. 0.2.0 waits for this item.

### D60 · The blow holds one handle per target, from first sight to the end
From the helper session's second look at the engine (the review of the blow's engine), which found
that a process the blow had suspended could become unreachable: it was suspended through one
handle, ended through a second opened later by PID, and resumed through a third, and an open that
failed for want of resources (the very state the blow is for) left it suspended with nothing that
would try again. Now:
- **Each target is opened once**, when it is first seen, with every right the blow needs, and its
  creation time is checked on that handle. It is suspended (`Freezer::freeze_held`, new: the
  ledger and the journal first, as ever, through the caller's handles), ended and, if it could not
  be ended, resumed through that same handle, which is held until the blow is over. While it is
  held the system cannot hand the PID to another process. The last loop, which resumes and closes,
  neither allocates nor opens anything; the ledger's own thaw stays behind it as a second try, and
  whatever still fails stays listed for off, exit and the guard.
- **The limit counts every process named, over every pass**, not the first reading only: above it
  at the first reading nothing is touched, and above it later the blow stops where it is.
- **Orphans are kept apart from the scope's roots**: an orphan taken in by its dead parent no
  longer becomes a root of its own, and `orphan_of` is strict at both ends of the parent's life. A
  target found gone by itself has its exit noted too, so that what it started in its last moments
  is still found.
- **A parent must have been created strictly before its child** (`link` in `snapshot.cpp`): one
  created at the same instant is no parent. It closes the one road by which the two scope checks,
  which read the same links, could both be wrong together.
- **The report says who still holds a survivor**: one that another pause of headroom's holds (the
  memory ladder's, `headroom pause`) is said to be still paused, not to run on; and a late reason
  to stop, found by the last reading, is no longer lost.
Left as they are: the blow's ledger group still shows as a paused tree if anything is left in it
(the review's 6); a process that exits by itself with the blow's exit code counts as ended by it
(8); the scoped form is `taskkill /T` with refusals, open to any caller (9), and ROADMAP's
"cannot be fired from the bucket" is about the whole-session blow.

### D61 · The emergency blow is fired by hand, from the tray panel only
Stage 2b's wiring (0.1.10). The engine is D54 and D60; this is who reaches it. Six reviews by
readers who did not write it came first: the review of the blow's wiring, which stopped the first version;
the review of the wiring's fixes; the final review of the blow; the review of the final fixes;
the review of the panel check; and the review of the hold, of the design as merged.
- **Only a press and hold fires a blow of the whole session.** The tray panel opens from a click
  on the tray icon or from the tray's menu; its EMERGENCY BLOW button turns into BLOW NOW and
  Cancel in place. BLOW NOW fires only when a pointing device's button is pressed on it, held for a
  second, and released on it (with `[blow] confirm = false`, the same on EMERGENCY BLOW). The press
  and the release must both come from the hardware (`GetCurrentInputMessageSource`); the press must
  come a double-click's time (600 ms or more) after the button was drawn; the hold is measured by
  the two messages' own times, so a late UI thread changes nothing. A click, a double-click,
  clicks queued while the UI thread was busy, a posted or sent message, a synthesized keystroke, a
  script: none of them fires it; posted and sent presses were tried and refused. Cancel closes the
  panel. One documented exception stands: input injected by a UIAccess program counts as hardware,
  and only a deliberate actor gets there.
- **The hotkey and the command line only ask the question.** `[hotkeys] blow` (unbound until the
  owner binds it; no auto-repeat) and `headroom blow --fire --yes` open the panel at its question,
  and a human answers it. The question closes by itself after 15 s; asking again while it shows
  changes nothing. The first design fired on the hotkey's second press. A review showed that a
  script's injected keystrokes pass any check of the keys' state, and that on a machine slow
  enough to need the blow a real quick tap can be read after the key is up and be dropped
  (the review of the wiring's fixes, C). A mouse press's hardware origin and its time travel with its
  message, however late it is read. The owner's view, 2026-12-03: a program that can post to the daemon's window
  already runs as the user and could end the programs itself, so this is not about attackers; it
  is about accidents, since agents script and test on this machine, and one of these very tests
  posted exactly such a message.
- **Why press and hold.** The reviews of the click logic kept finding new ways for clicks to slip
  through: a quick double-click answering a question never drawn, a stray click or a slow stray
  double-click on a panel that had opened uninvited (from an agent's `--fire --yes`, say), Cancel
  leading back to an armed state (the final review of the blow, the review of the final fixes,
  the review of the panel check). Two rounds of patches each opened new edge cases. A second's hold
  on the red button is deliberate by any measure, whoever opened the panel, and closes the class.
- **Refused:** a daemon that is not on the default pipe (a test's) never fires a whole session, at
  the fire itself; `--fire --yes` from a caller under a coding-harness session, from another
  session, or where there is no tray or no button; a press while the daemon is stopping; a second
  blow within 10 s of the last. Each refusal is logged with its reason.
- **What survives** besides the plan's own keep (the desktop, headroom, the exemption list): the
  daemon's guard, and every process attached to the daemon's console.
- **After a blow of the whole session**, on a thread of its own once the daemon's lock is let go:
  WSL is asked to shut down (`[blow] wsl`) and the restart list is opened, both through Explorer
  with the user's ordinary token (invariant 5); the daemon's exit waits up to 5 s for that thread
  and logs what was cut. Alt+F4 on the panel only hides it.
- **The scoped form through the daemon** (`headroom blow --fire --only-under PID --daemon`) ends
  trees with the daemon's rights, so only for a caller in its session whose token is at least as
  trusted as the daemon's; anyone else uses the in-process form.
Not testable by a script, so not tested: a hardware press and hold (and with it the fire itself),
a real blow of the whole session, the WSL step. The owner can try the panel by hand, safely, in
`headroom ui --demo 60`, whose button ends nothing. Tested (`tests/blow.ps1`, `tests/ui.ps1`):
the refusals, that posted and sent keys, clicks and presses held past the second fire nothing, and
that a scoped blow through the daemon suspends first.

### D62 · The hold shows its progress; firing does not change
The owner's idea after their hand test of D61 (2026-12-03 21:58), as many sites do it: while BLOW
NOW is held, a darker red sweeps across it from the left over the second, and when it is full the
label reads LET GO TO BLOW. Off the button it shows no fill and reads BLOW NOW, since letting go
there fires nothing; back on it, the fill shows the time since the press. Letting go, losing the
capture, hiding the panel or Cancel empties it at once. The fill is a picture of the clock, not
the clock: on a machine slow enough to need the blow it can freeze while the press's own time runs
on, so the way to back out is to let go before a second or to slide off the button, never "before
it fills" (the review of the fill). A press inside the guard, which does not
count, shows no fill. Firing is exactly D61's: on the release, decided by `hold_fires`; the fill's
timer only paints. Before it, nothing showed while the button was held, so a person could not tell
when the second was up (the owner asked "is that one real second?"; the last review of D61 had
noted the same gap). `headroom ui --preview` draws the question held at 60% and full.

### D63 · 0.2.0 is the first release: a zip and the guide, built from the public copy
Stage 2's acceptance list is met (F43, F44, F45), and the owner said "Yes, release 0.2.0"
(2026-12-03). The release is `v0.2.0` on the public repository: `headroom-0.2.0-win-x64.zip`
(headroom.exe, headroomw.exe, LICENSE, README.md and the guide as a PDF), the guide on its own, and
`SHA256SUMS.txt`. Everything in it is built from the public tree at the tagged commit, never from
this repository, so the binaries match the source anyone can read; the public build differs from
this one only in wording (the review files it does not carry are named by description). The exe is
not code-signed, so SmartScreen warns before the first run, and the notes say so. Stage 2b's
emergency blow is in it as built: fired only by a person's press and hold on BLOW NOW (D61, D62);
its open items stay with 0.2.1. The notes state the known limits: the memory item met at its limit,
by the hold path (F44); a real blow of the whole session never fired, and its WSL step untested; an
elevated daemon with an unelevated wrapper under User Account Control untested (D30); VRAM (stage
3) not built; one machine.