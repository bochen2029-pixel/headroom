# tests/fleet.ps1 — the product end to end on a realistic load: a fleet of stand-in harness
# sessions, each making "tool calls" that run real MSVC compiles of this repo's sources, measured
# unmanaged and under `headroom daemon --act` at level 0 (priority only) and level 2 (the fence).
#
# What it asks: does stage 1b help foreground work against the load it was built for, what does
# the fence add over demotion, what does each cost the fleet, and how much of the fleet runs
# un-demoted because a new tool shell is only seen at the next one-second snapshot (D40)?
#
#   Stand-in session i: a copy of cmd.exe at <scratch>\claude-code\9.9.9\s<i>\claude.exe, so the
#   harness rule matches it (D18). It loops; each turn starts a NEW shell (the tool call) that
#   sets up the compiler environment (vcvars64, as this repo's build.bat does) and compiles.
#     -Workload long   each call compiles every src\*.cpp with /MP<Mp>   (a build)
#     -Workload short  each call compiles one file, src\classify.cpp     (many short calls)
#   Sessions start through a cmd that exits at once, so no real session is their ancestor, and
#   the daemon is scoped to them (--act-only-under): nothing else on the machine is acted on.
#
#   Phases, each -Seconds long after a settle: idle, unmanaged, level 0, level 2, level 2,
#   level 0, unmanaged, idle. Mirrored, so warm-up and drift do not favor one configuration.
#   The daemon is killed before the second unmanaged phase: its guard restores under load.
#   Per phase: the probe (timer and UI wakeups, a 55 ms piece of work), the machine's load,
#   translation units compiled (object files written), and the priority class of the fleet's
#   live cl.exe processes sampled every 200 ms (the share still at Normal is the exposure).
#
# NEEDS GO-AHEAD (load): it saturates the CPU for about 6 x Seconds, with compiler-sized memory
# and disk use on C: (objects go to %TEMP% and are deleted; refuses under 30 GiB free). It acts
# only on what it starts. The daemon runs at High priority, as in production, with --no-away so
# the fence holds while nobody is at the keyboard.
#
#   -FastEnv: the compiler environment is captured once and each call loads it at once, so the
#   compiler starts within milliseconds of its shell. With vcvars64 in every call (the default,
#   and what this repo's build.bat does) the shell lives a second or two before the compiler
#   starts, by which time the daemon has demoted it and the compiler inherits: the mechanics run
#   of 2026-12-02 found no cl.exe at Normal at all. -FastEnv is the worst case for the one-second
#   snapshot: work that starts the instant its shell does.
#
#   pwsh -NoProfile -File tests/fleet.ps1 [-Workload long|short] [-FastEnv] [-Sessions N] [-Mp 4] [-Seconds 30] [-Log <file>] [-Plan]
param([ValidateSet('long', 'short')][string]$Workload = 'long', [int]$Sessions = 0, [int]$Mp = 4, [int]$Seconds = 30, [int]$Settle = 6,
      [int]$WorkIters = 20000000, [int]$MaxBusyPct = 30, [string]$Log = "$PSScriptRoot\..\docs\runs\fleet.txt", [switch]$FastEnv, [switch]$Plan)

$ErrorActionPreference = 'Continue'
if ($Seconds -lt 10 -or $Seconds -gt 120) { Write-Error 'fleet: -Seconds must be from 10 to 120'; exit 1 }
if ($Sessions -eq 0) { $Sessions = if ($Workload -eq 'long') { 6 } else { 16 } }
if ($Sessions -lt 1 -or $Sessions -gt 32 -or $Mp -lt 1 -or $Mp -gt 16) { Write-Error 'fleet: -Sessions 1 to 32, -Mp 1 to 16'; exit 1 }
$repo = (Resolve-Path "$PSScriptRoot\..").Path
$repoExe = Join-Path $repo 'headroom.exe'
$probe = Join-Path $repo 'build\tests\probe.exe'
$phaseNames = @('idle', 'unmanaged', 'level 0', 'level 2', 'level 2', 'level 0', 'unmanaged', 'idle')
if ($Plan) {
    "fleet: $Sessions stand-in sessions, workload '$Workload' ($(if ($Workload -eq 'long') { "every src\*.cpp with /MP$Mp per call" } else { 'one file per call' })); phases: $($phaseNames -join ', '); $Seconds s each after a $Settle s settle, about $([math]::Ceiling(($phaseNames.Count * ($Seconds + $Settle) + 30) / 60)) min"
    exit 0
}

