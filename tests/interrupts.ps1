# tests/interrupts.ps1 — T4b's quiet half: where interrupts and DPCs land, per logical processor.
# If they land mostly on processor 0, that argues for keeping the bucket off the first core.
#
# QUIET: it reads performance counters and nothing else.
#   pwsh -NoProfile -File tests/interrupts.ps1 [-Seconds 10] [-Log <file>]
param([int]$Seconds = 10, [string]$Log = "$PSScriptRoot\..\docs\runs\interrupts.txt")

$counters = '\Processor(*)\% Interrupt Time', '\Processor(*)\% DPC Time', '\Processor(*)\Interrupts/sec', '\Processor(*)\% Processor Time'
$samples = Get-Counter -Counter $counters -SampleInterval 1 -MaxSamples $Seconds
$rows = @{}
foreach ($set in $samples) {
    foreach ($c in $set.CounterSamples) {
        $cpu = $c.InstanceName
        if (-not $rows.ContainsKey($cpu)) { $rows[$cpu] = @{ int = @(); dpc = @(); ips = @(); busy = @() } }
        switch -Wildcard ($c.Path) {
            '*% interrupt time' { $rows[$cpu].int += $c.CookedValue }
            '*% dpc time' { $rows[$cpu].dpc += $c.CookedValue }
            '*interrupts/sec' { $rows[$cpu].ips += $c.CookedValue }
            '*% processor time' { $rows[$cpu].busy += $c.CookedValue }
        }
    }
}
function Avg($a) { if ($a.Count) { ($a | Measure-Object -Average).Average } else { 0 } }
$out = @("# interrupts and DPCs per logical processor, $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss'), $Seconds one-second samples",
    '  cpu      interrupt %   DPC %   interrupts/s   busy %')
$order = @($rows.Keys | Where-Object { $_ -ne '_total' } | Sort-Object { [int]$_ }) + @('_total')
foreach ($cpu in $order) {
    $r = $rows[$cpu]
    $out += ('  {0,-7} {1,10:N2} {2,9:N2} {3,13:N0} {4,8:N1}' -f $cpu, (Avg $r.int), (Avg $r.dpc), (Avg $r.ips), (Avg $r.busy))
}
$cpus = @($order | Where-Object { $_ -ne '_total' })
$ipsAll = ($cpus | ForEach-Object { Avg $rows[$_].ips } | Measure-Object -Sum).Sum
$share0 = if ($ipsAll -gt 0) { 100 * (Avg $rows['0'].ips) / $ipsAll } else { 0 }
$shareFirst = if ($ipsAll -gt 0) { 100 * ((Avg $rows['0'].ips) + (Avg $rows['1'].ips)) / $ipsAll } else { 0 }
$last = $cpus[-2..-1]
$shareLast = if ($ipsAll -gt 0) { 100 * (($last | ForEach-Object { Avg $rows[$_].ips } | Measure-Object -Sum).Sum) / $ipsAll } else { 0 }
$out += ('  processor 0 takes {0:N1}% of all interrupts; the first core (0, 1) {1:N1}%; the last core ({2}) {3:N1}%; an even share per core is {4:N1}%' -f $share0, $shareFirst, ($last -join ', '), $shareLast, (200 / $cpus.Count))
$out += ('{{"test":"interrupts","seconds":{0},"cpu0_share_pct":{1:F1},"first_core_share_pct":{2:F1},"last_core_share_pct":{3:F1},"interrupts_per_s":{4:F0}}}' -f $Seconds, $share0, $shareFirst, $shareLast, $ipsAll)
Set-Content -Path $Log -Value $out
$out
