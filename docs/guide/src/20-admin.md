```{=latex}
\hrpart{II}{Administrator Guide}{For whoever sets Headroom up and answers for it: its files and
names, starting at logon, every configuration key, act mode and the classifier, the safety model,
the security notes, logs and diagnostics, and how to remove it without a trace.}
```

# Files, folders and names {#files}

Headroom is two programs and one folder of state. It installs nothing else.

| What | Where | Notes |
|----------------------|-------------------------------|-----------------------------------------------|
| `headroom.exe` | where you unzipped it, or where `build.bat` put it: the root of the repository | The console program, with every verb. |
| `headroomw.exe` | beside `headroom.exe` | The same program, linked without a console window: what the logon task starts. |
| State folder | `%LOCALAPPDATA%\headroom` | Per user, made when first needed. `HEADROOM_STATE` names another (for tests). |
| Config | `headroom.toml` in the state folder | Yours. Headroom reads it and never rewrites it (D44). `HEADROOM_CONFIG` names another file (for tests). |
| Remembered rules | `remembered.toml` in the state folder | Written by `headroom tag ... --remember` and the tray's *Remember these choices as rules*; read after the config. |
| Journal | `journal.jsonl` in the state folder | What Headroom changed and how to undo it, written before each change and replaced atomically (spec §13.4). |
| Log | `log.jsonl`, then `log.1.jsonl` | The enforcement log; past 8 MB it rolls to `log.1.jsonl`, one older generation kept (D36). |
| Pipe | `\\.\pipe\headroom` | The daemon's door for `run` and the other commands. `HEADROOM_PIPE` names another (for tests). |
| Single-instance names | `Local\headroom-daemon-<pipe>`, `Local\headroom-state-<hash>` | One daemon per pipe name and one per state folder (D51). |
| Tree jobs | `Local\headroom-tree-<pid>-<time>` | One job object per launched tree, named by its root's process ID and creation time. |
| Logon task | `headroom`, in the Task Scheduler's root folder | Exists only after `headroom autostart on` (chapter \ref{autostart}). |

`config --path` prints where the config file is. `headroom config --init` writes the commented
default file there if none exists; it never overwrites one.

**Variables.** `HEADROOM_STATE`, `HEADROOM_PIPE` and `HEADROOM_CONFIG` exist so that tests never touch a
real daemon's state. The daemon and its guard read a few more, named `HEADROOM_TEST_...` (scripted
memory, disk and foreground readings, a shifted memory reading, holds for timing tests), and only
when the daemon is not on the default pipe: the daemon you run can never be fed a script. A command started by `headroom run`
sees `HEADROOM`, `HEADROOM_CORES` and `HEADROOM_WHY` (chapter \ref{first-steps}).

# Starting at logon {#autostart}

```powershell
headroom autostart on
headroom autostart status
headroom autostart off
```

`on` registers a scheduled task named `headroom` that starts `headroomw.exe daemon` at your logon,
with the highest run level and no console window (D48). Only this command creates the task and only
`off` removes it; nothing else in Headroom registers anything. Run it from an elevated terminal:
when the Task Scheduler refuses access, it exits with code 4.

The task, as registered:

| Setting | Value | Why |
|--------------------|----------------------------|-----------------------------------------------|
| Trigger | your logon, 5 s after it | the shell first |
| Run level | highest | the daemon is meant to run elevated (spec §13.1) |
| Program | `headroomw.exe daemon`, in the folder of `headroom.exe` | no console window at logon |
| Priority | 4 | a task's default of 7 would start the governor at Below Normal with low I/O and memory priority, the very settings it hands out |
| Instances | one; a second start is ignored | one governor |
| Time limit | none | a governor runs all day |
| On failure | started again up to three times, a minute apart | |
| On battery | starts, and keeps running | |

Whether the daemon also demotes what it did not start is `[general] act` in the config, never a
flag frozen into the task. The task takes effect at the next logon; a daemon already running keeps
running after `off` (`headroom daemon --stop` ends it). If you move the programs, run
`headroom autostart on` again. Once started, the daemon raises itself to High priority.

Who restarts a daemon that died is still open: its guard undoes its work, and the task's restart
setting is not relied on (spec §13.1).

# Configuration reference {#config}

