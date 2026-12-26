# Drive only the folder dialog opened by this isolated launcher verification process.
param([Parameter(Mandatory)][int]$LauncherPid, [Parameter(Mandatory)][string]$Title,
      [Parameter(Mandatory)][string]$Folder)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName UIAutomationClient
Add-Type -AssemblyName UIAutomationTypes
$ae = [System.Windows.Automation.AutomationElement]
$scope = [System.Windows.Automation.TreeScope]
$condition = [System.Windows.Automation.PropertyCondition]
$root = $ae::RootElement
$ofLauncher = $condition::new($ae::ProcessIdProperty, $LauncherPid)
$titled = $condition::new($ae::NameProperty, $Title)
# The picker belongs to the launcher's window. UI Automation lists it below that window or beside it.
function Find-Picker {
    foreach ($window in $root.FindAll($scope::Children, $ofLauncher)) {
        if ($window.Current.Name -eq $Title) { $window } else { $window.FindAll($scope::Children, $titled) }
    }
}
$until = [DateTime]::UtcNow.AddSeconds(25)
do {
    $dialog = Find-Picker | Select-Object -First 1
    if (!$dialog) { Start-Sleep -Milliseconds 100 }
} until ($dialog -or [DateTime]::UtcNow -gt $until)
if (!$dialog) { throw "The launcher's native picker '$Title' did not open." }
# The common dialog exposes its Folder edit as a native control. On some Windows
# versions UI Automation describes it as a Pane and offers no ValuePattern.
Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public static class PlayerFolderDialog {
    [DllImport("user32.dll")] public static extern IntPtr GetDlgItem(IntPtr parent, int id);
    [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern IntPtr SendMessageW(IntPtr window, uint message, IntPtr wparam, string text);
    [DllImport("user32.dll")] public static extern bool PostMessageW(IntPtr window, uint message, IntPtr wparam, IntPtr lparam);
    [DllImport("user32.dll")] public static extern IntPtr GetWindow(IntPtr window, uint relation);
    [DllImport("user32.dll")] public static extern bool IsWindowEnabled(IntPtr window);
    [DllImport("user32.dll")] public static extern bool IsWindow(IntPtr window);
}
"@
$window = [IntPtr]$dialog.Current.NativeWindowHandle
$until = [DateTime]::UtcNow.AddSeconds(10)
do {
    $entry = [PlayerFolderDialog]::GetDlgItem($window, 1152)
    $accept = [PlayerFolderDialog]::GetDlgItem($window, 1)
    if (!$entry -or !$accept) { Start-Sleep -Milliseconds 100 }
} until (($entry -ne [IntPtr]::Zero -and $accept -ne [IntPtr]::Zero) -or [DateTime]::UtcNow -gt $until)
if ($entry -eq [IntPtr]::Zero -or $accept -eq [IntPtr]::Zero) { throw "The picker '$Title' has no folder field or Select Folder button." }
$owner = [PlayerFolderDialog]::GetWindow($window, 4)
if ($owner -eq [IntPtr]::Zero -or [PlayerFolderDialog]::IsWindowEnabled($owner)) { throw 'The launcher can still be used while its picker is open.' }
if (@(Find-Picker).Count -ne 1) { throw 'More than one picker is open.' }
if (![PlayerFolderDialog]::SendMessageW($entry, 12, [IntPtr]::Zero, $Folder).ToInt64()) { throw 'The folder field rejected the selected path.' }
if (![PlayerFolderDialog]::PostMessageW($accept, 245, [IntPtr]::Zero, [IntPtr]::Zero)) { throw 'Could not choose Select Folder.' }
$until = [DateTime]::UtcNow.AddSeconds(10)
while ([PlayerFolderDialog]::IsWindow($window) -and [DateTime]::UtcNow -lt $until) { Start-Sleep -Milliseconds 50 }
Start-Sleep -Milliseconds 300
if (@(Find-Picker).Count) { throw 'A second picker was waiting behind the first one.' }
