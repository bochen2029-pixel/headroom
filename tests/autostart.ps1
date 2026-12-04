# tests/autostart.ps1 — `headroom autostart` and headroomw.exe.
#
# It registers a scheduled task under a name of its own ("headroom-test-<pid>"), DISABLED so it can
# never run, reads back what Windows stored, and removes it. The real task, "headroom", is only
# looked at, and must be as it was. Then headroomw.exe runs a test daemon for a few seconds: no
# console window, and it answers on its pipe. QUIET. Nothing is left behind: the script fails if
# its task still exists at the end, and removes it whatever happened.
#   pwsh -NoProfile -File tests/autostart.ps1 [-Log <file>]
param([string]$Log = "$PSScriptRoot\..\docs\runs\autostart.txt")

$ErrorActionPreference = 'Continue'
$exe = (Resolve-Path "$PSScriptRoot\..\headroom.exe").Path
$exew = (Resolve-Path "$PSScriptRoot\..\headroomw.exe").Path
$name = "headroom-test-$PID"
function Say([string]$s) { Add-Content -Path $Log -Value $s; Write-Output $s }
Set-Content -Path $Log -Value "# headroom autostart test, $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss'); task name $name"
$fail = 0
function Expect([bool]$ok, [string]$what) { if ($ok) { Say "  ok    $what" } else { Say "  FAIL  $what"; $script:fail++ } }
function Exists([string]$task) { schtasks.exe /Query /TN $task 2>$null | Out-Null; $LASTEXITCODE -eq 0 }