The configuration is a TOML file, `%LOCALAPPDATA%\headroom\headroom.toml` (D44). Everything in it is
optional: a missing key keeps its default, and a missing file means every default. Appendix
\ref{app-config} reproduces the default file exactly as `headroom config --defaults` prints it.

**How it is read.** The daemon reads the file when it starts and again whenever it changes. A file
that does not parse, or that holds a value out of range, is refused as a whole, with the line
number where there is one, and the daemon keeps the settings it had; the tray icon turns amber and
the log says why. Unknown tables and keys are warnings, so a typo is seen and harmless. Headroom
never rewrites this file: it writes the commented default only where there is none (`config
--init`, or the tray's *Open the config*). The knob's position and the on/off state live in the
journal, so `level` and `enabled` give only their first values, and a later edit of either applies
as a turn of the knob or a toggle.

**The format** is a subset of TOML: tables, arrays of tables, strings in either kind of quotes,
numbers, booleans, lists (which may span lines) and inline tables, with `#` comments. Text must be
quoted: `reserve = first` is refused.

```powershell
headroom config                  # the settings in force, as config text, with warnings
headroom config --path           # where the file is
headroom config --defaults       # print the commented default file
headroom config --init           # write the commented default file, if there is none
headroom config --check          # validate the file, or --check FILE for another
```

**Sizes** are written in quotes: a number with `B`, `KiB`, `MiB`, `GiB` or `TiB` (or `KB`, `MB`,
`GB`, `TB`, powers of ten), a percentage of a total (`"10%"`), or `max(a, b)` and `min(a, b)` of
those, as in `"max(4GiB, 12.5%)"`.

**Hotkeys** are written `"Ctrl+Alt+VolumeUp"`: any of the modifiers Ctrl, Alt, Shift and Win, and one
key: a letter, a digit, F1 to F24, VolumeUp, VolumeDown, VolumeMute, MediaNext, MediaPrev,
MediaPlayPause, MediaStop, Space, Pause, ScrollLock, Insert, Home, End, PageUp, PageDown, the arrows
(Up, Down, Left, Right), Backspace, Delete, Escape, Tab or Enter. Case does not matter. `"none"`
leaves a hotkey unbound.

## [general]

| Key | Default | Values | What it does |
|--------------|-----------|--------------|--------------------------------------------------|
| `enabled` | `true` | true, false | The governor on or off at first start; after that `headroom toggle` decides, and the state is kept in the journal. |
| `act` | `false` | true, false | Also demote what Headroom did not start: rule, behavior and tag trees (D42). The same as `daemon --act`. |
| `tick_ms` | `500` | 100 to 5000 | The daemon's loop. |
| `snapshot_ms` | `1000` | 200 to 60000, not below `tick_ms` | The full process snapshot, and with it classification (D25). |
| `level` | `2` | 0 to `max_level` | Physical cores kept for you, at first start; after that the knob decides. |
| `max_level` | `4` | 0 to 64 | The knob's top. It never exceeds half of the physical cores. |
| `reserve` | `"first"` | `"first"`, `"last"` | Which cores are kept away from the bucket (D38). |
| `bucket_may_control` | `false` | true, false | Whether a process inside the bucket may turn the knob or the governor, pause or resume a tree, tag, or stop the daemon (D45). |

## [hotkeys]

| Key | Default | What it does |
|----------|-------------------------|------------------------------------------------------------|
| `up` | `"Ctrl+Alt+VolumeUp"` | One more core kept for you. |
| `down` | `"Ctrl+Alt+VolumeDown"` | One fewer. |
| `toggle` | `"Ctrl+Alt+VolumeMute"` | The governor off or on. |
| `blow` | `"none"` | Opens the emergency blow's question; it never fires the blow (D61). Bind it yourself, for example `"Ctrl+Alt+Shift+Backspace"`. |

The hotkeys are registered system-wide by the daemon on the default pipe, and released when it stops.

## [ui]

| Key | Default | Values | What it does |
|------------|---------|------------|------------------------------------------------------|
| `tray` | `true` | true, false | Show the tray icon. |
| `flyout` | `true` | true, false | Show the flyout. |
| `flyout_ms` | `1500` | 200 to 30000 | How long the flyout stays, in milliseconds. |

## [protect]

| Key | Default | Values | What it does |
|--------------------|---------|-------------|--------------------------------------------------|
| `foreground_grace_s` | `3` | 0 to 3600 | Seconds the foreground app's protection lingers after the focus moves. |
| `audio_grace_s` | `5` | 0 to 3600 | Seconds an audio program's protection lingers after its audio stops. |
| `games` | `[]` | image names | Programs never demoted, such as games with anti-cheat. |
| `never_touch` | the desktop's own processes, terminals, Task Manager, Headroom and one GPU monitor (Appendix \ref{app-config}) | image-name patterns | Programs in your session that are never demoted. Processes of other users and sessions need no entry (D16). |

A console host (`conhost.exe`, `OpenConsole.exe`) that is a member of a tree job serves that tree's
console and belongs to the tree, despite the list (D27).

## [bucket]

Set per process, and only ever lowered (D23).

| Key | Default | Values |
|------------------|------------------|---------------------------------------------------------|
| `priority` | `"below_normal"` | `"below_normal"`, `"idle"` |
| `io_priority` | `"low"` | `"very_low"`, `"low"`, `"normal"` |
| `memory_priority` | `"low"` | `"very_low"`, `"low"`, `"medium"`, `"below_normal"`, `"normal"` |

## [behavior]

The catch-all rule (spec §5.4): a tree nobody named that works hard while the machine is busy. It
needs act mode.

| Key | Default | Values | What it does |
|------------------|--------|--------------|-------------------------------------------------------|
| `enter_cores` | `2.0` | 0.1 to 1024 | Core-equivalents a tree must sustain, averaged over `enter_seconds`. |
| `enter_seconds` | `3` | 1 to 600 | The averaging window. |
| `system_cpu_min` | `0.70` | 0 to 1 | How busy the whole machine must be. |
| `exit_cores` | `0.5` | 0 to 1024, below `enter_cores` | A tree leaves when it stays below this ... |
| `exit_seconds` | `15` | 1 to 3600 | ... for this long, or at once when it gains the focus or audio. |

## [away]

| Key | Default | Values | What it does |
|------------------|--------|--------------|-------------------------------------------------------|
| `idle_seconds` | `180` | 1 to 86400 | With no input for this long, and no audio, the fence drops to level 0. A locked session is away at once. |

## [blow]

The emergency blow (D52, D53, D61; chapter \ref{blow}).

| Key | Default | Values | What it does |
|------------|--------|--------------|-------------------------------------------------------|
| `keep` | the Claude desktop app and Claude Code sessions, by path pattern | names or path patterns | Your exemption list: programs that survive a blow. An entry with a path separator matches the full path; any other matches the image name. Empty it to keep nothing. |
| `restart` | `[]` | full paths | Programs or shortcuts opened again afterwards, as a double-click would. Empty: a bare desktop. |
| `wsl` | `true` | true, false | Ask WSL to shut down after a blow. |
| `button` | `true` | true, false | Show EMERGENCY BLOW in the panel and the menu. With `false` the hotkey and `--fire --yes` have no panel to open, so the blow cannot be fired at all. |
| `confirm` | `true` | true, false | The one question. With `false`, EMERGENCY BLOW itself fires on a press and hold. |

The desktop itself and Headroom always survive: that list is built in and not yours to clear.

## Rules: [[rule]]

```toml
[[rule]]
name  = "build driver"
match = { image = ["msbuild.exe", "ninja.exe", "cargo.exe", "make.exe"] }
class = "heavy"
```

| Key | What it holds |
|----------|-----------------------------------------------------------------------------|
| `name` | A name for the log and for `why`. Optional. |
| `match` | One or more of `image`, `path`, `ancestor_path` and `command_line`, each a pattern with `*` and `?`, or a list of patterns. Matching ignores case. |
| `class` | `"heavy"` (the default): into the bucket, with what it starts. `"protect"`: never demoted; matches by `image` or `path` only. |

**Any `[[rule]]` in the file replaces all three built-in rules** (the build drivers, the encoder,
and the coding-agent sessions); copy the ones you want to keep from Appendix \ref{app-config}. The
remembered rules are added to whichever are in force. Match a full path or a path pattern whenever a
name could be shared: on the development machine `claude.exe` names both the Claude desktop app and
the Claude Code command-line program (D18). An `ancestor_path` rule makes heavy what a matching
process starts, not the process itself.

## [ram]

The memory ladder (chapter \ref{memory-disk}).

| Key | Default | Values | What it does |
|------------------|--------------------|--------------|------------------------------------------------|
| `margin` | `"max(4GiB, 12.5%)"` | a size; % of physical memory | Available memory kept clear of the bucket. Above half of physical memory, half is used. |
| `commit_headroom` | `"10%"` | a size; % of the commit limit | Commit kept free, against the live limit. Above half of the limit, half is used. |
| `allow_kill` | `false` | true, false | Accepted and checked, but the ladder's last level is not built in 0.2.0: with `true` it still only warns. |
| `gate_wait_s` | `600` | 0 to 86400 | How long `headroom run` waits at a shut gate before it starts anyway; 0: it never waits. |

## [vram]

| Key | Default | What it does |
|----------|-----------|------------------------------------------------------------------|
| `margin` | `"1.5GiB"` | For stage 3's VRAM gate, which is not built. Read and checked; changes nothing in 0.2.0. |

## [disk]

The disk-space watch (chapter \ref{memory-disk}).

| Key | Default | Values | What it does |
|----------------|-----------|--------------|------------------------------------------------|
| `warn_free` | `"15GiB"` | a size; % of the volume | The warning line, per volume (D29). |
| `critical_free` | `"5GiB"` | a size; % of the volume | Below it, the bucket's writers are paused. If it is not below `warn_free`, the warning line is raised to one and a half times it. |
| `volumes` | `[]` | paths | The volumes to watch. Empty: the system volume and the volume of the daemon's `TEMP` folder. |

A bucket tree's working folder on another volume is not watched yet (D58): list that volume here
to have it watched.

# Act mode, the classifier, rules and tags {#classifier}

## The classes

In act mode, at every snapshot (once a second), the daemon's classifier sorts every process of the
machine into one of four classes, first match wins (spec §5). Without act mode the daemon does not
run the classifier at all: it governs only the launched trees.

1. **Never-touch.** A process of another user or of another session, one that cannot be opened,
   one whose image is on `[protect] never_touch` or `games`, or one that a *protect* tag or rule
   names. The governor never demotes, pauses or trims it, and a never-touch process is never the
   root of a tree, so a rule or tag that names one cannot sweep up what it started. Only the
   emergency blow, which has lists of its own, reaches some of these.
2. **Protected.** The foreground window's app family and every audio program's family, with their
   grace periods. While the session is locked, nothing is protected by focus; audio still protects
   (D26).
3. **Heavy.** By rule, by tag or by behavior: into the bucket, with what it starts.
4. **Neutral.** Everything else: left alone. This is the default; there is no list of everyday
   programs to keep.

`headroom observe` prints this sorting live and acts on nothing.

## Rules and lineage

A rule tree is the matching process and everything descended from it. Parent links are checked
against creation times, because Windows reuses process IDs: a link is kept only when the parent
started before the child (A9, D60). Rules should name long-lived drivers (a build system, an
encoder, a test runner); short-lived workers are covered because they descend from the driver.

## The behavior rule

A tree that nobody named, that sustains `enter_cores` (2.0) core-equivalents over `enter_seconds`
(3 s) while the whole machine is at least `system_cpu_min` (70%) busy, is demoted until it calms
down: below `exit_cores` (0.5) for `exit_seconds` (15 s), or at once when it gains the focus or
audio. The tree is rooted at the deepest process whose subtree carries the load and which may itself
be demoted: the build driver, not the shell, the harness or the desktop app above it (D28).
Measured at these thresholds: an unwrapped 16-thread burner was demoted 2.33 s after it started and
a 12-thread one after 2.21 s, a 4-thread one on a machine 31% busy was left alone, and the calm
tree was released 16.9 s after its burn ended (F35).

## Tags

```powershell
headroom tag                                  # the tags in force
headroom tag 4242 heavy                       # that process and its descendants, into the bucket
headroom tag backup.exe protect --remember    # never demoted, now and after a restart
headroom tag backup.exe neutral --remember    # the tag off, and the remembered rule gone
```

A process ID tags that process and its descendants; a name or a path pattern tags every match.
`heavy` makes a tree, like a rule made at run time; `protect` makes it never-touch; `neutral` takes
the tag off. A tag lasts as long as the daemon runs. `--remember` also writes it as a rule to
`remembered.toml` (for a process ID, by its program's path), and `neutral --remember` takes that
rule out again. The tray menu's *Treat as heavy* and *Never demote* do the same for the busiest
processes outside the bucket and for the heavy trees' roots (D47).

## What act mode does

With `[general] act = true` or `daemon --act`, the daemon demotes, process by process, every tree the
classifier calls heavy (spec §6.5, D42):

- each setting is only lowered: the class, the I/O priority and the memory priority move down to the
  bucket's value if they are above it, and the affinity is narrowed to the fence;
- the journal lists each demotion before it is made; a child born after its parent's demotion is
  recorded with its parent's *original*, so releasing it gives it what it would have had;
- release compares first: a value is put back only if it is still the one Headroom set, and a value
  someone else changed is left alone and logged (D22);
- never a process a launched tree's job holds (its job governs it), never Headroom itself, and never
  a coding-agent session's own process (D40);
- no job objects: these trees are already running, and a running Node-based root is never put into a
  job (D24).

Without act mode, rules, tags and the behavior rule change nothing, and the tray menu's *Treat as
heavy* and *Never demote* stay empty: the daemon governs only the launched trees.

A supervised ten-minute run of act mode on live coding-agent sessions, with the user away
throughout (so the fence stood at level 0 and only priorities moved), demoted 58 processes by the
harness rule, touched no session process, and at the clean exit put back all 24 demoted processes
still running; 355 other processes were unchanged before and after (`docs/ROADMAP.md`, stage 1).

## Coding-agent sessions

Coding-agent sessions on the development machine are started by a desktop app, not from a shell, so
there is no launch command to wrap: sessions enter the bucket by rule (D40). The built-in rule, by
the path pattern `*\claude-code\*\claude.exe`, marks each session process; what it launches (its
tool shells, the builds and tests under them, its MCP servers) is demoted per process, and the
session process keeps its priority. For work you start from a shell, `headroom run` remains the way
into a job.

# The safety model {#safety}

Headroom is a governor running on the machine it governs, usually with the full administrator
token. It is built around nine invariants that are never negotiated (spec §16.1).

::: {.note title="The nine invariants"}
1. Never touch PROTECTED or never-touch processes.
2. Never leave a process suspended without a journal entry and a living guard.
3. Off and clean exit restore everything.
4. No kill-on-close on any job the tool owns.
5. The elevated daemon never creates processes on a client's behalf and never elevates anything.
   Pipe input is untrusted: validate it, and only act on processes in the caller's session.
6. Fail open. If the daemon is down, wrapped commands still run.
7. No automatic kill unless explicitly enabled.
8. Every enforcement action is logged with its reason.
9. Hysteresis on every transition. No flapping.
:::

## The journal and the guard

**No journal entry, no restriction (D50).** Before Headroom adopts a tree, demotes a process or
suspends one, it writes that to the journal, and the journal is replaced atomically. If the journal
cannot be written, nothing is suspended, demoted or adopted (the wrapper then runs the command on its
own, demoted), and a daemon whose first journal write fails does not start.

**The guard.** The daemon starts a guard, a second Headroom process with no window, and hands it its
own duplicate of every tree job's handle *before* the tree's process is put in the job (D19, D35).
It matters: once the last handle to a job closes, its limits stay in force, its name is gone, and
nothing can reach it again (F14). The guard waits on the daemon's process; if the daemon dies, it
lifts every fence, resumes everything listed as suspended, and puts back every original setting that
still holds Headroom's value. The daemon checks its guard at every tick and replaces one that dies,
handing the new one every job (D37).

**The suspend ledger.** Suspensions count: two need two resumes (F15). So Headroom suspends a process
at most once, lists it in the journal before the call, and resumes it exactly once, by the daemon,
the guard or the next daemon, each finding it again by process ID and creation time (D20). A process
that is there, suspended, and will not resume is never forgotten (D51).

**One restorer at a time.** There is one daemon per state folder; a daemon started while a dead
daemon's guard is still restoring waits for it; and once a stopping daemon's final restore has begun,
every request but a status read is refused (D50, D51).

## Lower only, and compare before restoring

Headroom never raises the priority of a process it governs: a process its launcher started at Idle
stays at Idle (D23). Tree
jobs carry no priority-class limit, because a job's limit raises lower members as well as lowering
higher ones (F19). On release, a setting goes back only if it still holds the value Headroom set
(D22). So Headroom composes with other tools that lower priorities.

## What Headroom changes on the system

- The priority class, I/O priority, memory priority and affinity of processes in the bucket;
- job objects for the trees `headroom run` starts, with the fence as their affinity limit, never
  kill-on-close and never breakaway;
- suspensions: a paused tree, the memory ladder's pause, the disk watch's pause, and the first step of
  a blow;
- the working sets of idle or paused bucket processes, trimmed while memory is short, and of every
  tree the ladder or the disk watch pauses;
- its own priority (High) and its own files in the state folder;
- the configured hotkeys (three by default, four once you bind the blow's) and a tray icon while
  the daemon runs, released when it stops;
- the logon task, only if you ran `headroom autostart on`;
- processes ended, only by the emergency blow fired by a person, or by
  `headroom blow --fire --only-under` when you run it.

## What it never does

- No kernel driver and no Windows service (D1, D6); nothing is injected into another process.
- No network connection. It reads the system's table of listening TCP sockets to tell servers apart
  (D41); its selftest opens one loopback socket of its own for a moment to check that reading.
- No registry writes of its own; the logon task lives in the Task Scheduler.
- No process started for a client, and nothing elevated (invariant 5). The only process the daemon
  starts itself is its guard; what the tray opens, and what follows a blow, is started through the
  desktop shell with your ordinary token.
- No change to a process of another user or another session (D16). The one reach beyond your
  session is the blow's WSL step, which asks WSL itself to shut down (`[blow] wsl`).
- No automatic kill (invariant 7).

# Security notes {#security}

**Not a security boundary.** Headroom constrains cooperative software that runs as the same user
(spec §3). Anything that runs as you can stop the daemon, or edit `headroom.toml` and
`remembered.toml`, which are writable by everything you run: a process in the bucket could turn
`act`, `enabled` or `bucket_may_control` in `headroom.toml`, or add rules (a *protect* rule, say)
to `remembered.toml`. A reload that changes `act`, `enabled` or `bucket_may_control` is logged
with what changed, and a change of `act` or `bucket_may_control` shows the flyout (D45).

**Elevation.** The program's manifest is `asInvoker`: the same program is the wrapper, the command
line and the daemon, so it never asks for elevation itself, and gets it only from how it is started
(D12). The daemon is meant to run elevated in your session; `headroom run` and the other commands
run at their caller's level, and the wrapper starts its command at the caller's own level, never
higher. On the development machine UAC is off, so all of them ran elevated; with UAC on, the split
is designed but untested (D30).

**The pipe.** Only the user who runs the daemon may open its pipe: its access list holds that user
and nothing else. Remote clients are refused, and the daemon takes the first instance of the name,
so nobody can squat it. Every request is untrusted input. A run request is honored only for a
process that is a direct child of the caller, both running as this user in this session, with every
thread still suspended, under 30 s old, and not Headroom itself (D34); and it can only lower. A
process inside the bucket may read the status and use `run`, but may not turn the knob or the
governor, pause or resume a tree, tag, stop the daemon, or open the blow's question, unless the
config says `bucket_may_control = true` (D45, D52).
When the process table cannot be read, a caller counts as inside the bucket: the check fails closed.
Lineage follows parents, so a process re-parented through a scheduled task or WMI is outside its
tree.

**The state folder** is writable by unelevated processes on a machine with UAC on. So the elevated
daemon starts nothing named there: the journal names nothing to execute, and the `[blow] restart`
entries in the config are opened through Explorer with your ordinary token, never by the daemon
(invariant 5, D53). The guard uses a job handle value read from the journal only if the journal
names it as the guard and the value is a job handle it holds (D35, D37).

**The emergency blow** fires only on a hardware press and hold on the panel, which a posted, sent or
synthesized input cannot produce; the documented exception is input injected by a program with
UIAccess rights (D61). A test's daemon never fires a blow of the whole session. The daemon ends a
tree for a client (`--fire --only-under --daemon`) only when the client runs in its session with at
least its integrity level; anyone else uses the command's own, in-process form, with their own
rights.

# Logs and diagnostics {#logs}

## The enforcement log

Every action and every refusal is logged with its reason (invariant 8, D36), by the daemon and the
guard, and by `headroom blow --fire --only-under` when it works without the daemon: one JSON object
per line in `log.jsonl`. Each line has `t` (local time with its offset from UTC, to the
millisecond), `event`, and the fields that name what was acted on (`pid`, `root`, `job`, `image`,
`client`); most also carry `why`. Each line is a single append, so the writers never interleave;
past 8 MB the file rolls to `log.1.jsonl`.

```powershell
headroom log                 # the last 50 lines, readable
headroom log --tail 200      # more
headroom log --json          # the lines as written
headroom log --follow        # keep printing as lines arrive
headroom why 4242            # every line about one process ID, as pid or root
headroom why ninja.exe       # every line about one program
```

`why` reads both files. Refusals are logged as well as actions, because "why did the daemon not take
my command" is the first question a fail-open run raises.

| Area | Events |
|----------------|---------------------------------------------------------------------------|
| The daemon | `daemon_start`, `daemon_stop`, `config`, `config_refused`, `config_warning`, `hotkeys`, `ui_failed`, `journal_failed`, `journal_ok`, `journal_unreadable`, `recover`, `recover_wait`; a test's daemon also writes `scripted_sensors` |
| The guard | `guard_restore`, `guard_restart`, `guard_failed` |
| Launched trees | `adopt`, `refused`, `exempt`, `reapply`, `member_lowered`, `tree_end`, `restore`, `unreachable` |
| Act mode and tags | `demote`, `release`, `tag` |
| The knob, the governor and away | `level`, `on`, `off`, `away`, `back` |
| Suspensions | `freeze`, `thaw`, `pause`, `unpause`, `pause_skipped`, `resume_failed` |
| Memory | `ram_level`, `ram_warn`, `ram_pause`, `ram_resume`, `squeeze`, `unsqueeze`, `member_squeezed`, `member_unsqueezed`, `trim`, `gate_wait` |
| Disk | `disk_level`, `disk_warn`, `disk_pause`, `disk_resume` |
| The blow | `blow_panel`, `blow_asked`, `blow`, `blow_end`, `blow_spared`, `blow_survivor`, `blow_refused`, `blow_after`, `blow_wsl`, `blow_restart`, `blow_after_cut`, `blow_after_skipped` |

## Status

`headroom status` prints one line: the daemon's process ID, on or off, the level, the fence, away
(locked or idle), the trees and how many are paused, the processes demoted or "not acting on other
processes", the tags, the guard's process ID, the memory reading against the margin with the commit,
each watched volume's free space and level, and, in capitals, a refused config or a journal that
cannot be written. `--json` returns the same as one object, for scripts. With no daemon running,
the verbs that need one say so and exit with code 2.

## Other checks

| Command | What it tells you |
|----------------------------|------------------------------------------------------------|
| `headroom observe` | What the classifier would do now, live; changes nothing. |
| `headroom config --check` | Whether the config parses, its warnings, and the line of a refusal. |
| `headroom ui --check-hotkeys` | For the knob's three hotkeys (not the blow's): can be registered, not bound, not a hotkey, in use by another program (a running daemon holds them), or refused by Windows; exit code 2 if one is unusable. |
| `headroom blow --list` | What a blow would end now, and what would survive; ends nothing. |
| `headroom autostart status` | Whether the logon task exists, what it starts, and its last result. |
| `headroom selftest` | Offline checks of every module; exit 3 if one fails. |
| `headroom --about` | A self-description as one JSON line: version, stage, verbs, and whether a daemon answers. |

Exit codes are in Appendix \ref{app-commands}.

# Uninstalling {#uninstall}

1. Remove the logon task, from an elevated terminal: `headroom autostart off`.
2. Stop the daemon: `headroom daemon --stop`, or *Quit Headroom* in the tray. It restores everything
   it changed before it ends, and its guard leaves once it sees the clean journal.
   `headroom status` then says that no daemon is running.
3. Delete the state folder, `%LOCALAPPDATA%\headroom`: the config, the remembered rules, the journal
   and the logs.
4. Delete the folder that holds the programs.

That is all. Headroom installs no driver and no service, writes nothing of its own to the registry,
and changes no `PATH` unless you did. Processes started by `headroom run` while no daemon ran keep
the demotion they were born with until they exit, and a launched tree stays in its job, without
limits, until its processes end.
