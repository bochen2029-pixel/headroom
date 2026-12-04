# tests/act.ps1 — stage 1b on stand-ins: the daemon with --act, scoped to two process trees this
# script starts, never the operator's real sessions.
#
#   1. A stand-in harness session: a copy of cmd.exe at ...\claude-code\9.9.9\standin\claude.exe,
#      so the harness rule matches it (D18, D40). It runs a 2-thread burner, then a small spawn
#      storm. Its tools must be demoted per process (Below Normal, low I/O, low memory, the fence);
#      the session process itself must not be.
#   2. A heavy tree no rule names: a copy of cmd.exe elsewhere running a 3-thread burner for 8 s
#      that then idles, alive, for 25 s. With --behavior-busy-min 0 the behavior rule takes it,
#      and releases it once it has been calm for 15 s.
#   3. The daemon killed while the stand-in session's burner is demoted: the guard puts it back.
# Both stand-ins start through a cmd that exits at once, so their parent link is broken (the
# snapshot validates parents): no real session is their ancestor, and only the stand-in is "under
# the harness rule". The daemon's scope is the two stand-ins; the log must name nothing else.
#
# QUIET in effect: 2 + 3 burner threads, demoted within a second or two, for under a minute; every
# process acted on is this script's own. Test pipe and state folder; the daemon at Normal priority.
#   pwsh -NoProfile -File tests/act.ps1 [-Log <file>]
param([string]$Log = "$PSScriptRoot\..\docs\runs\act.txt")

$ErrorActionPreference = 'Continue'
$H = (Resolve-Path "$PSScriptRoot\..\headroom.exe").Path
$burn = (Resolve-Path "$PSScriptRoot\..\build\tests\burn.exe").Path
$spawnExe = (Resolve-Path "$PSScriptRoot\..\build\tests\spawn.exe").Path
$scratch = Join-Path ([IO.Path]::GetTempPath()) ("headroom-act-" + $PID)
New-Item -ItemType Directory -Force (Join-Path $scratch 'claude-code\9.9.9\standin'), (Join-Path $scratch 'plain') | Out-Null
$env:HEADROOM_STATE = Join-Path $scratch 'state'
$env:HEADROOM_PIPE = '\\.\pipe\headroom-act-' + $PID
# Roomy, scripted readings of memory and free space (F41): this test is not about the ladder, and on
# a machine short of memory the test daemon's own ladder would hold the test's commands at its gate.
New-Item -ItemType Directory -Force $scratch | Out-Null
$env:HEADROOM_TEST_MEMORY = Join-Path $scratch 'memory-roomy.txt'
Set-Content -Path $env:HEADROOM_TEST_MEMORY -Value ('{0} {1} {2} {3}' -f 48GB, 30GB, 96GB, 64GB)
$env:HEADROOM_TEST_DISK = Join-Path $scratch 'disk-roomy.txt'
Set-Content -Path $env:HEADROOM_TEST_DISK -Value ('T:\ {0} {1}' -f 500GB, 1000GB)
function Say([string]$s) { Add-Content -Path $Log -Value $s; Write-Output $s }
Set-Content -Path $Log -Value "# headroom stage 1b on stand-ins, $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss'); state $env:HEADROOM_STATE"
$fail = 0
function Expect([bool]$ok, [string]$what) { if ($ok) { Say "  ok    $what" } else { Say "  FAIL  $what"; $script:fail++ } }
function Hex($v) { '0x{0:X}' -f [int64]$v }
# I/O and memory priority come from `headroom why`'s "now:" line.
function IoMem([int]$procId) {
    $line = (& $H why $procId | Where-Object { $_ -match 'now:' } | Select-Object -First 1)
    if ($line -match 'I/O priority (\d+), memory priority (\d+)') { return @([int]$Matches[1], [int]$Matches[2]) }
    return @(-1, -1)
}
function WaitFor([scriptblock]$cond, [double]$seconds) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.Elapsed.TotalSeconds -lt $seconds) { if (& $cond) { return $true }; Start-Sleep -Milliseconds 200 }
    return [bool](& $cond)
}
function ChildOf([int]$parentId, [string]$name) {
    Get-CimInstance Win32_Process -Filter "ParentProcessId=$parentId AND Name='$name'" | Select-Object -First 1
}

