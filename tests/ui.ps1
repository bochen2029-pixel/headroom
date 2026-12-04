# tests/ui.ps1 — the tray icon, the flyout and the hotkeys (spec 14, D47), on a test daemon started
# with --ui. Also stage 1's acceptance item for the knob through the hotkeys: a turn takes effect
# within 100 ms, and twenty turns in a second leave the right level.
#
# What it puts on the desktop, for about half a minute: one more tray icon, a flyout shown a few
# times near the bottom of the screen, and three hotkeys nothing else uses (Ctrl+Alt+Shift+F22,
# F23 and F24), registered while the test daemon runs and released when it stops (checked).
#
# The knob is tested in two tiers. The daemon's side always: WM_HOTKEY messages are posted to its
# window, exactly what Windows posts for a registered hotkey. Real key presses only when the
# session is unlocked AND nobody has touched the keyboard or mouse for -MinIdleS seconds;
# otherwise that tier is skipped and said so (a locked session takes no synthetic input, and an
# operator at the keyboard must not get Ctrl+Alt+Shift held under their fingers). The screen is
# captured only inside the flyout's own rectangle, and not at all while the session is locked.
# QUIET in load: no load generator, nothing acted on but a test daemon.
#   pwsh -NoProfile -File tests/ui.ps1 [-Log <file>] [-MinIdleS 30] [-NoKeys]
param([string]$Log = "$PSScriptRoot\..\docs\runs\ui.txt", [int]$MinIdleS = 30, [switch]$NoKeys)

