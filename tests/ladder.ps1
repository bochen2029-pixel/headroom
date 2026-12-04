# tests/ladder.ps1 — stage 2 wired into the daemon: the memory ladder (spec 9) and the disk-space
# watch (spec 11.1), driven through every transition by SCRIPTED sensors.
#
# QUIET: there is no memory or disk pressure here at all. A test daemon at Normal priority, on a
# test pipe, state folder and config file, reads "available commit_used commit_limit total" from a
# file this script rewrites (HEADROOM_TEST_MEMORY) and its volumes' free space from another
# (HEADROOM_TEST_DISK, a volume "T:\" that does not exist). A daemon on the default pipe ignores
# both variables. It acts only on what this script starts.
#   pwsh -NoProfile -File tests/ladder.ps1 [-Log <file>] [-Only a|b|c|d|e|f|g|h]
param([string]$Log = "$PSScriptRoot\..\docs\runs\ladder.txt", [string]$Only = '')

$ErrorActionPreference = 'Continue'
$H = (Resolve-Path "$PSScriptRoot\..\headroom.exe").Path
$scratch = Join-Path ([IO.Path]::GetTempPath()).TrimEnd('\') ("headroom-ladder-" + $PID)
New-Item -ItemType Directory -Force $scratch | Out-Null
$env:HEADROOM_STATE = Join-Path $scratch 'state'
$env:HEADROOM_PIPE = '\\.\pipe\headroom-ladder-' + $PID
$env:HEADROOM_CONFIG = Join-Path $scratch 'headroom.toml'
$env:HEADROOM_TEST_MEMORY = Join-Path $scratch 'memory.txt'
$env:HEADROOM_TEST_DISK = Join-Path $scratch 'disk.txt'
function Say([string]$s) { Add-Content -Path $Log -Value $s; Write-Output $s }
Set-Content -Path $Log -Value "# headroom ladder test, $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss'); state $env:HEADROOM_STATE"
$fail = 0
function Expect([bool]$ok, [string]$what) { if ($ok) { Say "  ok    $what" } else { Say "  FAIL  $what"; $script:fail++ } }
# The condition runs inside this function, so a name used here hides the caller's variable of the
# same name (PowerShell scopes are dynamic): these three are named so that nothing below uses them.
function WaitFor([scriptblock]$waitCondition, [double]$waitSeconds) {
    $waitClock = [Diagnostics.Stopwatch]::StartNew()
    while ($waitClock.Elapsed.TotalSeconds -lt $waitSeconds) { if (& $waitCondition) { return $true }; Start-Sleep -Milliseconds 100 }
    return [bool](& $waitCondition)
}
function Status() { & $H status --json 2>$null | ConvertFrom-Json }
function Events() { @(Get-Content (Join-Path $env:HEADROOM_STATE 'log.jsonl') -ErrorAction SilentlyContinue | ForEach-Object { try { $_ | ConvertFrom-Json } catch { } }) }
# The scripted machine: 64 GiB of RAM and a commit limit of 100 GiB, so the margin is 8 GiB (the
# larger of 4 GiB and 12.5%) and the commit headroom 10 GiB.
function Memory([double]$availableGiB, [double]$commitFreeGiB = 70) {
    $line = '{0} {1} {2} {3}' -f [int64]($availableGiB * 1GB), [int64]((100 - $commitFreeGiB) * 1GB), [int64](100 * 1GB), [int64](64 * 1GB)
    Set-Content -Path $env:HEADROOM_TEST_MEMORY -Value $line
}
function Disk([double]$freeGiB) { Set-Content -Path $env:HEADROOM_TEST_DISK -Value ('T:\ {0} {1}' -f [int64]($freeGiB * 1GB), [int64](1000 * 1GB)) }
function MemLevel() { (Status).memory.level }
function DiskLevel() { @((Status).volumes)[0].level }
$started = [System.Collections.Generic.List[object]]::new()
$runNo = 0
# `headroom <arguments>` in the background, its output and its stderr each in a file.
function Launch([string]$arguments) {
    $script:runNo++
    $o = Join-Path $scratch "out$runNo.txt"
    $e = Join-Path $scratch "err$runNo.txt"
    $p = Start-Process -FilePath $H -ArgumentList $arguments -PassThru -NoNewWindow -RedirectStandardOutput $o -RedirectStandardError $e
    $null = $p.Handle
    $script:started.Add($p)
    [pscustomobject]@{ proc = $p; out = $o; err = $e }
}
function Text([string]$file) { (Get-Content $file -ErrorAction SilentlyContinue) -join ' ' }
function Lines([string]$file, [string]$like) { @(Get-Content $file -ErrorAction SilentlyContinue | Where-Object { $_ -like $like }).Count }
# A process's memory priority: 5 normal, 2 low (the bucket's), 1 very low (the squeeze's); 0 if it cannot be read.
Add-Type -Namespace HR -Name Native -MemberDefinition '[DllImport("kernel32.dll")] public static extern IntPtr OpenProcess(uint access, bool inherit, uint pid); [DllImport("kernel32.dll")] public static extern bool GetProcessInformation(IntPtr handle, int cls, out uint info, uint size); [DllImport("kernel32.dll")] public static extern bool CloseHandle(IntPtr handle);'
function MemPrio([int]$procId) {
    $handle = [HR.Native]::OpenProcess(0x1000, $false, $procId)
    if ($handle -eq [IntPtr]::Zero) { return 0 }
    $value = [uint32]0
    $read = [HR.Native]::GetProcessInformation($handle, 0, [ref]$value, 4)
    [void][HR.Native]::CloseHandle($handle)
    if ($read) { return [int]$value }
    return 0
}
function AllAt([int]$prio, [int[]]$procIds) { @($procIds | Where-Object { (MemPrio $_) -ne $prio }).Count -eq 0 }
function Want([string]$section) { -not $Only -or $Only -eq $section }
function Tree([object]$t) { (Frozen $t.root) -and (Frozen $t.leaf) }
function Running([object]$t) { -not (Frozen $t.root) -and -not (Frozen $t.leaf) }
# Is something still rewriting the file? A suspended writer's file stops changing. (For a process
# with many threads, such as pwsh, "every thread waits for the reason Suspended" is not a usable
# test: a thread deep in a kernel wait keeps its own wait reason until that wait ends.)
function Rewritten([string]$file) {
    $first = (Get-Item $file -ErrorAction SilentlyContinue).LastWriteTimeUtc
    Start-Sleep -Milliseconds 700
    $second = (Get-Item $file -ErrorAction SilentlyContinue).LastWriteTimeUtc
    return $first -ne $second
}
# Every thread of the process waits for the reason Suspended.
function Frozen([int]$procId) {
    $p = Get-Process -Id $procId -ErrorAction SilentlyContinue
    if (-not $p) { return $false }
    $threads = @($p.Threads)
    return $threads.Count -gt 0 -and @($threads | Where-Object { "$($_.ThreadState)" -ne 'Wait' -or "$($_.WaitReason)" -ne 'Suspended' }).Count -eq 0
}
# A wrapped tree: the wrapper, its root (cmd) and the ping under it.
function Wrapped([string]$command, [bool]$wantLeaf = $true) {
    $w = (Launch "run -- $command").proc
    WaitFor { $script:rootFound = Get-CimInstance Win32_Process -Filter "ParentProcessId=$($w.Id)" | Select-Object -First 1; $null -ne $script:rootFound } 5 | Out-Null
    $root = $script:rootFound
    $leaf = $null
    if ($root -and $wantLeaf) {
        WaitFor { $script:leafFound = Get-CimInstance Win32_Process -Filter "ParentProcessId=$($root.ProcessId)" | Where-Object Name -ne 'conhost.exe' | Select-Object -First 1; $null -ne $script:leafFound } 5 | Out-Null
        $leaf = $script:leafFound
    }
    [pscustomobject]@{ wrapper = $w; root = if ($root) { [int]$root.ProcessId } else { 0 }; leaf = if ($leaf) { [int]$leaf.ProcessId } else { 0 } }
}
# A stand-in for a harness session's tool tree: a copy of cmd running ping, started through a
# parent that exits at once, so nothing of this script's is its ancestor. --act is scoped to it.
function StandInRun([string]$name, [string]$inner, [string]$leafName) {
    $worker = Join-Path $scratch "$name.exe"
    Copy-Item "$env:SystemRoot\System32\cmd.exe" $worker
    Start-Process -FilePath "$env:SystemRoot\System32\cmd.exe" -ArgumentList "/c start `"`" /b `"$worker`" /c $inner" -WindowStyle Hidden
    WaitFor { $script:standInFound = Get-CimInstance Win32_Process | Where-Object { $_.ExecutablePath -eq $worker } | Select-Object -First 1; $null -ne $script:standInFound } 5 | Out-Null
    $root = [int]$script:standInFound.ProcessId
    WaitFor { $script:leafProc = Get-CimInstance Win32_Process -Filter "ParentProcessId=$root" | Where-Object Name -eq $leafName | Select-Object -First 1; $null -ne $script:leafProc } 8 | Out-Null
    [pscustomobject]@{ root = $root; leaf = if ($script:leafProc) { [int]$script:leafProc.ProcessId } else { 0 }; path = $worker }
}
function StandIn([string]$name) { StandInRun $name 'ping -n 400 127.0.0.1 >nul' 'PING.EXE' }
function StartDaemon([string]$more) {
    $script:runNo++
    $d = Start-Process -FilePath $H -ArgumentList "daemon --seconds 600 --no-raise --no-away $more" -PassThru -NoNewWindow -RedirectStandardError (Join-Path $scratch "daemon$runNo.txt")
    $null = $d.Handle
    $script:started.Add($d)
    WaitFor { (Status).ok } 5 | Out-Null
    $d
}

try {
    # A short tick, so the test does not wait on the clock more than the ladder's own hold times ask.
    $cfgBase = @('[general]', 'tick_ms = 200', 'snapshot_ms = 400')
    # gate_wait_s = 0 for the sections that start trees while memory is short.
    $cfg = $cfgBase + @('[ram]', 'gate_wait_s = 0')
    Set-Content -Path $env:HEADROOM_CONFIG -Encoding utf8 -Value $cfgBase
    Memory 20
    Disk 20

    if (Want 'a') {
    Say "== (a) the sensors, the status and the log: every level up and down, by script"
    $d = StartDaemon '--level 2'
    Expect (WaitFor { $s = Status; $s.memory.read -and @($s.volumes).Count -eq 1 } 4) 'the daemon reads memory and one volume'
    $st = Status
    Say ("  status: " + ((& $H status) -join ' '))
    Expect ($st.memory.scripted -and $st.memory.level -eq 0 -and -not $st.memory.gate -and $st.memory.margin -eq 8GB -and
            $st.memory.commit_headroom -eq 10GB -and $st.memory.available -eq 20GB) 'scripted: 20 GiB available against a margin of 8, level 0, the gate open'
    Expect (@($st.volumes)[0].root -eq 'T:\' -and @($st.volumes)[0].level -eq 'ok' -and @($st.volumes)[0].warn_free -eq 15GB -and
            @($st.volumes)[0].critical_free -eq 5GB -and $st.alert -eq '') 'the scripted volume T:\ is ok against warn 15 GiB and critical 5 GiB (D29)'

    Memory 7
    Expect (WaitFor { $s = Status; $s.memory.level -eq 1 -and $s.memory.gate } 3) 'below the margin: level 1 at once, the gate shut'
    Memory 5
    Expect (WaitFor { (MemLevel) -eq 2 } 3) 'below three quarters of the margin: level 2'
    Memory 3
    Start-Sleep -Milliseconds 1500
    Expect ((MemLevel) -eq 2) 'below half the margin, but not yet for 3 s: still level 2'
    Expect (WaitFor { (MemLevel) -eq 3 } 5) 'below half the margin for 3 s: level 3'
    Expect ((Status).alert -like '*memory short*') 'at level 3 the status carries an alert (the tray turns amber on it)'
    Memory 20 5
    Expect (WaitFor { (MemLevel) -eq 3 } 1) 'memory back, but commit short (5 GiB free of a 10 GiB headroom): level 3 holds'
    Memory 20
    Start-Sleep -Milliseconds 2500
    Expect ((MemLevel) -eq 3) 'everything clear, but not yet for 5 s: the level holds (invariant 9)'
    Expect (WaitFor { $s = Status; $s.memory.level -eq 0 -and -not $s.memory.gate -and $s.alert -eq '' } 6) 'clear for 5 s: level 0, the gate open, the alert gone'

    Disk 14
    Expect (WaitFor { (DiskLevel) -eq 'warn' } 3) 'free space below 15 GiB: warn'
    Disk 4
    Expect (WaitFor { $v = @((Status).volumes)[0]; $v.level -eq 'critical' -and $v.writers_held } 3) 'below 5 GiB: critical at once, the writers held'
    Expect ((Status).alert -like '*T:\*nearly full*') 'at critical the status carries an alert naming the volume'
    Disk 10
    Start-Sleep -Milliseconds 1500
    Expect ((DiskLevel) -eq 'critical') 'back between the two lines: still critical (the band is the hysteresis)'
    Disk 16
    Expect (WaitFor { $v = @((Status).volumes)[0]; $v.level -eq 'ok' -and -not $v.writers_held } 8) 'above the warn line for 5 s: ok, the writers released'

    $ev = Events
    $ram = @($ev | Where-Object event -eq 'ram_level')
    $disk = @($ev | Where-Object event -eq 'disk_level')
    Say ("  ram levels logged:  " + (($ram | ForEach-Object { "$($_.from)->$($_.to)" }) -join ' '))
    Say ("  disk levels logged: " + (($disk | ForEach-Object { $_.level }) -join ' '))
    Expect ($ram.Count -eq 4 -and @($ram | Where-Object { -not $_.why }).Count -eq 0 -and $ram[2].why -like '*half the margin*') 'every memory level change is in the log with its reason (invariant 8)'
    Expect ($disk.Count -eq 3 -and @($disk | Where-Object { -not $_.why }).Count -eq 0 -and $disk[0].volume -eq 'T:\') 'every disk level change is in the log with its reason'
    Expect (@($ev | Where-Object event -eq 'scripted_sensors').Count -eq 1) 'the log says the sensors were scripted'

    Memory 3
    Expect (WaitFor { (MemLevel) -ge 2 } 3) 'short again: the ladder climbs'
    & $H pause | Out-Null
    Expect (WaitFor { $s = Status; -not $s.enabled -and $s.memory.level -eq 0 -and -not $s.memory.gate } 3) 'with the governor off nothing is judged: level 0, the gate open (6.7)'
    & $H resume | Out-Null
    Expect (WaitFor { (MemLevel) -ge 2 } 3) 'on again, the ladder starts from ok and climbs again'
    Memory 20
    Expect (WaitFor { (MemLevel) -eq 0 } 8) 'and comes down'

    & $H daemon --stop | Out-Null
    $d.WaitForExit(5000) | Out-Null
    Expect ($d.HasExited -and $d.ExitCode -eq 0) 'the daemon stops cleanly'

    }
    if (Want 'b') {
    Say "== (b) the gate (level 1): a launch waits while memory is short"
    Set-Content -Path $env:HEADROOM_CONFIG -Encoding utf8 -Value $cfgBase
    Memory 20
    $d = StartDaemon '--level 2'
    Expect (WaitFor { (Status).memory.read } 4) 'a new daemon reads the scripted memory'
    $r1 = Launch 'run -- cmd.exe /c echo ran-1'
    $r1.proc.WaitForExit(5000) | Out-Null
    Expect ($r1.proc.HasExited -and $r1.proc.ExitCode -eq 0 -and (Text $r1.out) -like '*ran-1*' -and (Lines $r1.err '*waits*') -eq 0) 'with the gate open a wrapped command starts at once'
    Memory 7
    Expect (WaitFor { (Status).memory.gate } 3) 'memory below the margin: the gate is shut'
    $r2 = Launch 'run -- cmd.exe /c echo ran-2'
    Start-Sleep -Milliseconds 2500
    Say "  the waiting wrapper says: $(Text $r2.err)"
    Expect (-not $r2.proc.HasExited -and (Text $r2.out) -eq '' -and (Lines $r2.err '*waits up to 600 s*') -eq 1) 'a wrapped command does not start: it waits, with one line saying why'
    $r3 = Launch 'run --no-wait -- cmd.exe /c echo ran-3'
    $r3.proc.WaitForExit(4000) | Out-Null
    Say "  with --no-wait: exit $($r3.proc.ExitCode): $(Text $r3.err)"
    Expect ($r3.proc.HasExited -and $r3.proc.ExitCode -eq 75 -and (Text $r3.out) -eq '' -and (Text $r3.err) -like '*not started*--no-wait*') '--no-wait fails at once with exit code 75, and nothing is started'
    Memory 20
    $r2.proc.WaitForExit(10000) | Out-Null
    Expect ($r2.proc.HasExited -and $r2.proc.ExitCode -eq 0 -and (Text $r2.out) -like '*ran-2*' -and (Lines $r2.err '*waits*') -eq 1) 'once memory has been clear for 5 s the gate opens and the waiting command runs; it said so once'
    $ev = Events
    $gw = @($ev | Where-Object event -eq 'gate_wait')
    $ad = @($ev | Where-Object event -eq 'adopt') | Select-Object -Last 1
    Expect ($gw.Count -ge 2 -and $gw[0].why -like '*memory is short*' -and $ad.waited_s -ge 4 -and -not $ad.overdue) "the wait is in the log with its reason, and the adoption says it waited $($ad.waited_s) s"

    Set-Content -Path $env:HEADROOM_CONFIG -Encoding utf8 -Value @('[general]', 'tick_ms = 200', 'snapshot_ms = 400', '[ram]', 'gate_wait_s = 2')
    Memory 7
    Expect (WaitFor { $s = Status; $s.memory.gate -and $s.memory.gate_wait_s -eq 2 } 4) 'gate_wait_s = 2 in the config, and the gate shut again'
    $t0 = Get-Date
    $r4 = Launch 'run -- cmd.exe /c echo ran-4'
    $r4.proc.WaitForExit(8000) | Out-Null
    $took = ((Get-Date) - $t0).TotalSeconds
    Say ("  after {0:N1} s: {1}" -f $took, (Text $r4.err))
    Expect ($r4.proc.HasExited -and $r4.proc.ExitCode -eq 0 -and (Text $r4.out) -like '*ran-4*' -and $took -ge 2 -and (Text $r4.err) -like '*starts anyway*') 'after gate_wait_s the command starts anyway, and says so'
    $ad = @(Events | Where-Object event -eq 'adopt') | Select-Object -Last 1
    Expect ($ad.overdue -and $ad.why -like '*waiting its full time*') 'the daemon adopts it all the same, and the log says it was overdue'
    Set-Content -Path $env:HEADROOM_CONFIG -Encoding utf8 -Value @('[general]', 'tick_ms = 200', 'snapshot_ms = 400', '[ram]', 'gate_wait_s = 0')
    Expect (WaitFor { $s = Status; -not $s.memory.gate -and $s.memory.level -ge 1 } 4) 'gate_wait_s = 0: the level stands, but the gate holds nothing'
    $r5 = Launch 'run -- cmd.exe /c echo ran-5'
    $r5.proc.WaitForExit(5000) | Out-Null
    Expect ($r5.proc.HasExited -and $r5.proc.ExitCode -eq 0 -and (Text $r5.out) -like '*ran-5*' -and (Lines $r5.err '*waits*') -eq 0) 'and a wrapped command starts at once'
    Set-Content -Path $env:HEADROOM_CONFIG -Encoding utf8 -Value @('[general]', 'tick_ms = 200', 'snapshot_ms = 400')
    & $H daemon --stop | Out-Null
    $d.WaitForExit(5000) | Out-Null
    $t0 = Get-Date
    $r6 = Launch 'run -- cmd.exe /c echo ran-6'
    $r6.proc.WaitForExit(5000) | Out-Null
    $took = ((Get-Date) - $t0).TotalSeconds
    Expect ($r6.proc.HasExited -and $r6.proc.ExitCode -eq 0 -and (Text $r6.out) -like '*ran-6*' -and $took -lt 3 -and (Text $r6.err) -like '*no daemon*') 'with no daemon nothing ever waits (invariant 6)'

    }
    if (Want 'c') {
    Say "== (c) the squeeze (level 2): the bucket's memory priority one step lower, and what a restore puts back"
    Set-Content -Path $env:HEADROOM_CONFIG -Encoding utf8 -Value $cfg
    Memory 20
    $s1 = StandIn 'worker1'
    $d = StartDaemon "--level 2 --act --act-only-under $($s1.root)"
    & $H tag $s1.root heavy | Out-Null
    $t1 = Wrapped 'cmd.exe /c ping -n 400 127.0.0.1'
    $bucket = @($s1.root, $s1.leaf, $t1.root, $t1.leaf)
    # Upper bounds, not delays: under load the stand-in's demotion and the squeeze can take a while to
    # be seen (both flaked once on 2026-12-03 with 6 s and 4 s); a fast run passes as fast as before.
    Expect (WaitFor { AllAt 2 $bucket } 20) 'in the bucket, a stand-in tree and a launched tree run at low memory priority (2)'
    Start-Sleep -Milliseconds 2500   # a process watched for under a second is not called idle yet
    Memory 5
    Expect (WaitFor { AllAt 1 $bucket } 12) 'level 2: every one of them drops to very low (1)'
    $journal = Get-Content (Join-Path $env:HEADROOM_STATE 'journal.jsonl') -Raw
    Expect ($journal -like '*"squeeze_mem":1*' -and $journal -like '*"set_mem":2*') 'the journal names both values: what headroom set (2) and the squeeze (1)'
    $t2 = Wrapped 'cmd.exe /c ping -n 400 127.0.0.1'
    Expect (WaitFor { AllAt 1 @($t2.root, $t2.leaf) } 4) 'a tree started while it lasts is squeezed too'
    $ev = Events
    $sq = @($ev | Where-Object { $_.event -eq 'squeeze' -and -not $_.more }) | Select-Object -Last 1
    $sqMore = @($ev | Where-Object { $_.event -eq 'squeeze' -and $_.more }) | Select-Object -Last 1
    $tr = @($ev | Where-Object event -eq 'trim') | Select-Object -Last 1
    Expect ($sqMore -and $sqMore.processes -ge 2 -and $sqMore.why -like '*entered the bucket since*') 'and that later squeeze is in the log too, with its reason (invariant 8)'
    Say "  squeeze: $($sq.processes) process(es) lowered; trim: $($tr.processes) process(es) ($($tr.in_idle_launched_trees) in $($tr.idle_launched_trees) idle launched tree(s), $($tr.idle_demoted) idle demoted, $($tr.could_not) could not), working sets $([int]($tr.working_set_before / 1MB)) MB -> $([int]($tr.working_set_after / 1MB)) MB"
    Expect ($sq -and $sq.processes -ge 4 -and $sq.why -like '*very low*' -and $tr -and $tr.in_idle_launched_trees -ge 2 -and $tr.idle_demoted -eq 2 -and $tr.working_set_after -lt $tr.working_set_before) 'the squeeze is in the log with its reason, and the trim reached the idle launched tree and exactly the two idle processes headroom demoted'
    Stop-Process -Id $d.Id -Force
    Expect (WaitFor { AllAt 5 ($bucket + @($t2.root, $t2.leaf)) } 4) 'the daemon killed while squeezed: the guard puts every ORIGINAL (normal, 5) back, from very low'

    $d = StartDaemon "--level 2 --act --act-only-under $($s1.root)"
    & $H tag $s1.root heavy | Out-Null
    $t3 = Wrapped 'cmd.exe /c ping -n 400 127.0.0.1'
    $bucket = @($s1.root, $s1.leaf, $t3.root, $t3.leaf)
    Expect (WaitFor { AllAt 1 $bucket } 6) 'a new daemon, memory still short: what enters the bucket is squeezed'
    Memory 20
    Expect (WaitFor { AllAt 2 $bucket } 9) 'memory clear for 5 s: the squeeze is lifted, back to what headroom had set (2)'
    Expect (@(Events | Where-Object event -eq 'unsqueeze').Count -ge 1 -and (Get-Content (Join-Path $env:HEADROOM_STATE 'journal.jsonl') -Raw) -notlike '*"squeeze_mem":1*') 'the lift is in the log, and the journal no longer names a squeeze'
    Memory 5
    Expect (WaitFor { AllAt 1 $bucket } 4) 'short again: squeezed again'
    & $H tag $s1.root protect | Out-Null
    Expect (WaitFor { AllAt 5 @($s1.root, $s1.leaf) } 5) 'a tree released while squeezed gets its original back (5), not what headroom had set'
    & $H pause | Out-Null
    Expect (WaitFor { AllAt 5 @($t3.root, $t3.leaf) } 3) 'the governor turned off while squeezed: the launched tree is back at its original'
    & $H resume | Out-Null
    Expect (WaitFor { AllAt 1 @($t3.root, $t3.leaf) } 5) 'on again with memory still short: its limits return, squeezed'
    & $H daemon --stop | Out-Null
    $d.WaitForExit(5000) | Out-Null
    Expect ($d.HasExited -and (AllAt 5 @($t3.root, $t3.leaf))) 'a clean exit while squeezed puts the original back'
    foreach ($procId in @($s1.root, $s1.leaf, $t1.root, $t1.leaf, $t2.root, $t2.leaf, $t3.root, $t3.leaf)) { Stop-Process -Id $procId -Force -ErrorAction SilentlyContinue }
    Memory 20

    }
    if (Want 'd') {
    Say "== (d) level 3: the newest bucket tree is paused, then one more every 3 s; the oldest resumes first"
    Set-Content -Path $env:HEADROOM_CONFIG -Encoding utf8 -Value $cfg
    Memory 20
    # Four bucket trees, oldest first: two stand-in trees (demoted by tag), a launched tree, and a
    # launched tree that holds a listening socket, which must never be paused (D41).
    $a1 = StandIn 'worker3'
    $a2 = StandIn 'worker4'
    $d = StartDaemon "--level 2 --act --act-only-under $($a1.root),$($a2.root)"
    & $H tag $a1.root heavy | Out-Null
    & $H tag $a2.root heavy | Out-Null
    $b1 = Wrapped 'cmd.exe /c ping -n 400 127.0.0.1'
    $listenScript = Join-Path $scratch 'listen.ps1'
    $listenReady = Join-Path $scratch 'listen-ready.txt'
    # The stand-in says when its socket listens (a file, written right after Start), so that a slow
    # pwsh start or a slow Get-NetTCPConnection under load is waited for, not taken for a failure.
    Set-Content -Path $listenScript -Encoding utf8 -Value @('$l = [System.Net.Sockets.TcpListener]::new([System.Net.IPAddress]::Loopback, 0)', '$l.Start()', "Set-Content -Path '$listenReady' -Value 1", 'Start-Sleep -Seconds 300')
    $srv = Wrapped "pwsh.exe -NoProfile -File `"$listenScript`"" $false
    $listenerUp = (WaitFor { Test-Path $listenReady } 40) -and @(Get-NetTCPConnection -State Listen -OwningProcess $srv.root -ErrorAction SilentlyContinue).Count -gt 0
    Expect ($listenerUp -and (WaitFor { AllAt 2 @($a1.root, $a1.leaf, $a2.root, $a2.leaf, $b1.root, $b1.leaf) } 6)) "four trees in the bucket, the newest of them a server with a listening socket$(if (-not $listenerUp) { ' (THE LISTENER WAS NOT READY within 40 s: the rest of (d) is not judged)' })"
    if ($listenerUp) {
    Memory 3
    Expect (WaitFor { Tree $b1 } 7) 'below half the margin for 3 s: the newest tree that may be paused is suspended (the launched one), every process of it'
    $st = Status
    Expect ((Running $a1) -and (Running $a2) -and -not (Frozen $srv.root) -and @($st.memory.paused) -contains $b1.root -and $st.suspended -ge 2) 'the others run on, and the status lists the tree as paused for memory'
    $journal = Get-Content (Join-Path $env:HEADROOM_STATE 'journal.jsonl') -Raw
    Expect ($journal -like "*`"kind`":`"suspended`",`"pid`":$($b1.leaf),*") 'the journal lists each suspended process (D20)'
    Expect (WaitFor { Tree $a2 } 5) '3 s on, still short: the next newest is suspended (a tree with no job, by its processes)'
    Expect (Running $a1) 'and not yet the oldest'
    Expect (WaitFor { Tree $a1 } 5) '3 s on: the oldest too'
    Expect (-not (Frozen $srv.root)) 'the tree with the listening socket was never suspended (D41)'
    Expect (WaitFor { @(Events | Where-Object { $_.event -eq 'ram_warn' -and $_.why -like '*every bucket tree paused*' }).Count -ge 1 } 7) 'with nothing left to pause and memory still short 3 s after the last pause, it warns: what holds the memory is outside the bucket'
    $ev = Events
    $skipped = @($ev | Where-Object { $_.event -eq 'pause_skipped' -and $_.root -eq $srv.root })
    $pauses = @($ev | Where-Object event -eq 'ram_pause')
    Say ("  paused, in order: " + (($pauses | Select-Object -Last 3 | ForEach-Object { "$($_.root) ($($_.kind), $($_.suspended) suspended, $($_.trimmed) trimmed)" }) -join '; '))
    Expect ($skipped.Count -eq 1 -and $skipped[0].why -like '*listening socket*D41*') 'passing over the server is in the log once, with its reason'
    Expect ($pauses.Count -ge 3 -and @($pauses | Select-Object -Last 3 | ForEach-Object { $_.root }) -join ',' -eq "$($b1.root),$($a2.root),$($a1.root)" -and @($pauses | Where-Object { -not $_.why -or $_.trimmed -lt 1 }).Count -eq 0) 'each pause is in the log, newest first, with its reason, and each paused tree was trimmed'

    Memory 11
    Expect (WaitFor { Running $a1 } 14) 'memory above 1.25 margins for 10 s: the OLDEST paused tree resumes first'
    Expect ((Tree $a2) -and (Tree $b1)) 'the other two stay paused: one at a time'
    & $H pause | Out-Null
    Expect (WaitFor { (Running $a2) -and (Running $b1) } 3) 'the governor turned off: everything the ladder paused is resumed (6.7)'
    Expect (@((Status).memory.paused).Count -eq 0 -and (Status).suspended -eq 0) 'and the ledger is empty'
    & $H resume | Out-Null
    Memory 3
    Expect (WaitFor { Tree $b1 } 8) 'on again and short again: the newest is paused again'
    & $H daemon --stop | Out-Null
    $d.WaitForExit(5000) | Out-Null
    Expect ($d.HasExited -and $d.ExitCode -eq 0 -and (Running $b1)) 'a clean exit resumes what the ladder paused'

    $d = StartDaemon "--level 2 --act --act-only-under $($a1.root),$($a2.root)"
    & $H tag $a1.root heavy | Out-Null
    & $H tag $a2.root heavy | Out-Null
    Expect (WaitFor { Tree $a2 } 9) 'a new daemon, memory still short: it pauses the newest tree it governs'
    Stop-Process -Id $d.Id -Force
    $t0 = Get-Date
    $thawed = WaitFor { Running $a2 } 4
    $ms = ((Get-Date) - $t0).TotalMilliseconds
    Say ("  daemon killed with a ladder-paused tree: {0} within {1:N0} ms" -f $(if ($thawed) { 'nothing frozen' } else { 'STILL FROZEN' }), $ms)
    Expect ($thawed -and $ms -le 2000) 'the daemon killed while the ladder had a tree paused: the guard leaves nothing frozen within 2 s'
    } else {
    Say '  not judged: the listener was not ready, so the order of the pauses (the server passed over) cannot be tested'
    & $H daemon --stop | Out-Null
    $d.WaitForExit(5000) | Out-Null
    }
    foreach ($procId in @($a1.root, $a1.leaf, $a2.root, $a2.leaf, $b1.root, $b1.leaf, $srv.root)) { Stop-Process -Id $procId -Force -ErrorAction SilentlyContinue }
    Memory 20

    }
    if (Want 'e') {
    Say "== (e) the disk watch: at critical the bucket's writers are paused, and resumed once space is back"
    Set-Content -Path $env:HEADROOM_CONFIG -Encoding utf8 -Value $cfg
    Memory 20
    $w1File = Join-Path $scratch 'w1.bin'
    $w2File = Join-Path $scratch 'w2.bin'
    $swFile = Join-Path $scratch 'sw.bin'
    function PausedForDisk() { @(@((Status).volumes)[0].paused).Count }
    # A writer here rewrites ONE 1 MiB file ten times a second: bytes written without disk space used.
    $writerScript = Join-Path $scratch 'writer.ps1'
    Set-Content -Path $writerScript -Encoding utf8 -Value @('param([string]$target)', '$bytes = [byte[]]::new(1MB)', 'while ($true) { [System.IO.File]::WriteAllBytes($target, $bytes); Start-Sleep -Milliseconds 100 }')
    Disk 20
    $sw = StandInRun 'worker5' "pwsh.exe -NoProfile -File $writerScript $(Join-Path $scratch 'sw.bin')" 'pwsh.exe'
    $d = StartDaemon "--level 2 --act --act-only-under $($sw.root)"
    & $H tag $sw.root heavy | Out-Null
    $w1 = Wrapped "pwsh.exe -NoProfile -File $writerScript $(Join-Path $scratch 'w1.bin')" $false
    $q1 = Wrapped 'cmd.exe /c ping -n 400 127.0.0.1'
    $ready = WaitFor { (Test-Path $w1File) -and (Test-Path $swFile) -and (AllAt 2 @($sw.root, $sw.leaf)) } 15
    $w1Writes = Rewritten $w1File
    $swWrites = Rewritten $swFile
    Say "  the stand-in writer: root $($sw.root) at memory priority $(MemPrio $sw.root), its pwsh $($sw.leaf) at $(MemPrio $sw.leaf); ready $ready; the launched writer writes: $w1Writes; the stand-in writes: $swWrites"
    Expect ($ready -and $w1Writes -and $swWrites) 'two writers in the bucket, a launched tree and a demoted one, each rewriting its file; and a quiet launched tree'
    Disk 4
    Expect ((WaitFor { (PausedForDisk) -eq 2 } 4) -and -not (Rewritten $w1File) -and -not (Rewritten $swFile)) 'free space below the critical line: both writers are suspended, and their files stop changing'
    $st = Status
    Expect ((Running $q1) -and @($st.volumes)[0].writers_held -and @(@($st.volumes)[0].paused).Count -eq 2) 'the quiet tree runs on; the status says the writers are held, and lists the two trees'
    $w2 = Wrapped "pwsh.exe -NoProfile -File $writerScript $(Join-Path $scratch 'w2.bin')" $false
    Expect ((WaitFor { (PausedForDisk) -eq 3 } 9) -and -not (Rewritten $w2File)) 'a writer that starts while it is critical is suspended at the next round (every 5 s)'
    Disk 10
    Start-Sleep -Milliseconds 1500
    Expect ((PausedForDisk) -eq 3 -and -not (Rewritten $w1File) -and -not (Rewritten $w2File) -and -not (Rewritten $swFile)) 'back between the two lines, they stay suspended'
    Disk 16
    Expect ((WaitFor { (PausedForDisk) -eq 0 } 9) -and (Rewritten $w1File) -and (Rewritten $w2File) -and (Rewritten $swFile)) 'above the warn line for 5 s: every one of them resumes, and writes again'
    $ev = Events
    $dp = @($ev | Where-Object event -eq 'disk_pause')
    $dr = @($ev | Where-Object event -eq 'disk_resume')
    Say ("  disk pauses: " + (($dp | ForEach-Object { "$($_.root) ($($_.kind))" }) -join '; ') + "; resume: $($dr[0].trees) tree(s) on $($dr[0].volume)")
    Expect ($dp.Count -eq 3 -and @($dp | Where-Object { -not $_.why }).Count -eq 0 -and $dr.Count -eq 1 -and $dr[0].trees -eq 3 -and $dr[0].volume -eq 'T:\') 'three pauses and one resume are in the log, each with its reason'
    Expect (@($ev | Where-Object { $_.event -eq 'disk_pause' -and $_.root -eq $q1.root }).Count -eq 0) 'the tree that was not writing was never paused'
    Disk 4
    Expect ((WaitFor { (PausedForDisk) -eq 3 } 6) -and -not (Rewritten $w1File) -and -not (Rewritten $swFile)) 'critical again: all three writers are paused again, at once'
    Stop-Process -Id $d.Id -Force
    Expect (WaitFor { (Rewritten $w1File) -and (Rewritten $w2File) -and (Rewritten $swFile) } 5) 'the daemon killed while the disk watch had trees paused: the guard leaves nothing frozen, and they write again'
    foreach ($procId in @($sw.root, $sw.leaf, $w1.root, $w2.root, $q1.root, $q1.leaf)) { Stop-Process -Id $procId -Force -ErrorAction SilentlyContinue }
    Disk 20
    }
    if (Want 'f') {
    Say "== (f) the memory shift: the knob for the test under real pressure (tests/pressure.ps1)"
    # No scripted memory file here: the daemon reads the machine's own counters and takes a number
    # of bytes off what is available. Quiet: the bucket is empty, so the ladder has nothing to act on.
    Set-Content -Path $env:HEADROOM_CONFIG -Encoding utf8 -Value $cfgBase
    $scriptedFile = $env:HEADROOM_TEST_MEMORY
    Remove-Item Env:HEADROOM_TEST_MEMORY
    $realNow = [int64](Get-CimInstance Win32_OperatingSystem).FreePhysicalMemory * 1KB
    if ($realNow -lt 14GB) {
        Say "  skipped: only $([math]::Round($realNow / 1GB, 1)) GiB is available, and this section has the daemon see 12 GiB"
    } else {
        $logged = @(Events).Count
        $shiftBytes = $realNow - 12GB
        $env:HEADROOM_TEST_MEMORY_SHIFT = "$shiftBytes"
        $d = StartDaemon '--level 2'
        Expect (WaitFor { (Status).memory.read } 4) 'a daemon with the shift reads memory'
        $st = Status
        $statusText = (& $H status) -join ' '
        Say "  status: $statusText"
        Expect (-not $st.memory.scripted -and [int64]$st.memory.shift -eq $shiftBytes -and [math]::Abs([int64]$st.memory.available - 12GB) -lt 2GB -and $st.memory.level -eq 0) "with $([math]::Round($shiftBytes / 1GB, 1)) GiB taken off the real reading the daemon sees about 12 GiB available: level 0"
        Expect ($statusText -like '*A TEST*taken off*' -and @(Events | Select-Object -Skip $logged | Where-Object { $_.event -eq 'scripted_sensors' -and [int64]$_.memory_shift -eq $shiftBytes }).Count -eq 1) 'the status and the log both say that it is a test'
        & $H daemon --stop | Out-Null
        $d.WaitForExit(5000) | Out-Null
        $logged = @(Events).Count
        $env:HEADROOM_TEST_MEMORY_SHIFT = "$($realNow + 8GB)"
        $d = StartDaemon '--level 2'
        Expect (WaitFor { $s = Status; $s.memory.read -and [int64]$s.memory.available -eq 0 -and $s.memory.level -ge 2 } 4) 'a shift larger than what is available leaves zero: the daemon sees memory short and the ladder climbs'
        Expect (WaitFor { @(Events | Select-Object -Skip $logged | Where-Object { $_.event -eq 'ram_warn' -and $_.why -like '*holds nothing*' }).Count -ge 1 } 7) 'with nothing in the bucket it only warns'
        Expect ((Status).suspended -eq 0 -and @(Events | Select-Object -Skip $logged | Where-Object { $_.event -in @('ram_pause', 'squeeze', 'trim') -and $_.processes -gt 0 }).Count -eq 0) 'and nothing was suspended, lowered or trimmed: outside the bucket nothing is touched'
        & $H daemon --stop | Out-Null
        $d.WaitForExit(5000) | Out-Null
        $env:HEADROOM_TEST_MEMORY_SHIFT = 'lots'
        $d = StartDaemon '--level 2'
        Expect (WaitFor { $s = Status; $s.memory.read -and [int64]$s.memory.shift -eq 0 -and $s.memory.level -eq 0 } 4) 'a shift that is not a number of bytes is ignored'
        & $H daemon --stop | Out-Null
        $d.WaitForExit(5000) | Out-Null
    }
    Remove-Item Env:HEADROOM_TEST_MEMORY_SHIFT -ErrorAction SilentlyContinue
    $env:HEADROOM_TEST_MEMORY = $scriptedFile
    }
    if (Want 'g') {
    Say "== (g) from the review of stage 2: what the ladder must not reach for, hold, or lose"
    # Acting comes from the config here (act = true), so that it can be turned off while the daemon runs.
    $actOn = @('[general]', 'tick_ms = 200', 'snapshot_ms = 400', 'act = true', '[ram]', 'gate_wait_s = 0')
    $actOff = @('[general]', 'tick_ms = 200', 'snapshot_ms = 400', 'act = false', '[ram]', 'gate_wait_s = 0')
    Memory 20
    Disk 20
    Set-Content -Path $env:HEADROOM_CONFIG -Encoding utf8 -Value $actOn
    # A test's foreground: the daemon takes the PID in this file for the process that owns the
    # foreground window (0: none), and ignores the real desktop. Never honoured on the default pipe.
    $foregroundFile = Join-Path $scratch 'foreground.txt'
    $env:HEADROOM_TEST_FOREGROUND = $foregroundFile
    function Foreground([int]$procId) { Set-Content -Path $foregroundFile -Value "$procId" }
    Foreground 0
    $g1 = StandIn 'worker6'
    # A second stand-in with two branches: two pings side by side under one root.
    $branches = Join-Path $scratch 'branches.cmd'
    Set-Content -Path $branches -Encoding ascii -Value @('@echo off', 'start /b ping -n 400 127.0.0.1 >nul', 'ping -n 401 127.0.0.1 >nul')
    $g2 = StandInRun 'worker7' $branches 'PING.EXE'
    WaitFor { @(Get-CimInstance Win32_Process -Filter "ParentProcessId=$($g2.root)" | Where-Object Name -eq 'PING.EXE').Count -ge 2 } 8 | Out-Null
    $g2pings = @(Get-CimInstance Win32_Process -Filter "ParentProcessId=$($g2.root)" | Where-Object Name -eq 'PING.EXE' | ForEach-Object { [int]$_.ProcessId })
    $d = StartDaemon "--level 2 --act-only-under $($g1.root),$($g2.root)"
    Remove-Item Env:HEADROOM_TEST_FOREGROUND
    & $H tag $g1.root heavy | Out-Null
    Expect (WaitFor { AllAt 2 @($g1.root, $g1.leaf) } 6) 'with act = true in the config, a stand-in tree tagged heavy is demoted'
    # Finding 2: what the last act tick knew must not outlive acting.
    Set-Content -Path $env:HEADROOM_CONFIG -Encoding utf8 -Value $actOff
    Expect (WaitFor { AllAt 5 @($g1.root, $g1.leaf) } 5) 'act = false in the config: it is put back'
    Memory 3
    Start-Sleep -Seconds 6
    Expect ((MemLevel) -eq 3 -and (Running $g1) -and @(Events | Where-Object { $_.event -eq 'ram_pause' -and $_.root -eq $g1.root }).Count -eq 0) 'with acting off, a memory shortage does not pause a tree headroom no longer governs'
    Memory 20
    Set-Content -Path $env:HEADROOM_CONFIG -Encoding utf8 -Value $actOn
    Expect (WaitFor { (AllAt 2 @($g1.root, $g1.leaf)) -and (MemLevel) -eq 0 } 9) 'acting again: the tree is back in the bucket'
    Memory 3
    Expect (WaitFor { Tree $g1 } 8) 'memory short: it is paused'
    Set-Content -Path $env:HEADROOM_CONFIG -Encoding utf8 -Value $actOff
    Expect (WaitFor { (Running $g1) -and (AllAt 5 @($g1.root, $g1.leaf)) } 5) 'acting turned off while the tree is paused: it is resumed at once and put back'
    Set-Content -Path $env:HEADROOM_CONFIG -Encoding utf8 -Value $actOn
    Expect (WaitFor { Tree $g1 } 9) 'acting again with memory still short: paused again'
    $out = (& $H resume $g1.leaf 2>&1) -join ' '
    Say "  headroom resume <a process of a paused tree that has no job> -> exit ${LASTEXITCODE}: $out"
    Expect ($LASTEXITCODE -eq 0 -and (Running $g1)) '`headroom resume PID` reaches a paused tree that has no job'
    Expect (WaitFor { Tree $g1 } 6) 'still short: the ladder pauses it again'
    # From the check of these fixes (the review of stage 2's fixes, problem 1): the tag names one
    # MEMBER of the paused tree, not its root.
    & $H tag $g1.leaf protect | Out-Null
    Expect (WaitFor { -not (Frozen $g1.leaf) } 5) 'a member tagged protect while its tree is paused is resumed: nothing protected stays suspended'
    Start-Sleep -Seconds 5
    Expect (-not (Frozen $g1.leaf)) 'and it is not paused again with the rest of its tree'
    & $H tag $g1.leaf neutral | Out-Null
    & $H tag $g1.root protect | Out-Null
    Expect (WaitFor { (Running $g1) -and (AllAt 5 @($g1.root, $g1.leaf)) } 5) 'tagged protect while paused: resumed at once, and put back'
    Start-Sleep -Seconds 4
    Expect (Running $g1) 'and it stays so: nothing protected is paused'
    & $H tag $g1.root heavy | Out-Null
    Memory 20
    Expect (WaitFor { (MemLevel) -eq 0 -and (AllAt 2 @($g1.root, $g1.leaf)) } 9) 'memory back, the tree in the bucket again'
    # Finding 4: a tree with no job that owns the foreground window is protected like a launched one.
    $pausesBefore = @(Events | Where-Object { $_.event -eq 'ram_pause' -and $_.root -eq $g1.root }).Count
    Foreground $g1.leaf
    Start-Sleep -Milliseconds 1500
    Memory 3
    Start-Sleep -Seconds 6
    Expect ((MemLevel) -eq 3 -and (Running $g1) -and @(Events | Where-Object { $_.event -eq 'ram_pause' -and $_.root -eq $g1.root }).Count -eq $pausesBefore) 'a tree with no job that owns the foreground window is not paused when memory runs short'
    Foreground 0
    Expect (WaitFor { Frozen $g1.root } 10) 'the window gone and the grace period over: it is paused'
    Foreground $g1.leaf
    Expect (WaitFor { Running $g1 } 4) 'the user turns to the paused tree: it is resumed'
    Start-Sleep -Seconds 5
    Expect (Running $g1) 'and it is not paused again while it owns the window'
    Foreground 0
    Memory 20
    Expect (WaitFor { (MemLevel) -eq 0 } 9) 'memory back'
    # The same for a tree with two branches, one of which owns the window: is the other branch,
    # "everything around it", paused?
    & $H tag $g2.root heavy | Out-Null
    Expect ($g2pings.Count -ge 2 -and (WaitFor { AllAt 2 (@($g2.root) + $g2pings) } 6)) 'a second tree, with two branches, is in the bucket'
    Foreground $g2pings[0]
    Start-Sleep -Milliseconds 1500
    Memory 3
    Start-Sleep -Seconds 6
    $around = @($g2.root) + $g2pings
    $skips = @(Events | Where-Object { $_.event -eq 'pause_skipped' -and $_.root -eq $g2.root })
    Say "  one branch owns the window: frozen $(@($around | Where-Object { Frozen $_ }).Count) of $($around.Count); passed over $($skips.Count) time(s)$(if ($skips.Count) { ': ' + $skips[0].why })"
    Expect ((MemLevel) -eq 3 -and @($around | Where-Object { Frozen $_ }).Count -eq 0) 'with one branch owning the foreground window, nothing of the tree is paused: not the root, not the other branch'
    Expect ($skips.Count -ge 1 -and "$($skips[0].why)" -like '*foreground window*') 'the tree was in the bucket and was passed over for that reason, which the log gives'
    Foreground 0
    Memory 20
    Expect (WaitFor { (MemLevel) -eq 0 -and (Status).suspended -eq 0 } 12) 'memory back, nothing paused'
    # Finding 3: a volume that leaves the readings must not take what was paused for it along.
    $gWriter = Join-Path $scratch 'writer-g.ps1'
    Set-Content -Path $gWriter -Encoding utf8 -Value @('param([string]$target)', '$bytes = [byte[]]::new(1MB)', 'while ($true) { [System.IO.File]::WriteAllBytes($target, $bytes); Start-Sleep -Milliseconds 100 }')
    $gFile = Join-Path $scratch 'g1.bin'
    $gw = Wrapped "pwsh.exe -NoProfile -File $gWriter $gFile" $false
    Expect (WaitFor { (Test-Path $gFile) -and (Rewritten $gFile) } 15) 'a launched tree is writing'
    Start-Sleep -Milliseconds 1200
    Disk 4
    Expect ((WaitFor { (Status).suspended -ge 1 } 6) -and -not (Rewritten $gFile)) 'the volume goes critical: the writer is paused'
    Set-Content -Path $env:HEADROOM_TEST_DISK -Value '# no volume is watched any more'
    Expect ((WaitFor { (Status).suspended -eq 0 } 5) -and (Rewritten $gFile)) 'the volume leaves the readings: what was paused for it is resumed, and writes again'
    Expect (@(Events | Where-Object { $_.event -eq 'disk_resume' -and $_.why -like '*no longer watched*' }).Count -eq 1) 'and the log says why'
    Disk 20
    Stop-Process -Id $gw.root -Force -ErrorAction SilentlyContinue
    & $H daemon --stop | Out-Null
    $d.WaitForExit(5000) | Out-Null
    # Finding 5: a daemon too busy to answer one poll must not open the gate. The lock is held for
    # 800 ms at each reading here, as a long trim would hold it.
    Set-Content -Path $env:HEADROOM_CONFIG -Encoding utf8 -Value $cfgBase
    $holdFile = Join-Path $scratch 'hold.txt'
    $env:HEADROOM_TEST_TICK_HOLD = $holdFile
    Memory 7
    $d = StartDaemon '--level 2'
    Remove-Item Env:HEADROOM_TEST_TICK_HOLD
    Expect (WaitFor { (Status).memory.gate } 4) 'memory below the margin: the gate is shut'
    $busy = Launch 'run -- cmd.exe /c echo ran-while-busy'
    Expect (WaitFor { (Lines $busy.err '*waits up to 600 s*') -eq 1 } 5) 'a wrapped command waits at the gate'
    Set-Content -Path $holdFile -Value '800'
    Start-Sleep -Seconds 9
    Expect (-not $busy.proc.HasExited -and (Text $busy.out) -eq '') 'with the daemon too busy to answer every poll for 9 s, the command still waits'
    Set-Content -Path $holdFile -Value '0'
    Memory 20
    $busy.proc.WaitForExit(12000) | Out-Null
    Expect ($busy.proc.HasExited -and $busy.proc.ExitCode -eq 0 -and (Text $busy.out) -like '*ran-while-busy*') 'and runs once the gate opens'
    & $H daemon --stop | Out-Null
    $d.WaitForExit(5000) | Out-Null
    foreach ($procId in (@($g1.root, $g1.leaf, $g2.root) + $g2pings)) { Stop-Process -Id $procId -Force -ErrorAction SilentlyContinue }
    }
    if (Want 'h') {
    Say "== (h) D59: the memory ladder at the daemon's tick, and a fall that pauses at once"
    # 1. Memory is read at every tick (200 ms here), not with the snapshot (3 s here).
    Set-Content -Path $env:HEADROOM_CONFIG -Encoding utf8 -Value @('[general]', 'tick_ms = 200', 'snapshot_ms = 3000', '[ram]', 'gate_wait_s = 0')
    Memory 20
    $d = StartDaemon '--level 2'
    Expect (WaitFor { (Status).memory.read } 5) 'a daemon with a 200 ms tick and a 3 s snapshot reads memory'
    $lags = @()
    foreach ($gib in @(19, 18, 17, 16, 15)) {
        $clock = [Diagnostics.Stopwatch]::StartNew()
        Memory $gib
        $seen = WaitFor { [math]::Abs([int64](Status).memory.available - [int64]($gib * 1GB)) -lt 1MB } 4
        $lags += $(if ($seen) { $clock.Elapsed.TotalSeconds } else { 99 })
    }
    $worstLag = ($lags | Measure-Object -Maximum).Maximum
    Say ("  each new reading reached the status after: {0} s" -f (($lags | ForEach-Object { '{0:N2}' -f $_ }) -join ', '))
    Expect ($worstLag -lt 0.8) ('five new readings each reached the daemon within 0.8 s (worst {0:N2} s), not with the 3 s snapshot' -f $worstLag)
    & $H daemon --stop | Out-Null
    $d.WaitForExit(5000) | Out-Null
    # 2. A fall through half the margin (0.67 GiB/s, a new reading every 150 ms against a 500 ms
    # tick) pauses the newest tree within a tick or two, not after the 3 s hold.
    Set-Content -Path $env:HEADROOM_CONFIG -Encoding utf8 -Value @('[general]', 'tick_ms = 500', 'snapshot_ms = 1000', '[ram]', 'gate_wait_s = 0')
    Memory 5.9   # under the squeeze line (6.0 at an 8 GiB margin), above the pause line (4.0)
    $d = StartDaemon '--level 2'
    $h1 = Wrapped 'cmd.exe /c ping -n 400 127.0.0.1'
    Expect (WaitFor { (MemLevel) -eq 2 -and (AllAt 1 @($h1.root, $h1.leaf)) } 8) 'a launched tree in the bucket, memory at level 2 (squeezed)'
    $clock = [Diagnostics.Stopwatch]::StartNew()
    $crossedAt = -1.0
    $frozenAt = -1.0
    for ($tenth = 59; $tenth -ge 15 -and $frozenAt -lt 0; $tenth--) {
        Memory ($tenth / 10.0)
        if ($tenth -lt 40 -and $crossedAt -lt 0) { $crossedAt = $clock.Elapsed.TotalSeconds }
        $until = $clock.Elapsed.TotalSeconds + 0.15
        while ($clock.Elapsed.TotalSeconds -lt $until) { if (Frozen $h1.root) { $frozenAt = $clock.Elapsed.TotalSeconds; break }; Start-Sleep -Milliseconds 20 }
    }
    if ($frozenAt -lt 0 -and (WaitFor { Frozen $h1.root } 5)) { $frozenAt = $clock.Elapsed.TotalSeconds }
    $decided = $frozenAt - $crossedAt
    $pause = @(Events | Where-Object event -eq 'ram_pause') | Select-Object -Last 1
    Say ("  the first reading below half the margin was written at {0:N2} s; the tree was suspended at {1:N2} s: {2:N2} s later; the pause said: {3}" -f $crossedAt, $frozenAt, $decided, $pause.why)
    Expect ($crossedAt -ge 0 -and $frozenAt -ge 0 -and $decided -lt 2.4) ('a fall through half the margin pauses the newest tree {0:N2} s after the first reading below it, inside the 3 s hold (three falling readings at a 500 ms tick)' -f $decided)
    Expect ("$($pause.why)" -like '*falling fast*') 'and the pause says it was for a fast fall'
    Memory 20
    & $H daemon --stop | Out-Null
    $d.WaitForExit(5000) | Out-Null
    Expect ($d.HasExited -and (WaitFor { -not (Frozen $h1.root) } 3)) 'a clean exit resumes it'
    foreach ($procId in @($h1.root, $h1.leaf)) { Stop-Process -Id $procId -Force -ErrorAction SilentlyContinue }
    # 3. The idle trim on a snapshot tick (the review of D59, 1). With tick_ms equal to snapshot_ms every
    # tick is a snapshot tick: an idle launched tree must still be trimmed when the squeeze comes.
    # Before the fix the trim measured idleness over the moment since the snapshot (nothing) and
    # skipped every launched tree.
    Set-Content -Path $env:HEADROOM_CONFIG -Encoding utf8 -Value @('[general]', 'tick_ms = 500', 'snapshot_ms = 500', '[ram]', 'gate_wait_s = 0')
    Memory 20
    $d = StartDaemon '--level 2'
    $h2 = Wrapped 'cmd.exe /c ping -n 400 127.0.0.1'
    Expect (WaitFor { AllAt 2 @($h2.root, $h2.leaf) } 8) 'an idle launched tree in the bucket; every tick is a snapshot tick'
    Start-Sleep -Seconds 2
    $logged = @(Events).Count
    Memory 5.9   # level 2: the squeeze, and with it the trim
    $trimmed = WaitFor { @(Events | Select-Object -Skip $logged | Where-Object { $_.event -eq 'trim' }).Count -ge 1 } 8
    $tr = @(Events | Select-Object -Skip $logged | Where-Object { $_.event -eq 'trim' }) | Select-Object -First 1
    Say "  the trim: $($tr.processes) process(es), $($tr.in_idle_launched_trees) of them in $($tr.idle_launched_trees) idle launched tree(s)"
    Expect ($trimmed -and [int]$tr.idle_launched_trees -ge 1 -and [int]$tr.in_idle_launched_trees -ge 1) 'with every tick a snapshot tick, the idle launched tree is still trimmed (the review of D59, 1)'
    Memory 20
    & $H daemon --stop | Out-Null
    $d.WaitForExit(5000) | Out-Null
    foreach ($procId in @($h2.root, $h2.leaf)) { Stop-Process -Id $procId -Force -ErrorAction SilentlyContinue }
    }
} catch {
    # An error that ends the try block skips every check after it: that is a failure, not a pass.
    Say "  FAIL  the script stopped before its end: $_ (line $($_.InvocationInfo.ScriptLineNumber))"
    $fail++
} finally {
    foreach ($proc in $started) { if ($proc -and -not $proc.HasExited) { Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue } }
    Start-Sleep -Milliseconds 800   # a guard, if a daemon was killed here, resumes what was suspended
    Get-CimInstance Win32_Process | Where-Object { $_.ExecutablePath -like "$scratch\*" -or "$($_.CommandLine)" -like "*$scratch*" -or ($_.Name -eq 'PING.EXE' -and $_.CommandLine -like '*-n 400 127.0.0.1*') } |
        Where-Object { $_.ProcessId -ne $PID } | ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
}
Get-ChildItem $scratch -Filter 'daemon*.txt' -ErrorAction SilentlyContinue | ForEach-Object { Get-Content $_.FullName | ForEach-Object { Say "  daemon: $_" } }
Start-Sleep -Milliseconds 500
Remove-Item -Recurse -Force $scratch -ErrorAction SilentlyContinue
Say "== $fail failure(s)"
exit $fail
