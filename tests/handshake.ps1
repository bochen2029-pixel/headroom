# tests/handshake.ps1 — the wrapper's handshake with the daemon, many times over: launches in a
# row, each right after another pipe call, then launches at the same moment. Every one must be
# adopted. It exists because its first version found 7 to 10 of 40 sequential handshakes refused
# as "not new": the daemon took the root's age from a clock that can read earlier than a fresh
# creation time, and the subtraction wrapped (F27, spikes/f27_clock.cpp). The smoke test hit that
# only now and then. And a fleet starts its tools all at once.
#
# QUIET: a test daemon at Normal priority on a test pipe and state folder; each wrapper runs
# `cmd /c exit 0`. Run it from PowerShell 7:
#   pwsh -NoProfile -File tests/handshake.ps1 [-InARow 40] [-AtOnce 20] [-Log <file>]
param([int]$InARow = 40, [int]$AtOnce = 20, [string]$Log = "$PSScriptRoot\..\docs\runs\handshake.txt")

$ErrorActionPreference = 'Continue'
$H = (Resolve-Path "$PSScriptRoot\..\headroom.exe").Path
$scratch = Join-Path ([IO.Path]::GetTempPath()) ("headroom-hs-" + $PID)
New-Item -ItemType Directory -Force $scratch | Out-Null
$env:HEADROOM_STATE = Join-Path $scratch 'state'
$env:HEADROOM_PIPE = '\\.\pipe\headroom-hs-' + $PID
# Roomy, scripted readings of memory and free space (F41): this test is not about the ladder, and on
# a machine short of memory the test daemon's own ladder would hold the test's commands at its gate.
New-Item -ItemType Directory -Force $scratch | Out-Null
$env:HEADROOM_TEST_MEMORY = Join-Path $scratch 'memory-roomy.txt'
Set-Content -Path $env:HEADROOM_TEST_MEMORY -Value ('{0} {1} {2} {3}' -f 48GB, 30GB, 96GB, 64GB)
$env:HEADROOM_TEST_DISK = Join-Path $scratch 'disk-roomy.txt'
Set-Content -Path $env:HEADROOM_TEST_DISK -Value ('T:\ {0} {1}' -f 500GB, 1000GB)
$pipeShort = 'headroom-hs-' + $PID
Set-Content -Path $Log -Value "# headroom handshake, $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss'); $InARow in a row, $AtOnce at once; pipe $env:HEADROOM_PIPE"
function Say([string]$s) { Add-Content -Path $Log -Value $s; Write-Output $s }
$fail = 0
function Expect([bool]$ok, [string]$what) { if ($ok) { Say "  ok    $what" } else { Say "  FAIL  $what"; $script:fail++ } }
function RawCall([string]$line) {
    $c = [System.IO.Pipes.NamedPipeClientStream]::new('.', $pipeShort, [System.IO.Pipes.PipeDirection]::InOut)
    try {
        $c.Connect(2000)
        $w = [System.IO.StreamWriter]::new($c); $w.AutoFlush = $true; $w.WriteLine($line)
        $r = [System.IO.StreamReader]::new($c); return $r.ReadLine()
    } finally { $c.Dispose() }
}
# What a wrapper said on stderr; nothing means it was adopted.
function Said([string]$file) {
    $text = ((Get-Content $file -ErrorAction SilentlyContinue) -join ' ') -replace '\(pid \d+\)', '(pid N)'
    if ($text) { $text } else { 'adopted' }
}

$d = Start-Process -FilePath $H -ArgumentList 'daemon --seconds 300 --no-raise --no-away' -PassThru -NoNewWindow -RedirectStandardError (Join-Path $scratch 'daemon.txt')
Start-Sleep -Milliseconds 1500
Expect ((& $H status --json | ConvertFrom-Json).ok) 'the test daemon answers'

Say "== 1. $InARow launches in a row, each right after a pipe call"
$said = @(); $times = @()
for ($i = 0; $i -lt $InARow; $i++) {
    RawCall ('{"op":"level","value":' + @(3, 2)[$i % 2] + '}') | Out-Null
    $errFile = Join-Path $scratch "seq$i.txt"
    $sw = [Diagnostics.Stopwatch]::StartNew()
    Start-Process -FilePath $H -ArgumentList 'run -- cmd /c exit 0' -NoNewWindow -RedirectStandardError $errFile -Wait
    $times += [math]::Round($sw.Elapsed.TotalMilliseconds, 1)
    $said += Said $errFile
}
$sorted = @($times | Sort-Object)
Say ("  wrapper wall time {0} / {1} / {2} ms (min / median / max)" -f $sorted[0], $sorted[[int][math]::Floor($sorted.Count / 2)], $sorted[-1])
$said | Group-Object | ForEach-Object { Say "  $($_.Count) x $($_.Name)" }
Expect (@($said | Where-Object { $_ -ne 'adopted' }).Count -eq 0) "all $InARow adopted"

Say "== 2. $AtOnce launches at the same moment"
$files = 1..$AtOnce | ForEach-Object -ThrottleLimit $AtOnce -Parallel {
    $errFile = Join-Path $using:scratch "par$_.txt"
    Start-Process -FilePath $using:H -ArgumentList 'run -- cmd /c exit 0' -NoNewWindow -RedirectStandardError $errFile -Wait
    $errFile
}
$said = @($files | ForEach-Object { Said $_ })
$said | Group-Object | ForEach-Object { Say "  $($_.Count) x $($_.Name)" }
Expect ($said.Count -eq $AtOnce -and @($said | Where-Object { $_ -ne 'adopted' }).Count -eq 0) "all $AtOnce adopted"

Stop-Process -Id $d.Id -Force
Start-Sleep -Milliseconds 800
$events = @(Get-Content (Join-Path $env:HEADROOM_STATE 'log.jsonl') | ForEach-Object { $_ | ConvertFrom-Json })
$byEvent = @{}; foreach ($g in ($events | Group-Object event)) { $byEvent[$g.Name] = $g.Count }
Say ("  daemon log: " + (($events | Group-Object event | Sort-Object Name | ForEach-Object { "$($_.Name) $($_.Count)" }) -join ', '))
# Each adoption logs both views of "suspended" and the root's age when it was checked.
$adopts = @($events | Where-Object event -eq 'adopt')
if ($adopts.Count) {
    $notParked = @($adopts | Where-Object { -not $_.waiting_suspended }).Count
    $ages = @($adopts | ForEach-Object { [int64]$_.age_us } | Sort-Object)
    Say ("  of {0} adoptions, {1} had a thread not yet parked in its suspended wait (held only by its suspend count); root age at the check {2} / {3} / {4} us (min / median / max)" -f $adopts.Count, $notParked, $ages[0], $ages[[int][math]::Floor($ages.Count / 2)], $ages[-1])
}
foreach ($ref in @($events | Where-Object event -eq 'refused')) {
    Say "  refused: $($ref.why) (waiting_suspended $($ref.waiting_suspended), held $($ref.held), age $($ref.age_us) us)"
}
Expect ($byEvent['adopt'] -eq ($InARow + $AtOnce) -and -not $byEvent.ContainsKey('refused')) "the log agrees: $($InARow + $AtOnce) adoptions, no refusal"
Remove-Item -Recurse -Force $scratch -ErrorAction SilentlyContinue
Say "== $fail failure(s)"
exit $fail