$vcv = 'C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat'
if (-not (Test-Path $vcv)) { Write-Error "fleet: $vcv not found"; exit 1 }
$scratch = Join-Path ([IO.Path]::GetTempPath()).TrimEnd('\') ("headroom-fleet-" + $PID)
if ($scratch -match '\s' -or $repo -match '\s') { Write-Error 'fleet: the scratch and repo paths must have no spaces'; exit 1 }
function Say([string]$s) { Add-Content -Path $Log -Value $s; Write-Output $s }
function Busy([int]$n) { [math]::Round(((Get-Counter '\Processor(_Total)\% Processor Time' -SampleInterval 1 -MaxSamples $n).CounterSamples.CookedValue | Measure-Object -Average).Average, 1) }
Set-Content -Path $Log -Value "# headroom fleet test, $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss'); $Sessions stand-in sessions, workload '$Workload'$(if ($Workload -eq 'long') { ", /MP$Mp" })$(if ($FastEnv) { ', the compiler environment preloaded (-FastEnv)' } else { ', vcvars64 in every call' }); $Seconds s per phase; work $WorkIters steps"

$busyBefore = Busy 3
$freeC = [math]::Round((Get-Volume -DriveLetter C).SizeRemaining / 1GB, 1)
$flag = Test-Path (Join-Path $env:TEMP 'QUIET_BOX.flag')
Say "  before: the machine is $busyBefore% busy (limit $MaxBusyPct%); C: has $freeC GiB free; QUIET_BOX.flag $(if ($flag) { 'PRESENT' } else { 'absent' })"
if ($flag) { Say '  not run: a quiet box was asked for (QUIET_BOX.flag)'; exit 3 }
if ($busyBefore -gt $MaxBusyPct) { Say '  not run: the machine is not quiet enough for a baseline'; exit 3 }
if ($freeC -lt 30) { Say '  not run: under 30 GiB free on C:'; exit 3 }

New-Item -ItemType Directory -Force $scratch, (Join-Path $scratch 'obj') | Out-Null
$env:HEADROOM_STATE = Join-Path $scratch 'state'
$env:HEADROOM_PIPE = '\\.\pipe\headroom-fleet-' + $PID
$exe = Join-Path $scratch 'headroom.exe'
Copy-Item $repoExe $exe
$stopFlag = Join-Path $scratch 'stop.flag'
$sources = if ($Workload -eq 'long') { "$repo\src\*.cpp /MP$Mp" } else { "$repo\src\classify.cpp" }
$compileCmd = Join-Path $scratch 'compile_once.cmd'
$sessionCmd = Join-Path $scratch 'session.cmd'
$envLine = "call `"$vcv`" >nul 2>nul"
if ($FastEnv) {
    # The environment vcvars64 leaves, written as one `set` per line and loaded in milliseconds.
    $envCmd = Join-Path $scratch 'env.cmd'
    $captured = @(& "$env:SystemRoot\System32\cmd.exe" /c "set VSCMD_SKIP_SENDTELEMETRY=1& call `"$vcv`" >nul 2>nul & set")
    $setLines = @($captured | Where-Object { $_ -match '^[A-Za-z_][^=]*=' -and $_ -notmatch '[%&|<>^]' } | ForEach-Object { 'set "' + $_ + '"' })
    Set-Content -Path $envCmd -Encoding ascii -Value (@('@echo off') + $setLines)
    $envLine = "call $envCmd"
    Say "  -FastEnv: $($setLines.Count) variables captured; each call loads them instead of running vcvars64"
}
Set-Content -Path $compileCmd -Encoding ascii -Value @(
    '@echo off',
    'rem one tool call: %1 = session, %2 = call number',
    'set VSCMD_SKIP_SENDTELEMETRY=1',
    $envLine,
    "mkdir $scratch\obj\s%1\%2 2>nul",
    "cl /nologo /c /std:c++20 /O2 /W4 /permissive- /EHsc /utf-8 /MT /DUNICODE /D_UNICODE /D_CRT_SECURE_NO_WARNINGS /I$repo\src /Fo$scratch\obj\s%1\%2\ $sources >nul 2>nul")
