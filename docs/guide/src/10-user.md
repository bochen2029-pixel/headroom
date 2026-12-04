```{=latex}
\hrpart{I}{User Guide}{For anyone who runs Headroom on their own desktop: what it does and what it
leaves alone, how to build and start it, the knob and the tray, memory and disk protection, the
emergency blow, and how to undo everything it did.}
```

# What Headroom does {#what-it-does}

Headroom keeps a Windows 11 desktop responsive while heavy background work runs: compiles,
renders, model fine-tunes, and fleets of coding-agent sessions that each fan out sub-agents, which
in turn launch compilers, test runners and scripts. It puts heavy process trees in a *bucket* that
runs at lower priority on fewer cores, under ceilings on memory and disk space. Your side of the
machine is never limited.

## The problem

When background work saturates the processor, the whole desktop turns sluggish: browsing,
Explorer, video playback. Three facts about Windows make it so (spec §2).

- Windows schedules by priority, not by share. Threads at the same priority take turns, and a
  higher-priority thread that becomes ready preempts a lower one at once.
- A process starts at the Normal priority class by default, so a 16-thread build and your browser
  are peers.
- Windows boosts the foreground window's threads, and threads that receive input, but the boost
  does not survive a saturated machine, and it knows only the focused window.

Nothing coordinates across workloads: each agent session believes it has the machine to itself.
And faster hardware fills up the same way, so buying it only defers the problem.

## The bucket, the fence and the knob

Headroom does not try to recognize everyday work. It recognizes heavy work, which announces itself
by where it came from or by how it behaves, and puts it in the bucket. A process in the bucket
gets three things.

- **Lower priority.** The Below Normal priority class, low I/O priority and low memory priority:
  the same three settings Windows Task Scheduler gives its own background tasks (spec §8). Any
  Normal thread that becomes ready preempts a bucket thread.
- **Fewer cores.** The *fence* is an affinity mask that keeps the bucket off the physical cores
  reserved for you. Priority fixes queueing; the fence covers what priority cannot reach: a busy
  sibling hyperthread, shared caches and memory bandwidth, heat (D4, F31).
- **Ceilings on memory and disk space.** A ladder of measures defends a margin of free memory, and
  a watch pauses the bucket's writers before a volume fills (chapter \ref{memory-disk}).

The *knob* sets how many physical cores the fence keeps for you: level 0 keeps none and relies on
priority alone; level 2, the default, keeps two. Two hotkeys turn it, and a third turns the
governor off and on.

Limits are one-sided. They are ceilings on the bucket, never reservations withheld from everyone:
what the bucket may not use, everything outside it may. And Headroom only ever lowers another
program's settings. It never raises anyone's priority to make them faster (spec §7); the one
priority it raises is its own daemon's.

Why both priority and the fence: measured against a synthetic bucket that streams memory, the
hard case, Below Normal priority alone left a 55 ms piece of foreground work 2.2 to 2.8 times
slower than idle at the 95th percentile, while keeping the bucket off the first two cores brought
it to 1.23 times (F31, D39). Against real compile fleets, priority did most of the work and the
fence added little (F33).

## What goes into the bucket

Four ways in. Only the first works without act mode, which is off by default (section
\ref{act-mode}).

| Way in | What | Needs act mode |
|-----------|---------------------------------------------------|---------------|
| Launched | a command you start with `headroom run`, and everything it starts | no |
| By rule | build drivers (`msbuild.exe`, `ninja.exe`, `cargo.exe`, `make.exe`), the encoder `ffmpeg.exe`, and everything a Claude Code session launches; your own rules replace these | yes |
| By behavior | a process tree that sustains 2 core-equivalents over 3 s while the whole machine is at least 70% busy; it leaves after 15 s below half a core | yes |
| By hand | `headroom tag`, or the tray menu's Treat as heavy | yes |

**Never governed,** whatever matches: processes of other users and of other sessions (all of session
0: the system, services, security software, the virtual machine behind WSL), processes that cannot
be opened, the desktop's own processes on the never-touch list, your games list, and anything
tagged *protect* (D16). On the development machine the first rule alone set aside 140 of 377
processes without naming one of them. The emergency blow, which has lists of its own, is the one
thing that reaches some of these (chapter \ref{blow}).

**Protected while you use it:** the program that owns the foreground window, with its *app family*
(the processes that share its executable's path and are related to it by ancestry, such as every
process of your browser), and every program that is playing or recording audio, with its family.
Protection lingers 3 s after the focus moves and 5 s after the audio stops, so switching windows
does not make anything flap (spec §5.1). A build started from your terminal is still heavy: it runs
another executable, so it is not in the terminal's family.

## What it does by default

**By default, Headroom governs only what `headroom run` starts.** Each of the following is yours to
turn on, and nothing turns one on as a side effect.

- **Act mode** (`[general] act`), which demotes what the classifier calls heavy among the processes
  Headroom did not start (D42).
- **Starting at logon** (`headroom autostart on`, D48).
- **The emergency blow's hotkey** (`[hotkeys] blow`), unbound until you bind it (D53).

Ending a process automatically is not built at all (invariant 7). The memory ladder's last level
only warns in this version (chapter \ref{memory-disk}).

## What it does not do

- **It is not a security boundary.** It constrains cooperative software running as the same user. A
  program of yours can stop it or edit its configuration (chapter \ref{security}).
- **It installs no driver and no service.** It runs in user mode, as a program in your desktop
  session, and opens no network connection. The only thing it registers with Windows is the logon
  task, and only when you run `headroom autostart on`. Its classifier is structural and
  behavioral: no model, nothing that needs a network (D1, D2, D6).
- **It does not make a heavy foreground program faster.** No scheduler can.
- **It does not govern inside WSL or a virtual machine, nor network traffic.** Cap WSL and virtual
  machines through their own configuration; Headroom sees a virtual machine only as a whole.
