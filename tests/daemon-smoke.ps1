# tests/daemon-smoke.ps1 — end-to-end smoke test of stage 1a: the daemon, the wrapper handshake,
# the fence and the knob (its latency, and twenty turns in a second), the pipe's refusals, a guard
# that dies and is replaced, both ways of ending (killed: the guard restores; clean: the daemon
# restores), and the enforcement log that records all of it.
#
# QUIET: every process it touches is one it started (a test daemon at Normal priority, its guard,
# the wrapper, and cmd + ping trees that sleep). It uses a test pipe name and a test state folder,
# so a real daemon, if one ever runs, is not disturbed. Run it from PowerShell 7:
#   pwsh -NoProfile -File tests/daemon-smoke.ps1 -Log <file>
param([string]$Log = "$PSScriptRoot\..\docs\runs\daemon-smoke.txt")

$ErrorActionPreference = 'Continue'
$H = (Resolve-Path "$PSScriptRoot\..\headroom.exe").Path
$scratch = Join-Path ([IO.Path]::GetTempPath()) ("headroom-smoke-" + $PID)
New-Item -ItemType Directory -Force $scratch | Out-Null
$env:HEADROOM_STATE = Join-Path $scratch 'state'
$env:HEADROOM_PIPE = '\\.\pipe\headroom-smoke-' + $PID
# Roomy, scripted readings of memory and free space (F41): this test is not about the ladder, and on
# a machine short of memory the test daemon's own ladder would hold the test's commands at its gate.
New-Item -ItemType Directory -Force $scratch | Out-Null
$env:HEADROOM_TEST_MEMORY = Join-Path $scratch 'memory-roomy.txt'
Set-Content -Path $env:HEADROOM_TEST_MEMORY -Value ('{0} {1} {2} {3}' -f 48GB, 30GB, 96GB, 64GB)
$env:HEADROOM_TEST_DISK = Join-Path $scratch 'disk-roomy.txt'
Set-Content -Path $env:HEADROOM_TEST_DISK -Value ('T:\ {0} {1}' -f 500GB, 1000GB)
$pipeShort = 'headroom-smoke-' + $PID
Set-Content -Path $Log -Value "# headroom daemon smoke, $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss'); state $env:HEADROOM_STATE; pipe $env:HEADROOM_PIPE"
function Say([string]$s) { Add-Content -Path $Log -Value $s; Write-Output $s }
function Hex($v) { '0x{0:X}' -f [int64]$v }
function Members($root) { @(Get-CimInstance Win32_Process -Filter "ParentProcessId=$root") }
function RawCall([string]$line) {
    # A pipe client that is not the wrapper: for the refusal checks.
    $c = [System.IO.Pipes.NamedPipeClientStream]::new('.', $pipeShort, [System.IO.Pipes.PipeDirection]::InOut)
    try {
        $c.Connect(2000)
        $w = [System.IO.StreamWriter]::new($c); $w.AutoFlush = $true; $w.WriteLine($line)
        $r = [System.IO.StreamReader]::new($c); return $r.ReadLine()
    } finally { $c.Dispose() }
}
$fail = 0
function Expect([bool]$ok, [string]$what) { if ($ok) { Say "  ok    $what" } else { Say "  FAIL  $what"; $script:fail++ } }
$masks = @{0 = '0xFFFF'; 1 = '0xFFFC'; 2 = '0xFFF0'; 3 = '0xFFC0'; 4 = '0xFF00'}   # this CPU, the first cores kept for the user (D38)
$logFile = Join-Path $env:HEADROOM_STATE 'log.jsonl'
function Ms($sw) { [math]::Round($sw.Elapsed.TotalMilliseconds, 1) }
function Stats($a) {
    $s = @($a | Sort-Object)
    '{0} / {1} / {2} ms (min / median / max of {3})' -f $s[0], $s[[int][math]::Floor($s.Count / 2)], $s[-1], $s.Count
}

