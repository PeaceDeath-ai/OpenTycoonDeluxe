# Launch OpenTycoonDeluxe on the SECOND monitor (windowed) so it stays out of the way on monitor 1.
# Usage: powershell -ExecutionPolicy Bypass -File E:\OpenTycoonDeluxe\tools\launch_monitor2.ps1
param(
  [string]$Exe = "E:\OpenTycoonDeluxe\build_ninja\openttd.exe",
  [string]$WorkDir = "E:\OpenTycoonDeluxe\build_ninja",
  [string]$Args = "-v win32-dx12 -g"
)

Add-Type -AssemblyName System.Windows.Forms
Add-Type @"
using System;
using System.Runtime.InteropServices;
public static class WinMove {
  [DllImport("user32.dll")] public static extern bool MoveWindow(IntPtr hWnd, int X, int Y, int W, int H, bool repaint);
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr hWnd, int nCmdShow);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr hWnd);
}
"@

$screens = [System.Windows.Forms.Screen]::AllScreens
# Prefer the first non-primary screen; fall back to the last screen if all are "primary" in some odd setup.
$target = $screens | Where-Object { -not $_.Primary } | Select-Object -First 1
if (-not $target) { $target = $screens | Select-Object -Last 1 }
$area = $target.WorkingArea

$env:OTT_OPEN_AI_CHALLENGE = '1'
$p = Start-Process -FilePath $Exe -ArgumentList $Args -WorkingDirectory $WorkDir -PassThru

# Wait for the main window to appear.
for ($i = 0; $i -lt 60; $i++) {
  Start-Sleep -Milliseconds 500
  try { $p.Refresh() } catch {}
  $h = $p.MainWindowHandle
  if ($h -ne 0 -and [WinMove]::IsWindowVisible($h)) {
    [WinMove]::ShowWindow($h, 9) | Out-Null # SW_RESTORE
    [WinMove]::MoveWindow($h, $area.X, $area.Y, $area.Width, $area.Height, $true) | Out-Null
    Write-Host ("Moved OpenTTD (PID $($p.Id)) to '$($target.DeviceName)' {0}x{1} at {2},{3}" -f $area.Width,$area.Height,$area.X,$area.Y)
    exit 0
  }
}
Write-Warning "Window not detected in time (PID $($p.Id)). Move it manually once; or check the exe path/args."
exit 1
