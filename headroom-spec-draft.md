# Headroom (working name)

A foreground-first resource governor for Windows 11

**Status: DRAFT v0.3, 2026-12-02. Design, with the measurements from the target machine folded in. Stage 1 is built to it as headroom 0.1.0 and its acceptance list (§15) is met; stages 2 and 3 are design. What v0.3 adds is listed at the end. What changed since v0.1 is listed at the end, under "Changes in v0.2".**

---

## 0. How to read this draft

This document came out of a design conversation, before any code existed. It is the starting brief for an implementation session in a coding harness, so the reasoning does not have to be re-explained. The implementer is expected to cross-check it against the real machine and push back where it is wrong.

Every factual claim about Windows carries one of three tags:

| Tag | Meaning |
|---|---|
| **[V]** | Verified against vendor documentation or a primary source during the design conversation. Sources are in §17. |
| **[A]** | Assumed from general Windows knowledge. Believed true, not re-checked. |
| **[T]** | Can only be settled by an experiment on the target machine. |
| **[M]** | Measured on the target machine (added in v0.2). The evidence is in `docs/`: the claims ledger `docs/CLAIMS.md`, the lab notebook and the raw run outputs (the last two are kept private). Finding numbers (F1, F2, ...) and decision numbers (D1, D2, ...) refer to `docs/CLAIMS.md` and `docs/DECISIONS.md`. |

Rules for the implementer:

1. Treat every [A] and [T] as a task. Stage 0 (§15) exists to burn these down.
2. Where reality disagrees with this document, reality wins. Record the finding in a decisions log and update the spec.
3. Every number called a "default" is a starting guess, to be tuned with the measurements in §12.
4. "Headroom" is a placeholder name. Rename freely.
5. Scope is Windows 11 only.

---

## 1. Summary

Headroom keeps a Windows 11 desktop responsive while heavy background work runs. It identifies heavy work (not "everyday" work), places it in a **bucket** that runs at lower priority on fewer cores, and holds ceilings on what the bucket may take of each resource. The user's side of the machine is never limited.

Decisions already made:

- **User-mode only.** No kernel driver. Every primitive needed is exposed by documented or long-stable Windows APIs.
- **Classification is structural and behavioral** (focus, audio, process lineage, sustained CPU), not semantic. No ML model, nothing that needs a network.
- **Limits are one-sided.** They are ceilings on the bucket, never reservations withheld from everyone.
- **One governor owns policy; sensors are modular.** vramtop stays a separate read-only tool and supplies the VRAM sensor.
- **A keyboard knob** (three hotkeys) sets how many physical cores are kept away from the bucket.
- **Staged delivery.** CPU first, together with disk and memory priority. Then RAM and disk space. Then VRAM and agent-facing admission control.

---

## 2. Problem

**Target machine.** Windows 11 Pro 24H2 desktop, Intel i9-9900K (8 cores, 16 logical processors, one processor group, SMT siblings numbered adjacently), 63.7 GiB of RAM, an NVIDIA RTX 4070 Ti SUPER with 16 GiB, used for everything: gaming, coding, browsing. Three volumes, each nearly full; a pagefile sized by hand on C:; UAC turned off, so everything the user starts runs elevated. [M] Full facts: the machine notes.

**Symptom.** When background work saturates the CPU, the whole desktop turns sluggish: browsing, Explorer, video playback. The load comes from compiles, video renders, model fine-tunes and, increasingly, many coding-harness sessions that each fan out sub-agents, which in turn launch compilers, test runners and scripts.

**Why it happens.**

- Windows schedules by priority, not by share. Threads at the same priority take turns round-robin, and a higher-priority thread preempts a lower one immediately, mid time-slice. [V]
- Processes default to the Normal priority class [V], so a 16-thread build and the browser are peers.
- Windows does boost the foreground window's process and threads that receive input [V]. That helps but does not survive a saturated machine, and it only knows about the focused window.
- Nothing coordinates across workloads. Each agent session sees only itself.
- Faster hardware gets filled the same way. The problem is structural, so buying hardware defers it.

**Evidence that demotion works.** In Microsoft's own test, a synthetic load of one Normal-priority thread per core made foreground actions slow. Applying Task Manager's Efficiency mode (low priority plus EcoQoS) to the load improved responsiveness by 14–76% across the scenarios tested. [V]

---

## 3. Goals and non-goals

**Primary goal.** The desktop never feels sluggish because of background work.

**Operational definition.** While the bucket is busy, interactive latency measured by the probe (§12) stays within a set tolerance of its idle baseline.

**Secondary goals.**

- Waste as little capacity as possible. Background work gets everything the user is not using, subject to margins.
- No list of "everyday apps" to maintain.
- Tactile control and clear feedback: one knob, one flyout, one answer to "what is the bottleneck right now".
- Fail safe. If the tool dies, nothing stays frozen or broken.

**Non-goals.**

- Kernel drivers, ML classification, Linux or macOS.
- Governing inside VMs or WSL. Cap those through their own configuration; Headroom only observes them.
- Being a security boundary. It constrains cooperative software running as the same user.
- Making a heavy foreground app itself faster. No scheduler can.
- Network shaping (possible later).
- Replacing vramtop.

---

## 4. The model

**4.1 Define the hog, not everyday use.** Everything is everyday by default. Only heavy work gets classified, and heavy work announces itself through where it came from or how it behaves.

**4.2 Three classes.**

| Class | Meaning |
|---|---|
| PROTECTED | Never throttled. The system, plus whatever the user is touching or hearing. |
| NEUTRAL | The default. Left alone. |
| HEAVY | In the bucket. |

**4.3 One-sided limits.** "Keep 25% for me" means the bucket may not exceed 75%. Everything outside the bucket can use the whole machine. Nothing is physically set aside.

**4.4 Flow versus stock.** CPU and disk throughput are flows: take them away and a job runs slower, nothing breaks, and the change reverses instantly. Memory, VRAM and disk space are stock: once held, they have to be pried loose. A margin is a shock absorber, sized by how fast the resource can be taken back.

| Resource | Kind | Take-back speed | Margin | Main lever |
|---|---|---|---|---|
| CPU | flow | instant (preemption) | none needed; the fence handles side effects | priority + affinity fence |
| Disk I/O | flow | near-instant | none | I/O priority |
| RAM | stock | seconds (trim, page out), sometimes never | yes | floating ceiling + ladder |
| VRAM | stock | cannot be taken back from outside | yes | admission gate |
| Disk space | stock | only by deleting | yes, as alarm thresholds | alarms, pause, fenced workspace |

**4.5 The margin floats and refills.** For stock resources, the bucket's ceiling is `total − protected-side usage − margin`, recomputed continuously. When the user dips into the margin, the governor restores it by taking from the bucket. It runs dry only when there is no bucket left to squeeze. At that point the machine is full of things the user chose, and a warning is all any tool can offer. A reserve only works when someone lower-ranked can be made to give it back.

**4.6 Escalate gently.** Slow down, then queue, then pause, then kill. Kill is off by default.

**4.7 Reconcile, don't script.** Each tick computes the desired state of every tracked process and job, then applies the difference. This is idempotent and survives missed events and restarts.

---

## 5. Classification

Evaluated in precedence order every tick. First match wins.

### 5.0 Never-touch list (static)

First, structurally: any process whose token user is not the logged-on user, or that runs in another session, is never touched. On the target machine that excluded 140 of 377 processes, all of session 0 included, without naming one of them. [M] (D16)

Then by name, for what runs in the user's own session: shell plumbing, terminals, the governor itself, vramtop, VM worker processes, anything on the user's pin list. Anything that cannot be opened (protected processes) is skipped silently. Starting set in Appendix A. [A]

One exception: a console host (`conhost.exe`, `OpenConsole.exe`) that is a member of a tree job serves a bucket process's own console, and belongs to that tree. A tree job holds one for each console child started with its own console. [M] (F20, D27)

### 5.1 Protected by activity (dynamic)

- **Foreground.** The process that owns the foreground window, plus its app family.
- **Audio.** Any process with an active audio session, render or capture, plus its app family. This protects calls, music, and video playing on a second monitor while focus is elsewhere.
- **Grace periods.** Protection lingers after focus loss (default 3 s) and after audio stops (default 5 s), so alt-tabbing does not flap.

**App family** means the processes that share the anchor's executable image path and are connected to it by ancestry. This covers multi-process apps such as browsers. Processes with a different image that the app launched are not in the family. Consequence: a build started from the focused terminal is still heavy, while the terminal host itself is protected.

Known gotchas:

- For UWP apps the foreground window belongs to `ApplicationFrameHost.exe`. The real app owns a child window; find it by enumerating child windows for a different process ID. [A]
- `GetForegroundWindow` can return NULL while activation is changing. Keep the previous answer. [V]
- A locked session has no foreground window at all: `GetForegroundWindow` returns NULL for as long as it stays locked, while `SHQueryUserNotificationState` reports `QUNS_NOT_PRESENT` and the input desktop cannot be opened. [M] The previous rule is for an instant, not for a lock: a NULL that lasts two ticks with either of those signs means locked, which is away (§7), and protects nothing by focus. (F24, D26)
- Two programs can share an image name. On the target machine the Claude desktop app's UI and the Claude Code CLI are both `claude.exe`, at different paths. The family rule keys on the full image path, which keeps them apart. [M] (F5)
- One active audio session protects its whole family: one Edge tab playing audio protected 42 Edge processes. [M] That is the rule as designed, and also the widest exemption it grants.
- The audio session enumerator can miss sessions created after it was built. Register for session notifications and keep your own list. Skip the system-sounds session. [V]