$ErrorActionPreference = 'Continue'
$exe = (Resolve-Path "$PSScriptRoot\..\headroom.exe").Path
$scratch = Join-Path ([IO.Path]::GetTempPath()).TrimEnd('\') ("headroom-ui-" + $PID)
New-Item -ItemType Directory -Force $scratch | Out-Null
$env:HEADROOM_STATE = Join-Path $scratch 'state'
$env:HEADROOM_PIPE = '\\.\pipe\headroom-ui-' + $PID
# Roomy, scripted readings of memory and free space (F41): this test is not about the ladder, and on
# a machine short of memory the test daemon's own ladder would hold the test's commands at its gate.
New-Item -ItemType Directory -Force $scratch | Out-Null
$env:HEADROOM_TEST_MEMORY = Join-Path $scratch 'memory-roomy.txt'
Set-Content -Path $env:HEADROOM_TEST_MEMORY -Value ('{0} {1} {2} {3}' -f 48GB, 30GB, 96GB, 64GB)
$env:HEADROOM_TEST_DISK = Join-Path $scratch 'disk-roomy.txt'
Set-Content -Path $env:HEADROOM_TEST_DISK -Value ('T:\ {0} {1}' -f 500GB, 1000GB)
$env:HEADROOM_CONFIG = Join-Path $scratch 'headroom.toml'
$shotDir = Split-Path $Log
function Say([string]$s) { Add-Content -Path $Log -Value $s; Write-Output $s }
Set-Content -Path $Log -Value "# headroom UI test, $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss')"
$fail = 0
function Expect([bool]$ok, [string]$what) { if ($ok) { Say "  ok    $what" } else { Say "  FAIL  $what"; $script:fail++ } }
function WaitFor([scriptblock]$cond, [double]$seconds) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.Elapsed.TotalSeconds -lt $seconds) { if (& $cond) { return $true }; Start-Sleep -Milliseconds 40 }
    return [bool](& $cond)
}
function Status() { & $exe status --json 2>$null | ConvertFrom-Json }
function Events() { @(Get-Content (Join-Path $env:HEADROOM_STATE 'log.jsonl') -ErrorAction SilentlyContinue | ForEach-Object { try { $_ | ConvertFrom-Json } catch { } }) }
function KnobEvents() { @(Events | Where-Object { $_.event -eq 'level' -and $_.how -eq 'the hotkey' }) }

Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition '
using System;
using System.Runtime.InteropServices;
public static class HrWin {
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern IntPtr FindWindowEx(IntPtr parent, IntPtr after, string cls, string title);
    [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr w, out uint pid);
    [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr w);
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr w, out RECT r);
    [DllImport("user32.dll")] public static extern bool GetLastInputInfo(ref LASTINPUTINFO i);
    [DllImport("user32.dll")] public static extern IntPtr SetThreadDpiAwarenessContext(IntPtr ctx);
    [DllImport("user32.dll")] public static extern bool PostMessageW(IntPtr w, uint msg, IntPtr wp, IntPtr lp);
    [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr w, out RECT r);
    public static int[] ClientSize(IntPtr w) { RECT r; GetClientRect(w, out r); return new int[] { r.R - r.L, r.B - r.T }; }
    public static void Post(IntPtr w, uint msg, long wp, long lp) { PostMessageW(w, msg, (IntPtr)wp, (IntPtr)lp); }
    [DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, UIntPtr extra);
    [DllImport("kernel32.dll")] public static extern uint GetTickCount();
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
    [StructLayout(LayoutKind.Sequential)] public struct LASTINPUTINFO { public uint cbSize; public uint dwTime; }
    public static IntPtr Find(string cls, uint pid) {
        IntPtr w = IntPtr.Zero;
        while ((w = FindWindowEx(IntPtr.Zero, w, cls, null)) != IntPtr.Zero) { uint p; GetWindowThreadProcessId(w, out p); if (p == pid) return w; }
        return IntPtr.Zero;
    }
    public static double IdleSeconds() { LASTINPUTINFO i = new LASTINPUTINFO(); i.cbSize = 8; GetLastInputInfo(ref i); return (GetTickCount() - i.dwTime) / 1000.0; }
    // What Windows posts for a registered hotkey: WM_HOTKEY with the hotkey id (1 up, 2 down, 3 toggle).
    public static void PostHotkeys(IntPtr w, int[] ids) { foreach (int id in ids) PostMessageW(w, 0x0312, (IntPtr)id, IntPtr.Zero); }
    // Ctrl+Alt+Shift held, each key pressed and released, then the modifiers let go.
    public static void Burst(byte[] keys, int gapMs) {
        keybd_event(0x11, 0, 0, UIntPtr.Zero); keybd_event(0x12, 0, 0, UIntPtr.Zero); keybd_event(0x10, 0, 0, UIntPtr.Zero);
        foreach (byte k in keys) { keybd_event(k, 0, 0, UIntPtr.Zero); keybd_event(k, 0, 2, UIntPtr.Zero); if (gapMs > 0) System.Threading.Thread.Sleep(gapMs); }
        keybd_event(0x10, 0, 2, UIntPtr.Zero); keybd_event(0x12, 0, 2, UIntPtr.Zero); keybd_event(0x11, 0, 2, UIntPtr.Zero);
    }
}'
$locked = [bool](Get-Process LogonUI -ErrorAction SilentlyContinue)
function Shot([IntPtr]$wnd, [string]$name) {
    if ($locked) { return $null }
    try {
        # PowerShell is not DPI-aware: on a scaled display its window coordinates are scaled down
        # while its screen capture is not, and the picture is of some other rectangle (it was, on
        # 2026-12-02). Per-monitor awareness for this thread makes both speak in real pixels.
        [HrWin]::SetThreadDpiAwarenessContext([IntPtr](-4)) | Out-Null
        $r = New-Object HrWin+RECT
        [HrWin]::GetWindowRect($wnd, [ref]$r) | Out-Null
        $w = $r.R - $r.L; $hgt = $r.B - $r.T
        $bmp = New-Object System.Drawing.Bitmap $w, $hgt
        $g = [System.Drawing.Graphics]::FromImage($bmp)
        $g.CopyFromScreen($r.L, $r.T, 0, 0, (New-Object System.Drawing.Size $w, $hgt))
        $g.Dispose()
        $path = Join-Path $shotDir $name
        $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png)
        $bmp.Dispose()
        return $path
    } catch { return $null }
}

