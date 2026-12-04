# tests/control.ps1 — what 0.1.0 adds around the bucket: the config file and its hot reload, the
# governor on and off (toggle, pause, resume), pausing a launched tree with the suspend ledger,
# the refusals (D41, D45), `headroom tag` and its remembered rules, and `headroom daemon --stop`.
# It also checks stage 1's acceptance item "killing the daemon while a tree is paused leaves
# nothing frozen after 2 s".
#
# QUIET: test daemons at Normal priority on a test pipe, state folder and config file; they act
# only on what this script starts (wrapped pings, a stand-in started through a parent that exits
# at once, --act scoped to it). The only suspensions are of the script's own ping trees, each
# resumed by the daemon, by its guard, or by the script's `finally`.
#   pwsh -NoProfile -File tests/control.ps1 [-Log <file>]
param([string]$Log = "$PSScriptRoot\..\docs\runs\control.txt")

$ErrorActionPreference = 'Continue'
$H = (Resolve-Path "$PSScriptRoot\..\headroom.exe").Path
$scratch = Join-Path ([IO.Path]::GetTempPath()).TrimEnd('\') ("headroom-control-" + $PID)
New-Item -ItemType Directory -Force (Join-Path $scratch 'plain') | Out-Null
$env:HEADROOM_STATE = Join-Path $scratch 'state'
$env:HEADROOM_PIPE = '\\.\pipe\headroom-control-' + $PID
# Roomy, scripted readings of memory and free space (F41): this test is not about the ladder, and on
# a machine short of memory the test daemon's own ladder would hold the test's commands at its gate.
New-Item -ItemType Directory -Force $scratch | Out-Null
$env:HEADROOM_TEST_MEMORY = Join-Path $scratch 'memory-roomy.txt'
Set-Content -Path $env:HEADROOM_TEST_MEMORY -Value ('{0} {1} {2} {3}' -f 48GB, 30GB, 96GB, 64GB)
$env:HEADROOM_TEST_DISK = Join-Path $scratch 'disk-roomy.txt'
Set-Content -Path $env:HEADROOM_TEST_DISK -Value ('T:\ {0} {1}' -f 500GB, 1000GB)
$env:HEADROOM_CONFIG = Join-Path $scratch 'headroom.toml'
function Say([string]$s) { Add-Content -Path $Log -Value $s; Write-Output $s }
Set-Content -Path $Log -Value "# headroom control test, $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss'); state $env:HEADROOM_STATE"
$fail = 0
function Expect([bool]$ok, [string]$what) { if ($ok) { Say "  ok    $what" } else { Say "  FAIL  $what"; $script:fail++ } }
function Hex($v) { '0x{0:X}' -f [int64]$v }
function WaitFor([scriptblock]$cond, [double]$seconds) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.Elapsed.TotalSeconds -lt $seconds) { if (& $cond) { return $true }; Start-Sleep -Milliseconds 100 }
    return [bool](& $cond)
}
function Status() { & $H status --json 2>$null | ConvertFrom-Json }
function Events() { @(Get-Content (Join-Path $env:HEADROOM_STATE 'log.jsonl') -ErrorAction SilentlyContinue | ForEach-Object { try { $_ | ConvertFrom-Json } catch { } }) }
# Is the process demoted and fenced, or as it started?
function Limited([int]$procId) { $p = Get-Process -Id $procId -ErrorAction SilentlyContinue; $p -and "$($p.PriorityClass)" -eq 'BelowNormal' -and (Hex $p.ProcessorAffinity) -eq '0xFFF0' }
function Free([int]$procId) { $p = Get-Process -Id $procId -ErrorAction SilentlyContinue; $p -and "$($p.PriorityClass)" -eq 'Normal' -and (Hex $p.ProcessorAffinity) -eq '0xFFFF' }
# Every thread of the process waits for the reason Suspended.
function Frozen([int]$procId) {
    $p = Get-Process -Id $procId -ErrorAction SilentlyContinue
    if (-not $p) { return $false }
    $threads = @($p.Threads)
    return $threads.Count -gt 0 -and @($threads | Where-Object { "$($_.ThreadState)" -ne 'Wait' -or "$($_.WaitReason)" -ne 'Suspended' }).Count -eq 0
}
$started = [System.Collections.Generic.List[object]]::new()
$runNo = 0
# A wrapped tree: the wrapper, its root (cmd) and the ping under it.
function Wrapped([string]$command) {
    $script:runNo++
    $w = Start-Process -FilePath $H -ArgumentList "run -- $command" -PassThru -NoNewWindow -RedirectStandardOutput (Join-Path $scratch "out$runNo.txt") -RedirectStandardError (Join-Path $scratch "err$runNo.txt")
    $script:started.Add($w)
    $root = $null
    WaitFor { $script:rootFound = Get-CimInstance Win32_Process -Filter "ParentProcessId=$($w.Id)" | Select-Object -First 1; $null -ne $script:rootFound } 5 | Out-Null
    $root = $script:rootFound
    $leaf = $null
    if ($root) {
        WaitFor { $script:leafFound = Get-CimInstance Win32_Process -Filter "ParentProcessId=$($root.ProcessId)" | Where-Object Name -ne 'conhost.exe' | Select-Object -First 1; $null -ne $script:leafFound } 5 | Out-Null
        $leaf = $script:leafFound
    }
    [pscustomobject]@{ wrapper = $w; root = [int]$root.ProcessId; leaf = if ($leaf) { [int]$leaf.ProcessId } else { 0 }; err = (Join-Path $scratch "err$runNo.txt") }
}
function StartDaemon([string]$more) {
    $script:runNo++
    $d = Start-Process -FilePath $H -ArgumentList "daemon --seconds 300 --no-raise --no-away $more" -PassThru -NoNewWindow -RedirectStandardError (Join-Path $scratch "daemon$runNo.txt")
    $null = $d.Handle
    $script:started.Add($d)
    WaitFor { (Status).ok } 5 | Out-Null
    $d
}

