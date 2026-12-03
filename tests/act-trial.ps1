# tests/act-trial.ps1 — stage 1b on the real machine: `headroom daemon --act`, unscoped, for a
# bounded time, supervised, with every process it touched checked afterwards.
#
# NEEDS THE OPERATOR'S GO-AHEAD FOR EACH RUN (D42, spikes/README.md), and the machine's other users told
# before and after. It demotes, per process, what the classifier calls heavy on the live machine:
# every Claude Code session's tool processes and MCP servers (D40), and any heavy background tree
# no rule names (D41). The sessions themselves, the foreground and audio families and everything
# never-touch are left alone, as in production. Away mode is on, as in production: while the user
# is away the fence is at level 0 and only the priorities are lowered.
#
#   1. Before: every process's priority class and affinity, keyed by PID and start time.
#   2. A daemon from a COPY of headroom.exe (so the repo's can be rebuilt meanwhile), on its own
#      state folder and pipe, at Normal priority, with --act, ending by itself after -Seconds.
#   3. Every 2 s the journal is read (it holds each demoted process's original settings); every
#      -SampleS seconds one line: how many are demoted, away or not, the log's counts, the
#      machine's load and the daemon's own CPU.
#   4. After the daemon's clean exit: every process the journal ever listed that is still running
#      must have its original class, affinity, I/O and memory priority back; every process that
#      ran before and after must have the class and affinity it had before.
# Bounded three ways: the daemon's own --seconds; its guard, if it dies; and this script, which
# kills it (the guard then restores) if it overruns by a minute.
#
#   pwsh -NoProfile -File tests/act-trial.ps1 -Preview      what it would act on now; changes nothing
#   pwsh -NoProfile -File tests/act-trial.ps1 [-Seconds 600] [-SampleS 30] [-Log <file>]
param([int]$Seconds = 600, [int]$SampleS = 30, [string]$Log = "$PSScriptRoot\..\docs\runs\act-trial.txt", [switch]$Preview)

$ErrorActionPreference = 'Continue'
if ($Seconds -lt 30 -or $Seconds -gt 900) { Write-Error 'act-trial: -Seconds must be from 30 to 900'; exit 1 }
$repoExe = (Resolve-Path "$PSScriptRoot\..\headroom.exe").Path
function Hex($v) { '0x{0:X}' -f [int64]$v }
function Busy() { [math]::Round((Get-Counter '\Processor(_Total)\% Processor Time' -SampleInterval 1 -MaxSamples 1).CounterSamples.CookedValue, 0) }

if ($Preview) {
    # The classifier's view for 6 s, then every process in each heavy tree, counted by image.
    $lines = @(& $repoExe observe --seconds 6 --summary-s 5 --verbose 2>&1 | ForEach-Object { "$_" })
    $lines | Where-Object { $_ -match 'foreground:|audio:|\+ heavy|busy;' } | ForEach-Object { "  $_" }
    $all = @(Get-CimInstance Win32_Process)
    $byId = @{}; $kids = @{}
    foreach ($p in $all) {
        $byId[[int]$p.ProcessId] = $p
        $up = [int]$p.ParentProcessId
        if (-not $kids.ContainsKey($up)) { $kids[$up] = [System.Collections.Generic.List[int]]::new() }
        $kids[$up].Add([int]$p.ProcessId)
    }
    $count = @{}
    foreach ($l in $lines) {
        if ($l -notmatch '\+ heavy\s+\S+\s+(\d+)\s') { continue }
        $seen = @{}
        $todo = [System.Collections.Generic.Queue[int]]::new()
        $todo.Enqueue([int]$Matches[1])
        while ($todo.Count) {
            $id = $todo.Dequeue()
            if ($seen.ContainsKey($id) -or -not $byId.ContainsKey($id)) { continue }
            $seen[$id] = $true
            $count[$byId[$id].Name] = 1 + [int]$count[$byId[$id].Name]
            if ($kids.ContainsKey($id)) { foreach ($c in $kids[$id]) { $todo.Enqueue($c) } }
        }
    }
    '  in those trees, by image (conhost.exe, and anything protected or never-touch, is left alone): ' +
        (($count.GetEnumerator() | Sort-Object Value -Descending | ForEach-Object { "$($_.Key) $($_.Value)" }) -join ', ')
    exit 0
}

