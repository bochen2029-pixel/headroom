# tests/storm.ps1 — stage 1's acceptance item "a tree that spawns hundreds of short-lived children
# stays fully inside its job" (spec 15). A spawn storm runs through the wrapper under a test daemon
# at level 2. The job's own accounting, logged when the tree ends, must count exactly the root and
# every chain process, 1 + Count x Depth: a process that escaped the job, or failed to start, would
# make it fewer. While the storm runs, live spawn processes are sampled and must all carry the fence.
#
# NEEDS GO-AHEAD (load): hundreds of process creations in a few seconds, and antivirus looks at
# each. Bounded by spawn's own limits (Count x Depth at most 2000). It acts only on what it starts:
# a test daemon at Normal priority on a test pipe and state folder, the wrapper and the storm.
#   pwsh -NoProfile -File tests/storm.ps1 [-Count 100] [-Depth 4] [-LifetimeMs 200] [-Log <file>]
param([int]$Count = 100, [int]$Depth = 4, [int]$LifetimeMs = 200, [string]$Log = "$PSScriptRoot\..\docs\runs\storm.txt")

$ErrorActionPreference = 'Continue'
$H = (Resolve-Path "$PSScriptRoot\..\headroom.exe").Path
$spawnExe = (Resolve-Path "$PSScriptRoot\..\build\tests\spawn.exe").Path
$scratch = Join-Path ([IO.Path]::GetTempPath()) ("headroom-storm-" + $PID)
New-Item -ItemType Directory -Force $scratch | Out-Null
$env:HEADROOM_STATE = Join-Path $scratch 'state'
$env:HEADROOM_PIPE = '\\.\pipe\headroom-storm-' + $PID
function Say([string]$s) { Add-Content -Path $Log -Value $s; Write-Output $s }
Set-Content -Path $Log -Value "# headroom spawn storm, $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss'); $Count chains x $Depth deep, each process living $LifetimeMs ms"
$fail = 0
function Expect([bool]$ok, [string]$what) { if ($ok) { Say "  ok    $what" } else { Say "  FAIL  $what"; $script:fail++ } }
$expected = 1 + $Count * $Depth

$d = Start-Process -FilePath $H -ArgumentList 'daemon --seconds 300 --no-raise --no-away --level 2' -PassThru -NoNewWindow -RedirectStandardError (Join-Path $scratch 'daemon.txt')
try {
    Start-Sleep -Milliseconds 1500
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $w = Start-Process -FilePath $H -ArgumentList ('run -- "' + $spawnExe + '" --count ' + $Count + ' --depth ' + $Depth + ' --lifetime-ms ' + $LifetimeMs) -PassThru -NoNewWindow -RedirectStandardOutput (Join-Path $scratch 'spawn.txt') -RedirectStandardError (Join-Path $scratch 'run.txt')
    # Sample the live storm: every spawn.exe on the machine is this test's, and each must be fenced.
    $seen = @{}; $unfenced = @{}
    while (-not $w.HasExited -and $sw.Elapsed.TotalSeconds -lt 120) {
        foreach ($p in @(Get-Process spawn -ErrorAction SilentlyContinue)) {
            try {
                $mask = [int64]$p.ProcessorAffinity
                # A process that exited between the listing and the read reports 0x0 and does not
                # throw (checked 2026-11-27); the first run counted 57 of those as "off the fence".
                if ($mask -eq 0 -or $p.HasExited) { continue }
                $seen[$p.Id] = $true
                if ($mask -ne 0xFFF0) { $unfenced[$p.Id] = '0x{0:X}' -f $mask }   # level 2, the first cores kept (D38)
            } catch { }   # it exited before the read could open it
        }
        Start-Sleep -Milliseconds 50
    }
    $w.WaitForExit(10000) | Out-Null
    $took = [math]::Round($sw.Elapsed.TotalSeconds, 1)
    Start-Sleep -Milliseconds 1000
    $spawnOut = Get-Content (Join-Path $scratch 'spawn.txt') -ErrorAction SilentlyContinue | Where-Object { $_ -like '{*' } | Select-Object -Last 1 | ConvertFrom-Json
    $events = @(Get-Content (Join-Path $env:HEADROOM_STATE 'log.jsonl') | ForEach-Object { $_ | ConvertFrom-Json })
    $adopt = $events | Where-Object { $_.event -eq 'adopt' -and $_.image -eq 'spawn.exe' } | Select-Object -First 1
    $end = if ($adopt) { $events | Where-Object { $_.event -eq 'tree_end' -and $_.root -eq $adopt.pid } | Select-Object -First 1 }
    Say ("  the storm ran {0} s; spawn started {1} of {2} chains (create p50 {3} ms, p95 {4} ms); the wrapper said: {5}" -f $took, $spawnOut.chains_started, $Count, $spawnOut.create_ms_p50, $spawnOut.create_ms_p95, $(if ((Get-Content (Join-Path $scratch 'run.txt') -ErrorAction SilentlyContinue)) { Get-Content (Join-Path $scratch 'run.txt') } else { 'nothing (adopted)' }))
    Say ("  the job counted {0} processes over its life (expected {1}: the root and {2} x {3}), {4} ms of CPU" -f $end.total_processes, $expected, $Count, $Depth, $end.cpu_ms)
    Say ("  sampled live: {0} spawn processes, {1} of them off the fence{2}" -f $seen.Count, $unfenced.Count, $(if ($unfenced.Count) { ': ' + (($unfenced.GetEnumerator() | Select-Object -First 5 | ForEach-Object { "$($_.Key) $($_.Value)" }) -join ', ') } else { '' }))
    Expect ($null -ne $adopt -and $null -ne $end) 'the storm was adopted as one tree, and the tree ended'
    Expect ($end.total_processes -eq $expected) "every process of the storm was in the job: $expected of $expected"
    Expect ($seen.Count -ge 1 -and $unfenced.Count -eq 0) 'every live process sampled carried the fence 0xFFF0'
} finally {
    if (-not $d.HasExited) { Stop-Process -Id $d.Id -Force -ErrorAction SilentlyContinue }
    Get-Process spawn -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $spawnExe } | Stop-Process -Force -ErrorAction SilentlyContinue
}
Start-Sleep -Milliseconds 800
Remove-Item -Recurse -Force $scratch -ErrorAction SilentlyContinue
Say "== $fail failure(s)"
exit $fail