Set-Content -Path $sessionCmd -Encoding ascii -Value @(
    '@echo off',
    'set n=0',
    ':again',
    "if exist $stopFlag exit /b 0",
    'set /a n+=1',
    "`"%ComSpec%`" /c $compileCmd %1 %n%",
    'goto again')

$rows = [System.Collections.Generic.List[object]]::new()
$daemon = $null
$standInPids = @()
function Phase([string]$name) {
    Start-Sleep -Seconds $Settle
    $stopSampler = Join-Path $scratch ("sampler-" + $rows.Count + ".stop")
    $sampler = Start-ThreadJob -ArgumentList $stopSampler -ScriptBlock {
        param($stopFile)
        $atNormal = 0; $atBelow = 0; $atOther = 0; $onFence = 0; $rounds = 0
        while (-not (Test-Path $stopFile)) {
            foreach ($proc in @(Get-Process cl -ErrorAction SilentlyContinue)) {
                try {
                    $cls = "$($proc.PriorityClass)"
                    if ($cls -eq 'Normal') { $atNormal++ } elseif ($cls -eq 'BelowNormal') { $atBelow++ } else { $atOther++ }
                    if ([int64]$proc.ProcessorAffinity -eq 0xFFF0) { $onFence++ }
                } catch { }   # it exited between the listing and the read
            }
            $rounds++
            Start-Sleep -Milliseconds 200
        }
        [pscustomobject]@{ normal = $atNormal; below = $atBelow; other = $atOther; fence = $onFence; rounds = $rounds }
    }
    $t0 = Get-Date
    $sum = & $probe --seconds $Seconds --json --work-iters $WorkIters 2>$null | Where-Object { $_ -like '{"probe"*' } | Select-Object -Last 1 | ConvertFrom-Json
    $t1 = Get-Date
    Set-Content -Path $stopSampler -Value 'stop'
    $tally = Receive-Job -Job $sampler -Wait -AutoRemoveJob
    $objs = @(Get-ChildItem -Recurse -File -Filter '*.obj' (Join-Path $scratch 'obj') -ErrorAction SilentlyContinue | Where-Object { $_.LastWriteTime -ge $t0 -and $_.LastWriteTime -le $t1 }).Count
    $stat = $null
    if ($script:daemon -and -not $script:daemon.HasExited) { $stat = & $exe status --json 2>$null | ConvertFrom-Json }
    $seen = $tally.normal + $tally.below + $tally.other
    $row = [pscustomobject]@{
        name = $name; sched = $sum.sched_ms; ui = $sum.ui_ms; work = $sum.work_ms; busy = $sum.cpu_busy_pct
        tuPerMin = [math]::Round(60.0 * $objs / [math]::Max(1, ($t1 - $t0).TotalSeconds), 1)
        normalPct = if ($seen) { [math]::Round(100.0 * $tally.normal / $seen, 1) } else { $null }
        fencePct = if ($seen) { [math]::Round(100.0 * $tally.fence / $seen, 1) } else { $null }
        clAvg = if ($tally.rounds) { [math]::Round($seen / $tally.rounds, 1) } else { 0 }
        demoted = if ($stat) { $stat.demoted } else { $null }; fenceMask = if ($stat) { $stat.fence } else { '' }
    }
    $script:rows.Add($row)
    Say ("  {0,-10} work p50 {1,6:N1} p95 {2,6:N1} max {3,6:N1} ms | timer p95 {4,5:N2} ui p95 {5,5:N2} ms | busy {6,3}% | {7,6:N1} TU/min | cl.exe live {8,4:N1}, at Normal {9,5}%, on the fence {10,5}% | demoted {11,3} {12}" -f
        $name, $row.work.p50, $row.work.p95, $row.work.max, $row.sched.p95, $row.ui.p95, $row.busy, $row.tuPerMin, $row.clAvg,
        $(if ($null -ne $row.normalPct) { $row.normalPct } else { '-' }), $(if ($null -ne $row.fencePct) { $row.fencePct } else { '-' }),
        $(if ($null -ne $row.demoted) { $row.demoted } else { '-' }), $row.fenceMask)
}

try {
    Phase 'idle'

    for ($i = 1; $i -le $Sessions; $i++) {
        $dir = Join-Path $scratch "claude-code\9.9.9\s$i"
        New-Item -ItemType Directory -Force $dir | Out-Null
        Copy-Item "$env:SystemRoot\System32\cmd.exe" (Join-Path $dir 'claude.exe')
        Start-Process -FilePath "$env:SystemRoot\System32\cmd.exe" -ArgumentList "/c start `"`" /b $dir\claude.exe /c $sessionCmd $i" -WindowStyle Hidden
    }
    Start-Sleep -Seconds 2
    $standIns = @(Get-CimInstance Win32_Process | Where-Object { $_.ExecutablePath -like "$scratch\claude-code\*\claude.exe" })
    $standInPids = @($standIns | ForEach-Object { [int]$_.ProcessId })
    Say "  $($standInPids.Count) of $Sessions stand-in sessions run"
    if ($standInPids.Count -ne $Sessions) { throw 'the stand-in sessions did not all start' }

    Phase 'unmanaged'

    $daemon = Start-Process -FilePath $exe -ArgumentList "daemon --seconds 900 --no-away --level 0 --act --act-only-under $($standInPids -join ',')" -PassThru -NoNewWindow -RedirectStandardError (Join-Path $scratch 'daemon.txt')
    $null = $daemon.Handle
    Start-Sleep -Seconds 1
    Phase 'level 0'
    & $exe level 2 | Out-Null
    Phase 'level 2'
    Phase 'level 2'
    & $exe level 0 | Out-Null
    Phase 'level 0'

    # The daemon dies under load; its guard puts every demoted process back.
    $demotedAtKill = (& $exe status --json 2>$null | ConvertFrom-Json).demoted
    Stop-Process -Id $daemon.Id -Force
    Start-Sleep -Seconds 2
    $events = @(Get-Content (Join-Path $env:HEADROOM_STATE 'log.jsonl') -ErrorAction SilentlyContinue | ForEach-Object { try { $_ | ConvertFrom-Json } catch { } })
    $guardRestore = $events | Where-Object event -eq 'guard_restore' | Select-Object -Last 1
    Say "  daemon killed with $demotedAtKill processes demoted; the guard's record: $($guardRestore.processes) listed, $($guardRestore.processes_back) put back (the rest had exited)"
    Phase 'unmanaged'

    Set-Content -Path $stopFlag -Value 'stop'
    foreach ($id in $standInPids) { & taskkill.exe /T /F /PID $id 2>$null | Out-Null }
    Start-Sleep -Seconds 3
    Phase 'idle'
} finally {
    Set-Content -Path $stopFlag -Value 'stop' -ErrorAction SilentlyContinue
    if ($daemon -and -not $daemon.HasExited) { Stop-Process -Id $daemon.Id -Force -ErrorAction SilentlyContinue }
    foreach ($id in $standInPids) { & taskkill.exe /T /F /PID $id 2>$null | Out-Null }
    Get-CimInstance Win32_Process | Where-Object { $_.ExecutablePath -like "$scratch\*" -or ($_.Name -in @('cl.exe', 'cmd.exe') -and "$($_.CommandLine)" -like "*$scratch*") } |
        ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
}