$daemon = $null
try {
    Say "== the scheduled task, under a test name, disabled"
    $realBefore = "$(& $exe autostart status)"
    Say "  the real task before: $realBefore"
    Expect ("$(& $exe autostart status --name $name)" -like '*is off*' -and -not (Exists $name)) 'before: status says off, and Windows has no such task'
    $said = "$(& $exe autostart on --name $name --disabled)"
    Expect ($LASTEXITCODE -eq 0 -and (Exists $name)) "autostart on registers it: $($said.Substring(0, [Math]::Min(70, $said.Length)))..."
    $doc = [xml]((schtasks.exe /Query /TN $name /XML ONE) -join "`n")
    $t = $doc.Task
    Say "  as Windows stored it: runs `"$($t.Actions.Exec.Command)`" $($t.Actions.Exec.Arguments); run level $($t.Principals.Principal.RunLevel); priority $($t.Settings.Priority); time limit $($t.Settings.ExecutionTimeLimit); instances $($t.Settings.MultipleInstancesPolicy); enabled $($t.Settings.Enabled); trigger $(if ($t.Triggers.LogonTrigger) { 'at logon of ' + $t.Triggers.LogonTrigger.UserId } else { 'NONE' })"
    Expect ($t.Actions.Exec.Command -eq $exew -and $t.Actions.Exec.Arguments -eq 'daemon') 'it starts headroomw.exe with the one word daemon'
    Expect ($t.Principals.Principal.RunLevel -eq 'HighestAvailable' -and $t.Principals.Principal.LogonType -eq 'InteractiveToken') 'with the highest run level, in the user''s own logon session'
    Expect ($t.Settings.Priority -eq '4') 'at priority 4: Normal, not the Below Normal with low I/O that a task gets by default'
    Expect ($t.Settings.ExecutionTimeLimit -eq 'PT0S' -and $t.Settings.MultipleInstancesPolicy -eq 'IgnoreNew' -and $t.Settings.DisallowStartIfOnBatteries -eq 'false') 'with no time limit, one instance, and no battery rule'
    Expect ($null -ne $t.Triggers.LogonTrigger -and "$($t.Triggers.LogonTrigger.UserId)" -like "*$env:USERNAME") 'triggered by this user''s logon'
    Expect ($t.Settings.Enabled -eq 'false') 'and, for this test, disabled: it can never run'
    $status = "$(& $exe autostart status --name $name)"
    Expect ($status -like '*registered but disabled*' -and $status -like '*headroomw.exe*') "status reads it back: $($status.Substring(0, [Math]::Min(80, $status.Length)))..."
    & $exe autostart on --name $name --disabled | Out-Null
    Expect ($LASTEXITCODE -eq 0) 'registering it again updates it in place'
    & $exe autostart off --name $name | Out-Null
    Expect ($LASTEXITCODE -eq 0 -and -not (Exists $name)) 'autostart off removes it'
    Expect ("$(& $exe autostart off --name $name)" -like '*already off*' -and $LASTEXITCODE -eq 0) 'removing it twice is not an error'
    Expect ("$(& $exe autostart status)" -eq $realBefore) 'the real task is as it was'

    Say "== headroomw.exe: the daemon without a console"
    $scratch = Join-Path ([IO.Path]::GetTempPath()).TrimEnd('\') ("headroom-autostart-" + $PID)
    New-Item -ItemType Directory -Force $scratch | Out-Null
    $env:HEADROOM_STATE = Join-Path $scratch 'state'
    $env:HEADROOM_PIPE = '\\.\pipe\headroom-autostart-' + $PID
    # Roomy, scripted readings of memory and free space (F41): this test is not about the ladder, and on
    # a machine short of memory the test daemon's own ladder would hold the test's commands at its gate.
    New-Item -ItemType Directory -Force $scratch | Out-Null
    $env:HEADROOM_TEST_MEMORY = Join-Path $scratch 'memory-roomy.txt'
    Set-Content -Path $env:HEADROOM_TEST_MEMORY -Value ('{0} {1} {2} {3}' -f 48GB, 30GB, 96GB, 64GB)
    $env:HEADROOM_TEST_DISK = Join-Path $scratch 'disk-roomy.txt'
    Set-Content -Path $env:HEADROOM_TEST_DISK -Value ('T:\ {0} {1}' -f 500GB, 1000GB)
    $env:HEADROOM_CONFIG = Join-Path $scratch 'none.toml'
    $daemon = Start-Process -FilePath $exew -ArgumentList 'daemon --seconds 30 --no-raise --no-away' -PassThru
    $null = $daemon.Handle
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $st = $null
    while ($sw.Elapsed.TotalSeconds -lt 5 -and -not ($st -and $st.ok)) { $st = & $exe status --json 2>$null | ConvertFrom-Json; if (-not ($st -and $st.ok)) { Start-Sleep -Milliseconds 100 } }
    $consoles = @(Get-CimInstance Win32_Process -Filter "ParentProcessId=$($daemon.Id) AND Name='conhost.exe'").Count
    $daemon.Refresh()
    Say "  daemon $($daemon.Id): answers $([bool]($st -and $st.ok)), level $($st.level), guard $($st.guard); console hosts under it $consoles; main window $($daemon.MainWindowHandle)"
    Expect ($st -and $st.ok -and $st.daemon -eq $daemon.Id) 'headroomw.exe runs the daemon and it answers on its pipe'
    Expect ($consoles -eq 0 -and $daemon.MainWindowHandle -eq [IntPtr]::Zero) 'with no console and no window'
    & $exe daemon --stop | Out-Null
    $daemon.WaitForExit(6000) | Out-Null
    Expect ($daemon.HasExited -and $daemon.ExitCode -eq 0) 'and stops cleanly when asked'
    Start-Sleep -Milliseconds 400
    Remove-Item -Recurse -Force $scratch -ErrorAction SilentlyContinue
} catch {
    Say "  FAIL  the test itself broke: $($_.Exception.Message) (line $($_.InvocationInfo.ScriptLineNumber))"
    $fail++
} finally {
    if ($daemon -and -not $daemon.HasExited) { Stop-Process -Id $daemon.Id -Force -ErrorAction SilentlyContinue }
    if (Exists $name) { schtasks.exe /Delete /TN $name /F 2>$null | Out-Null }
}
Expect (-not (Exists $name)) "nothing is left: no task `"$name`""
Say "== $fail failure(s)"
exit $fail