### 5.2 Heavy by launch (explicit)

`headroom run -- <command>` starts the command inside the bucket from its first instruction. This is the preferred path for long builds, renders and training runs started from a shell, because it is exact and needs no detection. On the target machine coding-harness sessions do not start from a shell: every live Claude Code session was started by the Claude desktop app, so there is no launch command to alias, and sessions enter by rule (§5.3). [M] (D40)

### 5.3 Heavy by rule (configured)

Config rules match on image name, path, command line or ancestor. A matching process is tagged as soon as it is seen. Rules should target long-lived drivers (build systems, encoders, test runners). Short-lived workers are covered by inheritance from the driver.

A rule matches a full image path or a path pattern whenever a name could be shared; a bare image name is for tools no other program shares. On the target machine `claude.exe` names both the Claude desktop app's UI and the Claude Code CLI, so harness rules use a pattern such as `*\claude-code\*\claude.exe`. [M] (F5, D18)

A rule that matches a Node (or other libuv) harness root that is already running demotes it and its existing descendants per process (§6.5) and never puts it in a job: late-tagging such a root after its first spawn ties the whole tree job to its lifetime. [M] (§6.3, D24)

For a coding-harness session the rule marks the session process and buckets what it launches: its tool shells, the builds and tests under them, and its MCP servers (question 16 may pin those). The session process itself keeps its priority: it runs the agent loop and mostly waits on the network. Each new tool shell is demoted when the snapshot first sees it, within about a second (T10), and what that shell starts inherits the demotion at birth (T2). (D40)

**Resident services** (a local model server, indexers, listeners) are not pinned by default: when one turns into heavy background load, the behavior rule demotes it like any other tree, which only slows it. A process that holds a listening socket is never paused (§9), because the processes waiting on it would time out (T9). Pinning one is the owner's call, per process. (D41)

### 5.4 Heavy by behavior (catch-all)

Any process tree that is not protected and sustains heavy CPU while the system is busy gets demoted until it calms down. Defaults: enter at ≥ 2.0 core-equivalents averaged over 3 s with total CPU ≥ 70%; exit below 0.5 core-equivalents for 15 s, or immediately on gaining focus or audio. Process Lasso's ProBalance uses the same two signals, a CPU threshold and not being in the foreground. [V]

Behavior demotion is temporary and fully reversible (§6.5).

The tree is rooted at the deepest process whose subtree sustains the entry threshold and which may itself be demoted (not never-touch, not protected): the build driver, not the shell, the harness or the desktop app above it. Parallel drivers become separate trees. Demoting upward would reach processes doing no work, such as a harness's UI; demoting each worker would miss the short-lived ones. (D28)

### 5.5 Manual overrides

From the tray or CLI: "treat as heavy", "never touch", with an option to remember. This is how the rule list grows, one decision at a time, with no model involved.

As built (0.1.0): `headroom tag <pid|image|path> heavy|protect|neutral [--remember]`. A PID tags that process and everything descended from it; a name or a path pattern tags every match. `heavy` makes a tree of it, like a rule made at run time; `protect` makes it never-touch; `neutral` takes the tag off. `--remember` writes a rule (for a PID, by its program's path) to `remembered.toml` beside the config, a file headroom owns and reads after the user's (D44). A never-touch process is never the root of a tree, so a rule or tag that names one cannot sweep up what it started. The tray's menu offers the same two choices for the busiest processes outside the bucket and for the trees in it (D47). Tags take effect while the daemon acts on processes it did not start (D42). [M] (`tests/control.ps1`)

### 5.6 Signals and their sources

| Signal | Source | Tag |
|---|---|---|
| Per-process CPU, memory, I/O, parent, start time | one system-wide process snapshot (`NtQuerySystemInformation`, `SystemProcessInformation`), once a second rather than every tick (D25) | [M] its fields agree with the documented per-process calls; it costs about 18 ms of CPU with about 500 processes (F21) |
| Tree CPU and I/O totals, including exited children | job accounting (`JobObjectBasicAndIoAccountingInformation`) | [V] |
| Process start and exit inside a tree | job completion port (`JOB_OBJECT_MSG_NEW_PROCESS`, `JOB_OBJECT_MSG_EXIT_PROCESS`) | [V] [M] it reports processes in nested jobs and console hosts too |
| Process starts outside trees | snapshot diff; optionally ETW `Microsoft-Windows-Kernel-Process`, whose real-time delivery can lag by seconds | [M] for the snapshot: at a 500 ms loop a process living 2 s is seen at a median of 212 to 285 ms, one living 50 ms about half the time. With a fleet of sixteen stand-in sessions whose compilers started within milliseconds of their shells, the one-second snapshot left 2 to 5% of compiler samples un-demoted and foreground work no worse, so stage 1 runs no ETW session (F34, D43); ETW still [A] |
| Foreground window owner | `GetForegroundWindow`, `GetWindowThreadProcessId`, `SetWinEventHook(EVENT_SYSTEM_FOREGROUND)` | [A] [M] NULL for the whole of a locked session |
| Fullscreen, presentation, locked | `SHQueryUserNotificationState` | [V] |
| Active audio sessions and their PIDs | `IAudioSessionManager2` enumerator, `IAudioSessionControl2::GetProcessId`, state Active | [V] |
| User idle time | `GetLastInputInfo` (session-specific) | [V] |
| RAM and commit | `GlobalMemoryStatusEx`, `GetPerformanceInfo`, `CreateMemoryResourceNotification` | [A] |
| VRAM | vramtop's collector | [V] per its README |
| Disk free space | `GetDiskFreeSpaceEx` | [A] |
| Core topology | `GetLogicalProcessorInformationEx` | [M] |

Parent process IDs can be stale or reused. Validate ancestry by comparing start times. [M] At any moment 32 to 41 of about 500 processes named a parent that had exited, and one run caught a reused PID. Two kernel processes, Secure System and Registry, always fail the check against System (PID 4); they are never touched anyway.

---

## 6. The bucket

### 6.1 The unit is a tree

A **tree** is a root process and its descendants, managed as one unit: one accounting record, one set of limits, pausable and killable together. Launched and rule-tagged trees each get their own job object. Behavior-demoted processes do not (§6.5).

### 6.2 Why job objects

- Children join automatically. [V]
- CPU and I/O accounting includes children that have already exited. [V] This matters for builds made of hundreds of short-lived compilers, none of which lives long enough to show up in a sampler.
- A job can impose one priority class and one affinity mask on every member, and members cannot raise their own priority back. [V]
- A completion port delivers new-process, exit and memory-limit events without polling. [V]

### 6.3 Job-object rules that shape the design

- **Association is permanent.** A process cannot leave a job. [V] So jobs are only for work that is heavy for life, and "off" means lifting a job's limits, not removing members.
- **Never set `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`.** With it, closing the last handle terminates every member. [V] The governor exiting must kill nothing.
- **Nesting constrains late tagging.** A process already in a job can only be added to a job that is empty or already in its hierarchy. [V] So a late-tagged root gets a fresh empty job, which nests under whatever job it is already in. Do not design around one shared bucket job.
- **Node-based harnesses.** libuv puts every non-detached child into its own kill-on-close job with silent breakaway. [V] Launched through the wrapper, a Node tree nests cleanly: libuv's job becomes a child of the tree job, and children, grandchildren and detached children all stay in the tree job. Killing the root ends its non-detached descendants and leaves the detached ones running. [M]
- **Late-tagging a running Node root is worse than first feared.** v0.1 expected libuv to lose its kill-children-on-exit. Measured instead: if the root has already spawned, the tree job ends up tied to the root's lifetime, and when the root dies every process in the tree job dies with it, children spawned detached included. Children spawned before the tag stay outside the tree. A root tagged after starting but before its first spawn behaves like the wrapper case. [M] The mechanism (node's own kill-on-close job becoming an ancestor of the tree job) fits every case but was not checked in libuv's source. So a running Node or other libuv root is never late-tagged into a job (§5.3, D24). (F22)
- **Harness shells already sit in jobs.** On the target machine, a process started from the harness's PowerShell tool sat in a job that allowed explicit breakaway only, with 8 processes in it; one started from its Bash tool sat in a job with no limits and 196 processes. [M] Every tree job created from a harness shell nests under one of these. (F23)
- **A job outlives the handles to it, and its name does not.** Once the last handle to a job without kill-on-close closes, its members keep running with its limits in force, `OpenJobObject` can no longer find it by name, and setting a member's priority class directly returns TRUE and changes nothing. [M] Only a handle held elsewhere can lift the limits after a crash, so the guard holds one for every tree job (§13.4, D19). (F14)
- **Never auto-job arbitrary apps.** Browsers, games and launchers use jobs themselves. Only job what was launched through the wrapper or matched an explicit rule.
- **Getting a process into a job at birth.** Create it suspended, assign it, resume it. Windows 10 and later also offer a process-creation attribute (`PROC_THREAD_ATTRIBUTE_JOB_LIST`) that places the new process directly in a job, which closes the race. [M] Both work; with the attribute the process is in the job while still suspended, before its first instruction.
- **Breakaway.** A process in a tree job that asks for `CREATE_BREAKAWAY_FROM_JOB` gets error 5 (access denied). [M]

