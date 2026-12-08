# 交互探针：在频谱上单击两次落 M1/M2，再拖动 M2，验证标记与 Δ 读数。
# 用法：pwsh -File tools\probe_marker.ps1
# 必须用 pwsh -File 跑（PS 5.1 按 GBK 读 UTF-8 无 BOM 脚本，中文会吃掉引号）。
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing

$sig = @'
using System;
using System.Runtime.InteropServices;
public class U4 {
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }
    [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X, Y; }
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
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
if (-not ([System.Management.Automation.PSTypeName]'U4').Type) { Add-Type $sig }

function Shot([IntPtr]$h, [string]$path) {
    $r = New-Object U4+RECT
    [void][U4]::GetWindowRect($h, [ref]$r)
    $w = $r.Right - $r.Left; $hh = $r.Bottom - $r.Top
    $bmp = New-Object System.Drawing.Bitmap $w, $hh
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $hdc = $g.GetHdc()
    [void][U4]::PrintWindow($h, $hdc, 2)
    $g.ReleaseHdc($hdc); $g.Dispose()
    $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png)
    $bmp.Dispose()
}

function ToClient([IntPtr]$h, [int]$x, [int]$y) {
    $pt = New-Object U4+POINT
    $pt.X = $x; $pt.Y = $y
    [void][U4]::ScreenToClient($h, [ref]$pt)
    return @($pt.X, $pt.Y)
}

$WM_MOUSEMOVE = 0x0200
$WM_LBUTTONDOWN = 0x0201
$WM_LBUTTONUP = 0x0202
$WM_RBUTTONDOWN = 0x0204
$WM_RBUTTONUP = 0x0205
$MK_LBUTTON = 1

$exe = "D:\AIAngent\SpectraScope\build\spectrascope.exe"
$p = Start-Process -FilePath $exe -ArgumentList "testdata\iridium_demo.sigmf-meta" -WorkingDirectory "D:\AIAngent\SpectraScope" -PassThru
try {
    $h = [IntPtr]::Zero
    for ($i = 0; $i -lt 60 -and $h -eq [IntPtr]::Zero; $i++) { Start-Sleep -Milliseconds 200; $h = [U4]::Largest([uint32]$p.Id) }
    if ($h -eq [IntPtr]::Zero) { throw "窗口没出现" }
    Start-Sleep -Seconds 5

    $r = New-Object U4+RECT
    [void][U4]::GetWindowRect($h, [ref]$r)

    # 单击落 M1 / M2。间隔要 >700 ms：两下挨太近会被 Qt 合成双击，
    # 而双击在频谱上是"复位"，会把刚落的标记撤掉（见 mouseDoubleClickEvent 的注释）。
    function Click([int]$wx, [int]$wy) {
        $c = ToClient $h ($r.Left + $wx) ($r.Top + $wy)
        [void][U4]::PostMessage($h, $WM_MOUSEMOVE, [IntPtr]0, [U4]::LP($c[0], $c[1]))
        Start-Sleep -Milliseconds 120
        [void][U4]::PostMessage($h, $WM_LBUTTONDOWN, [IntPtr]1, [U4]::LP($c[0], $c[1]))
        Start-Sleep -Milliseconds 90
        [void][U4]::PostMessage($h, $WM_LBUTTONUP, [IntPtr]0, [U4]::LP($c[0], $c[1]))
        Start-Sleep -Milliseconds 750
        return $c
    }
    $c1 = Click 700 230
    $c2 = Click 900 230
    Shot $h "D:\AIAngent\SpectraScope\build\app_markers.png"
    "已抓 app_markers.png（M1 + M2 + Δ）"

    # 拖 M2 往右 90 px，验证"拖标记改频率"而不是缩放
    [void][U4]::PostMessage($h, $WM_LBUTTONDOWN, [IntPtr]1, [U4]::LP($c2[0], $c2[1]))
    for ($dx = 30; $dx -le 90; $dx += 30) {
        $c3 = ToClient $h ($r.Left + 900 + $dx) ($r.Top + 230)
        [void][U4]::PostMessage($h, $WM_MOUSEMOVE, [IntPtr]$MK_LBUTTON, [U4]::LP($c3[0], $c3[1]))
        Start-Sleep -Milliseconds 80
    }
    [void][U4]::PostMessage($h, $WM_LBUTTONUP, [IntPtr]0, [U4]::LP($c3[0], $c3[1]))
    Start-Sleep -Milliseconds 700
    Shot $h "D:\AIAngent\SpectraScope\build\app_markers_drag.png"
    "已抓 app_markers_drag.png（拖动 M2 后 Δ 变大）"

    # 右键点 M2 所在的列：只删 M2，M1 与量程都不动
    [void][U4]::PostMessage($h, $WM_RBUTTONDOWN, [IntPtr]2, [U4]::LP($c3[0], $c3[1]))
    Start-Sleep -Milliseconds 90
    [void][U4]::PostMessage($h, $WM_RBUTTONUP, [IntPtr]0, [U4]::LP($c3[0], $c3[1]))
    Start-Sleep -Milliseconds 700
    Shot $h "D:\AIAngent\SpectraScope\build\app_markers_del.png"
    "已抓 app_markers_del.png（右键删 M2）"
}
finally {
    if (-not $p.HasExited) { $p.Kill(); $p.WaitForExit(3000) }
}