- **I/O priority is no shield against a heavy writer on a slow drive.** It is one of the bucket's
  settings, but measured with an unbuffered, write-through writer on a SATA SSD, it made no
  measurable difference to a foreground reader (F32).
- **It never ends a process by itself.** A blow of the whole session fires only on a person's press
  and hold, and `headroom blow --fire --only-under` ends only the trees you name, when you run it
  (chapter \ref{blow}).

# Requirements {#requirements}

| What | Needed |
|--------------|------------------------------------------------------------------|
| Operating system | Windows 11, 64-bit. Developed and measured on Windows 11 Pro 24H2. Headroom is for Windows 11 only (spec §0). |
| To build | Visual Studio 2022 with the C++ desktop tools (the MSVC x64 compiler). No other dependency. |
| Rights | The daemon is meant to run elevated, in your desktop session (spec §13.1): the logon task starts it with the highest run level, and by hand you start it from an elevated terminal. `headroom run` and the other commands run at the level of whoever calls them. |
| User Account Control | Every measurement in this guide was made with UAC turned off, so every process ran elevated. With UAC on, the split between an elevated daemon and an unelevated wrapper is designed, and the daemon checks its callers either way, but it has not been tested (D30). |
| Processor | The fence is built from the real core topology, in processor group 0. The knob keeps at most half of the physical cores, and at most `[general] max_level` (4 by default). Developed on 8 cores and 16 logical processors, with sibling threads numbered next to each other. |
| WSL | Optional. If it is installed, the emergency blow asks it to shut down (`[blow] wsl`). |
| Disk | About 2.5 MB for the two programs, and a state folder whose log is capped at two files of 8 MB. |

# Getting Headroom {#getting}

Headroom comes as a packaged release, ready to run (section \ref{releases}), or as source that you
build yourself.

## Build from source

You need Git and Visual Studio 2022 with the C++ tools.

```powershell
git clone https://github.com/bochen2029-pixel/headroom
cd headroom
.\build.bat
```

`build.bat` finds the compiler by itself: it uses the one already on your `PATH` if there is one,
and otherwise runs `vcvars64.bat` from Visual Studio 2022 Community's default folder or, failing
that, from the newest Visual Studio with the C++ tools that `vswhere` finds. It compiles with zero
warnings at `/W4 /WX` and links two programs at the root of the repository:

- `headroom.exe`, the console program, with every verb;
- `headroomw.exe`, the same program linked without a console window, which the logon task starts.

Put the folder on your `PATH`, or call the programs by their full path.

## Check the build {#check-build}

```powershell
headroom --version
headroom selftest
```

`--version` prints the version and what this build contains. `selftest` runs offline checks of the
modules, 246 of them, and exits with code 3 if one fails. It acts only on
processes it starts for its own checks, and leaves nothing registered behind. `headroom --help`
lists every verb with its options.

## Where to keep it

Leave the two programs where `build.bat` puts them. The logon task (chapter \ref{autostart}) points
at `headroomw.exe` beside `headroom.exe`; if you move them, run `headroom autostart on` again from
the new place.

## Packaged releases {#releases}

0.2.0 is the first packaged release (D63). On the repository's
[Releases page](https://github.com/bochen2029-pixel/headroom/releases), `headroom-0.2.0-win-x64.zip` holds
`headroom.exe`, `headroomw.exe`, `LICENSE`, `README.md` and this guide, and `SHA256SUMS.txt`
beside it lists the checksums. To check the zip, run this in PowerShell in the folder you saved it
to, and compare the hash it prints with the zip's line in `SHA256SUMS.txt` (the case of the letters
does not matter):

```powershell
Get-FileHash .\headroom-0.2.0-win-x64.zip -Algorithm SHA256
```

Unzip it to a folder you keep, such as `C:\Tools\headroom`: `headroomw.exe` and
`headroom autostart` expect the programs to stay where they are. Then check them as in section
\ref{check-build}.

**The programs are not code-signed.** Windows SmartScreen may warn before the first run: choose
*More info*, then *Run anyway*. A browser may also warn when it downloads the zip.

# First steps {#first-steps}

The steps below take you from a fresh build to a governed machine. Only `headroom run` and the
daemon change anything, and only for what you start with `headroom run`, until you turn on act
mode.

## See what it would do

```powershell
headroom observe --seconds 60
```

`observe` runs Headroom's sensors and classifier on the live machine and prints what it would do:
which trees it would call heavy, by rule or by behavior, and what it would protect. **It changes
nothing.** It works from the built-in rules and thresholds, not from your configuration file.
`--json` prints one object per line, `--verbose` also prints the short-lived rule trees, and
`--level L` reports the fence a given knob level would set.

## Start the daemon

From an elevated terminal:

```powershell
headroom daemon
```

The daemon raises itself to High priority, starts its guard, opens its pipe and, being the daemon
on the default pipe, shows its tray icon and registers the knob's hotkeys. It prints a line naming
the tray and the hotkeys, and a line with its process ID, whether it is on, the level, the fence,
its own priority, the pipe, the state folder and the guard's process ID.

To stop it, press Ctrl+C in its console, run `headroom daemon --stop` from another terminal, or
choose *Quit Headroom* in the tray menu. Each way restores everything first (chapter \ref{undo}).
One daemon runs per state folder, and only the daemon on the default pipe owns the tray and the
hotkeys, unless a test's daemon is given `--ui` (D47, D51).

## Run heavy work in the bucket {#run}

Put `headroom run --` in front of a command:

```powershell
headroom run -- ninja -C build
headroom run -- msbuild MySolution.sln /m
headroom run -- ffmpeg -i talk.mov talk.mp4
```

What happens (spec §13.2):

1. The wrapper starts the command suspended and lowers it to Below Normal CPU priority, low I/O
   priority and low memory priority. It only ever lowers: a caller that already runs at Idle, or at
   very low I/O or memory priority, keeps that (D32). Everything the command starts inherits these
   settings.
