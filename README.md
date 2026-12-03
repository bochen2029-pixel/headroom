# Headroom

A resource governor for Windows 11 that keeps the desktop responsive while heavy background work runs:
compiles, renders, and fleets of coding-agent sessions that each fan out tool processes. Heavy process trees go
into a *bucket* that runs at lower priority on fewer cores. Your side of the machine is never limited.

Free, open source, MIT. One small native program with verbs: no driver, no service, no DLL injection, no network,
no third-party code. Until the first packaged release, which comes with version 0.2.0, it is built from source
with `build.bat`.

> **Status: 0.1.7, a preview.** Stage 1, the CPU core, is built and its acceptance list is met on the machine it
> was developed on. Stage 2 (memory and disk space) and the emergency blow are in progress. **By default it
> governs only what `headroom run` starts**; demoting what it did not start (`act`), and starting at logon, are
> each yours to turn on.

![The tray icons at each state, the flyout and the panel](docs/img/ui-preview.png)

## Why

When a dozen agent sessions each start a compiler, every meter says the machine is fine, and the mouse, the
audio and the window you are typing in stutter. The usual answers work per process and by name: a priority
class, Efficiency mode, a rule in Process Lasso. A build or an agent's tool call is a tree of short-lived
processes, most of them gone before a per-process rule has seen them.

Headroom works on trees. What `headroom run` starts is in the bucket before its first instruction runs, and so is
everything it starts after that. With `act` on, heavy trees it did not start are found within a second or two and
demoted process by process. And it only ever lowers: nobody is raised to make them faster, the hogs are demoted.

## What it does

- **The bucket.** `headroom run -- <command>` runs a command at Below Normal CPU priority, low I/O priority and
  low memory priority, set while it is still suspended and inherited by everything it starts. With the daemon
  running, the tree also gets a job object of its own and runs on fewer cores (the fence). A priority its
  launcher chose lower than that, Idle for example, is never raised.
- **The knob.** Level 0 to 4: how many physical cores are kept away from the bucket for you (default 2). Turned
  with three hotkeys (Ctrl+Alt+Volume Up, Down and Mute, so a keyboard's volume knob with Ctrl+Alt held is the
  knob), from the tray, or with `headroom level`.
- **Focus and away.** A bucketed program whose window you bring to the front gets its limits lifted at once and
  back three seconds after it leaves the front. When you lock the session or stop touching it, the bucket may
  use every core; the first touch of the mouse takes them back.
- **`act`** (off by default). The classifier demotes what it calls heavy: the tool processes of coding-agent
  sessions, matched by path rules, and any background tree that sustains a heavy load no rule names. Never the
  sessions themselves, the foreground, programs playing audio, the desktop's own processes or protected ones.
- **Undo.** Every change is written to a journal first, and a separate guard process holds what it needs to
  undo it. If the daemon dies, the guard lifts every limit and restores every original setting. Off, and a clean
  exit, restore everything too.
- **A log.** Every action and every refusal is logged with its reason: `headroom log`, and `headroom why <pid>`
  for one process.
- **A config file** (`headroom.toml`) that is yours: rules, protected programs, thresholds, hotkeys. Reloaded
  when it changes, never rewritten by the program.
- **A tray icon** that shows the level, a flyout with the state, and a panel.

## The emergency blow

![The panel with the EMERGENCY BLOW button](docs/img/ui-panel.png)

One red control for a machine that has slowed to a crawl when a reboot would take longer: it ends everything in
your session at once and leaves the desktop standing, along with the programs on your keep list. Unsaved work in
what it ends is lost; that is its price. It is never automatic.

What is built and tested in 0.1.7:

- **The plan and its preview.** `headroom blow --list` shows what the blow would end right now and what would
  survive, with the memory it would give back. It ends nothing.
- **The panel**, opened from the tray icon, with its one confirmation (`headroom ui --demo 60` shows the icon and
  the panel on their own; there the button only prints).
- **The engine**, on request, for one process tree: `headroom blow --fire --only-under PID` ends that tree, whole,
  and nothing else. Every target is suspended first under the journal, then ended, in passes until none is left.

