# 交互探针：单击检测表跳转 → Alt+→ 逐 bin 平移 → 空格暂停。
# 用法：pwsh -File tools\probe_keys.ps1
# 必须用 pwsh -File 跑（PS 5.1 按 GBK 读 UTF-8 无 BOM 脚本，中文会吃掉引号）。
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing

$sig = @'
using System;
using System.Runtime.InteropServices;
public class U5 {
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }
    [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X, Y; }
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] public static extern bool ScreenToClient(IntPtr h, ref POINT p);
    [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
    [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint msg, IntPtr w, IntPtr l);
    [DllImport("user32.dll")] public static extern IntPtr SendMessage(IntPtr h, uint msg, IntPtr w, IntPtr l);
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
if (-not ([System.Management.Automation.PSTypeName]'U5').Type) { Add-Type $sig }

function Shot([IntPtr]$h, [string]$path) {
    $r = New-Object U5+RECT
    [void][U5]::GetWindowRect($h, [ref]$r)
    $w = $r.Right - $r.Left; $hh = $r.Bottom - $r.Top
    $bmp = New-Object System.Drawing.Bitmap $w, $hh
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $hdc = $g.GetHdc()
    [void][U5]::PrintWindow($h, $hdc, 2)
    $g.ReleaseHdc($hdc); $g.Dispose()
    $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png)
    $bmp.Dispose()
}

function ToClient([IntPtr]$h, [int]$x, [int]$y) {
    $pt = New-Object U5+POINT
    $pt.X = $x; $pt.Y = $y
    [void][U5]::ScreenToClient($h, [ref]$pt)
    return @($pt.X, $pt.Y)
}

$WM_KEYDOWN = 0x0100
$WM_KEYUP = 0x0101
$WM_SYSKEYDOWN = 0x0104
$WM_SYSKEYUP = 0x0105
$WM_MOUSEMOVE = 0x0200
$WM_LBUTTONDOWN = 0x0201
$WM_LBUTTONUP = 0x0202
$VK_SPACE = 0x20
$VK_LEFT = 0x25
$VK_RIGHT = 0x27

$exe = "D:\AIAngent\SpectraScope\build\spectrascope.exe"
# Qt 运行时要在 PATH 里，否则进程起了但找不到 DLL，窗口永远不出现
$env:PATH = "C:\Qt\Tools\mingw1310_64\bin;C:\Qt\6.8.3\mingw_64\bin;" + $env:PATH
$p = Start-Process -FilePath $exe -ArgumentList "testdata\iridium_demo.sigmf-meta" -WorkingDirectory "D:\AIAngent\SpectraScope" -PassThru
try {
    $h = [IntPtr]::Zero
    for ($i = 0; $i -lt 60 -and $h -eq [IntPtr]::Zero; $i++) { Start-Sleep -Milliseconds 200; $h = [U5]::Largest([uint32]$p.Id) }
    if ($h -eq [IntPtr]::Zero) { throw "窗口没出现" }
    [void][U5]::SetForegroundWindow($h)
    Start-Sleep -Seconds 6
    $r = New-Object U5+RECT
    [void][U5]::GetWindowRect($h, [ref]$r)

    # 单击检测表第一行：视野收到该信道附近（跨度应从 2 MHz 变成 100 kHz 级）
    $c = ToClient $h ($r.Left + 1450) ($r.Top + 543)
    [void][U5]::PostMessage($h, $WM_MOUSEMOVE, [IntPtr]0, [U5]::LP($c[0], $c[1]))
    Start-Sleep -Milliseconds 120
    [void][U5]::PostMessage($h, $WM_LBUTTONDOWN, [IntPtr]1, [U5]::LP($c[0], $c[1]))
    Start-Sleep -Milliseconds 90
    [void][U5]::PostMessage($h, $WM_LBUTTONUP, [IntPtr]0, [U5]::LP($c[0], $c[1]))
    Start-Sleep -Milliseconds 900
    Shot $h "D:\AIAngent\SpectraScope\build\app_det_jump.png"
    "已抓 app_det_jump.png（点检测行跳转）"

    # ← → 逐 bin 平移 ×20：一次 61 Hz，合计约 1.2 kHz，刻度应整体左移
    for ($i = 0; $i -lt 20; $i++) {
        [long]$lp = 0x20000001
        [void][U5]::SendMessage($h, $WM_SYSKEYDOWN, [IntPtr]$VK_RIGHT, [IntPtr]$lp)
        Start-Sleep -Milliseconds 25
        [void][U5]::SendMessage($h, $WM_SYSKEYUP, [IntPtr]$VK_RIGHT, [IntPtr]0xC0000001)
        Start-Sleep -Milliseconds 25
    }
    Start-Sleep -Milliseconds 500
    Shot $h "D:\AIAngent\SpectraScope\build\app_alt_pan.png"
    "已抓 app_alt_pan.png（Alt+→ ×20 平移 20 bin ≈ 1.2 kHz）"

    # 空格：应停住并显示「已暂停」/按钮变「▶ 播放」
    [void][U5]::SendMessage($h, $WM_KEYDOWN, [IntPtr]$VK_SPACE, [IntPtr]1)
    Start-Sleep -Milliseconds 80
    [void][U5]::SendMessage($h, $WM_KEYUP, [IntPtr]$VK_SPACE, [IntPtr]0)
    Start-Sleep -Milliseconds 900
    Shot $h "D:\AIAngent\SpectraScope\build\app_space.png"
    "已抓 app_space.png（空格暂停）"
}
finally {
    if (-not $p.HasExited) { $p.Kill(); $p.WaitForExit(3000) }
}
