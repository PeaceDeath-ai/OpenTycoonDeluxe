param(
    [string]$Out = "ottd_shot.png",
    [int]$WaitSec = 2,
    [string]$GameArgs = "-v win32-dx12"
)

Add-Type -AssemblyName System.Drawing
Add-Type @"
using System;
using System.Text;
using System.Collections.Generic;
using System.Runtime.InteropServices;
public class OttdGrab {
    [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, IntPtr lParam);
    public delegate bool EnumProc(IntPtr hWnd, IntPtr lParam);
    [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
    [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
    [DllImport("user32.dll")] public static extern int GetClassName(IntPtr hWnd, StringBuilder text, int count);
    [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr hWnd);
    [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr hWnd, int nCmdShow);
    [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr hWnd, IntPtr hWndInsertAfter, int X, int Y, int cx, int cy, uint uFlags);
    [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr hWnd, out RECT r);
    [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr hWnd, ref POINT p);
    [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr hwnd, IntPtr hdcBlt, uint nFlags);
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }
    [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X, Y; }

    public static IntPtr FindOttdWindow(uint target) {
        IntPtr found = IntPtr.Zero;
        EnumWindows((h, l) => {
            uint pid; GetWindowThreadProcessId(h, out pid);
            if (pid == target && IsWindowVisible(h)) {
                var sb = new StringBuilder(64);
                GetClassName(h, sb, 64);
                if (sb.ToString() == "OTTD") {
                    found = h;
                    return false;
                }
            }
            return true;
        }, IntPtr.Zero);
        return found;
    }
}
"@

Get-Process openttd -ErrorAction SilentlyContinue | Stop-Process -Force
Start-Sleep -Milliseconds 400

$exe = "E:\OpenTycoonDeluxe\build_ninja\openttd.exe"
$p = Start-Process -FilePath $exe -ArgumentList $GameArgs -PassThru
Start-Sleep -Seconds $WaitSec

$h = [OttdGrab]::FindOttdWindow([uint32]$p.Id)
if ($h -eq [IntPtr]::Zero) {
    Write-Output "NO_OTTD_WINDOW"
    Stop-Process -Id $p.Id -Force
    exit 2
}

# Bring to top
[OttdGrab]::ShowWindow($h, 9) | Out-Null # SW_RESTORE
$HWND_TOPMOST = [IntPtr](-1)
[OttdGrab]::SetWindowPos($h, $HWND_TOPMOST, 50, 50, 0, 0, 0x0001) | Out-Null # SWP_NOSIZE
[OttdGrab]::SetForegroundWindow($h) | Out-Null
Start-Sleep -Milliseconds 800

$r = New-Object OttdGrab+RECT
[OttdGrab]::GetClientRect($h, [ref]$r) | Out-Null
$pt = New-Object OttdGrab+POINT
[OttdGrab]::ClientToScreen($h, [ref]$pt) | Out-Null
$w = $r.Right - $r.Left
$hgt = $r.Bottom - $r.Top

$bmp = New-Object System.Drawing.Bitmap($w, $hgt)
$g = [System.Drawing.Graphics]::FromImage($bmp)
$g.CopyFromScreen($pt.X, $pt.Y, 0, 0, (New-Object System.Drawing.Size($w, $hgt)))

$outDir = "E:\OpenTycoonDeluxe\screenshots"
if (!(Test-Path $outDir)) { New-Item -ItemType Directory -Path $outDir | Out-Null }
$fullPath = Join-Path $outDir $Out
$bmp.Save($fullPath, [System.Drawing.Imaging.ImageFormat]::Png)
$g.Dispose()
$bmp.Dispose()
Write-Output ("Saved: " + $fullPath)

Stop-Process -Id $p.Id -Force
