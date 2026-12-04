# tests/blow.ps1 — the emergency blow's engine, fired inside a scope (stage 2b; D52): a stand-in
# tree of a couple of hundred processes that keeps starting children is ended whole, quickly, and
# nothing outside it is touched.
#
# What it starts: a tree of its own (a cmd, four cmds under it, about 200 idle pings under those,
# and a loop that starts five short pings every second), and a small control tree beside it. What
# it fires: `headroom blow --fire --only-under <the tree's root>`, which runs in that one command,
# with no daemon. Then a test daemon of its own (own pipe, state folder and config, roomy scripted
# readings, a tray icon and its panel for a few seconds, a blow key bound to Ctrl+Alt+Shift+F20 if
# that chord is free): a second tree of about fifty is ended through it, suspended first under its
# journal; and the whole-session blow, asked of it from the command line, by posted hotkey messages
# and by posted and sent clicks on its panel, must fire nothing: only a hand on a mouse fires it,
# and a daemon off the default pipe refuses even that. Nothing here can end the session.
# A SMALL LOAD for under a minute: a couple of hundred process starts, then idle pings. Classed
# with the load tests all the same (spikes/README.md): it needs the operator's go-ahead.
# -InputOnly is QUIET and needs none: no tree, no scoped blow; only the test daemon (a hidden window,
# no hotkey bound), one idle ping as the control, the command line's --fire --yes and posted
# WM_HOTKEY messages, each of which must end nothing (the review of the blow's wiring, 1 and 2).
#   pwsh -NoProfile -File tests/blow.ps1 [-Log <file>] [-Pings 200] [-InputOnly]
param([string]$Log = "$PSScriptRoot\..\docs\runs\blow.txt", [int]$Pings = 200, [switch]$InputOnly)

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
# Every process under a root, by the parent each one names (the root itself not included), and
# only one created after that parent: a PID the system has handed on names an older process
# (the review of the wiring's fixes, E4).
function Under([int]$rootId) {
    $kids = @{}; $made = @{}
    foreach ($p in Get-CimInstance Win32_Process -Property ProcessId, ParentProcessId, Name, CreationDate) {
        $made[[int]$p.ProcessId] = $p.CreationDate
        $parent = [int]$p.ParentProcessId
        if (-not $kids.ContainsKey($parent)) { $kids[$parent] = [System.Collections.Generic.List[object]]::new() }
        $kids[$parent].Add($p)
    }
    $out = [System.Collections.Generic.List[object]]::new()
    $queue = [System.Collections.Generic.Queue[int]]::new()
    $queue.Enqueue($rootId)
    while ($queue.Count -gt 0) {
        $at = $queue.Dequeue()
        if (-not $kids.ContainsKey($at)) { continue }
        foreach ($k in $kids[$at]) {
            if ($made.ContainsKey($at) -and $k.CreationDate -lt $made[$at]) { continue }
            $out.Add($k); $queue.Enqueue([int]$k.ProcessId)
        }
    }
    return $out
}
# What this script started, by PID and creation time: the cleanup ends exactly these, never a
# process chosen by its command line (E4).
$mine = @{}
function Note([object[]]$procs) { foreach ($p in $procs) { if ($p -and $p.ProcessId) { $mine[[int]$p.ProcessId] = $p.CreationDate } } }
function EndMine() {
    foreach ($procId in @($mine.Keys)) {
        $now = Get-CimInstance Win32_Process -Filter "ProcessId=$procId" -Property ProcessId, CreationDate -ErrorAction SilentlyContinue
        if ($now -and $now.CreationDate -eq $mine[$procId]) { Stop-Process -Id $procId -Force -ErrorAction SilentlyContinue }
    }
}
# The desktop as a root: a copy of cmd.exe named explorer.exe in the scratch folder stands in, since
# the root check refuses the desktop's images by name; the real Explorer is never named (E4).
$fake = $null
function DesktopStandIn() {
    $fakePath = Join-Path $scratch 'explorer.exe'
    Copy-Item -Path "$env:SystemRoot\System32\cmd.exe" -Destination $fakePath -Force
    $script:fake = Start-Process -FilePath $fakePath -ArgumentList '/c ping -n 30 127.0.0.1 >nul' -WindowStyle Hidden -PassThru
    $null = $script:fake.Handle
    WaitFor { @(Under $script:fake.Id).Count -ge 1 } 5 | Out-Null
    Note @(Under $script:fake.Id)
    $out = (& $exe blow --fire --only-under $script:fake.Id --max 1 2>&1) -join ' '
    $code = $LASTEXITCODE
    Say "  a stand-in named explorer.exe as the root -> exit ${code}: $out"
    Expect ($code -eq 1 -and $out -like '*not a tree to end*' -and (Alive $script:fake.Id)) 'the desktop is refused as a root (a stand-in named explorer.exe, never the real one)'
}
Add-Type -TypeDefinition '
using System;
using System.Runtime.InteropServices;
public static class HrBlow {
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern IntPtr FindWindowExW(IntPtr parent, IntPtr after, string cls, string title);
    [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr w, out uint pid);
    [DllImport("user32.dll")] static extern bool PostMessageW(IntPtr w, uint msg, IntPtr wp, IntPtr lp);
    public static IntPtr Find(string cls, uint owner) {
        IntPtr w = IntPtr.Zero;
        while ((w = FindWindowExW(IntPtr.Zero, w, cls, null)) != IntPtr.Zero) { uint p; GetWindowThreadProcessId(w, out p); if (p == owner) return w; }
        return IntPtr.Zero;
    }
    public static void Post(IntPtr w, uint msg, long wp, long lp) { PostMessageW(w, msg, (IntPtr)wp, (IntPtr)lp); }
    [DllImport("user32.dll")] static extern IntPtr SendMessageW(IntPtr w, uint msg, IntPtr wp, IntPtr lp);
    public static void Send(IntPtr w, uint msg, long wp, long lp) { SendMessageW(w, msg, (IntPtr)wp, (IntPtr)lp); }
    [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr w);
    [StructLayout(LayoutKind.Sequential)] struct Box { public int Left, Top, Right, Bottom; }
    [DllImport("user32.dll")] static extern bool GetClientRect(IntPtr w, out Box r);
    public static int[] ClientSize(IntPtr w) { Box r; GetClientRect(w, out r); return new int[] { r.Right - r.Left, r.Bottom - r.Top }; }
    [DllImport("user32.dll")] static extern bool RegisterHotKey(IntPtr w, int id, uint mods, uint vk);
    [DllImport("user32.dll")] static extern bool UnregisterHotKey(IntPtr w, int id);
    public static bool Free(uint mods, uint vk) { if (!RegisterHotKey(IntPtr.Zero, 0x4842, mods, vk)) return false; UnregisterHotKey(IntPtr.Zero, 0x4842); return true; }
    // The title of the panel, which screen readers read and the panel keeps in step with its state:
    // it says when its question waits to be armed. WM_GETTEXT, which the system carries across processes.
    [DllImport("user32.dll", EntryPoint = "SendMessageW", CharSet = CharSet.Unicode)] static extern IntPtr SendText(IntPtr w, uint msg, IntPtr wp, System.Text.StringBuilder lp);
    public static string Title(IntPtr w) { var sb = new System.Text.StringBuilder(512); SendText(w, 0x000D, (IntPtr)512, sb); return sb.ToString(); }
}'
$daemon = $null; $small = $null
function Alive([int]$procId) { [bool](Get-Process -Id $procId -ErrorAction SilentlyContinue) }
function Events() { @(Get-Content (Join-Path $env:HEADROOM_STATE 'log.jsonl') -ErrorAction SilentlyContinue | ForEach-Object { try { $_ | ConvertFrom-Json } catch { } }) }