What is not: **the button that ends the whole session is not wired up yet.** That, a CLI form for the whole
session, the WSL step and the smaller controls (end one tree from a list, shut down WSL alone) are stage 2b.

## Safety: what it changes on your machine

It is a governor, so it changes other programs. Read this before you run it.

- It **lowers** the CPU priority class, I/O priority and memory priority of processes in the bucket, and limits
  the cores they may use (job objects, or per process with `act`). It never raises anyone.
- It **can suspend** a tree, when you ask (`headroom pause`, `headroom pause PID`). Each suspension is written to
  the journal first, and the guard resumes it if the daemon dies.
- It **ends processes** only when you fire the blow on a tree. There is no automatic kill.
- By default it acts only on what `headroom run` starts. `act` is a switch in the config or `headroom daemon
  --act`; the logon task exists only after `headroom autostart on`.
- It has run on one machine only, a desktop with UAC turned off. Running with UAC on, other CPUs (hybrid P- and
  E-core designs in particular) and other Windows builds are untested.

The invariants it is built around, from the [spec](headroom-spec-draft.md) (§16.1):

1. Never touch protected or never-touch processes.
2. Never leave a process suspended without a journal entry and a living guard.
3. Off and clean exit restore everything.
4. No kill-on-close on any job the tool owns.
5. The elevated daemon never creates processes on a client's behalf and never elevates anything. Pipe input is
   untrusted, validated, and only acted on for processes in the caller's session.
6. Fail open. If the daemon is down, wrapped commands still run.
7. No automatic kill unless explicitly enabled.
8. Every enforcement action is logged with its reason.
9. Hysteresis on every transition. No flapping.

## How much of this is verified

Measured on one machine: Windows 11 Pro 24H2, an Intel i9-9900K (8 cores, 16 logical processors), 64 GB of RAM,
an NVIDIA RTX 4070 Ti SUPER. The test scripts are in [`tests/`](tests/); each finding below is a row of the
claims ledger, [`docs/CLAIMS.md`](docs/CLAIMS.md), with its conditions in full.

- **Against real compile fleets** (F33). Stand-in agent sessions making tool calls that run MSVC compiles: 6
  sessions of `/MP4` builds, and 16 sessions of single-file calls. Unmanaged, a 55 ms piece of foreground work
  took 1.8 to 2.3 times as long as on the idle machine at the median, 2.7 to 3.6 times at p95, and a 10 ms timer
  woke 18 to 35 ms late at p95 (0.5 ms idle). Under `act`, it took 1.19 to 1.29 times idle at the median and 1.25
  to 1.36 times at p95, with timer wakeups at the idle baseline, and the fleet kept 96 to 102% of its unmanaged
  throughput. With the daemon killed under load, the guard put back 27 of 27 and 32 of 32 demoted processes.
- **The behavior rule** (F35). An unwrapped 16-thread burner no rule names was demoted 2.33 s after it started,
  and a 12-thread one after 2.21 s, with the machine 82% and 76% busy. A 4-thread one at 31% busy was left
  alone. The calm tree was released 16.9 s after its load ended.
- **Its own cost** (F36). With everything on (the classifier once a second over 448 processes, the tray, the
  pipe), the daemon used 0.70% of one core over 60 s, which is 0.044% of the machine, with 4.8 MB of private
  memory. The guard: no measurable CPU and 1.6 MB.
- **The blow's engine** (F39). A stand-in tree of 215 processes that started five more every second was ended in
  one pass, 131 ms inside the engine and 227 ms for the command, while a control tree beside it ran on.
- `headroom selftest` runs 179 checks across every module, starting and ending a few small processes of its own.

Not measured yet: anything of stage 2 under real memory or disk pressure, and the blow on a whole session.

## Building from source

Visual Studio 2022 with the C++ desktop tools. Nothing else.

```
build.bat            headroom.exe and headroomw.exe at the repo root
build.bat spikes     the experiments, into build\spikes\
build.bat tests      the probe and the load generators, into build\tests\
build.bat all        all three
build.bat clean
```

`headroom.exe` is the command line. `headroomw.exe` is the same program linked without a console window, which is
what the logon task starts. Run `headroom selftest` after a build.