Say "== 1. no daemon: status says so"
& $H status 2>&1 | ForEach-Object { Say "  $_" }
Expect ($LASTEXITCODE -eq 2) 'status exits 2 with no daemon'
$about = & $H --about | ConvertFrom-Json
Expect (-not $about.health.ok) "--about reports no daemon: $($about.health.detail)"

Say "== 2. a daemon at Normal priority, fence kept while locked (--no-away), 120 s at most"
$d = Start-Process -FilePath $H -ArgumentList 'daemon --seconds 120 --no-raise --no-away --level 2' -PassThru -NoNewWindow -RedirectStandardError (Join-Path $scratch 'daemon1.txt')
Start-Sleep -Milliseconds 1500
$st = & $H status --json | ConvertFrom-Json
Say "  status: $(& $H status)"
Expect ($st.ok -and $st.level -eq 2 -and $st.fence -eq $masks[2]) "the daemon answers: level 2, fence $($masks[2])"
$guard = $st.guard
Expect ($null -ne (Get-Process -Id $guard -ErrorAction SilentlyContinue)) "its guard runs (pid $guard)"
$about = & $H --about | ConvertFrom-Json
Expect ($about.health.ok -and $about.health.detail -match "daemon $($d.Id)") "--about reports it: $($about.health.detail)"
# A turn with no tree sets no fence, so what it costs beyond a ping is the journal save and the log
# line. Section 4b times the same turn with a tree, for the difference.
$emptyMs = @(); $basePing = @()
for ($i = 0; $i -lt 10; $i++) {
    $sw = [Diagnostics.Stopwatch]::StartNew(); RawCall '{"op":"ping"}' | Out-Null; $basePing += Ms $sw
    $sw = [Diagnostics.Stopwatch]::StartNew(); RawCall ('{"op":"level","value":' + @(3, 2)[$i % 2] + '}') | Out-Null; $emptyMs += Ms $sw
}
Say "  no tree yet: a ping over the pipe $(Stats $basePing); a turn $(Stats $emptyMs)"

Say "== 3. a tree through the wrapper"
$w = Start-Process -FilePath $H -ArgumentList 'run -- cmd /c "ping -n 60 127.0.0.1 >nul"' -PassThru -NoNewWindow -RedirectStandardError (Join-Path $scratch 'run1.txt')
Start-Sleep -Milliseconds 1500
$st = & $H status --json | ConvertFrom-Json
$root = $st.trees[0].root
$p = Get-Process -Id $root
$ping = (Members $root | Where-Object Name -eq 'PING.EXE' | Select-Object -First 1).ProcessId
$q = Get-Process -Id $ping
Say ("  tree: root cmd {0}, members {1}; ping {2}" -f $root, $st.trees[0].members, $ping)
Expect ((Hex $p.ProcessorAffinity) -eq $masks[2] -and "$($p.PriorityClass)" -eq 'BelowNormal') "the root runs Below Normal on the fence ($($masks[2]))"
Expect ((Hex $q.ProcessorAffinity) -eq $masks[2] -and "$($q.PriorityClass)" -eq 'BelowNormal') 'so does the ping it started'
Expect ((Get-Content (Join-Path $env:HEADROOM_STATE 'journal.jsonl')).Count -eq 2) 'the journal lists the tree'

