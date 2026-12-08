# 交互探针：向运行中的 spectrascope 投递真实鼠标消息，验证「频率缩放 / 平移 / 双击复位」。
# 用法：pwsh -File tools\probe_zoom.ps1
# 注意：必须用 pwsh -File 跑（Windows PowerShell 5.1 按 GBK 读 UTF-8 无 BOM 文件，中文会吃掉引号）。
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing

$sig = @'
using System;
using System.Runtime.InteropServices;
public class U2 {
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }
    [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X, Y; }
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] public static extern bool ScreenToClient(IntPtr h, ref POINT p);
    [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
    [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint msg, IntPtr w, IntPtr l);
    [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
    [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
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
if (-not ([System.Management.Automation.PSTypeName]'U2').Type) { Add-Type $sig }

function Shot([IntPtr]$h, [string]$path) {
    $r = New-Object U2+RECT
    [void][U2]::GetWindowRect($h, [ref]$r)
    $w = $r.Right - $r.Left; $hh = $r.Bottom - $r.Top
    $bmp = New-Object System.Drawing.Bitmap $w, $hh
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $hdc = $g.GetHdc()
    [void][U2]::PrintWindow($h, $hdc, 2)
    $g.ReleaseHdc($hdc); $g.Dispose()
    $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png)
    $bmp.Dispose()
}

# 屏幕坐标 → 客户区坐标（PostMessage 的 lParam 要的是客户区）
function ToClient([IntPtr]$h, [int]$x, [int]$y) {
    $pt = New-Object U2+POINT
    $pt.X = $x; $pt.Y = $y
    [void][U2]::ScreenToClient($h, [ref]$pt)
    return @($pt.X, $pt.Y)
}

$WM_MOUSEMOVE = 0x0200
$WM_LBUTTONDOWN = 0x0201
$WM_LBUTTONUP = 0x0202
$WM_LBUTTONDBLCLK = 0x0203
$WM_MBUTTONDOWN = 0x0207
$WM_MBUTTONUP = 0x0208
$WM_MOUSEWHEEL = 0x020A
$MK_LBUTTON = 1
$MK_MBUTTON = 0x10

$exe = "D:\AIAngent\SpectraScope\build\spectrascope.exe"
$p = Start-Process -FilePath $exe -ArgumentList "testdata\iridium_demo.sigmf-meta" -WorkingDirectory "D:\AIAngent\SpectraScope" -PassThru
try {
    $h = [IntPtr]::Zero
    for ($i = 0; $i -lt 60 -and $h -eq [IntPtr]::Zero; $i++) { Start-Sleep -Milliseconds 200; $h = [U2]::Largest([uint32]$p.Id) }
    if ($h -eq [IntPtr]::Zero) { throw "窗口没出现" }
    Start-Sleep -Seconds 5

    $r = New-Object U2+RECT
    [void][U2]::GetWindowRect($h, [ref]$r)
    # 频谱区：标题栏 ~31 + 顶栏 56 之后，取 y≈250 落在频谱绘图区中部
    $sx = $r.Left + 700
    $sy = $r.Top + 250
    $c0 = ToClient $h $sx $sy
    "窗口 $($r.Left),$($r.Top)  频谱投放点 客户区 $($c0[0]),$($c0[1])"

    # 1) 左键向右拖 160 px ≈ 2^1.6 ≈ 3 倍放大，锚点在按下处
    [void][U2]::PostMessage($h, $WM_LBUTTONDOWN, [IntPtr]1, [U2]::LP($c0[0], $c0[1]))
    for ($dx = 20; $dx -le 160; $dx += 20) {
        $c = ToClient $h ($sx + $dx) $sy
        [void][U2]::PostMessage($h, $WM_MOUSEMOVE, [IntPtr]$MK_LBUTTON, [U2]::LP($c[0], $c[1]))
        Start-Sleep -Milliseconds 60
    }
    [void][U2]::PostMessage($h, $WM_LBUTTONUP, [IntPtr]0, [U2]::LP($c[0], $c[1]))
    Start-Sleep -Milliseconds 800
    Shot $h "D:\AIAngent\SpectraScope\build\app_zoom.png"
    "已抓 app_zoom.png（拖动放大）"

    # 2) 中键向左拖 120 px：往高频平移
    [void][U2]::PostMessage($h, $WM_MBUTTONDOWN, [IntPtr]$MK_MBUTTON, [U2]::LP($c[0], $c[1]))
    for ($dx = 20; $dx -le 120; $dx += 20) {
        $c2 = ToClient $h ($sx + 160 - $dx) $sy
        [void][U2]::PostMessage($h, $WM_MOUSEMOVE, [IntPtr]$MK_MBUTTON, [U2]::LP($c2[0], $c2[1]))
        Start-Sleep -Milliseconds 60
    }
    [void][U2]::PostMessage($h, $WM_MBUTTONUP, [IntPtr]0, [U2]::LP($c2[0], $c2[1]))
    Start-Sleep -Milliseconds 800
    Shot $h "D:\AIAngent\SpectraScope\build\app_zoom_pan.png"
    "已抓 app_zoom_pan.png（中键平移）"

    # 3) 频谱上双击 = 复位到全带宽。
    # 注意：真实鼠标的第二下是 WM_LBUTTONDBLCLK（0x0203），Qt 只认这条消息；
    # 光连发两对 DOWN/UP 在 QWidget 上不一定能合成双击，这里按真实序列投递。
    [void][U2]::PostMessage($h, $WM_LBUTTONDOWN, [IntPtr]1, [U2]::LP($c0[0], $c0[1]))
    [void][U2]::PostMessage($h, $WM_LBUTTONUP, [IntPtr]0, [U2]::LP($c0[0], $c0[1]))
    Start-Sleep -Milliseconds 80
    [void][U2]::PostMessage($h, $WM_LBUTTONDBLCLK, [IntPtr]1, [U2]::LP($c0[0], $c0[1]))
    [void][U2]::PostMessage($h, $WM_LBUTTONUP, [IntPtr]0, [U2]::LP($c0[0], $c0[1]))
    Start-Sleep -Milliseconds 900
    Shot $h "D:\AIAngent\SpectraScope\build\app_zoom_reset.png"
    "已抓 app_zoom_reset.png（双击复位）"

    # 4) 频谱上滚轮向上 3 档 = 以光标为中心放大 1.25^3 ≈ 1.95 倍
    # （在全带宽上再往下滚是没有效果的，那是"已经缩到头了"）
    for ($i = 0; $i -lt 3; $i++) {
        [void][U2]::PostMessage($h, $WM_MOUSEWHEEL, [IntPtr](120 -shl 16), [U2]::LP($sx, $sy))
        Start-Sleep -Milliseconds 150
    }
    Start-Sleep -Milliseconds 700
    Shot $h "D:\AIAngent\SpectraScope\build\app_wheel.png"
    "已抓 app_wheel.png（滚轮缩放）"
}
finally {
    if (-not $p.HasExited) { $p.Kill(); $p.WaitForExit(3000) }
}