# The knob, driven by $send (which takes a list of 'u', 'd' and 't'): one turn timed against the
# daemon's log, twenty turns that hit both end stops, and the toggle.
function Knob([scriptblock]$send, [string]$via) {
    & $exe level 2 | Out-Null
    Start-Sleep -Milliseconds 200
    $before = (KnobEvents).Count
    $t0 = [DateTimeOffset]::Now
    & $send @('u')
    $up = WaitFor { (Status).level -eq 3 } 1
    $ev = KnobEvents | Select-Object -Last 1
    # ConvertFrom-Json may already have made the log's time a DateTime; parsing its text again would drop the milliseconds.
    $when = if (-not $ev) { $null } elseif ($ev.t -is [datetime]) { [DateTimeOffset]$ev.t } else { [DateTimeOffset]::Parse("$($ev.t)") }
    $ms = if ($when) { ($when - $t0).TotalMilliseconds } else { -1 }
    Say ("  {0}: one turn up: level 2 -> {1}; in the daemon's log {2:N0} ms after it was sent" -f $via, (Status).level, $ms)
    Expect ($up -and (KnobEvents).Count -eq $before + 1 -and $ms -ge -5 -and $ms -le 100) "${via}: a knob turn takes effect within 100 ms (spec 15)"
    Expect ([HrWin]::IsWindowVisible($fly)) "${via}: and the flyout shows where the knob now stands"
    # Twenty turns inside a second; from level 3: 5 up (4, stopped), 7 down (0, stopped), 5 up
    # (4, stopped), 3 down (1). Adding the steps up without the stops would give 3, so the answer
    # also shows they were taken in order.
    $seq = @('u') * 5 + @('d') * 7 + @('u') * 5 + @('d') * 3
    $sw = [Diagnostics.Stopwatch]::StartNew()
    & $send $seq
    $took = $sw.Elapsed.TotalMilliseconds
    $final = WaitFor { (Status).level -eq 1 } 1
    Start-Sleep -Milliseconds 250
    $final = $final -and (Status).level -eq 1
    $changes = (KnobEvents).Count - $before - 1
    Say ("  {0}: twenty turns sent in {1:N0} ms: level {2} (expected 1); the daemon moved the fence {3} time(s) for them" -f $via, $took, (Status).level, $changes)
    Expect ($final -and $took -lt 1000 -and $changes -ge 1 -and $changes -le 20) "${via}: twenty turns in a second leave the correct final state (spec 15)"
    & $send @('t')
    $off = WaitFor { -not (Status).enabled } 1
    & $send @('t', 't')
    Start-Sleep -Milliseconds 300
    $stillOff = -not (Status).enabled
    & $send @('t')
    $on = WaitFor { (Status).enabled } 1
    Expect ($off -and $stillOff -and $on) "${via}: the toggle turns the governor off and on; two toggles together cancel"
}

