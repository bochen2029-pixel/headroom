# tests/t7-levels.ps1 — T7 (what each level buys), T4b (reserve the first cores or the last), and
# stage 1's acceptance item "a 16-thread burner launched through the wrapper keeps probe p95 within
# 3x the idle baseline", in one run of twelve configurations.
#
# NEEDS GO-AHEAD (spikes/README.md): it saturates the CPU, and every session on the machine slows
# while it runs. Follow "Before a run that needs go-ahead" there first. Every load is bounded: each
# configuration lasts -Seconds (at most 60), every burner is started with a run length, and the run
# refuses to start on a machine busier than -MaxBusyPct. It acts only on what it starts: the probe,
# the burners, and a test daemon at Normal priority with --no-away on a test pipe and state folder.
# Its `finally` ends anything it started that is still running, on Ctrl+C too.
#
#   pwsh -NoProfile -File tests/t7-levels.ps1 [-Seconds 20] [-Threads 16] [-MaxBusyPct 25] [-Log <file>] [-Plan]
#   -Plan prints the configurations and the expected duration, and runs nothing.
#   -Quick runs only idle, today, levels 0 and 2, and idle again (five configurations); -WorkIters
#   sets the size of the probe's piece of work; -MemMb makes every burner thread stream through a
#   buffer of that many MB instead of spinning on arithmetic (burn --mem-mb).
param([int]$Seconds = 20, [int]$Threads = 16, [int]$MaxBusyPct = 25, [string]$Log = "$PSScriptRoot\..\docs\runs\t7-levels.txt", [int]$WorkIters = 1000000, [int]$MemMb = 0, [switch]$Quick, [switch]$Plan)

$ErrorActionPreference = 'Continue'
if ($Seconds -lt 5 -or $Seconds -gt 60) { Write-Error 't7: -Seconds must be from 5 to 60'; exit 1 }
if ($Threads -lt 1 -or $Threads -gt 64) { Write-Error 't7: -Threads must be from 1 to 64'; exit 1 }
$H = (Resolve-Path "$PSScriptRoot\..\headroom.exe").Path
$probe = (Resolve-Path "$PSScriptRoot\..\build\tests\probe.exe").Path
$burn = (Resolve-Path "$PSScriptRoot\..\build\tests\burn.exe").Path
$settle = 2
# A plain hashtable: an [ordered] one indexed with an integer is read by POSITION, not key, which
# with -Quick's levels 0 and 2 read past the end (caught by -Plan printing "mask 0x").
$maskOf = @{ 0 = 0xFFFF; 1 = 0xFFFC; 2 = 0xFFF0; 3 = 0xFFC0; 4 = 0xFF00 }   # the daemon's fence: the first cores kept for the user (D38)
$levelList = if ($Quick) { @(0, 2) } else { @(0, 1, 2, 3, 4) }
$t4b = [ordered]@{ 'level 1, last core reserved' = 0x3FFF; 'level 1, first core reserved' = 0xFFFC; 'level 2, last cores reserved' = 0x0FFF; 'level 2, first cores reserved' = 0xFFF0 }
if ($Quick) { $t4b = [ordered]@{} }
$configList = @('idle (the baseline)', "today: $Threads threads at Normal, no fence") +
    @($levelList | ForEach-Object { "headroom level ${_}: $Threads threads through the wrapper, mask 0x{0:X}" -f $maskOf[$_] }) +
    @($t4b.Keys | ForEach-Object { "T4b ${_}: $Threads threads at Below Normal, mask 0x{0:X}" -f $t4b[$_] }) + @('idle again')
$expected = $configList.Count * ($Seconds + $settle + 2) + 20
if ($Plan) {
    "t7: $($configList.Count) configurations of $Seconds s each, about $([math]::Ceiling($expected / 60)) min in all:"
    $configList | ForEach-Object { "  $_" }
    exit 0
}

$scratch = Join-Path ([IO.Path]::GetTempPath()) ("headroom-t7-" + $PID)
New-Item -ItemType Directory -Force $scratch | Out-Null
$env:HEADROOM_STATE = Join-Path $scratch 'state'
$env:HEADROOM_PIPE = '\\.\pipe\headroom-t7-' + $PID
$memArg = if ($MemMb -gt 0) { " --mem-mb $MemMb" } else { '' }
Set-Content -Path $Log -Value "# headroom T7 / T4b, $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss'); $Threads threads$(if ($MemMb -gt 0) { " streaming $MemMb MB each" } else { ' of arithmetic' }); $Seconds s per configuration; work $WorkIters steps every 100 ms"
function Say([string]$s) { Add-Content -Path $Log -Value $s; Write-Output $s }
function Hex($v) { '0x{0:X}' -f [int64]$v }
function Busy([int]$n) { [math]::Round(((Get-Counter '\Processor(_Total)\% Processor Time' -SampleInterval 1 -MaxSamples $n).CounterSamples.CookedValue | Measure-Object -Average).Average, 1) }