# The stand-ins: copies of cmd.exe, one at a path the harness rule matches.
$fakeClaude = Join-Path $scratch 'claude-code\9.9.9\standin\claude.exe'
$worker = Join-Path $scratch 'plain\worker.exe'
Copy-Item "$env:SystemRoot\System32\cmd.exe" $fakeClaude
Copy-Item "$env:SystemRoot\System32\cmd.exe" $worker
$sessionCmd = Join-Path $scratch 'session.cmd'
$heavyCmd = Join-Path $scratch 'heavy.cmd'
Set-Content -Path $sessionCmd -Encoding ascii -Value @(
    '@echo off',
    "start `"`" /b `"$burn`" --threads 2 --seconds 50",
    'ping -n 6 127.0.0.1 >nul',
    "`"$spawnExe`" --count 4 --depth 2 --lifetime-ms 4000",
    'ping -n 20 127.0.0.1 >nul')
Set-Content -Path $heavyCmd -Encoding ascii -Value @('@echo off', "`"$burn`" --threads 3 --seconds 8 --then-sleep 25")

# Real sessions' tool processes, to check they are untouched: the class and mask of each now.
$realBefore = @{}
foreach ($p in @(Get-Process bash, pwsh, abacus -ErrorAction SilentlyContinue)) {
    try { $realBefore[$p.Id] = "$($p.PriorityClass) $(Hex $p.ProcessorAffinity)" } catch { }
}

$daemon = $null
try {
    Say "== the stand-ins, started through a cmd that exits at once (no real session above them)"
    Start-Process -FilePath "$env:SystemRoot\System32\cmd.exe" -ArgumentList "/c start `"`" /b `"$fakeClaude`" /c `"$sessionCmd`"" -WindowStyle Hidden
    Start-Process -FilePath "$env:SystemRoot\System32\cmd.exe" -ArgumentList "/c start `"`" /b `"$worker`" /c `"$heavyCmd`"" -WindowStyle Hidden
    $sessionProc = $null; $workerProc = $null
    WaitFor { $script:sessionProc = Get-CimInstance Win32_Process | Where-Object { $_.ExecutablePath -eq $fakeClaude } | Select-Object -First 1
              $script:workerProc = Get-CimInstance Win32_Process | Where-Object { $_.ExecutablePath -eq $worker } | Select-Object -First 1
              $null -ne $sessionProc -and $null -ne $workerProc } 10 | Out-Null
    Expect ($null -ne $sessionProc -and $null -ne $workerProc) "both stand-ins run (session $($sessionProc.ProcessId), worker $($workerProc.ProcessId))"
    $parentAlive = $null -ne (Get-Process -Id $sessionProc.ParentProcessId -ErrorAction SilentlyContinue)
    Say "  the stand-in session's parent ($($sessionProc.ParentProcessId)) has $(if ($parentAlive) { 'NOT exited' } else { 'exited' })"

    Say "== the daemon: --act, scoped to the stand-ins, the behavior threshold at 0 for the test"
    $daemon = Start-Process -FilePath $H -ArgumentList "daemon --seconds 120 --no-raise --no-away --level 2 --act --act-only-under $($sessionProc.ProcessId),$($workerProc.ProcessId) --behavior-busy-min 0" -PassThru -NoNewWindow -RedirectStandardError (Join-Path $scratch 'daemon.txt')
    $tStart = Get-Date

    $sBurn = $null
    WaitFor { $script:sBurn = ChildOf $sessionProc.ProcessId 'burn.exe'; $null -ne $sBurn } 5 | Out-Null
    $sb = if ($sBurn) { Get-Process -Id $sBurn.ProcessId -ErrorAction SilentlyContinue }
    $demoted = WaitFor { $sb.Refresh(); "$($sb.PriorityClass)" -eq 'BelowNormal' -and (Hex $sb.ProcessorAffinity) -eq '0xFFF0' } 6
    $im = IoMem $sBurn.ProcessId
    Say ("  the session's burner {0}: {1}, {2}, I/O {3}, memory {4}, after {5:N1} s" -f $sBurn.ProcessId, $sb.PriorityClass, (Hex $sb.ProcessorAffinity), $im[0], $im[1], ((Get-Date) - $tStart).TotalSeconds)
    Expect ($demoted -and $im[0] -eq 1 -and $im[1] -eq 2) 'a harness session''s tool process is demoted: Below Normal, the fence 0xFFF0, low I/O, low memory'
    $sp = Get-Process -Id $sessionProc.ProcessId -ErrorAction SilentlyContinue
    Expect ("$($sp.PriorityClass)" -eq 'Normal' -and (Hex $sp.ProcessorAffinity) -eq '0xFFFF') 'the session process itself keeps its priority and every core (D40)'

    $wBurn = $null
    WaitFor { $script:wBurn = ChildOf $workerProc.ProcessId 'burn.exe'; $null -ne $wBurn } 5 | Out-Null
    $wb = if ($wBurn) { Get-Process -Id $wBurn.ProcessId -ErrorAction SilentlyContinue }
    $byBehavior = WaitFor { $wb.Refresh(); "$($wb.PriorityClass)" -eq 'BelowNormal' } 8
    Say ("  the unnamed burner {0}: {1}, {2}, after {3:N1} s" -f $wBurn.ProcessId, $wb.PriorityClass, (Hex $wb.ProcessorAffinity), ((Get-Date) - $tStart).TotalSeconds)
    Expect $byBehavior 'a heavy tree no rule names is demoted by the behavior rule'

    # The spawn storm: its processes, once seen alive for a moment, carry the demotion.
    $seen = @{}; $normal = @{}
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.Elapsed.TotalSeconds -lt 12) {
        foreach ($p in @(Get-Process spawn -ErrorAction SilentlyContinue)) {
            try {
                if ($p.HasExited -or ((Get-Date) - $p.StartTime).TotalSeconds -lt 1.5) { continue }
                $seen[$p.Id] = $true
                if ("$($p.PriorityClass)" -ne 'BelowNormal') { $normal[$p.Id] = "$($p.PriorityClass)" }
            } catch { }
        }
        Start-Sleep -Milliseconds 200
    }
    Say "  spawn processes seen alive past 1.5 s: $($seen.Count), not demoted: $($normal.Count)"
    Expect ($seen.Count -ge 1 -and $normal.Count -eq 0) 'new tool processes the session starts are demoted too (by inheritance or the next tick)'

    $released = WaitFor { $wb.Refresh(); -not $wb.HasExited -and "$($wb.PriorityClass)" -eq 'Normal' -and (Hex $wb.ProcessorAffinity) -eq '0xFFFF' } 22
    Say ("  the unnamed burner after calming: {0}, {1}, at {2:N1} s" -f $wb.PriorityClass, (Hex $wb.ProcessorAffinity), ((Get-Date) - $tStart).TotalSeconds)
    Expect $released 'once calm for 15 s the behavior tree is released, while it still runs, and put back'

    $st = & $H status --json | ConvertFrom-Json
    Say "  status: $(& $H status)"
    Say "  heavy in scope $($st.heavy_in_scope), heavy outside the scope and left alone $($st.heavy_out_of_scope)"
    Expect ($st.acting -and $st.scoped -and $st.demoted -ge 1) 'the daemon reports itself acting, scoped, with processes demoted'

    Say "== the daemon killed: the guard puts the session's burner back"
    $sb.Refresh()
    $stillDemoted = "$($sb.PriorityClass)" -eq 'BelowNormal'
    Stop-Process -Id $daemon.Id -Force
    $t0 = Get-Date
    $back = WaitFor { $sb.Refresh(); "$($sb.PriorityClass)" -eq 'Normal' -and (Hex $sb.ProcessorAffinity) -eq '0xFFFF' } 3
    $im = IoMem $sBurn.ProcessId
    Say ("  before the kill it was {0}; after: {1}, {2}, I/O {3}, memory {4}, within {5:N0} ms" -f $(if ($stillDemoted) { 'demoted' } else { 'NOT demoted' }), $sb.PriorityClass, (Hex $sb.ProcessorAffinity), $im[0], $im[1], ((Get-Date) - $t0).TotalMilliseconds)
    Expect ($stillDemoted -and $back -and $im[0] -eq 2 -and $im[1] -eq 5) 'the guard put back every setting of a demoted process (D19)'
} finally {
    if ($daemon -and -not $daemon.HasExited) { Stop-Process -Id $daemon.Id -Force -ErrorAction SilentlyContinue }
    foreach ($exe in @($fakeClaude, $worker)) {
        Get-CimInstance Win32_Process | Where-Object { $_.ExecutablePath -eq $exe } | ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
    }
    Get-Process burn, spawn -ErrorAction SilentlyContinue | Where-Object { $_.Path -in @($burn, $spawnExe) } | Stop-Process -Force -ErrorAction SilentlyContinue
}

