# tests/noderoot.ps1 — stage 1's item "a running Node root matched by a rule is demoted per process
# and never put in a job" (D24, F22). F22 found that putting an already running Node root into a
# job ties that job to the root; so a tree that is found running is demoted process by process.
#
# A real node.exe runs a script of this test's: it starts two idle children, a third one six
# seconds later, and exits by itself after 25 s. It is started through a parent that exits at
# once, so no real session is above it. A test daemon whose only rule matches that script's
# command line, with --act scoped to that root, must demote the root and its children per
# process, hold no tree job, catch the late child, put everything back when it stops, and leave
# the root to end by itself. QUIET: idle node processes; the daemon acts on nothing else.
#   pwsh -NoProfile -File tests/noderoot.ps1 [-Log <file>]
param([string]$Log = "$PSScriptRoot\..\docs\runs\noderoot.txt")

$ErrorActionPreference = 'Continue'
$exe = (Resolve-Path "$PSScriptRoot\..\headroom.exe").Path
$node = (Get-Command node.exe -ErrorAction SilentlyContinue).Source
function Say([string]$s) { Add-Content -Path $Log -Value $s; Write-Output $s }
Set-Content -Path $Log -Value "# headroom Node root test, $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss'); node: $node"
if (-not $node) { Say '  not run: node.exe is not on the PATH'; exit 3 }
$scratch = Join-Path ([IO.Path]::GetTempPath()).TrimEnd('\') ("headroom-noderoot-" + $PID)
New-Item -ItemType Directory -Force $scratch | Out-Null
$env:HEADROOM_STATE = Join-Path $scratch 'state'
$env:HEADROOM_PIPE = '\\.\pipe\headroom-noderoot-' + $PID
# Roomy, scripted readings of memory and free space (F41): this test is not about the ladder, and on
# a machine short of memory the test daemon's own ladder would hold the test's commands at its gate.
New-Item -ItemType Directory -Force $scratch | Out-Null
$env:HEADROOM_TEST_MEMORY = Join-Path $scratch 'memory-roomy.txt'
Set-Content -Path $env:HEADROOM_TEST_MEMORY -Value ('{0} {1} {2} {3}' -f 48GB, 30GB, 96GB, 64GB)
$env:HEADROOM_TEST_DISK = Join-Path $scratch 'disk-roomy.txt'
Set-Content -Path $env:HEADROOM_TEST_DISK -Value ('T:\ {0} {1}' -f 500GB, 1000GB)
$env:HEADROOM_CONFIG = Join-Path $scratch 'headroom.toml'
$fail = 0
function Expect([bool]$ok, [string]$what) { if ($ok) { Say "  ok    $what" } else { Say "  FAIL  $what"; $script:fail++ } }
function Hex($v) { '0x{0:X}' -f [int64]$v }
function WaitFor([scriptblock]$cond, [double]$seconds) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.Elapsed.TotalSeconds -lt $seconds) { if (& $cond) { return $true }; Start-Sleep -Milliseconds 100 }
    return [bool](& $cond)
}
function Status() { & $exe status --json 2>$null | ConvertFrom-Json }
function Events() { @(Get-Content (Join-Path $env:HEADROOM_STATE 'log.jsonl') -ErrorAction SilentlyContinue | ForEach-Object { try { $_ | ConvertFrom-Json } catch { } }) }
# The node processes of this test: the root and whatever it started, each with class and affinity.
function Family([int]$rootId) {
    $all = @(Get-CimInstance Win32_Process -Filter "Name='node.exe'")
    @($all | Where-Object { $_.ProcessId -eq $rootId -or $_.ParentProcessId -eq $rootId } | ForEach-Object {
        $p = Get-Process -Id $_.ProcessId -ErrorAction SilentlyContinue
        if ($p -and -not $p.HasExited) { [pscustomobject]@{ id = [int]$_.ProcessId; cls = "$($p.PriorityClass)"; mask = (Hex $p.ProcessorAffinity) } }
    })
}

$rootJs = Join-Path $scratch 'root.js'
Set-Content -Path $rootJs -Encoding ascii -Value @(
    "const { spawn } = require('child_process');",
    "const idle = () => spawn(process.execPath, ['-e', 'setTimeout(() => {}, 22000)'], { stdio: 'ignore' });",
    'idle(); idle();',
    'setTimeout(idle, 6000);',
    'setTimeout(() => process.exit(0), 25000);')
Set-Content -Path $env:HEADROOM_CONFIG -Encoding utf8 -Value @('[[rule]]', 'name = "node root"', "match = { command_line = '*$(Split-Path $scratch -Leaf)\root.js*' }", 'class = "heavy"')