### 6.4 What a job-based tree carries

| Setting | Mechanism | Tag |
|---|---|---|
| Priority class | per process: `SetPriorityClass` on the root and the existing members; later children inherit it. On each new-process event a member above the tree's class is lowered to it; nothing is ever raised. Not the job limit (below). | [M] inherited (T2) |
| CPU fence | `JOB_OBJECT_LIMIT_AFFINITY` | [V] |
| Disk and memory priority | per process on the root and the existing members; later children inherit them | [M] inherited (T2); I/O priority is accepted from outside at very low, low and normal (T3) |
| Memory watermark | job notification limit on committed memory | [V] |
| Optional hard caps | job CPU rate, job memory limit; off by default | [V] |

Turning the knob is one settings call per tree: the fence is the job's.

**Why not `JOB_OBJECT_LIMIT_PRIORITY_CLASS`.** v0.1 used it. Measured: it sets one class for every member, so it raises a member that was lower (a process started at Idle and put in a Below Normal job ran at Below Normal), and while it is in force `SetPriorityClass` on a member returns TRUE and does nothing. [M] Tools on the target machine already start some work at Idle (F18), and raising anyone's priority is ruled out (§7). The trade-off accepted: a member can set its own class back up; the new-process event catches new members, and `status` shows the rest. (F19, D23) The affinity limit is documented the same way, one mask for every member, so a member that pinned itself to fewer cores is widened to the fence. [A] Build tools rarely pin themselves; the fence's one-call knob is worth it.

### 6.5 Per-process fallback (behavior-demoted, and whenever job assignment fails)

`SetPriorityClass` and `SetProcessAffinityMask` on the long-lived process, with its memory and I/O priority. All four are inherited by children it creates afterwards [V] [M], so demoting a spawner covers its future workers. Existing children are set individually. Original values are recorded and restored on release, walking the whole tree.

Built in stage 1b (`src/act.cpp`) and measured on stand-ins [M] (D42): each setting is only lowered, the affinity only narrowed to the fence; a child born after its parent's demotion is recorded with the *parent's* original, not the demotion it inherited, so releasing it gives it what it would have had; the journal lists each demotion before it is made, and the guard puts every demoted process back when the daemon dies, found again by PID and creation time (226 ms on the stand-in). A tree released while its processes still run gets back exactly what still holds headroom's values (§6.5's compare). Acting on processes headroom did not start is off unless the daemon is given `--act`, and tests scope it to their own stand-ins with `--act-only-under`.

Restore compares first: a value is put back only if it is still the one headroom set. Other tools on the target machine lower the same kind of processes on their own schedule (F18); restoring blindly would undo their choice. A value someone else changed is left alone and logged. (D22)

### 6.6 Focus exemption

While a tree owns the foreground window or an active audio session, lift that tree's limits. Re-apply after the grace period. This works per tree because each tree has its own job.

### 6.7 Off, pause, exit

Lift limits on every tree job, restore every per-process original, resume everything suspended. The governor exiting cleanly does the same.

As built (D46): `headroom toggle`, `pause` and `resume` with no argument turn the governor itself, as do the toggle hotkey and the tray. Off does the three things above and keeps the trees, so on again the limits return at the next tick, and a tree started while it is off is held in a job with no limits. The on/off state and the knob's level persist across restarts in the journal. With a PID, `pause` suspends the tree `headroom run` started that holds that process and `resume PID | --all` lets it go on: each process at most once, listed in the journal before it is suspended, resumed once by the daemon, by the guard if the daemon dies, or by the next daemon (D20). Refused: a tree with a process that holds a listening TCP socket (D41), a tree that owns the foreground or an audio session, and the caller's own tree. A paused tree the user turns to is resumed: a suspension is a limit too (§6.6). A process inside the bucket may read the status but may not turn the knob, the governor or a tag, unless the user's config says `bucket_may_control = true` (D45). [M] With the daemon killed while a tree was paused, nothing was frozen 8 ms later (`tests/control.ps1`).

---

## 7. CPU (stage 1)

