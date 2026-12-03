# tests/blow.ps1 — the emergency blow's engine, fired inside a scope (stage 2b; D52): a stand-in
# tree of a couple of hundred processes that keeps starting children is ended whole, quickly, and
# nothing outside it is touched.
#
# What it starts: a tree of its own (a cmd, four cmds under it, about 200 idle pings under those,
# and a loop that starts five short pings every second), and a small control tree beside it. What
# it fires: `headroom blow --fire --only-under <the tree's root>`, which runs in that one command,
# with no daemon. The whole-session blow cannot be fired by this build at all.
# A SMALL LOAD for under a minute: a couple of hundred process starts, then idle pings. Classed
# with the load tests all the same (spikes/README.md): it needs the operator's go-ahead.
#   pwsh -NoProfile -File tests/blow.ps1 [-Log <file>] [-Pings 200]
param([string]$Log = "$PSScriptRoot\..\docs\runs\blow.txt", [int]$Pings = 200)

$ErrorActionPreference = 'Continue'
$exe = (Resolve-Path "$PSScriptRoot\..\headroom.exe").Path
$scratch = Join-Path ([IO.Path]::GetTempPath()).TrimEnd('\') ("headroom-blow-" + $PID)
New-Item -ItemType Directory -Force $scratch | Out-Null
$env:HEADROOM_STATE = Join-Path $scratch 'state'
$env:HEADROOM_PIPE = '\\.\pipe\headroom-blow-' + $PID
$env:HEADROOM_CONFIG = Join-Path $scratch 'none.toml'
function Say([string]$s) { Add-Content -Path $Log -Value $s; Write-Output $s }
Set-Content -Path $Log -Value "# headroom blow test, $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss')"
$fail = 0
function Expect([bool]$ok, [string]$what) { if ($ok) { Say "  ok    $what" } else { Say "  FAIL  $what"; $script:fail++ } }
function WaitFor([scriptblock]$waitCondition, [double]$waitSeconds) {
    $waitClock = [Diagnostics.Stopwatch]::StartNew()
    while ($waitClock.Elapsed.TotalSeconds -lt $waitSeconds) { if (& $waitCondition) { return $true }; Start-Sleep -Milliseconds 200 }
    return [bool](& $waitCondition)
}
# Every process under a root, by the parent each one names (the root itself not included).
function Under([int]$rootId) {
    $kids = @{}
    foreach ($p in Get-CimInstance Win32_Process -Property ProcessId, ParentProcessId, Name) {
        $parent = [int]$p.ParentProcessId
        if (-not $kids.ContainsKey($parent)) { $kids[$parent] = [System.Collections.Generic.List[object]]::new() }
        $kids[$parent].Add($p)
    }
    $out = [System.Collections.Generic.List[object]]::new()
    $queue = [System.Collections.Generic.Queue[int]]::new()
    $queue.Enqueue($rootId)
    while ($queue.Count -gt 0) {
        $at = $queue.Dequeue()
        if ($kids.ContainsKey($at)) { foreach ($k in $kids[$at]) { $out.Add($k); $queue.Enqueue([int]$k.ProcessId) } }
    }
    return $out
}
function Alive([int]$procId) { [bool](Get-Process -Id $procId -ErrorAction SilentlyContinue) }
function Events() { @(Get-Content (Join-Path $env:HEADROOM_STATE 'log.jsonl') -ErrorAction SilentlyContinue | ForEach-Object { try { $_ | ConvertFrom-Json } catch { } }) }

$perBranch = [int][math]::Ceiling($Pings / 4)
Set-Content -Path (Join-Path $scratch 'branch.cmd') -Encoding ascii -Value @('@echo off', "for /l %%i in (1,1,$perBranch) do start `"`" /b ping -n 911 127.0.0.1 >nul", 'ping -n 911 127.0.0.1 >nul')
Set-Content -Path (Join-Path $scratch 'root.cmd') -Encoding ascii -Value @('@echo off', 'for /l %%b in (1,1,4) do start "" /b cmd /c "%~dp0branch.cmd"', ':again', 'for /l %%s in (1,1,5) do start "" /b ping -n 2 127.0.0.1 >nul', 'ping -n 2 127.0.0.1 >nul', 'goto again')

$tree = $null; $control = $null
try {
    Say "== a tree of its own, and a control tree beside it"
    $tree = Start-Process -FilePath "$env:SystemRoot\System32\cmd.exe" -ArgumentList "/c `"$(Join-Path $scratch 'root.cmd')`"" -WindowStyle Hidden -PassThru
    $control = Start-Process -FilePath "$env:SystemRoot\System32\cmd.exe" -ArgumentList '/c ping -n 311 127.0.0.1 >nul' -WindowStyle Hidden -PassThru
    $null = $tree.Handle; $null = $control.Handle
    $grown = WaitFor { @(Under $tree.Id | Where-Object Name -eq 'PING.EXE').Count -ge $Pings } 90
    $before = @(Under $tree.Id)
    $controlPing = @(Under $control.Id | Where-Object Name -eq 'PING.EXE') | Select-Object -First 1
    Say "  the tree under $($tree.Id): $($before.Count) processes ($(@($before | Where-Object Name -eq 'PING.EXE').Count) pings, $(@($before | Where-Object Name -eq 'cmd.exe').Count) cmds, $(@($before | Where-Object Name -eq 'conhost.exe').Count) console hosts); it starts five more every second"
    Expect ($grown -and $null -ne $controlPing) "the tree has grown to $Pings pings or more, and the control tree runs"

    Say "== looking, and the refusals: nothing is ended by any of these"
    $plan = & $exe blow --list --only-under $tree.Id --json | ConvertFrom-Json
    Say "  blow --list --only-under: would end $($plan.would_end) processes ($([math]::Round($plan.would_end_bytes / 1MB)) MB): $((@($plan.programs) | ForEach-Object { "$($_.image) x$($_.n)" }) -join ', ')"
    Expect ($plan.would_end -ge $Pings -and @($plan.programs | Where-Object { $_.image -notin @('cmd.exe', 'PING.EXE') }).Count -eq 0) 'the plan for the tree names its cmds and pings and nothing else'
    $out = (& $exe blow --fire --only-under $tree.Id 2>&1) -join ' '
    Say "  with the limit left at 64 -> exit ${LASTEXITCODE}: $out"
    Expect ($LASTEXITCODE -eq 2 -and $out -like '*above the limit*' -and @(Under $tree.Id).Count -ge $Pings) 'a tree above the limit is refused whole: nothing is ended'
    $shell = (Get-Process explorer | Sort-Object StartTime | Select-Object -First 1).Id
    $out = (& $exe blow --fire --only-under $shell --max 1 2>&1) -join ' '
    Say "  the desktop's own shell as the root -> exit ${LASTEXITCODE}: $out"
    Expect ($LASTEXITCODE -eq 1 -and $out -like '*not a tree to end*' -and (Alive $shell)) 'the desktop is refused as a root'
    $out = (& $exe blow --fire --only-under $PID --max 1 2>&1) -join ' '
    Say "  this script's own process as the root -> exit ${LASTEXITCODE}: $out"
    Expect ($LASTEXITCODE -eq 1 -and $out -like '*runs under*') 'something the command itself runs under is refused as a root'
    $out = (& $exe blow --fire 2>&1) -join ' '
    Expect ($LASTEXITCODE -eq 5 -and $out -like '*not built*') 'firing on the whole session is not in this build'

    Say "== fired"
    $everything = @(Get-Process).Count
    $clock = [Diagnostics.Stopwatch]::StartNew()
    $out = (& $exe blow --fire --only-under $tree.Id --max 2000 2>&1) -join ' | '
    $fireExit = $LASTEXITCODE
    $took = $clock.Elapsed.TotalMilliseconds
    $left = @(Under $tree.Id)
    $leftPings = @(Get-CimInstance Win32_Process -Filter "Name='PING.EXE'" | Where-Object { $_.CommandLine -like '*-n 911 127.0.0.1*' }).Count
    Say ("  {0}" -f $out)
    Say ("  the command took {0:N0} ms; left under the root: {1} (console hosts: {2}); long pings left anywhere: {3}; the root runs: {4}" -f $took, $left.Count, @($left | Where-Object Name -eq 'conhost.exe').Count, $leftPings, (Alive $tree.Id))
    Expect ($fireExit -eq 0 -and -not (Alive $tree.Id) -and $leftPings -eq 0 -and @($left | Where-Object Name -ne 'conhost.exe').Count -eq 0) 'every process of the tree is gone, the ones started meanwhile too'
    Expect ($took -le 2000) 'within 2 s (stage 2b''s acceptance)'
    Start-Sleep -Milliseconds 1500
    Expect (@(Under $tree.Id | Where-Object Name -ne 'conhost.exe').Count -eq 0) 'and nothing of it comes back'

    Say "== nothing outside the scope"
    $ev = Events
    $ended = @($ev | Where-Object event -eq 'blow_end')
    $sum = $ev | Where-Object event -eq 'blow' | Select-Object -Last 1
    Say "  the log: $($ended.Count) processes ended ($((@($ended | Group-Object image) | ForEach-Object { "$($_.Name) x$($_.Count)" }) -join ', ')); the summary: targets $($sum.targets), ended $($sum.ended), passes $($sum.passes), $($sum.ms) ms, could not $($sum.could_not), suspended first $($sum.suspended_first)"
    Expect ($ended.Count -ge $Pings -and $ended.Count -eq $sum.ended -and @($ended | Where-Object { $_.image -notin @('cmd.exe', 'PING.EXE') }).Count -eq 0 -and $sum.could_not -eq 0) 'every process ended is in the log, and each is a cmd or a ping of the tree'
    Expect ((Alive $control.Id) -and (Alive ([int]$controlPing.ProcessId)) -and "$((Get-Process -Id $control.Id).PriorityClass)" -eq 'Normal') 'the control tree beside it runs on, untouched'
    $after = @(Get-Process).Count
    Say "  processes on the machine: $everything before, $after after (the tree was $($before.Count))"
    Expect ($everything - $after -le $before.Count + 40 -and $everything - $after -ge $Pings - 5) 'the machine lost about as many processes as the tree had, and no more'
} catch {
    Say "  FAIL  the test itself broke: $($_.Exception.Message) (line $($_.InvocationInfo.ScriptLineNumber))"
    $fail++
} finally {
    foreach ($root in @($tree, $control)) {
        if (-not $root) { continue }
        @(Under $root.Id) | Where-Object Name -ne 'conhost.exe' | ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
        if (-not $root.HasExited) { Stop-Process -Id $root.Id -Force -ErrorAction SilentlyContinue }
    }
    Get-CimInstance Win32_Process -Filter "Name='PING.EXE'" | Where-Object { $_.CommandLine -like '*-n 911 127.0.0.1*' -or $_.CommandLine -like '*-n 311 127.0.0.1*' } | ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
}
Start-Sleep -Milliseconds 500
Remove-Item -Recurse -Force $scratch -ErrorAction SilentlyContinue
Say "== $fail failure(s)"
exit $fail