$daemon = $null
$root = $null
try {
    Start-Process -FilePath "$env:SystemRoot\System32\cmd.exe" -ArgumentList "/c start `"`" /b `"$node`" `"$rootJs`"" -WindowStyle Hidden
    $found = $null
    WaitFor { $script:found = Get-CimInstance Win32_Process -Filter "Name='node.exe'" | Where-Object { $_.CommandLine -like "*$rootJs*" } | Select-Object -First 1; $null -ne $script:found } 8 | Out-Null
    $found = $script:found
    if (-not $found) { throw 'the node root did not start' }
    $root = Get-Process -Id $found.ProcessId
    $null = $root.Handle
    $t0 = Get-Date
    WaitFor { (Family $root.Id).Count -ge 3 } 5 | Out-Null
    $fam = Family $root.Id
    Say "  the Node root $($root.Id) and $($fam.Count - 1) children run: $(($fam | ForEach-Object { "$($_.id) $($_.cls) $($_.mask)" }) -join '; ')"
    Expect ($fam.Count -eq 3 -and @($fam | Where-Object { $_.cls -ne 'Normal' -or $_.mask -ne '0xFFFF' }).Count -eq 0) 'a running Node root with two children, all at Normal on every core'

    $daemon = Start-Process -FilePath $exe -ArgumentList "daemon --seconds 60 --no-raise --no-away --level 2 --act --act-only-under $($root.Id)" -PassThru -NoNewWindow -RedirectStandardError (Join-Path $scratch 'daemon.txt')
    $null = $daemon.Handle
    $demoted = WaitFor { $f = Family $root.Id; $f.Count -ge 3 -and @($f | Where-Object { $_.cls -ne 'BelowNormal' -or $_.mask -ne '0xFFF0' }).Count -eq 0 } 5
    $fam = Family $root.Id
    Say "  under the daemon: $(($fam | ForEach-Object { "$($_.id) $($_.cls) $($_.mask)" }) -join '; ')"
    Expect $demoted 'the rule matches the running root: it and its children are demoted and fenced, process by process'
    $st = Status
    $ev = Events
    Expect (@($st.trees).Count -eq 0 -and $st.demoted -ge 3 -and @($ev | Where-Object event -eq 'adopt').Count -eq 0) "and none is put in a job: the daemon holds $(@($st.trees).Count) tree jobs and $($st.demoted) demoted processes (D24)"
    Expect (@($ev | Where-Object { $_.event -eq 'demote' -and $_.why -like 'rule "node root"*' }).Count -ge 3) 'the log gives the rule as the reason for each'

    # The child the root starts six seconds into its life, after the demotion.
    $late = WaitFor { (Family $root.Id).Count -ge 4 } 8
    Start-Sleep -Milliseconds 1500
    $fam = Family $root.Id
    Expect ($late -and @($fam | Where-Object { $_.cls -ne 'BelowNormal' -or $_.mask -ne '0xFFF0' }).Count -eq 0) "a child the root starts later is in the bucket too ($($fam.Count) processes, all Below Normal on the fence)"

    & $exe daemon --stop | Out-Null
    $daemon.WaitForExit(6000) | Out-Null
    $fam = Family $root.Id
    Say "  after the daemon stopped: $(($fam | ForEach-Object { "$($_.id) $($_.cls) $($_.mask)" }) -join '; ')"
    Expect ($fam.Count -ge 4 -and @($fam | Where-Object { $_.cls -ne 'Normal' -or $_.mask -ne '0xFFFF' }).Count -eq 0) 'stopping the daemon puts every one of them back'
    $ended = $root.WaitForExit(30000)
    $lived = ((Get-Date) - $t0).TotalSeconds
    Say ("  the root ended by itself after {0:N0} s with exit code {1}" -f $lived, $root.ExitCode)
    Expect ($ended -and $root.ExitCode -eq 0 -and $lived -ge 20) 'and the root lives out its own time and exits with its own code: nothing tied its life to headroom'
} catch {
    Say "  FAIL  the test itself broke: $($_.Exception.Message) (line $($_.InvocationInfo.ScriptLineNumber))"
    $fail++
} finally {
    if ($daemon -and -not $daemon.HasExited) { Stop-Process -Id $daemon.Id -Force -ErrorAction SilentlyContinue }
    Get-CimInstance Win32_Process -Filter "Name='node.exe'" | Where-Object { "$($_.CommandLine)" -like "*$scratch*" -or ($root -and $_.ParentProcessId -eq $root.Id) } | ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
}
Start-Sleep -Milliseconds 500
Remove-Item -Recurse -Force $scratch -ErrorAction SilentlyContinue
Say "== $fail failure(s)"
exit $fail
