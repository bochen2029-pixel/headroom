# tests/behavior.ps1 — stage 1's acceptance item "an unwrapped burner is caught by the behavior
# rule within 5 s" (spec 15), at the rule's real thresholds (5.4): a tree using 2.0 cores or more
# over 3 s while the machine is 70% busy or more; released once below 0.5 cores for 15 s.
#
# Three runs, each with a burner no rule names, started unwrapped under a neutral stand-in (a copy
# of cmd.exe started through a parent that exits at once), and a daemon with --act scoped to that
# stand-in, at High priority as in production, --no-away so the fence holds:
#   16 threads  the machine 100% busy: must be demoted within 5 s of the burner's start
#   12 threads  the machine 75% busy:  the same
#    4 threads  the machine 25% busy:  must NOT be demoted (the rule needs a busy machine)
# In the first run the burner then idles, alive: it must be released and put back after 15 s calm.
#
# NEEDS GO-AHEAD (load): up to 16 spinning threads for 12 s per run, three runs. It acts only on
# what it starts.
#   pwsh -NoProfile -File tests/behavior.ps1 [-Log <file>]
param([string]$Log = "$PSScriptRoot\..\docs\runs\behavior.txt", [int]$MaxBusyPct = 30)

$ErrorActionPreference = 'Continue'
$repo = (Resolve-Path "$PSScriptRoot\..").Path
$burn = Join-Path $repo 'build\tests\burn.exe'
$scratch = Join-Path ([IO.Path]::GetTempPath()).TrimEnd('\') ("headroom-behavior-" + $PID)
New-Item -ItemType Directory -Force (Join-Path $scratch 'plain') | Out-Null
$exe = Join-Path $scratch 'headroom.exe'
Copy-Item (Join-Path $repo 'headroom.exe') $exe
function Say([string]$s) { Add-Content -Path $Log -Value $s; Write-Output $s }
function Hex($v) { '0x{0:X}' -f [int64]$v }
$fail = 0
function Expect([bool]$ok, [string]$what) { if ($ok) { Say "  ok    $what" } else { Say "  FAIL  $what"; $script:fail++ } }
Set-Content -Path $Log -Value "# headroom behavior rule at its real thresholds, $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss')"
$busyBefore = [math]::Round(((Get-Counter '\Processor(_Total)\% Processor Time' -SampleInterval 1 -MaxSamples 3).CounterSamples.CookedValue | Measure-Object -Average).Average, 1)
$flag = Test-Path (Join-Path $env:TEMP 'QUIET_BOX.flag')
Say "  before: the machine is $busyBefore% busy (limit $MaxBusyPct%); QUIET_BOX.flag $(if ($flag) { 'PRESENT' } else { 'absent' })"
if ($flag -or $busyBefore -gt $MaxBusyPct) { Say '  not run: the machine is not quiet'; Remove-Item -Recurse -Force $scratch; exit 3 }

$worker = Join-Path $scratch 'plain\worker.exe'
Copy-Item "$env:SystemRoot\System32\cmd.exe" $worker
$runNo = 0
function OneRun([int]$threads, [bool]$expectDemoted, [bool]$watchRelease) {
    $script:runNo++
    $env:HEADROOM_STATE = Join-Path $scratch "state$runNo"
    $env:HEADROOM_PIPE = "\\.\pipe\headroom-behavior-$PID-$runNo"
    $heavyCmd = Join-Path $scratch "heavy$runNo.cmd"
    $tail = if ($watchRelease) { ' --then-sleep 30' } else { '' }
    Set-Content -Path $heavyCmd -Encoding ascii -Value @('@echo off', 'ping -n 6 127.0.0.1 >nul', "$burn --threads $threads --seconds 12$tail")
    Start-Process -FilePath "$env:SystemRoot\System32\cmd.exe" -ArgumentList "/c start `"`" /b $worker /c $heavyCmd" -WindowStyle Hidden
    Start-Sleep -Milliseconds 800
    $standIn = Get-CimInstance Win32_Process | Where-Object { $_.ExecutablePath -eq $worker } | Sort-Object CreationDate | Select-Object -Last 1
    if (-not $standIn) { Expect $false "run ${runNo}: the stand-in started"; return }
    $daemon = Start-Process -FilePath $exe -ArgumentList "daemon --seconds 120 --no-away --level 2 --act --act-only-under $($standIn.ProcessId)" -PassThru -NoNewWindow -RedirectStandardError (Join-Path $scratch "daemon$runNo.txt")
    try {
        # The burner starts about 5 s after the stand-in; the daemon is up well before it.
        $burner = $null
        $sw = [Diagnostics.Stopwatch]::StartNew()
        while ($sw.Elapsed.TotalSeconds -lt 12 -and -not $burner) {
            $found = Get-CimInstance Win32_Process -Filter "ParentProcessId=$($standIn.ProcessId) AND Name='burn.exe'" | Select-Object -First 1
            if ($found) { $burner = Get-Process -Id $found.ProcessId -ErrorAction SilentlyContinue } else { Start-Sleep -Milliseconds 20 }
        }
        if (-not $burner) { Expect $false "run ${runNo}: the burner started"; return }
        $born = $burner.StartTime
        $demotedAt = $null
        while (((Get-Date) - $born).TotalSeconds -lt 10) {
            $burner.Refresh()
            if ("$($burner.PriorityClass)" -eq 'BelowNormal' -and (Hex $burner.ProcessorAffinity) -eq '0xFFF0') { $demotedAt = Get-Date; break }
            Start-Sleep -Milliseconds 25
        }
        $busyNow = [math]::Round((Get-Counter '\Processor(_Total)\% Processor Time' -SampleInterval 1 -MaxSamples 1).CounterSamples.CookedValue, 0)
        if ($expectDemoted) {
            $took = if ($demotedAt) { ($demotedAt - $born).TotalSeconds } else { -1 }
            Say ("  {0,2} threads, the machine {1,3}% busy: demoted {2}" -f $threads, $busyNow, $(if ($demotedAt) { '{0:N2} s after the burner started' -f $took } else { 'NOT within 10 s' }))
            Expect ($null -ne $demotedAt -and $took -le 5.0) "an unwrapped $threads-thread burner is caught by the behavior rule within 5 s"
        } else {
            Say ("  {0,2} threads, the machine {1,3}% busy: {2}" -f $threads, $busyNow, $(if ($demotedAt) { 'DEMOTED' } else { 'left alone for 10 s' }))
            Expect ($null -eq $demotedAt) "a $threads-thread burner on a machine under 70% busy is left alone"
        }
        if ($watchRelease -and $demotedAt) {
            # The burn ends 12 s after its start; the tree must then be calm for 15 s.
            $releasedAt = $null
            while (((Get-Date) - $born).TotalSeconds -lt 40) {
                $burner.Refresh()
                if ($burner.HasExited) { break }
                if ("$($burner.PriorityClass)" -eq 'Normal' -and (Hex $burner.ProcessorAffinity) -eq '0xFFFF') { $releasedAt = Get-Date; break }
                Start-Sleep -Milliseconds 100
            }
            $after = if ($releasedAt) { ($releasedAt - $born).TotalSeconds - 12 } else { -1 }
            Say ("  released {0}" -f $(if ($releasedAt) { '{0:N1} s after the burn ended, the process still running' -f $after } else { 'NOT within 28 s of the burn ending' }))
            Expect ($null -ne $releasedAt -and $after -ge 14 -and $after -le 20) 'once calm for 15 s it is released and put back, while it still runs'
        }
        $events = @(Get-Content (Join-Path $env:HEADROOM_STATE 'log.jsonl') -ErrorAction SilentlyContinue | ForEach-Object { try { $_ | ConvertFrom-Json } catch { } })
        $why = ($events | Where-Object event -eq 'demote' | Select-Object -First 1).why
        if ($why) { Say "  the log's reason: $why" }
    } finally {
        if (-not $daemon.HasExited) { Stop-Process -Id $daemon.Id -Force -ErrorAction SilentlyContinue }
        Get-CimInstance Win32_Process | Where-Object { $_.ExecutablePath -eq $worker -or $_.ExecutablePath -eq $burn } | ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
        Start-Sleep -Seconds 2
    }
}

OneRun 16 $true $true
OneRun 12 $true $false
OneRun 4 $false $false

Start-Sleep -Seconds 1
Remove-Item -Recurse -Force $scratch -ErrorAction SilentlyContinue
Say "== $fail failure(s)"
exit $fail