$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$work = Join-Path ([IO.Path]::GetTempPath()) "headroom-trial-$stamp"
New-Item -ItemType Directory -Force $work | Out-Null
$exe = Join-Path $work 'headroom.exe'
Copy-Item $repoExe $exe
$env:HEADROOM_STATE = Join-Path $work 'state'
$env:HEADROOM_PIPE = '\\.\pipe\headroom-trial-' + $PID
$journal = Join-Path $env:HEADROOM_STATE 'journal.jsonl'
$logFile = Join-Path $env:HEADROOM_STATE 'log.jsonl'
function Say([string]$s) { Add-Content -Path $Log -Value $s; Write-Output $s }
$fail = 0
function Expect([bool]$ok, [string]$what) { if ($ok) { Say "  ok    $what" } else { Say "  FAIL  $what"; $script:fail++ } }
function Snap() {
    $m = @{}
    foreach ($p in @(Get-Process)) {
        try { $m["$($p.Id)|$($p.StartTime.ToFileTimeUtc())"] = [pscustomobject]@{ name = $p.ProcessName; cls = [int]$p.PriorityClass; mask = [int64]$p.ProcessorAffinity } } catch { }
    }
    return $m
}
$records = @{}   # "pid|created" -> the journal's record of a demoted process, with its originals
function Harvest() {
    foreach ($line in @(Get-Content $journal -ErrorAction SilentlyContinue)) {
        if ($line -notlike '*"kind":"process"*') { continue }
        try { $o = $line | ConvertFrom-Json } catch { continue }
        $k = "$($o.pid)|$($o.created)"
        if (-not $script:records.ContainsKey($k)) { $script:records[$k] = $o }
    }
}
function Events() { @(Get-Content $logFile -ErrorAction SilentlyContinue | ForEach-Object { try { $_ | ConvertFrom-Json } catch { } }) }

Set-Content -Path $Log -Value "# headroom stage 1b on the real machine, $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss'): daemon --act, unscoped, $Seconds s; state $env:HEADROOM_STATE"
$flag = Test-Path (Join-Path $env:TEMP 'QUIET_BOX.flag')
$before = Snap
Say "  before: $($before.Count) processes read; the machine $(Busy)% busy; QUIET_BOX.flag $(if ($flag) { 'PRESENT' } else { 'absent' })"
if ($flag) { Say '  not run: a quiet box was asked for (QUIET_BOX.flag)'; Remove-Item -Recurse -Force $work; exit 3 }

$daemon = Start-Process -FilePath $exe -ArgumentList "daemon --seconds $Seconds --no-raise --act" -PassThru -NoNewWindow -RedirectStandardError (Join-Path $work 'daemon.txt')
$null = $daemon.Handle   # keeps its exit code and CPU times readable after it ends
$t0 = Get-Date
Start-Sleep -Seconds 2
if ($daemon.HasExited) { Say "  not run: the daemon exited at once: $(Get-Content (Join-Path $work 'daemon.txt'))"; exit 2 }
Say "  daemon $($daemon.Id) from $exe"

$nextLine = 0
$maxDemoted = 0
while (-not $daemon.HasExited) {
    $el = ((Get-Date) - $t0).TotalSeconds
    if ($el -gt $Seconds + 60) {
        Say '  the daemon overran its time by a minute: killed, and its guard restores'
        Stop-Process -Id $daemon.Id -Force
        break
    }
    Harvest
    if ($el -ge $nextLine) {
        $nextLine += $SampleS
        $st = & $repoExe status --json 2>$null | ConvertFrom-Json
        $ev = Events
        $daemon.Refresh()
        $cpu = 100.0 * $daemon.TotalProcessorTime.TotalSeconds / [math]::Max(1, $el)
        if ($st.demoted -gt $maxDemoted) { $maxDemoted = $st.demoted }
        # No answer: the daemon is stopping (the last sample of the first run printed "user active").
        $mode = if (-not $st) { 'no answer    ' } elseif ($st.away) { if ($st.locked) { 'away (locked)' } else { 'away (idle)  ' } } else { 'user active  ' }
        Say ('  {0,4:N0} s  demoted now {1,3}  {2} fence {3,-6}  demotions so far {4,3}, releases {5,3}, processes recorded {6,3}  machine {7,3}% busy  daemon {8:N2}% of one core' -f
            $el, $st.demoted, $mode, $st.fence, @($ev | Where-Object event -eq 'demote').Count, @($ev | Where-Object event -eq 'release').Count, $records.Count, (Busy), $cpu)
    }
    Start-Sleep -Seconds 2
}
$daemon.WaitForExit()
$el = ((Get-Date) - $t0).TotalSeconds
Start-Sleep -Seconds 1   # the guard sees the clean journal and exits

$ev = Events
$stop = $ev | Where-Object event -eq 'daemon_stop' | Select-Object -Last 1
$daemonCpu = 100.0 * $daemon.TotalProcessorTime.TotalSeconds / [math]::Max(1, $el)
Say ("== after the daemon's exit at {0:N0} s (exit code {1}); its CPU over the run {2:N2}% of one core" -f $el, $daemon.ExitCode, $daemonCpu)
Get-Content (Join-Path $work 'daemon.txt') -ErrorAction SilentlyContinue | ForEach-Object { Say "  daemon: $_" }