**Priority.** Bucket trees run at Below Normal (base priority 6 against Normal's 8). [V] Any Normal thread that becomes ready preempts them. Idle class is available per rule for "extra polite".

**Fence.** An affinity mask that keeps the bucket off the reserved physical cores, both logical siblings of each. Priority fixes queueing. The fence eases what priority cannot touch: shared hyperthreads, cache and thermal headroom. Measured, this is not a detail: against a bucket that streams memory, Below Normal alone left a 55 ms piece of foreground work 2.2 to 2.5 times slower than at idle at the median, with wakeups fully protected, and keeping the bucket off the first two cores brought it to 1.1 times idle at the median and 1.2 times at p95, while the same load at Normal with no fence was 3.6 times at p95. Against an arithmetic bucket, priority alone was enough. [M] (F30, F31) Against fleets of stand-in harness sessions running real MSVC compiles, unmanaged load cost foreground work 1.8 to 2.3 times at the median and made a 10 ms timer wake 18 to 35 ms late; with the fleet demoted per process, foreground work ran at 1.28 times idle with wakeups at baseline, and with the fence at level 2 at 1.2 times, while the fleet kept 96 to 102% of its throughput. [M] (F33) Compilers sit between the two burners: priority does most of it, and the fence is the margin for the memory-heavy case.

**Level.** The knob value L is the number of reserved physical cores, 0 to 4 on this CPU. Each step is 12.5%. The reserved cores are the **first** ones (D38): a waking thread on the target machine starts on the low-numbered processors, and with the bucket there it runs beside a streaming sibling until the scheduler moves it; keeping the last cores instead gave 79 ms at the median for the same work, against 56 ms. [M]

| Level | Reserved | Bucket mask (siblings adjacent, the first cores reserved) |
|---|---|---|
| 0 | none ("polite mode": priority only, nothing held back) | `0xFFFF` |
| 1 | 1 core, 12.5% | `0xFFFC` |
| 2 (default) | 2 cores, 25% | `0xFFF0` |
| 3 | 3 cores, 37.5% | `0xFFC0` |
| 4 | 4 cores, 50% | `0xFF00` |

Build the mask from real topology, never from this table. On the target machine the table holds: core *n* owns logical processors 2*n* and 2*n*+1, in one processor group. [M]

**Away mode.** When the user has been idle for 180 s, nothing is playing audio and no fullscreen or presentation state is active, the fence drops to level 0 so background work gets every core. A locked session counts as away immediately. [V] How a lock shows on the target machine is in §5.1. [M] (D26) Priority demotion stays in force. The fence returns on the next input.

**Deliberately not used by default.**

- **Job CPU rate hard cap.** Once a capped job spends its allowance it sits out the rest of the scheduling interval, even if cores are idle. [V] The fence already bounds the bucket without that stutter.
- **EcoQoS / Efficiency mode.** It slows background work even when nobody is waiting. Process Lasso offers it as an opt-in for the same reason. [V]
- **Raising anyone's priority.** Demote the hogs instead. Vendor guidance agrees. [V]

**Alternative to hold in reserve.** CPU Sets are a documented soft form of affinity that cooperates with power management; a hard affinity mask wins if both are set. [V]

---

## 8. Disk I/O and memory priority (stage 1)

Lowering CPU priority alone is not enough. Microsoft's guidance for background work is explicit that a process at idle CPU priority can still hurt responsiveness through disk and memory. [V]

- **Apply all three together.** Use the triple Windows Task Scheduler gives its own default background tasks: Below Normal CPU, low I/O priority, low memory priority. [V]
- **Memory priority** is settable on another process through `SetProcessInformation(ProcessMemoryPriority)`. Lower-priority pages are trimmed first. [V]
- **I/O priority** on another process goes through the native `NtSetInformationProcess(ProcessIoPriority)` with an `IO_PRIORITY_HINT` value. This is not in the Win32 docs but is long-stable and widely used. [M] Very low, low and normal are accepted from outside with `PROCESS_SET_INFORMATION`; high needs `SeIncreaseBasePriorityPrivilege` enabled; critical is refused; `PROCESS_SET_LIMITED_INFORMATION` is not enough; reading it back needs only `PROCESS_QUERY_LIMITED_INFORMATION`. A new process starts at normal.
- **Background-mode flags** (`PROCESS_MODE_BACKGROUND_BEGIN`) only work on the calling process, so they are no use here. [V]
- **What I/O priority cannot do.** On the target machine's D: (a nearly full DRAM-less SATA SSD), a background writer doing unbuffered write-through writes made a foreground reader's random 4 KB reads wait 200 to 340 ms at p95, against 0.33 ms alone, and it made no measurable difference whether the writer ran at normal, low or very low I/O priority: the spread between two runs at one priority was larger than the spread between priorities. The drive holds each write for 100 to 200 ms and a read that reaches it waits; Windows can only reorder what is still in its own queue. [M] (T3, F32) So I/O priority stays in the triple, where it costs nothing, but it is not the protection: against a disk-heavy tree on a slow device, what protects the foreground is keeping that device's writes away from it (another volume) or pausing the writer (§9). Buffered writes and the NVMe system volume are untested.
- **No rate caps exist.** Job-level I/O rate control has been unsupported since Windows 10 1607. [V] Priority is the lever.
- **Inheritance by children.** Both are inherited by children created after the change, as the priority class and affinity are. [M] (T2) Children that already exist when a tree is demoted are set individually.
- **Antivirus scanning** of build output runs in a protected process and cannot be bucketed. [A] On the target machine even an elevated shell cannot read `MsMpEng`'s owner. [M] The structural fix is a Dev Drive, where Defender scans asynchronously. [V]

---

## 9. RAM (stage 2)

**Why it differs.** A CPU ceiling slows the bucket. A hard memory ceiling makes allocations fail, which usually means a crash. [V] So the design is a watermark that drives a ladder, with hard caps as an opt-in.

**Sensors.** Available physical memory, commit used against commit limit, committed memory per tree, the system low-memory notification.

**Parameters.** `ram_margin` (default: the larger of 4 GiB and 12.5% of RAM). `commit_headroom` (default 10% of the commit limit).

**The ladder.** Each level has hysteresis on the way back down.

| Level | Enter when | Action |
|---|---|---|
| 0 OK | available ≥ margin | none |
| 1 Gate | available < margin | stop admitting new heavy work; `headroom run` waits |
| 2 Squeeze | available < 0.75 × margin | drop bucket memory priority to very low; trim working sets of idle or paused bucket processes, at most every 10 s |
| 3 Pause | available < 0.5 × margin for 3 s, or commit nearly exhausted | suspend the newest bucket tree, then trim it; resume the oldest paused tree once available ≥ 1.25 × margin for 10 s |
| 4 Kill | commit critical with everything already paused | terminate the largest bucket tree. **Off by default.** When off, show a toast naming the top memory users. |

Notes:

- Pausing does not free memory. It stops growth and makes the tree's pages cold so trimming sticks. Trimmed pages go to the pagefile, which is the one place "more memory" can come from. On the target machine the pagefile is sized by hand at 32 to 64 GiB on C:, so the commit limit moves between about 96 and 128 GiB as it grows, and growing it to its maximum takes half the free space on C:. [M] `commit_headroom` is therefore computed against the live limit every tick. (F3)
- Suspension uses the native `NtSuspendProcess`. It is undocumented by Microsoft, can stop a thread that holds a lock, and must always be balanced with a resume. [A] (community documentation only) Suspends count: two need two resumes, and after one of two the process stays frozen. [M] (T9) So headroom suspends a process at most once, writes that to the journal before it happens, and undoes it exactly once (D20). (F15)
- What a pause breaks is the waiting of *others*. A worker paused for 5 s, 30 s and 5 min finished with byte-identical output, and a paused client lost nothing when it woke; but the clients of a paused server timed out once per pause, though the connection survived. [M] (T9) So never pause what others wait on: servers, MCP servers and language servers. Pause leaf tool processes (builds, tests), and never a harness root. A process holding a listening TCP socket counts as a server without being named (D41).
- If the protected side is the memory hog, the bucket ends up fully paused and the tool can only warn. It never trims, pauses or kills anything outside the bucket.
- A job can also carry an enforced committed-memory limit, per tree, for tools known to run away. [V]

---

## 10. VRAM (stage 3)

**What Windows already does.** The display driver model assigns each process a budget for resident video memory and shifts it toward the app the user switches to. [V] When the card is over-committed, allocations spill into system RAM and everything involved gets much slower. CUDA allocations go through the same mechanism. [V]

**What cannot be done.** No way is known to cap another process's VRAM from outside. [A]

**Sensor.** vramtop's collector (`gpu_snapshot.{h,cpp}`), vendored or consumed through its JSON and spool outputs. Never a GPU vendor library (NVML) loaded into the daemon: an earlier tool on the target machine died inside `nvml.dll` during a driver reset, three processes at once (Application event log, 2026-09-11). [M] vramtop reads OS counters, DXGI and D3DKMT instead. It reports per-process resident VRAM, per-process spill to system RAM (`sysmem`), and adapter totals, without elevation. [V] per README. Work inside WSL or a VM shows up under `vmmem*`. [V]

**Design.**

- **Admission gate.** A GPU job launched through the wrapper is admitted only if free dedicated VRAM covers its estimate plus `vram_margin` (default 1.5 GiB). The estimate comes from `--vram`, a rule, or the peak recorded the last time the same job ran. Otherwise it queues, or fails fast with `--no-wait`.
- **Over-commit alert.** Dedicated VRAM near full while a process's spill figure climbs is the telltale. Name the processes in the toast.
- **Cooperative caps.** For apps that have their own VRAM limit setting, a rule can inject the environment variable or argument at launch. [A]
- **Driver policy worth documenting for the user.** NVIDIA's "CUDA - Sysmem Fallback Policy", set to "Prefer No Sysmem Fallback", makes a CUDA job fail with out-of-memory instead of spilling. [V]
- **Last resort.** Pause or kill a bucket GPU tree, on user command or opt-in policy.

---

## 11. Disk space and agent fleets

### 11.1 Disk space (stage 2)

- **Thresholds per volume.** Warn below 15 GiB free, critical below 5 GiB, both absolute (provisional, D29). v0.1 warned below the larger of 20 GiB and 10%; on the target machine every volume was already well under 10% free, so that would warn from the first tick, for good. [M] (F1) Which volumes are watched is the owner's call; the default is the system volume and any volume that holds a bucket tree's working folder or `TEMP`. As built (D58), the daemon watches the system volume and the volume `TEMP` is on; a tree's working folder elsewhere is not watched yet.
- **On critical.** Pause bucket trees that are writing, and show a toast naming the top writers. Resume when free space is back above the warning line.
- **Fenced workspace.** Put agent workspaces and temp directories on a size-capped virtual disk so they can only fill their own allotment. Making it a Dev Drive (minimum 50 GB, VHD or partition) also gets asynchronous Defender scanning. [V] The wrapper can point `TEMP`/`TMP` there for bucket trees, opt-in. The target machine has no Dev Drive, and C: has little more than that 50 GB minimum free. [M] (F2)

### 11.2 Agent fleets (stages 1 to 3)

Each session believes it has the machine to itself. Three layers fix that:

1. **Contain (stage 1).** Sessions start through the wrapper, so the whole fleet shares the bucket's ceilings.
2. **Queue (stage 3).** At a ceiling, new heavy launches wait in line instead of piling on. FIFO, with a timeout.
3. **Inform (stage 3).** `headroom status --json` and a stdio MCP server expose current headroom and a suggested parallelism figure, so a session can ask before fanning out. vramtop already ships this pattern in its `--mcp` mode. [V] Add a line to the harness instruction file telling agents to check it before parallel builds or tests.

The wrapper also sets hint variables for bucket trees (usable core count, current level). Tool-specific parallelism variables are configured per rule, not hard-coded. [A]

An agent cannot see a toast. When a wrapped tree was paused or killed, the wrapper is to say so on stderr as the command returns (not built as of 0.1.10: `headroom log` and `headroom why` record it, and the wrapper says nothing yet), and the hint variables name `headroom why`, so the agent learns what happened instead of guessing. (An earlier tool on the target machine killed an agent's compile without a word; the agent retried, then blamed a full disk.) (F16, D21)

Other tools on the target machine already lower the priority of their own builds and tests (F18). Headroom coexists by only ever lowering, and by restoring only what it set itself (§6.5).

### 11.3 The emergency blow (after stage 2)

Everything above is the governor keeping the machine usable by itself. This is the owner's own last resort for when it is not: one red control that ends everything in the session at once, WSL included, and leaves the desktop standing as after a fresh logon. Unsaved work is lost; a reboot would lose it too, and take longer. (D52)

- **What goes** is decided structurally, as in §5.0: processes of this user, in this session, that can be opened. Headroom itself and the desktop (the shell, the input stack, the hosts of per-user services, console hosts) always survive. `headroom blow --list` shows the plan and ends nothing. [M] On the target machine, with the exemption list as it starts out: 167 of the session's 311 processes, holding 13.2 GiB.
- **The exemption list** (`[blow] keep`) is the owner's: programs by image name or by path pattern, the Claude desktop app and its sessions to begin with, and it may be emptied. It names programs, not trees: what a kept program started is ended unless it is listed too.
- **WSL** is a step of its own, because its machine runs in another session. `vmmemWSL` refuses termination even to an elevated process; the WSL service does not; `wsl --shutdown` is the supported way. [M] (F37) Whether that can hang, and what to do then, is a [T].
- **How it fires.** Every target is suspended, so the pressure stops at once and nothing starts a replacement; then ended; then the table is read again until none is left. Launched trees are to end whole, through their jobs (not built as of 0.1.10: their processes are ended one by one, like any other). One confirmation and no more, drawn by headroom's own UI rather than a system dialog, so that it appears on a struggling machine: the button EMERGENCY BLOW turns into BLOW NOW and Cancel in the same place, and BLOW NOW fires only when a real hand on a pointing device presses it, holds it for a second and lets go on it (D61). The hotkey, which the owner binds, and `headroom blow --fire --yes` only open that question; a click, a double-click, and posted, sent or injected input never fire it. (The first designs confirmed by a second press of the hotkey, then by a click; six reviews found ways for scripts and stray clicks to slip through, and a second's hold closed them, D61.) With the journal unwritable the suspend step is skipped and the rest still happens. [M] Fired inside a scope on a stand-in tree of 215 processes that kept starting children, it ended all of them in 131 ms and one pass, and touched nothing else (F39). A process Windows marks critical is never ended, nor one whose program cannot be read (D54).
- **Who may fire it.** The owner's hand on the tray panel: a press and hold on BLOW NOW. The tray, the hotkey and the command line open the question; only the hold answers it. Never the ladder (invariant 7), never a test's daemon (one off the default pipe), never a process in the bucket or under a harness session, and not twice within 10 s (D61). [M] As built in 0.1.10, every way but the hold is refused in `tests/blow.ps1`; the hold itself cannot be scripted, and was checked by reading (the review of the hold).
- **Two smaller controls come with it**, so that it is rarely needed: end one tree, picked from a list by memory and CPU; and shut down WSL alone.
- **Afterwards** nothing is started, unless the owner lists it: `[blow] restart`, opened through the desktop shell with the user's ordinary token, never by the elevated daemon (invariant 5).
- **Nothing about it is hard-coded that the owner might want otherwise**, except the desktop itself and the second's hold: what survives, what comes back, the key, the button and the confirmation are settings (D53). The hold is not, because it is what makes the press a person's (D61).
- It is not a reboot. A leak in a driver or in a service of session 0 stays.

---

## 12. Measuring sluggishness

The goal is only testable if sluggishness is a number.

- **Scheduling probe.** A Normal-priority thread sleeps 10 ms on a high-resolution timer and records how late it wakes. Report p50, p95, p99 and max per second. The probe is its own Normal-class process (`tests/probe.exe`), never a thread of the daemon: the daemon runs at High, and no thread in a High-class process sits at priority 8. (F6, D17)
- **UI probe.** Post a message to a hidden window on the UI thread and time the round trip.
- **Spawn probe (optional).** Time the creation of a trivial process every 10 s. This exercises process creation, antivirus and disk together.
- **Work probe.** Every 100 ms, run a fixed piece of computation (about 2.7 ms on an idle core of the target machine) and time it from start to end. The two probes above measure how fast a thread *wakes*, and Windows protects wakeups with priority boosts: with a 16-thread burner at Normal priority and no fence, the scheduling probe's p95 rose only 2.4× and the UI probe's not at all, and with the burner at Below Normal both were better than at idle, because busy cores skip the deep C-state exits an idle machine pays. [M] (F30) What load takes from the user is how fast foreground work gets *done*, through time-slicing at equal priority and a busy SMT sibling, so the work probe is the one that can show what the fence buys.

Capture a baseline at idle. Call the system sluggish when p95 exceeds a multiple of baseline (start at 3×) or an absolute bound (start at 30 ms). A test of the bucket passes only if the same measure *fails* for the unprotected case ("today": the same load at Normal with no fence); a criterion that "today" also passes proves nothing.

Uses: acceptance tests now, a readout on the flyout, and later a closed loop that raises the level by one when latency stays high.

Load generators needed for testing: a CPU burner with a thread-count argument, a memory eater, a disk writer, and a script that spawns many short-lived processes.

---

## 13. Architecture

### 13.1 Process model

```
+------------------------- user's desktop session, elevated -------------------------+
|  headroom daemon                                                                    |
|    sensors -> classifier -> policy (one state machine per resource) -> actuators    |
|    UI thread: tray icon, flyout, hotkeys          IPC: named pipe, JSON lines       |
+-------------------------------------------------------------------------------------+
        ^ pipe                     ^ pipe                        ^ watches process handle
  headroom run (wrapper)     headroom CLI / mcp              headroom guard
     unelevated                 unelevated                      elevated, tiny
```

- **Not a Windows service.** Services run in an isolated session that cannot display UI or see the user's input, and `GetLastInputInfo` only answers for the session that calls it. [V] The governor needs focus, idle time, hotkeys and a flyout, so it runs as an elevated app in the user's session.
- **Start at logon without a UAC prompt** through a scheduled task set to run with highest privileges. [A] Scheduled tasks default to priority 7, which means Below Normal CPU with low I/O and memory priority. [V] Set the task's priority to 4, and have the daemon raise itself to High at startup.
- **Single instance**, enforced with a named mutex.
- **Guard.** A tiny second process watches the daemon's handle and holds its own handle to every tree job. If the daemon dies unexpectedly it resumes everything listed in the journal, lifts every tree job's limits through the handles it holds, and puts back the original per-process settings the journal records, comparing first (§6.5). A job whose last handle has closed can no longer be reached at all [M], which is why the guard holds one. (F14, D19) The daemon watches the guard and replaces one that dies, handing the new one every tree job; a killed guard was replaced in 365 to 493 ms, and the replacement restored everything when the daemon was killed next. [M] (D37) Who restarts a dead daemon is open: its guard undoes its work, and Task Scheduler's restart-on-failure is not relied on (an earlier tool's crashed guards were reportedly never restarted by it).
- **UAC.** It is off on the target machine, so the daemon, guard, wrapper and CLI all run elevated there. [M] The split above is kept for machines with UAC on, and the daemon validates its callers either way (provisional, D30).