$busyBefore = Busy 3
Say "  before: the machine is $busyBefore% busy (limit $MaxBusyPct%); QUIET_BOX.flag $(if (Test-Path (Join-Path $env:TEMP 'QUIET_BOX.flag')) { 'present' } else { 'absent' })"
if ($busyBefore -gt $MaxBusyPct) {
    Say "  not run: the machine is not quiet enough for a baseline that means anything"
    Remove-Item -Recurse -Force $scratch -ErrorAction SilentlyContinue
    exit 3
}

$results = [System.Collections.Generic.List[object]]::new()
$started = [System.Collections.Generic.List[object]]::new()   # every process this script starts
function Probe([string]$name, [string]$note) {
    # --work: the wakeup probes alone could not tell "today" from the bucket (first run, lab notebook);
    # -WorkIters sets the size of the piece of work (a burst shorter than a quantum is protected
    # by the wakeup boost whatever the load, second run).
    $lines = & $probe --seconds $Seconds --json --work-iters $WorkIters 2>$null
    $sum = $lines | Where-Object { $_ -like '{"probe"*' } | Select-Object -Last 1 | ConvertFrom-Json
    $res = [pscustomobject]@{ name = $name; note = $note; busy = $sum.cpu_busy_pct; sched = $sum.sched_ms; ui = $sum.ui_ms; work = $sum.work_ms }
    $script:results.Add($res)
    Say ("  {0,-30} sched p95 {1,5:N2} max {2,5:N2} | ui p95 {3,5:N2} max {4,5:N2} | work p50 {5,6:N2} p95 {6,6:N2} max {7,6:N2} ms | busy {8,3}% {9}" -f $name, $res.sched.p95, $res.sched.max, $res.ui.p95, $res.ui.max, $res.work.p50, $res.work.p95, $res.work.max, $res.busy, $note)
}
function BurnAlone([string]$prio, [int64]$mask) {
    $burnArgs = "--threads $Threads --seconds $($Seconds + $settle + 3) --priority $prio" + $(if ($mask) { ' --affinity 0x{0:X}' -f $mask } else { '' }) + $memArg
    $proc = Start-Process -FilePath $burn -ArgumentList $burnArgs -PassThru -WindowStyle Hidden -RedirectStandardOutput (Join-Path $scratch "burn-$($started.Count).txt")
    $script:started.Add($proc)
    return $proc
}

try {
    Say "== T7: what each level buys"
    Probe 'idle' 'the baseline'
    Start-Sleep $settle

    $alone = BurnAlone 'normal' 0
    Start-Sleep 1
    Probe 'today: Normal, no fence' "(burner pid $($alone.Id))"
    $alone.WaitForExit(($Seconds + 10) * 1000) | Out-Null
    Start-Sleep $settle

    $levelSeconds = $levelList.Count * ($Seconds + $settle + 2) + 10
    $daemon = Start-Process -FilePath $H -ArgumentList "daemon --seconds $($levelSeconds + 15) --no-raise --no-away --level 0" -PassThru -NoNewWindow -RedirectStandardError (Join-Path $scratch 'daemon.txt')
    $started.Add($daemon)
    Start-Sleep 2
    $wrapper = Start-Process -FilePath $H -ArgumentList ('run -- "' + $burn + '" --threads ' + $Threads + ' --seconds ' + $levelSeconds + $memArg) -PassThru -NoNewWindow -RedirectStandardOutput (Join-Path $scratch 'burn-wrapped.txt') -RedirectStandardError (Join-Path $scratch 'run.txt')
    $started.Add($wrapper)
    Start-Sleep 2
    $st = & $H status --json | ConvertFrom-Json
    $burner = Get-CimInstance Win32_Process -Filter "ParentProcessId=$($wrapper.Id)" | Where-Object Name -eq 'burn.exe' | Select-Object -First 1
    $wrapped = $null
    if (-not $burner -or $st.trees.Count -ne 1) {
        Say "  the wrapped burner was not adopted: $(Get-Content (Join-Path $scratch 'run.txt') -ErrorAction SilentlyContinue)"
    } else {
        $wrapped = Get-Process -Id $burner.ProcessId
        $started.Add($wrapped)
        foreach ($lv in $levelList) {
            & $H level $lv | Out-Null
            Start-Sleep 1
            $wrapped.Refresh()
            $fenced = [int64]$wrapped.ProcessorAffinity -eq $maskOf[$lv] -and "$($wrapped.PriorityClass)" -eq 'BelowNormal'
            Probe "headroom level $lv" ("(burner {0} {1}{2})" -f $wrapped.PriorityClass, (Hex $wrapped.ProcessorAffinity), $(if ($fenced) { '' } else { ', NOT the expected fence' }))
            Start-Sleep 1
        }
    }
    foreach ($proc in @($wrapped, $wrapper)) { if ($proc -and -not $proc.HasExited) { Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue } }
    $daemon.WaitForExit(($levelSeconds + 30) * 1000) | Out-Null
    Start-Sleep $settle

    if ($t4b.Count) { Say "== T4b: the first cores or the last" }
    foreach ($name in $t4b.Keys) {
        $alone = BurnAlone 'below_normal' $t4b[$name]
        Start-Sleep 1
        Probe $name ("(mask {0})" -f (Hex $t4b[$name]))
        $alone.WaitForExit(($Seconds + 10) * 1000) | Out-Null
        Start-Sleep $settle
    }
    Probe 'idle again' 'back to the baseline?'
} finally {
    foreach ($proc in $started) { if ($proc -and -not $proc.HasExited) { Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue } }
    Get-CimInstance Win32_Process -Filter "Name='burn.exe'" | Where-Object { $_.ExecutablePath -eq $burn } | ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
}

