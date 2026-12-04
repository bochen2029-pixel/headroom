# tests/desk.ps1 — the checks that need the desktop itself: a session that is unlocked, with nobody
# at the keyboard. It can wait for that moment (-WaitMinutes) and then runs by itself, about a
# minute:
#   A. away and back (spec 7, 15): with no input the bucket gets every core; a touch of the mouse
#      brings the fence back; quiet again, it goes away again.
#   B. the focus exemption (spec 6.6, 15): a window of a bucketed tree, brought to the front, has
#      its limits lifted; moved to the back, they return after the grace period.
#   C. T5's second half: does a registered Ctrl+Alt+VolumeUp turn the knob, and does it swallow
#      the volume step?
#   D. tests/ui.ps1 with real key presses for the knob.
#
# What it does to the desktop, only once the keyboard and mouse have been quiet for -MinIdleS
# seconds and the session is unlocked: a second tray icon and a flyout; a small window titled
# "headroom focus test" at the top left for under 20 s, which takes the focus twice for a second
# or two and gives it back to the window that had it; a mouse move of zero distance; one press of
# Ctrl+Alt+VolumeUp (if that changes the volume, one VolumeDown puts it back); the key presses of
# ui.ps1 (Ctrl+Alt+Shift+F22 to F24). It acts on nothing but a test daemon and two trees it
# starts. QUIET in load.
#   pwsh -NoProfile -File tests/desk.ps1 [-WaitMinutes 0] [-MinIdleS 30] [-Parts ABCD] [-Log <file>]
param([int]$WaitMinutes = 0, [int]$MinIdleS = 30, [string]$Parts = 'ABCD', [string]$Log = "$PSScriptRoot\..\docs\runs\desk.txt")