Say "== 3b. a Node tree through the wrapper keeps every descendant (spec 15)"
$node = (Get-Command node -ErrorAction SilentlyContinue).Source
$script = (Resolve-Path "$PSScriptRoot\..\spikes\t01_tree.js" -ErrorAction SilentlyContinue).Path
if ($node -and $script) {
    $dir = Join-Path $scratch 'node'
    New-Item -ItemType Directory -Force $dir | Out-Null
    $nw = Start-Process -FilePath $H -ArgumentList ('run -- "' + $node + '" "' + $script + '" root "' + $dir + '" r0') -PassThru -NoNewWindow -RedirectStandardError (Join-Path $scratch 'run-node.txt')
    $t0 = Get-Date
    do { Start-Sleep -Milliseconds 200; $recs = @(Get-ChildItem $dir -Filter 'rec-*.json' -ErrorAction SilentlyContinue) } until ($recs.Count -ge 6 -or ((Get-Date) - $t0).TotalSeconds -gt 15)
    New-Item -ItemType File (Join-Path $dir 'go2') | Out-Null
    do { Start-Sleep -Milliseconds 200; $recs = @(Get-ChildItem $dir -Filter 'rec-*.json' -ErrorAction SilentlyContinue) } until ($recs.Count -ge 11 -or ((Get-Date) - $t0).TotalSeconds -gt 30)
    Start-Sleep -Milliseconds 500
    $nodePids = @($recs | ForEach-Object { (Get-Content $_.FullName | ConvertFrom-Json).pid })
    $nodeRoot = @($recs | ForEach-Object { Get-Content $_.FullName | ConvertFrom-Json } | Where-Object role -eq 'root')[0].pid
    $st = & $H status --json | ConvertFrom-Json
    $tree = @($st.trees | Where-Object root -eq $nodeRoot)[0]
    $outside = @($nodePids | Where-Object { $tree.pids -notcontains $_ })
    Say ("  {0} node processes recorded (two rounds, detached ones included); the tree holds {1} members; outside it: {2}" -f $nodePids.Count, $tree.members, ($(if ($outside.Count) { $outside -join ',' } else { 'none' })))
    Expect ($nodePids.Count -eq 11 -and $outside.Count -eq 0) 'every node process is in the tree'
    New-Item -ItemType File (Join-Path $dir 'stop') | Out-Null
    $nw.WaitForExit(10000) | Out-Null
    foreach ($n in $nodePids) { Stop-Process -Id $n -Force -ErrorAction SilentlyContinue }
} else {
    Say "  skipped: node or spikes\t01_tree.js not found"
}

Say "== 4. the knob"
foreach ($lv in 4, 0, 2) {
    $out = & $H level $lv
    Start-Sleep -Milliseconds 300
    $p.Refresh(); $q.Refresh()
    $want = $masks[$lv]
    Say "  headroom level $lv -> $out"
    Expect ((Hex $p.ProcessorAffinity) -eq $want -and (Hex $q.ProcessorAffinity) -eq $want) "level $lv puts the whole tree on $want"
}

Say "== 4b. knob latency (spec 15: a turn takes effect within 100 ms)"
# Each turn is timed from the request to the reply, and a member of the tree is read right after
# the reply: the daemon sets the fence before it answers, so the turn has landed by then or it is
# late. The idle baseline is a ping over the same pipe, which changes nothing.
$pingMs = @(); $pipeMs = @(); $cliMs = @(); $late = 0
for ($i = 0; $i -lt 10; $i++) {
    $sw = [Diagnostics.Stopwatch]::StartNew(); RawCall '{"op":"ping"}' | Out-Null; $pingMs += Ms $sw
    $lv = @(4, 0)[$i % 2]
    $sw = [Diagnostics.Stopwatch]::StartNew(); RawCall ('{"op":"level","value":' + $lv + '}') | Out-Null; $pipeMs += Ms $sw
    $q.Refresh(); if ((Hex $q.ProcessorAffinity) -ne $masks[$lv]) { $late++ }
    $lv = @(3, 1)[$i % 2]
    $sw = [Diagnostics.Stopwatch]::StartNew(); & $H level $lv | Out-Null; $cliMs += Ms $sw
    $q.Refresh(); if ((Hex $q.ProcessorAffinity) -ne $masks[$lv]) { $late++ }
}
Say "  idle baseline, a ping over the pipe:              $(Stats $pingMs)"
Say "  a turn over the pipe (a hotkey in the daemon is faster still): $(Stats $pipeMs)"
Say "  a turn by 'headroom level' (a process start included): $(Stats $cliMs)"
Expect ($late -eq 0) 'every turn had reached a member of the tree by the time its reply came back'
Expect (($pipeMs | Measure-Object -Maximum).Maximum -lt 100) 'every turn over the pipe took effect within 100 ms'