### 13.2 The wrapper, step by step

1. Connect to the daemon's pipe. If it is not there, run the command anyway, demoted on its own (Below Normal CPU, low I/O and low memory priority, set while it is suspended and lowered only, never raised), and print one line to stderr. Never block the user's work because the governor is down. (D32; measured working, `run-smoke.txt`.) The wrapper's own failures exit 127 (command not found) or 126 (could not start) (D31).
2. Ask for admission (stage 3). Wait if gated, unless `--no-wait`.
3. Create the child suspended, at the caller's own integrity level and never higher, inheriting the console and standard handles, with hint variables added to its environment. On the target machine the caller is already elevated (UAC is off). [M] The command line after `--` is passed to `CreateProcessW` exactly as received, never rebuilt from parsed arguments: the callers are Git Bash and PowerShell, each with its own quoting.
4. Send the child's PID to the daemon. The daemon checks that the caller is the child's parent, creates the tree's job, applies limits, assigns the process, and replies. (Creating suspended and assigning works; so does creating the child directly in the job with `PROC_THREAD_ATTRIBUTE_JOB_LIST`, given a handle to the job. [M]) The parent check alone is not enough: the daemon also requires every thread of the child to be still suspended, the child to be seconds old, and the child not to be headroom itself. A first version without those adopted the daemon itself when the daemon's own parent asked. [M] (D34) The child's age is read with the precise clock: the coarse one can read earlier than a fresh creation time, and an unsigned age wrapped and refused 7 to 10 handshakes in 40. [M] (F27) Every refusal is logged with its reason, so a command that ran on its own can say why.
5. Resume the child, wait for it, return its exit code. Ctrl+C goes to the child. If the tree was paused or killed while it ran, say so on stderr before returning (D21; not built as of 0.1.10).

### 13.3 The tick (default 500 ms)

```
drain job, foreground and audio events
snapshot processes (once a second, not every tick: D25)
update trees and accounting
protected  = never_touch ∪ foreground_family ∪ audio_families   (with grace periods)
classify anything new or changed                               (§5 precedence)
for each resource: evaluate pressure, advance its state machine
desired = settings for every tree and demoted process
apply (desired − actual); journal suspensions; log every transition with its reason
publish status to flyout, tray, pipe
```

### 13.4 State kept

- In memory: trees, classes, original per-process settings, ladder states, probe statistics.
- Journal file: suspended PIDs, each suspended at most once (D20); tree roots; each tree job's name; and every original per-process setting headroom changed (D19). Written before the change it records, so a restart or the guard can untangle them. The daemon also duplicates each tree job's handle into the guard and records its value, and which guard the values belong to (D35, D37). Kept in `%LOCALAPPDATA%\headroom` (D33). Measured: with the daemon killed outright, the guard lifted the fence and put every priority back in 104 to 123 ms. [M] No journal entry, no restriction: if the journal cannot be written, nothing is suspended, demoted or adopted, and a daemon that cannot write its first journal does not start (D50). There is one daemon per state folder, a new daemon waits for a dead one's guard to finish restoring, and once the final restore of a stopping daemon has begun every request but a status read is refused (D50, D51).
- Log file: every enforcement action and every refusal, with its reason, one JSON line each, appended by the daemon and the guard (invariant 8, D36). `headroom log` prints it; `headroom why` reads it for one process.
- Config file with hot reload (Appendix A).
- History file: peak RAM and VRAM per named job, for admission estimates.

