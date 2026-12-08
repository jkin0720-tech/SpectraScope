# 交互探针：瀑布右键挑一行 = 时间游标，频谱应画出那一帧的历史迹线。
# 用法：pwsh -File tools\probe_time.ps1
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing

$sig = @'
using System;
using System.Runtime.InteropServices;
public class U8 {
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }
    [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X, Y; }
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] public static extern bool ScreenToClient(IntPtr h, ref POINT p);
    [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
    [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint msg, IntPtr w, IntPtr l);
    [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
    [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
    [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
    delegate bool EnumProc(IntPtr h, IntPtr p);
    [DllImport("user32.dll")] static extern bool EnumWindows(EnumProc cb, IntPtr p);
    public static IntPtr Largest(uint pid) {
        IntPtr best = IntPtr.Zero; long area = 0;
        EnumWindows((h, p) => {
            uint wp; GetWindowThreadProcessId(h, out wp);
            if (wp != pid || !IsWindowVisible(h)) return true;
            RECT r; if (!GetWindowRect(h, out r)) return true;
            long a = (long)(r.Right - r.Left) * (r.Bottom - r.Top);
            if (a > area) { area = a; best = h; }
            return true;
        }, IntPtr.Zero);
        return best;
    }
    public static IntPtr LP(int x, int y) {
        return (IntPtr)(((y & 0xFFFF) << 16) | (x & 0xFFFF));
    }
}
'@
if (-not ([System.Management.Automation.PSTypeName]'U8').Type) { Add-Type $sig }

function Shot([IntPtr]$h, [string]$path) {
    $r = New-Object U8+RECT
    [void][U8]::GetWindowRect($h, [ref]$r)
    $w = $r.Right - $r.Left; $hh = $r.Bottom - $r.Top
    $bmp = New-Object System.Drawing.Bitmap $w, $hh
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $hdc = $g.GetHdc()
    [void][U8]::PrintWindow($h, $hdc, 2)
    $g.ReleaseHdc($hdc); $g.Dispose()
    $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png)
    $bmp.Dispose()
}

function ToClient([IntPtr]$h, [int]$x, [int]$y) {
    $pt = New-Object U8+POINT
    $pt.X = $x; $pt.Y = $y
    [void][U8]::ScreenToClient($h, [ref]$pt)
    return @($pt.X, $pt.Y)
}

$WM_MOUSEMOVE = 0x0200
$WM_RBUTTONDOWN = 0x0204
$WM_RBUTTONUP = 0x0205
$MK_RBUTTON = 2

$exe = "D:\AIAngent\SpectraScope\build\spectrascope.exe"
$env:PATH = "C:\Qt\Tools\mingw1310_64\bin;C:\Qt\6.8.3\mingw_64\bin;" + $env:PATH
$p = Start-Process -FilePath $exe -ArgumentList "testdata\iridium_demo.sigmf-meta" -WorkingDirectory "D:\AIAngent\SpectraScope" -PassThru
try {
    $h = [IntPtr]::Zero
    for ($i = 0; $i -lt 60 -and $h -eq [IntPtr]::Zero; $i++) { Start-Sleep -Milliseconds 200; $h = [U8]::Largest([uint32]$p.Id) }
    if ($h -eq [IntPtr]::Zero) { throw "窗口没出现" }
    [void][U8]::SetForegroundWindow($h)
    Start-Sleep -Seconds 6
    $r = New-Object U8+RECT
    [void][U8]::GetWindowRect($h, [ref]$r)

    # 右键在瀑布中部按一下：挑中那一行
    $c = ToClient $h ($r.Left + 800) ($r.Top + 640)
    [void][U8]::PostMessage($h, $WM_MOUSEMOVE, [IntPtr]0, [U8]::LP($c[0], $c[1]))
    Start-Sleep -Milliseconds 150
    [void][U8]::PostMessage($h, $WM_RBUTTONDOWN, [IntPtr]$MK_RBUTTON, [U8]::LP($c[0], $c[1]))
    Start-Sleep -Milliseconds 120
    [void][U8]::PostMessage($h, $WM_RBUTTONUP, [IntPtr]0, [U8]::LP($c[0], $c[1]))
    Start-Sleep -Milliseconds 600
    # 鼠标移开再抓图，免得十字光标和读数卡压住游标标签
    $c2 = ToClient $h ($r.Left + 400) ($r.Top + 150)
    [void][U8]::PostMessage($h, $WM_MOUSEMOVE, [IntPtr]0, [U8]::LP($c2[0], $c2[1]))
    Start-Sleep -Milliseconds 500
    Shot $h "D:\AIAngent\SpectraScope\build\app_timecursor.png"
    "已抓 app_timecursor.png（时间游标 + 历史迹线）"

    # 往下拖 120 px：游标应跟着往下走（时间更早）
    [void][U8]::PostMessage($h, $WM_RBUTTONDOWN, [IntPtr]$MK_RBUTTON, [U8]::LP($c[0], $c[1]))
    for ($dy = 40; $dy -le 120; $dy += 40) {
        $c3 = ToClient $h ($r.Left + 800) ($r.Top + 640 + $dy)
        [void][U8]::PostMessage($h, $WM_MOUSEMOVE, [IntPtr]$MK_RBUTTON, [U8]::LP($c3[0], $c3[1]))
        Start-Sleep -Milliseconds 100
    }
    [void][U8]::PostMessage($h, $WM_RBUTTONUP, [IntPtr]0, [U8]::LP($c3[0], $c3[1]))
    Start-Sleep -Milliseconds 400
    [void][U8]::PostMessage($h, $WM_MOUSEMOVE, [IntPtr]0, [U8]::LP($c2[0], $c2[1]))
    Start-Sleep -Milliseconds 500
    Shot $h "D:\AIAngent\SpectraScope\build\app_timecursor_drag.png"
    "已抓 app_timecursor_drag.png（拖动后时间更早）"
}
finally {
    if (-not $p.HasExited) { $p.Kill(); $p.WaitForExit(3000) }
}
