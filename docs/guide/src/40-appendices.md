```{=latex}
\hrappendices{The command reference, the default configuration exactly as the program prints it, a
glossary, every measured result with the conditions it was measured under, and the license.}
```

# Command reference {#app-commands}

Every verb and option of `headroom.exe` 0.2.0, taken from `headroom --help` and from each verb's
own usage text, which the verb prints when it is given arguments it does not take.
`headroomw.exe` takes the same verbs; it has no console window and is what the logon task starts.
Square brackets mark what is optional, a bar separates alternatives, and `PID` is a process ID.
Options marked *for tests* exist so that a test can run a daemon of its own without touching the
real one; they are not meant for daily use.

::: {.note title="What the help screen leaves out"}
Several verbs have options that `--help` leaves out; they are all listed here.
:::

## Observing and running

### headroom observe

```
headroom observe [--seconds N] [--interval-ms M] [--summary-s S] [--level L] [--json] [--verbose]
```

Runs the sensors and the classifier on the live machine and prints what Headroom would do: which
trees it would call heavy, by rule or by behavior, and what it would protect. It changes nothing
and needs no daemon. It works from the built-in rules and thresholds, not from your configuration
file.

| Option | Meaning |
|-------------------|---------------------------------------------------------------------------------|
| `--seconds N` | Stop after N seconds. Default: run until Ctrl+C. |
| `--interval-ms M` | One snapshot and classification every M milliseconds. Default 1000, at least 200. |
| `--summary-s S` | A summary every S seconds. Default 10. |
| `--level L` | The knob level whose fence it reports. Default 2. |
| `--json` | One JSON object per line. |
| `--verbose` | Every rule tree at once, the short-lived ones included; otherwise a rule tree is shown once it has lived 5 s. |

### headroom run

```
headroom run [--quiet] [--name N] [--vram SIZE] [--no-wait] -- <command> [args...]
```

Starts the command demoted (Below Normal CPU priority, low I/O priority and low memory priority,
lowered only, and inherited by everything it starts) and hands it to the daemon, which puts it in a
tree job of its own under the fence. With no daemon, the command runs on its own, demoted, and one
line on the error stream says so (invariant 6). The command line after `--` is passed to Windows as
`headroom` received it, never re-quoted.

| Option | Meaning |
|-------------------|---------------------------------------------------------------------------------|
| `--quiet` | No line on the error stream when no daemon is running. |
| `--no-wait` | When the daemon's memory gate is shut, exit at once with code 75 instead of waiting for up to `[ram] gate_wait_s`. |
| `--name N`, `--vram SIZE` | Accepted for stage 3's admission control (the VRAM gate), and ignored in 0.2.0. |

It returns the command's own exit code; its own failures are 127 (the command was not found),
126 (it could not be started), 75 (`--no-wait` at a shut gate) and 1 (bad arguments). The
command sees `HEADROOM`, `HEADROOM_CORES` and `HEADROOM_WHY` (section \ref{app-env}).

### headroom status

```
headroom status [--json]
```

The daemon's state in one line: its process ID, on or off, the level and the fence, away (locked
or idle), the trees and how many are paused, the processes demoted, the tags, the guard's process
ID, the memory reading against the margin, each watched volume, and in capitals a refused config
or a journal that cannot be written. `--json` returns the same as one object, with more detail,
such as whether each hotkey was registered. Exit code 2 when no daemon is running.

### headroom why

```
headroom why <pid|image>
```

Everything the enforcement log holds about one process ID (as the process, or as the root of a
tree) or one program name, with the reason for each action. It reads `log.jsonl` and
`log.1.jsonl` itself and needs no daemon.

### headroom log

```
headroom log [--tail N] [--json] [--follow]
```

The enforcement log: every action and every refusal, with its reason. `--tail N` prints the last N
lines (50 unless given); `--json` prints them as written; `--follow` keeps printing lines as they
arrive, until Ctrl+C. It needs no daemon.

## The daemon

### headroom daemon

```
headroom daemon [--seconds N] [--level L] [--no-away] [--no-raise] [--no-guard] [--tick-ms T]
                [--act [--act-only-under PID[,PID...]] [--behavior-busy-min F]] [--ui | --no-ui]
headroom daemon --stop
```

The governor: a tree job for each command `headroom run` starts, the fence, away mode, the journal
and the guard; and, for the daemon on the default pipe, the tray icon, the flyout, the panel and
the hotkeys. It is meant to run elevated, in your desktop session, and raises itself to High
priority. Its settings come from the configuration file (Appendix \ref{app-config}).