2. It hands the command to the daemon, which puts it in a *tree job* of its own, under the fence.
   The daemon adopts only a process its caller has just created and that is still suspended (D34).
3. The command runs; Ctrl+C reaches it; the wrapper returns its exit code.

The command line after `--` is passed to Windows exactly as `headroom` received it from your
shell, never re-quoted, so the command sees what it would see without `headroom run --` in front.

**With no daemon** the command still runs, demoted on its own, and one line on the error stream says
so; `--quiet` drops that line. Headroom *fails open*: a governor that is down never blocks your
work (invariant 6).

**When memory is short,** the daemon's gate is shut: the command waits before it starts, for at most
`[ram] gate_wait_s` (600 s by default), and then starts anyway. With `--no-wait` it does not wait:
it exits at once with code 75.

**If its tree was paused** while it ran, the wrapper does not say so in 0.2.0: a note on the error
stream as the command returns is designed (D21) but not built. `headroom why` tells what happened.

The command sees three variables: `HEADROOM` (`daemon` when a daemon answered the wrapper,
`fail-open` when none did), `HEADROOM_CORES` (how many logical processors it may use) and
`HEADROOM_WHY` (the command that explains what was done to a process, so an agent that ran it can
find out instead of guessing). The wrapper's own failures use codes a command is unlikely to mean:
127 when the command is not found, 126 when it could not be started, 1 for bad arguments (D31).

## Turn the knob {#knob}

The level is the number of physical cores kept away from the bucket, both logical processors of
each. On the development machine, with its eight cores:

| Level | Kept for you | The bucket's processors | Bucket mask |
|------|--------------------------|------------|----------|
| 0 | none: priority only ("polite mode") | all 16 | `0xFFFF` |
| 1 | 1 core, 12.5% | 14 | `0xFFFC` |
| 2 (default) | 2 cores, 25% | 12 | `0xFFF0` |
| 3 | 3 cores, 37.5% | 10 | `0xFFC0` |
| 4 | 4 cores, 50% | 8 | `0xFF00` |

```{=latex}
\begin{figure}[H]
\centering
\begin{tikzpicture}[x=0.74in, y=0.46in, font=\sffamily\footnotesize]
  \foreach \c in {0,...,7} {
    \pgfmathtruncatemacro{\lpa}{2*\c}
    \pgfmathtruncatemacro{\lpb}{2*\c+1}
    \ifnum\c<2
      \def\fillc{hrgreen!20}\def\drawc{hraccent}
    \else
      \def\fillc{black!5}\def\drawc{black!55}
    \fi
    \draw[draw=\drawc, fill=\fillc, rounded corners=3pt, line width=0.6pt] (\c+0.05,0) rectangle (\c+0.95,1);
    \draw[draw=black!22, line width=0.4pt] (\c+0.5,0.16) -- (\c+0.5,0.84);
    \node[text=\drawc] at (\c+0.5,1.25) {core \c};
    \node[text=black!80] at (\c+0.28,0.5) {\lpa};
    \node[text=black!80] at (\c+0.72,0.5) {\lpb};
  }
  \draw[decorate, decoration={brace, mirror, amplitude=5pt}, draw=hraccent, line width=0.7pt]
    (0.05,-0.14) -- (1.95,-0.14) node[midway, below=7pt, text=hraccent, align=center] {kept for you\\at level 2};
  \draw[decorate, decoration={brace, mirror, amplitude=5pt}, draw=black!55, line width=0.7pt]
    (2.05,-0.14) -- (7.95,-0.14) node[midway, below=7pt, text=black!70, align=center] {the bucket: logical processors 4 to 15, mask \texttt{0xFFF0}};
\end{tikzpicture}
\caption{The fence at level 2 on an 8-core, 16-thread processor. Each core's two logical processors are kept, or given to the bucket, together.}
\end{figure}
```

The cores kept are the *first* ones (D38). Measured with a memory-streaming bucket at level 2, a
55 ms piece of foreground work took 56 ms at the median with the first cores kept, against 79 ms
with the last: a waking thread on that machine starts on the low-numbered processors. `[general]
reserve = "last"` keeps the last cores instead.

You turn the knob in three ways.

- **The hotkeys.** `Ctrl+Alt+VolumeUp` keeps one more core for you, `Ctrl+Alt+VolumeDown` one fewer,
  and `Ctrl+Alt+VolumeMute` turns the governor off or on. A keyboard whose knob sends the volume
  keys becomes Headroom's knob while Ctrl and Alt are held, and stays the volume knob without them:
  measured, the registered hotkey swallows the volume step.
- **The command line.** `headroom level 3`, `headroom level up`, `headroom level down`.
- **The tray menu's Level.**

Detents that arrive while one is being handled are taken together and applied in order, stopping
at the ends as a knob does. Measured, a turn was in force 9 to 16 ms after the key, and twenty
turns in half a second left the right level (spec §14). The flyout shows the new position, and the
level survives a restart.

## Away and focus {#away-focus}

**Away.** When you have not touched the keyboard or mouse for `[away] idle_seconds` (180 s) and
nothing plays audio, or as soon as the session is locked, the fence drops to level 0 and background
work gets every core while you are not there. It does not happen while a fullscreen program or a
presentation runs. Priority demotion stays in force throughout. The fence returns with your next
input: measured, 381 ms after a touch of the mouse.

**Focus.** A tree in the bucket whose window you bring to the front, or which plays audio, has its
limits lifted while it has your attention, and they return 3 s after it loses the foreground (5 s
after its audio stops). Measured: Normal priority on every processor 130 ms after the window came
to the front, and limited again 3.4 s after it left. A paused tree you turn to is resumed, because
a suspension is a limit too.

## Optional: act mode {#act-mode}

