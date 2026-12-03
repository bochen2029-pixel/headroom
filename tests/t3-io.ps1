# tests/t3-io.ps1 — T3 part two: what a bucket's disk I/O costs a foreground reader at each I/O
# priority, and what each priority costs the bucket. Decides the stage 1 default for io_priority.
#
# NEEDS GO-AHEAD (spikes/README.md): gigabytes of unbuffered writes and reads on -Volume (D: by
# default, a SATA SSD no workspace lives on; the system volume is refused by disk.exe itself).
# The writer's file is -Mb MB, rewritten in place, and deletes itself on close; the reader's file
# is 1 GB; both live in one named folder that the script deletes. Every writer has a run length,
# disk.exe refuses to leave the volume under -MinFreeGb, and the run refuses to start on a busy
# machine. Order effects (a small SSD write cache filling up) are evened out by running the reader
# beside each priority twice, in the order normal, low, very_low, very_low, low, normal.
#   pwsh -NoProfile -File tests/t3-io.ps1 [-Volume D:] [-Mb 1024] [-Seconds 15] [-MinFreeGb 20] [-Log <file>] [-Plan]
param([string]$Volume = 'D:', [int]$Mb = 1024, [int]$Seconds = 15, [int]$MinFreeGb = 20, [int]$MaxBusyPct = 25,
      [string]$Log = "$PSScriptRoot\..\docs\runs\t3-io.txt", [switch]$Plan)

$ErrorActionPreference = 'Continue'
if ($Seconds -lt 5 -or $Seconds -gt 60) { Write-Error 't3: -Seconds must be from 5 to 60'; exit 1 }
$diskExe = (Resolve-Path "$PSScriptRoot\..\build\tests\disk.exe").Path
$order = @('normal', 'low', 'very_low', 'very_low', 'low', 'normal')
if ($Plan) {
    "t3: on $Volume, a $Mb MB writer and a 1 GB reader file; the reader alone, then beside the writer at $($order -join ', '), then alone again; $Seconds s each, about $([math]::Ceiling((8 * ($Seconds + 5) + 15) / 60)) min"
    exit 0
}
$dir = "$Volume\headroom-t3-$PID"
function Say([string]$s) { Add-Content -Path $Log -Value $s; Write-Output $s }
Set-Content -Path $Log -Value "# headroom T3 part two, $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss'); $Volume; writer $Mb MB unbuffered write-through, reader 4 KB random unbuffered every 5 ms; $Seconds s each"
$vol = Get-Volume -DriveLetter $Volume.TrimEnd(':')
$busyBefore = [math]::Round(((Get-Counter '\Processor(_Total)\% Processor Time' -SampleInterval 1 -MaxSamples 3).CounterSamples.CookedValue | Measure-Object -Average).Average, 1)
Say ("  before: the machine is {0}% busy (limit {1}%); {2} has {3:N1} GiB free; QUIET_BOX.flag {4}" -f $busyBefore, $MaxBusyPct, $Volume, ($vol.SizeRemaining / 1GB), $(if (Test-Path (Join-Path $env:TEMP 'QUIET_BOX.flag')) { 'present' } else { 'absent' }))
if ($busyBefore -gt $MaxBusyPct) { Say '  not run: the machine is not quiet'; exit 3 }
if ($vol.SizeRemaining / 1GB -lt $MinFreeGb + ($Mb + 1024) / 1024 + 1) { Say '  not run: not enough free space for the files and the floor'; exit 3 }