### 13.5 Build conventions

Match vramtop so the collector can be shared as source: C++20, no external dependencies, MSVC via a build script, no installer, one small executable with verbs. [V] per README. Change this freely if another choice serves better.

---

## 14. User experience

**Knob.** The app knows nothing about the hardware. It listens for three system-wide hotkeys: up, down, toggle. [V] The keyboard's own software maps the knob onto them.

- Preferred binding: hold a modifier and turn, so the bare knob stays volume. Whether a hotkey can be registered on modifier + volume keys is a [T].
- Fallback: remap the knob to unused keys such as F22 to F24. [A]
- Second fallback: a low-level keyboard hook.
- Coalesce rapid detents. The level persists across restarts.

**Flyout.** A small topmost, non-activating overlay shown for about 1.5 s on every knob turn and every ladder transition. A knob has no position, so the flyout is the position. Example: `Headroom 2 cores reserved · 3 trees · CPU ok · RAM gate`.

**Tray icon.** Color for state (idle, enforcing, paused, alert). Menu: toggle, set level, list trees, "treat as heavy", "never touch", open log and config.

**Toasts.** Only for pause, kill, disk critical and VRAM over-commit.

**CLI.** See Appendix B. `headroom why <process>` answers "why is this slow?" from the log.

**Bottleneck readout.** One line naming which resource currently limits the bucket.

**As built (0.1.0, D47).** `Ctrl+Alt+VolumeUp`, `VolumeDown` and `VolumeMute` can be registered as hotkeys, a real press of one turns the knob, and the volume does not move: the preferred binding works, and the bare knob stays the volume. [M] (T5) A burst of detents is drained from the queue and applied in order, stopping at the ends; a turn was in force 9 to 16 ms after the key, and twenty turns in half a second left the right level. [M] The flyout takes neither focus nor clicks, shows on every knob turn (also one that stopped at an end), on off and on, on a pause, a tag and a refused config, and never over a fullscreen game or a presentation. The tray icon carries the level as a digit on a disc in the state's color. One daemon owns the tray and the hotkeys, the one on the default pipe. What the menu opens is started through the desktop shell, never with the daemon's token (invariant 5). Toasts and the bottleneck readout come with stage 2, when there is a second resource to name. What the physical knob sends is still the owner's to say (§16.4, question 2).

---

## 15. Stages and acceptance

Numbers below are targets to refine, not measured facts.

**Stage 0: spikes.** Small throwaway experiments that settle the [T] items in §16 on the real machine, plus an idle and loaded baseline from the probe. Output: a decisions log.

**Stage 1: CPU core, with disk and memory priority.**
Scope: daemon loop, classification §5, per-tree jobs, priority and fence, polite and away modes, hotkeys, flyout, tray, wrapper, `status`, `level`, `toggle`, `why`, config, journal, guard, probe.

- With a 16-thread burner launched through the wrapper, probe p95 stays within 3× idle baseline.
- An unwrapped burner is caught by the behavior rule within 5 s.
- At level 2 the burner gets the 12 unfenced logical processors while the user is active, and all 16 in away mode.
- A knob turn takes effect within 100 ms. Twenty turns in a second leave the correct final state.
- A tree that spawns hundreds of short-lived children stays fully inside its job.
- A Node-based harness launched through the wrapper keeps all descendants in the tree.
- Focusing a bucketed window lifts its limits; they return after the grace period.
- Killing the daemon while a tree is paused leaves nothing frozen after 2 s.
- Killing the daemon lifts every tree's limits and puts back every original per-process setting within 2 s (D19).
- A process its launcher started at Idle is never raised (D23).
- A running Node root matched by a rule is demoted per process and never put in a job (D24).
- Daemon cost: under 0.5% CPU on average and under 30 MB. The process snapshot alone costs about 18 ms of CPU on the target machine [M], hence once a second (D25); to be measured idle.

**Stage 2: RAM ladder and disk-space watchdog.**

- A memory eater in the bucket cannot hold available RAM below half the margin for more than 5 s.
- Ladder transitions are logged with reasons. Nothing outside the bucket is trimmed, paused or killed.
- A disk filler in the bucket is paused at the critical line and resumed after space is freed.

**Stage 3: VRAM gate and agent-facing admission.**

- A second GPU job that would not fit is queued or refused with a clear message.
- An over-commit alert names the processes involved.
- `status --json` and the MCP server return consistent headroom figures.

**Stage 4, optional.** Closed-loop level adjustment from the probe. Per-app profiles (for example a higher minimum level while a game is fullscreen). Network priority. Per-rule hard caps.

---

## 16. Invariants, risks and open questions

### 16.1 Invariants

1. Never touch PROTECTED or never-touch processes.
2. Never leave a process suspended without a journal entry and a living guard.
3. Off and clean exit restore everything.
4. No kill-on-close on any job the tool owns.
5. The elevated daemon never creates processes on a client's behalf and never elevates anything. Pipe input is untrusted: validate it, and only act on processes in the caller's session.
6. Fail open. If the daemon is down, wrapped commands still run.
7. No automatic kill unless explicitly enabled.
8. Every enforcement action is logged with its reason.
9. Hysteresis on every transition. No flapping.

### 16.2 Things to settle by experiment

Status of each is kept in `docs/CLAIMS.md`. As of 2026-11-27: T1, T2, the first half of T3 (setting I/O priority), the first half of T4 (sibling numbering) and the snapshot half of T10 are settled [M]; T8's logger works and needs the owner at the keyboard; the rest load the machine and wait for a time the owner picks.

| # | Question | Why it matters |
|---|---|---|
| T1 | Do job nesting and libuv behave as described for a Node harness launched through the wrapper? What happens when a running Node root is late-tagged? | Decides how harness sessions enter the bucket |
| T2 | Are disk and memory priority inherited by child processes? | Decides whether they must be re-applied per child |
| T3 | Does the native I/O priority call work on other processes at each level, and what does "very low" do to build throughput? | Stage 1 default |
| T4 | First cores or last cores for the reserve? Are sibling logical processors numbered adjacently here? | Fence layout |
| T5 | Can a hotkey be registered on modifier + volume keys, and does it suppress the volume change? | Knob binding |
| T6 | Is a bucketed harness's own terminal UI still responsive when its children saturate the bucket? | May require keeping the root lighter than its children |
| T7 | How much latency does each level actually buy on this machine? Is level 0 already enough? | Default level |
| T8 | Does the foreground and audio family rule protect the right processes for the browser and for calls? | False positives are the main annoyance risk |
| T9 | Does suspending and resuming harness tool processes cause timeouts or corruption? | RAM ladder level 3 |
| T10 | How quickly can untracked process starts be seen (snapshot diff versus ETW)? | Rule tagging latency |
| T11 | What does Windows do to a paused or idle process's VRAM under pressure? | VRAM last-resort action |

### 16.3 Other risks

- **Anti-cheat.** Games with kernel anti-cheat may object to outside changes. Keep a games list that is never touched. [A]
- **False positives in the catch-all.** A real-time background app without audio (screen recording, streaming) could be demoted. The pin list is the fix; watch the log early on.
- **Undocumented APIs.** I/O priority and suspend are native calls. Isolate them behind one module with a self-test.
- **Other governors.** Tools on the target machine already lower the priority of their own builds and tests, one of them on a 30-minute schedule (F18). Headroom only lowers and restores only what it set (§6.5), so the two compose. A tool that started work at Idle stays at Idle (§6.4).
- **Late tagging.** Putting a running Node root in a job after its first spawn ties the tree to the root's lifetime [M]; harnesses enter at birth through the wrapper (§6.3, D24).
- **Scope creep.** Process Lasso already ships dynamic priority demotion, persistent affinities and a CPU limiter. [V] Use it as the baseline in §12's tests. What this tool adds is lineage-based containment for agent fleets, the knob, the multi-resource ladder, the VRAM gate and the agent-facing headroom interface.

### 16.4 Open questions for the owner

1. RAM size, GPU model and VRAM, drive layout, and where agent workspaces live.
2. Keyboard model and what its software can map the knob to.
3. Which harnesses, terminals and shells are in use, and whether sessions start from one place where the wrapper alias can live.
4. Games and anti-cheat titles for the never-touch list.
5. Should the knob only set the CPU fence, or also scale the RAM and VRAM margins?
6. Tolerance for automatic pause, and whether automatic kill should ever be on.
7. Final name, and how this relates to vramtop and the "vitals lane" its README mentions.
8. Config format preference.

Answers so far, and the questions added since, are in the owner's question list (kept private). Question 1 is answered by measurement (§2).

### 16.5 Decisions log (seed)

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

Continued in `docs/DECISIONS.md`: D11 to D15 from the scaffold session, and D16 to D30, taken under the owner's delegation on 2026-11-27, which changed this draft.

---

## 17. References

Checked on 2026-11-26. Items marked [V] in the text rest on these.