Act mode extends the bucket to processes Headroom did not start: every tree its classifier calls
heavy by rule, by behavior or by tag (chapter \ref{classifier}). Turn it on with `act = true` under
`[general]` in the config, which the daemon reads again whenever the file changes, or start the
daemon with `headroom daemon --act`.

What act mode does to each such process (spec §6.5, D42):

- it lowers the priority class, the I/O priority and the memory priority to the bucket's, and
  narrows the affinity to the fence, never the other way;
- it records the originals in the journal before it changes anything, so the guard can put them
  back if the daemon dies;
- when the tree is no longer heavy, it puts each setting back, but only if it still holds the value
  Headroom set (D22).

A process gets no job object in act mode. These trees are already running when they are first
seen, a process can never leave a job once it is in one, and putting a running Node-based harness
into a job was measured to tie its whole tree to its lifetime (D24, F22).

**Coding-agent sessions.** The built-in rule matches everything a Claude Code session launches, by a
path pattern (`*\claude-code\*\claude.exe`), never by the bare name `claude.exe`, which the Claude
desktop app shares (D18). The session process itself keeps its priority: it runs the agent loop and
mostly waits on the network. Each new tool shell is demoted when the once-a-second snapshot first
sees it, and what the shell starts inherits the demotion at birth (D40).

Measured against stand-in sessions running real compiler fleets: unmanaged, a fixed piece of
foreground work ran 1.8 to 2.3 times slower than idle at the median, and timer wakeups came 18 to
35 ms late; under act mode, 1.2 to 1.3 times, with wakeups at the idle level, and the fleet kept 96
to 102% of its throughput (F33).

## Ask what happened {#ask}

```powershell
headroom status
headroom why msbuild.exe
headroom why 12345
headroom log --tail 20
headroom log --follow
```

`status` prints the daemon's state in one line: on or off, the level and the fence, away, the trees
and the processes demoted, the memory and disk readings, and anything wrong, such as a refused
config or a journal that cannot be written; `--json` gives the same as one object. `why` answers
"why is this slow?": everything the log holds about one process ID or program name, with the
reason for each action. `log` prints the enforcement log, every action and every refusal with its
reason, and `--follow` keeps printing as lines arrive (chapter \ref{logs}).

# The tray icon, the flyout, the menu and the panel {#tray}

The daemon on the default pipe owns one tray icon, one flyout, one panel and the hotkeys (D47). The
pictures in this chapter are drawn by the program itself, with example figures:
`headroom ui --preview FILE.png` draws them all without a daemon and without a window.

## The icon

![The tray icon at 16, 24 and 36 pixels on a dark and on a light taskbar, and enlarged below. From the left: level 2 with something held back; level 2, idle; off; needs a look; level 0 and level 4, each with something held back.](../img/tray-icons.png){width=100%}

| Icon | Means |
|---------------------|----------------------------------------------------------------|
| Green disc with the level | On, and something is being held back: a tree is in the bucket or a process is demoted. |
| Light disc with the level | On and idle: nothing is in the bucket. |
| Gray ring with a dash | The governor is off: nothing is limited. |
| Amber disc with `!` | Needs a look: a refused config, a journal that cannot be written, memory short at the ladder's pause level or worse, a volume at its critical line, or for a minute after an emergency blow, its result. |

The digit is the knob's level; hovering shows the status line. **Windows 11 puts every new tray icon
behind the "hidden icons" arrow.** Drag Headroom's icon onto the taskbar once, or turn it on under
Settings, Personalization, Taskbar, Other system tray icons. Headroom does not promote itself (D56).

## The flyout

![The flyout in four states: on at level 2; off; away, with the fence dropped and the boxes gray; and a refused config.](../img/flyouts.png){width=100%}

The flyout is a small window above the taskbar that takes neither the focus nor clicks. It shows
for about 1.5 s (`[ui] flyout_ms`) on every knob turn, including one that stopped at an end, since
a knob has no position of its own: the flyout is its position. It also shows when the governor
goes off or on, when a tree is paused or resumed, on a tag, on a refused config, and when the
memory or disk level changes. Never over a fullscreen game or a presentation, and not for ordinary
demotions (D47).

Its first line holds the state's dot, the name and four boxes, one per level, filled up to where
the knob stands; they turn gray while the fence is not in force, because the governor is off or
you are away. Its second line names the level and what is in the bucket, or what needs a look.

## The menu

Right-click the icon.

| Item | What it does |
|----------------------------|-------------------------------------------------------------|
| Headroom · *status* | The status line. Not a command. |
| Turn off (lift every limit) | The governor off; *Turn on* when it is off (chapter \ref{undo}). |
| Level | The knob: 0 priority only, or 1 to 4 cores kept for you. |
| *launched trees* | One line per tree `headroom run` started, marked when paused. Not commands. |
| Treat as heavy | The busiest processes outside the bucket: put one, with what it starts, into the bucket (act mode). |
| Never demote | The roots of the heavy trees: protect one (act mode). |
| Remember these choices as rules | When checked, the two choices above are written as rules to `remembered.toml`. |
| Open the log, Open the config | In Notepad, started through the desktop shell with your ordinary token, never the daemon's (invariant 5). A missing config is written with its defaults first. |
| EMERGENCY BLOW… | Opens the panel straight at its question (chapter \ref{blow}). Shown when `[blow] button = true`. |
| Quit Headroom (restores everything) | Stops the daemon cleanly. |

## The panel

Click the icon and the panel opens: the flyout's two lines and, under them, the red EMERGENCY BLOW
button, with what a blow would end at this moment. Esc, a click elsewhere, or Alt+F4 closes it.
The button and what it does are the subject of chapter \ref{blow}; with `[blow] button = false`
the panel shows only the status.

# Memory and disk protection {#memory-disk}

CPU time is a *flow*: take it away and a job runs slower, nothing breaks, and the change reverses
at once. Memory and disk space are *stock*: once held, they have to be pried loose. So the bucket
keeps a margin from the edge, sized by how fast each resource can be taken back (spec §4.4).