Say "== 4c. twenty turns in a second leave the correct final state (spec 15)"
& $H level 2 | Out-Null
$before = @(Get-Content $logFile).Count
# From level 2: up six (two land, four hit the end stop), down nine (four land), up three, down two.
$turns = @(1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1, -1, -1, -1, -1, 1, 1, 1, -1, -1)
$sw = [Diagnostics.Stopwatch]::StartNew()
foreach ($t in $turns) { RawCall ('{"op":"level","delta":' + $t + '}') | Out-Null }
$burst = Ms $sw
$st = & $H status --json | ConvertFrom-Json
$p.Refresh(); $q.Refresh()
$logged = @(Get-Content $logFile | Select-Object -Skip $before | ForEach-Object { $_ | ConvertFrom-Json } | Where-Object event -eq 'level')
Say ("  {0} turns in {1} ms; final level {2}, fence {3}; root {4}, ping {5}; {6} level changes logged" -f $turns.Count, $burst, $st.level, $st.fence, (Hex $p.ProcessorAffinity), (Hex $q.ProcessorAffinity), $logged.Count)
Expect ($burst -lt 1000) 'the twenty turns fit in one second'
Expect ($st.level -eq 1 -and $st.fence -eq $masks[1] -and (Hex $p.ProcessorAffinity) -eq $masks[1] -and (Hex $q.ProcessorAffinity) -eq $masks[1]) 'the final state is level 1 in the daemon, the root and its child'
Expect ($logged.Count -eq 11 -and $logged[-1].to -eq 1) 'the log has one line for each turn that moved the level (11 of 20), the last one to 1'
& $H level 2 | Out-Null

Say "== 5. the pipe refuses what it should"
function RunReq($procId) {
    $t = (Get-Process -Id $procId).StartTime.ToFileTimeUtc()
    '{"op":"run","pid":' + $procId + ',"created":' + $t + ',"orig_class":32,"orig_io":2,"orig_mem":5,"set_class":16384,"set_io":1,"set_mem":2}'
}
$reply = RawCall (RunReq $ping)
Say "  the ping inside the tree (cmd's child, not this script's): $reply"
Expect ($reply -match "not the caller's child") 'refused by the parent check (invariant 5)'
$reply = RawCall (RunReq $guard)
Say "  the guard: $reply"
Expect ($reply -match 'never touched') 'refused: headroom never touches its own guard'
$reply = RawCall (RunReq $d.Id)
Say "  the daemon itself (this script's child): $reply"
Expect ($reply -match 'never touched') 'refused: headroom never touches itself (5.0)'
$other = Start-Process -FilePath 'cmd.exe' -ArgumentList '/c "ping -n 20 127.0.0.1 >nul"' -PassThru -WindowStyle Hidden
Start-Sleep -Milliseconds 500
$reply = RawCall (RunReq $other.Id)
Say "  a running child of this script: $reply"
Expect ($reply -match 'just started') 'refused: only a process created suspended and not yet resumed'
Stop-Process -Id $other.Id -Force -ErrorAction SilentlyContinue
Get-CimInstance Win32_Process -Filter "ParentProcessId=$($other.Id)" | ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
$reply = RawCall ('{"op":"run","pid":' + $root + ',"created":1,"orig_class":32,"orig_io":2,"orig_mem":5,"set_class":16384,"set_io":1,"set_mem":2}')
Say "  the tree's root with a creation time that does not match: $reply"
Expect ($reply -match 'no such process') 'refused: a PID alone names nothing'
$reply = RawCall ('{"op":"run","pid":' + $root + ',"created":1,"orig_class":16384,"orig_io":1,"orig_mem":2,"set_class":32,"set_io":2,"set_mem":5}')
Say "  a run request that would raise: $reply"
Expect ($reply -match 'only lower') 'refused'
$reply = RawCall 'not json'
Expect ($reply -match 'bad request') 'garbage is refused'