$perBranch = [int][math]::Ceiling($Pings / 4)
Set-Content -Path (Join-Path $scratch 'branch.cmd') -Encoding ascii -Value @('@echo off', "for /l %%i in (1,1,$perBranch) do start `"`" /b ping -n 911 127.0.0.1 >nul", 'ping -n 911 127.0.0.1 >nul')
Set-Content -Path (Join-Path $scratch 'root.cmd') -Encoding ascii -Value @('@echo off', 'for /l %%b in (1,1,4) do start "" /b cmd /c "%~dp0branch.cmd"', ':again', 'for /l %%s in (1,1,5) do start "" /b ping -n 2 127.0.0.1 >nul', 'ping -n 2 127.0.0.1 >nul', 'goto again')

$tree = $null; $control = $null
try {
    if ($InputOnly) {
    Say "== -InputOnly: no tree and no scoped blow; one idle ping as the control"
    $control = Start-Process -FilePath "$env:SystemRoot\System32\cmd.exe" -ArgumentList '/c ping -n 60 127.0.0.1 >nul' -WindowStyle Hidden -PassThru
    $null = $control.Handle
    WaitFor { @(Under $control.Id | Where-Object Name -eq 'PING.EXE').Count -ge 1 } 10 | Out-Null
    $controlPing = @(Under $control.Id | Where-Object Name -eq 'PING.EXE') | Select-Object -First 1
    Note @(Under $control.Id)
    Expect ($null -ne $controlPing) 'the control runs'
    DesktopStandIn
    } else {
    Say "== a tree of its own, and a control tree beside it"
    $tree = Start-Process -FilePath "$env:SystemRoot\System32\cmd.exe" -ArgumentList "/c `"$(Join-Path $scratch 'root.cmd')`"" -WindowStyle Hidden -PassThru
    $control = Start-Process -FilePath "$env:SystemRoot\System32\cmd.exe" -ArgumentList '/c ping -n 311 127.0.0.1 >nul' -WindowStyle Hidden -PassThru
    $null = $tree.Handle; $null = $control.Handle
    $grown = WaitFor { @(Under $tree.Id | Where-Object Name -eq 'PING.EXE').Count -ge $Pings } 90
    $before = @(Under $tree.Id)
    $controlPing = @(Under $control.Id | Where-Object Name -eq 'PING.EXE') | Select-Object -First 1
    Note $before
    Note @(Under $control.Id)
    Say "  the tree under $($tree.Id): $($before.Count) processes ($(@($before | Where-Object Name -eq 'PING.EXE').Count) pings, $(@($before | Where-Object Name -eq 'cmd.exe').Count) cmds, $(@($before | Where-Object Name -eq 'conhost.exe').Count) console hosts); it starts five more every second"
    Expect ($grown -and $null -ne $controlPing) "the tree has grown to $Pings pings or more, and the control tree runs"

    Say "== looking, and the refusals: nothing is ended by any of these"
    $plan = & $exe blow --list --only-under $tree.Id --json | ConvertFrom-Json
    Say "  blow --list --only-under: would end $($plan.would_end) processes ($([math]::Round($plan.would_end_bytes / 1MB)) MB): $((@($plan.programs) | ForEach-Object { "$($_.image) x$($_.n)" }) -join ', ')"
    Expect ($plan.would_end -ge $Pings -and @($plan.programs | Where-Object { $_.image -notin @('cmd.exe', 'PING.EXE') }).Count -eq 0) 'the plan for the tree names its cmds and pings and nothing else'
    $out = (& $exe blow --fire --only-under $tree.Id 2>&1) -join ' '
    Say "  with the limit left at 64 -> exit ${LASTEXITCODE}: $out"
    Expect ($LASTEXITCODE -eq 2 -and $out -like '*above the limit*' -and @(Under $tree.Id).Count -ge $Pings) 'a tree above the limit is refused whole: nothing is ended'
    DesktopStandIn
    $out = (& $exe blow --fire --only-under $PID --max 1 2>&1) -join ' '
    Say "  this script's own process as the root -> exit ${LASTEXITCODE}: $out"
    Expect ($LASTEXITCODE -eq 1 -and $out -like '*runs under*') 'something the command itself runs under is refused as a root'
    $out = (& $exe blow --fire 2>&1) -join ' '
    Expect ($LASTEXITCODE -eq 5 -and $out -like '*add --yes*') 'without --yes the whole-session blow is not asked for, and it says how'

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
    }

    Say "== through a test daemon: nothing fires from the command line, the keyboard or a posted click$(if (-not $InputOnly) { '; a scoped blow suspends first' })"
    $env:HEADROOM_TEST_MEMORY = Join-Path $scratch 'memory-roomy.txt'
    Set-Content -Path $env:HEADROOM_TEST_MEMORY -Value ('{0} {1} {2} {3}' -f 48GB, 30GB, 96GB, 64GB)
    $env:HEADROOM_TEST_DISK = Join-Path $scratch 'disk-roomy.txt'
    Set-Content -Path $env:HEADROOM_TEST_DISK -Value ('T:\ {0} {1}' -f 500GB, 1000GB)
    # A blow key bound to a chord nobody uses, if it is free (tried with a registration of this
    # script's own first), so that a posted WM_HOTKEY meets the real check (the review of the wiring's fixes,
    # E1); the knob's keys unbound; no confirmation, the case where one click fires; no flyout.
    $chord = 'Ctrl+Alt+Shift+F20'
    $chordFree = [HrBlow]::Free(7, 0x83)   # MOD_ALT | MOD_CONTROL | MOD_SHIFT, VK_F20
    Say "  the blow key for the test daemon: $chord, $(if ($chordFree) { 'free' } else { 'TAKEN by another program: no blow key, E1 not judged' })"
    Set-Content -Path $env:HEADROOM_CONFIG -Encoding utf8 -Value @('[hotkeys]', 'up = "none"', 'down = "none"', 'toggle = "none"', "blow = `"$(if ($chordFree) { $chord } else { 'none' })`"", '[blow]', 'confirm = false', '[ui]', 'flyout = false')
    $daemon = Start-Process -FilePath $exe -ArgumentList 'daemon --seconds 180 --no-raise --no-away --ui' -PassThru -NoNewWindow -RedirectStandardError (Join-Path $scratch 'daemon.txt')
    $null = $daemon.Handle
    $up = WaitFor { try { ((& $exe status --json 2>$null) | ConvertFrom-Json).ok } catch { $false } } 8
    Expect $up 'a test daemon runs, on a pipe of its own'

    $win = [IntPtr]::Zero; $panel = [IntPtr]::Zero
    WaitFor { $script:win = [HrBlow]::Find('HeadroomUi', [uint32]$daemon.Id); $script:panel = [HrBlow]::Find('HeadroomPanel', [uint32]$daemon.Id); $script:win -ne [IntPtr]::Zero -and $script:panel -ne [IntPtr]::Zero } 5 | Out-Null
    function Asked() { @(Events | Where-Object { $_.event -eq 'blow_asked' }).Count }
    function Hide() { [HrBlow]::Post($panel, 0x0100, 0x1B, 0); WaitFor { -not [HrBlow]::IsWindowVisible($panel) } 2 }   # Escape
    # A click inside the panel, as a share of its width; the buttons' row is at 0.595 of its height
    # (BLOW NOW at 0.25, EMERGENCY BLOW at 0.5); posted, and sent: neither is a hand on a mouse. Each
    # is a whole click, button-down then button-up, so that the panel's hardware test is what refuses
    # it, not the missing button-down (the final review of the blow, B3).
    # Held: the button-up 1.2 s after the button-down, longer than the panel's hold of a second, so
    # that the hold is not what refuses it: a press and hold that is not a hand fires nothing either
    # (D61, the review of the panel check).
    function NotByHand([double]$across, [int]$holdMs = 0) {
        $size = [HrBlow]::ClientSize($panel)
        $at = (([int]($size[1] * 0.595)) -shl 16) -bor [int]($size[0] * $across)
        [HrBlow]::Post($panel, 0x0201, 1, $at)
        Start-Sleep -Milliseconds $holdMs
        [HrBlow]::Post($panel, 0x0202, 0, $at)
        Start-Sleep -Milliseconds 200
        [HrBlow]::Send($panel, 0x0201, 1, $at)
        Start-Sleep -Milliseconds $holdMs
        [HrBlow]::Send($panel, 0x0202, 0, $at)
        Start-Sleep -Milliseconds 400
    }

    # E3: `--fire --yes` never fires. On a test daemon it walks every gate; under a coding-harness
    # session (as this script runs) the last one refuses, else the panel opens. Never the pipe's
    # refusal, which belongs to the fire itself now (the review of the wiring's fixes, E3).
    $out = (& $exe blow --fire --yes 2>&1) -join ' '
    $code = $LASTEXITCODE
    Say "  headroom blow --fire --yes, asked of the test daemon -> exit ${code}: $out"
    $byHarness = $code -eq 1 -and $out -like '*coding-harness session*'
    $opened = $code -eq 0 -and $out -like '*panel is open*'
    Expect (($byHarness -or $opened) -and $out -notlike '*default pipe*' -and (Asked) -eq 0 -and (Alive $control.Id)) '--fire --yes fires nothing: every gate before the panel is walked (here the last, the harness, refuses, or the panel opens)'
    if ($opened) { Hide | Out-Null }

    # E1: a posted WM_HOTKEY for a bound, registered blow key opens the panel at most: the keyboard
    # never fires (the review of the wiring's fixes, C). On the wiring as first written two of them fired.
    $registered = $chordFree -and ((Get-Content (Join-Path $scratch 'daemon.txt') -Raw -ErrorAction SilentlyContinue) -like "*blow ${chord}: ok*")
    $refusedBefore = @(Events | Where-Object { $_.event -eq 'blow_refused' }).Count
    [HrBlow]::Post($win, 0x0312, 4, 0)
    [HrBlow]::Post($win, 0x0312, 4, 0)
    Start-Sleep -Seconds 2
    $shown = [HrBlow]::IsWindowVisible($panel)
    $refusedAfter = @(Events | Where-Object { $_.event -eq 'blow_refused' }).Count
    $askedTitle = [HrBlow]::Title($panel)
    Say "  two WM_HOTKEY 4 posted, the key $(if ($registered) { 'registered' } else { 'NOT registered' }): the panel $(if ($shown) { 'opened at its question' } else { 'did not open' }); blow_asked $(Asked), new blow_refused $($refusedAfter - $refusedBefore); its title: '$askedTitle'"
    if ($chordFree) { Expect ($registered -and $shown -and (Asked) -eq 0 -and $refusedAfter -eq $refusedBefore) 'with the blow key bound and registered, a posted WM_HOTKEY 4 opens the panel at its question and fires nothing' }
    # The question fires only by press and hold, and says so; its title, which screen readers read,
    # too (D61).
    if ($chordFree) { Expect ($shown -and $askedTitle -like '*hold BLOW NOW*') 'opened by the hotkey, the question says to hold BLOW NOW (its title)' }

    # E2: clicks that are not a hand on a mouse fire nothing: on BLOW NOW, and with confirm = false on
    # EMERGENCY BLOW, posted and sent alike, each after the 600 ms guard (the review of the wiring's fixes, E2).
    if (-not $shown) { [HrBlow]::Post($win, 0x0312, 4, 0); WaitFor { [HrBlow]::IsWindowVisible($panel) } 3 | Out-Null }
    Start-Sleep -Milliseconds 800
    NotByHand 0.25 1200
    $nowIgnored = (Asked) -eq 0 -and [HrBlow]::IsWindowVisible($panel)
    $stillAsking = [HrBlow]::Title($panel) -like '*hold BLOW NOW*'   # the question is still there, unanswered (not the one-step panel)
    $hidden1 = Hide
    # What the tray icon sends for a left click: the panel with EMERGENCY BLOW. A posted message gives
    # no right to take the foreground, so the panel may show and hide again at once (it closes when it
    # loses the focus). The leg counts only when the panel is shown right before its clicks: a hidden
    # panel refuses every click as not drawn, which would test nothing (the review of the final fixes, 4).
    [HrBlow]::Post($win, 0x8001, 0, 0x0400)
    $plain = $false
    for ($poll = 0; $poll -lt 60 -and -not $plain; $poll++) { $plain = [HrBlow]::IsWindowVisible($panel); if (-not $plain) { Start-Sleep -Milliseconds 25 } }
    Start-Sleep -Milliseconds 800
    $blowShown = [HrBlow]::IsWindowVisible($panel)
    if ($blowShown) { NotByHand 0.5 1200 }
    $blowIgnored = (Asked) -eq 0
    $hidden2 = Hide
    $blowLeg = if ($blowShown) { "ignored $blowIgnored" } else { "NOT EXERCISED: the panel was not shown at its clicks (seen after the posted tray message: $plain)" }
    Say "  posted and sent presses held 1.2 s: on BLOW NOW ignored $nowIgnored, the question still asking $stillAsking; on EMERGENCY BLOW (confirm = false) $blowLeg; Escape hid the panel $hidden1, $hidden2"
    Expect ($chordFree -eq $false -or ($nowIgnored -and $stillAsking -and (-not $blowShown -or $blowIgnored) -and $hidden1 -and $hidden2 -and (Asked) -eq 0 -and (Alive $control.Id))) 'posted and sent presses held past the hold fire nothing (on BLOW NOW; on EMERGENCY BLOW when the panel was shown); Escape hides the panel'

    if (-not $InputOnly) {
    $small = Start-Process -FilePath "$env:SystemRoot\System32\cmd.exe" -ArgumentList "/c `"$(Join-Path $scratch 'branch.cmd')`"" -WindowStyle Hidden -PassThru
    $null = $small.Handle
    $grown2 = WaitFor { @(Under $small.Id | Where-Object Name -eq 'PING.EXE').Count -ge $perBranch } 60
    Note @(Under $small.Id)
    $smallCount = @(Under $small.Id | Where-Object Name -ne 'conhost.exe').Count + 1
    $out = (& $exe blow --fire --only-under $small.Id --daemon --max 500 2>&1) -join ' '
    $smallExit = $LASTEXITCODE
    Say "  headroom blow --fire --only-under <a tree of $smallCount> --daemon -> exit ${smallExit}: $out"
    $sum2 = Events | Where-Object { $_.event -eq 'blow' } | Select-Object -Last 1
    $st = try { (& $exe status --json 2>$null) | ConvertFrom-Json } catch { $null }
    Expect ($grown2 -and $smallExit -eq 0 -and -not (Alive $small.Id) -and @(Under $small.Id | Where-Object Name -ne 'conhost.exe').Count -eq 0) 'through the daemon, the tree is ended whole'
    Expect ([int]$sum2.suspended_first -ge $perBranch -and "$($sum2.extent)" -eq 'scoped' -and $st -and [int]$st.suspended -eq 0) 'each of its processes was suspended first, under the daemon''s journal, and nothing is left suspended'
    Expect ((Alive $control.Id) -and (Alive ([int]$controlPing.ProcessId))) 'the control tree runs on'
    }
    & $exe daemon --stop 2>&1 | Out-Null
    Expect ($daemon.WaitForExit(8000) -and $daemon.ExitCode -eq 0) 'the test daemon stops cleanly'
} catch {
    Say "  FAIL  the test itself broke: $($_.Exception.Message) (line $($_.InvocationInfo.ScriptLineNumber))"
    $fail++
} finally {
    if ($daemon -and -not $daemon.HasExited) { & $exe daemon --stop 2>&1 | Out-Null; if (-not $daemon.WaitForExit(5000)) { Stop-Process -Id $daemon.Id -Force -ErrorAction SilentlyContinue } }
    # Only what this script started: its roots (their handles are held, so their PIDs are theirs), and
    # every process noted under them, by PID and creation time (the review of the wiring's fixes, E4).
    foreach ($root in @($tree, $control, $small, $fake)) {
        if (-not $root) { continue }
        Note @(Under $root.Id | Where-Object Name -ne 'conhost.exe')
        if (-not $root.HasExited) { Stop-Process -Id $root.Id -Force -ErrorAction SilentlyContinue }
    }
    EndMine
}
Start-Sleep -Milliseconds 500
Remove-Item -Recurse -Force $scratch -ErrorAction SilentlyContinue
Say "== $fail failure(s)"
exit $fail