**Scheduling**
- Scheduling Priorities: https://learn.microsoft.com/en-us/windows/desktop/ProcThread/scheduling-priorities
- Priority Boosts: https://learn.microsoft.com/en-us/windows/win32/ProcThread/priority-boosts
- SetPriorityClass (background mode limits): https://learn.microsoft.com/windows/win32/api/processthreadsapi/nf-processthreadsapi-setpriorityclass
- SetProcessAffinityMask (inheritance): https://learn.microsoft.com/windows/win32/api/winbase/nf-winbase-setprocessaffinitymask
- CPU Sets: https://learn.microsoft.com/en-us/windows/win32/procthread/cpu-sets
- Task Manager Efficiency mode (Microsoft test): https://devblogs.microsoft.com/performance-diagnostics/reduce-process-interference-with-task-manager-efficiency-mode/

**Job objects**
- Job Objects: https://learn.microsoft.com/en-us/windows/win32/procthread/job-objects
- Nested Jobs: https://learn.microsoft.com/en-ie/Windows/Win32/procthread/nested-jobs
- AssignProcessToJobObject: https://learn.microsoft.com/en-us/windows/desktop/api/jobapi2/nf-jobapi2-assignprocesstojobobject
- JOBOBJECT_BASIC_LIMIT_INFORMATION (priority class, affinity): search Microsoft Learn by name
- JOBOBJECT_EXTENDED_LIMIT_INFORMATION: https://learn.microsoft.com/en-us/windows/win32/api/winnt/ns-winnt-jobobject_extended_limit_information
- JOBOBJECT_NOTIFICATION_LIMIT_INFORMATION: https://learn.microsoft.com/en-us/windows/win32/api/winnt/ns-winnt-jobobject_notification_limit_information
- JOBOBJECT_CPU_RATE_CONTROL_INFORMATION: https://learn.microsoft.com/en-us/windows/win32/api/winnt/ns-winnt-jobobject_cpu_rate_control_information
- JOBOBJECT_ASSOCIATE_COMPLETION_PORT: https://learn.microsoft.com/en-us/windows/desktop/api/WinNT/ns-winnt-jobobject_associate_completion_port
- JOBOBJECT_BASIC_ACCOUNTING_INFORMATION: https://learn.microsoft.com/en-us/windows/win32/api/winnt/ns-winnt-jobobject_basic_accounting_information
- SetIoRateControlInformationJobObject (unsupported since 1607): https://learn.microsoft.com/en-us/windows/win32/api/jobapi2/nf-jobapi2-setioratecontrolinformationjobobject
- Creating a process directly in a job (Raymond Chen): https://devblogs.microsoft.com/oldnewthing/20230209-00/?p=107812
- libuv `src/win/process.c`, `uv__init_global_job_handle` (global kill-on-close job)

**Memory and I/O priority**
- SetProcessInformation: https://learn.microsoft.com/windows/win32/api/processthreadsapi/nf-processthreadsapi-setprocessinformation
- MEMORY_PRIORITY_INFORMATION: https://learn.microsoft.com/windows/win32/api/processthreadsapi/ns-processthreadsapi-memory_priority_information
- SetProcessWorkingSetSize: https://learn.microsoft.com/windows/win32/api/memoryapi/nf-memoryapi-setprocessworkingsetsize
- Task Scheduler Priority element (CPU, I/O and memory priority table): https://learn.microsoft.com/en-us/windows/win32/taskschd/taskschedulerschema-priority-settingstype-element
- IO_PRIORITY_HINT: https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdm/ne-wdm-_io_priority_hint
- Native process information classes (community headers): https://ntdoc.m417z.com/processinfoclass
- NtSuspendProcess (community headers): https://ntdoc.m417z.com/ntsuspendprocess

**Session, input, focus, audio**
- Service changes, Session 0 isolation: https://msdn.microsoft.com/en-us/library/bb203962
- GetLastInputInfo: https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-getlastinputinfo
- RegisterHotKey: https://learn.microsoft.com/windows/win32/api/winuser/nf-winuser-registerhotkey
- GetForegroundWindow: https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-getforegroundwindow
- QUERY_USER_NOTIFICATION_STATE: https://learn.microsoft.com/en-us/windows/win32/api/shellapi/ne-shellapi-query_user_notification_state
- IAudioSessionControl2: https://learn.microsoft.com/en-us/windows/win32/api/audiopolicy/nn-audiopolicy-iaudiosessioncontrol2
- IAudioSessionEnumerator: https://learn.microsoft.com/en-us/windows/win32/api/audiopolicy/nn-audiopolicy-iaudiosessionenumerator
- AudioSessionState: https://learn.microsoft.com/en-us/windows/win32/api/audiosessiontypes/ne-audiosessiontypes-audiosessionstate

**GPU memory**
- vramtop: https://github.com/bochen2029-pixel/vramtop
- IDXGIAdapter3::QueryVideoMemoryInfo: https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_4/nf-dxgi1_4-idxgiadapter3-queryvideomemoryinfo
- Process residency budgets (WDDM): https://learn.microsoft.com/en-us/windows-hardware/drivers/display/process-residency-budgets
- CUDA allocation and system-memory fallback under WDDM: https://forums.developer.nvidia.com/t/cudamalloc-with-sysmem-fallback/347791
- CUDA spill to shared memory: https://docs.nvidia.com/rtx-spark/rtx-spark-porting-guide/0.1.0/uma/umacuda.html
- Where the Sysmem Fallback Policy setting lives: https://docs.cognex.com/deep-learning_400/web/EN/deep-learning/Content/Topics/optimization/gpu-disable-shared.htm

**Storage**
- Dev Drive: https://learn.microsoft.com/en-in/windows/dev-drive/
- Defender performance mode: https://learn.microsoft.com/defender-endpoint/microsoft-defender-endpoint-antivirus-performance-mode

**Prior art**
- Process Lasso ProBalance: https://bitsum.com/apps/process-lasso/docs/algorithms/probalance/

---

## Appendix A. Config sketch

As built in 0.1.0 (D44) the config is a TOML subset in `%LOCALAPPDATA%\headroom\headroom.toml`, read at start and again whenever it changes; a file with an error is refused as a whole, with the line, and the settings in force stay. `headroom config --defaults` prints the file with every key, and that is the reference. The sketch below is the design's starting point; where they differ the built file wins (`[general] act` and `bucket_may_control`, `[ui]`, `[blow]` and a `name` on rules are new).

```toml
[general]
enabled   = true
tick_ms   = 500
snapshot_ms = 1000       # the full process snapshot, every second rather than every tick (D25)
level     = 2            # reserved physical cores; the knob changes this
max_level = 4
reserve   = "first"      # which cores to keep away from the bucket: "first" | "last" | explicit mask (D38)

[hotkeys]
up     = "Ctrl+Alt+VolumeUp"
down   = "Ctrl+Alt+VolumeDown"
toggle = "Ctrl+Alt+VolumeMute"

[protect]
foreground_grace_s = 3
audio_grace_s      = 5
games       = []         # images that are never demoted
# Processes of other users and other sessions are never touched in any case (D16): System,
# csrss, lsass, services, dwm, audiodg, MsMpEng, vmmem*, vmwp and the rest of session 0 need no
# entry. This list is for what runs as the user, in the user's session.
never_touch = [
  "explorer.exe", "sihost.exe", "ctfmon.exe", "ShellHost.exe", "ShellExperienceHost.exe",
  "StartMenuExperienceHost.exe", "SearchHost.exe", "TextInputHost.exe", "RuntimeBroker.exe",
  "ApplicationFrameHost.exe", "svchost.exe", "dllhost.exe", "taskhostw.exe",
  "backgroundTaskHost.exe", "SecurityHealthHost.exe", "WindowsTerminal.exe", "Taskmgr.exe",
  "OpenConsole.exe", "conhost.exe",   # except when a member of a tree job (D27)
  "headroom.exe", "vramtop.exe",
]

[bucket]                  # set per process and only ever lowered; never a job priority limit (D23)
priority        = "below_normal"
io_priority     = "low"
memory_priority = "low"

[behavior]                # the catch-all rule
enter_cores    = 2.0      # core-equivalents, averaged
enter_seconds  = 3
system_cpu_min = 0.70
exit_cores     = 0.5
exit_seconds   = 15

[away]
idle_seconds = 180

[[rule]]                  # long-lived build and encode drivers
match = { image = ["msbuild.exe", "ninja.exe", "cargo.exe", "make.exe", "ffmpeg.exe"] }
class = "heavy"

[[rule]]                  # everything a coding-harness session launches
match = { ancestor_path = '*\claude-code\*\claude.exe' }   # a path pattern, never a bare name (D18)
class = "heavy"           # a running harness root is demoted per process, never jobbed (D24)

[ram]
margin          = "max(4GiB, 12.5%)"
commit_headroom = "10%"
allow_kill      = false

[vram]
margin = "1.5GiB"

[disk]
warn_free     = "15GiB"   # absolute: every volume on the target machine is well under 10% free (D29)
critical_free = "5GiB"
```

## Appendix B. CLI sketch

