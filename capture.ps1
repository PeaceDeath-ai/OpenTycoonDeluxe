param(
    [string]$Out = "shot.png",
    [int]$WaitSec = 4,
    [string]$ArgsStr = "-g -v win32-dx12"
)

Add-Type -AssemblyName System.Drawing
Add-Type @"
using System;
using System.Text;
using System.Collections.Generic;
using System.Runtime.InteropServices;
public class Grabber {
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
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }
    [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X, Y; }

    public static IntPtr FindWindow(uint target) {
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
$p = Start-Process -FilePath $exe -ArgumentList $ArgsStr -PassThru
Start-Sleep -Seconds $WaitSec

$h = [Grabber]::FindWindow([uint32]$p.Id)
if ($h -eq [IntPtr]::Zero) {
    Write-Output "NO_OTTD_WINDOW"
    Stop-Process -Id $p.Id -Force
    exit 2
}

[Grabber]::ShowWindow($h, 9) | Out-Null
$HWND_TOPMOST = [IntPtr](-1)
[Grabber]::SetWindowPos($h, $HWND_TOPMOST, 0, 0, 0, 0, 0x0001 -bor 0x0002) | Out-Null
[Grabber]::SetForegroundWindow($h) | Out-Null
Start-Sleep -Milliseconds 600

$r = New-Object Grabber+RECT
[Grabber]::GetClientRect($h, [ref]$r) | Out-Null
$pt = New-Object Grabber+POINT
[Grabber]::ClientToScreen($h, [ref]$pt) | Out-Null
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
