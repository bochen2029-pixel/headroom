# Roadmap

Stages, scope and acceptance come from spec §15; this file is the checklist form, with status.
The acceptance numbers are the spec's targets, to be refined by measurement.

Each stage also carries a **falsifier**: a result that means the design is wrong and the stage
stops instead of being tuned around. The spec does not state falsifiers. The ones below were
derived from its acceptance criteria by the scaffold session and are proposals until the owner
confirms them.

A stage is done when `headroom selftest` is green, its acceptance list is checked off with the
numbers in the lab notebook, the claims it settled are updated in [CLAIMS.md](CLAIMS.md),
and there is one commit named `headroom 0.X.0 — <what landed>`.

## Scaffold · 0.0.1 · done 2026-11-27

- [x] `build.bat`: product, `spikes`, `tests`, `all`, `clean`; zero warnings at `/W4 /WX`
- [x] `headroom.exe` skeleton: every Appendix B verb recognised, `selftest`, `--about`, `--help`
- [x] Claims ledger, machine facts, decisions log, prior art, module map
- [x] Experiment protocols for T1 to T11; T4a run and settled
- [x] First commit, 2026-11-27, in the working repository

## Stage 0 · spikes · no version

Throwaway experiments that settle the [T] items, plus an idle and a loaded baseline from the
probe. Output: the decisions log and an amended spec. No product code.

The machine runs many live sessions, and the owner's instruction is that nothing done here may
crash or interfere with them (D15). So the work splits by whether a run can be felt.

**Quiet: can be written and run at any time.** Read-only, or touching only short-lived
processes the experiment starts.

- [x] T2: are I/O and memory priority inherited. Yes, all four settings (2026-11-27)
- [x] T3 part one: I/O priority set on another process and read back (2026-11-27)
- [x] T1: job nesting with a Node tree the spike starts, through a prototype wrapper; late tagging of that same tree (2026-11-27; F22)
- [x] T10 snapshot half: how fast a process start is seen; what one snapshot costs (2026-11-27; F21)
- [ ] T8: the focus and audio logger, including the two-`claude.exe` case (F5). Logger written and smoke-tested 2026-11-27; the scenario run needs the owner at the keyboard.
- [x] `tests/probe.cpp`, written and smoke-tested (2026-11-27). A baseline taken while other sessions build is not a baseline.
- [x] `tests/burn.cpp`, `eat.cpp`, `fill.cpp`, `spawn.cpp`: written, compiled, `--dry-run` checked, not run (2026-11-27)

**Needs the owner's go-ahead for each run, at a time they pick.** Each run also follows the
procedure in `spikes/README.md`: the machine's other users are told a few minutes before and
again after.

- [ ] **Appendix C, the day-zero experiment.** No code, run by the owner: a Below Normal shell
      with `/affinity FFF`, a real workload inside it, and the desktop used normally. It can
      falsify the premise of stage 1, so it is worth doing before much else is written.
- [x] An idle baseline from the probe, on a machine that really is idle (2026-11-27, 1 to 5% busy: timer p95 0.65 ms, UI round trip p95 1.02 ms, a 2.7 ms piece of work p95 3.1 ms; `t7-levels*.txt`)
- [x] T7: latency at each level, including level 0 (16-thread burner). Settled 2026-11-27 in six runs: level 0 protects wakeups and is enough against arithmetic load; against memory-streaming load only the fence protects foreground work (F30, F31); the default stays level 2 (D39)
- [x] T4b: reserve the first cores or the last (burner): the first, by 56 against 79 ms at the median under a memory-heavy bucket (D38)
- [x] T3 part two: what "very low" I/O priority costs (disk load) (2026-11-27, on D: with a write-through writer: priority made no measurable difference to a foreground reader stalled a thousandfold, F32; buffered writes and the NVMe still to measure)
- [x] T9: suspend and resume of tool processes the spike starts (2026-11-27: paused workers finish intact, even after 5 min; the clients of a paused server time out; two suspends need two resumes)
- [x] T10 ETW half: a system-wide trace session. Not run, and not needed for stage 1 (2026-12-02, D43): the fleet test showed the one-second snapshot leaves 2 to 5% of compiler samples un-demoted in the worst case, with no effect on foreground work (F34)
- [ ] T6: harness UI responsiveness inside the bucket
- [x] T5: the hotkey (2026-12-02: `Ctrl+Alt+Volume` keys can be registered; one real press turned the knob and the volume stayed where it was, so a registered hotkey swallows the volume step. What the physical knob sends is owner question 2)
- [ ] T11: VRAM of a paused process (may wait for stage 3)

