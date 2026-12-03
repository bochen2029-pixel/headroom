# tests/masks.ps1 — two fence layouts against each other, alternated and repeated, with the probe
# recording where its piece of work ran. Written when T7's memory-burner run gave a work p50 of
# 56 ms with the first cores reserved and 79 ms with the last, in one sample each (lab notebook).
#
# NEEDS GO-AHEAD (load): a 16-thread burner, by default streaming 32 MB per thread, at Below
# Normal for 2 x Repeat x Seconds. It acts only on what it starts: the probe and the burners.
#   pwsh -NoProfile -File tests/masks.ps1 [-MaskA 0x0FFF] [-MaskB 0xFFF0] [-Repeat 3] [-Seconds 15] [-MemMb 32] [-WorkIters 20000000] [-Log <file>]
param([string]$MaskA = '0x0FFF', [string]$MaskB = '0xFFF0', [int]$Repeat = 3, [int]$Seconds = 15, [int]$Threads = 16, [int]$MemMb = 32,
      [int]$WorkIters = 20000000, [int]$MaxBusyPct = 25, [string]$Log = "$PSScriptRoot\..\docs\runs\masks.txt")

$ErrorActionPreference = 'Continue'
if ($Seconds -lt 5 -or $Seconds -gt 60 -or $Repeat -lt 1 -or $Repeat -gt 5) { Write-Error 'masks: -Seconds 5 to 60, -Repeat 1 to 5'; exit 1 }
$probe = (Resolve-Path "$PSScriptRoot\..\build\tests\probe.exe").Path
$burn = (Resolve-Path "$PSScriptRoot\..\build\tests\burn.exe").Path
$scratch = Join-Path ([IO.Path]::GetTempPath()) ("headroom-masks-" + $PID)
New-Item -ItemType Directory -Force $scratch | Out-Null
function Say([string]$s) { Add-Content -Path $Log -Value $s; Write-Output $s }
Set-Content -Path $Log -Value "# fence layouts $MaskA and $MaskB, $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss'); $Threads threads at Below Normal$(if ($MemMb) { " streaming $MemMb MB each" }); work $WorkIters steps; $Repeat x $Seconds s each"
$busyBefore = [math]::Round(((Get-Counter '\Processor(_Total)\% Processor Time' -SampleInterval 1 -MaxSamples 3).CounterSamples.CookedValue | Measure-Object -Average).Average, 1)
Say "  before: the machine is $busyBefore% busy (limit $MaxBusyPct%)"
if ($busyBefore -gt $MaxBusyPct) { Say '  not run: the machine is not quiet'; exit 3 }

$started = [System.Collections.Generic.List[object]]::new()
$rows = [System.Collections.Generic.List[object]]::new()
try {
    for ($round = 1; $round -le $Repeat; $round++) {
        foreach ($layout in @($MaskA, $MaskB)) {
            $burnArgs = "--threads $Threads --seconds $($Seconds + 4) --priority below_normal --affinity $layout" + $(if ($MemMb) { " --mem-mb $MemMb" } else { '' })
            $burner = Start-Process -FilePath $burn -ArgumentList $burnArgs -PassThru -WindowStyle Hidden -RedirectStandardOutput (Join-Path $scratch "burn-$round-$layout.txt")
            $started.Add($burner)
            Start-Sleep 1
            $sum = & $probe --seconds $Seconds --json --work-iters $WorkIters 2>$null | Where-Object { $_ -like '{"probe"*' } | Select-Object -Last 1 | ConvertFrom-Json
            $burner.WaitForExit(($Seconds + 15) * 1000) | Out-Null
            $bits = [Convert]::ToInt64($layout, 16)
            $onFree = 0; $pieces = 0
            for ($i = 0; $i -lt $sum.work_cpu.Count; $i++) {
                $pieces += $sum.work_cpu[$i]
                if ((($bits -shr $i) -band 1) -eq 0) { $onFree += $sum.work_cpu[$i] }
            }
            $row = [pscustomobject]@{ round = $round; layout = $layout; p50 = $sum.work_ms.p50; p95 = $sum.work_ms.p95; max = $sum.work_ms.max; free = $onFree; n = $pieces; moved = $sum.work_moved; cpus = ($sum.work_cpu -join ' ') }
            $rows.Add($row)
            Say ("  round {0}, burner on {1}: work p50 {2,6:N1} p95 {3,6:N1} max {4,6:N1} ms; {5} of {6} pieces ended on a reserved processor, {7} moved; per processor 0..15: {8}" -f $round, $layout, $row.p50, $row.p95, $row.max, $row.free, $row.n, $row.moved, $row.cpus)
            Start-Sleep 2
        }
    }
} finally {
    foreach ($proc in $started) { if ($proc -and -not $proc.HasExited) { Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue } }
}
foreach ($layout in @($MaskA, $MaskB)) {
    $mine = @($rows | Where-Object layout -eq $layout)
    Say ("  {0}: work p50 {1} ms, p95 {2} ms over {3} rounds; on a reserved processor {4} of {5}" -f $layout, (($mine | ForEach-Object { '{0:N1}' -f $_.p50 }) -join ' / '), (($mine | ForEach-Object { '{0:N1}' -f $_.p95 }) -join ' / '), $mine.Count, ($mine | Measure-Object -Property free -Sum).Sum, ($mine | Measure-Object -Property n -Sum).Sum)
}
Remove-Item -Recurse -Force $scratch -ErrorAction SilentlyContinue
