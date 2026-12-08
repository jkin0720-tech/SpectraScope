# 交互探针：向运行中的 spectrascope 投递鼠标移动，验证「十字游标跨视图联动」。
# 用法：pwsh -File tools\probe_cursor.ps1
# 必须用 pwsh -File 跑（PS 5.1 会按 GBK 读 UTF-8 无 BOM 的脚本，中文吃掉引号）。
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing

$sig = @'
using System;
using System.Runtime.InteropServices;
public class U3 {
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
if (-not ([System.Management.Automation.PSTypeName]'U3').Type) { Add-Type $sig }

function Shot([IntPtr]$h, [string]$path) {
    $r = New-Object U3+RECT
    [void][U3]::GetWindowRect($h, [ref]$r)
    $w = $r.Right - $r.Left; $hh = $r.Bottom - $r.Top
    $bmp = New-Object System.Drawing.Bitmap $w, $hh
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $hdc = $g.GetHdc()
    [void][U3]::PrintWindow($h, $hdc, 2)
    $g.ReleaseHdc($hdc); $g.Dispose()
    $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png)
    $bmp.Dispose()
}

function ToClient([IntPtr]$h, [int]$x, [int]$y) {
    $pt = New-Object U3+POINT
    $pt.X = $x; $pt.Y = $y
    [void][U3]::ScreenToClient($h, [ref]$pt)
    return @($pt.X, $pt.Y)
}

$WM_MOUSEMOVE = 0x0200

$exe = "D:\AIAngent\SpectraScope\build\spectrascope.exe"
$p = Start-Process -FilePath $exe -ArgumentList "testdata\iridium_demo.sigmf-meta" -WorkingDirectory "D:\AIAngent\SpectraScope" -PassThru
try {
    $h = [IntPtr]::Zero
    for ($i = 0; $i -lt 60 -and $h -eq [IntPtr]::Zero; $i++) { Start-Sleep -Milliseconds 200; $h = [U3]::Largest([uint32]$p.Id) }
    if ($h -eq [IntPtr]::Zero) { throw "窗口没出现" }
    Start-Sleep -Seconds 5

    $r = New-Object U3+RECT
    [void][U3]::GetWindowRect($h, [ref]$r)

    # 1) 鼠标停在瀑布中部：瀑布出十字 + 读数，频谱同位置出现同频竖线
    $c = ToClient $h ($r.Left + 700) ($r.Top + 650)
    [void][U3]::PostMessage($h, $WM_MOUSEMOVE, [IntPtr]0, [U3]::LP($c[0], $c[1]))
    Start-Sleep -Milliseconds 500
    [void][U3]::PostMessage($h, $WM_MOUSEMOVE, [IntPtr]0, [U3]::LP(($c[0] + 1), $c[1]))
    Start-Sleep -Milliseconds 900
    Shot $h "D:\AIAngent\SpectraScope\build\app_cursor_wf.png"
    "已抓 app_cursor_wf.png（瀑布悬停）"

    # 2) 鼠标移到频谱中部：频谱出本地十字，瀑布出现同频竖线
    $c2 = ToClient $h ($r.Left + 980) ($r.Top + 280)
    [void][U3]::PostMessage($h, $WM_MOUSEMOVE, [IntPtr]0, [U3]::LP($c2[0], $c2[1]))
    Start-Sleep -Milliseconds 600
    [void][U3]::PostMessage($h, $WM_MOUSEMOVE, [IntPtr]0, [U3]::LP(($c2[0] + 1), $c2[1]))
    Start-Sleep -Milliseconds 900
    Shot $h "D:\AIAngent\SpectraScope\build\app_cursor_spec.png"
    "已抓 app_cursor_spec.png（频谱悬停）"
}
finally {
    if (-not $p.HasExited) { $p.Kill(); $p.WaitForExit(3000) }
}