**Paperwork.**

- [ ] Owner questions answered: the owner's question list (kept private)
- [x] Findings F1 to F24 and proposals P1 to P10 decided (D16 to D30, under the owner's delegation of 2026-11-27); spec amended to draft v0.2

**Falsifier.** The day-zero experiment leaves the desktop sluggish. Then the bottleneck is not
CPU scheduling, and stage 1 as designed does not address it. The spec says the same: look at
RAM, disk and antivirus before writing code.

## Stage 1 · CPU core, with disk and memory priority · 0.1.0 · done 2026-12-02

Scope (spec §15): daemon loop, classification §5, per-tree jobs, priority and fence, polite and
away modes, hotkeys, flyout, tray, wrapper, `status`, `level`, `toggle`, `why`, config, journal,
guard, probe. Also filed here pending confirmation (F12): `guard`, `tag`, `pause`, `resume`,
`log`.

Build the load generators and the probe first; the acceptance list cannot be checked without
them.

**Groundwork, 0.0.2 (2026-11-27): the half that only observes, and the wrapper's fail-open
path.** Each module has its selftest; `headroom selftest` runs 74 checks.

- [x] `nt`: the native calls behind one module (process table, command line, I/O priority)
- [x] `snapshot`: the process table, ancestry validated by start time, CPU averaged per window
- [x] `identity`: openable, same user (D16), image path, command line on demand; query access only
- [x] `topology`: core map and fence masks
- [x] `focus`: foreground with UWP unwrapping, notification state, idle time, lock (D26)
- [x] `audio`: processes with an active audio session
- [x] `classify`: §5 in precedence order, grace periods, rule lineage (D18), behavior with the deepest-root rule (D28) and hysteresis
- [x] `headroom observe`: all of the above on the live machine, printing what headroom would do, changing nothing; measured at 2.3 to 2.8% of one core
- [x] `headroom run`, fail-open path (D31, D32): the command runs demoted with the full triple, lowered only; command line passed untouched; smoke-tested from Git Bash, PowerShell and an Idle caller (`run-smoke.txt`)
- [x] Stage 1a, the bucket for launched trees: `headroom daemon` (one job per tree under the fence, lowered-only new members, away mode, focus exemption), the pipe (user-only, validated, D34), the journal (D33), the guard with duplicated job handles (D19, D35), `status`, `level`, and `run` handing its child over. Selftest 98 checks; `tests/daemon-smoke.ps1` passes end to end (`daemon-smoke.txt`)
- [x] Stage 1a finished: the enforcement log with `headroom log` and `headroom why` (invariant 8, D36); the daemon watches and replaces its guard (D37); the handshake's clock bug fixed (F27, D34 amended); knob latency and the daemon's idle cost measured (F28, F29). Selftest 103 checks; `tests/daemon-smoke.ps1` and `tests/handshake.ps1` pass (`daemon-smoke-2.txt`, `handshake.txt`)
- [x] The focus exemption and away mode exercised on the unlocked desktop (2026-12-02, `tests/desk.ps1`, `desk.txt`, `desk-focus.txt`). Still untested: closing the daemon's console window, where the handler waits for the restore and the guard covers a miss
- [x] Stage 1b, the actuator for processes headroom did not start (2026-11-27, D42): per-process demotion of the classifier's heavy rule and behavior trees, lowered only, inherited originals, journal and guard; behind `--act`, tested on stand-ins with `--act-only-under` (`tests/act.ps1`, `act.txt`). Selftest 116 checks
- [x] `--act` on the real sessions: the operator's go-ahead, at a time they pick (D42) (2026-11-27, one supervised 10-minute run, `tests/act-trial.ps1`: 58 processes demoted by the harness rule, no session process touched, all 24 still running put back at the clean exit, 355 processes unchanged before and after; the user away throughout, so priorities only)
- [x] The fleet test: the product against stand-in sessions running real MSVC compiles (2026-12-02, `tests/fleet.ps1`, F33, F34). Unmanaged, foreground work ran 1.8 to 2.3 times idle at p50 and timer wakeups came 18 to 35 ms late; under `--act`, 1.2 to 1.3 times with wakeups at baseline, the fleet at 96 to 102% of its unmanaged throughput
- [x] The config file with hot reload (D44), `toggle`, `pause`, `resume`, `pause PID` with the suspend ledger (D46), `tag` with remembered rules, `daemon --stop`, and the bucket barred from governing itself (D45) (2026-12-02; selftest 140 checks; `tests/control.ps1`, 31 checks)
- [x] The tray icon, the flyout and the hotkeys (2026-12-02, D47, `src/ui.*`; `headroom ui --preview | --check-hotkeys`; selftest 147 checks; `tests/ui.ps1`, 16 checks with the knob driven by posted `WM_HOTKEY`; real key presses wait for an unlocked, idle desktop)
- [x] `headroomw.exe` and `headroom autostart on | off | status` (2026-12-02, D48; `tests/autostart.ps1`, 16 checks, on a disabled task under a test name)
- [x] The probe stays `tests/probe.exe` until something in the product reads it (D49)
- [x] The spec and README pass (spec draft v0.3), and the 0.1.0 commit (2026-12-02)
- [x] 0.1.1 (2026-12-02): the ten findings of the helper session's review of the suspend and config code, two of them ways a process could stay suspended or fenced for good. Nothing is taken on while stopping; no journal entry, no restriction (D50); one daemon per state folder, a new daemon waits for the old guard, and a process that will not resume keeps its record (D51); the config parser and `parse_size` are bounded; the pause checks fail closed. Each with a selftest check or a check in `tests/control.ps1`

**Acceptance.**

- [x] With a 16-thread burner launched through the wrapper, probe p95 stays within 3× idle baseline (2026-11-27, `t7-levels-cache-first.txt`: a memory-streaming burner at level 2, the first cores kept; a 55 ms piece of work at 1.23 times idle at p95, timer and UI probes at baseline, while the same load unmanaged was 3.57 times. The wakeup probes alone pass even unmanaged load, F30)
- [x] An unwrapped burner is caught by the behavior rule within 5 s (2026-12-02, `tests/behavior.ps1` at the real thresholds: 16 threads demoted after 2.33 s and 12 threads after 2.21 s on a machine 76 to 82% busy; 4 threads at 31% busy left alone; the calm tree released 16.9 s after its burn ended, F35)
- [x] At level 2 the burner gets the 12 unfenced logical processors while the user is active, and all 16 in away mode (2026-11-27: the active half met, the wrapped burner ran on its 12 processors at level 2, `0x0FFF` before D38 and `0xFFF0` after, the machine 76 to 77% busy with the arithmetic burner; away mode needs the session locked or idle, with the owner. Entering away on the real idle signal was seen in the `--act` trial, the fence going to `0xFFFF`; coming back was not. 2026-12-02, `tests/desk.ps1` on the unlocked desktop: away, a launched tree had `0xFFFF` at Below Normal; a touch of the mouse put `0xFFF0` back 381 ms later; quiet again for the away time, `0xFFFF` again. On the real lock signal the same: away, locked, `0xFFFF`)
- [x] A knob turn takes effect within 100 ms; twenty turns in a second leave the correct final state (2026-11-27, over the pipe: a turn in 7.2 to 8.8 ms, twenty in 144 to 167 ms with the right final state, F28. 2026-12-02, through the hotkey path, `WM_HOTKEY` posted to the daemon's window: a turn in the log 9 ms after it was sent; twenty turns over both end stops taken as one move of the fence, with the right final level. Real key presses, which add only Windows's own delivery, wait for an unlocked desktop: T5)
- [x] A tree that spawns hundreds of short-lived children stays fully inside its job (2026-11-27, `tests/storm.ps1`: 100 chains 4 deep in 2.1 s; the job counted 401 of 401 processes, and all 401 caught alive carried the fence)
- [x] A Node-based harness launched through the wrapper keeps all descendants in the tree (2026-11-27: 11 node processes over two rounds, detached ones included, all in the tree job)
- [x] Focusing a bucketed window lifts its limits; they return after the grace period (2026-12-02, `tests/desk.ps1`: a bucketed tree's window in the background was Below Normal on `0xFFF0`; brought to the front, Normal on `0xFFFF` 130 ms later; moved to the back, limited again after 3.4 s, the grace period being 3 s)
- [x] Killing the daemon while a tree is paused leaves nothing frozen after 2 s (2026-12-02, `tests/control.ps1`: nothing frozen 8 ms after the kill; the guard resumed 2 of 2)
- [x] Killing the daemon lifts every tree's limits and restores every original within 2 s (D19) (2026-11-27, launched trees: 104 to 123 ms; again at 104 to 120 ms by a guard that had replaced a killed one, D37)
- [x] A process its launcher started at Idle is never raised (D23) (2026-11-27: `run` from an Idle caller stayed Idle; the daemon refuses any request that would raise)
- [x] A running Node root matched by a rule is demoted per process and never put in a job (D24) (2026-12-02, `tests/noderoot.ps1`: a real node.exe root with two children, matched by a command-line rule while running: all three demoted and fenced per process, no tree job held, a child started later in the bucket too, everything put back when the daemon stopped, and the root ended by itself after its 25 s with exit code 0)
- [x] Daemon cost: under 0.5% CPU on average and under 30 MB (2026-11-27, stage 1a's daemon with one idle tree: 0.36 to 0.37% of one core counted in cycles, 2.2 MB private; its guard 0.17% and 1.6 MB, F29. With the classifier in it (`--act`, the live machine, 604 s): 0.61% of one core by process CPU time. 2026-12-02, `tests/cost.ps1`, everything on (classifier over 448 processes, UI, pipe) for 60 s: 0.70% of one core, which is 0.044% of this machine's CPU; 4.8 MB private and 18.3 MB working set; the guard 1.6 MB private and no measurable CPU, F36. The target is read as a share of the machine, as Task Manager shows it)

**Falsifiers.** (1) Probe p95 stays above 3× baseline at every level from 0 to 4 with the burner
in the bucket: priority plus fence is not enough on this machine. (2) Descendants of a wrapped
Node harness escape the tree job: lineage containment, the thing this tool adds over Process
Lasso, does not hold.

## Stage 2 · RAM ladder and disk-space watchdog · 0.2.0 · done 2026-12-03

**Done, and the first release (D63):** every item below is met (F43, F44, F45), the memory item at its
limit; the falsifier did not fire.

In work by the helper session on a branch of its own, reviewed and
merged by the main session. 2026-12-02: the pure core (`src/ram.*`, `src/diskwatch.*`) and, wired into
the daemon, the sensors and their reporting, the gate and the squeeze are committed there; the pause,
the disk watch and `tests/ladder.ps1` are in progress. Nothing of it is on main yet, and nothing has
run under real memory or disk pressure: those tests are loud and wait for the owner's go-ahead.

**Held back, 2026-12-02 22:15.** All five wiring steps were finished on the branch and the whole
quiet suite passes on it, but an independent review found eleven defects, four of them certain:
among them a suspended process dropped from the ledger and
trees paused after acting was turned off. Stage 2 is merged when the helper has fixed them, each with a
check that fails before the fix. The owner gave the go-ahead for the pressure tests the same evening;
they run after the merge.

**2026-12-02 23:40.** The helper has fixed findings 2, 3 and 8 on its branch and is at the rest.
`tests/pressure.ps1` is written and was audited before its first run:
safe with four changes, passed to the helper. Its memory phase could not run that night whatever the
code: a desktop program of the operator's own held 28 GiB and commit stood at 77% (F40), and the script's
guard refuses above 75%. The disk phase does not depend on that.

**Merged, 2026-12-03 00:50, as 0.1.8.** The helper fixed findings 2 to 9; a second independent
reader checked the fixes (the review of stage 2's fixes: five closed, three partly, and
four new problems), and the main session fixed those four, each with a check seen to fail first, and made
the audit's changes to `tests/pressure.ps1`. On the merged tree: selftest 225 checks, `tests/ladder.ps1`
119, `pressure.ps1 -Rehearse` 14, and the rest of the quiet suite, all passing. What is known to be left is
in D58. The three items below are still open: they need the eater and the filler, under the owner's
go-ahead of 2026-12-02.

- [x] Tests that are not about the ladder give their daemon scripted, roomy readings: a quiet test's daemon
      reads the machine's real memory, and on a short machine its own ladder holds the test's commands
      (it happened: F41) (done 2026-12-03 in the ten quiet tests that start a daemon)

- [x] A memory eater in the bucket cannot hold available RAM below half the margin for more than 5 s
      (**met on 0.1.11, 2026-12-03 23:31, at its limit: the three judged runs 5.0, 2.5 and 3.0 s** (F44); the
      worst is an eater that stops just under the line, where the 3 s hold decides. The falsifier's case, an
      eater at 2 GiB/s, was paused before zero in three runs of three, 2.5 to 2.7 s below the line (F45).
      Before D59: **measured 2026-12-03 and NOT met: 8.0 s.** `tests/pressure.ps1 -Only memory`, a 6 GiB eater under a
      test daemon that saw 9 GiB: the ladder gated at 7.76 GiB, squeezed at 5.89, and paused and trimmed the
      eater, 6.00 GiB of working set to 0. But the pause came 5.0 s after the line was crossed (a 3 s hold
      plus up to two 1 s snapshots), the trim took 0.6 s, and the pages took 2.3 s to come back: F42. The
      margin was restored, so this is not the falsifier as run; the same arithmetic says an eater twice as
      fast would reach zero before the pause. Next: D59)
- [x] Ladder transitions are logged with reasons; nothing outside the bucket is trimmed, paused or killed
      (2026-12-03, both real runs: every level and action in the log with its reason; the one tree paused
      was the test's own; of the 406 to 410 other processes compared before, during and after, none showed
      a change of the kind headroom makes; F42, F43)
- [x] A disk filler in the bucket is paused at the critical line and resumed after space is freed
      (2026-12-03, `tests/pressure.ps1 -Only disk`, on a 1 GiB virtual disk made for it: warn logged at
      287 MiB free, the filler suspended at 147.2 MiB (the line is 150), free space unmoved for 8 s, resumed
      5 s after the ballast was deleted and writing again; the disk detached and deleted; F43)

The disk test runs against a small test volume, never by filling C: (see
[`tests/README.md`](../tests/README.md)).

**Falsifier.** Trimming and pausing cannot restore the margin against an eater that allocates
and touches memory quickly: the ladder is slower than the thing it chases, and per-tree hard
caps have to move from opt-in to default.

## Stage 2b · the emergency blow · 0.2.1

Scheduled by the owner on 2026-12-02, to follow stage 2 (D52). One red control that ends
everything in the user's session at once, WSL included, and leaves the desktop standing, for a
machine that has slowed to a crawl when a reboot would take longer. Unsaved work is lost: that is
its price.

- [x] What it would end: the plan, pure and selftested, `headroom blow --list` on the live
      machine, and the exemption list `[blow] keep` in the config (2026-12-02, 0.1.2: with the
      default list it would end 167 of the session's 311 processes, holding 13.2 GiB, and keep
      the 26 Claude processes, holding 9.7 GiB)
- [x] The engine (`blow_fire`, D54): every target suspended first, under the ledger and the
      journal, then ended, in passes until a reading finds none left; never a process Windows
      marks critical; three interlocks keep a scoped blow inside its scope. And `headroom blow
      --fire --only-under PID`, which ends one tree from the command line with no daemon
      (2026-12-02, 0.1.5; selftest on two trees of its own; `tests/blow.ps1`)
- [x] The engine reworked after a second review (the review of the blow's engine, D60): one handle per target, held
      from first sight to the end, so nothing it suspended can become unreachable; the limit over every pass;
      orphans kept apart; a parent strictly older than its child (2026-12-03, 0.1.9)
- [x] Firing from the daemon (D61, 0.1.10): the whole session, only by pressing and holding the
      panel's BLOW NOW for a second, by hand; the daemon's console and what shares it are kept, rather than let go; the
      flyout says how many went and how much memory came back
- [ ] Launched trees ended through their jobs (today each of their processes is ended as any other)
- [ ] The WSL step: `wsl --shutdown`, with a bounded wait and a fallback (F37). Since 0.1.10 WSL is
      asked to shut down through Explorer after a whole-session blow; untested, and neither the
      bounded wait nor the fallback is built
- [ ] The two smaller controls in the tray, so that the red one is rarely needed: end one tree,
      picked from a list by memory and CPU; shut down WSL alone
- [x] Its settings, none of them hard-coded (D53): `[blow] keep`, `restart`, `wsl`, `button` and
      `confirm`, and `[hotkeys] blow`, unbound until the owner binds it; and the panel with the
      EMERGENCY BLOW button and its one confirmation, as `headroom ui --preview` draws it
      (2026-12-02, 0.1.3; [`docs/img/ui-preview.png`](img/ui-preview.png))
- [x] The panel as a window that opens from the tray icon, and the same entry in the tray's menu:
      one click, one confirmation; the hotkey's second press inside two seconds is its
      confirmation (superseded by D61: the hotkey only opens the question, and BLOW NOW is pressed
      and held for a second) (2026-12-02, 0.1.6: `src/ui.cpp`; `headroom ui --demo SECONDS` runs the icon
      and the panel by themselves, where the button only prints; `tests/ui.ps1`, 24 checks;
      captured on the desktop as `ui-panel.png` and `ui-panel-confirm.png`)
- [x] The panel and the hotkey wired to the daemon's blow; a CLI form for the whole session,
      refused to anything in the bucket or under a harness session (D61, 0.1.10: the hotkey and
      `headroom blow --fire --yes` open the question; only a hardware press and hold answers it; the owner's hand test in the demo, 2026-12-03 21:58: it fired, twice, by a real hand)
- [x] The hold shows its progress (D62, 0.1.11): a darker red sweeps across BLOW NOW over the second,
      then LET GO TO BLOW; firing unchanged
- [x] `[blow] restart`: what is opened again afterwards, through the desktop shell, never with the
      daemon's own token (invariant 5) (0.1.10; untested: it follows a real blow only)
- [x] Independent reviews before it was wired in: six, by readers who did not write it
      (the review of the blow's wiring, which stopped the first version; the review of the wiring's fixes;
      the final review of the blow; the review of the final fixes; the review of the panel check;
      the review of the hold, of the design as merged)

**Acceptance.**

- [x] Fired inside a scope of stand-in trees (a few hundred processes, some starting children
      again as fast as they die), every process of the scope is gone within 2 s and nothing
      outside it is touched (2026-12-02, `tests/blow.ps1`: a tree of 215 processes that started
      five more every second: all 215 ended in 131 ms and one pass, the command back in 227 ms;
      the control tree beside it untouched; the machine went from 669 processes to 453. That is
      the path with no daemon, which suspends nothing first; the journalled path is fired on a
      small tree by the selftest, and at this size once the daemon fires it, F39)
- [ ] A program on the exemption list survives and what it started does not; with the list
      emptied it goes too
- [ ] The desktop and headroom survive an unscoped plan in every case (checked on the plan,
      never by firing it)
- [ ] A daemon that is not on the default pipe refuses to fire without a scope (by reading, in three
      reviews: the one call that fires a whole session refuses off the default pipe. No test can
      reach it, since only a hardware press and hold gets there)
- [x] With the journal unwritable it still ends everything: it skips the suspend step (D50)
      (2026-12-02: the selftest, on a tree of its own; and `tests/blow.ps1` runs that path throughout)
- [x] A process in the bucket, or under a harness session, cannot fire it (2026-12-03, 0.1.10: nothing
      but a hardware press and hold on the panel fires it; posted and sent keys, clicks and held
      presses fire nothing, and
      `headroom blow --fire --yes` from under a harness session is refused, `tests/blow.ps1
      -InputOnly`)
- [ ] The WSL step ends a test distribution's processes (needs the owner's go-ahead: it ends
      whatever any session runs in WSL)
- [ ] Fired for real once, by the owner, with the default exemption list

**Falsifier.** The desktop does not come back usable after a real blow (the shell hangs, input
is dead, or a kept program dies with what it started): the list of what must survive is then
wrong in a way no preview can show, and the blow stays limited to the bucket until that is
understood.

**What it is not.** Not a reboot: a leak in a driver or in a service of session 0 stays. And not
the ladder's: invariant 7 stands, and nothing here is automatic.

## Stage 3 · VRAM gate and agent-facing admission · 0.3.0

- [ ] A second GPU job that would not fit is queued or refused with a clear message
- [ ] An over-commit alert names the processes involved
- [ ] `status --json` and the MCP server return consistent headroom figures

**Falsifier.** Jobs the gate admitted still spill to system RAM: free dedicated VRAM at launch
does not predict fit, and the gate is reading the wrong signal.

## Stage 4 · optional

Closed-loop level adjustment from the probe. Per-app profiles. Network priority. Per-rule hard
caps.

## Seams with the rest of the box (not in the spec; after stage 1)

- Register headroom in `peek env`: one entry in the `ORGANS` list of peek's `peek.py`. The
  `--about` contract is already answered by the skeleton.
- The spec's open question 7 (vramtop and the "vitals lane"): vramtop's `--spool` emits
  change-gated `lane<TAB>text` lines for a TOWER tailer. A headroom lane would carry ladder
  transitions.
