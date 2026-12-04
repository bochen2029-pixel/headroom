# tests/cost.ps1 — what the daemon itself costs (spec 15: under 0.5% CPU on average, under 30 MB),
# with everything on: the classifier once a second over the whole process table (--act, scoped to
# an idle stand-in so nothing real is touched), the UI thread with its tray icon, the pipe, the
# guard. Measured over -Seconds from the processes' own CPU times and memory counters.
#
# QUIET: a test daemon at Normal priority on a test pipe, from a copy of headroom.exe (so the
# repo's can be rebuilt meanwhile); one idle stand-in tree; a tray icon for the duration.
#   pwsh -NoProfile -File tests/cost.ps1 [-Seconds 60] [-Log <file>]
param([int]$Seconds = 60, [string]$Log = "$PSScriptRoot\..\docs\runs\cost.txt")

$ErrorActionPreference = 'Continue'
$scratch = Join-Path ([IO.Path]::GetTempPath()).TrimEnd('\') ("headroom-cost-" + $PID)
New-Item -ItemType Directory -Force (Join-Path $scratch 'plain') | Out-Null
$exe = Join-Path $scratch 'headroom.exe'
Copy-Item (Resolve-Path "$PSScriptRoot\..\headroom.exe").Path $exe
$env:HEADROOM_STATE = Join-Path $scratch 'state'
$env:HEADROOM_PIPE = '\\.\pipe\headroom-cost-' + $PID
# Roomy, scripted readings of memory and free space (F41): this test is not about the ladder, and on
# a machine short of memory the test daemon's own ladder would hold the test's commands at its gate.
New-Item -ItemType Directory -Force $scratch | Out-Null
$env:HEADROOM_TEST_MEMORY = Join-Path $scratch 'memory-roomy.txt'
Set-Content -Path $env:HEADROOM_TEST_MEMORY -Value ('{0} {1} {2} {3}' -f 48GB, 30GB, 96GB, 64GB)
$env:HEADROOM_TEST_DISK = Join-Path $scratch 'disk-roomy.txt'
Set-Content -Path $env:HEADROOM_TEST_DISK -Value ('T:\ {0} {1}' -f 500GB, 1000GB)
$env:HEADROOM_CONFIG = Join-Path $scratch 'headroom.toml'
Set-Content -Path $env:HEADROOM_CONFIG -Encoding utf8 -Value @('[hotkeys]', 'up = "none"', 'down = "none"', 'toggle = "none"')
function Say([string]$s) { Add-Content -Path $Log -Value $s; Write-Output $s }
Set-Content -Path $Log -Value "# headroom daemon cost, $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss'); $Seconds s; classifier and UI on"
$fail = 0
function Expect([bool]$ok, [string]$what) { if ($ok) { Say "  ok    $what" } else { Say "  FAIL  $what"; $script:fail++ } }

$worker = Join-Path $scratch 'plain\worker.exe'
Copy-Item "$env:SystemRoot\System32\cmd.exe" $worker
$daemon = $null
try {
    Start-Process -FilePath "$env:SystemRoot\System32\cmd.exe" -ArgumentList "/c start `"`" /b `"$worker`" /c ping -n 600 127.0.0.1 >nul" -WindowStyle Hidden
    Start-Sleep -Milliseconds 800
    $standIn = Get-CimInstance Win32_Process | Where-Object { $_.ExecutablePath -eq $worker } | Select-Object -First 1
    $daemon = Start-Process -FilePath $exe -ArgumentList "daemon --seconds $($Seconds + 30) --no-raise --no-away --act --act-only-under $($standIn.ProcessId) --ui" -PassThru -NoNewWindow -RedirectStandardError (Join-Path $scratch 'daemon.txt')
    $null = $daemon.Handle
    Start-Sleep -Seconds 3   # past its start-up
    $st = & $exe status --json | ConvertFrom-Json
    $guard = Get-Process -Id $st.guard -ErrorAction SilentlyContinue
    $procs = @(Get-Process).Count
    $daemon.Refresh()
    $cpu0 = $daemon.TotalProcessorTime.TotalMilliseconds
    $g0 = if ($guard) { $guard.TotalProcessorTime.TotalMilliseconds } else { 0 }
    $t0 = Get-Date
    Start-Sleep -Seconds $Seconds
    $daemon.Refresh()
    if ($guard) { $guard.Refresh() }
    $el = ((Get-Date) - $t0).TotalMilliseconds
    $pct = 100.0 * ($daemon.TotalProcessorTime.TotalMilliseconds - $cpu0) / $el
    $gpct = if ($guard) { 100.0 * ($guard.TotalProcessorTime.TotalMilliseconds - $g0) / $el } else { 0 }
    $cores = [Environment]::ProcessorCount
    $st = & $exe status --json | ConvertFrom-Json
    Say ("  the machine: {0} processes, {1} logical processors; the daemon: acting {2}, ui {3}, tray {4}, {5} heavy outside its scope left alone" -f $procs, $cores, $st.acting, $st.ui, $st.tray, $st.heavy_out_of_scope)
    Say ("  daemon over {0:N0} s: {1:N2}% of one core = {2:N3}% of the machine; private {3:N1} MB, working set {4:N1} MB (peak {5:N1} MB), {6} handles, {7} threads" -f
        ($el / 1000), $pct, ($pct / $cores), ($daemon.PrivateMemorySize64 / 1MB), ($daemon.WorkingSet64 / 1MB), ($daemon.PeakWorkingSet64 / 1MB), $daemon.HandleCount, $daemon.Threads.Count)
    if ($guard) { Say ("  guard: {0:N2}% of one core; private {1:N1} MB, working set {2:N1} MB" -f $gpct, ($guard.PrivateMemorySize64 / 1MB), ($guard.WorkingSet64 / 1MB)) }
    Expect ($st.acting -and $st.ui -and $st.tray) 'measured with the classifier and the UI running'
    Expect (($pct / $cores) -lt 0.5) 'the daemon uses under 0.5% of the machine''s CPU on average (spec 15)'
    Expect ($pct -lt 2.0) 'and under 2% of one core'
    Expect (($daemon.PrivateMemorySize64 + $(if ($guard) { $guard.PrivateMemorySize64 } else { 0 })) / 1MB -lt 30) 'daemon and guard together hold under 30 MB of private memory (spec 15)'
    & $exe daemon --stop | Out-Null
    $daemon.WaitForExit(6000) | Out-Null
} catch {
    Say "  FAIL  the test itself broke: $($_.Exception.Message) (line $($_.InvocationInfo.ScriptLineNumber))"
    $fail++
} finally {
    if ($daemon -and -not $daemon.HasExited) { Stop-Process -Id $daemon.Id -Force -ErrorAction SilentlyContinue }
    Get-CimInstance Win32_Process | Where-Object { $_.ExecutablePath -eq $worker -or ($_.Name -eq 'PING.EXE' -and $_.CommandLine -like '*-n 600 127.0.0.1*') } | ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
}
Start-Sleep -Milliseconds 800
Remove-Item -Recurse -Force $scratch -ErrorAction SilentlyContinue
Say "== $fail failure(s)"
exit $fail
