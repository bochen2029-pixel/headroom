# tests/pressure.ps1 — stage 2's acceptance items under REAL pressure (docs/ROADMAP.md, stage 2):
#   1. a memory eater in the bucket cannot hold available RAM below half the margin for more than 5 s;
#   2. the ladder's transitions are logged with their reasons, and nothing outside the bucket is
#      trimmed, paused or lowered;
#   3. a disk filler in the bucket is paused at the critical line and goes on once space is freed.
#
# NEEDS THE OPERATOR'S GO-AHEAD FOR EACH RUN (spikes/README.md, D15): it runs both load
# generators, build\tests\eat.exe and build\tests\fill.exe. Tell the machine's other users before and after.
# Two forms need no go-ahead:
#   -Plan       prints what a run would do, with this moment's numbers, and starts or changes nothing.
#   -Rehearse   QUIET. The memory phase's whole course with a ping tree in place of the eater: the
#               test daemon is told that memory is already short, so it squeezes and pauses that
#               tree. No memory is taken, nothing is written, and only what the script started is
#               touched (the same class as tests/ladder.ps1). The disk phase has no rehearsal.
#
# MEMORY, without real danger. A test daemon (a copy of headroom.exe, its own pipe, state folder
# and config, High priority as in production, no --act) runs with HEADROOM_TEST_MEMORY_SHIFT: that
# many bytes are taken off the real "available" reading and nothing else is scripted, so the daemon
# sees about -SeenGiB where the machine has far more. The eater, started through `headroom run`,
# then takes -EatMB of REAL memory at about -RateMBps and crosses the gate, squeeze and pause lines
# for real, while the machine itself keeps tens of GiB free. Checked: the levels are entered and
# logged with reasons; a second `headroom run --no-wait` is refused at the shut gate (exit 75); the
# eater's tree is squeezed, then paused and trimmed; the value the daemon sees does not stay below
# half the margin for more than -MaxBelowS seconds; and while the tree is paused, and again after
# the daemon is gone, no other process shows a change of the kind headroom makes (suspended,
# priority class, affinity, memory or I/O priority).
#   With the default margin (about 8 GiB here) and the default numbers the seen value returns to
#   about -SeenGiB, which is under the resume line (1.25 margins): the tree then stays paused until
#   the daemon's clean exit resumes it. `-MarginGiB 5 -SeenGiB 7.5` shows the ladder's own resume
#   with the same eater.
#
# DISK, on a volume made for it. A virtual disk file of -DiskMB under %TEMP% is created, attached,
# formatted NTFS and given the letter -Letter by a diskpart script, and detached and deleted in
# `finally` (and at the start, if an earlier run left one). The test daemon's [disk] volumes names
# only that letter, with lines that fit it (-WarnMiB, -CriticalMiB). A ballast file takes most of
# the space; fill.exe, through `headroom run`, writes until the volume is at the critical line.
# Checked: it is paused there (the free space stops falling), stays paused, and goes on once the
# ballast is deleted and the volume has been above the warn line for 5 s. Nothing is written to C:
# or D: but that one disk file, which grows only as it is written (a few hundred MB).
#
# Refuses to run when the machine is busy, when C: has under 30 GiB free, when
# QUIET_BOX.flag in %TEMP% exists (it is only read), when memory is too short for the
# eater to be harmless, or when the drive letter is taken. Every phase has a time limit, and
# `finally` stops the daemon, ends what the script started and removes the disk.
#
#   pwsh -NoProfile -File tests/pressure.ps1 -Plan [-Only memory|disk]
#   pwsh -NoProfile -File tests/pressure.ps1 -Rehearse
#   pwsh -NoProfile -File tests/pressure.ps1 [-Only memory|memory-fast|disk] [-SeenGiB 9] [-EatMB 6144] [-RateMBps 1024] [-EatSeconds 30]
#        [-FastSeenGiB 6] [-FastEatMB 6144] [-FastRateMBps 2048] [-FastMarginGiB 5]
#   (-Only memory runs ONE memory run, the normal one; the fast run, with the Fast numbers (the
#    falsifier's case, D59), runs only with -Only memory-fast, so that a go-ahead for "the memory run"
#    starts one eater. Each memory run prints the DECISION LATENCY and the RETURN TIME.)
#        [-MarginGiB 0] [-MaxBelowS 5] [-Letter V] [-DiskMB 1024] [-WarnMiB 300] [-CriticalMiB 150] [-FillRateMBps 20] [-Log <file>]
# Exit: 0 every check passed; N = N checks failed; 3 not run, or not judged (a guard refused, or the
# pressure never reached the line under test); 1 bad arguments.
param([switch]$Plan, [switch]$Rehearse, [ValidateSet('all', 'memory', 'memory-fast', 'disk')][string]$Only = 'all',
      [double]$SeenGiB = 9, [int]$EatMB = 6144, [int]$RateMBps = 1024, [int]$EatSeconds = 30, [double]$MarginGiB = 0,
      [double]$FastSeenGiB = 6, [int]$FastEatMB = 6144, [int]$FastRateMBps = 2048, [double]$FastMarginGiB = 5,
      [double]$MaxBelowS = 5,
      [string]$Letter = 'V', [int]$DiskMB = 1024, [int]$WarnMiB = 300, [int]$CriticalMiB = 150, [int]$FillRateMBps = 20,
      [int]$MaxBusyPct = 30, [string]$Log = "$PSScriptRoot\..\docs\runs\pressure.txt")

$ErrorActionPreference = 'Continue'
$invariant = [cultureinfo]::InvariantCulture
function Bad([string]$why) { Write-Host "pressure: $why"; exit 1 }
if ($SeenGiB -lt 4 -or $SeenGiB -gt 24) { Bad '-SeenGiB must be from 4 to 24' }
if ($EatMB -lt 256 -or $EatMB -gt 8192) { Bad '-EatMB must be from 256 to 8192' }
if ($RateMBps -lt 64 -or $RateMBps -gt 4096) { Bad '-RateMBps must be from 64 to 4096' }
if ($EatSeconds -lt 15 -or $EatSeconds -gt 120) { Bad '-EatSeconds must be from 15 to 120' }
if ($MarginGiB -ne 0 -and ($MarginGiB -lt 2 -or $MarginGiB -gt 16)) { Bad '-MarginGiB must be 0 (the daemon''s own margin) or from 2 to 16' }
if ($FastSeenGiB -lt 4 -or $FastSeenGiB -gt 24) { Bad '-FastSeenGiB must be from 4 to 24' }
if ($FastEatMB -lt 256 -or $FastEatMB -gt 8192) { Bad '-FastEatMB must be from 256 to 8192' }
if ($FastRateMBps -lt 64 -or $FastRateMBps -gt 4096) { Bad '-FastRateMBps must be from 64 to 4096' }
if ($FastMarginGiB -lt 2 -or $FastMarginGiB -gt 16) { Bad '-FastMarginGiB must be from 2 to 16' }
# The second, faster memory run (D59): the same phase with these numbers, so that the falsifier's
# case is tried: the value the daemon sees reaches zero before a pause that waited the 3 s hold.
$fastRun = @{ SeenGiB = $FastSeenGiB; EatMB = $FastEatMB; RateMBps = $FastRateMBps; MarginGiB = $FastMarginGiB }
function UseFastNumbers() { foreach ($k in $fastRun.Keys) { Set-Variable -Scope Script -Name $k -Value $fastRun[$k] } }
if ($MaxBelowS -lt 1 -or $MaxBelowS -gt 60) { Bad '-MaxBelowS must be from 1 to 60' }
if ($Letter -notmatch '^[D-Zd-z]$') { Bad '-Letter must be one letter from D to Z' }
if ($DiskMB -lt 512 -or $DiskMB -gt 2048) { Bad '-DiskMB must be from 512 to 2048' }
if ($CriticalMiB -lt 64 -or $WarnMiB -lt $CriticalMiB + 64 -or $WarnMiB + 120 -gt $DiskMB - 250) { Bad 'the lines do not fit the disk: critical at least 64, warn at least 64 above it, and warn + 120 at most the disk less 250' }
if ($FillRateMBps -lt 2 -or $FillRateMBps -gt 100) { Bad '-FillRateMBps must be from 2 to 100' }

