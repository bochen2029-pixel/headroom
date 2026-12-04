```{=latex}
\hrpart{III}{Developer Guide}{For whoever changes Headroom: the design in a few pages, where each
part lives in the source, how to build and test it without disturbing the machine it runs on, the
house rules that keep its claims honest, and the road ahead.}
```

# The design in brief {#design}

The design is `headroom-spec-draft.md`, draft v0.3: the one place where intent lives (D13). This
chapter is a map of it, as built in 0.1.11. `docs/ARCHITECTURE.md` maps the design onto files.

## The model

- **Three classes.** *Protected* is never throttled: the system, and whatever the user is touching or
  hearing. *Neutral* is the default, left alone. *Heavy* is in the bucket. Everything is everyday by
  default; only heavy work is classified, by where it came from (a launch, a rule, lineage) or by
  sustained CPU, while focus and audio mark what is protected; never by meaning (spec §1, §4.1,
  §4.2, D2).
- **One-sided limits.** "Keep 25% for me" means the bucket may not exceed 75%; nothing is set aside
  from everyone else (spec §4.3, D3).
- **Flow and stock.** CPU and disk throughput are flows: take them away and work slows, reversibly.
  Memory, VRAM and disk space are stock: once held they must be pried loose, so they get a margin
  sized by how fast they can be taken back (spec §4.4).
- **The margin floats.** For a stock, the bucket's ceiling is the total less what the protected side
  uses less the margin, recomputed continuously; it runs dry only when there is no bucket left to
  squeeze, and then a warning is all any tool can offer (spec §4.5).
- **Escalate gently.** Slow down, then queue, then pause, then (off by default) kill (spec §4.6).
- **Reconcile, don't script.** Each tick computes the desired state and applies the difference: it is
  idempotent and survives missed events and restarts (spec §4.7).

## The process model

```{=latex}
\begin{figure}[H]
\centering
\begin{tikzpicture}[x=1mm, y=1mm, font=\sffamily\scriptsize,
  thread/.style={draw=hraccent!80, fill=white, rounded corners=2pt, align=center, inner sep=2.5pt, text width=27mm, minimum height=10mm},
  box/.style={draw=black!50, fill=black!3, rounded corners=3pt, align=center, inner sep=3pt, text width=31mm, minimum height=10mm},
  arrow/.style={-{Stealth[length=2mm]}, line width=0.6pt, draw=black!60},
  dies/.style={-{Stealth[length=2mm]}, line width=0.6pt, draw=hrred!80, dash pattern=on 2.5pt off 1.5pt}]
  \node[thread] (pipe) at (0,0)   {\textbf{pipe server}\\one client at a time};
  \node[thread] (tick) at (35,0)  {\textbf{main loop}\\the tick, every 500 ms};
  \node[thread] (port) at (70,0)  {\textbf{job port}\\members born and gone};
  \node[thread] (ui)   at (105,0) {\textbf{UI thread}\\tray, flyout, panel, keys};
  \begin{scope}[on background layer]
    \node[draw=hraccent, line width=0.9pt, fill=hrnotebg, rounded corners=4pt, inner xsep=3mm, inner ysep=3mm,
          fit=(pipe)(tick)(port)(ui)] (daemon) {};
  \end{scope}
  \node[anchor=south west, font=\sffamily\bfseries\footnotesize, text=hraccent, inner sep=1pt] at ([yshift=1mm]daemon.north west)
    {headroom daemon: High priority, in your desktop session; one lock over its state};
  \node[box] (run) at (0,31)   {\texttt{headroom run}\\demotes its command first};
  \node[box] (cli) at (40,31)  {\texttt{status}, \texttt{level}, \texttt{tag},\\\texttt{pause}, \texttt{blow} \ldots};
  \node[box] (you) at (105,31) {you: the tray, the knob,\\the panel's BLOW NOW};
  \node[box] (state) at (0,-33)  {\textbf{state folder}\\journal, log, config};
  \node[box] (guard) at (52,-33) {\textbf{guard}\\a second, tiny process};
  \node[box] (jobs)  at (105,-33) {\textbf{tree jobs}\\one per launched tree};
  \draw[arrow] (run.south) -- node[right=1pt, align=left] {requests over the pipe:\\one JSON line each way} (run.south |- daemon.north);
  \draw[arrow] (cli.south) -- (cli.south |- daemon.north);
  \draw[arrow] (you.south) -- node[right=1pt, align=left] {your own hands:\\no pipe} (you.south |- daemon.north);
  \draw[arrow] (state.north |- daemon.south) -- node[right=1pt, align=left] {the journal first,\\then the change} (state.north);
  \draw[arrow] (guard.north |- daemon.south) -- node[right=1pt, align=left] {starts it; hands it\\every job's handle} (guard.north);
  \draw[arrow] (jobs.north |- daemon.south) -- node[right=1pt, align=left] {the fence, lowered\\priorities} (jobs.north);
  \draw[dies] ([xshift=-7mm]guard.south) -- ++(0,-6) -| node[pos=0.25, below=1pt] {reads the journal} (state.south);
  \draw[dies] ([xshift=7mm]guard.south) -- ++(0,-6) -| node[pos=0.25, below=1pt] {if the daemon dies: lifts every fence, restores, resumes} (jobs.south);
\end{tikzpicture}
\caption{The process model (spec §13.1). Clients reach the daemon only through its pipe; the tray, the hotkeys and the panel are the user's own hands. The guard holds a handle to every tree job, so a crash cannot strand a limit.}
\end{figure}
```

