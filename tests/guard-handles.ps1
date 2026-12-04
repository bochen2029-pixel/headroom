# tests/guard-handles.ps1 — does the guard keep a job handle for every short-lived tree?
# The daemon duplicates each tree job's handle into the guard (D35). If nobody closes the
# duplicate when the tree ends, the guard's handle count grows with every tree, each handle
# keeping an empty job object alive until the guard exits.
#
# QUIET: a test daemon at Normal priority on a test pipe and state folder; each wrapper runs
# `cmd /c exit 0`.
#   pwsh -NoProfile -File tests/guard-handles.ps1 [-Trees 30] [-Log <file>]
param([int]$Trees = 30, [string]$Log = "$PSScriptRoot\..\docs\runs\guard-handles.txt")

$ErrorActionPreference = 'Continue'
$H = (Resolve-Path "$PSScriptRoot\..\headroom.exe").Path
$scratch = Join-Path ([IO.Path]::GetTempPath()) ("headroom-gh-" + $PID)
New-Item -ItemType Directory -Force $scratch | Out-Null
$env:HEADROOM_STATE = Join-Path $scratch 'state'
$env:HEADROOM_PIPE = '\\.\pipe\headroom-gh-' + $PID
# Roomy, scripted readings of memory and free space (F41): this test is not about the ladder, and on
# a machine short of memory the test daemon's own ladder would hold the test's commands at its gate.
New-Item -ItemType Directory -Force $scratch | Out-Null
$env:HEADROOM_TEST_MEMORY = Join-Path $scratch 'memory-roomy.txt'
Set-Content -Path $env:HEADROOM_TEST_MEMORY -Value ('{0} {1} {2} {3}' -f 48GB, 30GB, 96GB, 64GB)
$env:HEADROOM_TEST_DISK = Join-Path $scratch 'disk-roomy.txt'
Set-Content -Path $env:HEADROOM_TEST_DISK -Value ('T:\ {0} {1}' -f 500GB, 1000GB)
function Say([string]$s) { Add-Content -Path $Log -Value $s; Write-Output $s }
Set-Content -Path $Log -Value "# guard handles, $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss'); $Trees short trees"
$fail = 0

$d = Start-Process -FilePath $H -ArgumentList 'daemon --seconds 120 --no-raise --no-away' -PassThru -NoNewWindow -RedirectStandardError (Join-Path $scratch 'daemon.txt')
Start-Sleep -Milliseconds 1500
$st = & $H status --json | ConvertFrom-Json
$g = Get-Process -Id $st.guard
$d.Refresh(); $g.Refresh()
$guard0 = $g.HandleCount; $daemon0 = $d.HandleCount
for ($i = 0; $i -lt $Trees; $i++) {
    Start-Process -FilePath $H -ArgumentList 'run -- cmd /c exit 0' -NoNewWindow -Wait -RedirectStandardError (Join-Path $scratch "run$i.txt")
}
Start-Sleep -Milliseconds 1500
$d.Refresh(); $g.Refresh()
$guard1 = $g.HandleCount; $daemon1 = $d.HandleCount
$st = & $H status --json | ConvertFrom-Json
$adopted = @(Get-Content (Join-Path $env:HEADROOM_STATE 'log.jsonl') | ForEach-Object { $_ | ConvertFrom-Json } | Where-Object event -eq 'adopt').Count
Say ("  {0} trees adopted, {1} still open; guard handles {2} -> {3} ({4:+0;-0;0}); daemon handles {5} -> {6} ({7:+0;-0;0})" -f $adopted, $st.trees.Count, $guard0, $guard1, ($guard1 - $guard0), $daemon0, $daemon1, ($daemon1 - $daemon0))
if ($guard1 - $guard0 -ge $Trees / 2) { Say "  FAIL  the guard keeps a handle for every tree that has ended"; $fail++ } else { Say "  ok    the guard does not keep handles of trees that have ended" }
if ($daemon1 - $daemon0 -ge $Trees / 2) { Say "  FAIL  the daemon keeps a handle for every tree that has ended"; $fail++ } else { Say "  ok    the daemon does not keep handles of trees that have ended" }
$cpu0 = $g.TotalProcessorTime.TotalMilliseconds
Start-Sleep -Seconds 5
$g.Refresh()
Say ("  the guard over 5 idle seconds: {0:N1} ms of CPU by its own clock-tick accounting (0 or whole 15.6 ms ticks)" -f ($g.TotalProcessorTime.TotalMilliseconds - $cpu0))
Stop-Process -Id $d.Id -Force
Start-Sleep -Milliseconds 800
Remove-Item -Recurse -Force $scratch -ErrorAction SilentlyContinue
Say "== $fail failure(s)"
exit $fail