# By configuration: the two runs of each, against the first idle phase.
$base = $rows | Where-Object name -eq 'idle' | Select-Object -First 1
$unmanaged = @($rows | Where-Object name -eq 'unmanaged')
$tuUnmanaged = ($unmanaged | Measure-Object -Property tuPerMin -Average).Average
Say "== by configuration (two runs each) against idle (work p50 $($base.work.p50) ms, p95 $($base.work.p95) ms)"
foreach ($cfg in @('unmanaged', 'level 0', 'level 2')) {
    $mine = @($rows | Where-Object name -eq $cfg)
    if (-not $mine.Count) { continue }
    $p50 = ($mine | ForEach-Object { $_.work.p50 } | Measure-Object -Average).Average
    $p95 = ($mine | ForEach-Object { $_.work.p95 } | Measure-Object -Average).Average
    $tu = ($mine | Measure-Object -Property tuPerMin -Average).Average
    $np = ($mine | Where-Object { $null -ne $_.normalPct } | Measure-Object -Property normalPct -Average).Average
    Say ("  {0,-10} work p50 {1,6:N1} ms (x{2,4:N2}), p95 {3,6:N1} ms (x{4,4:N2}) [runs: p50 {5}; p95 {6}] | fleet {7,6:N1} TU/min ({8,3:N0}% of unmanaged) | cl.exe at Normal {9,4:N1}%" -f
        $cfg, $p50, ($p50 / $base.work.p50), $p95, ($p95 / $base.work.p95),
        (($mine | ForEach-Object { '{0:N1}' -f $_.work.p50 }) -join ' / '), (($mine | ForEach-Object { '{0:N1}' -f $_.work.p95 }) -join ' / '),
        $tu, $(if ($tuUnmanaged) { 100.0 * $tu / $tuUnmanaged } else { 0 }), $np)
}
$json = @($rows | ForEach-Object { '{{"name":"{0}","work_p50":{1},"work_p95":{2},"work_max":{3},"sched_p95":{4},"ui_p95":{5},"busy":{6},"tu_per_min":{7},"cl_normal_pct":{8}}}' -f $_.name, $_.work.p50, $_.work.p95, $_.work.max, $_.sched.p95, $_.ui.p95, $_.busy, $_.tuPerMin, $(if ($null -ne $_.normalPct) { $_.normalPct } else { 'null' }) }) -join ','
Say ('{"test":"fleet","workload":"' + $Workload + '","fast_env":' + $(if ($FastEnv) { 'true' } else { 'false' }) + ',"sessions":' + $Sessions + ',"mp":' + $Mp + ',"seconds":' + $Seconds + ',"phases":[' + $json + ']}')
Get-Content (Join-Path $scratch 'daemon.txt') -ErrorAction SilentlyContinue | ForEach-Object { Say "  daemon: $_" }
Start-Sleep -Seconds 2
Remove-Item -Recurse -Force $scratch -ErrorAction SilentlyContinue
if (Test-Path $scratch) { Start-Sleep -Seconds 3; Remove-Item -Recurse -Force $scratch -ErrorAction SilentlyContinue }
Say ("  after: the machine is {0}% busy; the scratch folder is {1}" -f (Busy 2), $(if (Test-Path $scratch) { 'STILL THERE' } else { 'gone' }))