$ErrorActionPreference = 'Continue'
$exe = (Resolve-Path "$PSScriptRoot\..\headroom.exe").Path
Add-Type -TypeDefinition '
using System;
using System.Runtime.InteropServices;
[ComImport, Guid("BCDE0395-E52F-467C-8E3D-C4579291692E")] class HrMMDeviceEnumerator {}
[ComImport, Guid("A95664D2-9614-4F35-A746-DE8DB63617E6"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface IHrDeviceEnumerator { int EnumAudioEndpoints(); [PreserveSig] int GetDefaultAudioEndpoint(int flow, int role, out IHrDevice dev); }
[ComImport, Guid("D666063F-1587-4E43-81F1-B948E807363F"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface IHrDevice { [PreserveSig] int Activate(ref Guid iid, int ctx, IntPtr p, [MarshalAs(UnmanagedType.IUnknown)] out object o); }
[ComImport, Guid("5CDF2C82-841E-4546-9722-0CF74078229A"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface IHrEndpointVolume { int f0(); int f1(); int f2(); int f3(); int f4(); int f5(); [PreserveSig] int GetMasterVolumeLevelScalar(out float level); }
public static class HrDesk {
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern IntPtr FindWindowW(string cls, string title);
    // From C#, so the class really is null: PowerShell would pass "" for $null and find nothing.
    public static IntPtr ByTitle(string title) { return FindWindowW(null, title); }
    [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
    [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr w);
    [DllImport("user32.dll")] public static extern IntPtr GetShellWindow();
    [DllImport("user32.dll")] public static extern bool GetLastInputInfo(ref LASTINPUTINFO i);
    [DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, UIntPtr extra);
    [DllImport("user32.dll")] public static extern void mouse_event(uint flags, uint dx, uint dy, uint data, UIntPtr extra);
    [DllImport("kernel32.dll")] public static extern uint GetTickCount();
    [StructLayout(LayoutKind.Sequential)] public struct LASTINPUTINFO { public uint cbSize; public uint dwTime; }
    public static double IdleSeconds() { LASTINPUTINFO i = new LASTINPUTINFO(); i.cbSize = 8; GetLastInputInfo(ref i); return (GetTickCount() - i.dwTime) / 1000.0; }
    public static void MouseNudge() { mouse_event(1, 1, 0, 0, UIntPtr.Zero); mouse_event(1, unchecked((uint)-1), 0, 0, UIntPtr.Zero); }   // one pixel right and back
    // With Alt held Windows lets any process change the foreground window, as Alt+Tab does.
    public static bool Front(IntPtr w) {
        keybd_event(0x12, 0, 0, UIntPtr.Zero);
        bool ok = SetForegroundWindow(w);
        keybd_event(0x12, 0, 2, UIntPtr.Zero);
        return ok;
    }
    public static void Chord(byte[] mods, byte key) {
        foreach (byte m in mods) keybd_event(m, 0, 0, UIntPtr.Zero);
        keybd_event(key, 0, 0, UIntPtr.Zero); keybd_event(key, 0, 2, UIntPtr.Zero);
        for (int i = mods.Length - 1; i >= 0; --i) keybd_event(mods[i], 0, 2, UIntPtr.Zero);
    }
    public static float Volume() {
        IHrDeviceEnumerator en = (IHrDeviceEnumerator)(new HrMMDeviceEnumerator());
        IHrDevice dev; en.GetDefaultAudioEndpoint(0, 1, out dev);
        Guid iid = typeof(IHrEndpointVolume).GUID; object o; dev.Activate(ref iid, 23, IntPtr.Zero, out o);
        float v; ((IHrEndpointVolume)o).GetMasterVolumeLevelScalar(out v); return v;
    }
}'
function IsLocked() { [bool](Get-Process LogonUI -ErrorAction SilentlyContinue) }
function Ready() { -not (IsLocked) -and [HrDesk]::IdleSeconds() -ge $MinIdleS }

$deadline = (Get-Date).AddMinutes($WaitMinutes)
while (-not (Ready) -and (Get-Date) -lt $deadline) { Start-Sleep -Seconds 5 }
if (-not (Ready)) {
    "desk: not run: the session is $(if (IsLocked) { 'locked' } else { 'in use (input ' + [int][HrDesk]::IdleSeconds() + ' s ago)' }); it needs an unlocked desktop left alone for $MinIdleS s"
    exit 3
}

$scratch = Join-Path ([IO.Path]::GetTempPath()).TrimEnd('\') ("headroom-desk-" + $PID)
New-Item -ItemType Directory -Force $scratch | Out-Null
$env:HEADROOM_STATE = Join-Path $scratch 'state'
$env:HEADROOM_PIPE = '\\.\pipe\headroom-desk-' + $PID
# Roomy, scripted readings of memory and free space (F41): this test is not about the ladder, and on
# a machine short of memory the test daemon's own ladder would hold the test's commands at its gate.
New-Item -ItemType Directory -Force $scratch | Out-Null
$env:HEADROOM_TEST_MEMORY = Join-Path $scratch 'memory-roomy.txt'
Set-Content -Path $env:HEADROOM_TEST_MEMORY -Value ('{0} {1} {2} {3}' -f 48GB, 30GB, 96GB, 64GB)
$env:HEADROOM_TEST_DISK = Join-Path $scratch 'disk-roomy.txt'
Set-Content -Path $env:HEADROOM_TEST_DISK -Value ('T:\ {0} {1}' -f 500GB, 1000GB)
$env:HEADROOM_CONFIG = Join-Path $scratch 'headroom.toml'
function Say([string]$s) { Add-Content -Path $Log -Value $s; Write-Output $s }
Set-Content -Path $Log -Value ("# headroom desk test, {0}; the session unlocked, the keyboard and mouse quiet for {1:N0} s" -f (Get-Date -Format 'yyyy-MM-dd HH:mm:ss'), [HrDesk]::IdleSeconds())
$fail = 0
function Expect([bool]$ok, [string]$what) { if ($ok) { Say "  ok    $what" } else { Say "  FAIL  $what"; $script:fail++ } }
function Hex($v) { '0x{0:X}' -f [int64]$v }
function WaitFor([scriptblock]$cond, [double]$seconds) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.Elapsed.TotalSeconds -lt $seconds) { if (& $cond) { return $true }; Start-Sleep -Milliseconds 50 }
    return [bool](& $cond)
}
function Status() { & $exe status --json 2>$null | ConvertFrom-Json }
function Events() { @(Get-Content (Join-Path $env:HEADROOM_STATE 'log.jsonl') -ErrorAction SilentlyContinue | ForEach-Object { try { $_ | ConvertFrom-Json } catch { } }) }
function Mask([int]$procId) { $p = Get-Process -Id $procId -ErrorAction SilentlyContinue; if ($p) { Hex $p.ProcessorAffinity } else { '' } }
function Prio([int]$procId) { $p = Get-Process -Id $procId -ErrorAction SilentlyContinue; if ($p) { "$($p.PriorityClass)" } else { '' } }
function Config([int]$awayS) {
    Set-Content -Path $env:HEADROOM_CONFIG -Encoding utf8 -Value @('[general]', 'level = 2', '[away]', "idle_seconds = $awayS", '[hotkeys]', 'up = "Ctrl+Alt+VolumeUp"', 'down = "Ctrl+Alt+VolumeDown"', 'toggle = "none"', '[ui]', 'flyout_ms = 1500')
}
$started = [System.Collections.Generic.List[object]]::new()
$runNo = 0
function Wrapped([string]$command) {
    $script:runNo++
    $w = Start-Process -FilePath $exe -ArgumentList "run -- $command" -PassThru -NoNewWindow -RedirectStandardOutput (Join-Path $scratch "out$runNo.txt") -RedirectStandardError (Join-Path $scratch "err$runNo.txt")
    $script:started.Add($w)
    WaitFor { $script:rootFound = Get-CimInstance Win32_Process -Filter "ParentProcessId=$($w.Id)" | Select-Object -First 1; $null -ne $script:rootFound } 5 | Out-Null
    [int]$script:rootFound.ProcessId
}

$daemon = $null
try {
    Say "== A. away and back"
    Config $(if ($Parts -like '*A*') { 5 } else { 86400 })
    $daemon = Start-Process -FilePath $exe -ArgumentList 'daemon --seconds 240 --no-raise --ui' -PassThru -NoNewWindow -RedirectStandardError (Join-Path $scratch 'daemon.txt')
    $null = $daemon.Handle
    $started.Add($daemon)
    WaitFor { (Status).ok } 5 | Out-Null
    $away = $Parts -like '*A*' -and (WaitFor { (Status).away } 3)
    if ($Parts -notlike '*A*') {
        Say '  not asked for'
    } elseif (-not $away) {
        Say "  SKIPPED: the daemon did not go away within 3 s of starting (audio playing, or a fullscreen app): status away=$((Status).away)"
    } else {
        $tree = Wrapped 'cmd.exe /c ping -n 200 127.0.0.1'
        Start-Sleep -Milliseconds 600
        Say "  away (no input, no audio): the tree's root is $(Prio $tree) on $(Mask $tree); fence $((Status).fence)"
        Expect ((Mask $tree) -eq '0xFFFF' -and (Prio $tree) -eq 'BelowNormal' -and -not (Status).locked) 'away, a bucketed tree has every core and keeps its lowered priority (spec 7)'
        $t0 = Get-Date
        [HrDesk]::MouseNudge()
        $back = WaitFor { (Mask $tree) -eq '0xFFF0' } 3
        $ms = ((Get-Date) - $t0).TotalMilliseconds
        Say ("  a touch of the mouse: the fence is back on the tree ({0}) {1:N0} ms later" -f (Mask $tree), $ms)
        Expect ($back -and -not (Status).away -and $ms -le 1500) 'the user is back: the fence returns within a tick or two'
        $again = WaitFor { (Mask $tree) -eq '0xFFFF' } 9
        Expect ($again -and (Status).away) 'quiet for the away time (5 s here), the bucket has every core again'
        $ev = Events
        Say "  the log: away x$(@($ev | Where-Object event -eq 'away').Count), back x$(@($ev | Where-Object event -eq 'back').Count)"
        Expect (@($ev | Where-Object event -eq 'away').Count -ge 2 -and @($ev | Where-Object event -eq 'back').Count -ge 1) 'both transitions are in the log with their reasons'
    }

    Say "== B. the focus exemption"
    if ($Parts -like '*B*') {
    Config 86400
    WaitFor { -not (Status).away } 4 | Out-Null
    $formScript = Join-Path $scratch 'form.ps1'
    Set-Content -Path $formScript -Encoding utf8 -Value @(
        'Add-Type -AssemblyName System.Windows.Forms',
        '$form = New-Object System.Windows.Forms.Form',
        '$form.Text = "headroom focus test"; $form.Width = 340; $form.Height = 110; $form.StartPosition = "Manual"; $form.Left = 40; $form.Top = 40',
        '$timer = New-Object System.Windows.Forms.Timer; $timer.Interval = 20000; $timer.Add_Tick({ $form.Close() }); $timer.Start()',
        '[System.Windows.Forms.Application]::Run($form)')
    $prevFg = [HrDesk]::GetForegroundWindow()
    $formRoot = Wrapped "pwsh.exe -NoProfile -WindowStyle Hidden -File `"$formScript`""
    $formWnd = [IntPtr]::Zero
    WaitFor { $script:formFound = [HrDesk]::ByTitle('headroom focus test'); $script:formFound -ne [IntPtr]::Zero } 15 | Out-Null
    $formWnd = $script:formFound
    if ($formWnd -eq [IntPtr]::Zero) {
        Expect $false 'the test window of a bucketed tree appeared'
    } else {
        # First make sure it is NOT in front, so the limits are on; then bring it to the front.
        $elsewhere = if ($prevFg -ne [IntPtr]::Zero -and $prevFg -ne $formWnd) { $prevFg } else { [HrDesk]::GetShellWindow() }
        [HrDesk]::Front($elsewhere) | Out-Null
        $limited = WaitFor { (Prio $formRoot) -eq 'BelowNormal' -and (Mask $formRoot) -eq '0xFFF0' } 8
        Expect $limited "a bucketed tree with a window in the background is limited: $(Prio $formRoot), $(Mask $formRoot)"
        $t0 = Get-Date
        $fronted = [HrDesk]::Front($formWnd)
        $lifted = WaitFor { (Prio $formRoot) -eq 'Normal' -and (Mask $formRoot) -eq '0xFFFF' } 3
        $ms = ((Get-Date) - $t0).TotalMilliseconds
        Say ("  brought to the front (SetForegroundWindow {0}): {1}, {2}, {3:N0} ms later" -f $fronted, (Prio $formRoot), (Mask $formRoot), $ms)
        Expect ($lifted -and $ms -le 1500) 'focusing a bucketed window lifts its limits (spec 6.6)'
        $t0 = Get-Date
        [HrDesk]::Front($elsewhere) | Out-Null
        $returned = WaitFor { (Prio $formRoot) -eq 'BelowNormal' -and (Mask $formRoot) -eq '0xFFF0' } 8
        $s = ((Get-Date) - $t0).TotalSeconds
        Say ("  moved to the back: limited again {0:N1} s later (the grace period is 3 s)" -f $s)
        Expect ($returned -and $s -ge 2.5 -and $s -le 6) 'and they return after the grace period'
        $ev = Events
        Expect (@($ev | Where-Object { $_.event -eq 'exempt' -and $_.why -like '*foreground*' }).Count -ge 1 -and @($ev | Where-Object event -eq 'reapply').Count -ge 1) 'the log has the exemption and the re-application, with their reasons'
        Stop-Process -Id $formRoot -Force -ErrorAction SilentlyContinue
        if ($prevFg -ne [IntPtr]::Zero) { [HrDesk]::Front($prevFg) | Out-Null }
    }

    }
    Say "== C. Ctrl+Alt+VolumeUp as the knob (T5)"
    if ($Parts -like '*C*') {
    $st = Status
    Say "  hotkeys: $($st.hotkeys)"
    $vol0 = $null
    try { $vol0 = [HrDesk]::Volume() } catch { Say "  the volume cannot be read here: $($_.Exception.Message)" }
    $lv0 = $st.level
    [HrDesk]::Chord([byte[]]@(0x11, 0x12), 0xAF)
    $fired = WaitFor { (Status).level -eq $lv0 + 1 } 1
    Start-Sleep -Milliseconds 300
    Expect $fired "one real press of Ctrl+Alt+VolumeUp turns the knob: level $lv0 -> $((Status).level)"
    if ($null -ne $vol0) {
        $vol1 = [HrDesk]::Volume()
        if ([math]::Abs($vol1 - $vol0) -lt 0.0005) {
            Say ("  T5: the volume stayed at {0:P0}: a registered hotkey swallows the volume step" -f $vol0)
        } else {
            Say ("  T5: the volume moved from {0:P1} to {1:P1}: the hotkey does NOT swallow the volume step; putting it back" -f $vol0, $vol1)
            [HrDesk]::Chord([byte[]]@(), 0xAE)
            Start-Sleep -Milliseconds 300
            Say ("  the volume is now {0:P1}" -f [HrDesk]::Volume())
        }
    }
    [HrDesk]::Chord([byte[]]@(0x11, 0x12), 0xAE)
    Expect (WaitFor { (Status).level -eq $lv0 } 1) 'and Ctrl+Alt+VolumeDown turns it back'

    }
    & $exe daemon --stop | Out-Null
    $daemon.WaitForExit(6000) | Out-Null
    Expect ($daemon.HasExited -and $daemon.ExitCode -eq 0) 'the test daemon stops cleanly'
} catch {
    Say "  FAIL  the test itself broke: $($_.Exception.Message) (line $($_.InvocationInfo.ScriptLineNumber))"
    $fail++
} finally {
    foreach ($proc in $started) { if ($proc -and -not $proc.HasExited) { Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue } }
    Get-CimInstance Win32_Process | Where-Object { "$($_.CommandLine)" -like "*$scratch*" -or ($_.Name -eq 'PING.EXE' -and $_.CommandLine -like '*-n 200 127.0.0.1*') } |
        Where-Object { $_.ProcessId -ne $PID } | ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
}
Get-Content (Join-Path $scratch 'daemon.txt') -ErrorAction SilentlyContinue | ForEach-Object { Say "  daemon: $_" }
Start-Sleep -Milliseconds 500
Remove-Item -Recurse -Force $scratch -ErrorAction SilentlyContinue
Remove-Item Env:HEADROOM_STATE, Env:HEADROOM_PIPE, Env:HEADROOM_CONFIG -ErrorAction SilentlyContinue

if ($Parts -like '*D*') {
Say "== D. the knob through real key presses (tests/ui.ps1)"
$uiLog = Join-Path (Split-Path $Log) 'ui-keys.txt'
$out = & pwsh -NoProfile -File (Join-Path $PSScriptRoot 'ui.ps1') -Log $uiLog -MinIdleS 0 2>&1
$uiExit = $LASTEXITCODE
$out | Where-Object { "$_" -match 'keys:|SKIPPED|FAIL|failure|captured' } | ForEach-Object { Say "  $_" }
if ($uiExit -ne 0) { $fail += $uiExit }
}
Say "== $fail failure(s)"
exit $fail