- **Not a service.** Services run in session 0, which cannot show UI or see the user's input, and
  `GetLastInputInfo` answers only for the caller's session. The governor needs focus, idle time,
  hotkeys and a flyout, so it is an elevated program in the user's session (spec §13.1, D6).
- **One exe with verbs.** `headroom.exe` is the wrapper, the command line, the daemon and the guard;
  `headroomw.exe` is the same objects without a console window (D11, D48).
- **Single instance**, by two named mutexes: one per pipe name and one per state folder (D51).
- **The guard** is started by the daemon, holds a duplicate of every tree job's handle, and blocks on
  the daemon's process handle; the daemon checks the guard at every tick and replaces one that dies,
  retrying a guard that keeps dying after 1, 2, 4 ... 60 s (D19, D35, D37).

## The tick

The daemon's main loop runs every `tick_ms` (500 ms by default). As built:

```text
every tick
  read the foreground window's owner, the lock and the idle time; audio every second
  away = locked, or (idle for idle_seconds and no audio), and no fullscreen or presentation
  lift or restore each launched tree's limits by focus and audio; resume a paused tree you turned to
  once a second, at the snapshot (D25):
    reload the config if its file changed
    act mode: classify the whole process table; plan, journal, apply; release what calmed down
    read commit and the watched volumes' free space; run the disk watch
  read available memory and run the memory ladder (every tick since D59)
  check the guard, and replace one that died
every change: journal first; every action and refusal logged with its reason; the tray told
```

Membership of launched trees does not wait for the snapshot: the completion port every tree job
reports to announces each process born into a tree, and a newcomer above the tree's priorities is
lowered as it arrives (spec §6.2, D23). In act mode the full snapshot classifies the whole process
table; it cost 17.7 to 19.6 ms of CPU for about 500 processes on a machine 100% busy (F21), and
8.6 to 12 ms in a later reading (F26), so it runs once a second, not every tick (D25). Process
starts outside the trees are seen by the snapshot's difference; a kernel trace session was found
unnecessary for stage 1 (D43).

## Threads and the lock