## The memory ladder

Headroom keeps a *margin* of available memory clear of the bucket: the larger of 4 GiB and 12.5% of
physical memory by default (`[ram] margin`), cut to half of physical memory if it is set larger.
When available memory falls into the margin, it climbs a ladder (spec §9).

| Level | Entered when | What Headroom does |
|----------|------------------------------------------|----------------------------------------------|
| 0 OK | available memory is at least the margin | nothing |
| 1 Gate | available memory falls below the margin | new heavy work waits: `headroom run` holds a command before it starts |
| 2 Squeeze | below three quarters of the margin | the bucket's memory priority drops to very low; idle or paused bucket processes have their working sets trimmed, at most every 10 s |
| 3 Pause | below half the margin for 3 s, or free commit below `[ram] commit_headroom` | the newest bucket tree is suspended, then trimmed; another every 3 s while memory stays below the line or commit stays short; the oldest paused tree resumes, one at a time, once available memory has stayed above 1.25 times the margin, with commit clear, for 10 s (longer when trees that came back are paused again) |
| 4 Kill | commit critical with everything already paused | not built in 0.2.0: Headroom warns, and `[ram] allow_kill` changes nothing |

```{=latex}
\begin{figure}[H]
\centering
\begin{tikzpicture}[x=1in, y=1in, font=\sffamily\footnotesize]
  \def\hh{0.44}
  \fill[hrred!20] (0,0) rectangle (2,\hh);
  \fill[orange!26] (2,0) rectangle (3,\hh);
  \fill[yellow!38] (3,0) rectangle (4,\hh);
  \fill[hrgreen!20] (4,0) rectangle (6,\hh);
  \draw[black!45, line width=0.5pt] (0,0) rectangle (6,\hh);
  \foreach \x in {2,3,4} \draw[black!45, line width=0.5pt] (\x,0) -- (\x,\hh);
  \node[align=center] at (1,\hh/2) {\textbf{3 Pause}\\below it for 3 s};
  \node[align=center] at (2.5,\hh/2) {\textbf{2 Squeeze}};
  \node[align=center] at (3.5,\hh/2) {\textbf{1 Gate}};
  \node[align=center] at (5,\hh/2) {\textbf{0 OK}};
  \foreach \x/\t in {0/0, 2/0.5, 3/0.75, 4/1, 5/1.25, 6/1.5} {
    \draw[black!55] (\x,0) -- (\x,-0.05);
    \node[below, text=black!70] at (\x,-0.05) {\t};
  }
  \draw[hraccent, line width=0.9pt, dash pattern=on 3pt off 2pt] (5,0) -- (5,\hh+0.1);
  \node[above, text=hraccent] at (5,\hh+0.1) {paused trees resume above this, held 10 s};
  \node[text=black!70] at (3,-0.36) {available memory, as a share of the margin};
\end{tikzpicture}
\caption{The memory ladder's lines. Each level is left only once memory is 10\% above its line and has stayed there for 5 s, so nothing flaps (invariant 9).}
\end{figure}
```

**What it acts on.** Only the bucket: the trees `headroom run` started and, in act mode, the trees
demoted by rule, behavior or tag. Never a tree that owns the foreground window or an audio session,
and never a tree with a process that holds a listening TCP socket: others wait on such a process,
and the clients of a paused server time out (D41). It never trims, pauses or ends anything outside
the bucket. If the memory is held on your side of the machine, the ladder can only warn; the
emergency blow is your tool for that case (chapter \ref{blow}).

**A fast fall.** Since D59 the daemon reads available memory at every tick, and below half the
margin it pauses the newest tree at once, without waiting out the 3 s hold, when memory is nearly
gone (under a sixteenth of the margin) or still falling fast (by a thirty-second of the margin a
second, or faster). A launched tree is paused on the spot; a tree demoted in act mode waits for the
next snapshot, at most a second.

**What you see.** The flyout on each change of level, the icon turning amber at the pause level, the
memory reading in `headroom status`, and lines in the log (`ram_level`, `squeeze`, `trim`,
`ram_pause`, `ram_resume`, `ram_warn`) with the reason for each step. `headroom why` shows a pause
to whoever asks about the tree.

::: {.status title="Where the ladder stands in 0.2.0"}
Under a real eater the ladder works end to end and stays inside its own tree (F42), and stage 2's
memory item is met, **at its limit**. With a test daemon that saw 9.0 GiB available against a
margin of 7.96 GiB (the pause line, half of it, at 3.98 GiB) and a 6 GiB eater at about 1 GiB/s,
the longest stretch below the line was **5.0 s, 2.5 s and 3.0 s** in the three judged runs,
against the 5 s allowed; before D59 it was 8.0 s (F44). The worst run is the case left to the 3 s
hold by design: an eater that stops just under the line, so the reading stops falling and stays
there for the hold, a tick, and about a second for the pages to come back. A slower machine could
take that case over 5 s.

The case that would show the design wrong, the stage's falsifier, did not happen. With a test daemon
that saw 6.0 GiB against a margin of 5.0 GiB (pause line 2.5 GiB), an eater at about 2 GiB/s was
paused before memory ran out in three runs of three: 2.5 to 2.7 s below the line, its lowest reading
0.25 to 0.75 GiB, never zero (F45). Trimming and pausing restore the margin, so
hard per-tree caps stay opt-in (spec\ §9).

Measured on December 3, 2026, on one machine (8 cores, 64 GiB) 2 to 12% busy. Not tried: an eater
faster than about 2 GiB/s, several eaters at once, a machine under heavy load.
:::

**Known limits** (D58).

- Suspending frees no commit. If the bucket holds the commit, a pause stops the growth and nothing
  more, and the ladder then only warns.
- A coding session's MCP servers that talk over standard input and output hold no listening socket,
  so the ladder may pause them with the session's tools.