Say "== 5b. the guard is killed: the daemon starts a new one and hands it every tree job"
$oldGuard = $guard
Stop-Process -Id $oldGuard -Force
$t0 = Get-Date
do { Start-Sleep -Milliseconds 100; $st = & $H status --json | ConvertFrom-Json } until ($st.guard -ne $oldGuard -or ((Get-Date) - $t0).TotalSeconds -gt 5)
$ms = [int]((Get-Date) - $t0).TotalMilliseconds
$guard = $st.guard
Start-Sleep -Milliseconds 300
$jl = @(Get-Content (Join-Path $env:HEADROOM_STATE 'journal.jsonl') | ForEach-Object { $_ | ConvertFrom-Json })
$handles = @($jl | Select-Object -Skip 1 | ForEach-Object { '0x{0:X}' -f [int64]$_.guard })
Say ("  old guard {0}, new guard {1} after {2} ms; the journal names guard {3}, with handles {4}" -f $oldGuard, $guard, $ms, $jl[0].guard_pid, ($handles -join ','))
Expect ($guard -ne $oldGuard -and $null -ne (Get-Process -Id $guard -ErrorAction SilentlyContinue)) 'a new guard runs'
Expect ($jl[0].guard_pid -eq $guard -and $handles.Count -ge 1 -and $handles -notcontains '0x0') 'the journal names the new guard, and every tree record carries a handle inside it'

Say "== 6. the daemon is killed: the guard (the replacement from 5b) restores"
Stop-Process -Id $d.Id -Force
$t0 = Get-Date
do {
    Start-Sleep -Milliseconds 100
    $p.Refresh(); $q.Refresh()
    $done = (Hex $p.ProcessorAffinity) -eq '0xFFFF' -and "$($p.PriorityClass)" -eq 'Normal' -and "$($q.PriorityClass)" -eq 'Normal'
} until ($done -or ((Get-Date) - $t0).TotalSeconds -gt 5)
$ms = [int]((Get-Date) - $t0).TotalMilliseconds
Say ("  after the kill: root {0} {1}, ping {2} {3}, after {4} ms" -f (Hex $p.ProcessorAffinity), $p.PriorityClass, (Hex $q.ProcessorAffinity), $q.PriorityClass, $ms)
Expect ($done -and $ms -le 2000) 'within 2 s every fence is lifted and every class put back (spec 15, D19)'
Start-Sleep -Milliseconds 500
Say "  journal: $(Get-Content (Join-Path $env:HEADROOM_STATE 'journal.jsonl') -First 1)"
Expect ($null -eq (Get-Process -Id $guard -ErrorAction SilentlyContinue)) 'the guard has left'
Stop-Process -Id $ping -Force -ErrorAction SilentlyContinue
Stop-Process -Id $root -Force -ErrorAction SilentlyContinue
$w.WaitForExit(5000) | Out-Null
Say "  the wrapper returned $($w.ExitCode) once its command was ended"