| Thread | Why it is its own |
|-------------|--------------------------------------------------------------------------|
| Main loop | The tick above. It never blocks on the UI thread or on a client's I/O. |
| Job port | Waits on the completion port for members born, and for a tree's last process gone. |
| Pipe server | Serves one client at a time; a client stuck in its read or write for more than 2 s has that I/O cancelled and is dropped. |
| UI | Owns the message loop: `RegisterHotKey` posts to the registering thread, so the hotkeys live here with the tray icon, the flyout and the panel. |
| After a blow | Asks WSL to shut down and opens the restart list, off the UI thread and after the lock is let go; the daemon's exit waits up to 5 s for it. |

One mutex guards the daemon's state. The main loop, the port thread, the pipe handler and the UI's
hooks each take it; the daemon tells the UI the state by posting, never by waiting on the UI
thread, so the two cannot deadlock, but each waits its turn for the lock. A known limit (D58): the
daemon trims working sets and suspends while it holds the lock, so
the pipe, the tray and the hotkeys stall for as long as that takes. It has not been measured, and a
wrapper whose first ping (a single 500 ms try) arrives in such a moment starts its command on its
own, demoted, in no job.

## Identity

A process is its process ID *and* its creation time, together (`Key` in `src/snapshot.h`): in the
journal, the suspend ledger and the blow's targets. (The log names process IDs; a tree job's
members are checked by their membership in the job.) Process IDs are reused: in three runs, 32 to
41 of 416 to 509 processes named a parent that had exited, and one run caught a reused ID (A9). A
parent link is kept only when the parent was created strictly before the child (D60).

## Trees and job objects

What the documentation and the measurements taught (spec §6.3):

- **A process can never leave a job**, so jobs are only for work that is heavy for life: trees
  `headroom run` starts (D7, D8, narrowed by D24). "Off" lifts a job's limits; it never removes
  members.
- **Never kill-on-close** (invariant 4): with it, closing the last handle would end every member.
- **No priority-class limit on the job.** It raises members that were lower and makes
  `SetPriorityClass` silently do nothing (F19). The class is set per process, which later children
  inherit, and only ever lowered (D23). The job carries membership, accounting, the completion port
  and the fence (its affinity limit).
- **A job outlives its handles, and its name does not.** With the last handle closed the limits stay
  and nothing can reach the job again (F14), hence the guard's duplicate handles, given *before* the
  tree's process enters the job (D35).
- **Never late-tag a running Node root into a job.** Measured: it tied the whole tree to the root's
  lifetime, detached children included (F22, D24). Launched through the wrapper, a Node tree nests
  cleanly and keeps every descendant in its tree job.
- **Into a job at birth.** The wrapper creates its command suspended and demotes it; the daemon checks
  the request (D34) and assigns the process to a new job; the wrapper then resumes it.
- **Breakaway** from a tree job is refused (access denied).

## The ladder and the watch

Memory's ladder (`src/ram.h`) and the disk watch (`src/diskwatch.h`) are **pure**: fed readings and a
clock, they say which level holds and what is due, with a reason for each. They open nothing, pause
nothing and log nothing; the daemon carries their verdicts out through the suspend ledger and the
log, and only on bucket trees. Their selftests run on synthetic sequences, and `tests/ladder.ps1`
drives the wired daemon with scripted sensors.

| Ladder setting | Value |
|------------------------------------|----------------------------------------------------------|
| Gate, squeeze, pause lines | 1, 0.75 and 0.5 of the margin; the pause after 3 s below its line |
| Leaving a level | above its line times 1.10, held 5 s (invariant 9) |
| Resume | one tree at a time, above 1.25 margins with commit clear, held 10 s |
| Re-pause back-off | a tree paused again within 60 s of a resume makes the next resume wait twice as long, up to 32 times |
| The gate | also stays shut while any tree is paused |
| Fall rule (D59) | below the pause line and either under 1/16 of the margin, or falling at 1/32 of the margin per second or faster over at least three readings, each lower than the last, spanning at least 0.5 s, or two falling readings whose rate would reach that floor within two intervals: the pause is due at once |
| Commit | free commit below the headroom enters level 3; level 4 is commit below a quarter of it with everything paused, and only warns in 0.1.11 |

