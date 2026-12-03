# Architecture: how the design maps onto this repo

The design is spec §13 (process model, wrapper steps, the tick, state). This file does not
repeat it. It holds what the spec leaves to the implementer: which file owns what, which sibling
tools are worth reading first, and the design points that surfaced while laying the repo out.

**Everything under "Planned" is provisional.** It is the scaffold session's proposal, made
before any stage 0 experiment. Stage 0 may change the shape (T1 in particular decides how trees
are built). Change it freely until code exists; after that, by a record in
[DECISIONS.md](DECISIONS.md).

## What exists

| File | What it is |
|---|---|
| `src/headroom.cpp` | Verb dispatch and the selftest. One table feeds `--help`, `--about` and the dispatcher. Working: `observe`, `daemon`, `guard`, `run`, `status`, `level`, `log`, `why`, `selftest`. |
| `src/version.h` | Version, stage phrase, purpose line. |
| `src/util.h` | The selftest counter, JSON escaping, UTF-8, case folding, globs, time. |
| `src/nt.h/.cpp` | Every ntdll call: the process table, a process's command line, I/O priority get and set, a thread's suspend count. |
| `src/snapshot.h/.cpp` | The process table, ancestry validated by start time, CPU per window (`CpuHistory`). |
| `src/identity.h/.cpp` | Per process, cached by PID and start time: openable, same user, image path, command line on demand. Query access only. |
| `src/topology.h/.cpp` | Core map and fence masks. |
| `src/focus.h/.cpp` | Foreground owner (UWP unwrapped), notification state, idle time, lock tracking. |
| `src/audio.h/.cpp` | Processes with an active audio session. |
| `src/classify.h/.cpp` | Spec §5 as pure logic: verdicts, trees and events each tick. Opens nothing. |
| `src/observe.h/.cpp` | `headroom observe`: the modules above on the live machine, printing what headroom would do. |
| `src/run.h/.cpp` | `headroom run`: the wrapper. Demotes the command it starts (D32), hands it to the daemon if one answers, fails open if not. |
| `src/flatjson.h` | Flat JSON objects for the pipe and the journal; integers kept exact. |
| `src/state.h/.cpp` | The state folder (D33), the pipe name, the journal (atomic replace). |
| `src/pipe.h/.cpp` | The daemon's pipe: user-only DACL, first instance, remote clients refused; a client with a timeout that queues behind other callers. |
| `src/trees.h/.cpp` | Tree jobs: adopt, the fence, lowered-only members, the focus exemption, restore with a compare. |
| `src/daemon.h/.cpp` | `daemon`, `guard`, `status`, `level`. Stage 1a: the bucket for launched trees, and nothing else; it watches and replaces its guard (D37). |
| `src/log.h/.cpp` | The enforcement log (D36): `log.jsonl` appended by the daemon and the guard; `headroom log` and `headroom why`. |
| `src/sense.h/.cpp` | The sensing half of a tick, shared by `observe` and the daemon: the snapshot turned into the classifier's inputs. |
| `src/act.h/.cpp` | Stage 1b's actuator: per-process demotion of the classifier's heavy trees, lowered only, inherited originals, journal records for the guard; behind `--act` (D42). |
| `tests/act.ps1` | Stage 1b on two stand-ins, the daemon scoped to them; checks the real sessions are untouched. |
| `tests/act-trial.ps1` | Stage 1b on the real machine, unscoped and bounded, with every touched process checked afterwards. Operator's go-ahead per run. |
| `tests/fleet.ps1` | The product against stand-in sessions running real compiles: foreground work, fleet throughput and exposure, unmanaged against level 0 and level 2. Load. |
| `tests/behavior.ps1` | The behavior rule at its real thresholds, with a negative control. Load. |
| `src/config.h/.cpp` | The config file (D44): a TOML subset, `Settings`, the commented default file, hot reload, remembered rules; `headroom config`. |
| `src/freeze.h/.cpp` | The suspend ledger (D20, D46): each process suspended at most once, journal first, resumed once; the TCP listener table (D41). |
| `src/ui.h/.cpp` | The UI thread (D47): hotkeys, tray icon, flyout, menu; `headroom ui --preview \| --check-hotkeys`. |
| `tests/control.ps1` | The config, the governor's switch, pausing a tree, the refusals, tags, `daemon --stop`. Quiet. |
| `tests/ui.ps1` | The tray, the flyout and the hotkeys on a test daemon with `--ui`. Quiet in load. |
| `src/autostart.h/.cpp` | `headroom autostart on \| off \| status` (D48): the logon task for `headroomw.exe daemon`, through the Task Scheduler's COM interface. |
| `headroomw.exe` | The same objects linked for the Windows subsystem: the daemon at logon, with no console window. |
| `src/blow.h/.cpp` | The emergency blow (D52, D54): the plan (what it would end, what always survives; pure; `headroom blow --list`) and the engine `blow_fire`, which this build fires only inside a scope (`headroom blow --fire --only-under PID`). |
| `tests/blow.ps1` | The engine fired inside a scope on a stand-in tree of about 200 processes that keeps starting children. A small load. |
| `tests/desk.ps1` | Away and back, the focus exemption, the knob by real keys; waits for an unlocked, idle desktop. |
| `tests/autostart.ps1`, `noderoot.ps1`, `cost.ps1` | The logon task under a test name; D24 on a real Node tree; the daemon's own cost. Quiet. |
| `tests/daemon-smoke.ps1` | End-to-end test of stage 1a on its own processes, a test pipe and a test state folder. |
| `tests/handshake.ps1` | The wrapper's handshake 40 times in a row and 20 at once; every one must be adopted. |
| `tests/guard-handles.ps1` | 30 short trees; neither the guard nor the daemon may keep a handle per ended tree. |
| `tests/storm.ps1` | Stage 1's spawn-storm item: the job's own count must equal every process of the storm. Load. |
| `tests/t7-levels.ps1` | T7, T4b and stage 1's burner item in one bounded run of twelve configurations. Load. |
| `tests/interrupts.ps1` | Interrupts and DPCs per logical processor (T4b's quiet half). |
| `headroom.rc`, `headroom.manifest` | Version resource; `asInvoker`, PerMonitorV2 DPI, UTF-8 code page, long paths (D12). |
| `build.bat` | `build.bat`, `build.bat spikes`, `build.bat tests`, `build.bat all`, `build.bat clean`. |
| `spikes/t0*.cpp`, `spikes/t1*.cpp`, `spikes/t01_tree.js`, `spikes/f27_clock.cpp`, `spikes/t09_suspend.cpp` | The experiments; status in `spikes/README.md`. Throwaway by design: nothing in `src/` may include them. |
| `tests/probe.cpp` | The latency probe of §12, the measuring stick for every load test. |
| `tests/burn.cpp`, `eat.cpp`, `fill.cpp`, `spawn.cpp` | Load generators with built-in limits and `--dry-run`. Not run yet. |

Binaries: `headroom.exe` at the repo root (console subsystem, every verb). Objects and spike
and test executables go under `build\`, which is not committed.

## Planned

### Binaries

- `headroom.exe`: wrapper, CLI, and the daemon when run from a console.
- `headroomw.exe`: the same objects linked for the Windows subsystem, for the daemon started at
  logon, so no console window appears. vramtop does this (`vramtopw.exe`).

### Modules

Built in 0.0.2 (the half that only observes): `nt`, `snapshot`, `topology`, `focus`, `audio`,
`classify`, plus `identity` and `observe`, which this table did not foresee. Stage 1a built
`tree` as `trees`, `journal` inside `state`, `guard` inside `daemon`, `ipc` as `pipe`, `wrapper`
as `run`, and `log` (D36). Stage 1b built `actuate` as `act`, with `sense` shared by `observe` and
the daemon (D42). The rest is planned.
`nt` holds the process table, command line and I/O priority today; suspend and resume join it
with stage 2, each with a selftest that touches only the test's own processes.

| Module | Owns | Spec | Stage | Reference |
|---|---|---|---|---|
| `nt.h/.cpp` | The only place native and undocumented calls live: the process-table query, `NtSetInformationProcess(ProcessIoPriority)`, `NtSuspendProcess` and `NtResumeProcess`. Each brings a selftest check. | §16.3 | 1 | The community headers in spec §17 |
| `snapshot.h/.cpp` | The per-tick process table: CPU, memory, I/O, parent, start time; ancestry validated by start time | §5.6, §13.3 | 1 | everywho's `who.cpp`, `counters.cpp`, `rates.h` |
| `topology.h/.cpp` | Core map, fence mask per level | §7 | 1 | `spikes/t04_topology.cpp` |
| `focus.cpp` | Foreground owner with UWP unwrapping, notification state, idle time | §5.1 | 1 | — |
| `audio.cpp` | Audio sessions and their PIDs, kept current by notifications | §5.1 | 1 | — |
| `classify.h/.cpp` | §5 in precedence order, grace periods, app family | §5 | 1 | everywho's agent attribution, for how it finds a session's processes |
| `tree.h/.cpp` | Trees, one job per tree, the completion port, accounting | §6.1 to §6.4 | 1 | — |
| `actuate.h/.cpp` | Apply desired minus actual: priority class, affinity, I/O and memory priority, suspend, resume, trim. Reads back what it set. Records originals and restores them. | §6.5 to §6.7, §8 | 1 | — |
| `policy_cpu.cpp` | Level, fence, polite and away modes | §7 | 1 | — |
| `journal.h/.cpp` | Suspended PIDs and tree roots on disk, written before the suspend | §13.4, invariant 2 | 1 | — |
| `guard.cpp` | Watch the daemon's handle; resume what the journal lists | §13.1 | 1 | — |
| `ipc.h/.cpp` | Named pipe, JSON lines, caller validation | §13.1, §13.2, invariant 5 | 1 | — |
| `wrapper.cpp` | `headroom run` | §13.2 | 1 | — |
| `config.h/.cpp` | Load and hot reload | §13.4, App. A | 1 | — |
| `log.h/.cpp` | Every enforcement action with its reason; `why` reads it | invariant 8, §14 | 1 | — |
| `ui.cpp` | Tray icon, flyout, the three hotkeys | §14 | 1 | `facet_gui.cpp`, `vramtop_gui.cpp` for DPI handling |
| `probe.cpp` | Scheduling, UI and spawn latency | §12 | 0 to 1 | — |
| `policy_ram.cpp`, `mem.cpp` | The ladder; RAM and commit sensors | §9 | 2 | — |
| `policy_disk.cpp` | Free-space thresholds, pausing writers | §11.1 | 2 | — |
| `policy_vram.cpp`, `vram.cpp` | Admission gate, over-commit alert, the sensor | §10 | 3 | vramtop's `gpu_snapshot.{h,cpp}` as source, or vramtop's JSON |
| `mcp.cpp` | `status --json`, the MCP server | §11.2 | 3 | The MCP framing in vramtop's `vramtop.cpp` |

A reference is something to read for the shape of a problem. What enters this repo is written
here and brings its own selftest check; nothing links against another tool's objects. The earlier
governor found on the development machine is not a reference for code at all (D14).

### Threads

| Thread | Why it must be its own |
|---|---|
| UI | Owns the message loop. `RegisterHotKey` posts to the registering thread, and an out-of-context `SetWinEventHook` delivers through the installing thread's loop, so hotkeys and the foreground hook live here with the tray and flyout. |
| Tick | The 500 ms reconcile (§13.3). Never blocks on UI or a pipe client. |
| Job port | Waits on the completion port for new-process, exit and limit messages; feeds the tick's queue. |
| Pipe | Serves wrapper and CLI clients. A stuck client must not stall the tick. |

Audio session notifications arrive on COM's threads and are queued for the tick.

## Open design points

None is decided. The first seven were found while scaffolding.

1. **The probe is a separate process.** See F6 in [CLAIMS.md](CLAIMS.md): a thread inside the
   High-priority daemon cannot sit at Normal priority.
2. **The wrapper passes the command line through untouched.** Take the tail of
   `GetCommandLineW()` after ` -- ` and hand it to `CreateProcessW` as is. Rebuilding a command
   line from `argv` re-quotes it, and the callers here are Git Bash and PowerShell, each with
   its own quoting. The wrapper must add no third layer.
3. **How the wrapper reports its own failures.** *Resolved by D31:* 127 not found, 126 could not
   start, 1 bad arguments, each with a line on stderr.
4. **Where state lives.** *Resolved by D33:* `%LOCALAPPDATA%\headroom`. On a machine with UAC
   on, the daemon is elevated and these files are writable by unelevated processes, so none of
   them may ever name something to execute (invariant 5), and the guard checks a handle value
   from the journal before using it (D35).
5. **Who starts the guard, and who notices when the guard dies.** *Resolved by D37:* the daemon
   starts it, checks it every tick, and replaces one that died, handing the new one every tree
   job. Measured: a killed guard was replaced in 365 to 493 ms, and the replacement restored
   everything when the daemon was then killed.
6. **Config format.** F11.
7. **Caller validation on the pipe.** `GetNamedPipeClientProcessId` for the caller, the snapshot
   for parentage with start-time validation, same session only. On this machine every client
   is High integrity because UAC is off; on a machine with UAC on they are medium (F4).

From the post-mortem of an earlier governor found on the development machine:

8. **Limits must survive the daemon** (F14, P4). The guard holds a handle to every tree job.
   The journal carries job names and every original setting, not only suspended PIDs.
9. **A suspend ledger** (F15, P5). One suspend per process at most, recorded before it happens,
   undone exactly.
10. **Telling the agent** (F16, P6). The wrapper is the one piece that sits in the agent's own
    terminal; it is where a notice can be left.
11. **No GPU vendor library in the daemon.** Three of that governor's processes died inside
    `nvml.dll` on 2026-09-11 (Application event log). The daemon is the one process that must
    not die, so the VRAM sensor is better read from a separate process than linked in.
12. **Supervision is headroom's own job.** Task Scheduler's restart-on-failure reportedly did
    not bring that governor's crashed guards back. The daemon and guard have to restart each other;
    this is the other half of point 5. *Half resolved:* the daemon replaces a dead guard (D37),
    and a dead daemon is undone by its guard. Who starts a new daemon is open: the logon task,
    the user, or the guard. A guard that respawns the daemon would be headroom starting an
    elevated process by itself, which sits badly with the spirit of invariant 5 (a reading, not
    a decision).

From the quiet half of stage 0 (2026-11-27). Each is measured; see [CLAIMS.md](CLAIMS.md).

13. **What a tree job is for.** Membership, accounting, the completion port and the fence:
    yes, all measured to work. The priority class: probably not, because a job limit raises
    members that were lower and makes `SetPriorityClass` silently do nothing (F19, P8). Per
    process classes are inherited by later children (T2), so the job does not need to carry
    them.
14. **Harness roots enter at birth or not at all.** Late-tagging a Node root that has already
    spawned makes the tree die with it, detached children included (F22, P9). The wrapper path
    is clean (T1).
15. **Console hosts are members.** A tree job holds a `conhost.exe` for each console child with
    its own console (F20). The classifier's never-touch check and the job's reach disagree
    about them; decide which wins.
16. **The snapshot cadence.** At about 18 ms of CPU per full snapshot here (F21), the tick
    cannot take one every 500 ms within the stage 1 budget. Tree membership comes from the job
    ports; the full snapshot serves untracked processes and the catch-all, less often (P10).
17. **Restore with compare.** Other tools on this machine lower the same kind of processes
    (F18). Restore only what is still the value headroom set (P7).
18. **Locked is away.** A foreground of NULL that persists, with the notification state
    `not_present`, means the session is locked (F24), not "keep the last foreground".

From finishing stage 1a (2026-11-27). Each is measured; see F28 and F29 in [CLAIMS.md](CLAIMS.md).

19. **The guard's journal poll.** *Resolved by D35 as amended:* the daemon gives the guard each
    handle before the tree's process is in the job, so the guard has nothing to poll for; it
    blocks on the daemon's process handle (0% of one core, from 0.17%). Measuring it also found
    the guard keeping a handle per ended tree, now closed by the daemon.
20. **One pipe call at a time.** The server answers one call at a time. A run request now makes
    one write-through journal save, not two: a handshake's median fell from 43 to 34 ms, and in a
    burst of 20 launches the last root waited 185 ms instead of 278. Fine now; a fleet starting a
    hundred tools at once would not be, because the wrapper's ping gives up at 500 ms and the
    command then runs on its own.
21. **Saves per knob detent.** A turn costs its journal save, not its fence (F28). When the
    hotkeys arrive, coalesce the saves of a burst and keep the fence immediate.