try {
    Say "== the config file: read at start, read again when it changes, refused whole when wrong"
    $d = StartDaemon '--level 2'
    $st = Status
    Expect ($st.ok -and $st.enabled -and $st.level -eq 2 -and $st.config_error -eq '') 'with no config file the daemon runs on the defaults'
    Set-Content -Path $env:HEADROOM_CONFIG -Encoding utf8 -Value @('[general]', 'level = 3   # a comment')
    Expect (WaitFor { (Status).level -eq 3 } 4) 'a config file that appears is read: level 3'
    Set-Content -Path $env:HEADROOM_CONFIG -Encoding utf8 -Value @('[general]', 'level = 1', '[behavior]', 'enter_cores = "lots"')
    $refused = WaitFor { (Status).config_error -ne '' } 4
    $st = Status
    Say "  refused with: $($st.config_error)"
    Expect ($refused -and $st.level -eq 3 -and $st.config_error -like '*line 4*') 'a file with a wrong value is refused whole, with the line, and the settings in force stay'
    Set-Content -Path $env:HEADROOM_CONFIG -Encoding utf8 -Value @('[general]', 'level = 1')
    Expect (WaitFor { $s = Status; $s.level -eq 1 -and $s.config_error -eq '' } 4) 'once fixed it is read again: level 1, and the refusal is gone'
    & $H level 2 | Out-Null
    $cfgText = (& $H config) -join "`n"
    Expect ($cfgText -like "*$env:HEADROOM_CONFIG*" -and $cfgText -like '*level = 1*') '`headroom config` shows the file and the settings read from it'

    Say "== the governor off and on (6.7)"
    $t1 = Wrapped 'cmd.exe /c ping -n 120 127.0.0.1'
    Expect (WaitFor { (Limited $t1.root) -and (Limited $t1.leaf) } 3) 'a wrapped tree runs Below Normal on the fence'
    $out = & $H pause
    Say "  headroom pause -> $out"
    Expect (WaitFor { (Free $t1.root) -and (Free $t1.leaf) } 2) '`headroom pause` lifts every limit: Normal priority, every core'
    Expect (-not (Status).enabled) 'the status says the governor is off'
    $t2 = Wrapped 'cmd.exe /c ping -n 120 127.0.0.1'
    Start-Sleep -Milliseconds 700
    Expect ((Free $t2.root) -and (Status).trees.Count -eq 2) 'a tree started while it is off is held in a job with no limits'
    $out = & $H resume
    Say "  headroom resume -> $out"
    Expect (WaitFor { (Limited $t1.root) -and (Limited $t1.leaf) -and (Limited $t2.root) } 3) '`headroom resume` brings the limits back, for the tree started meanwhile too'
    & $H toggle | Out-Null
    $off = -not (Status).enabled
    & $H toggle | Out-Null
    Expect ($off -and (Status).enabled -and (WaitFor { Limited $t1.root } 3)) '`headroom toggle` turns it off and on again'

    Say "== pausing a launched tree: the suspend ledger (D20), and the daemon killed while it is paused"
    $out = & $H pause $t1.leaf
    Say "  headroom pause $($t1.leaf) -> $out"
    $st = Status
    Expect ((Frozen $t1.root) -and (Frozen $t1.leaf) -and $st.suspended -ge 2 -and @($st.paused).Count -eq 1) 'every process of the tree is suspended, and the status lists it'
    $journal = Get-Content (Join-Path $env:HEADROOM_STATE 'journal.jsonl') -Raw
    Expect ($journal -like "*`"kind`":`"suspended`",`"pid`":$($t1.leaf),*") 'the journal lists each suspended process'
    Expect (-not (Frozen $t2.root)) 'the other tree runs on'
    $out = & $H resume $t1.leaf
    Say "  headroom resume $($t1.leaf) -> $out"
    Expect ((WaitFor { -not (Frozen $t1.leaf) } 2) -and (Status).suspended -eq 0) '`headroom resume PID` lets it go on, and the ledger is empty'
    & $H pause $t1.root | Out-Null
    $wasFrozen = (Frozen $t1.root) -and (Frozen $t1.leaf)
    Stop-Process -Id $d.Id -Force
    $t0 = Get-Date
    $thawed = WaitFor { -not (Frozen $t1.root) -and -not (Frozen $t1.leaf) } 4
    $ms = ((Get-Date) - $t0).TotalMilliseconds
    Say ("  daemon killed with the tree paused: {0} within {1:N0} ms" -f $(if ($thawed) { 'nothing frozen' } else { 'STILL FROZEN' }), $ms)
    Expect ($wasFrozen -and $thawed -and $ms -le 2000) 'killing the daemon while a tree is paused leaves nothing frozen after 2 s (spec 15)'
    Start-Sleep -Milliseconds 500
    $ev = Events
    $gr = $ev | Where-Object event -eq 'guard_restore' | Select-Object -Last 1
    Expect ($gr -and $gr.suspended -ge 2 -and $gr.resumed -eq $gr.suspended -and (Free $t1.root)) "the guard's record: $($gr.suspended) suspended, $($gr.resumed) resumed, and the limits lifted"

    Say "== refusals: a process in the bucket may not govern itself (D45); a listener is never paused (D41)"
    # This daemon's guard is made slow to begin (a test's knob, ignored on the real pipe): further
    # down the daemon is killed and a new one started at once, which must wait for that guard.
    $env:HEADROOM_TEST_GUARD_HOLD_MS = '1500'
    $d = StartDaemon ''
    Remove-Item Env:HEADROOM_TEST_GUARD_HOLD_MS
    Expect ((Status).level -eq 2 -and (Status).enabled) 'a new daemon takes up the knob and the on/off state the last one left'
    # The caller must be IN a tree: a cmd the wrapper starts, which then runs headroom. (headroom
    # itself as the wrapped command is never adopted: its own processes are never touched.)
    $inner = Wrapped "cmd.exe /c $H level 0"
    $inner.wrapper.WaitForExit(8000) | Out-Null
    $said = (Get-Content $inner.err -ErrorAction SilentlyContinue) -join ' '
    Say "  from inside a wrapped tree, `headroom level 0` -> exit $($inner.wrapper.ExitCode): $said"
    Expect ($inner.wrapper.ExitCode -eq 2 -and $said -like '*D45*' -and (Status).level -eq 2) 'a process inside a tree cannot turn the knob'
    Set-Content -Path $env:HEADROOM_CONFIG -Encoding utf8 -Value @('[general]', 'bucket_may_control = true')
    Start-Sleep -Milliseconds 2500
    $inner = Wrapped "cmd.exe /c $H level 1"
    $inner.wrapper.WaitForExit(8000) | Out-Null
    Expect ($inner.wrapper.ExitCode -eq 0 -and (Status).level -eq 1) 'with bucket_may_control = true in the config it can'
    Set-Content -Path $env:HEADROOM_CONFIG -Encoding utf8 -Value @('[general]', 'level = 2')
    Start-Sleep -Milliseconds 2500
    $listenScript = Join-Path $scratch 'listen.ps1'
    Set-Content -Path $listenScript -Encoding utf8 -Value @('$l = [System.Net.Sockets.TcpListener]::new([System.Net.IPAddress]::Loopback, 0)', '$l.Start()', 'Start-Sleep -Seconds 60')
    $srv = Wrapped "pwsh.exe -NoProfile -File `"$listenScript`""
    $listening = WaitFor { @(Get-NetTCPConnection -State Listen -OwningProcess $srv.root -ErrorAction SilentlyContinue).Count -gt 0 } 15
    $out = (& $H pause $srv.root 2>&1) -join ' '
    Say "  headroom pause <a tree with a listener> -> exit ${LASTEXITCODE}: $out"
    Expect ($listening -and $LASTEXITCODE -eq 2 -and $out -like '*listening socket*' -and -not (Frozen $srv.root)) 'a tree with a process that listens is not paused'
    $out = (& $H pause $PID 2>&1) -join ' '
    Expect ($LASTEXITCODE -eq 2 -and $out -like '*not in a tree*') 'a process outside every launched tree is not paused'
    Stop-Process -Id $srv.root -Force -ErrorAction SilentlyContinue

    Say "== a daemon killed and restarted at once, while the dead one's guard is still restoring"
    & $H level 2 | Out-Null   # the knob was left at 1 above; the config's own level only applies when it changes (D44)
    $t3 = Wrapped 'cmd.exe /c ping -n 120 127.0.0.1'
    Expect (WaitFor { Limited $t3.root } 3) 'a wrapped tree under the daemon that is about to be killed'
    Stop-Process -Id $d.Id -Force
    $t0 = Get-Date
    $d = StartDaemon ''
    $ms = ((Get-Date) - $t0).TotalMilliseconds
    Start-Sleep -Milliseconds 300
    $journal = Get-Content (Join-Path $env:HEADROOM_STATE 'journal.jsonl') -Raw
    $ev = Events
    $waits = @($ev | Where-Object event -eq 'recover_wait')
    $restores = @($ev | Where-Object { $_.event -eq 'restore' -and $_.root -eq $t3.root }).Count
    Say ("  the new daemon answered {0:N0} ms after the kill; it waited for the old guard {1} time(s); the tree was restored {2} time(s)" -f $ms, $waits.Count, $restores)
    Expect ($waits.Count -eq 1 -and $waits[0].guard_finished -and $restores -eq 1) 'the new daemon waits for the dead daemon''s guard, and the tree is restored once, by the guard alone'
    Expect ((Free $t3.root) -and $journal -like "*`"daemon_pid`":$($d.Id),*" -and $journal -like '*"clean":false*' -and (Status).ok) 'and it ends up with its own journal, running, with the old tree put back'

    Say "== no journal entry, no restriction (invariant 2)"
    $t4 = Wrapped 'cmd.exe /c ping -n 120 127.0.0.1'
    Expect (WaitFor { (Limited $t4.root) -and (Limited $t4.leaf) } 3) 'a wrapped tree under the new daemon is limited'
    # A folder where the journal's temporary file belongs: every journal write fails from here.
    $blocker = Join-Path $env:HEADROOM_STATE 'journal.jsonl.tmp'
    New-Item -ItemType Directory -Force $blocker | Out-Null
    $out = (& $H pause $t4.leaf 2>&1) -join ' '
    Say "  with the journal unwritable, headroom pause -> exit ${LASTEXITCODE}: $out"
    Expect ($LASTEXITCODE -eq 2 -and $out -like '*journal*' -and -not (Frozen $t4.root) -and -not (Frozen $t4.leaf)) 'a pause that cannot be journalled suspends nothing'
    $st = Status
    Expect (-not $st.journal_ok -and $st.suspended -eq 0) 'the status says the journal cannot be written'
    $t5 = Wrapped 'cmd.exe /c ping -n 120 127.0.0.1'
    Start-Sleep -Milliseconds 500
    $said = (Get-Content $t5.err -ErrorAction SilentlyContinue) -join ' '
    $p5 = Get-Process -Id $t5.root -ErrorAction SilentlyContinue
    $adopted5 = @((Status).trees | Where-Object { $_.pids -contains $t5.root }).Count
    Say "  a wrapped command meanwhile -> $said"
    Expect ($said -like '*did not take this command*' -and $p5 -and (Hex $p5.ProcessorAffinity) -eq '0xFFFF' -and "$($p5.PriorityClass)" -eq 'BelowNormal' -and $adopted5 -eq 0) 'a command that cannot be journalled is not fenced: it runs on its own, demoted'
    Remove-Item -Force $blocker
    & $H pause $t4.leaf | Out-Null
    Expect ((Frozen $t4.root) -and (Frozen $t4.leaf) -and (Status).journal_ok) 'once the journal can be written again, the pause works and the status says so'
    & $H resume $t4.leaf | Out-Null

    Say "== one daemon per state folder"
    $basePipe = $env:HEADROOM_PIPE
    $env:HEADROOM_PIPE = $basePipe + '-second'
    $second = Start-Process -FilePath $H -ArgumentList 'daemon --seconds 5 --no-raise --no-away' -PassThru -NoNewWindow -RedirectStandardError (Join-Path $scratch 'second.txt')
    $null = $second.Handle
    $second.WaitForExit(8000) | Out-Null
    $env:HEADROOM_PIPE = $basePipe
    $said = (Get-Content (Join-Path $scratch 'second.txt') -ErrorAction SilentlyContinue) -join ' '
    Say "  a second daemon on another pipe, same state folder -> exit $($second.ExitCode): $said"
    Expect ($second.HasExited -and $second.ExitCode -eq 2 -and $said -like '*state folder*' -and (WaitFor { Limited $t4.root } 2) -and (Status).ok) 'it refuses to start, and the first daemon''s tree stays governed'

    Say "== headroom daemon --stop: a clean exit on request"
    $out = (& $H daemon --stop 2>&1) -join ' '
    Say "  $out"
    $d.WaitForExit(5000) | Out-Null
    Expect ($LASTEXITCODE -eq 0 -and $d.HasExited -and $d.ExitCode -eq 0 -and (Free $t4.root)) 'the daemon exits cleanly and its tree is put back'

    Say "== nothing is taken on once the final restore has begun"
    # This daemon keeps its pipe open for 4 s after the restore (a test's knob, ignored on the real pipe).
    $env:HEADROOM_TEST_STOP_HOLD_MS = '4000'
    $d = StartDaemon '--level 2'
    Remove-Item Env:HEADROOM_TEST_STOP_HOLD_MS
    $t6 = Wrapped 'cmd.exe /c ping -n 120 127.0.0.1'
    Expect (WaitFor { Limited $t6.root } 3) 'a wrapped tree under a daemon that is about to stop'
    $stopper = Start-Process -FilePath $H -ArgumentList 'daemon --stop' -PassThru -NoNewWindow -RedirectStandardOutput (Join-Path $scratch 'stop.txt')
    $restored = WaitFor { Free $t6.root } 2
    $t7 = Wrapped 'cmd.exe /c ping -n 120 127.0.0.1'
    $out = (& $H pause $t6.root 2>&1) -join ' '
    $pauseCode = $LASTEXITCODE
    $stillServing = [bool](Status).ok
    $said = (Get-Content $t7.err -ErrorAction SilentlyContinue) -join ' '
    Say "  after the restore, with the pipe still open: run -> $said | pause -> exit ${pauseCode}: $out"
    $stopper.WaitForExit(9000) | Out-Null
    $d.WaitForExit(6000) | Out-Null
    $p7 = Get-Process -Id $t7.root -ErrorAction SilentlyContinue
    Expect ($restored -and $stillServing) 'the tree is put back while the pipe still answers: the window is open'
    Expect ($said -like '*stopping*' -and $p7 -and (Hex $p7.ProcessorAffinity) -eq '0xFFFF') 'a command wrapped in that window is not adopted: no fence left that nobody could lift'
    Expect ($pauseCode -eq 2 -and $out -like '*stopping*' -and -not (Frozen $t6.root)) 'and a pause is refused: nothing is suspended under a journal already marked clean'
    $journal = Get-Content (Join-Path $env:HEADROOM_STATE 'journal.jsonl') -Raw
    Expect ($d.HasExited -and $d.ExitCode -eq 0 -and $journal -like '*"clean":true*' -and $journal -notlike '*"job":*' -and $journal -notlike '*"kind":*') 'the daemon exits cleanly, and its journal is clean and lists nothing'

    Say "== headroom tag (5.5), with --act scoped to a stand-in"
    $worker = Join-Path $scratch 'plain\worker.exe'
    Copy-Item "$env:SystemRoot\System32\cmd.exe" $worker
    Start-Process -FilePath "$env:SystemRoot\System32\cmd.exe" -ArgumentList "/c start `"`" /b `"$worker`" /c ping -n 200 127.0.0.1 >nul" -WindowStyle Hidden
    $standIn = $null
    WaitFor { $script:standInFound = Get-CimInstance Win32_Process | Where-Object { $_.ExecutablePath -eq $worker } | Select-Object -First 1; $null -ne $script:standInFound } 5 | Out-Null
    $standIn = [int]$script:standInFound.ProcessId
    $standInPing = [int](Get-CimInstance Win32_Process -Filter "ParentProcessId=$standIn" | Where-Object Name -eq 'PING.EXE' | Select-Object -First 1).ProcessId
    Remove-Item $env:HEADROOM_CONFIG -ErrorAction SilentlyContinue
    $d = StartDaemon "--level 2 --act --act-only-under $standIn"
    Start-Sleep -Seconds 2
    Expect ((Free $standIn) -and (Free $standInPing)) 'a quiet tree no rule names is left alone'
    $out = & $H tag $standIn heavy
    Say "  headroom tag $standIn heavy -> $out"
    Expect (WaitFor { (Limited $standIn) -and (Limited $standInPing) } 4) 'tagged heavy, the process and what it started are demoted and fenced'
    Expect (((& $H tag) -join ' ') -like "*$standIn heavy*") '`headroom tag` lists the tag'
    & $H tag $standIn protect | Out-Null
    Expect (WaitFor { (Free $standIn) -and (Free $standInPing) } 4) 'tagged protect instead, both are put back'
    $out = & $H tag $standIn heavy --remember
    Say "  headroom tag $standIn heavy --remember -> $out"
    $remembered = Get-Content (Join-Path $env:HEADROOM_STATE 'remembered.toml') -Raw -ErrorAction SilentlyContinue
    Expect ($remembered -like '*plain\worker.exe*' -and $remembered -like '*class = "heavy"*') 'remembered: a rule by the program''s path is written to remembered.toml'
    Start-Sleep -Milliseconds 2500
    & $H tag $standIn neutral | Out-Null
    Start-Sleep -Milliseconds 2500
    Expect ((Limited $standIn) -and (Status).tags -eq 0) 'with the tag taken off, the remembered rule alone keeps it in the bucket'
    $out = & $H tag $worker neutral --remember
    Say "  headroom tag <path> neutral --remember -> $out"
    Expect (WaitFor { (Free $standIn) -and (Free $standInPing) } 5) 'and with the rule forgotten it is released'
    $ev = Events
    Expect (@($ev | Where-Object event -eq 'tag').Count -ge 5 -and @($ev | Where-Object { $_.event -eq 'demote' -and $_.why -like '*tag*' }).Count -ge 1) 'every tag, and the demotion it caused, is in the log with its reason'
    & $H daemon --stop | Out-Null
} finally {
    foreach ($proc in $started) { if ($proc -and -not $proc.HasExited) { Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue } }
    Start-Sleep -Milliseconds 800   # a guard, if a daemon was killed here, resumes what was suspended
    Get-CimInstance Win32_Process | Where-Object { $_.ExecutablePath -like "$scratch\*" -or ($_.Name -eq 'PING.EXE' -and $_.CommandLine -like '*-n 120 127.0.0.1*') -or ($_.Name -eq 'PING.EXE' -and $_.CommandLine -like '*-n 200 127.0.0.1*') -or "$($_.CommandLine)" -like "*$scratch*" } |
        Where-Object { $_.ProcessId -ne $PID } | ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
}
Get-ChildItem $scratch -Filter 'daemon*.txt' -ErrorAction SilentlyContinue | ForEach-Object { Get-Content $_.FullName | ForEach-Object { Say "  daemon: $_" } }
Start-Sleep -Milliseconds 500
Remove-Item -Recurse -Force $scratch -ErrorAction SilentlyContinue
Say "== $fail failure(s)"
exit $fail