Say "== 7. a clean exit restores by itself; on the way, what the daemon and its guard cost with one idle tree"
$d2 = Start-Process -FilePath $H -ArgumentList 'daemon --seconds 14 --no-raise --no-away' -PassThru -NoNewWindow -RedirectStandardError (Join-Path $scratch 'daemon2.txt')
Start-Sleep -Milliseconds 1500
$w2 = Start-Process -FilePath $H -ArgumentList 'run -- cmd /c "ping -n 30 127.0.0.1 >nul"' -PassThru -NoNewWindow -RedirectStandardError (Join-Path $scratch 'run2.txt')
Start-Sleep -Milliseconds 1500
$st = & $H status --json | ConvertFrom-Json
$root2 = $st.trees[0].root
$p2 = Get-Process -Id $root2
Expect ((Hex $p2.ProcessorAffinity) -eq $masks[2]) 'the second tree is fenced'
# Nothing talks to the daemon for 8 s: what it spends is its own loop (focus, lock, audio, the
# exemption check) and what the guard spends is its journal poll. CPU is counted in cycles
# (QueryProcessCycleTime, at the TSC's nominal rate): TotalProcessorTime is charged a whole clock
# tick (15.6 ms) at a time, so over a few seconds it can only say 0, 1 or 2 ticks. Both are shown.
Add-Type -Namespace HR -Name K -MemberDefinition '[DllImport("kernel32.dll")] public static extern bool QueryProcessCycleTime(IntPtr h, out ulong cycles);'
$hz = 1e6 * (Get-ItemProperty 'HKLM:\HARDWARE\DESCRIPTION\System\CentralProcessor\0').'~MHz'
function Cycles($proc) { $c = [uint64]0; [void][HR.K]::QueryProcessCycleTime($proc.Handle, [ref]$c); [double]$c }
$g2 = Get-Process -Id $st.guard
$d2.Refresh(); $g2.Refresh()
$c1 = Cycles $d2; $gc1 = Cycles $g2
$t1 = $d2.TotalProcessorTime.TotalMilliseconds; $gt1 = $g2.TotalProcessorTime.TotalMilliseconds
$sw = [Diagnostics.Stopwatch]::StartNew()
Start-Sleep -Seconds 8
$d2.Refresh(); $g2.Refresh()
$wall = $sw.Elapsed.TotalSeconds
$dPct = [math]::Round(100 * ((Cycles $d2) - $c1) / $hz / $wall, 3)
$gPct = [math]::Round(100 * ((Cycles $g2) - $gc1) / $hz / $wall, 3)
$dTick = [math]::Round(100 * ($d2.TotalProcessorTime.TotalMilliseconds - $t1) / 1000 / $wall, 3)
$gTick = [math]::Round(100 * ($g2.TotalProcessorTime.TotalMilliseconds - $gt1) / 1000 / $wall, 3)
Say ("  over {0:N1} s, by cycles: daemon {1}% of one core, guard {2}% (by clock ticks: {3}% and {4}%)" -f $wall, $dPct, $gPct, $dTick, $gTick)
Say ("  memory: daemon private {0:N1} MB, working set {1:N1} MB; guard private {2:N1} MB, working set {3:N1} MB" -f ($d2.PrivateMemorySize64 / 1MB), ($d2.WorkingSet64 / 1MB), ($g2.PrivateMemorySize64 / 1MB), ($g2.WorkingSet64 / 1MB))
# The bar is 1% of ONE core, an eighth of what spec 15 allows (0.5% of the machine, 8% of one core
# here). It was 0.5% until stage 2: reading memory and free space once a second took the idle
# daemon from 0.37% to 0.52% of one core (2026-12-02, F38), and a bar that sits on the measurement
# fails on noise.
Expect ($dPct -lt 1.0 -and $d2.PrivateMemorySize64 -lt 30MB) 'the daemon stays under 1% of ONE core (spec 15 allows 0.5% of the machine, eight times that) and under 30 MB'
$d2.WaitForExit(20000) | Out-Null
$p2.Refresh()
Say ("  after the daemon's own exit: root {0} {1}" -f (Hex $p2.ProcessorAffinity), $p2.PriorityClass)
Expect ((Hex $p2.ProcessorAffinity) -eq '0xFFFF' -and "$($p2.PriorityClass)" -eq 'Normal') 'restored by the daemon itself'
Say "  journal: $(Get-Content (Join-Path $env:HEADROOM_STATE 'journal.jsonl') -First 1)"
foreach ($m in Members $root2) { Stop-Process -Id $m.ProcessId -Force -ErrorAction SilentlyContinue }
Stop-Process -Id $root2 -Force -ErrorAction SilentlyContinue
$w2.WaitForExit(5000) | Out-Null

