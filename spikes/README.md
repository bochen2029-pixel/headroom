# spikes: the stage 0 experiments

Small throwaway programs that settle the spec's [T] items on this machine. One `.cpp` per
experiment, built by `build.bat spikes` into `build\spikes\`. Status of each claim is tracked in
[`docs/CLAIMS.md`](../docs/CLAIMS.md); results go in the lab notebook.

`t04_topology.cpp` is finished and is the template.

## When a spike may run

This machine is the operator's working desktop and runs many live sessions. The operator's
standing instruction is that nothing done here may crash or interfere with them (D15). Every
spike is therefore in one of two classes, and its class is stated in its protocol.

| Class | Meaning | Who decides when it runs |
|---|---|---|
| **Quiet** | Read-only, or touches only short-lived processes the spike itself started, with negligible CPU, memory and disk. | Anyone, any time. |
| **Needs go-ahead** | Everything else: load, suspension, input capture, trace sessions, pressure on a shared resource, or a long run. | The operator, for that specific run, at a time they pick. Ask first, say what it does and for how long, and wait. |

| Quiet | Needs go-ahead |
|---|---|
| T1, T2, T3 part one, T4a (done), T8, T10 snapshot half, the probe on its own | T3 part two, T4b, T5, T6, T7, T9, T10 ETW half, T11, and every load generator in `tests/` |

Writing and compiling a spike is always fine. The class is about running it.

### Before a run that needs go-ahead

Other work on the development machine is timing-sensitive too, so such a run follows a procedure
agreed with the machine's other users on 2026-11-27:

1. The owner names the time and approves the specific run.
2. A few minutes ahead, tell the machine's other users what will run and for how long. They
   raise a quiet-box flag, `QUIET_BOX.flag` in `%TEMP%` (present = busy, start nothing), and
   stop their own running jobs.
3. Run. Record the probe's idle baseline the same day.
4. Send the end message. They lower the flag and resume.

Headroom never creates, deletes or edits that flag itself: it belongs to the machine's other users.

## Status

| Spike | Claim | Class | Status |
|---|---|---|---|
| `t01_jobs.cpp` + `t01_tree.js` | T1, A10, A11, F14, F19, F20, F22, F23 | quiet | done 2026-11-27 |
| `t02_inherit.cpp` | T2, A12 | quiet | done 2026-11-27 |
| `t03_iopriority.cpp` | T3 part one, A13 | quiet | done 2026-11-27 |
| `t04_topology.cpp` | T4a, A8 | quiet | done 2026-11-27 |
| `t08_focus.cpp` | T8, A2, A5, F24 | quiet, needs the owner at the keyboard | written, smoke-tested |
| `t10_snapshot.cpp` | T10 snapshot half, A3, A9, F21 | quiet | done 2026-11-27 |
| `f27_clock.cpp` | F27: the coarse clock against a fresh creation time | quiet | done 2026-11-27 |
| `t09_suspend.cpp` | T9, F15, A16, A17: suspend and resume of its own workers, a client and a server | needs go-ahead (its own processes only) | done 2026-11-27 |
| `tests/interrupts.ps1` | T4b quiet half: interrupts and DPCs per processor | quiet | done 2026-11-27 |
| `tests/t7-levels.ps1` | T7, T4b, stage 1's burner acceptance item | needs go-ahead | done 2026-11-27, six runs |
| `tests/masks.ps1` | T4b under a memory-heavy bucket, alternated and repeated | needs go-ahead | done 2026-11-27 |
| `tests/t3-io.ps1` + `tests/disk.cpp` | T3 part two: a foreground reader beside a writer at each I/O priority | needs go-ahead | done 2026-11-27 on D:, write-through writer |

The raw outputs of the recorded runs are kept with the author's working records; the numbers they gave are in [`docs/CLAIMS.md`](../docs/CLAIMS.md).

## Conventions

- One file, OS libraries only, no shared headers. A spike is allowed to be ugly; it is not
  allowed to need another spike.
- The header comment says what the spike settles, what it does not, and its class.
- It prints a table for people and then **one JSON line** starting `{"spike":"<name>",...`.
  That line is what gets pasted into the lab notebook.
- Exit 0 when the measurement was taken, whatever it showed. Exit 2 when it could not be taken.
- Name: `tNN_<what>.cpp` after the [T] claim it settles, or `fNN_<what>.cpp` after a finding.

## Safety rules for every spike

UAC is off here, so every spike runs with the full administrator token.

1. **Act only on processes the spike started.** Never a live harness session, a browser, a
   resident service, or anything picked by name or PID from the running system.
2. **Children get their own console or none.** A child that shares your shell's console and is
   then suspended or fenced can hang the shell that started the spike.
3. **Anything that suspends** writes the PID to a file first, prints the command that resumes
   it, resumes it itself after a fixed time, and resumes it on Ctrl+C.
4. **Anything that takes input** (a hotkey, a hook) exits by itself after a stated number of
   seconds and unregisters on the way out.
5. **Load is bounded.** A run length is required, and memory and disk loads take a hard cap.
   Nothing fills C: and nothing drives commit to the limit.
6. **Leave nothing behind.** No scheduled task, registry value, PATH change, service, trace
   session, or file outside `build\` and a named temp folder the spike deletes.
7. **Never run the earlier governor** found on the development machine, and never use its output as a reading (D14).

## Protocols

### T1 · job nesting with a Node harness
**Class.** Quiet: it touches only a Node tree it starts, and the load is a handful of idle
processes. **Done:** `t01_jobs.cpp`, cases A to F plus C2 (tagged after start, before the first
spawn), which was added when case C surprised; see the lab notebook of 2026-11-27.
**Question.** Launched through a wrapper, does a Node process's whole tree stay in the tree job,
with libuv's own job nested under it? And what happens when an already-running Node root is put
in a job late?
**Method.** A prototype wrapper: create a job with no breakaway and no kill-on-close, start
`node spawn_tree.js` suspended, assign, resume. The script spawns children that spawn
grandchildren, some detached. Enumerate the job's members (`JobObjectBasicProcessIdList`) and
compare with the PIDs the script reports. Then the late case: start the same script unwrapped,
assign its root to a fresh job after it has spawned once, have it spawn again, and check whether
the new children start, which jobs they are in, and whether killing the root still takes its
children down.
Two more steps, on the same tree. First, note the starting state: is the spike's own process
already in a job? Run from a harness shell it is expected to be (F17), which makes every job
the spike creates a nested one. Second, close the last handle to a job that still has members,
then try to open it again by name and to change a limit: this says what a crashed daemon leaves
behind (F14).
**Record.** Members versus expected for both cases; any `AssignProcessToJobObject` error code;
whether a child asking for `CREATE_BREAKAWAY_FROM_JOB` fails; whether libuv's kill-on-exit
survived late tagging; the starting job state; whether a job with members and no handles can
be reopened.
**Decides.** Whether late tagging of a running harness is allowed at all (§6.3), and A10, A11.
**Never** try the late case on a real harness session to "confirm".

### T2 · are I/O and memory priority inherited?
**Class.** Quiet.
**Method.** Start a child, set its memory priority (`SetProcessInformation`,
`ProcessMemoryPriority`) and I/O priority (`NtSetInformationProcess`, `ProcessIoPriority`), have
it start a grandchild, and read both values back from the grandchild.
**Record.** Parent and child values for each priority at each level.
**Decides.** Whether both are re-applied on every new-process event (§8, A12).

### T3 · I/O priority on another process, and what "very low" costs
**Class.** Part one quiet. Part two needs go-ahead: gigabytes of disk I/O on a volume other
sessions are building on.
**Method.** Part one: set each `IO_PRIORITY_HINT` level on a child from outside and read it
back; note which levels are refused and with what status. Part two: time a fixed write-and-read
workload (a few GiB in a named temp folder, deleted afterwards) at Normal, Low and Very Low,
once alone and once beside a foreground reader.
**Record.** Accepted levels; throughput at each; the foreground reader's latency.
**Decides.** The stage 1 default for `io_priority`, and A13.

### T4 · fence layout
**(a) Are siblings adjacent?** Quiet, and settled by `t04_topology.cpp`: yes. Core *n* owns
logical processors 2*n* and 2*n*+1, one group, no efficiency classes.
**(b) First cores or last?** Open. **Class.** Needs go-ahead: a 16-thread burner.
**Method.** With the probe running at Normal priority and a 16-thread burner at Below Normal,
compare `reserve=last` and `reserve=first` at levels 1 and 2. Also read per-processor interrupt
and DPC time (`\Processor(*)\% Interrupt Time`, `\Processor(*)\% DPC Time`) while idle, which is
quiet: if interrupts land mostly on processor 0, that is an argument for keeping the bucket off
the first core.
**Record.** Probe p50, p95, p99 for each layout; the interrupt distribution.
**Decides.** `reserve` in the config.

### T5 · the knob hotkey
**Class.** Needs go-ahead, operator at the keyboard: it takes key combinations system-wide while
it runs. **Blocked** until the owner names the device (F9).
**Method.** `RegisterHotKey` with `MOD_CONTROL | MOD_ALT` on `VK_VOLUME_UP`, `VK_VOLUME_DOWN`,
`VK_VOLUME_MUTE`. Report whether registration succeeds, whether `WM_HOTKEY` arrives when the knob
turns with the modifiers held, and whether the system volume still changes. Then the same for
F22 to F24. Exits after 30 seconds.
**Decides.** The binding, or the fall back to remapped keys or a low-level hook (§14, A22).

### T6 · is a bucketed harness still usable?
**Class.** Needs go-ahead: saturates the fenced cores, and the operator drives it.
**Method.** A harness session started for the test inside the Appendix C heavy shell, with its
children saturating the fenced cores. Judge typing and scrolling in its UI, with the probe
running for a number.
**Decides.** Whether a tree's root should be kept lighter than its children.

### T7 · what each level buys
**Class.** Needs go-ahead: saturates the CPU, and every other session slows for the duration.
**Method.** Probe at idle for the baseline. Then a 16-thread burner at Below Normal with the
fence at levels 0 to 4, each for a fixed time, and the same burner at Normal priority with no
fence as the "today" case.
**Record.** p50, p95, p99 and max per configuration, against baseline.
**Decides.** The default level, and whether level 0 alone is enough. This is Appendix C with
numbers.
**Run as** `tests/t7-levels.ps1` (2026-11-27). The first run showed the timer and UI probes
cannot tell "today" from the bucket (F30), so the probe gained `--work`, a timed piece of
computation; a burst shorter than a scheduling quantum turned out to be protected too, so
`-WorkIters` sets its size. A run counts only if "today" fails the criterion the bucket passes.

### T8 · do the focus and audio rules protect the right things?
**Class.** Quiet: a read-only logger. It is only informative with the operator at the keyboard.
**Method.** Once a second it prints the foreground window's owner, the app family computed from
it (same image path and connected by ancestry), and every PID with an active audio session. The
operator alt-tabs through the browser, a call, a video on a second monitor, a UWP app, a
terminal running a build, and the Claude desktop app with a session working.
**Record.** For each scenario, the protected set, and anything missing or extra.
**Decides.** A2, A5, and the family rule. The Claude case must show the desktop UI in the
family and the CLI `claude.exe` outside it (F5).

### T9 · suspend and resume
**Class.** Needs go-ahead. It touches only processes it starts, but suspension is the riskiest
mechanism in the design.
**Method.** On a small build or test run that the spike starts: suspend the tree for 5 s, 30 s
and 5 min, resume, and check that it finishes with the same output. Repeat with a process
holding an open connection to a local server the spike also starts.
Also the count: suspend the same process twice, resume once, and see whether it runs (F15).
**Record.** Completed or not; errors and timeouts; anything left frozen; how many resumes two
suspends needed.
**Decides.** Whether ladder level 3 (§9) is safe to enable by default, A16, A17, and the
suspend ledger (P5).

### T10 · how fast is a new process seen?
**Class.** Snapshot half quiet (a few hundred trivial processes over some seconds). ETW half
needs go-ahead: a real-time kernel trace session is system-wide, and a leaked one outlives the
spike.
**Method.** Start processes with known start times, some living 50 ms and some 5 s. Measure when
a snapshot diff first shows each at tick intervals of 500, 250 and 100 ms, and how many of the
short ones it never sees. Record the cost of one snapshot. Then, with go-ahead, compare with a
real-time ETW session on `Microsoft-Windows-Kernel-Process`, stopped on every exit path.
**Record.** Detection latency distribution and miss rate per method; snapshot cost per tick.
**Decides.** Whether rule tagging can rely on the snapshot alone (§5.3, A4, A9).
**Read first.** `docs/ETW.md` in everywho (https://github.com/bochen2029-pixel/everywho).

### T11 · VRAM of a paused process
**Class.** Needs go-ahead: it pressures the card the resident model lives on. Stage 3.
**Method.** A GPU job the spike starts, suspended, while a second job asks for more VRAM than is
free; read both from `vramtop -j`.
**Decides.** Whether pausing a GPU tree frees anything (§10 last resort).