- A harness started through `headroom run` is a launched tree, and would be paused whole.
- The daemon trims and suspends while it holds its lock, so the pipe, the tray and the hotkeys wait
  for as long as that takes; this has not been measured.

## The disk-space watch

Each watched volume has two lines, absolute by default rather than percentages: warn below 15 GiB
free, critical below 5 GiB (`[disk] warn_free`, `[disk] critical_free`; D29). A percentage of the
volume is accepted too. By default the watched volumes are the system volume and the volume that
holds the daemon's `TEMP` folder; `[disk] volumes` names others instead.

- **At the warning line** the change is logged and shown.
- **At the critical line** every bucket tree that is writing (at least 1 MiB/s since the last
  reading) is suspended, newest first, and again every 5 s for writers that started since. The
  counters are per process, not per volume, so every writing bucket tree is paused, whichever
  volume it writes to. The flyout and the amber icon tell you, and the log names each tree paused
  (`disk_pause`).
- **Resumed** once free space has been back above the warning line for 5 s. The band between the two
  lines is the hysteresis.

Headroom never deletes anything: disk space comes back only when you delete something. Measured on a
1 GiB test volume with the lines at 300 and 150 MiB: a filler writing 20 MB/s was suspended at
147.2 MiB free, the free space did not move for 8 s, and the filler resumed 5 s after space was
freed (F43).

While the governor is off, neither the ladder nor the watch judges anything (`headroom status` says
so).

# The emergency blow {#blow}

::: {.warning title="What the emergency blow does"}
It ends, at once, every process in your desktop session except the desktop itself, Headroom and the
programs on your exemption list (`[blow] keep`). Then it asks WSL to shut down and opens your restart
list. **Unsaved work in everything it ends is lost.**
:::

The blow is your last resort for a machine that has slowed to a crawl, when a reboot would take
longer: one red control that leaves the desktop standing, as after a fresh logon (spec §11.3, D52).
It is not a reboot: a leak in a driver, or in a service of session 0, stays. And it is not part of
the memory ladder. Nothing fires it automatically (invariant 7).

## Look first

```powershell
headroom blow --list
```

prints what a blow would end right now, by program, with the memory each holds, and what would
survive and why. **It ends nothing.** `--all` lists every process, and `--json` gives the summary as
one object. Use it to choose your exemption list with open eyes.

## Fire it {#fire}

1. **Click the tray icon.** The panel opens: the status and, under it, the red EMERGENCY BLOW button,
   with what a blow would end at this moment.
2. **Click EMERGENCY BLOW.** It turns into BLOW NOW and Cancel, in the same place: the one question.
   The question closes by itself after 15 s.
3. **Press BLOW NOW, hold it for one second, and let go on it.** While you hold it, a darker red
   sweeps across the button from the left over the second; when it is full, the label reads LET GO
   TO BLOW. The blow fires on the release.

![The panel as it opens, and after a click on EMERGENCY BLOW. The figures are examples.](../img/panel.png){width=100%}

The press fires only if all of these hold:

- it comes from a real pointing device, a mouse, touch screen, pen or touchpad, as Windows reports
  the input's origin;
- it begins at least a double-click's time after the button was drawn (600 ms, or more if your
  double-click time is longer);
- it is held for one second, measured between the times Windows stamps on the press and on the
  release, so a slow machine changes nothing;
- it is released on BLOW NOW.

![The question with BLOW NOW held: the fill at 60% of the second, and full, when the button reads LET GO TO BLOW. The figures are examples.](../img/panel-hold.png){width=100%}

**The fill is a picture of the clock, not the clock** (D62). Firing does not look at it. On a
machine slow enough to need the blow, the fill can freeze while the time still runs, and a release a
real second after the press fires even if the fill shows less. So to back out, let go before a
second is up, or slide off the button and let go there: off BLOW NOW there is no fill and the label
reads BLOW NOW, because letting go there fires nothing. Back on it, the fill shows the time since
the press. A press that does not count, made too soon after the button was drawn, shows no fill.

Cancel, Esc, a click elsewhere or Alt+F4 closes the panel. The tray menu's *EMERGENCY BLOW…* opens
the panel straight at its question. With `[blow] confirm = false`, the panel that opens from the
icon asks nothing: its EMERGENCY BLOW button itself fires, on the same press and hold, and fills
the same way. The menu, the hotkey and `headroom blow --fire --yes` still open the question.

```{=latex}
\begin{figure}[H]
\centering
\begin{tikzpicture}[font=\sffamily\footnotesize,
  box/.style={draw=black!45, fill=black!4, rounded corners=3pt, align=center, minimum height=12mm, text width=25mm, inner sep=3pt},
  arrow/.style={-{Stealth[length=2.4mm]}, line width=0.7pt, draw=black!60}]
  \node[box] (icon) {Click the\\tray icon};
  \node[box, right=8mm of icon] (panel) {The panel:\\EMERGENCY BLOW};
  \node[box, right=8mm of panel] (ask) {The question:\\BLOW NOW \textbar\ Cancel};
  \node[box, right=25mm of ask, text width=18mm, draw=hrred, fill=hrred!10, text=hrred!85!black] (fire) {\textbf{The blow}};
  \draw[arrow] (icon) -- (panel);
  \draw[arrow] (panel) -- node[above=1pt, font=\sffamily\scriptsize] {click} (ask);
  \draw[arrow, draw=hrred, line width=1.1pt] (ask) -- node[above=1pt, align=center, font=\sffamily\scriptsize, text=hrred] {press, hold 1 s,\\release on it} (fire);
  \node[box, below=10mm of ask, text width=55mm, fill=white, align=left] (others)
    {Tray menu: EMERGENCY BLOW\ldots\\The blow hotkey, unbound by default\\\texttt{headroom blow -{}-fire -{}-yes}};
  \draw[arrow] (others) -- node[right=2pt, font=\sffamily\scriptsize, align=left] {open the question;\\never fire} (ask);
\end{tikzpicture}
\caption{The only way to fire a blow of the whole session is a person's press and hold on BLOW NOW (with \texttt{confirm = false}, on EMERGENCY BLOW). A click, a double-click, a posted or sent message, a synthesized key or a script fires nothing (D61).}
\end{figure}
```