Say "== 8. the enforcement log (invariant 8) and why"
$events = @(Get-Content $logFile | ForEach-Object { $_ | ConvertFrom-Json })
$counts = @($events | Group-Object event | Sort-Object Name | ForEach-Object { "$($_.Name) $($_.Count)" })
Say "  $($events.Count) lines: $($counts -join ', ')"
Expect (@($events | Where-Object { $_.event -ne 'daemon_start' -and -not $_.why }).Count -eq 0) 'every action and every refusal carries its reason'
Expect (@($events | Where-Object { -not $_.t }).Count -eq 0) 'every line carries its time'
$n = @{}; foreach ($g in ($events | Group-Object event)) { $n[$g.Name] = $g.Count }
Expect ($n['daemon_start'] -eq 2 -and $n['daemon_stop'] -eq 1) 'two daemons started; one stopped cleanly (the other was killed)'
Expect ($n['refused'] -eq 6) 'the six run requests section 5 sent were refused, and each is logged'
Expect ($n['guard_restart'] -eq 1 -and $n['guard_restore'] -eq 1) 'the guard restart and the guard restore are logged'
Expect ($n['adopt'] -ge 2 -and $n['restore'] -ge 2) 'adoptions and restores are logged'
$why = @(& $H why $root)
$why | Select-Object -First 10 | ForEach-Object { Say "  $_" }
$whyText = $why -join "`n"
Expect ($whyText -match 'logged action' -and $whyText -match 'adopt' -and $whyText -match 'restore' -and $whyText -match 'refused') "why $root shows its adoption, a refusal naming it, and its restore"
Say "  headroom log --tail 5:"
& $H log --tail 5 | ForEach-Object { Say "    $_" }
$fo = Join-Path $scratch 'follow.txt'
$f = Start-Process -FilePath $H -ArgumentList 'log --follow --json --tail 0' -PassThru -NoNewWindow -RedirectStandardOutput $fo
Start-Sleep -Milliseconds 700
Add-Content -Path $logFile -Value '{"t":"x","event":"follow_test","why":"smoke"}'
Start-Sleep -Milliseconds 1200
Stop-Process -Id $f.Id -Force -ErrorAction SilentlyContinue
$f.WaitForExit(2000) | Out-Null
$got = @(Get-Content $fo -ErrorAction SilentlyContinue)
Expect ($got.Count -eq 1 -and $got[0] -match 'follow_test') 'log --follow prints a line appended after it started, and nothing older (--tail 0)'

# A wrapper whose command the test lost track of (an adoption that failed) is still running it, and
# holds its stderr file open: end the command and the wrapper before cleaning up. Only processes
# this script started, found through wrappers it still holds a handle to.
foreach ($proc in @($w, $nw, $w2) | Where-Object { $_ -and -not $_.HasExited }) {
    Say "  ending wrapper $($proc.Id), still running: $(Get-Content (Join-Path $scratch 'run1.txt') -ErrorAction SilentlyContinue)"
    foreach ($child in @(Get-CimInstance Win32_Process -Filter "ParentProcessId=$($proc.Id)")) {
        Get-CimInstance Win32_Process -Filter "ParentProcessId=$($child.ProcessId)" | ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
        Stop-Process -Id $child.ProcessId -Force -ErrorAction SilentlyContinue
    }
    $proc.WaitForExit(5000) | Out-Null
}

Say "== daemon stderr (first run)"
Get-Content (Join-Path $scratch 'daemon1.txt') | ForEach-Object { Say "  $_" }
Say "== daemon stderr (second run)"
Get-Content (Join-Path $scratch 'daemon2.txt') | ForEach-Object { Say "  $_" }
Remove-Item -Recurse -Force $scratch -ErrorAction SilentlyContinue
Say "== $fail failure(s)"
exit $fail