$daemon = $null
$demo = $null
try {
    Say "== the panel with the EMERGENCY BLOW button, in a demo where it ends nothing"
    # `headroom ui --demo` runs the tray icon and the panel by themselves: every action is only
    # printed. The clicks and the hotkey are posted to its windows as Windows would post them; no
    # input is synthesized and the panel does not take the focus (--quiet).
    $demoOut = Join-Path $scratch 'demo.txt'
    $demo = Start-Process -FilePath $exe -ArgumentList 'ui --demo 60 --quiet --blows 2' -PassThru -NoNewWindow -RedirectStandardOutput $demoOut
    $null = $demo.Handle
    WaitFor { [HrWin]::Find('HeadroomPanel', [uint32]$demo.Id) -ne [IntPtr]::Zero } 5 | Out-Null
    $demoMain = [HrWin]::Find('HeadroomUi', [uint32]$demo.Id)
    $panel = [HrWin]::Find('HeadroomPanel', [uint32]$demo.Id)
    function Hooks() { @(Get-Content $demoOut -ErrorAction SilentlyContinue | Where-Object { $_ -like 'hook:*' }) }
    # A click in the panel, given as a share of its width; the buttons' row is at 0.595 of its height.
    function Click([double]$across) {
        $size = [HrWin]::ClientSize($panel)
        [HrWin]::Post($panel, 0x0202, 0, (([int]($size[1] * 0.595)) -shl 16) -bor [int]($size[0] * $across))
        Start-Sleep -Milliseconds 200
    }
    Expect ($panel -ne [IntPtr]::Zero -and -not [HrWin]::IsWindowVisible($panel)) 'the panel exists and is not showing'
    [HrWin]::Post($demoMain, 0x8001, 0, 0x0400)   # what the tray icon sends for a left click
    $opened = WaitFor { [HrWin]::IsWindowVisible($panel) } 2
    Start-Sleep -Milliseconds 250
    $shotA = if ($opened) { Shot $panel 'ui-panel.png' }
    Expect $opened "a left click on the tray icon opens the panel$(if ($shotA) { ' (captured: ui-panel.png)' })"
    Click 0.5
    $asked = [HrWin]::IsWindowVisible($panel) -and (Hooks).Count -eq 0
    $shotB = if ($asked) { Shot $panel 'ui-panel-confirm.png' }
    Expect $asked "a click on EMERGENCY BLOW asks once, and ends nothing yet$(if ($shotB) { ' (captured: ui-panel-confirm.png)' })"
    Click 0.75
    $cancelled = WaitFor { -not [HrWin]::IsWindowVisible($panel) } 2
    Expect ($cancelled -and (Hooks).Count -eq 0) 'Cancel hides the panel, and ends nothing (D61)'
    [HrWin]::Post($demoMain, 0x8001, 0, 0x0400)   # opened again from the tray icon
    WaitFor { [HrWin]::IsWindowVisible($panel) } 2 | Out-Null
    Start-Sleep -Milliseconds 250
    Click 0.5
    Click 0.25
    $fired = WaitFor { (Hooks).Count -eq 1 } 2
    Say "  the demo printed: $((Hooks) -join ' | ')"
    # @( ): a function that returns one line returns a string, and [0] of a string is its first letter.
    Expect ($fired -and @(Hooks)[0] -like '*confirmed*' -and -not [HrWin]::IsWindowVisible($panel)) 'a click on BLOW NOW fires it, once, and the panel closes'
    # The blow hotkey only opens the panel at its question; nothing fires from the keyboard
    # (the review of the wiring's fixes, C). The question closes by itself after 15 s (D1).
    [HrWin]::PostHotkeys($demoMain, [int[]]@(4))
    Start-Sleep -Milliseconds 300
    $asked2 = [HrWin]::IsWindowVisible($panel) -and (Hooks).Count -eq 1
    [HrWin]::PostHotkeys($demoMain, [int[]]@(4))
    Start-Sleep -Milliseconds 300
    Expect ($asked2 -and [HrWin]::IsWindowVisible($panel) -and (Hooks).Count -eq 1) 'the blow hotkey only opens the panel at its question: one press, or two, fire nothing'
    $lapsed = WaitFor { -not [HrWin]::IsWindowVisible($panel) } 17
    Expect ($lapsed -and (Hooks).Count -eq 1) 'the question closes by itself after 15 s, and nothing fired'
    [HrWin]::PostHotkeys($demoMain, [int[]]@(4))
    WaitFor { [HrWin]::IsWindowVisible($panel) } 2 | Out-Null
    Start-Sleep -Milliseconds 300
    Click 0.25
    $twice = WaitFor { (Hooks).Count -eq 2 } 2
    Expect ($twice -and @(Hooks)[1] -like '*confirmed*') 'opened by the hotkey, the question is answered only by a click on BLOW NOW'
    Expect ($demo.WaitForExit(5000) -and $demo.ExitCode -eq 0) 'the demo ends by itself and cleanly'

    Say "== without a daemon: the preview and the hotkey check"
    $png = Join-Path $shotDir 'ui-preview.png'
    & $exe ui --preview $png | Out-Null
    Expect ((Test-Path $png) -and (Get-Item $png).Length -gt 100000) "headroom ui --preview draws the icons and flyouts to $(Split-Path $png -Leaf)"
    Set-Content -Path $env:HEADROOM_CONFIG -Encoding utf8 -Value @('[general]', 'level = 2', '[hotkeys]', 'up = "Ctrl+Alt+Shift+F22"', 'down = "Ctrl+Alt+Shift+F23"', 'toggle = "Ctrl+Alt+Shift+F24"', '[ui]', 'flyout_ms = 3000')
    $free = (& $exe ui --check-hotkeys) -join ' | '
    Expect ($LASTEXITCODE -eq 0 -and @($free -split 'can be registered').Count -eq 4) 'the three test hotkeys are free before the daemon starts'

    Say "== a test daemon with --ui"
    $daemon = Start-Process -FilePath $exe -ArgumentList 'daemon --seconds 180 --no-raise --no-away --ui' -PassThru -NoNewWindow -RedirectStandardError (Join-Path $scratch 'daemon.txt')
    $null = $daemon.Handle
    WaitFor { (Status).ok } 5 | Out-Null
    $st = Status
    Say "  status: ui $($st.ui), tray $($st.tray); hotkeys: $($st.hotkeys)"
    Expect ($st.ui -and $st.tray) 'the UI runs and the taskbar took the tray icon'
    Expect (@("$($st.hotkeys)" -split ': ok').Count -eq 4) 'all three hotkeys are registered'
    $held = (& $exe ui --check-hotkeys) -join ' | '
    Expect ($LASTEXITCODE -eq 2 -and @($held -split 'in use').Count -eq 4) 'while it runs nobody else can register them: they are held system-wide'
    $main = [HrWin]::Find('HeadroomUi', [uint32]$daemon.Id)
    $fly = [HrWin]::Find('HeadroomFlyout', [uint32]$daemon.Id)
    Expect ($main -ne [IntPtr]::Zero -and $fly -ne [IntPtr]::Zero -and -not [HrWin]::IsWindowVisible($main) -and -not [HrWin]::IsWindowVisible($fly)) 'its two windows exist and neither is showing'

    Say "== the flyout$(if ($locked) { ' (the session is locked: no screen capture)' })"
    & $exe level 3 | Out-Null
    $shown = WaitFor { [HrWin]::IsWindowVisible($fly) } 1
    Start-Sleep -Milliseconds 250
    $shot1 = if ($shown) { Shot $fly 'ui-flyout-level3.png' }
    Expect $shown "a turn of the knob shows the flyout$(if ($shot1) { ' (captured: ' + (Split-Path $shot1 -Leaf) + ')' })"
    & $exe toggle | Out-Null
    Start-Sleep -Milliseconds 300
    $shownOff = [HrWin]::IsWindowVisible($fly)
    $shot2 = if ($shownOff) { Shot $fly 'ui-flyout-off.png' }
    Expect ($shownOff -and -not (Status).enabled) "turning the governor off shows it too$(if ($shot2) { ' (captured: ' + (Split-Path $shot2 -Leaf) + ')' })"
    & $exe toggle | Out-Null
    $hidden = WaitFor { -not [HrWin]::IsWindowVisible($fly) } 5
    Expect $hidden 'and it goes away by itself (flyout_ms = 3000)'

    Say "== the knob: the daemon's side, with WM_HOTKEY posted to its window"
    Knob { param($steps) [HrWin]::PostHotkeys($main, [int[]]@($steps | ForEach-Object { switch ($_) { 'u' { 1 } 'd' { 2 } 't' { 3 } } })) } 'posted'

    Say "== the knob: real key presses"
    $idle = [HrWin]::IdleSeconds()
    if ($NoKeys -or $locked -or $idle -lt $MinIdleS) {
        Say ("  SKIPPED: {0}" -f $(if ($NoKeys) { '-NoKeys was given' } elseif ($locked) { 'the session is locked, and a locked session takes no synthetic input' } else { 'the keyboard or mouse was used {0:N0} s ago; the test wants {1} s of quiet' -f $idle, $MinIdleS }))
    } else {
        Say ("  the session is unlocked and the keyboard and mouse have been quiet for {0:N0} s" -f $idle)
        Knob { param($steps) [HrWin]::Burst([byte[]]@($steps | ForEach-Object { switch ($_) { 'u' { 0x85 } 'd' { 0x86 } 't' { 0x87 } } }), 15) } 'keys'
    }

    Say "== a changed config re-registers the hotkeys"
    Set-Content -Path $env:HEADROOM_CONFIG -Encoding utf8 -Value @('[general]', 'level = 2', '[hotkeys]', 'up = "Ctrl+Alt+Shift+F22"', 'down = "Ctrl+Alt+Shift+F23"', 'toggle = "none"', '[ui]', 'flyout_ms = 3000')
    $rebound = WaitFor { "$((Status).hotkeys)" -like '*toggle none: none*' } 4
    Say "  hotkeys now: $((Status).hotkeys)"
    Expect $rebound 'with toggle = "none" in the config the toggle hotkey is let go'

    Say "== stopping: nothing stays registered or shown"
    & $exe daemon --stop | Out-Null
    $daemon.WaitForExit(6000) | Out-Null
    $gone = [HrWin]::Find('HeadroomUi', [uint32]$daemon.Id) -eq [IntPtr]::Zero -and [HrWin]::Find('HeadroomFlyout', [uint32]$daemon.Id) -eq [IntPtr]::Zero
    Set-Content -Path $env:HEADROOM_CONFIG -Encoding utf8 -Value @('[hotkeys]', 'up = "Ctrl+Alt+Shift+F22"', 'down = "Ctrl+Alt+Shift+F23"', 'toggle = "Ctrl+Alt+Shift+F24"')
    & $exe ui --check-hotkeys | Out-Null
    Expect ($daemon.HasExited -and $daemon.ExitCode -eq 0 -and $gone -and $LASTEXITCODE -eq 0) 'the daemon exits cleanly, its windows are gone and all three hotkeys are free again'
    Expect (@(Events | Where-Object event -eq 'hotkeys').Count -ge 2) 'the log has what was registered, each time'
} catch {
    Say "  FAIL  the test itself broke: $($_.Exception.Message) (line $($_.InvocationInfo.ScriptLineNumber))"
    $fail++
} finally {
    if ($daemon -and -not $daemon.HasExited) { Stop-Process -Id $daemon.Id -Force -ErrorAction SilentlyContinue }
    if ($demo -and -not $demo.HasExited) { Stop-Process -Id $demo.Id -Force -ErrorAction SilentlyContinue }
}
Get-Content (Join-Path $scratch 'daemon.txt') -ErrorAction SilentlyContinue | ForEach-Object { Say "  daemon: $_" }
Start-Sleep -Milliseconds 500
Remove-Item -Recurse -Force $scratch -ErrorAction SilentlyContinue
Say "== $fail failure(s)"
exit $fail