## What only opens the question

- **The blow hotkey**, `[hotkeys] blow`, unbound until you bind one, for example
  `"Ctrl+Alt+Shift+Backspace"`. It does not auto-repeat.
- **`headroom blow --fire --yes`**, typed in a terminal.

Both open the panel at its question, for a person to answer. Asking again while the question shows
changes nothing.

## What never fires it

A click; a double-click; clicks queued while the machine was busy; a posted or sent window message;
a synthesized keystroke; a script. Posted and sent presses were tried and refused (D61). One
documented exception stands: input injected by a program with UIAccess rights counts as hardware,
and only a deliberate actor gets there.

Why a hold: the reviews of the earlier click-to-confirm designs kept finding ways for stray clicks
and scripts to slip through, and a second's hold on the red button is deliberate by any measure,
whoever opened the panel. It guards against accidents, not attackers: a program that runs as you
could end your programs by itself (D61).

## When it refuses

- A daemon that is not on the default pipe, such as a test's, never fires a blow of the whole
  session.
- `headroom blow --fire --yes` is refused to a caller inside the bucket, under a coding-agent
  session (by default, one of Claude Code's) or in another session, and when the daemon has no
  tray or the button is turned off (D52, D61).
- A press while the daemon is stopping is refused.
- A second blow within 10 s of the last is refused.

Each refusal is logged with its reason.

## What survives

- Everything of other users and of other sessions: the system, services, security software, and the
  virtual machine behind WSL, which has a step of its own (below).
- What cannot be opened, or whose program cannot be read, and every process Windows marks critical:
  ending one would stop the machine (D54).
- Headroom itself: every `headroom.exe` and `headroomw.exe`, by name. That is the daemon, its
  guard, the command that asked and any `headroom run` wrapper, but not the commands the wrappers
  run.
- **The desktop**: the shell, the input stack, the hosts of per-user services, the console hosts
  and the accessibility tools, each only when it runs from the Windows folder (or, for the console
  host, from Windows Terminal's own); and what the shell's own panes started, such as the search
  pane's and the Start menu's WebView2 processes. This list is built in and is not yours to clear:
  without it there would be no desktop to come back to (D52, D55).
- **The programs on your exemption list**, `[blow] keep`, by image name or by path pattern. It names
  programs, not trees: what a kept program started is ended unless it is on the list too. By default
  it keeps the Claude desktop app and Claude Code sessions; empty it to keep nothing.
- The terminal a kept program runs in, because ending the terminal would end the program (D55).
- The daemon's own console, and every process attached to it (D61).
- Tools that must not be cut off half-way: disk and image tools, Windows servicing and installers,
  fan controllers (D55). A firmware updater cannot be known by its name: put yours on `[blow] keep`.

## How it ends things

Each target is opened once, with every right the blow needs, and checked by its creation time. It is
suspended first, so the load stops at once and nothing can start a replacement; then it is ended;
then the process table is read again, until a reading finds nothing left, or after four passes
(D54, D60). Each suspension is written to the journal before it happens, like every suspension
Headroom makes. If the journal cannot be written, or less than 512 MiB of commit is free, nothing
is suspended first and the targets are ended all the same. Whatever could not be ended is resumed
and named in the log: nothing is left frozen.

Measured with `headroom blow --fire --only-under`, which suspends nothing first, on a stand-in tree
of 215 processes that kept starting five more every second: all 215 ended in 131 ms, in one pass,
while a control tree beside it ran on (F39).

## Afterwards

The flyout says how many programs ended and how much memory came back, and the tray icon shows it
for a minute. If `[blow] wsl = true`, WSL is asked to shut down (`wsl --shutdown`, started through
Explorer, as you). Then each entry of `[blow] restart` is opened as a double-click would open it,
also through Explorer and with your ordinary token, never by the elevated daemon (invariant 5). The
restart list starts empty: by default you get a bare desktop.

## Try the panel safely

```powershell
headroom ui --demo 60
```

shows a second tray icon and its panel by themselves, for 60 s, with made-up figures. Click the
icon, click EMERGENCY BLOW, press and hold BLOW NOW: the demo only prints what it would have done.
Nothing is governed and nothing is ended.

## End one tree instead

```powershell
headroom blow --fire --only-under 12345
```

ends that process and everything descended from it, and nothing else (D54). It refuses the desktop
or Headroom as a root, a root the command itself runs under, and a tree of more than `--max`
processes (64 unless given). The exemption list does not apply to a tree you name. Each process it
ends exits with code `0xB10`. Without `--daemon`, the command does the work in its own process,
whether or not a daemon runs, and suspends nothing first; with `--daemon`, the daemon does it and
suspends each process first under its journal, for a caller in its session whose rights are at
least the daemon's.

## What has been tested

Tested by script: the refusals of the command line and of `--fire --yes`; that posted and sent
keys, clicks, and presses held past the second fire nothing; that a scoped blow through the daemon
suspends first; and the engine on a scoped stand-in tree (F39). Tested by hand, since no script
can make a hardware press: in `headroom ui --demo`, a person's press and hold on BLOW NOW fired the
demo's blow, and the fill showed the second's progress (both on 2026-12-03). Not tested: a real blow
of the whole session, and the WSL step (D61). The refusals made at the press itself (a test's daemon, a daemon that
is stopping, a second blow within 10 s) were checked by reading the code.

# Stopping and undoing everything {#undo}

Everything Headroom changes, it can put back, and it says what it did. This chapter lists the ways,
from the lightest to the end.

## Turn the governor off

Off lifts every limit, puts every demoted process back and resumes everything Headroom suspended.
The trees are kept, so the limits return at the next tick when you turn it on again, and a tree
started while the governor is off is held in a job with no limits (D46). The setting survives a
restart. While it is off, the memory ladder and the disk watch judge nothing.

- `headroom toggle`, or `headroom pause` (off) and `headroom resume` (on);
- `Ctrl+Alt+VolumeMute`;
- the tray menu's *Turn off (lift every limit)*.

## Pause and resume one launched tree

`headroom pause PID` suspends the tree `headroom run` started that holds the process;
`headroom resume PID` or `headroom resume --all` lets it go on. Each process is suspended at most
once, listed in the journal before it is suspended, and resumed exactly once: by the daemon, by the
guard if the daemon dies, or by the next daemon (D20, D46). Refused: a tree with a process that holds
a listening TCP socket (D41), a tree that owns the foreground window or an audio session, the
caller's own tree, and any tree while the governor is off. A paused tree you turn to is resumed.

## Stop the daemon

- Ctrl+C or Ctrl+Break in its console;
- `headroom daemon --stop`, which waits up to 8 s for the daemon to go;
- the tray menu's *Quit Headroom (restores everything)*.

A clean exit restores everything before the daemon ends (invariant 3): each tree's fence lifted and
its priorities put back where they still hold Headroom's values, every demoted process put back,
everything suspended resumed. If the daemon's console window is closed, it has up to 4 s to do the
same, and the guard covers a miss; that path has not been tested.

## If the daemon dies

The guard is a small second process the daemon starts. It holds its own handle to every tree job and
reads the journal. When the daemon dies, the guard lifts every fence, resumes everything listed as
suspended, and puts back every original setting that still holds what Headroom set (D19, D22).
Measured: 104 to 123 ms for launched trees, and nothing frozen 8 ms after the daemon was killed while
a tree was paused. The daemon replaces a guard that dies (D37), and a new daemon reads what the last
one left and finishes the job (D51).

## What a stop leaves behind

- Commands started while no daemon ran keep the demotion they were started with: that is what
  `headroom run` was asked to do.
- A process can never leave a job. A launched tree stays in its job, without limits, until it exits.
- The state folder and its files, and the logon task if you made one. Chapter \ref{uninstall}
  removes them.

# Troubleshooting and questions {#faq}

**The tray icon is not there.** Windows 11 hides new tray icons behind the arrow: drag it out once
(chapter \ref{tray}). Only the daemon on the default pipe has a tray icon, and `[ui] tray = false`
hides it.

**The hotkeys do nothing.** Run `headroom ui --check-hotkeys`: for the knob's three hotkeys it says
whether Windows would register each one, or whether another program holds it (a running daemon
does). Your keyboard's software must send Ctrl+Alt+Volume for the knob, or you bind other keys in
`[hotkeys]`. A hotkey that cannot be registered is logged, shown in the daemon's first lines and
in `headroom status --json`, and the daemon runs on.

**`headroom run` printed a line and ran the command on its own.** No daemon answered in time, so the
wrapper failed open and demoted the command itself. If a daemon is running, `headroom log` shows why
it refused, if it did.

**My command waits before it starts.** The gate is shut: memory is short, or a tree the ladder
paused has not been resumed yet. It waits at most `[ram] gate_wait_s`, then starts; `--no-wait`
makes it exit at once with code 75 instead. `headroom status` shows the memory level.

**A command says "the caller is in the bucket".** A process in the bucket may read the status and
use `headroom run`, but may not turn the knob, turn the governor off or on, pause or resume a
tree, tag, or stop the daemon (D45), nor open the blow's question (D52). Use the tray or the
hotkeys, a terminal outside the bucket, or `[general] bucket_may_control = true`.

**Rules and tags change nothing.** They act only in act mode (`[general] act = true`).

**The icon is amber.** Hover over it to read why: a refused config (with its line number), a
journal that cannot be written, memory short, a volume at its critical line (all four are in
`headroom status` too), or, for a minute after a blow, its result (in `headroom log` as well).

**A program is slow and I do not know why.** `headroom why <program.exe>` or `headroom why <PID>`
lists what was done to it and why. In act mode, to keep a program from ever being demoted:
`headroom tag <program.exe> protect --remember`. A command started with `headroom run` is in the
bucket whatever its tags.

**`status` says the journal cannot be written.** Without a journal nothing could be undone after a
crash, so nothing more is limited until it can be written (D50). Free some space on the volume that
holds `%LOCALAPPDATA%`. A daemon whose first journal write fails does not start.

**Does Headroom ever raise a priority?** Only its own: the daemon raises itself to High (spec §13.1).
Everything else it only lowers, and on release it puts back exactly what it changed, if no one else
has changed it since.

**Will it end my programs?** Never by itself. Only the emergency blow ends processes, and only when a
person fires it, or `headroom blow --fire --only-under` when you run it.

**Can an agent fire the emergency blow?** No. Nothing a program can send fires it, short of the one
documented exception (input injected by a program with UIAccess rights); a caller under a
coding-agent session (by default, one of Claude Code's) cannot even open its question; and the hold
must come from a real pointing device (chapter \ref{blow}).

**It runs beside other tools that lower priorities.** Headroom only lowers, and it restores only what
still holds its own value, so it leaves other tools' choices alone (D22). A process another tool
started at Idle stays at Idle.

**My game has anti-cheat.** Put it on `[protect] games`: act mode then never demotes it, so the
governor leaves it alone unless you start it with `headroom run`. The emergency blow still ends it,
unless it is on `[blow] keep` too.

**The machine is still slow.** Look at where the load is: on your side of the machine (Headroom does
not act there; for memory and disk space it warns), on a slow disk (I/O priority did not help on a
slow SATA SSD, F32), or outside the bucket because act mode is off. `headroom observe` shows what
Headroom would call heavy.