$repo = (Resolve-Path "$PSScriptRoot\..").Path
$repoExe = Join-Path $repo 'headroom.exe'
$eatSource = Join-Path $repo 'build\tests\eat.exe'
$fillSource = Join-Path $repo 'build\tests\fill.exe'
$root = $Letter.ToUpper() + ':\'
$tempDir = ([IO.Path]::GetTempPath()).TrimEnd('\')
$vhd = Join-Path $tempDir 'headroom-pressure-disk.vhdx'
$scratch = Join-Path $tempDir ("headroom-pressure-" + $PID)
$quietFlag = (Join-Path $env:TEMP 'QUIET_BOX.flag')
$wantMemory = $Only -in @('all', 'memory')
$wantFast = ($Only -eq 'memory-fast') -and -not $Rehearse   # only when asked for by name (the review of D59, 6)
$wantDisk = ($Only -in @('all', 'disk')) -and -not $Rehearse
$scriptStart = Get-Date
$fail = 0
$notJudged = 0
$started = [System.Collections.Generic.List[object]]::new()
$runNo = 0
$bucketPids = @{}      # every process seen under a wrapper this script started: id -> image name
$suspendedSeen = @{}   # every process the daemon's journal ever listed as suspended
$marks = @{}           # the first time each kind of log event was noticed, in seconds on the phase's clock
$logFile = ''
$journalFile = ''
$exe = Join-Path $scratch 'headroom.exe'
$eatExe = Join-Path $scratch 'eat.exe'
$fillExe = Join-Path $scratch 'fill.exe'
$diskTouched = $false

# ---- what PowerShell cannot read cheaply: the memory counters as the daemon reads them, and one
# process's memory priority, I/O priority, image path and suspend state.
$nativeSource = @(
    'using System;',
    'using System.Collections.Generic;',
    'using System.Diagnostics;',
    'using System.Runtime.InteropServices;',
    'using System.Text;',
    'public static class HrPressure {',
    '    [StructLayout(LayoutKind.Sequential)]',
    '    struct PerfInfo {',
    '        public uint cb;',
    '        public UIntPtr CommitTotal, CommitLimit, CommitPeak, PhysicalTotal, PhysicalAvailable, SystemCache, KernelTotal, KernelPaged, KernelNonpaged, PageSize;',
    '        public uint HandleCount, ProcessCount, ThreadCount;',
    '    }',
    '    [DllImport("psapi.dll")] static extern bool GetPerformanceInfo(out PerfInfo info, uint cb);',
    '    [DllImport("kernel32.dll")] static extern IntPtr OpenProcess(uint access, bool inherit, uint pid);',
    '    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr handle);',
    '    [DllImport("kernel32.dll")] static extern bool GetProcessInformation(IntPtr handle, int cls, out uint info, uint size);',
    '    [DllImport("ntdll.dll")] static extern int NtQueryInformationProcess(IntPtr handle, int cls, out uint info, int len, out int ret);',
    '    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] static extern bool QueryFullProcessImageNameW(IntPtr handle, uint flags, StringBuilder name, ref uint size);',
    '    public class Row { public int Id; public long Start; public string Name; public int Class; public long Mask; public int Mem; public int Io; public bool Suspended; public string Path; }',
    '    // available, physical total, commit used, commit limit, in bytes: the call the daemon makes',
    '    public static long[] Memory() {',
    '        PerfInfo p;',
    '        if (!GetPerformanceInfo(out p, (uint)Marshal.SizeOf(typeof(PerfInfo)))) return new long[] { 0, 0, 0, 0 };',
    '        long page = (long)p.PageSize.ToUInt64();',
    '        return new long[] { (long)p.PhysicalAvailable.ToUInt64() * page, (long)p.PhysicalTotal.ToUInt64() * page, (long)p.CommitTotal.ToUInt64() * page, (long)p.CommitLimit.ToUInt64() * page };',
    '    }',
    '    public static int MemPriority(int pid) {',
    '        IntPtr h = OpenProcess(0x1000, false, (uint)pid);',
    '        if (h == IntPtr.Zero) return -1;',
    '        uint v; bool ok = GetProcessInformation(h, 0, out v, 4);',
    '        CloseHandle(h);',
    '        return ok ? (int)v : -1;',
    '    }',
    '    public static int IoPriority(int pid) {',
    '        IntPtr h = OpenProcess(0x1000, false, (uint)pid);',
    '        if (h == IntPtr.Zero) return -1;',
    '        uint v; int ret; int status = NtQueryInformationProcess(h, 33, out v, 4, out ret);',
    '        CloseHandle(h);',
    '        return status == 0 ? (int)v : -1;',
    '    }',
    '    public static string ImagePath(int pid) {',
    '        IntPtr h = OpenProcess(0x1000, false, (uint)pid);',
    '        if (h == IntPtr.Zero) return "";',
    '        StringBuilder sb = new StringBuilder(1024); uint n = 1024;',
    '        bool ok = QueryFullProcessImageNameW(h, 0, sb, ref n);',
    '        CloseHandle(h);',
    '        return ok ? sb.ToString() : "";',
    '    }',
    '    static bool AllSuspended(Process p) {',
    '        int n = 0;',
    '        foreach (ProcessThread t in p.Threads) {',
    '            n++;',
    '            if (t.ThreadState != System.Diagnostics.ThreadState.Wait) return false;',
    '            if (t.WaitReason != ThreadWaitReason.Suspended) return false;',
    '        }',
    '        return n > 0;',
    '    }',
    '    // every thread waits for the reason Suspended; false also when the process is gone',
    '    public static bool IsSuspended(int pid) {',
    '        try { using (Process p = Process.GetProcessById(pid)) { return AllSuspended(p); } } catch { return false; }',
    '    }',
    '    public static bool IsRunning(int pid) {',
    '        try { using (Process p = Process.GetProcessById(pid)) { return !p.HasExited; } } catch { return false; }',
    '    }',
    '    // one row per process whose start time can be read',
    '    public static List<Row> Snapshot() {',
    '        List<Row> rows = new List<Row>();',
    '        foreach (Process p in Process.GetProcesses()) {',
    '            try {',
    '                Row r = new Row();',
    '                r.Id = p.Id; r.Name = p.ProcessName;',
    '                r.Start = p.StartTime.ToFileTimeUtc();',
    '                try { r.Class = (int)p.PriorityClass; } catch { r.Class = -1; }',
    '                try { r.Mask = p.ProcessorAffinity.ToInt64(); } catch { r.Mask = -1; }',
    '                r.Mem = MemPriority(p.Id); r.Io = IoPriority(p.Id);',
    '                r.Suspended = AllSuspended(p);',
    '                r.Path = ImagePath(p.Id);',
    '                rows.Add(r);',
    '            } catch { } finally { p.Dispose(); }',
    '        }',
    '        return rows;',
    '    }',
    '}'
) -join "`n"
try { Add-Type -TypeDefinition $nativeSource -ErrorAction Stop } catch { Write-Host "pressure: the helper type did not compile: $_"; exit 1 }

# ---- small helpers. Say writes to the host, so it is safe inside a function that returns a value.
function Say([string]$text) { if (-not $Plan) { Add-Content -Path $Log -Value $text }; Write-Host $text }
function Expect([bool]$ok, [string]$what) { if ($ok) { Say "  ok    $what" } else { Say "  FAIL  $what"; $script:fail++ } }
# The condition runs inside this function, so its locals are named so that nothing else uses them
# (a scriptblock sees the locals of the function that runs it before those of the caller).
function WaitFor([scriptblock]$waitCondition, [double]$waitSeconds) {
    $waitClock = [Diagnostics.Stopwatch]::StartNew()
    while ($waitClock.Elapsed.TotalSeconds -lt $waitSeconds) { if (& $waitCondition) { return $true }; Start-Sleep -Milliseconds 100 }
    return [bool](& $waitCondition)
}
function Busy([int]$count) { [math]::Round(((Get-Counter '\Processor(_Total)\% Processor Time' -SampleInterval 1 -MaxSamples $count).CounterSamples.CookedValue | Measure-Object -Average).Average, 1) }
function MemNow() { $v = [HrPressure]::Memory(); [pscustomobject]@{ available = [int64]$v[0]; total = [int64]$v[1]; commitUsed = [int64]$v[2]; commitLimit = [int64]$v[3] } }
function G([double]$bytes) { '{0:N2}' -f ($bytes / 1GB) }
function FreeOf([string]$driveRoot) { try { [int64]([IO.DriveInfo]::new($driveRoot)).AvailableFreeSpace } catch { [int64]-1 } }
function FreeMiB() { [math]::Round((FreeOf $root) / 1MB, 1) }
function Status() { & $exe status --json 2>$null | ConvertFrom-Json }
function Events() { @(Get-Content $script:logFile -ErrorAction SilentlyContinue | ForEach-Object { try { $_ | ConvertFrom-Json } catch { } }) }
function HarvestJournal() {
    foreach ($line in @(Get-Content $script:journalFile -ErrorAction SilentlyContinue)) {
        if ($line -notlike '*"kind":"suspended"*') { continue }
        try { $rec = $line | ConvertFrom-Json } catch { continue }
        $script:suspendedSeen[[int]$rec.pid] = $true
    }
}
function MarkEvents([object[]]$entries, [int]$from, [double]$atSeconds) {
    for ($index = $from; $index -lt $entries.Count; $index++) {
        $name = "$($entries[$index].event)"
        if ($name -eq 'ram_level') { $name = "level$($entries[$index].to)" }
        if ($name -eq 'disk_level') { $name = "disk_$($entries[$index].level)" }
        if (-not $script:marks.ContainsKey($name)) { $script:marks[$name] = $atSeconds }
    }
}
function Launch([string]$arguments) {
    $script:runNo++
    $outFile = Join-Path $scratch "out$($script:runNo).txt"
    $errFile = Join-Path $scratch "err$($script:runNo).txt"
    $proc = Start-Process -FilePath $exe -ArgumentList $arguments -PassThru -NoNewWindow -RedirectStandardOutput $outFile -RedirectStandardError $errFile
    $null = $proc.Handle
    $script:started.Add($proc)
    [pscustomobject]@{ proc = $proc; out = $outFile; err = $errFile }
}
function TextOf([string]$file) { (Get-Content $file -ErrorAction SilentlyContinue) -join ' ' }
function StartDaemon([string]$more) {
    $script:runNo++
    $proc = Start-Process -FilePath $exe -ArgumentList "daemon $more" -PassThru -NoNewWindow -RedirectStandardError (Join-Path $scratch "daemon$($script:runNo).txt")
    $null = $proc.Handle
    $script:started.Add($proc)
    WaitFor { (Status).ok } 6 | Out-Null
    return $proc
}
# The first child of a wrapper that is not a console host: the root of the launched tree.
function ChildOf([int]$parentId, [double]$seconds) {
    $found = 0
    $childClock = [Diagnostics.Stopwatch]::StartNew()
    # A PID lives on as the recorded parent of orphans its earlier owner left behind. A child counts
    # only if it was created after the wrapper it is looked for under (the review of the pressure test, (b)).
    $parentRow = Get-CimInstance Win32_Process -Filter "ProcessId=$parentId"
    if (-not $parentRow) { return 0 }
    while ($found -eq 0 -and $childClock.Elapsed.TotalSeconds -lt $seconds) {
        $kid = Get-CimInstance Win32_Process -Filter "ParentProcessId=$parentId" |
            Where-Object { $_.Name -ne 'conhost.exe' -and $_.CreationDate -ge $parentRow.CreationDate } | Select-Object -First 1
        if ($kid) { $found = [int]$kid.ProcessId } else { Start-Sleep -Milliseconds 100 }
    }
    return $found
}
# A wrapper still waiting at a shut gate would start its command the moment the daemon is gone,
# with nothing governing it: it is ended before the daemon is stopped (the review of the pressure test, (d)).
function EndWrapper([object]$launched) {
    if ($launched -and $launched.proc -and -not $launched.proc.HasExited) {
        Stop-Process -Id $launched.proc.Id -Force -ErrorAction SilentlyContinue
        $launched.proc.WaitForExit(3000) | Out-Null
    }
}
# Everything under a wrapper, now: remembered as "in the bucket" for the checks on the log.
function NoteBucket([int]$wrapperId) {
    $table = @(Get-CimInstance Win32_Process -Property ProcessId, ParentProcessId, Name, CreationDate)
    # When each process was created: a "child" older than its parent is an orphan whose real
    # parent's PID has been handed on, and is none of this test's (the review of the pressure test, (b)).
    $bornAt = @{}
    foreach ($row in $table) { $bornAt[[int]$row.ProcessId] = $row.CreationDate }
    if (-not $bornAt.ContainsKey($wrapperId)) { return }   # the wrapper is gone: what was noted before stands
    $todo = [System.Collections.Generic.Queue[int]]::new()
    $todo.Enqueue($wrapperId)
    $walked = @{}
    while ($todo.Count) {
        $id = $todo.Dequeue()
        if ($walked.ContainsKey($id)) { continue }
        $walked[$id] = $true
        foreach ($row in $table) {
            if ([int]$row.ParentProcessId -ne $id) { continue }
            if ($row.CreationDate -lt $bornAt[$id]) { continue }
            $script:bucketPids[[int]$row.ProcessId] = "$($row.Name)"
            $todo.Enqueue([int]$row.ProcessId)
        }
    }
}
function AllInBucket([string]$list) {
    foreach ($item in @("$list".Split(',') | Where-Object { $_ })) { if (-not $script:bucketPids.ContainsKey([int]$item)) { return $false } }
    return $true
}
function SnapTable() {
    $table = @{}
    foreach ($row in [HrPressure]::Snapshot()) { $table["$($row.Id)|$($row.Start)"] = $row }
    return $table
}
# Every process that is in both snapshots: has it changed in a way headroom changes processes?
# Programs lower and raise themselves too (a browser puts a background tab at Idle with very low
# memory and I/O priority, and Windows suspends packaged apps), so only headroom's own kind of
# change fails the check: suspended; class to Below Normal; affinity narrowed; memory priority to
# low, or to very low without the Idle class; I/O priority to low. The rest is listed.
function CompareSnap([hashtable]$old, [hashtable]$new, [string]$when) {
    $ours = [System.Collections.Generic.List[string]]::new()
    $other = [System.Collections.Generic.List[string]]::new()
    $both = 0
    foreach ($key in $old.Keys) {
        if (-not $new.ContainsKey($key)) { continue }
        $both++
        $was = $old[$key]
        $is = $new[$key]
        $label = "$($was.Name) $($was.Id)"
        $packaged = "$($was.Path)" -match '\\WindowsApps\\|\\SystemApps\\'
        if ($is.Suspended -and -not $was.Suspended) {
            if ($packaged) { $other.Add("$label suspended (a packaged app: Windows does that itself)") } else { $ours.Add("$label has every thread suspended now") }
        }
        if ($was.Class -ne $is.Class -and $was.Class -ne -1 -and $is.Class -ne -1) {
            if ($is.Class -eq 16384 -and $was.Class -in @(32, 32768, 128, 256)) { $ours.Add("$label priority class lowered to Below Normal (it was $($was.Class))") } else { $other.Add("$label priority class $($was.Class) to $($is.Class)") }
        }
        if ($was.Mask -ne $is.Mask -and $was.Mask -ne -1 -and $is.Mask -ne -1) {
            if (($is.Mask -band $was.Mask) -eq $is.Mask) { $ours.Add(('{0} affinity narrowed from 0x{1:X} to 0x{2:X}' -f $label, $was.Mask, $is.Mask)) } else { $other.Add(('{0} affinity 0x{1:X} to 0x{2:X}' -f $label, $was.Mask, $is.Mask)) }
        }
        if ($was.Mem -ne $is.Mem -and $was.Mem -gt 0 -and $is.Mem -gt 0) {
            if (($was.Mem -gt 2 -and $is.Mem -eq 2) -or ($was.Mem -gt 1 -and $is.Mem -eq 1 -and $is.Class -ne 64)) { $ours.Add("$label memory priority lowered from $($was.Mem) to $($is.Mem)") } else { $other.Add("$label memory priority $($was.Mem) to $($is.Mem)") }
        }
        if ($was.Io -ne $is.Io -and $was.Io -ge 0 -and $is.Io -ge 0) {
            if ($was.Io -gt 1 -and $is.Io -eq 1) { $ours.Add("$label I/O priority lowered from $($was.Io) to 1") } else { $other.Add("$label I/O priority $($was.Io) to $($is.Io)") }
        }
    }
    Expect ($ours.Count -eq 0) "${when}: none of the $both processes that also ran before shows a change of the kind headroom makes"
    foreach ($entry in $ours) { Say "        $entry" }
    if ($other.Count) { Say "        other changes, not of headroom's kind ($($other.Count)): $(($other | Select-Object -First 6) -join '; ')" }
}
# The longest unbroken time the seen value was below a line, from the samples.
function Stretches([object[]]$rows, [int64]$lineBytes) {
    $longest = 0.0; $startAt = -1.0; $firstCross = -1.0; $lastBack = -1.0
    foreach ($row in $rows) {
        if ($row.seen -lt $lineBytes) {
            if ($startAt -lt 0) { $startAt = $row.t; if ($firstCross -lt 0) { $firstCross = $row.t } }
            if ($row.t - $startAt -gt $longest) { $longest = $row.t - $startAt }
        } elseif ($startAt -ge 0) {
            if ($row.t - $startAt -gt $longest) { $longest = $row.t - $startAt }
            $lastBack = $row.t
            $startAt = -1.0
        }
    }
    [pscustomobject]@{ longest = $longest; firstCross = $firstCross; lastBack = $lastBack; stillBelow = ($startAt -ge 0) }
}
function MemorySteady() {
    $readings = @()
    foreach ($round in 1..5) { $readings += (MemNow).available; Start-Sleep -Milliseconds 400 }
    $sorted = @($readings | Sort-Object)
    [pscustomobject]@{ median = [int64]$sorted[2]; spread = [int64]($sorted[4] - $sorted[0]) }
}
# The numbers of the memory phase, from one reading of the machine. In a rehearsal the daemon is to
# see memory already under the pause line, so that it acts on the stand-in tree without an eater.
function MemoryNumbers([object]$mem) {
    $marginB = if ($MarginGiB -gt 0) { [int64]($MarginGiB * 1GB) } else { [int64][math]::Max(4.0 * 1GB, $mem.total * 0.125) }
    $seenB = if ($Rehearse) { [int64]($marginB * 0.4) } else { [int64]($SeenGiB * 1GB) }
    [pscustomobject]@{ margin = $marginB; seen = $seenB; shift = [int64]$mem.available - $seenB; eat = [int64]$EatMB * 1MB
                       squeezeLine = [int64]($marginB * 0.75); pauseLine = [int64]($marginB * 0.5); resumeLine = [int64]($marginB * 1.25) }
}
# Why this moment is no good for a run; an empty list means go. The first four hold for any run;
# the memory ones only for the memory phase with the eater, the disk ones only for the disk phase
# (and the letter only once an earlier run's disk has been removed).
function GuardReasons([object]$mem, [double]$busyPct, [bool]$forMemory, [bool]$forDisk, [bool]$letterMatters) {
    $why = [System.Collections.Generic.List[string]]::new()
    if (Test-Path $quietFlag) { $why.Add("$quietFlag exists: a quiet box was asked for") }
    if ($busyPct -gt $MaxBusyPct) { $why.Add("the machine is $busyPct% busy (the limit is $MaxBusyPct%)") }
    $freeC = (FreeOf 'C:\') / 1GB
    if ($freeC -lt 30) { $why.Add(('C: has {0:N1} GiB free, under 30' -f $freeC)) }
    foreach ($need in @($repoExe, $eatSource, $fillSource)) { if (-not (Test-Path $need)) { $why.Add("$need is missing: run build.bat all") } }
    if ($forMemory -and -not $Rehearse) {
        $nums = MemoryNumbers $mem
        if ($nums.shift -le 0) { $why.Add("only $(G $mem.available) GiB is available: less than the $(G $nums.seen) GiB the daemon is to see") }
        if ($mem.available -lt $nums.eat + 20GB) { $why.Add("only $(G $mem.available) GiB is available: the eater's $(G $nums.eat) GiB would leave the machine under 20 GiB") }
        if ($mem.commitUsed + $nums.eat -gt 0.75 * $mem.commitLimit) { $why.Add("commit is at $(G $mem.commitUsed) of $(G $mem.commitLimit) GiB: with the eater it would pass three quarters of the limit") }
        if ($nums.seen -lt $nums.margin + 0.5GB) { $why.Add("the daemon would see $(G $nums.seen) GiB against a margin of $(G $nums.margin): the gate would be shut before the eater starts (raise -SeenGiB)") }
        if ($nums.seen - $nums.eat -gt $nums.pauseLine - 0.5GB) { $why.Add("the eater is too small: it would leave $(G ($nums.seen - $nums.eat)) GiB seen, and the pause line is $(G $nums.pauseLine)") }
    }
    if ($forDisk) {
        if (-not (Get-Command diskpart.exe -ErrorAction SilentlyContinue)) { $why.Add('diskpart.exe is not on the PATH') }
        if ($vhd -match '[^\x20-\x7E]') { $why.Add("the disk file's path has characters a diskpart script cannot carry: $vhd") }
        if ($letterMatters -and (@([IO.DriveInfo]::GetDrives() | Where-Object Name -eq $root).Count -gt 0 -or (Test-Path $root))) { $why.Add("the drive letter $root is taken") }
    }
    return $why.ToArray()
}
function DiskScriptLines() {
    @("create vdisk file=`"$vhd`" maximum=$DiskMB type=expandable",
      "select vdisk file=`"$vhd`"",
      'attach vdisk',
      'create partition primary',
      'format fs=ntfs quick label="HRPRESS"',
      "assign letter=$($Letter.ToUpper())")
}
function Diskpart([string[]]$lines, [string]$tag) {
    $scriptFile = Join-Path $scratch "diskpart-$tag.txt"
    Set-Content -Path $scriptFile -Encoding ascii -Value $lines
    $said = @(& diskpart.exe /s $scriptFile 2>&1 | ForEach-Object { "$_" })
    [pscustomobject]@{ code = $LASTEXITCODE; text = $said }
}
# Detaches and deletes the disk file, whatever state it is in. True when no file is left.
function RemoveDisk([string]$tag) {
    if (-not (Test-Path $vhd)) { return $true }
    $null = Diskpart @("select vdisk file=`"$vhd`"", 'detach vdisk') $tag
    Start-Sleep -Milliseconds 500
    Remove-Item $vhd -Force -ErrorAction SilentlyContinue
    if (Test-Path $vhd) {
        try { Dismount-DiskImage -ImagePath $vhd -ErrorAction Stop | Out-Null } catch { }
        Start-Sleep -Milliseconds 800
        Remove-Item $vhd -Force -ErrorAction SilentlyContinue
    }
    return -not (Test-Path $vhd)
}
function RamConfig([bool]$gateOff) {
    $lines = @('# written by tests/pressure.ps1; everything not named here is the default')
    if ($MarginGiB -gt 0 -or $gateOff) { $lines += '[ram]' }
    if ($MarginGiB -gt 0) { $lines += ('margin = "{0}GiB"' -f $MarginGiB.ToString($invariant)) }
    if ($gateOff) { $lines += 'gate_wait_s = 0' }
    Set-Content -Path $env:HEADROOM_CONFIG -Encoding utf8 -Value $lines
}
function PhaseState([string]$name) {
    $env:HEADROOM_STATE = Join-Path $scratch "state-$name"
    $env:HEADROOM_PIPE = "\\.\pipe\headroom-pressure-$name-$PID"
    $env:HEADROOM_CONFIG = Join-Path $scratch "headroom-$name.toml"
    $script:logFile = Join-Path $env:HEADROOM_STATE 'log.jsonl'
    $script:journalFile = Join-Path $env:HEADROOM_STATE 'journal.jsonl'
    $script:marks = @{}
    $script:suspendedSeen = @{}
    $script:bucketPids = @{}
}
function StopDaemon([object]$daemon) {
    & $exe daemon --stop 2>&1 | Out-Null
    $daemon.WaitForExit(10000) | Out-Null
    if (-not $daemon.HasExited) { Stop-Process -Id $daemon.Id -Force -ErrorAction SilentlyContinue; Start-Sleep -Milliseconds 1500 }
}
function EndTree([int]$wrapperId) {
    NoteBucket $wrapperId
    foreach ($id in @($script:bucketPids.Keys)) {
        $proc = Get-Process -Id $id -ErrorAction SilentlyContinue
        if ($proc -and $proc.ProcessName -eq [IO.Path]::GetFileNameWithoutExtension($script:bucketPids[$id]) -and $proc.StartTime -ge $scriptStart) { Stop-Process -Id $id -Force -ErrorAction SilentlyContinue }
    }
}
function ShowDaemonLines() {
    Get-ChildItem $scratch -Filter 'daemon*.txt' -ErrorAction SilentlyContinue | Sort-Object LastWriteTime | Select-Object -Last 1 | ForEach-Object { Get-Content $_.FullName | ForEach-Object { Say "  daemon: $_" } }
}

# ---- the plan: what a run would do, with this moment's numbers. Nothing is started or changed.
if ($Plan) {
    $mem = MemNow
    $busyNow = Busy 1
    Say "pressure: PLAN ONLY. Nothing is started and nothing is changed.$(if ($Rehearse) { ' (-Rehearse: the quiet form)' })"
    Say ("  the machine now: {0} GiB available of {1}, commit {2} of {3} GiB; C: {4:N1} GiB free; {5}% busy; {6} processes would be compared before, during and after; QUIET_BOX.flag {7}" -f
        (G $mem.available), (G $mem.total), (G $mem.commitUsed), (G $mem.commitLimit), ((FreeOf 'C:\') / 1GB), $busyNow, @([HrPressure]::Snapshot()).Count, $(if (Test-Path $quietFlag) { 'PRESENT' } else { 'absent' }))
    $reasons = @(GuardReasons $mem $busyNow $wantMemory $wantDisk (-not (Test-Path $vhd)))
    if ($reasons.Count) { Say '  A RUN NOW WOULD BE REFUSED, in whole or for one phase:'; foreach ($reason in $reasons) { Say "    - $reason" } } else { Say '  the guards would let a run start now' }
    Say "  a test daemon from a copy of headroom.exe in $scratch, on its own pipe, state folder and config, $(if ($Rehearse) { 'at Normal priority' } else { 'at High priority as in production' }), without --act: it governs only what this script starts through headroom run"
    if ($wantMemory) {
        $nums = MemoryNumbers $mem
        Say "  MEMORY$(if ($Rehearse) { ' (rehearsal: no eater, no load)' } else { ' (needs the go-ahead: a load generator)' })"
        Say "    HEADROOM_TEST_MEMORY_SHIFT=$($nums.shift): the daemon sees about $(G $nums.seen) GiB available where the machine has $(G $mem.available)"
        Say "    margin $(G $nums.margin) GiB$(if ($MarginGiB -gt 0) { ' (set in the test config)' } else { ' (the default: the larger of 4 GiB and 12.5% of RAM)' }): gate below $(G $nums.margin), squeeze below $(G $nums.squeezeLine), pause below $(G $nums.pauseLine) for 3 s, resume above $(G $nums.resumeLine) for 10 s"
        if ($Rehearse) {
            Say '    a stand-in tree (cmd running ping), started through headroom run, in place of the eater: the daemon sees memory short from its first reading, squeezes the tree and pauses it'
            Say '    real memory taken: none. Time: about 40 s. The 5 s item is not judged: nothing is eaten, so nothing comes back'
        } else {
            Say "    the eater: headroom run -- eat.exe --mb $EatMB --cap-mb $EatMB --rate $RateMBps --seconds $EatSeconds"
            Say "    REAL memory taken: up to $(G $nums.eat) GiB of RAM and of commit, for at most $($EatSeconds + 75) s (the phase's time limit, with the eater's own clock at $EatSeconds s); the machine keeps at least $(G ($mem.available - $nums.eat)) GiB available"
            Say "    expected: the gate shuts after about $(G ($nums.seen - $nums.margin)) GiB eaten, the squeeze after $(G ($nums.seen - $nums.squeezeLine)), the pause line is crossed after $(G ($nums.seen - $nums.pauseLine)); then the tree is paused and trimmed, about a second after the crossing while the fall is faster than 1/32 of the margin per second (D59), 3 s after it otherwise"
            Say "    judged: the seen value does not stay below $(G $nums.pauseLine) GiB for more than $MaxBelowS s"
            if ($nums.seen -ge $nums.resumeLine + 0.75GB) { Say '    the ladder is expected to resume the tree itself, about 10 s after the pause' }
            else { Say "    the ladder is NOT expected to resume the tree itself: the seen value returns to about $(G $nums.seen) GiB and the resume line is $(G $nums.resumeLine). The daemon's clean exit resumes it. (-MarginGiB 5 -SeenGiB 7.5 shows the ladder's own resume.)" }
            if (Test-Path $eatSource) { Say "    eat --dry-run says: $((& $eatSource --mb $EatMB --cap-mb $EatMB --rate $RateMBps --seconds $EatSeconds --dry-run 2>&1) -join ' ')" }
        }
    }
    if ($wantFast) {
        UseFastNumbers
        $nums = MemoryNumbers $mem
        Say '  MEMORY, THE FAST RUN (needs the go-ahead: a load generator; only with -Only memory-fast)'
        Say "    HEADROOM_TEST_MEMORY_SHIFT=$($nums.shift): the daemon sees about $(G $nums.seen) GiB available; margin $(G $nums.margin) GiB in the test config: gate below $(G $nums.margin), squeeze below $(G $nums.squeezeLine), pause below $(G $nums.pauseLine)"
        Say "    the eater: headroom run -- eat.exe --mb $EatMB --cap-mb $EatMB --rate $RateMBps --seconds $EatSeconds"
        Say "    REAL memory taken: up to $(G $nums.eat) GiB of RAM and of commit, for at most $($EatSeconds + 75) s; the machine keeps at least $(G ($mem.available - $nums.eat)) GiB available"
        $toLine = ($nums.seen - $nums.pauseLine) / ($RateMBps * 1MB)
        $toZero = $nums.seen / ($RateMBps * 1MB)
        Say ("    at {0} MB/s the seen value crosses the pause line about {1:N1} s after the eater starts and reaches zero at about {2:N1} s: under the 3 s hold alone zero comes first (the falsifier's case); with the fall rule (D59) the pause is due about a second after the crossing" -f $RateMBps, $toLine, $toZero)
        $fastReasons = @(GuardReasons $mem 0 $true $false $false)
        if ($fastReasons.Count) { Say '    this run would be refused now:'; foreach ($reason in $fastReasons) { Say "      - $reason" } }
        if (Test-Path $eatSource) { Say "    eat --dry-run says: $((& $eatSource --mb $EatMB --cap-mb $EatMB --rate $RateMBps --seconds $EatSeconds --dry-run 2>&1) -join ' ')" }
    }
    if ($wantDisk) {
        Say '  DISK (needs the go-ahead: a load generator, and a virtual disk attached for about two minutes)'
        if (Test-Path $vhd) { Say "    a disk file from an earlier run exists ($vhd): it is detached and deleted first" }
        Say "    one file, $vhd, at most $DiskMB MB and growing only as it is written (about $($WarnMiB + 150) MB here); the drive $root for the time of the phase; made by this diskpart script:"
        foreach ($line in DiskScriptLines) { Say "      $line" }
        Say "    the test daemon's config: [disk] volumes = ['$root'], warn_free = `"${WarnMiB}MiB`", critical_free = `"${CriticalMiB}MiB`""
        Say "    a ballast file leaves $($WarnMiB + 120) MiB free; headroom run -- fill.exe --dir ${root}work --mb $($WarnMiB + 90) --seconds 150 --rate $FillRateMBps --min-free-gb 0 writes until the critical line"
        Say "    judged: paused at the critical line (the free space stops falling for 8 s), and writing again once the ballast is deleted and the volume has been above $WarnMiB MiB for 5 s"
        Say '    time: about 90 s; then the disk is detached and its file deleted. Nothing else is written to C: or D:'
    } elseif ($Only -ne 'memory' -and $Rehearse) { Say '  DISK: no rehearsal (it needs the virtual disk)' }
    exit 0
}

# ---- a run. Guards first; nothing has been started yet.
$logDir = Split-Path $Log
if ($logDir -and -not (Test-Path $logDir)) { New-Item -ItemType Directory -Force $logDir | Out-Null }
Set-Content -Path $Log -Value "# headroom under real pressure, $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss')$(if ($Rehearse) { ' (REHEARSAL: quiet, no load generator)' }); phases: $Only"
$mem = MemNow
$busyNow = Busy 3
Say ("  before: {0} GiB available of {1}, commit {2} of {3} GiB; C: {4:N1} GiB free; the machine {5}% busy; QUIET_BOX.flag {6}" -f
    (G $mem.available), (G $mem.total), (G $mem.commitUsed), (G $mem.commitLimit), ((FreeOf 'C:\') / 1GB), $busyNow, $(if (Test-Path $quietFlag) { 'PRESENT' } else { 'absent' }))
$reasons = @(GuardReasons $mem $busyNow $false $false $false)
if ($reasons.Count) { foreach ($reason in $reasons) { Say "  not run: $reason" }; Say '== not run'; exit 3 }

function RunMemory([string]$phase = 'memory') {
    Say "== $phase$(if ($Rehearse) { ' (REHEARSAL: a ping tree in place of the eater; nothing is eaten)' } elseif ($phase -ne 'memory') { " (seen $SeenGiB GiB, margin $MarginGiB GiB, $EatMB MB at $RateMBps MB/s: the falsifier's case, zero reached before a pause after the 3 s hold)" })"
    PhaseState $phase
    $steady = MemorySteady
    if ($steady.spread -gt 1.5GB) { Say "  not judged: available memory moved by $(G $steady.spread) GiB within 2 s, too much to place the daemon's view"; $script:notJudged++; return }
    $mem = MemNow
    $mem.available = $steady.median
    $nums = MemoryNumbers $mem
    $busyAgain = Busy 3   # the load is read again before each run, not only at the script's start (the review of D59, 6)
    Say "  the machine is $busyAgain% busy before this run"
    $again = @(GuardReasons $mem $busyAgain $true $false $false)
    if ($again.Count) { foreach ($reason in $again) { Say "  not run: $reason" }; $script:notJudged++; return }
    RamConfig $false
    $before = SnapTable
    $env:HEADROOM_TEST_MEMORY_SHIFT = "$($nums.shift)"
    $daemon = StartDaemon ("--seconds 300 --no-away" + $(if ($Rehearse) { ' --no-raise' }))
    Remove-Item Env:HEADROOM_TEST_MEMORY_SHIFT -ErrorAction SilentlyContinue
    WaitFor { (Status).memory.read } 4 | Out-Null   # its first reading
    $st = Status
    if (-not $st.ok) { Expect $false 'the test daemon answers'; return }
    $margin = [int64]$st.memory.margin
    $line = [int64]($margin / 2)
    Expect (-not $st.memory.scripted -and [int64]$st.memory.shift -eq $nums.shift) "the test daemon takes $(G $nums.shift) GiB off the real available reading and scripts nothing else"
    Say "  the daemon sees $(G ([int64]$st.memory.available)) GiB available where the machine has $(G (MemNow).available); margin $(G $margin) GiB: squeeze below $(G ($margin * 0.75)), pause below $(G $line) for 3 s, resume above $(G ($margin * 1.25)) for 10 s"
    $expectResume = (-not $Rehearse) -and ($nums.seen -ge [int64]($margin * 1.25) + 0.75GB)

    $gateCode = -1
    $gateSaid = ''
    $prioAtStart = -1
    if ($Rehearse) {
        Expect (WaitFor { [int](Status).memory.level -ge 1 } 5) 'the daemon sees memory short from its first reading: the level climbs with nothing eaten'
        $refused = Launch 'run --no-wait -- cmd.exe /c exit 0'
        $refused.proc.WaitForExit(6000) | Out-Null
        $gateCode = $refused.proc.ExitCode
        $gateSaid = TextOf $refused.err
        RamConfig $true   # the stand-in must get in although the gate is shut
        WaitFor { -not (Status).memory.gate } 5 | Out-Null
        $work = Launch 'run -- cmd.exe /c ping -n 120 127.0.0.1'
    } else {
        Expect ([int]$st.memory.level -eq 0 -and -not $st.memory.gate) 'at the start the daemon sees no pressure: level 0, the gate open'
        $work = Launch "run -- `"$eatExe`" --mb $EatMB --cap-mb $EatMB --rate $RateMBps --seconds $EatSeconds"
    }
    $rootPid = ChildOf $work.proc.Id 5
    Expect ($rootPid -ne 0) "the $(if ($Rehearse) { 'stand-in' } else { 'eater' }) runs under headroom run (pid $rootPid)"
    if ($rootPid -eq 0) { EndWrapper $work; StopDaemon $daemon; return }
    NoteBucket $work.proc.Id
    if (-not $Rehearse) { $prioAtStart = [HrPressure]::MemPriority($rootPid) }

    # The course, sampled about ten times a second: the real reading, and with the shift off it,
    # what the daemon sees. The log is read between samples; nothing here asks the daemon anything,
    # so a daemon busy trimming does not stall the samples.
    $samples = [System.Collections.Generic.List[object]]::new()
    $clockStartUtc = [DateTime]::UtcNow   # to place the daemon's log lines on this clock
    $clock = [Diagnostics.Stopwatch]::StartNew()
    $limitS = if ($Rehearse) { 60 } else { $EatSeconds + 60 }
    $handled = 0
    $round = 0
    $during = $null
    $duringAt = -1.0
    $frozenAtPause = $false
    $prioPaused = -1
    # Pages a trim takes out of a working set wait on the modified list until they are compressed
    # or written out, and only then count as available: read about once a second, to tell a slow
    # ladder from a memory manager that is in no hurry on a machine that is not really short.
    $modifiedNow = [int64]0
    try { $modifiedNow = [int64](Get-CimInstance Win32_PerfRawData_PerfOS_Memory -Property ModifiedPageListBytes -ErrorAction Stop).ModifiedPageListBytes } catch { }
    while ($clock.Elapsed.TotalSeconds -lt $limitS) {
        $nowS = $clock.Elapsed.TotalSeconds
        $real = [int64][HrPressure]::Memory()[0]
        $seenNow = [math]::Max([int64]0, $real - $nums.shift)
        $samples.Add([pscustomobject]@{ t = $nowS; real = $real; seen = $seenNow; modified = $modifiedNow })
        if ($round % 10 -eq 5) { try { $modifiedNow = [int64](Get-CimInstance Win32_PerfRawData_PerfOS_Memory -Property ModifiedPageListBytes -ErrorAction Stop).ModifiedPageListBytes } catch { } }
        if ($round % 3 -eq 0) {
            $all = Events
            MarkEvents $all $handled $nowS
            $handled = $all.Count
            HarvestJournal
            if (-not $Rehearse -and $gateCode -eq -1 -and ($marks.ContainsKey('level1') -or $marks.ContainsKey('level2') -or $marks.ContainsKey('level3'))) {
                $refused = Launch 'run --no-wait -- cmd.exe /c exit 0'
                $refused.proc.WaitForExit(6000) | Out-Null
                $gateCode = $refused.proc.ExitCode
                $gateSaid = TextOf $refused.err
            }
            if ($marks.ContainsKey('ram_pause') -and $null -eq $during) {
                # Not in the seconds that are being timed: once the value is back, or after 8 s.
                $sincePause = $nowS - $marks['ram_pause']
                if ($Rehearse -or $seenNow -ge $line -or $sincePause -ge 8) {
                    $frozenAtPause = [HrPressure]::IsSuspended($rootPid)
                    $prioPaused = [HrPressure]::MemPriority($rootPid)
                    NoteBucket $work.proc.Id
                    $during = SnapTable
                    $duringAt = $clock.Elapsed.TotalSeconds
                }
            }
            if ($null -ne $during) {
                $sinceDuring = $clock.Elapsed.TotalSeconds - $duringAt
                if ($sinceDuring -ge 3 -and (-not $expectResume -or $marks.ContainsKey('ram_resume') -or $sinceDuring -ge 25)) { break }
            }
        }
        $round++
        Start-Sleep -Milliseconds 90
    }
    $rows = $samples.ToArray()
    $biggestGap = 0.0
    for ($index = 1; $index -lt $rows.Count; $index++) { if ($rows[$index].t - $rows[$index - 1].t -gt $biggestGap) { $biggestGap = $rows[$index].t - $rows[$index - 1].t } }
    $lowest = [int64](($rows | Measure-Object -Property seen -Minimum).Minimum)
    $below = Stretches $rows $line
    $statusText = (& $exe status 2>$null) -join ' '
    Say "  status before the stop: $statusText"
    $frozenBeforeStop = [HrPressure]::IsSuspended($rootPid)
    StopDaemon $daemon
    $freeAfterStop = WaitFor { -not [HrPressure]::IsSuspended($rootPid) } 4
    if ($Rehearse) { EndTree $work.proc.Id } else {
        $work.proc.WaitForExit(($EatSeconds + 15) * 1000) | Out-Null
        if (-not $work.proc.HasExited) { Say '  the eater did not end by itself in time: ended by the script'; EndTree $work.proc.Id }
    }
    Start-Sleep -Milliseconds 500
    $after = SnapTable
    $all = Events

    # What the log says, and whether each thing in it carries its reason.
    $levels = @($all | Where-Object event -eq 'ram_level')
    Say ("  levels logged: " + (($levels | ForEach-Object { "$($_.from) to $($_.to) at $(G ([int64]$_.available)) GiB seen" }) -join '; '))
    $reached = @($levels | Where-Object { [int]$_.to -eq 3 }).Count -ge 1
    if ($Rehearse) { Expect $reached 'the ladder reached level 3 on what it was shown' }
    else { Expect ($reached -and @($levels | Where-Object { [int]$_.to -eq 1 }).Count -ge 1 -and @($levels | Where-Object { [int]$_.to -eq 2 }).Count -ge 1) 'the eater drove the ladder through levels 1, 2 and 3, each entered and logged' }
    $reasoned = @('ram_level', 'squeeze', 'unsqueeze', 'trim', 'ram_pause', 'ram_resume', 'ram_warn', 'gate_wait', 'pause_skipped', 'adopt', 'tree_end')
    $bare = @($all | Where-Object { $_.event -in $reasoned -and -not $_.why })
    Expect ($bare.Count -eq 0) "every transition and every action in the log carries its reason ($(@($all | Where-Object { $_.event -in $reasoned }).Count) entries)"
    Say "  at the shut gate, headroom run --no-wait said (exit $gateCode): $gateSaid"
    Expect ($gateCode -eq 75) 'a second launch at the shut gate is refused with exit code 75, and nothing is started'
    if (-not $Rehearse) { Expect ($prioAtStart -eq 2) "the eater started at the bucket's memory priority (low, 2)" }
    $pauses = @($all | Where-Object event -eq 'ram_pause')
    $trims = @($all | Where-Object event -eq 'trim')
    $pauseOk = $pauses.Count -ge 1 -and [int]$pauses[0].root -eq $rootPid -and "$($pauses[0].kind)" -eq 'launched'
    Expect ($pauseOk -and $frozenAtPause) "the tree is paused: every thread of pid $rootPid is suspended"
    if ($pauses.Count) { Say "  the pause: $($pauses[0].suspended) process(es) suspended, $($pauses[0].trimmed) trimmed, working sets $(G ([int64]$pauses[0].working_set_before)) GiB to $(G ([int64]$pauses[0].working_set_after)) GiB" }
    Expect ($prioPaused -eq 1) 'and it was squeezed first: its memory priority is very low (1)'
    if ($below.firstCross -lt 0) {
        Say "  NOT JUDGED: the seen value never went below half the margin ($(G $line) GiB); its lowest was $(G $lowest) GiB"
        $script:notJudged++
    } else {
        $pauseAfter = if ($marks.ContainsKey('ram_pause')) { 'the pause about {0:N1} s after that' -f ($marks['ram_pause'] - $below.firstCross) } else { 'no pause' }
        $backAfter = if ($below.lastBack -ge 0 -and $marks.ContainsKey('ram_pause')) { 'back above about {0:N1} s after the pause' -f ($below.lastBack - $marks['ram_pause']) } else { 'not back above while it was watched' }
        Say ("  the seen value: lowest {0} GiB; below half the margin from {1:N1} s; {2}; {3}; the sampler's longest gap {4:N2} s" -f (G $lowest), $below.firstCross, $pauseAfter, $backAfter, $biggestGap)
        $perSecond = foreach ($step in 0..14) { $want = $below.firstCross - 2 + $step; $near = $rows | Where-Object { $_.t -ge $want } | Select-Object -First 1; if ($near) { '{0:N1}' -f ($near.seen / 1GB) } }
        Say "  the seen value each second, from 2 s before the crossing (GiB): $($perSecond -join ' ')"
        Say "  the modified page list (trimmed pages not yet compressed or written out, which do not count as available): $(G $rows[0].modified) GiB at the start, at most $(G (($rows | Measure-Object -Property modified -Maximum).Maximum)) GiB"
        # D59's two numbers. The suspension by the daemon's own log line (its timestamp, placed on
        # this script's clock), the crossing and the return by the samples (about 0.1 s apart).
        $pausedAt = -1.0
        if ($pauses.Count) {
            try { $pausedAt = ([DateTimeOffset]::Parse("$($pauses[0].t)").UtcDateTime - $clockStartUtc).TotalSeconds } catch { $pausedAt = -1.0 }
        }
        $backRow = if ($pausedAt -ge 0) { $rows | Where-Object { $_.t -gt $pausedAt -and $_.seen -ge $line } | Select-Object -First 1 } else { $null }
        $zeroRow = $rows | Where-Object { $_.seen -le 0 } | Select-Object -First 1
        $decision = if (-not $pauses.Count -or $pausedAt -eq -1.0) { 'none (no pause in the log)' }
                    elseif ($pausedAt -lt $below.firstCross) { 'not measurable: the suspension ({0:N2} s) came before the first sample below the line ({1:N2} s); in a rehearsal the value starts below it' -f $pausedAt, $below.firstCross }
                    else { '{0:N2} s' -f ($pausedAt - $below.firstCross) }
        $return = if ($backRow) { '{0:N2} s' -f ($backRow.t - $pausedAt) } else { 'none (not back above while watched)' }
        Say "  DECISION LATENCY: $decision (the first sample below half the margin to the suspension, by the daemon's log)"
        Say "  RETURN TIME: $return (the suspension to the first sample back above the line)"
        Say "  zero was $(if ($zeroRow) { 'reached at {0:N2} s, {1}' -f $zeroRow.t, $(if ($pausedAt -ge 0 -and $zeroRow.t -lt $pausedAt) { 'BEFORE the pause: the falsifier''s case' } else { 'after the pause' }) } else { 'not reached' }) (the value the daemon sees, floored at zero)"
        if ($Rehearse) {
            Say '  the 5 s item is not judged in a rehearsal: nothing was eaten, so nothing comes back and the value stays where the test put it'
        } else {
            Expect ($below.longest -le $MaxBelowS -and -not $below.stillBelow) ("the eater could not hold the seen value below half the margin for more than {0} s: the longest stretch was {1:N1} s{2}" -f $MaxBelowS, $below.longest, $(if ($below.stillBelow) { ', and it was still below at the end' }))
        }
    }
    if ($expectResume) {
        Expect ($marks.ContainsKey('ram_resume') -and -not $frozenBeforeStop) 'memory back above 1.25 margins for 10 s: the ladder resumed the tree itself'
    } else {
        Say "  the tree stayed paused until the daemon stopped, as expected here: $(if ($frozenBeforeStop) { 'still suspended before the stop' } else { 'NOT suspended before the stop' })"
    }
    Expect ($freeAfterStop) "the daemon's clean exit resumes the paused tree"
    if (-not $Rehearse) { Say "  the eater's own report: $(TextOf $work.out)" }

    # Nothing outside the bucket: by the daemon's own records, and by looking at every other process.
    $named = @($pauses | ForEach-Object { "$($_.pids)" }) + @($trims | ForEach-Object { "$($_.pids)" })
    $outside = @($named | Where-Object { -not (AllInBucket $_) })
    $strangers = @($suspendedSeen.Keys | Where-Object { -not $bucketPids.ContainsKey([int]$_) })
    Expect ($outside.Count -eq 0 -and $strangers.Count -eq 0 -and @($all | Where-Object { $_.event -in @('demote', 'disk_pause') }).Count -eq 0) "every process the log names as paused or trimmed, and every one the journal listed as suspended, is in the tree this script started ($($bucketPids.Count) process(es) in it)"
    if ($null -ne $during) { CompareSnap $before $during 'while the tree was paused' } else { Expect $false 'the tree was paused within the time limit' }
    CompareSnap $before $after 'after the daemon was gone'
    Expect ($daemon.HasExited -and $daemon.ExitCode -eq 0) 'the daemon stopped cleanly'
    ShowDaemonLines
}

function RunDisk() {
    Say '== disk: a filler against a volume made for the test'
    PhaseState 'disk'
    $script:diskTouched = $true
    if (-not (RemoveDisk 'leftover')) { Say "  not run: a disk file from an earlier run is still there and cannot be removed: $vhd"; $script:notJudged++; return }
    $again = @(GuardReasons (MemNow) 0 $false $true $true)
    if ($again.Count) { foreach ($reason in $again) { Say "  not run: $reason" }; $script:notJudged++; return }
    $made = Diskpart (DiskScriptLines) 'make'
    foreach ($line in $made.text) { if ("$line".Trim()) { Say "  diskpart: $line" } }
    $drive = [IO.DriveInfo]::new($root)
    $diskOk = $made.code -eq 0 -and $drive.IsReady -and $drive.DriveFormat -eq 'NTFS' -and $drive.VolumeLabel -eq 'HRPRESS' -and $drive.TotalSize -gt 0.8 * $DiskMB * 1MB -and $drive.TotalSize -lt 1.1 * $DiskMB * 1MB
    Expect $diskOk "the virtual disk is $root, NTFS, labelled HRPRESS, of the size asked for (diskpart exit $($made.code))"
    if (-not $diskOk) { return }
    $workDir = Join-Path $root 'work'
    New-Item -ItemType Directory -Force $workDir | Out-Null
    $freeEmpty = FreeMiB
    $startFree = $WarnMiB + 120
    $ballastMiB = [int]($freeEmpty - $startFree)
    if ($ballastMiB -lt 50) { Say "  not run: only $freeEmpty MiB is free on the new volume, too little for these lines"; $script:notJudged++; return }
    $ballast = Join-Path $root 'ballast.bin'
    $stream = [IO.File]::Open($ballast, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write, [IO.FileShare]::None)
    $stream.SetLength([int64]$ballastMiB * 1MB)
    $stream.Close()
    $freeStart = FreeMiB
    Expect ([math]::Abs($freeStart - $startFree) -le 8) "a ballast file of $ballastMiB MiB leaves $freeStart MiB free, above the warn line of $WarnMiB"
    Set-Content -Path $env:HEADROOM_CONFIG -Encoding utf8 -Value @('# written by tests/pressure.ps1', '[disk]', "volumes = ['$root']", "warn_free = `"${WarnMiB}MiB`"", "critical_free = `"${CriticalMiB}MiB`"")
    $before = SnapTable
    $daemon = StartDaemon '--seconds 300 --no-away'
    WaitFor { @((Status).volumes).Count -ge 1 } 4 | Out-Null   # its first reading
    $st = Status
    if (-not $st.ok) { Expect $false 'the test daemon answers'; return }
    $vol = @($st.volumes)
    Expect ($vol.Count -eq 1 -and "$($vol[0].root)" -eq $root -and [int64]$vol[0].warn_free -eq [int64]$WarnMiB * 1MB -and [int64]$vol[0].critical_free -eq [int64]$CriticalMiB * 1MB -and "$($vol[0].level)" -eq 'ok') "the daemon watches only $root, with warn at $WarnMiB MiB and critical at $CriticalMiB MiB: ok"
    $fillMB = [int]($freeStart - 30)
    $fillArgs = "--dir $workDir --mb $fillMB --seconds 150 --rate $FillRateMBps --min-free-gb 0"
    $dry = (& $fillExe --dir $workDir --mb $fillMB --seconds 150 --rate $FillRateMBps --min-free-gb 0 --dry-run 2>&1) -join ' '
    Say "  fill --dry-run says: $dry"
    if ($LASTEXITCODE -ne 0) { Expect $false 'the filler accepts its arguments for this volume'; StopDaemon $daemon; return }
    $work = Launch "run -- `"$fillExe`" $fillArgs"
    $rootPid = ChildOf $work.proc.Id 5
    Expect ($rootPid -ne 0) "the filler runs under headroom run (pid $rootPid), writing $FillRateMBps MB/s"
    if ($rootPid -eq 0) { EndWrapper $work; StopDaemon $daemon; return }
    NoteBucket $work.proc.Id
    $toWarn = [math]::Ceiling(($freeStart - $WarnMiB) / $FillRateMBps) + 25
    $toCritical = [math]::Ceiling(($WarnMiB - $CriticalMiB) / $FillRateMBps) + 25
    Expect (WaitFor { @(Events | Where-Object { $_.event -eq 'disk_level' -and $_.level -eq 'warn' }).Count -ge 1 } $toWarn) "free space below $WarnMiB MiB: the warn level is entered and logged"
    $paused = WaitFor { @(Events | Where-Object event -eq 'disk_pause').Count -ge 1 } $toCritical
    $freeAtPause = FreeMiB
    $frozen = WaitFor { [HrPressure]::IsSuspended($rootPid) } 3
    Expect ($paused -and $frozen) "free space below $CriticalMiB MiB: the filler is paused (every thread of pid $rootPid suspended) with $freeAtPause MiB free"
    HarvestJournal
    $lowFree = $freeAtPause
    $highFree = $freeAtPause
    foreach ($look in 1..32) { Start-Sleep -Milliseconds 250; $freeNow = FreeMiB; if ($freeNow -lt $lowFree) { $lowFree = $freeNow }; if ($freeNow -gt $highFree) { $highFree = $freeNow } }
    $vol = @((Status).volumes)
    Expect (($highFree - $lowFree) -le 2 -and [HrPressure]::IsSuspended($rootPid) -and $vol[0].writers_held -and @($vol[0].paused) -contains $rootPid) "it stays paused: over 8 s the free space moved by $([math]::Round($highFree - $lowFree, 1)) MiB, and the status lists the tree as held"
    $during = SnapTable
    Remove-Item $ballast -Force
    $freeRoomy = FreeMiB
    $resumed = WaitFor { @(Events | Where-Object event -eq 'disk_resume').Count -ge 1 } 20
    $freeOne = FreeMiB
    Start-Sleep -Seconds 4
    $freeTwo = FreeMiB
    Expect ($resumed -and -not [HrPressure]::IsSuspended($rootPid) -and ($freeOne - $freeTwo) -ge 10) "the ballast deleted ($freeRoomy MiB free, above the warn line): after 5 s the filler is resumed and writes again ($freeOne to $freeTwo MiB free in 4 s)"
    NoteBucket $work.proc.Id
    HarvestJournal
    # Ended by PID only if that PID is still this test's own copy of fill.exe (the review of the pressure test, (a)).
    $rootNow = Get-Process -Id $rootPid -ErrorAction SilentlyContinue
    if ($rootNow -and "$($rootNow.Path)" -eq $fillExe) { Stop-Process -Id $rootPid -Force -ErrorAction SilentlyContinue }   # its files are delete-on-close
    $work.proc.WaitForExit(5000) | Out-Null
    StopDaemon $daemon
    Start-Sleep -Milliseconds 500
    $after = SnapTable
    $all = Events
    $diskEvents = @($all | Where-Object { $_.event -in @('disk_level', 'disk_warn', 'disk_pause', 'disk_resume') })
    Say ("  logged: " + (($diskEvents | ForEach-Object { if ($_.event -eq 'disk_level') { "level $($_.level) at $([math]::Round([int64]$_.free / 1MB)) MiB" } else { "$($_.event)" } }) -join '; '))
    Expect ($diskEvents.Count -ge 4 -and @($diskEvents | Where-Object { -not $_.why }).Count -eq 0) 'every level and every action of the disk watch is in the log with its reason'
    $pauses = @($all | Where-Object event -eq 'disk_pause')
    $strangers = @($suspendedSeen.Keys | Where-Object { -not $bucketPids.ContainsKey([int]$_) })
    Expect ($pauses.Count -eq 1 -and [int]$pauses[0].root -eq $rootPid -and (AllInBucket "$($pauses[0].pids)") -and $strangers.Count -eq 0 -and @($all | Where-Object { $_.event -in @('ram_pause', 'demote') }).Count -eq 0) 'the one tree paused is the filler, and nothing else was paused or lowered'
    CompareSnap $before $during 'while the filler was paused'
    CompareSnap $before $after 'after the daemon was gone'
    Expect ($daemon.HasExited -and $daemon.ExitCode -eq 0) 'the daemon stopped cleanly'
    ShowDaemonLines
    $gone = RemoveDisk 'done'
    Expect ($gone -and -not (Test-Path $root)) "the virtual disk is detached and its file deleted; $root is gone"
}

try {
    New-Item -ItemType Directory -Force $scratch | Out-Null
    Copy-Item $repoExe $exe
    Copy-Item $eatSource $eatExe
    Copy-Item $fillSource $fillExe
    Remove-Item Env:HEADROOM_TEST_MEMORY, Env:HEADROOM_TEST_DISK, Env:HEADROOM_TEST_MEMORY_SHIFT -ErrorAction SilentlyContinue
    if ($wantMemory) { RunMemory }
    if ($wantFast) { UseFastNumbers; RunMemory 'memory-fast' }
    if ($wantDisk) { RunDisk } elseif ($Rehearse -and $Only -ne 'memory') { Say '== disk: no rehearsal (it needs the virtual disk)' }
} catch {
    # An error that ends the try block skips every check after it: that is a failure, not a pass.
    Say "  FAIL  the script stopped before its end: $_ (line $($_.InvocationInfo.ScriptLineNumber))"
    $fail++
} finally {
    # A daemon that still answers is asked to stop, which restores and resumes everything; whatever
    # of this script's is left after that is ended, a guard is given its moment, and the disk goes.
    foreach ($name in @('memory', 'memory-fast', 'disk')) {
        $env:HEADROOM_PIPE = "\\.\pipe\headroom-pressure-$name-$PID"
        if (Test-Path $exe) { try { if ((Status).ok) { & $exe daemon --stop 2>&1 | Out-Null; Start-Sleep -Milliseconds 800 } } catch { } }
    }
    foreach ($proc in $started) { if ($proc -and -not $proc.HasExited) { Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue } }
    Start-Sleep -Milliseconds 1000
    Get-CimInstance Win32_Process | Where-Object { "$($_.ExecutablePath)" -like "$scratch\*" } | ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
    foreach ($id in @($bucketPids.Keys)) {
        $proc = Get-Process -Id $id -ErrorAction SilentlyContinue
        if ($proc -and $proc.ProcessName -eq [IO.Path]::GetFileNameWithoutExtension($bucketPids[$id]) -and $proc.StartTime -ge $scriptStart) { Stop-Process -Id $id -Force -ErrorAction SilentlyContinue }
    }
    if ($diskTouched -and (Test-Path $vhd)) {
        Start-Sleep -Milliseconds 500
        if (RemoveDisk 'final') { Say '  the virtual disk was removed in the cleanup' } else { Say "  THE DISK FILE IS STILL THERE: $vhd. Detach it in Disk Management (or: diskpart, select vdisk file=`"$vhd`", detach vdisk) and delete the file." }
    }
}
Start-Sleep -Milliseconds 500
$left = @(Get-CimInstance Win32_Process | Where-Object { "$($_.ExecutablePath)" -like "$scratch\*" })
Expect ($left.Count -eq 0) 'nothing of the test is left running'
if ($fail -eq 0 -and $notJudged -eq 0) { Remove-Item -Recurse -Force $scratch -ErrorAction SilentlyContinue } else { Say "  kept for inspection: $scratch" }
Say "== $fail failure(s)$(if ($notJudged) { "; $notJudged phase(s) not run or not judged" })"
if ($fail) { exit $fail }
if ($notJudged) { exit 3 }
exit 0