# Every process the journal ever listed, if still running: all four settings back as they were.
$okCount = 0; $goneCount = 0
$bad = [System.Collections.Generic.List[string]]::new()
foreach ($r in $records.Values) {
    $p = Get-Process -Id ([int]$r.pid) -ErrorAction SilentlyContinue
    $alive = $false
    if ($p) { try { $alive = $p.StartTime.ToFileTimeUtc() -eq [int64]$r.created } catch { } }
    if (-not $alive) { $goneCount++; continue }
    $io = -1; $mem = -1
    $now = & $repoExe why ([int]$r.pid) 2>$null | Where-Object { $_ -match 'now:' } | Select-Object -First 1
    if ("$now" -match 'I/O priority (\d+), memory priority (\d+)') { $io = [int]$Matches[1]; $mem = [int]$Matches[2] }
    $diffs = @()
    if ([int]$p.PriorityClass -ne [int]$r.orig_class) { $diffs += 'class {0} (was {1})' -f (Hex ([int]$p.PriorityClass)), (Hex $r.orig_class) }
    if ([int64]$p.ProcessorAffinity -ne [int64]$r.orig_mask) { $diffs += 'affinity {0} (was {1})' -f (Hex $p.ProcessorAffinity), (Hex $r.orig_mask) }
    if ($io -ne [int]$r.orig_io) { $diffs += "I/O priority $io (was $($r.orig_io))" }
    if ($mem -ne [int]$r.orig_mem) { $diffs += "memory priority $mem (was $($r.orig_mem))" }
    if ($diffs.Count) { $bad.Add("$($p.ProcessName) $($r.pid): $($diffs -join ', ')") } else { $okCount++ }
}

# Every process that ran before and after: the class and affinity it had before.
$after = Snap
$changed = [System.Collections.Generic.List[string]]::new()
$both = 0
foreach ($k in $before.Keys) {
    if (-not $after.ContainsKey($k)) { continue }
    $both++
    $b = $before[$k]; $a = $after[$k]
    if ($a.cls -ne $b.cls -or $a.mask -ne $b.mask) {
        $changed.Add(('{0} {1}: class {2} -> {3}, affinity {4} -> {5}' -f $b.name, $k.Split('|')[0], (Hex $b.cls), (Hex $a.cls), (Hex $b.mask), (Hex $a.mask)))
    }
}

$demotes = @($ev | Where-Object event -eq 'demote')
$releases = @($ev | Where-Object event -eq 'release')
$restores = @($ev | Where-Object event -eq 'restore')
$aways = @($ev | Where-Object { $_.event -in @('away', 'back') })
$byImage = @($demotes | Group-Object image | Sort-Object Count -Descending | ForEach-Object { "$($_.Name) $($_.Count)" })
$byKind = @($demotes | Group-Object { if ("$($_.why)" -like 'behavior*') { 'by behavior' } else { 'by rule' } } | ForEach-Object { "$($_.Count) $($_.Name)" })
$partial = @($demotes | Where-Object { -not $_.took })
Say "  demotions: $($demotes.Count) ($($byKind -join ', ')), of $(@($demotes | Group-Object pid).Count) processes in $(@($demotes | Group-Object root).Count) trees; at most $maxDemoted demoted at once"
Say "  by image: $($byImage -join ', ')"
Say "  releases while running: $($releases.Count), $(@($releases | Where-Object restored).Count) with something put back; reasons: $((@($releases | Group-Object why | ForEach-Object { "$($_.Name) x$($_.Count)" })) -join '; ')"
Say "  restored at the clean exit: $($restores.Count) process(es), $(@($restores | Where-Object restored).Count) with something put back (the rest had exited or had nothing of headroom's left)"
Say "  away and back: $($aways.Count) transition(s)$(if ($aways.Count) { ': ' + (($aways | ForEach-Object { "$($_.event) $($_.fence)" }) -join ', ') })"
Expect ($null -ne $stop) 'the daemon stopped cleanly at its time and restored everything itself'
Expect ($partial.Count -eq 0) "every demotion took ($($partial.Count) partial$(if ($partial.Count) { ': ' + (($partial | ForEach-Object { "$($_.image) $($_.pid)" }) -join ', ') }))"
Expect (@($demotes | Where-Object { $_.image -in @('claude.exe', 'explorer.exe', 'dwm.exe', 'headroom.exe') }).Count -eq 0) 'no session process, shell or headroom itself was demoted'
Expect ($bad.Count -eq 0) "every demoted process still running has all four settings back ($okCount checked, $goneCount had exited)"
foreach ($x in $bad) { Say "        $x" }
Expect ($changed.Count -eq 0) "every process that ran before and after has the class and affinity it had before ($both compared)"
foreach ($x in $changed) { Say "        $x" }
Start-Sleep -Seconds 1
$left = @(Get-Process headroom -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $exe })
Expect ($left.Count -eq 0) 'nothing of the trial is left running (the daemon and its guard are gone)'
Copy-Item $logFile (Join-Path (Split-Path $Log) 'act-trial-log.jsonl') -ErrorAction SilentlyContinue
if ($fail -eq 0) { Remove-Item -Recurse -Force $work -ErrorAction SilentlyContinue } else { Say "  kept for inspection: $work" }
Say "== $fail failure(s)"
exit $fail