$results = [System.Collections.Generic.List[object]]::new()
$writers = [System.Collections.Generic.List[object]]::new()
function ReadAlone([string]$name) {
    $r = & $diskExe --reader "$dir\reader.bin" --seconds $Seconds | Select-Object -Last 1 | ConvertFrom-Json
    $script:results.Add([pscustomobject]@{ name = $name; io = ''; reader = $r; writer = $null })
    Say ("  {0,-26} reader p50 {1,6:N3} p95 {2,6:N3} p99 {3,6:N3} max {4,7:N3} ms ({5} reads)" -f $name, $r.p50, $r.p95, $r.p99, $r.max, $r.reads)
}
try {
    New-Item -ItemType Directory -Force $dir | Out-Null
    $made = & $diskExe --make "$dir\reader.bin" --mb 1024 --min-free-gb $MinFreeGb | Select-Object -Last 1 | ConvertFrom-Json
    if (-not $made.ok) { Say '  not run: the reader file could not be made'; exit 2 }
    Start-Sleep 3
    ReadAlone 'reader alone'
    $i = 0
    foreach ($io in $order) {
        $i++
        $out = Join-Path ([IO.Path]::GetTempPath()) ("headroom-t3-writer-$PID-$i.txt")
        $w = Start-Process -FilePath $diskExe -ArgumentList "--writer $dir --mb $Mb --io $io --seconds $($Seconds + 4) --min-free-gb $MinFreeGb" -PassThru -WindowStyle Hidden -RedirectStandardOutput $out
        $writers.Add($w)
        Start-Sleep 2
        $r = & $diskExe --reader "$dir\reader.bin" --seconds $Seconds | Select-Object -Last 1 | ConvertFrom-Json
        $w.WaitForExit(($Seconds + 30) * 1000) | Out-Null
        $wr = Get-Content $out -ErrorAction SilentlyContinue | Select-Object -Last 1 | ConvertFrom-Json
        Remove-Item $out -ErrorAction SilentlyContinue
        $results.Add([pscustomobject]@{ name = "beside $io ($i)"; io = $io; reader = $r; writer = $wr })
        Say ("  {0,-26} reader p50 {1,6:N3} p95 {2,6:N3} p99 {3,6:N3} max {4,7:N3} ms | writer {5,6:N1} MB/s written, {6,6:N1} MB/s read (I/O priority set: {7})" -f "beside $io ($i)", $r.p50, $r.p95, $r.p99, $r.max, $wr.write_mb_s, $wr.read_mb_s, $wr.io_set)
        Start-Sleep 3
    }
    ReadAlone 'reader alone again'
} finally {
    foreach ($w in $writers) { if ($w -and -not $w.HasExited) { Stop-Process -Id $w.Id -Force -ErrorAction SilentlyContinue } }
    Start-Sleep 1
    Remove-Item -Recurse -Force $dir -ErrorAction SilentlyContinue
}

$base = $results | Where-Object name -eq 'reader alone' | Select-Object -First 1
Say "== by priority (two runs each), against the reader alone (p95 $($base.reader.p95) ms)"
foreach ($io in @('normal', 'low', 'very_low')) {
    $mine = @($results | Where-Object io -eq $io)
    $p95 = ($mine | ForEach-Object { $_.reader.p95 } | Measure-Object -Average).Average
    $p99 = ($mine | ForEach-Object { $_.reader.p99 } | Measure-Object -Average).Average
    $wmb = ($mine | ForEach-Object { $_.writer.write_mb_s } | Measure-Object -Average).Average
    $rmb = ($mine | ForEach-Object { $_.writer.read_mb_s } | Measure-Object -Average).Average
    Say ("  {0,-9} reader p95 {1,6:N3} ms (x{2,5:N2}), p99 {3,6:N3} ms | writer {4,6:N1} MB/s written, {5,6:N1} MB/s read" -f $io, $p95, ($p95 / $base.reader.p95), $p99, $wmb, $rmb)
}
Say ("  the folder {0} is {1}" -f $dir, $(if (Test-Path $dir) { 'STILL THERE' } else { 'gone' }))
$json = @($results | ForEach-Object { '{{"name":"{0}","reader_p95":{1},"reader_p99":{2},"reader_max":{3},"write_mb_s":{4},"read_mb_s":{5}}}' -f $_.name, $_.reader.p95, $_.reader.p99, $_.reader.max, $(if ($_.writer) { $_.writer.write_mb_s } else { 'null' }), $(if ($_.writer) { $_.writer.read_mb_s } else { 'null' }) }) -join ','
Say ('{"test":"t3-io","volume":"' + $Volume + '","mb":' + $Mb + ',"seconds":' + $Seconds + ',"runs":[' + $json + ']}')