Say "== the log, and the real sessions"
Start-Sleep -Milliseconds 800
$events = @(Get-Content (Join-Path $env:HEADROOM_STATE 'log.jsonl') -ErrorAction SilentlyContinue | ForEach-Object { $_ | ConvertFrom-Json })
$demotes = @($events | Where-Object event -eq 'demote')
$images = @($demotes | Group-Object image | ForEach-Object { "$($_.Name) $($_.Count)" })
Say "  demote events: $($demotes.Count) ($($images -join ', ')); releases: $(@($events | Where-Object event -eq 'release').Count); guard restores: $(@($events | Where-Object { $_.event -eq 'restore' -and $_.restored }).Count)"
$strangers = @($demotes | Where-Object { $_.image -notin @('burn.exe', 'spawn.exe', 'PING.EXE', 'worker.exe') })
Expect ($demotes.Count -ge 2 -and $strangers.Count -eq 0) "everything demoted was the stand-ins' own (burn, spawn, ping): nothing else, and never the session process"
Expect (@($events | Where-Object { $_.event -eq 'demote' -and $_.why -like 'behavior*' }).Count -ge 1) 'the log gives the behavior rule as the reason for the unnamed tree'
$changed = @()
foreach ($p in @(Get-Process bash, pwsh, abacus -ErrorAction SilentlyContinue)) {
    if (-not $realBefore.ContainsKey($p.Id)) { continue }
    try { $now = "$($p.PriorityClass) $(Hex $p.ProcessorAffinity)"; if ($now -ne $realBefore[$p.Id]) { $changed += "$($p.ProcessName) $($p.Id): $($realBefore[$p.Id]) -> $now" } } catch { }
}
Say "  real sessions' bash, pwsh and abacus processes checked before and after: $($realBefore.Count); changed: $($changed.Count)$(if ($changed.Count) { ': ' + ($changed -join '; ') })"
Expect ($changed.Count -eq 0) 'no real session''s tool process changed class or affinity'
Get-Content (Join-Path $scratch 'daemon.txt') -ErrorAction SilentlyContinue | ForEach-Object { Say "  daemon: $_" }
Start-Sleep -Milliseconds 500
Remove-Item -Recurse -Force $scratch -ErrorAction SilentlyContinue
Say "== $fail failure(s)"
exit $fail