```
headroom daemon [--act] [--ui | --no-ui]  the governor
headroom daemon --stop                    ask the running one to exit; it restores everything first
headroom autostart on | off | status      the logon task for headroomw.exe; only this creates it (D48)
headroom run [--name N] [--vram SIZE] [--no-wait] -- <command> [args...]
headroom status [--json]                  (--watch: not built)
headroom level <0..4> | up | down
headroom toggle | pause | resume          the governor off and on (6.7)
headroom pause <pid> | resume <pid> | resume --all     a launched tree suspended and let go (D46)
headroom tag [<pid|image|path> heavy|protect|neutral [--remember]]
headroom config [--path | --defaults | --init | --check [FILE]]
headroom ui --check-hotkeys | --preview FILE.png
headroom blow --list [--all] [--json]     what the emergency blow would end; ends nothing
headroom blow --fire --only-under PID[,PID...] [--max N] [--daemon]     end those trees and nothing else
headroom blow --fire --yes     open the emergency blow's question on the tray panel; only a press and hold on BLOW NOW fires it (D61)
headroom observe [--seconds N] [--json]   what headroom would do, with the built-in settings (it does not read the config); changes nothing
headroom why <pid|image>
headroom log [--follow]
headroom mcp                             stdio server for agents (stage 3)
headroom selftest
```

## Appendix C. Day-zero experiment (no code)

Before building anything, test the core idea with what Windows already has. From a Command Prompt:

```
start "" /belownormal /affinity FFF0 cmd /k
```

This opens a "heavy shell". Priority class and affinity are both inherited by child processes [V], so everything launched from that shell runs Below Normal on logical processors 4 to 15 and leaves 0 to 3 free, which are the first two physical cores because sibling pairs are numbered adjacently on the target machine [M]. The first, not the last, because that is where a waking thread here starts (D38). Run a harness session or a build from it and use the desktop normally.

- If the desktop stays smooth, stage 1's premise holds on this machine.
- If it is smooth even without `/affinity`, level 0 may be a fine default.
- If it is still sluggish, the bottleneck is not CPU scheduling. Look at RAM, disk and antivirus before writing code.

Running Process Lasso alongside for a few days gives a second baseline.

## Appendix D. Glossary

| Term | Meaning |
|---|---|
| Bucket | The set of everything currently classified HEAVY |
| Tree | A root process and its descendants, managed as one unit |
| Fence | The affinity mask that keeps the bucket off the reserved cores |
| Level | Number of reserved physical cores; the knob's value |
| Polite mode | Level 0: priority demotion only, no fence |
| Away mode | Fence dropped automatically while the user is idle |
| Margin | Slack kept free on a stock resource so the user can grab it instantly |
| Ladder | The escalation sequence for a stock resource: gate, squeeze, pause, kill |
| Probe | The latency measurement that turns "sluggish" into a number |
| App family | Processes sharing an image path with, and related by ancestry to, a protected anchor |

## Changes in v0.2 (2026-11-27)

v0.1 is in the working repository's history. v0.2 folds in the first measurements from the target machine and the technical decisions the owner delegated the same day. Evidence: `docs/CLAIMS.md`, the lab notebook and the run logs of 2026-11-27 (kept private). Decisions: `docs/DECISIONS.md`.

| Section | Change | Why |
|---|---|---|
| §0 | New tag [M], measured on the target machine | First measurements |
| §2 | Target machine filled in | the machine notes |
| §5.0 | Never-touch is structural first: other users and other sessions are never touched; console hosts that serve a bucket tree belong to it | F8, F20; D16, D27 |
| §5.1 | A lock shows as a lasting NULL foreground and means away; two programs can share an image name; one audio session protects its whole family | F24, F5; D26 |
| §5.3 | Rules match paths, not bare names, where a name can be shared; a running Node root is never late-tagged into a job | F5, F22; D18, D24 |
| §5.4 | The behaviour tree is rooted at the deepest demotable process that carries the load | D28 |
| §5.6 | Tags updated: snapshot, topology and ancestry measured; snapshot once a second | F21, A3, A9; D25 |
| §6.3 | Wrapper path measured clean; late tagging rewritten (it ties the tree to the root's lifetime, the opposite of what v0.1 feared); harness shells already sit in jobs; a job's name dies with its last handle while its limits stay; breakaway refused | T1, F14, F22, F23 |
| §6.4 | Priority class per process and only ever lowered, not the job limit, which raises lower members | F19; D23 |
| §6.5 | Restore compares first; the per-process actuator built: inherited originals, journal records, behind `--act` | F18; D22, D42 |
| §7 | The fence table holds on the target machine; lock detection referenced; the FIRST cores are reserved, and the fence is what protects foreground work from a memory-heavy bucket | T4, F31; D26, D38 |
| App. A, App. C | `reserve = "first"`; the day-zero shell uses `/affinity FFF0` | D38 |
| §8 | I/O priority on another process measured; inheritance measured; I/O priority does not protect a reader from a write-through writer on the SATA SSD | T2, T3, F32 |
| §5.2, §5.3 | Harness sessions enter by rule (no alias: the desktop app starts them); resident services are demotable, never paused | D40, D41 |
| §9 | The pagefile is sized by hand, so the commit limit moves; suspends count, so at most one per process; never pause what others wait on | F3, F15, T9; D20 |
| §10 | No GPU vendor library in the daemon | Application event log, 2026-09-11 |
| §11.1 | Disk thresholds absolute (provisional); no Dev Drive on the target machine | F1, F2; D29 |
| §11.2 | Tell the agent; coexist with other tools that lower priority | F16, F18; D21 |
| §12 | The probe is a separate process; a work probe, because wakeups alone cannot tell the bucket from no protection; a test counts only if the unprotected case fails it | F6, F30; D17 |
| §13.1 | The guard holds the tree jobs' handles and restores originals; the daemon replaces a guard that dies, and who restarts the daemon is open; UAC is off on the target machine | F4, F14; D19, D30, D37 |
| §13.2 | The wrapper runs the child at the caller's level and passes the command line untouched; both ways into a job measured; it reports a pause or kill; fail-open demotes with the full triple; its own failures exit 126 and 127 | F4; D21, D31, D32 |
| §13.3, §13.4 | The snapshot runs once a second; the journal holds job names, originals and the suspend ledger; the guard holds duplicated job handles, and the journal says whose; state in `%LOCALAPPDATA%\headroom`; the log file | F21; D19, D20, D25, D33, D35, D36, D37 |
| §13.2 step 4 | The daemon adopts only a just-created, still-suspended, non-headroom child of the caller; its age is read with the precise clock; every refusal is logged | F27; D34 |
| §15 | Three stage 1 acceptance items added; the daemon's cost note | D19, D23, D24, F21 |
| §16 | Experiment status, two risks, pointers to the owner questions and the decisions log | |
| App. A | `snapshot_ms`; never-touch list for the user's session only; harness rule by path pattern; absolute disk thresholds | D16, D18, D25, D29 |
| App. C | Sibling numbering measured | T4 |

## Changes in v0.3 (2026-12-02)

Stage 1 is built to this spec as headroom 0.1.0, and every item of its acceptance list (§15) is met on the target machine, with the numbers in `docs/ROADMAP.md`. What building and measuring changed:

| Section | Change | From |
|---|---|---|
| §5.5 | Tags as built: by process, image or path; remembered rules live in a file of headroom's own; a never-touch process is never a tree's root | D44, D47 |
| §5.6, §7 | Against real compile fleets the product holds foreground work at 1.2 to 1.3 times idle at no cost to the fleet; the one-second snapshot is enough, so no ETW in stage 1 | F33, F34; D43 |
| §5.4 | The behavior rule at its real thresholds catches an unwrapped burner in 2.2 to 2.3 s and leaves a quiet machine alone | F35 |
| §6.7 | Off and on keep the trees and persist; `pause PID` suspends a launched tree through one ledger; a process in the bucket may not govern itself | D45, D46 |
| §9 | The suspend ledger and the listener rule exist and are tested ahead of the ladder | D41, D46 |
| §12 | The probe stays a separate test program until stage 4 reads it | D49 |
| §13.1 | The daemon starts at logon from a scheduled task at priority 4, as `headroomw.exe`, only if the user ran `headroom autostart on`; it costs 0.7% of one core and 5 MB | D48; F36 |
| §14 | Hotkeys, tray and flyout as built; `Ctrl+Alt+Volume` keys work as the knob and leave the volume alone | D47; T5 |
| App. A | The config is a TOML subset the user owns; `headroom config --defaults` is the reference | D44 |
| App. B | The CLI as built | |
| §11.3 | New: the emergency blow, the owner's last resort, scheduled after stage 2; its plan and preview are built (0.1.2), and its engine, which this build fires only inside a scope (0.1.5) | D52, D54; F37, F39 |
| §11.3 | The blow fired by the daemon (0.1.10): a whole session only by a press and hold on the tray panel's BLOW NOW; the hotkey and `blow --fire --yes` open the question; the engine holds one handle per target (0.1.9) | D60, D61 |
| §13.1, §13.4 | From a review of the code (0.1.1): nothing is taken on while stopping; no journal entry, no restriction; one daemon per state folder and one restorer at a time; a suspended process that will not resume is never forgotten | D50, D51 |