$base = $results | Where-Object name -eq 'idle' | Select-Object -First 1
function Within3([object]$r) { $r.sched.p95 -le 3 * $base.sched.p95 -and $r.ui.p95 -le 3 * $base.ui.p95 -and $r.work.p95 -le 3 * $base.work.p95 }
if ($base) {
    Say "== against the baseline (idle p95: sched $($base.sched.p95) ms, ui $($base.ui.p95) ms, work $($base.work.p95) ms)"
    foreach ($res in $results) {
        $xs = if ($base.sched.p95 -gt 0) { $res.sched.p95 / $base.sched.p95 } else { 0 }
        $xu = if ($base.ui.p95 -gt 0) { $res.ui.p95 / $base.ui.p95 } else { 0 }
        $xw = if ($base.work.p95 -gt 0) { $res.work.p95 / $base.work.p95 } else { 0 }
        Say ("  {0,-30} sched p95 x{1,5:N2}   ui p95 x{2,5:N2}   work p95 x{3,5:N2}   busy {4,3}%" -f $res.name, $xs, $xu, $xw, $res.busy)
    }
    $today = $results | Where-Object name -like 'today*' | Select-Object -First 1
    if ($today) {
        Say ("  the measure discriminates: 'today' is {0} 3x the baseline" -f $(if (Within3 $today) { 'WITHIN (so a pass below proves little)' } else { 'beyond' }))
    }
    $l2 = $results | Where-Object name -eq 'headroom level 2' | Select-Object -First 1
    if ($l2) {
        Say ("  acceptance (stage 1): at level 2, through the wrapper, probe p95 within 3x the idle baseline: {0}" -f $(if (Within3 $l2) { 'MET' } else { 'NOT MET' }))
    }
    $levels = @($results | Where-Object name -like 'headroom level *')
    if ($levels.Count -eq 5) {
        $allAbove = @($levels | Where-Object { -not (Within3 $_) }).Count -eq 5
        Say ("  falsifier (stage 1): p95 above 3x the baseline at every level from 0 to 4: {0}" -f $(if ($allAbove) { 'YES - the design is wrong' } else { 'no' }))
    }
}
$json = @($results | ForEach-Object { '{{"name":"{0}","busy":{1},"sched_p95":{2},"sched_max":{3},"ui_p95":{4},"ui_max":{5},"work_p50":{6},"work_p95":{7},"work_max":{8}}}' -f $_.name, $_.busy, $_.sched.p95, $_.sched.max, $_.ui.p95, $_.ui.max, $_.work.p50, $_.work.p95, $_.work.max }) -join ','
Say ('{"test":"t7-levels","threads":' + $Threads + ',"seconds":' + $Seconds + ',"configs":[' + $json + ']}')
Get-Content (Join-Path $scratch 'daemon.txt') -ErrorAction SilentlyContinue | ForEach-Object { Say "  daemon: $_" }
Remove-Item -Recurse -Force $scratch -ErrorAction SilentlyContinue
Say "  after: the machine is $(Busy 2)% busy"