The disk watch leaves its warning above 1.05 times the warning line, held 5 s; while critical it
pauses new writers every 5 s and repeats its warning every 10 minutes. The numbers that the spec does
not give are provisional until the pressure tests have run (D58).

## The emergency blow's engine

`src/blow.h` splits the blow in two (D52, D54, D55, D60).

- **The plan** (`blow_plan`) is pure: one *fate* per process, asked in order: cannot be opened,
  another user, another session, Headroom, the desktop (by name *and* place: from the Windows folder),
  a program whose path cannot be read, outside the scope, a tool that must not be cut off, on the
  exemption list; else ended. Then two
  rules that names cannot express: whatever the shell's own panes started is the desktop, and a
  process above a kept program that holds a console host is kept as its terminal.
- **The engine** (`blow_fire`) reads the table, plans, and opens each target once, with every right
  it needs, checking the creation time on that handle. It suspends the targets through
  `Freezer::freeze_held` (ledger and journal first), ends them with exit code `0xB10`, and reads
  again: at most four passes. Whatever could not be ended is resumed through the same handle. It
  never ends a process Windows marks critical; it suspends nothing with less than 512 MiB of commit
  free or with no writable journal; a whole-session blow is refused from session 0.
- **A scoped blow** has three interlocks, each enough alone: the extent is said outright and an
  empty scope is refused, never read as "everything"; every process the plan names is checked again
  by walking up to a scope root; and a limit on how many processes it may name over every pass.
- **Who reaches it** is the daemon's business (D61): `fire_by_hand` for the panel's press and hold,
  refused off the default pipe, while stopping, within 10 s of the last blow, and with the button
  turned off in the config; `op_blow` for the pipe, which for a whole session only opens the panel.

# Source layout {#layout}

| Path | What it holds |
|----------------------------|------------------------------------------------------------------|
| `src/headroom.cpp` | Verb dispatch and the selftest. One table feeds `--help`, `--about` and the dispatcher, so a verb cannot be documented without existing; an unbuilt verb names its stage and exits 5. |
| `src/version.h` | The version, the stage phrase, the purpose line. |
| `src/util.h`, `src/flatjson.h` | Shared helpers (the selftest counter, JSON escaping, UTF-8, case-insensitive globs, time) and the flat JSON of the pipe, the journal and the log, with integers kept exact. |
| `src/nt.h`, `nt.cpp` | The one module that calls ntdll: the process table, command lines, I/O priority, suspend counts, suspend and resume. Entry points are resolved at run time. |
| `src/snapshot.*`, `identity.*` | The process table with validated ancestry and CPU over a window; who a process is (openable, same user, path, command line), with query rights only. |
| `src/topology.*`, `focus.*`, `audio.*`, `sense.*` | The core map and fence masks; the foreground, the lock and idle time; audio sessions; the sensing half of a tick, shared by `observe` and the daemon. |
| `src/classify.*` | Spec §5 as pure logic: classes, trees and events each tick. |
| `src/observe.*` | `headroom observe`. |
| `src/run.*` | `headroom run`, the wrapper. |
| `src/state.*`, `pipe.*`, `log.*` | The state folder and the journal; the pipe; the enforcement log, `log` and `why`. |
| `src/trees.*` | Tree jobs: adopt, the fence, lowered-only members, the focus exemption, the squeeze, restore with a compare. |
| `src/act.*` | Act mode's per-process actuator. |
| `src/freeze.*` | The suspend ledger, and the TCP listener table. |
| `src/ram.*`, `diskwatch.*` | Stage 2: the memory sensor and ladder, the disk sensor and watch, the trim. |
| `src/blow.*` | The emergency blow: the plan, the engine, `headroom blow`. |
| `src/daemon.*` | The daemon and the guard, and the verbs that talk to it: `status`, `level`, `toggle`, `pause`, `resume`, `tag`. |
| `src/config.*` | The config: the TOML subset, the settings, the default text, hot reload, remembered rules. |
| `src/ui.*`, `autostart.*` | The UI thread (hotkeys, tray, flyout, panel, menu; `headroom ui`); the logon task. |
| `headroom.rc`, `headroom.manifest` | The version resource; the manifest: `asInvoker`, per-monitor DPI awareness, the UTF-8 code page, long paths (D12). |
| `headroom-spec-draft.md`, `README.md`, `LICENSE`, `.gitattributes` | The design; the introduction; the MIT License; every file stored byte for byte. |
| `build.bat` | The build (chapter \ref{building}). |
| `tests/` | The latency probe, the load generators and the test scripts (chapter \ref{testing}). |
| `spikes/` | Stage 0's experiments. Throwaway by design: nothing in `src/` may include them. |
| `docs/` | `ARCHITECTURE.md`, `CLAIMS.md`, `DECISIONS.md`, `ROADMAP.md`; this guide's sources in `docs/guide/`. |