| Option | Meaning |
|-------------------|---------------------------------------------------------------------------------|
| `--act` | Also demote, per process, every tree the classifier calls heavy by rule, tag or behavior. The same as `[general] act = true` (D42). |
| `--level L` | Start at level L, instead of the level kept in the journal or, at the first start, the config's. |
| `--ui`, `--no-ui` | The tray icon, the flyout, the panel and the hotkeys on or off. Default: on for the daemon on the default pipe only. |
| `--stop` | Ask the running daemon to exit. It restores everything first. The command waits up to 8 s for it to go, and exits with code 2 if it still answers. |
| `--seconds N` | Exit cleanly after N seconds. *For tests.* |
| `--no-away` | Keep the fence while the session is locked or idle. *For tests.* |
| `--no-raise` | Stay at Normal priority instead of raising itself to High. *For tests.* |
| `--no-guard` | Start no guard. *For tests:* without a guard, nothing undoes the daemon's work if it dies. |
| `--tick-ms T` | The main loop's period, 100 to 5000 ms, instead of `[general] tick_ms`. *For tests.* |
| `--act-only-under PID[,PID...]` | Act only on the trees under these processes, whether acting comes from `--act` or from the config. *For tests on stand-ins.* |
| `--behavior-busy-min F` | The behavior rule's machine-busy threshold, 0 to 1. With `--act` only. *For tests.* |

### headroom guard

```
headroom guard --daemon PID --created T
```

Started by the daemon, never by hand. The guard holds its own handle to every tree job and waits
on the daemon's process; if the daemon dies, it lifts every fence, resumes what the journal lists
as suspended, and puts back every original setting that still holds the value Headroom set.

## The knob, the governor and tags

### headroom level

```
headroom level <0..4> | up | down
```

How many physical cores are kept away from the bucket. A value above the top (`[general]
max_level`, and never more than half of the physical cores) is taken as the top. It prints the new
level and fence.

### headroom toggle, pause and resume

```
headroom toggle
headroom pause [PID]
headroom resume [PID | --all]
```

| Form | Meaning |
|-------------------|---------------------------------------------------------------------------------|
| `toggle` | Turn the governor off, or back on. |
| `pause` | The governor off: every limit lifted, every demoted process put back, everything suspended resumed. The trees are kept, so the limits return when it is turned on again. |
| `resume` | The governor back on. |
| `pause PID` | Suspend the tree `headroom run` started that holds the process. Refused for a tree with a process that holds a listening TCP socket, for a tree that owns the foreground window or an audio session, for the caller's own tree, and while the governor is off. |
| `resume PID`, `resume --all` | Let one paused tree, or every one, go on. |

### headroom tag

```
headroom tag
headroom tag <pid|image|path> heavy|protect|neutral [--remember]
```