## Commands

```
headroom run -- <command> [args]  run a command demoted: Below Normal CPU, low I/O and memory
                                  priority, inherited by everything it starts; exit code passes through.
                                  With a daemon running it also gets its own tree job under the fence
headroom daemon                   the governor: tree jobs, the fence, away mode, the tray and hotkeys,
                                  the journal and the guard; Ctrl+C or `daemon --stop` restores everything
headroom daemon --act             also demote, per process, what the classifier calls heavy
                                  (the same as `act = true` in the config)
headroom autostart on|off|status  start the daemon at your logon (a scheduled task; only this creates it)
headroom status [--json]          on or off, the level, the fence, away, the trees
headroom level 0..4 | up | down   the knob: physical cores kept away from the bucket
headroom toggle | pause | resume  the governor off and on; off lifts every limit
headroom pause PID | resume PID   suspend a tree `headroom run` started, and let it go on
headroom tag PID|NAME heavy|protect|neutral [--remember]
                                  put a program in the bucket, or keep it out, by hand
headroom config [--init|--check]  the settings in force; write or validate headroom.toml
headroom ui --preview FILE.png    draw the tray icons and the flyout; --check-hotkeys tries the hotkeys
headroom ui --demo 60             the tray icon and its panel by themselves, to look at and click:
                                  the EMERGENCY BLOW button ends nothing there, it only prints
headroom blow --list              what the emergency blow would end right now, and what would survive
headroom blow --fire --only-under PID   end that tree, whole, and nothing else
headroom log [--follow]           every action and refusal, with its reason
headroom why <pid|image>          what was done to one process, and why
headroom observe --seconds 60     what headroom would do on this machine, live; changes nothing
headroom selftest                 every module's checks
headroom --help                   every verb, and which stage builds it
headroom --about                  self-description as one JSON line
```

Every verb in the spec's command line is recognised. Those not built yet say so, name their stage and exit 5.

## Design

[`headroom-spec-draft.md`](headroom-spec-draft.md) is the design, and the one place intent lives. Every factual
claim in it about Windows is tagged verified, assumed or to be tested, and every assumed or untested claim is a
task in [`docs/CLAIMS.md`](docs/CLAIMS.md) until a run on the real machine settles it.
[`docs/DECISIONS.md`](docs/DECISIONS.md) records every choice and why, [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md)
maps the design onto `src/`, and [`docs/ROADMAP.md`](docs/ROADMAP.md) lists the stages, each with an acceptance
list and a falsifier: a result that means the design is wrong, at which point the stage stops instead of being
tuned around. [`spikes/`](spikes/) holds the experiments and their protocols.

The documents cite the author's working records: a lab notebook, the raw output of every run, notes on the
development machine, code reviews and a list of questions for the owner. Those are not published; the citations
are kept so that each number can be traced to the run that gave it.

## How it was built

Specification first, then measurement. The spec was written before any code, and the first stage of work was
experiments on the real machine, which contradicted it in several places; each contradiction is a finding in
the claims ledger and an amendment in the spec. Implementation was done by AI coding agents against the spec,
with separate agents reviewing the risky parts (suspension, the config parser, stage 2, the blow) and the fixes
they forced recorded in the decisions log. The commit trailers say so. The human in the loop set the criteria,
made the calls, and gave the go-ahead for every test that loads the machine.

## Roadmap

- **Stage 2, 0.2.0: memory and disk space.** A watermark on available RAM and commit drives a ladder for the
  bucket: hold new launches, trim its memory, pause its newest tree. A watchdog pauses the bucket's writers
  before a volume fills. Kill stays off. The first packaged release comes with this version.
- **Stage 2b: the emergency blow**, wired to the panel and a hotkey for the whole session, with a WSL step and
  smaller controls.
- **Stage 3: the VRAM gate and agent-facing admission.** A GPU job that would not fit is queued or refused, and
  `headroom status --json` and an MCP server tell agents how much headroom there is before they fan out.
- **Stage 4, optional:** closed-loop level adjustment, per-app profiles.

## License

MIT. See [LICENSE](LICENSE).
