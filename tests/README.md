# tests: load generators and the probe

`build.bat tests` compiles every `tests\*.cpp` into `build\tests\<name>.exe`, one file per
program, OS libraries only. Spec §12 names what is needed; the acceptance lists in
[`docs/ROADMAP.md`](../docs/ROADMAP.md) cannot be checked without these, so they come before the
code they test.

## The programs

| File | What it does | Required arguments | Hard limits built in | Status |
|---|---|---|---|---|
| `probe.cpp` | The latency probe of §12: scheduling (10 ms high-resolution timer, lateness), UI round trip, and with `--spawn` the time to create and finish a trivial process. p50, p95, p99, max per second. It resets itself to Normal priority, every logical processor, normal memory and I/O priority, and no power throttling, so it measures the user's side even from a heavy shell. | `--seconds S` | S at most 86400 | quiet; smoke-tested 2026-11-27 |
| `burn.cpp` | CPU burner: N spinning threads. `--priority` and `--affinity` set its own class and mask; without them it keeps what it inherited, so under `headroom run` it stays demoted and fenced. It reports the class and mask it actually ran at. | `--threads N --seconds S` | N at most 256, S at most 3600; Ctrl+C stops it | **load**: run by `t7-levels.ps1` |
| `eat.cpp` | Memory eater: commits and touches memory in 16 MB chunks at a rate, holds it, frees it. | `--mb N --cap-mb C --rate MBPS --seconds S` | Refuses N above C and C above half of RAM; stops allocating once system commit passes 85% | **load**: compiled, dry-run checked, never run |
| `fill.cpp` | Disk writer: 64 MB delete-on-close files in a new folder, at a rate, held, then deleted. | `--dir D --mb N --seconds S` | Refuses the system volume, a write that would leave under 20 GiB free (`--min-free-gb`; 0 only on a volume under 4 GiB, which is what `pressure.ps1` makes), N above 100 GiB | **load**: compiled, dry-run checked, never run |
| `disk.cpp` | The disk side of T3 part two: `--writer` (one file, unbuffered write-through 1 MB writes and reads, at a chosen I/O priority, deleted on close), `--reader` (random 4 KB unbuffered reads every 5 ms, each timed), `--make` (the reader's file). | `--writer DIR --mb N --io L --seconds S`, `--reader FILE --seconds S` | Refuses the system volume and any write that would leave under `--min-free-gb` (20) free; N at most 8192 MB, S at most 600 | **load**: run by `t3-io.ps1` |
| `spawn.cpp` | Process storm: N chains of D short-lived processes, each child without a console. | `--count N --depth D --lifetime-ms L` | N×D at most 2000, D at most 8, L at most 60000 | **load**: run by `storm.ps1` |

`daemon-smoke.ps1` is the end-to-end test of stage 1a: a test daemon at Normal priority on a test
pipe and a test state folder, the wrapper handshake, a Node tree, the knob (its latency against a
ping baseline, and twenty turns in a second), the pipe's refusals, a guard killed and replaced,
both endings (killed: the replacement guard restores; clean: the daemon does), the daemon's idle
cost counted in cycles, and the log and `why`. It is quiet: it touches only processes it starts
or its daemon starts. `pwsh -NoProfile -File tests/daemon-smoke.ps1 -Log <file>`.

`act.ps1` is stage 1b on stand-ins: a fake harness session (a copy of cmd.exe at a path the
harness rule matches) and a heavy tree no rule names, both started through a parent that exits at
once so no real session is their ancestor, and a test daemon with `--act --act-only-under` them.
It checks the session's tools are demoted and the session is not (D40), the behavior rule takes
and later releases the unnamed tree, the guard puts a demoted process back when the daemon is
killed, the log names only the stand-ins' processes, and the real sessions' bash, pwsh and abacus
processes are unchanged. Quiet in effect: 2 + 3 burner threads, demoted within seconds, under a
minute.

`control.ps1` covers what 0.1.0 adds around the bucket: the config file and its hot reload, the
governor off and on, pausing a launched tree (and §15's item: the daemon killed while a tree is
paused), the refusals of D41 and D45, `headroom tag` with remembered rules, and `daemon --stop`.
Quiet: test daemons at Normal priority on a test pipe, state folder and config file; the only
suspensions are of its own ping trees. It also holds the checks for the review of the suspend and config code
(0.1.1): a journal made unwritable (nothing is then suspended or fenced), a second daemon on the
same state folder (refused), a daemon restarted while the old guard is still restoring (it
waits), and requests in the window after a stopping daemon's final restore (refused). Two of
those use test knobs the daemon reads only when it is not on the default pipe:
`HEADROOM_TEST_GUARD_HOLD_MS` and `HEADROOM_TEST_STOP_HOLD_MS`. 45 checks.

`ladder.ps1` covers stage 2 as wired into the daemon: the memory ladder (spec 9) and the disk
watch (spec 11.1), every transition up and down, driven by SCRIPTED sensors. A file stands in
for the memory counters (`HEADROOM_TEST_MEMORY`) and another for the volumes' free space
(`HEADROOM_TEST_DISK`, a volume `T:\` that does not exist); a daemon on the default pipe ignores
both. Eight sections, `-Only a` to `-Only h` runs one: (a) the status and the log, (b) the gate,
(c) the squeeze and what a restore puts back, (d) pause and resume, with the D41 refusal, (e) the
disk watch's writers, (f) `HEADROOM_TEST_MEMORY_SHIFT`, the knob `pressure.ps1` uses (the real
counters with a number of bytes taken off what is available; with an empty bucket, so the ladder
has nothing to act on; skipped when under 14 GiB is available), (g) the checks for the review of
stage 2 and of its fixes, (h) D59: memory read at every tick of the daemon, and a fall through half
the margin that pauses the newest tree at once. Quiet: there is no memory or disk
pressure at all; test daemons at Normal priority on a test pipe, state folder and config file;
`--act` scoped to its own stand-ins; the only suspensions are of trees it started, each resumed by
the daemon, its guard or the script; its "writers" rewrite one 1 MiB file each. 127 checks, about
nine minutes (2026-12-03 01:21, with D59: `ladder-d59.txt`).

`pressure.ps1` is stage 2's acceptance under REAL pressure, and **needs the operator's go-ahead
for each run**: it runs `eat.exe` and `fill.exe`. Two forms need none: `-Plan` prints what a run
would do with the moment's numbers and changes nothing; `-Rehearse` is quiet (the memory phase's
whole course with a ping tree in place of the eater: a test daemon that is told memory is already
short squeezes and pauses that tree; 14 checks, about 40 s). The real run has two phases, `-Only
memory` or `-Only disk` runs one. `-Only memory` is ONE eater run; a second, faster one
(`-FastSeenGiB 6 -FastMarginGiB 5 -FastEatMB 6144 -FastRateMBps 2048`), in which the value the daemon
sees would reach zero before a pause that waited the 3 s hold (the falsifier's case, D59), runs only
with `-Only memory-fast`, its own go-ahead. The CPU load is read again before each run. Each run
prints its DECISION LATENCY (the first sample below half the margin to the suspension, by the
daemon's log) and its RETURN TIME (the suspension to the first sample back above the line).
`eat.exe` paces against an absolute schedule since D59 (it reached about half its rate before),
starts the schedule again after a stall instead of eating its backlog unpaced, checks the commit
ceiling every eight chunks, and reports the rate it reached without the stalls.
Memory: a test daemon with `HEADROOM_TEST_MEMORY_SHIFT` sees about 9 GiB available where the
machine has far more; a 6 GiB eater through `headroom run`, at about 1 GiB/s, then crosses the
gate, squeeze and pause lines for real while the machine keeps tens of GiB. It takes up to 6 GiB
of real memory and commit for at most 105 s. Judged: the value the daemon sees does not stay
below half the margin for more than 5 s; every transition is logged with its reason; nothing
outside the tree was paused, trimmed or lowered (the log's and the journal's PIDs, and a
comparison of every other process before, during and after).
Disk: a 1 GiB virtual disk file under `%TEMP%`, made and given the letter `V:` by a diskpart
script and detached and deleted in `finally`; the daemon watches only that letter (warn 300 MiB,
critical 150 MiB); a ballast file, then `fill.exe` through `headroom run` at 20 MB/s. Judged:
paused at the critical line, stays paused, writes again once the ballast is deleted. About 90 s;
nothing else is written to C: or D:.
It refuses to run when the machine is over 30% busy, when C: has under 30 GiB free, when
`QUIET_BOX.flag` exists, when under 20 GiB would stay available with the eater running, or when
the drive letter is taken. First real run, by the main session on 2026-12-03 at 01:00: disk 15 of
15 (F43); memory 15 of 16, the 5 s item not met at 8.0 s (F42), which D59 answers. The fast run and
the paced eater have not run yet.

`fleet.ps1` is the product end to end on a realistic load: stand-in harness sessions whose tool
calls run MSVC compiles of this repo's sources (`-Workload long`: a `/MP4` build per call;
`short`: one file per call; `-FastEnv`: the compiler starts within milliseconds of its shell),
measured idle, unmanaged, and under `--act` at level 0 and level 2, mirrored. It reports the
probe's work measure, the fleet's throughput in translation units, and the share of live `cl.exe`
still at Normal. **Needs go-ahead**: it saturates the machine for about four minutes.

`behavior.ps1` is stage 1's item "an unwrapped burner is caught by the behavior rule within 5 s"
at the rule's real thresholds: 16 and 12 threads must be demoted within 5 s, 4 threads on a
machine under 70% busy must be left alone, and a calm tree must be released after 15 s. **Needs
go-ahead** (three 12-second burns). Run 2026-12-02: all four checks pass (F35).

`ui.ps1` is the tray icon, the flyout and the hotkeys on a test daemon started with `--ui`, with
three hotkeys nothing else uses. The knob is driven in two tiers: `WM_HOTKEY` posted to the
daemon's window (always), and real key presses (only when the session is unlocked and the
keyboard and mouse have been quiet for `-MinIdleS` seconds; skipped and said so otherwise). It
captures the screen only inside the flyout's rectangle, and not while the session is locked.
Quiet in load; it shows a second tray icon and a flyout for about half a minute. It begins with the
panel: `headroom ui --demo` runs the tray icon and the panel by themselves, and the test posts to its
windows what Windows would post for a left click on the icon, for clicks on EMERGENCY BLOW, Cancel
and BLOW NOW, and for the blow's hotkey; the demo's button only prints. 25 checks.

`desk.ps1` is the checks that need the desktop itself, unlocked and with nobody at the keyboard:
away and back, the focus exemption, `Ctrl+Alt+VolumeUp` as the knob (T5), and `ui.ps1` with real
key presses. With `-WaitMinutes N` it waits for that moment (unlocked, no input for `-MinIdleS`
seconds) and then runs by itself for about a minute; `-Parts` picks among A, B, C and D. It shows
a small window, changes the foreground window twice and gives it back, moves the mouse by one
pixel and back, and presses keys nothing else uses, so it never runs while someone is typing.

`autostart.ps1` registers a scheduled task under a test name, disabled so it can never run,
reads back what Windows stored, removes it, and runs `headroomw.exe` as a test daemon. The real
task is only looked at. `noderoot.ps1` is D24's item on a real node.exe tree. `cost.ps1` measures
the daemon's own CPU and memory with the classifier and the UI on. All three are quiet.

`act-trial.ps1` is stage 1b on the real machine: a daemon with `--act` and **no scope**, for
`-Seconds` (default 600, at most 900), away mode on as in production. It records every process's
class and affinity before, reads the journal every 2 s for each demoted process's originals,
prints a status line every `-SampleS` seconds, and after the daemon's clean exit checks that every
demoted process still running has all four settings back and that every process that ran before
and after has its class and affinity as before. The daemon runs from a copy of `headroom.exe`.
`-Preview` prints what it would act on now and changes nothing. **Needs the operator's go-ahead
for each run** (D42) and the machine's other users told before and after.

`guard-handles.ps1` runs 30 short trees through a test daemon and counts the guard's and the
daemon's handles before and after: neither may keep one per ended tree. Quiet.

`interrupts.ps1` reads where interrupts and DPCs land per logical processor (T4b's quiet half).
Quiet: it reads performance counters only.

`t7-levels.ps1` is T7, T4b and stage 1's burner acceptance item in one run: the probe at idle, a
16-thread burner at Normal with no fence ("today"), the burner through the wrapper at each level
0 to 4, the burner at Below Normal with the first or the last cores reserved, and idle again;
twelve configurations of `-Seconds` each, about 6 minutes at the default 20. **Needs go-ahead**,
and the procedure in [`spikes/README.md`](../spikes/README.md) first. It refuses to start on a
machine busier than `-MaxBusyPct` (25%), acts only on what it starts, and its `finally` ends all
of it on Ctrl+C. `-Plan` prints the configurations and runs nothing.

`masks.ps1` sets two fence layouts against each other, alternated and repeated, with the probe
recording which processor each piece of work ran on; it settled T4b under a memory-heavy bucket
(D38). `burn --mem-mb M` makes each burner thread stream through M MB instead of spinning on
arithmetic: the load that shows what the fence is for (F31). Both **need go-ahead**.

`t3-io.ps1` is T3 part two: on D: (never the system volume), the reader alone, then beside a
writer at normal, low, very low, very low, low, normal I/O priority (twice each, mirrored, so a
small SSD write cache filling up does not favor whichever ran first), then alone again. It deletes
its folder. **Needs go-ahead.**

`storm.ps1` is stage 1's item "a tree that spawns hundreds of short-lived children stays fully
inside its job": `spawn` through the wrapper under a test daemon at level 2. The job's own count
of every process it ever held, logged when the tree ends, must be exactly 1 + chains x depth, and
every spawn process caught alive must carry the fence. **Needs go-ahead** (hundreds of process
creations in a few seconds). `spawn` now starts its children with no console, so no console host
blurs the count.

The probe's `--work` measure (added for T7b): every 100 ms a fixed piece of computation, timed
wall-clock. The timer and UI probes only measure wakeups, which Windows protects with boosts even
against Normal-priority load (F30).

`handshake.ps1` repeats only the wrapper's handshake: 40 launches in a row, each right after
another pipe call, then 20 at the same moment. Every one must be adopted, and the log must agree.
It found F27, which the smoke test hit only now and then. Quiet: each wrapper runs
`cmd /c exit 0`. `pwsh -NoProfile -File tests/handshake.ps1 [-InARow 40] [-AtOnce 20] [-Log <file>]`.

Every load generator takes `--dry-run`: it validates the arguments, prints the plan as one JSON
line and exits without doing anything. Every one prints one JSON line when it finishes.

## Rules

**None of the load generators runs without the owner's go-ahead for that run** (D15), and every
such run follows the procedure in [`spikes/README.md`](../spikes/README.md), "Before a run that
needs go-ahead": the machine's other users are told a few minutes ahead and again at the end. They
exist to load the machine, and the machine runs many live sessions. Writing, compiling and
`--dry-run` are fine at any time. The probe on its own is quiet: it sleeps and measures.

The safety rules in `spikes/README.md` apply. In addition:

- **The disk acceptance test never fills a real volume.** "Paused at the critical line" is
  tested against a small virtual disk created for the test, with the thresholds overridden to
  match it. C: holds the pagefile; `fill` refuses it outright.
- **The memory acceptance test is scheduled with the operator.** It pushes the whole machine
  into memory pressure on purpose, and every harness session running at the time feels it.
- **Test harnesses may use a kill-on-close job** around the load generators they start, so a
  crashed test leaves nothing running. Invariant 4 forbids kill-on-close on jobs the *product*
  owns; it does not forbid a test from cleaning up after itself.
- Every acceptance run records the probe's idle baseline taken the same day. A number without
  its baseline is not a result. On 2026-11-27 the machine was never idle: the probe smoke runs
  of that day were taken with the CPU 100% busy.

`blow.ps1` fires the emergency blow's engine inside a scope: a stand-in tree of its own (five cmds,
about 200 idle pings, and a loop that starts five short pings every second) is ended with
`headroom blow --fire --only-under`, and a control tree beside it must run on. It also tries the
refusals (a tree above the limit, the desktop as a root, a root the command runs under, the whole
session), each of which must end nothing. **Needs go-ahead**: a couple of hundred process starts.
Run 2026-12-02: 215 processes ended in 131 ms, 12 checks pass (F39).
`blow.ps1 -InputOnly` is QUIET and needs no go-ahead: no tree and no scoped blow; one idle ping as
the control, a stand-in named explorer.exe (a copy of cmd.exe) refused as a root, and a test daemon
with a tray, its panel for a few seconds and a blow key bound to Ctrl+Alt+Shift+F20 if that chord is
free. `--fire --yes` must fire nothing (it walks the gates; under a coding-harness session the last
one refuses, else the panel opens); posted WM_HOTKEY messages open the panel at most; posted and sent
clicks on BLOW NOW and EMERGENCY BLOW fire nothing (the review of the wiring's fixes, E1 to E3).
8 checks. The cleanup, in both modes, ends only what the script started, by PID and creation time.