# Building {#building}

You need Visual Studio 2022 with the C++ tools; `build.bat` finds `vcvars64.bat` itself, at the
Community edition's path or through `vswhere`, so a plain terminal will do.

| Command | Builds |
|----------------------|--------------------------------------------------------------------------|
| `build.bat` | `headroom.exe` and `headroomw.exe` at the root of the repository |
| `build.bat spikes` | each `spikes\*.cpp` into `build\spikes\<name>.exe` |
| `build.bat tests` | each `tests\*.cpp` into `build\tests\<name>.exe` |
| `build.bat all` | all three |
| `build.bat clean` | removes `build\` and both programs |

The compiler flags are `/std:c++20 /O2 /W4 /WX /permissive- /EHsc /utf-8 /MT`, with
`/DUNICODE /D_UNICODE /D_CRT_SECURE_NO_WARNINGS /Isrc`, and the link takes only libraries of the
operating system: `kernel32`, `user32`, `advapi32`,
`ole32`, `shell32`, `iphlpapi`, `ws2_32`, `gdi32`, `dwmapi`, `oleaut32`, `uuid`, `taskschd` and
`secur32`. Objects go to `build\obj`; the two programs stay at the root, because that path is what
the logon task points at.

The rules of the build:

- **Zero warnings** at `/W4 /WX`. A warning is a bug until shown to be cosmetic.
- **C++20, static CRT, operating-system libraries only, no third-party code, one exe with verbs**
  (D11). Other projects may be read for the shape of a problem; what enters the repository is written
  there and brings its own selftest check.
- **Native and undocumented calls** (`NtQuerySystemInformation`, `NtSetInformationProcess`,
  `NtSuspendProcess`) live behind `src/nt.*` only, and each brings a selftest check (spec §16.3).
- **A new source file** goes on both the `SRC` and the `OBJ` lines of `build.bat`, and its module's
  `selftest_...` function into the selftest in `src/headroom.cpp`.
- **A new version** changes `src/version.h`, `headroom.rc` (`FILEVERSION`, `PRODUCTVERSION` and the
  `FileVersion` and `ProductVersion` strings) and `headroom.manifest` (`assemblyIdentity`)
  together.
- **`build.bat` is stored with CRLF line endings** on purpose, and `.gitattributes` stores every file
  byte for byte: after editing it, convert it back to CRLF.
- **A running program cannot be overwritten** by the linker (`LNK1104`). Stop the daemon first
  (`headroom daemon --stop`), or rename the running exe aside, which Windows allows.

**This guide** is built from `docs/guide/` with one command, on Windows through WSL (Ubuntu
24.04) or natively on Linux, by pandoc and XeLaTeX with the template, header and cover in
`docs/guide/style/`. It needs pandoc 3, XeLaTeX from TeX Live 2023 or later, the Liberation fonts,
poppler-utils and Python 3 with Pillow:

```powershell
python docs/guide/build.py              # docs/guide/build/headroom-guide.pdf
python docs/guide/build.py --refresh    # first redraw the pictures and the default config
```

`--refresh` runs `headroom ui --preview` and `headroom config --defaults`, so the pictures and
Appendix \ref{app-config} always come from the program itself. Every build then checks the PDF for
missing glyphs, lines that run into the margin, unresolved references and leftover placeholders.

# Testing {#testing}

## The selftest

`headroom selftest` runs offline checks of the modules, 246 in 0.1.11, and exits 3
when one fails. Each module has a `selftest_...` function (`nt::selftest` for the native calls)
except the daemon, `observe` and the sensing half of a tick, which the test scripts cover; every
native call brings its own check, and the pure modules (the classifier, the ladder, the watch, the
blow's plan) are checked on synthetic tables. Run it before every commit.

## The test scripts

The scripts are PowerShell 7, run as `pwsh -NoProfile -File tests/<name>.ps1`. They divide by whether
a run can be felt. **Quiet** scripts act only on processes they start, at negligible load, and can
run at any time. **Load** scripts load the whole machine on purpose, and **live** ones act on the
real machine's processes: on a machine shared with other work, run both only at a time chosen for
them. Each script prints one line per check and a count of failures at the end.

| Script | What it covers | Class |
|--------------------|------------------------------------------------------------------|----------|
| `daemon-smoke.ps1` | Stage 1a end to end: the handshake, a Node tree, the knob's latency and twenty turns, the pipe's refusals, a guard killed and replaced, both endings, the idle cost, the log and `why` | quiet |
| `handshake.ps1` | The wrapper's handshake 40 times in a row and 20 at once; every one adopted | quiet |
| `guard-handles.ps1` | 30 short trees; neither the guard nor the daemon keeps a handle per ended tree | quiet |
| `control.ps1` | The config and its reload, on and off, pausing a launched tree, the refusals of D41 and D45, tags, `daemon --stop`, the journal made unwritable | quiet |
| `act.ps1` | Act mode on two stand-ins, with the daemon scoped to them | quiet |
| `ladder.ps1` | Stage 2 with scripted sensors: every transition of the ladder and the watch, up and down; a few minutes | quiet |
| `ui.ps1` | The tray, the flyout and the hotkeys on a test daemon, and the panel through `ui --demo`; shows a second tray icon for about half a minute | quiet |
| `autostart.ps1`, `noderoot.ps1`, `cost.ps1`, `interrupts.ps1` | A disabled logon task under a test name; D24 on a real Node tree; the daemon's own cost; interrupts per processor | quiet |
| `pressure.ps1 -Plan`, `-Rehearse` | What a pressure run would do now; the memory phase rehearsed on a ping tree | quiet |
| `blow.ps1 -InputOnly` | The blow's refusals, and that posted and sent input fires nothing | quiet |
| `desk.ps1` | Away and back, the focus exemption, the knob by real keys. Waits for an unlocked desktop nobody has touched for a while; it moves the foreground and presses keys nothing else uses | quiet, desktop |
| `t7-levels.ps1`, `masks.ps1` | Latency at each level and the fence's layout, under a 16-thread burner | load |
| `t3-io.ps1` | A foreground reader beside a writer at each I/O priority, on a second drive | load |
| `storm.ps1`, `behavior.ps1` | Hundreds of short-lived processes in one job; the behavior rule at its real thresholds | load |
| `fleet.ps1` | The product against stand-in sessions running real compiles, about four minutes | load |
| `pressure.ps1` | Stage 2 under real pressure: a memory eater; a filler on a 1 GiB virtual disk made for the run | load |
| `blow.ps1` | The engine on a stand-in tree of about two hundred processes | load |
| `act-trial.ps1` | Act mode unscoped, on the real machine, with every touched process checked afterwards (`-Preview` changes nothing) | live |

## How a test keeps to itself

- **Its own daemon.** A test daemon runs on a test pipe (`HEADROOM_PIPE`), a test state folder
  (`HEADROOM_STATE`) and a test config (`HEADROOM_CONFIG`), at Normal priority (`--no-raise`). It has
  no tray and no hotkeys unless given `--ui`, and it never fires a blow of the whole session.
- **Its own processes.** Act mode is scoped with `--act-only-under` to stand-ins started through a
  parent that exits at once, so no real session is their ancestor. Cleanup ends only what the script
  started, by process ID and creation time.
- **Scripted readings.** `HEADROOM_TEST_MEMORY` and `HEADROOM_TEST_DISK` feed the ladder and the watch
  from files; `HEADROOM_TEST_MEMORY_SHIFT` takes bytes off the real reading, so a small eater crosses
  the lines while the machine has room. A daemon on the default pipe ignores them all.
- **No new windows.** A test's children start with `CREATE_NO_WINDOW`, never `DETACHED_PROCESS`:
  with no console to inherit, a console program opens a new visible one.
- **No real volume filled.** The disk test makes a 1 GiB virtual disk, and the filler refuses the
  system volume outright.
- **Test knobs are read only off the default pipe**, and a test harness may wrap its load generators
  in a kill-on-close job so a crashed test leaves nothing running; invariant 4 binds the product's
  jobs, not a test's.

## The probe and the load generators

`build.bat tests` builds them into `build\tests\`. Every load generator takes `--dry-run` (it prints
its plan as one JSON line and does nothing), has hard limits built in, and prints one JSON line when
it finishes.

| Program | What it does | Built-in limits |
|------------|------------------------------------------------------|----------------------------------------|
| `probe` | The latency probe: a 10 ms timer's lateness, a UI round trip, a fixed piece of work (`--work`), process creation (`--spawn`); p50, p95, p99 and max each second. It resets itself to Normal priority on every processor | at most 86400 s |
| `burn` | N spinning threads, or streaming memory with `--mem-mb` | 256 threads, 3600 s |
| `eat` | Commits and touches memory at a rate, holds it, frees it | at most half of RAM; stops allocating past 85% commit; 3600 s |
| `fill` | Writes 64 MB files in a new folder at a rate, then deletes them | refuses the system volume and more than 100 GiB; by default, a write that would leave under 20 GiB free (`--min-free-gb`) |
| `disk` | A write-through writer and a timed random reader | refuses the system volume; 8 GiB, 600 s |
| `spawn` | N chains of D short-lived processes | 2000 processes, depth 8 |

The probe is its own Normal-priority process, never a thread of the daemon: in the daemon's High
priority class no thread runs at priority 8, so it would measure the wrong band (F6, D17). Measure
with the idle baseline of the same day: a number without its baseline is not a result. And a test of
the bucket counts only if the unprotected case fails the same measure: wakeup latency alone can be
passed even by unmanaged load (a 16-thread burner did, F30), which is why the probe also times a
fixed piece of work (spec §12).

# House rules {#house-rules}

These are the habits that keep Headroom's claims honest. They bind anyone who changes it.

- **The invariants are never negotiable** (chapter \ref{safety}).
- **The spec is the one design document** (D13). `docs/` holds what the spec does not: the claims
  ledger, the decisions, the roadmap, the architecture map.
- **Every factual claim about Windows in the spec carries a tag.** [V] verified against a vendor
  document or a primary source; [A] assumed; [T] can be settled only by an experiment on the
  machine; [M] measured there. Every [A] and every [T] is a task (spec §0).
- **Reality wins.** When the machine disagrees with the spec, record the finding in `docs/CLAIMS.md`
  with its numbers (F1 onward), add a decision to `docs/DECISIONS.md` if a choice follows (D1
  onward), and amend the spec. Never code quietly around a wrong claim.
- **Settling a claim means running something** and writing down what it printed. A claim reasoned
  out is corroborated at best.
- **Decisions are short records**, dated, with who made them and on what evidence. A decision changes
  by a new record that supersedes it, or by a dated amendment beneath it; nothing is rewritten.
- **Each stage has an acceptance list and a falsifier**: a result that means the design is wrong, at
  which point the stage stops instead of being tuned around (`docs/ROADMAP.md`).
- **Measure before claiming**, with the idle baseline beside every latency number.
- **Independent review before anything that can do harm is wired in**, by a reader who did not write
  it. The emergency blow's wiring had six reviews before 0.1.10 (D61), after two of its engine (D55,
  D60).
- **Experiments act only on processes they started**, never on a live session, a browser or a
  resident service chosen by name; and nothing that loads the machine runs without a chosen time
  (D15).
- **Nothing persistent as a side effect.** No scheduled task, registry write, `PATH` change, service
  or hotkey left behind by a test or another task; starting at logon, binding the blow's hotkey and
  turning on act mode are each the owner's explicit choice.
- **One commit per finished stage**, named `headroom 0.X.0 — <what landed>`, with the selftest green.

# Roadmap {#roadmap}

`docs/ROADMAP.md` holds each stage as a checklist, with its acceptance list, its numbers and its
falsifier.

| Stage | Version | Scope | State at 0.1.11 |
|----------------|---------|----------------------------------------|---------------------------------------|
| Scaffold | 0.0.1 | The build, the verb table, the ledgers | done |
| Stage 0 | none | Experiments that settle the [T] claims | mostly done; open: the harness's own UI inside the bucket (T6), the focus and audio rule with a person at the keyboard (T8), VRAM of a paused process (T11), and the owner's day-zero experiment (spec Appendix C) |
| Stage 1 | 0.1.0 | The CPU core: the bucket, the fence and the knob, `run`, act mode, journal and guard, tray, flyout and hotkeys, autostart | done; every acceptance item met |
| Stage 2 | 0.2.0 | Memory ladder and disk-space watch | built; disk item met; memory item not met (8.0 s against 5 s, F42), its fix (D59) built and not yet measured under pressure |
| Stage 2b | 0.2.1 | The emergency blow | built; a blow of the whole session fires only on a press and hold on the tray panel (0.1.10), and none has been fired for real; open: launched trees ended through their jobs, the WSL step's bounded wait and fallback, the two smaller tray controls, and five acceptance items, among them the WSL step on a test distribution and one real blow by the owner |
| Stage 3 | 0.3.0 | The VRAM gate and admission for agents | not built |
| Stage 4 | optional | Closed-loop level from the probe, per-app profiles, network priority, per-rule hard caps | not built |

**Next.** The pause's latency (D59): memory read at every tick and a pause on a fast fall are built
and pass the scripted tests; they are measured again under real pressure, with a faster eater too.
If the item is still not met, a per-tree commit cap (designed as opt-in in spec §9, and not yet
built) is built and made the default for launched trees, as stage 2's falsifier says. Quiet tests
that are not about the ladder get scripted, roomy memory readings (D58). 0.2.0, the first packaged
release, follows (D57).

**Stage 3** gates GPU work: a second GPU job that would not fit is queued or refused with a clear
message; an over-commit alert names the processes involved; and `status --json` and a stdio MCP
server return consistent headroom figures, so an agent can ask before it fans out (spec §10,
§11.2). No GPU vendor library is ever loaded into the daemon, the one process that must not die
(spec §10). `headroom mcp` is in the verb table already and exits 5, "not built".

**The falsifiers**, proposed in `docs/ROADMAP.md` until the owner confirms them. Stage 0: the
day-zero experiment leaves the desktop sluggish, so the bottleneck is not CPU scheduling (not run
yet). Stage 1: probe p95 above three times idle at every level with the burner in the bucket, or
descendants of a wrapped Node harness escaping the tree job; neither happened. Stage 2: trimming and
pausing cannot restore the margin against an eater that allocates quickly, so hard per-tree caps
must become the default. Stage 2b: the desktop does not come back usable after a real blow. Stage
3: jobs the gate admitted still spill to system memory.
