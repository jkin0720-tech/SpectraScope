# 交互探针：落 M1 后用 Shift+拖动把 M1 拉成频段（带宽框），验证标签与右栏带宽读数。
# 用法：pwsh -File tools\probe_band.ps1
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing

$sig = @'
using System;
using System.Runtime.InteropServices;
public class U7 {
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }
    [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X, Y; }
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] public static extern bool ScreenToClient(IntPtr h, ref POINT p);
    [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
    [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint msg, IntPtr w, IntPtr l);
    [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
    [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
    [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
    [DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, UIntPtr extra);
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
if (-not ([System.Management.Automation.PSTypeName]'U7').Type) { Add-Type $sig }

function Shot([IntPtr]$h, [string]$path) {
    $r = New-Object U7+RECT
    [void][U7]::GetWindowRect($h, [ref]$r)
    $w = $r.Right - $r.Left; $hh = $r.Bottom - $r.Top
    $bmp = New-Object System.Drawing.Bitmap $w, $hh
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $hdc = $g.GetHdc()
    [void][U7]::PrintWindow($h, $hdc, 2)
    $g.ReleaseHdc($hdc); $g.Dispose()
    $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png)
    $bmp.Dispose()
}

function ToClient([IntPtr]$h, [int]$x, [int]$y) {
    $pt = New-Object U7+POINT
    $pt.X = $x; $pt.Y = $y
    [void][U7]::ScreenToClient($h, [ref]$pt)
    return @($pt.X, $pt.Y)
}

$WM_MOUSEMOVE = 0x0200
$WM_LBUTTONDOWN = 0x0201
$WM_LBUTTONUP = 0x0202
$MK_LBUTTON = 1
$MK_SHIFT = 4

$exe = "D:\AIAngent\SpectraScope\build\spectrascope.exe"
$env:PATH = "C:\Qt\Tools\mingw1310_64\bin;C:\Qt\6.8.3\mingw_64\bin;" + $env:PATH
$p = Start-Process -FilePath $exe -ArgumentList "testdata\iridium_demo.sigmf-meta" -WorkingDirectory "D:\AIAngent\SpectraScope" -PassThru
try {
    $h = [IntPtr]::Zero
    for ($i = 0; $i -lt 60 -and $h -eq [IntPtr]::Zero; $i++) { Start-Sleep -Milliseconds 200; $h = [U7]::Largest([uint32]$p.Id) }
    if ($h -eq [IntPtr]::Zero) { throw "窗口没出现" }
    [void][U7]::SetForegroundWindow($h)
    Start-Sleep -Seconds 5
    $r = New-Object U7+RECT
    [void][U7]::GetWindowRect($h, [ref]$r)

    # 先单击在中央信道落 M1
    $c = ToClient $h ($r.Left + 800) ($r.Top + 300)
    [void][U7]::PostMessage($h, $WM_MOUSEMOVE, [IntPtr]0, [U7]::LP($c[0], $c[1]))
    Start-Sleep -Milliseconds 120
    [void][U7]::PostMessage($h, $WM_LBUTTONDOWN, [IntPtr]1, [U7]::LP($c[0], $c[1]))
    Start-Sleep -Milliseconds 90
    [void][U7]::PostMessage($h, $WM_LBUTTONUP, [IntPtr]0, [U7]::LP($c[0], $c[1]))
    Start-Sleep -Milliseconds 800

    # Shift+按住同一个点往右拖 120 px = 把 M1 展成频段（宽 = 2×偏移）。
    # 注意：Qt 的鼠标事件里修饰键读的是真实键盘状态（GetKeyState），
    # PostMessage 的 lParam 带不上 Shift，所以这里必须真的把 Shift 按下去。
    $VK_SHIFT = 0x10
    [U7]::keybd_event($VK_SHIFT, 0, 0, [UIntPtr]::Zero)
    Start-Sleep -Milliseconds 150
    [void][U7]::PostMessage($h, $WM_MOUSEMOVE, [IntPtr]$MK_SHIFT, [U7]::LP($c[0], $c[1]))
    Start-Sleep -Milliseconds 100
    [void][U7]::PostMessage($h, $WM_LBUTTONDOWN, [IntPtr](1 -bor $MK_SHIFT), [U7]::LP($c[0], $c[1]))
    for ($dx = 30; $dx -le 120; $dx += 30) {
        $c2 = ToClient $h ($r.Left + 800 + $dx) ($r.Top + 300)
        [void][U7]::PostMessage($h, $WM_MOUSEMOVE, [IntPtr]($MK_LBUTTON -bor $MK_SHIFT), [U7]::LP($c2[0], $c2[1]))
        Start-Sleep -Milliseconds 90
    }
    [void][U7]::PostMessage($h, $WM_LBUTTONUP, [IntPtr]0, [U7]::LP($c2[0], $c2[1]))
    [U7]::keybd_event($VK_SHIFT, 0, 2, [UIntPtr]::Zero)
    Start-Sleep -Milliseconds 800
    Shot $h "D:\AIAngent\SpectraScope\build\app_band.png"
    "已抓 app_band.png（M1 频段框 + 带宽读数）"

    # 右栏往下滚，把「标记」区滚进视野再抓一张，确认带宽读数
    $WM_MOUSEWHEEL = 0x020A
    $c3 = ToClient $h ($r.Left + 1450) ($r.Top + 700)
    [void][U7]::PostMessage($h, $WM_MOUSEMOVE, [IntPtr]0, [U7]::LP($c3[0], $c3[1]))
    for ($i = 0; $i -lt 6; $i++) {
        # 滚轮的 lParam 用屏幕坐标，且 delta 在 wParam 高 16 位
        $screenPt = [U7]::LP(($r.Left + 1450), ($r.Top + 700))
        [void][U7]::PostMessage($h, $WM_MOUSEWHEEL, [IntPtr](-120 * 65536), $screenPt)
        Start-Sleep -Milliseconds 120
    }
    Start-Sleep -Milliseconds 500
    Shot $h "D:\AIAngent\SpectraScope\build\app_band_panel.png"
    "已抓 app_band_panel.png（右栏标记带宽读数）"
}
finally {
    if (-not $p.HasExited) { $p.Kill(); $p.WaitForExit(3000) }
}
