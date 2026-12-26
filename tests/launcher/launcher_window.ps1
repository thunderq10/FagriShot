# Tell whether the window of this isolated launcher is on the screen: shown, hidden or gone. With -Close, press its X first.
param([Parameter(Mandatory)][int]$LauncherPid, [switch]$Close)
$ErrorActionPreference = 'Stop'
Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
using System.Text;
public static class LauncherWindow {
    delegate bool Each(IntPtr window, IntPtr unused);
    [DllImport("user32.dll")] static extern bool EnumWindows(Each each, IntPtr unused);
    [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr window, out int process);
    [DllImport("user32.dll", CharSet=CharSet.Unicode)] static extern int GetWindowTextW(IntPtr window, StringBuilder text, int size);
    [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr window);
    [DllImport("user32.dll")] public static extern bool PostMessageW(IntPtr window, uint message, IntPtr wparam, IntPtr lparam);
    // The launcher has more windows, which nobody sees. Only this one has the title.
    public static IntPtr Find(int launcher) {
        IntPtr found = IntPtr.Zero;
        EnumWindows((window, unused) => {
            int process;
            GetWindowThreadProcessId(window, out process);
            var title = new StringBuilder(50);
            if (process == launcher && GetWindowTextW(window, title, 50) > 0 && title.ToString() == "FagriShot") found = window;
            return found == IntPtr.Zero;
        }, IntPtr.Zero);
        return found;
    }
}
"@
$window = [LauncherWindow]::Find($LauncherPid)
if ($Close) {
    if (![LauncherWindow]::PostMessageW($window, 16, [IntPtr]::Zero, [IntPtr]::Zero)) { throw 'The launcher has no window to close.' }
    Start-Sleep -Milliseconds 400
    $window = [LauncherWindow]::Find($LauncherPid)
}
if ($window -eq [IntPtr]::Zero) { 'gone' } elseif ([LauncherWindow]::IsWindowVisible($window)) { 'shown' } else { 'hidden' }