With no argument, the tags in force. `heavy` puts a process, with what it starts, into the bucket;
`protect` means it is never demoted; `neutral` takes the tag off. A process ID tags that process
and its descendants; a name or a path pattern tags every match. A tag lasts as long as the daemon
runs; `--remember` also writes it as a rule to `remembered.toml` (for a process ID, by its
program's path), and `neutral --remember` takes that rule out again. Tags act only in act mode.

## Configuration, logon and the desktop

### headroom config

```
headroom config [--path | --defaults | --init | --check [FILE]]
```

| Form | Meaning |
|-------------------|---------------------------------------------------------------------------------|
| `config` | The settings in force, as config text, with any warnings. If the file is refused, it says why, shows the defaults, and exits with code 1. |
| `config --path` | Where the configuration file is: `headroom.toml` in the state folder, or the file `HEADROOM_CONFIG` names. |
| `config --defaults` | The commented default file, as Appendix \ref{app-config} reproduces it. |
| `config --init` | Write the commented default file if there is none. An existing file is left as it is (exit code 1). |
| `config --check [FILE]` | Validate the configuration file, or FILE: its warnings, then `ok` with the number of rules, or `refused` with the reason (exit code 1). |

### headroom autostart

```
headroom autostart on | off | status [--name TASK] [--disabled]
```

`on` registers a scheduled task named `headroom` that starts `headroomw.exe daemon` at your logon,
with the highest run level (chapter \ref{autostart}); `off` removes it; `status` says whether it is
registered, what it starts, and its last result. Only this verb creates or removes the task. Run it
from an elevated terminal: when the Task Scheduler refuses access, it exits with code 4. `--name`
and `--disabled` are *for tests*: another task name, and a task that is registered but never runs.

### headroom ui

```
headroom ui --check-hotkeys
headroom ui --preview FILE.png
headroom ui --demo SECONDS [--no-confirm]
```

| Form | Meaning |
|-------------------|---------------------------------------------------------------------------------|
| `--check-hotkeys` | For the knob's three hotkeys (`up`, `down` and `toggle`; not `blow`): can be registered, not bound, not a hotkey, in use by another program (a running daemon holds them), or refused by Windows. Each is registered and released at once. Exit code 2 if one is unusable. |
| `--preview FILE.png` | Draw the tray icon in each state, four flyouts, and the panel as it opens, at its question, and with BLOW NOW held (the fill at 60% of the second, and full), into one picture. Needs no daemon. The pictures in chapters \ref{tray} and \ref{blow} come from it. |
| `--demo SECONDS` | Show a second tray icon and its panel by themselves for 1 to 600 s, with made-up figures. Its EMERGENCY BLOW button ends nothing: it only prints what it would have done. `--no-confirm` shows the panel without its question; `--quiet` and `--blows N` are *for tests*. |
| `--icon FILE.png SIZE [LEVEL] [STATE]` | One tray icon as a picture, with its transparency, 8 to 256 pixels square; STATE is `idle`, `off` or `alert`. Not in the usage text. |

## The emergency blow

### headroom blow

```
headroom blow --list [--all] [--json] [--only-under PID[,PID...]]
headroom blow --fire --only-under PID[,PID...] [--max N] [--daemon]
headroom blow --fire --yes
```

| Form | Meaning |
|-------------------|---------------------------------------------------------------------------------|
| `--list` | What a blow would end right now, by program, with the memory each holds, and what would survive and why. It ends nothing. `--all` lists every process; `--json` gives the summary as one object; `--only-under` plans for those trees only. |
| `--fire --only-under PID[,PID...]` | End those trees: each process named and everything descended from it, and nothing else. Never the desktop, Headroom, or a process of another user or session. Refused for the desktop or Headroom as a root, for a root the command itself runs under, and for trees that hold more than `--max` processes (64 unless given; at most 5000). The exemption list does not apply. Each process it ends exits with code `0xB10`. |
| `--daemon` | With `--fire --only-under`: the daemon does the work and suspends each process first, under its journal, for a caller in its session whose rights are at least its own. Without it, the command does the work in its own process, whether or not a daemon runs, and suspends nothing first. |
| `--fire --yes` | Open the emergency blow's panel at its question. Nothing is fired from here. Refused to a caller in the bucket, under a coding-agent session or in another session, and when the daemon has no tray or the button is turned off. |
| `--fire` alone | Says what the blow does and how to open its question, and exits with code 5. |

A blow of the whole session fires only when a person presses and holds BLOW NOW on the tray panel
for one second and lets go on it (chapter \ref{blow}).

## Other verbs and flags

| Command | Meaning |
|-------------------------|---------------------------------------------------------------------------|
| `headroom selftest` | Offline checks of the modules, 246 in 0.2.0. It acts only on processes it starts for its own checks. Exit code 3 if one fails. |
| `headroom mcp` | A stdio MCP server with Headroom's figures for agents: stage 3, not built. Exits with code 5. |
| `headroom --about` | A self-description as one JSON line: the version, the stage, the verbs, and whether a daemon answers. |
| `headroom --version` | The version and the stage, in one line. |
| `headroom --help` | Every verb on one screen, and the exit codes. |

## Exit codes

| Code | Meaning |
|-------------|-------------------------------------------------------------------------------------|
| 0 | Done. |
| 1 | Bad arguments; also a refused configuration (`config`, `config --check`) and `config --init` when a file exists. |
| 2 | A runtime error, among them "no daemon is running" for the verbs that need one, `daemon --stop` when the daemon still answers after 8 s, and `ui --check-hotkeys` when a hotkey is unusable. |
| 3 | The selftest failed. |
| 4 | Needs elevation: `autostart` when the Task Scheduler refuses access. |
| 5 | Not built in this build: `mcp`, and `blow --fire` with neither `--only-under` nor `--yes`. |
| 75 | `run --no-wait` at a shut memory gate. |
| 126, 127 | `run`: the command could not be started, or was not found. |
| any other | `run` returns the command's own exit code. |

## Environment variables {#app-env}

| Variable | Meaning |
|---------------------|-------------------------------------------------------------------------------|
| `HEADROOM` | Set by `run` for its command: `daemon` when a daemon answered the wrapper, `fail-open` when none did. |
| `HEADROOM_CORES` | Set by `run`: how many logical processors the command may use. |
| `HEADROOM_WHY` | Set by `run`: the command that explains what was done to a process, the full path of `headroom.exe` followed by `why`. |
| `HEADROOM_STATE` | Read: another state folder instead of `%LOCALAPPDATA%\headroom`. For tests. |
| `HEADROOM_PIPE` | Read: another pipe instead of `\\.\pipe\headroom`. A daemon on another pipe has no tray and no hotkeys unless given `--ui`, and never fires a blow of the whole session. For tests. |
| `HEADROOM_CONFIG` | Read: another configuration file. For tests. |
| `HEADROOM_TEST_...` | Read only off the default pipe, by a test's daemon and its guard: scripted memory, disk and foreground readings, a shifted memory reading, and holds for timing tests. |

# Configuration defaults {#app-config}

This is the default configuration file of version 0.2.0, exactly as `headroom config --defaults`
prints it. `headroom config --init` writes the same text to `%LOCALAPPDATA%\headroom\headroom.toml`
when there is no file. Every key is optional, and a key that is missing keeps the value shown here.
Chapter \ref{config} explains each key, with the values it accepts; the table after the listing
says in one line what each section holds.

```{include="src/defaults.toml" size="scriptsize"}
```

| Table | What it holds |
|----------------|-------------------------------------------------------------------------------------|
| `[general]` | The governor on or off and the knob's level, both at the first start only; act mode, off; the loop and snapshot periods; which cores the fence keeps; whether the bucket may govern itself. |
| `[hotkeys]` | The knob's three hotkeys, and the blow's, unbound. |
| `[ui]` | The tray icon and the flyout, and how long the flyout stays. |
| `[protect]` | The grace periods for focus and audio, your games list, and the never-touch names of your own session. |
| `[bucket]` | The CPU, I/O and memory priority the bucket gets: lowered only. |
| `[behavior]` | The catch-all rule's thresholds for entering and leaving the bucket. |
| `[away]` | How long without input, and without audio, before the fence drops to level 0. |
| `[blow]` | The emergency blow: the exemption list, the restart list, the WSL step, the button, the question. |
| `[[rule]]` | The three built-in rules: build drivers, the encoder, and Claude Code sessions. Any rule in your file replaces all three. |
| `[ram]` | The memory ladder: the margin, the commit headroom, the gate's wait. `allow_kill` changes nothing in 0.2.0: the ladder's last level is not built. |
| `[vram]` | For stage 3's VRAM gate, which is not built: read and checked, and used for nothing. |
| `[disk]` | The disk watch's two lines and the volumes it watches. An empty list watches the system volume and the volume of the daemon's `TEMP` folder (D58). |

# Glossary {#app-glossary}

Act mode
:   Headroom demoting, process by process, what its classifier calls heavy among processes it did
    not start: by rule, by behavior or by tag. Off by default; `[general] act = true` or
    `headroom daemon --act` turns it on (D42). Without it, only launched trees are governed.

App family
:   The processes that share an executable's path with a protected process and are related to it
    by ancestry: every process of your browser, for example. A foreground window or an audio
    session protects its whole family.

Away
:   No input for `[away] idle_seconds` and no audio, or a locked session. The fence drops to level
    0 and the bucket may use every core; priorities stay lowered. Your next input brings the fence
    back.

Behavior rule
:   The catch-all: a tree nobody named that sustains 2 core-equivalents over 3 s while the whole
    machine is at least 70% busy is demoted, and released after 15 s below half a core. It is
    rooted at the deepest process that carries the load (D28). Act mode only.

Bucket
:   Everything Headroom currently governs: the launched trees and, in act mode, the demoted trees.
    The bucket runs at lower priority on fewer cores, under ceilings on memory and disk space.

Classifier
:   The part of the daemon that, in act mode, sorts every process into never-touch, protected,
    heavy or neutral once a second, first match wins (spec §5). Without act mode it does not run;
    `headroom observe` prints its verdicts at any time and acts on none of them.

Commit
:   Memory that processes have been promised, against the commit limit (physical memory plus the
    page file). Suspending a process frees none of it; the ladder keeps `[ram] commit_headroom`
    free.

Default pipe
:   `\\.\pipe\headroom`. Only the daemon on the default pipe has the tray, the flyout, the panel
    and the hotkeys, and only it can fire a blow of the whole session. Tests run their daemons on
    other pipes.

Demoted tree
:   A process tree that act mode has lowered, process by process, with no job object: its
    original settings are kept in the journal and put back when the tree calms down, or when the
    daemon stops.

Disk watch
:   Two lines per watched volume, 15 GiB and 5 GiB free by default. Below the critical line, the
    bucket's trees that are writing are suspended; they resume when free space has been back above
    the warning line for 5 s. Headroom never deletes anything.

Emergency blow
:   The last resort, fired only by a person's one-second press and hold on BLOW NOW in the tray
    panel, on the release; a darker red fills the button while it is held. It ends every process
    in your session but the desktop, Headroom and the exemption list, then asks WSL to shut down
    and opens your restart list. Unsaved work is lost.

Exemption list
:   `[blow] keep`: the programs that survive a blow, by image name or by path pattern. It names
    programs, not trees: what a kept program started is ended unless it is listed too.

Fail open
:   A governor that is down never blocks work: `headroom run` with no daemon still runs the
    command, demoted on its own (invariant 6).

Fence
:   The affinity mask that keeps the bucket off the physical cores kept for you, both logical
    processors of each. Level 2 keeps the first two cores: the bucket's mask is `0xFFF0` on an
    8-core, 16-thread processor.

Flyout
:   The small window above the taskbar that shows for about 1.5 s on a knob turn and on other
    changes. It takes neither the focus nor clicks.

Gate
:   The memory ladder's first level: with available memory below the margin, `headroom run` holds
    a new command before it starts, for at most `[ram] gate_wait_s`.

Guard
:   A small second Headroom process the daemon starts. It holds its own handle to every tree job;
    if the daemon dies, it lifts every fence, resumes everything listed as suspended and puts back
    every original setting. The daemon replaces a guard that dies.

Journal
:   `journal.jsonl` in the state folder: everything Headroom changed and how to undo it, written
    before each change and replaced atomically. No journal entry, no restriction (D50).

Knob, level
:   How many physical cores are kept away from the bucket: 0 (priority only) to 4 by default.
    Turned by the hotkeys, `headroom level` or the tray menu; the level survives a restart.

Launched tree
:   A command started with `headroom run`, and everything it starts, held in a tree job of its own
    under the fence. Governed whether or not act mode is on.

Margin
:   The available memory kept clear of the bucket: by default the larger of 4 GiB and 12.5% of
    physical memory. The ladder climbs as available memory falls into it.

Memory ladder
:   Headroom's answer to a memory shortage in the bucket, in levels: **gate** (below the margin),
    **squeeze** (below three quarters of it: very low memory priority, idle and paused processes
    trimmed), **pause** (below half of it for 3 s, or commit short: the newest bucket tree
    suspended and trimmed) and **resume** (the oldest paused tree let go once memory has stayed
    above 1.25 margins for 10 s). The fourth level, ending a tree, is not built.

Never-touch
:   Processes Headroom never governs: those of other users and of other sessions (session 0
    included), processes that cannot be opened, the names on `[protect] never_touch` and `games`,
    and whatever is tagged or ruled *protect* (D16).

Panel
:   The window that opens from a click on the tray icon: the flyout's two lines and the red
    EMERGENCY BLOW button, which turns into BLOW NOW and Cancel. While BLOW NOW is held, a darker
    red sweeps across it from the left over the second, and when it is full the label reads LET GO
    TO BLOW. The fill is a picture of the clock, not the clock: firing does not look at it (D62).

Polite mode
:   Level 0: priority demotion only, no fence.

Protected processes
:   The program that owns the foreground window and every program playing or recording audio, each
    with its app family. Never limited while protected; the protection lingers 3 s after the focus
    moves and 5 s after the audio stops.

Rule
:   A `[[rule]]` in the configuration: a pattern on image, path, ancestor path or command line,
    marking what matches as heavy or protected. Any rule in your file replaces the three built-in
    ones. Act mode only.

State folder
:   `%LOCALAPPDATA%\headroom`: the configuration, the remembered rules, the journal and the log.

Suspend ledger
:   Headroom's record of every process it suspended, kept in the journal before the suspension:
    each process is suspended at most once and resumed exactly once, by the daemon, the guard or
    the next daemon (D20).

Tags
:   Run-time overrides made with `headroom tag` or the tray menu: *heavy*, *protect* or *neutral*,
    for a process ID with its descendants, or for every process that matches a name or a path
    pattern. `--remember` keeps a tag as a rule. Act mode only.

Tree, tree job
:   A root process and everything descended from it, governed as one. A launched tree lives in a
    Windows job object of its own, which carries the fence and reports every process born into it;
    a process can never leave a job.

# Measured results {#app-measured}

Every number in this appendix was measured on one 8-core, 16-thread desktop (sibling threads
numbered next to each other, about 64 GiB of memory) running Windows 11 Pro 24H2 with User Account
Control off. It was the developer's working machine, not always idle: where its own load mattered,
the conditions say how busy it was. Latency comes from a separate probe program at Normal priority
(`tests/probe.exe`), and each latency figure is read against the idle baseline of the same day. Findings (F) and experiments (T) are in
`docs/CLAIMS.md`, decisions (D) in `docs/DECISIONS.md`, and each stage's acceptance list, with
the numbers that met it, in `docs/ROADMAP.md`; each result is recorded there with its date. None
of these numbers is a promise about another machine.

## The baseline

| Measured | Result | Conditions |
|-------------------|--------------------------------------|-----------------------------------|
| Idle baseline | Timer wakeup p95 0.65 ms; UI round trip p95 1.02 ms; a 2.7 ms piece of work p95 3.1 ms. A 55 ms piece of work: p50 52 ms. | The machine 1 to 5% busy (stage 0; F31). |

## CPU: priority and the fence

| Measured | Result | Conditions |
|-------------------|--------------------------------------|-----------------------------------|
| A bucket that streams memory, each level | A 55 ms piece of foreground work, p50: 159 to 172 ms unmanaged; 129 to 134 ms at level 0, wakeups fully protected; 78 to 80 ms at levels 2 to 4 with the last cores kept; 56 ms at level 2 with the first cores kept. At p95: 1.23 times idle at level 2, against 3.57 times unmanaged and 2.2 to 2.8 times at level 0. Stage 1's item (within 3 times idle at p95) is met. | 16 threads each writing its own 32 MB; "unmanaged" is the same load at Normal priority with no fence (F31, T7, D39). |
| The first cores or the last | Level 2: 56 ms at p50 and 61 ms at p95 with the first cores kept, against 78 to 79 ms and 146 to 171 ms with the last. | The memory-streaming bucket, three rounds each (T4b, D38). |
| An arithmetic bucket | At level 0, wakeups beat idle (timer p95 0.37 ms, UI 0.15 ms); unmanaged, the timer's p95 rose 2.4 times and the UI round trip not at all. A 55 ms piece of work lost 18% unmanaged and about 1% at level 0. | A 16-thread arithmetic burner, the machine 100% busy (F30, F31, D39). |
| Real compile fleets | Unmanaged: foreground work 1.8 to 2.3 times idle at p50 and 2.7 to 3.6 times at p95; the 10 ms timer 18 to 35 ms late at p95 (0.5 ms idle). Act mode at level 0: 1.28 to 1.29 times at p50, 1.30 at p95, wakeups at the baseline. At level 2: 1.19 to 1.21 times at p50, 1.25 to 1.36 at p95. The fleets kept 96 to 102% of their unmanaged throughput. | Stand-in agent sessions whose tool calls ran MSVC compiles: 6 sessions of `/MP4` builds and 16 sessions of single-file calls (F33). |
| What the snapshot misses | 2 to 5% of compiler samples still at Normal priority, with foreground work unchanged at 1.2 to 1.3 times idle. | The same fleets, with the build environment preloaded so a compiler starts within milliseconds of its shell; with the environment set up in each call, none (F34). |
| The fence in place | At level 2 the wrapped burner ran on its 12 processors (bucket mask `0xFFF0`); away, on all 16. | Stage 1's acceptance list. |

## The classifier and act mode

| Measured | Result | Conditions |
|-------------------|--------------------------------------|-----------------------------------|
| The behavior rule | A 16-thread burner that no rule names was demoted 2.33 s after it started, and a 12-thread one after 2.21 s; a 4-thread one was left alone for the 10 s watched; the calm tree was released 16.9 s after its burn ended. Stage 1's item (within 5 s) is met. | The default thresholds; the machine 82%, 76% and 31% busy (F35). |
| Act mode on live sessions | 58 processes demoted by the coding-agent rule; no session process touched; at the clean exit, all 24 still running put back; 355 other processes unchanged before and after. | One supervised 10-minute run on live coding-agent sessions, the user away throughout, so priorities moved and the fence stood at level 0 (stage 1). |
| A running Node root | All three processes demoted and fenced per process, no tree job; a child started later was in the bucket too; everything put back when the daemon stopped. | A real `node.exe` with two children, matched by a command-line rule while running (D24). |
| An Idle caller | A command `headroom run` started from an Idle caller stayed at Idle. | Stage 1's item (D23). |

## Containment

| Measured | Result | Conditions |
|-------------------|--------------------------------------|-----------------------------------|
| A spawn storm | The tree job counted 401 of 401 processes, and every one caught alive carried the fence. | 100 chains of 4 short-lived processes in 2.1 s, through `headroom run` (stage 1). |
| A Node harness | All 11 node processes over two rounds, the detached ones included, stayed in the tree job. | Launched through the wrapper (T1, stage 1). |

## The knob, away and focus

| Measured | Result | Conditions |
|-------------------|--------------------------------------|-----------------------------------|
| A turn over the pipe | 7.2 to 8.8 ms to reply, every member already changed; twenty turns in 144 to 167 ms, with the right final level. Stage 1's item (within 100 ms) is met. | One tree in the bucket (F28). |
| A turn by hotkey | In force 9 ms after a posted hotkey message, and 16 ms after a real key press; twenty real turns in under half a second left the right level. | The daemon's own hotkey path (spec §14). |
| The volume knob | A real press of `Ctrl+Alt+VolumeUp` turned the knob one level, and the master volume did not move. | T5. |
| Back from away | The fence was back 381 ms after a touch of the mouse. | An unlocked desktop, a launched tree in the bucket (stage 1). |
| Focus | Normal priority on every processor 130 ms after the tree's window came to the front; limited again 3.4 s after it left (the grace period is 3 s). | A launched tree's window (stage 1). |

## Safety: the guard and the journal

| Measured | Result | Conditions |
|-------------------|--------------------------------------|-----------------------------------|
| The daemon killed | Every fence lifted and every priority put back in 104 to 123 ms; 104 to 120 ms by a guard that had replaced a killed one. Stage 1's item (within 2 s) is met. | Launched trees in the bucket (D19, D37). |
| The guard killed | Replaced in 365 to 493 ms; the replacement restored everything when the daemon was killed next. | Spec §13.1, D37. |
| The daemon killed while a tree was paused | Nothing frozen 8 ms after the kill; the guard resumed 2 of 2. Stage 1's item (within 2 s) is met. | A launched tree paused by hand. |
| The daemon killed under load | The guard put back 27 of 27 and 32 of 32 demoted processes. | Act mode against the compile fleets (F33). |
| Suspending tools | Workers suspended for 5 s, 30 s and 5 minutes finished with byte-identical output. The clients of a paused server timed out once per pause. Two suspensions needed two resumes. | Stand-in processes the test started (T9, F15). |

## The daemon's own cost

| Measured | Result | Conditions |
|-------------------|--------------------------------------|-----------------------------------|
| Everything on | 0.70% of one core, which is 0.044% of the machine; 4.8 MB private memory, 18.3 MB working set. The guard: no measurable CPU, 1.6 MB. Stage 1's item (under 0.5% CPU and 30 MB) is met. | 60 s, the classifier over 448 processes every second, the tray and the pipe (F36). |
| Without the classifier | 0.36 to 0.37% of one core, 2.2 MB private. | One idle tree, 8 s, counted in CPU cycles (F29). |
| With stage 2's sensors | 0.52% of one core against 0.37% without them; private memory unchanged. | One idle tree, 8 s, counted in CPU cycles (F38). |
| One process snapshot | 17.7 to 19.6 ms of CPU for 481 to 504 processes with the machine 100% busy; 8.6 to 12 ms for about 490 processes in a later reading. | F21, F26. |

```{=latex}
\needspace{15\baselineskip}
```

## Memory: the ladder

| Measured | Result | Conditions |
|-------------------|--------------------------------------|-----------------------------------|
| An eater in the bucket, before D59 | In seconds after the eater was adopted: gate at 2.33, squeeze at 6.11; the line of half the margin crossed at about 9.9; paused at 14.93, and its working set trimmed from 6.00 GiB to nothing by 15.52; available memory back above the line 2.3 s later. **Below half the margin for 8.0 s, against the 5 s allowed: before D59, stage 2's memory item was not met.** A second command at the shut gate was refused (exit code 75). None of 406 other processes changed. | A test daemon whose reading was shifted so it saw 9.0 GiB available, against a margin of 7.96 GiB; an eater taking 6 GiB at about 0.5 GiB/s through `headroom run` (F42). |
| An eater in the bucket, after D59 | The longest stretch below the pause line in the three judged runs: **5.0 s, 2.5 s and 3.0 s, against the 5 s allowed: stage 2's memory item is met, at its limit** (before D59: 8.0 s). The worst run is the case left to the 3 s hold by design: an eater that stops just under the line, where the reading stays for the hold, a tick, and about a second for the pages to come back. A slower machine could take that case over 5\ s. | The same test daemon: 9.0 GiB seen, a margin of 7.96 GiB, the pause line at 3.98 GiB; an eater taking 6 GiB at about 1 GiB/s; the machine 2 to 12% busy. One more run was not judged: something else on the machine freed about 1.7 GiB while it ran (F44). |
| A fast eater, after D59 | Paused before memory ran out in three runs of three: 2.5 to 2.7 s below the pause line, the lowest reading 0.25 to 0.75 GiB, zero never reached. Stage 2's falsifier did not fire: trimming and pausing restore the margin, so hard per-tree caps stay opt-in. | A test daemon that saw 6.0 GiB, against a margin of 5.0 GiB (the pause line at 2.5 GiB); an eater taking 6 GiB at about 2 GiB/s; the same night, the machine 2 to 12% busy (F45). |

## Disk

| Measured | Result | Conditions |
|-------------------|--------------------------------------|-----------------------------------|
| A filler in the bucket | The warning logged at 287 MiB free; the filler suspended at 147.2 MiB, and the free space unmoved for 8 s; resumed 5 s after space was freed, and writing again. None of 410 other processes changed. Stage 2's disk item is met. | A 1 GiB virtual disk made for the test, with the lines at 300 and 150 MiB; a filler writing 20 MB/s through `headroom run` (F43). |
| I/O priority | Random 4 KB reads took 0.31 ms at p50 alone, and 205 to 304 ms beside the writer, whether it ran at normal, low or very low I/O priority. | A SATA SSD without a DRAM cache, 6% free; an unbuffered, write-through writer of 1 MB blocks. Buffered writes and NVMe drives are untested (F32). |

## The emergency blow

| Measured | Result | Conditions |
|-------------------|--------------------------------------|-----------------------------------|
| A scoped blow | All 215 processes ended in one pass: 131 ms in the engine, 227 ms for the command. A control tree beside it ran on. Stage 2b's item (within 2 s) is met. | `headroom blow --fire --only-under`, which suspends nothing first, on a stand-in tree of 5 shells and 210 pings that started five more every second (F39). |
| Suspended, then ended | A suspended process, listed in the ledger and the journal first, was ended, with exit code `0xB10`. | The selftest, on a tree of its own (F39). |
| What a blow would end | With the default exemption list: 167 of the session's 311 processes, holding 13.2 GiB. | `headroom blow --list`, which ends nothing (0.1.2). |
| Input that must not fire it | Posted and sent keys, clicks, and presses held past the second fired nothing; `--fire --yes` from under a coding-agent session was refused. | `tests/blow.ps1 -InputOnly` (D61). |
| WSL's machine | `vmmemWSL` cannot be opened with the right to end it, even from an elevated process; the WSL service can. | A read-only check: the handle was asked for and closed again (F37). |

## Not measured yet

- The memory ladder against an eater faster than about 2 GiB/s, against several eaters at once,
  and on a machine under heavy load (F44, F45).
- A real blow of the whole session, its WSL step and its restart list. (A press and hold by hand,
  and the fill, were tried in `headroom ui --demo`, whose blow only prints.) No script can reach the refusals made at the press itself (a test's
  daemon, a daemon that is stopping, a second blow within 10 s): they were checked by reading the
  code only.
- The split between an elevated daemon and an unelevated wrapper with User Account Control on (D30).
- Starting at logon for real: `headroom autostart` was tested on a disabled task under a test name.
- Closing the daemon's console window, where the guard covers a miss.
- How long the daemon's pipe, tray and hotkeys stall while it trims and suspends (D58).
- A harness's own interface inside the bucket (T6), and the focus and audio rule with a person at
  the keyboard (T8).
- Buffered writes, an NVMe drive, and a disk filler in a tree with no job.

# License {#app-license}

Headroom is free and open-source software under the MIT License. The text below is the
repository's `LICENSE` file.

```
MIT License

Copyright (c) 2026 Bo Chen

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

This guide is part of the same repository and is distributed under the same license.
