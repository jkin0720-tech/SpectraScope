# 一次性的交互探针：给运行中的 spectrascope 窗口投递 WM_MOUSEWHEEL / 双击，
# 验证「滚轮进历史 → 徽标与时间轴变化 → 双击回实时」。用完即可删。
# 用法：pwsh -File tools\probe_lookback.ps1
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing

$sig = @'
using System;
using System.Runtime.InteropServices;
public class U {
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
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
if (-not ([System.Management.Automation.PSTypeName]'U').Type) { Add-Type $sig }

function Shot([IntPtr]$h, [string]$path) {
    $r = New-Object U+RECT
    [void][U]::GetWindowRect($h, [ref]$r)
    $w = $r.Right - $r.Left; $hh = $r.Bottom - $r.Top
    $bmp = New-Object System.Drawing.Bitmap $w, $hh
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $hdc = $g.GetHdc()
    [void][U]::PrintWindow($h, $hdc, 2)
    $g.ReleaseHdc($hdc); $g.Dispose()
    $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png)
    $bmp.Dispose()
}

$exe = "D:\AIAngent\SpectraScope\build\spectrascope.exe"
$p = Start-Process -FilePath $exe -ArgumentList "testdata\iridium_demo.sigmf-meta" -WorkingDirectory "D:\AIAngent\SpectraScope" -PassThru
try {
    $h = [IntPtr]::Zero
    for ($i = 0; $i -lt 60 -and $h -eq [IntPtr]::Zero; $i++) { Start-Sleep -Milliseconds 200; $h = [U]::Largest([uint32]$p.Id) }
    if ($h -eq [IntPtr]::Zero) { throw "窗口没出现" }
    Start-Sleep -Seconds 6      # 让瀑布先攒够行，回看才有东西可看

    $r = New-Object U+RECT
    [void][U]::GetWindowRect($h, [ref]$r)
    # 窗口 1616x989：标题栏 ~31 + 顶栏 56 + 频谱 ~370 → 落到瀑布中部
    $px = $r.Left + 800
    $py = $r.Top + 700
    "窗口 $($r.Left),$($r.Top) 投放点 $px,$py"

    # 滚轮向上 3 档 = 往更早看
    for ($i = 0; $i -lt 3; $i++) {
        [void][U]::PostMessage($h, 0x020A, [IntPtr](120 -shl 16), [U]::LP($px, $py))
        Start-Sleep -Milliseconds 120
    }
    Start-Sleep -Milliseconds 600
    Shot $h "D:\AIAngent\SpectraScope\build\app_lookback.png"
    "已抓 app_lookback.png"

    # 双击回实时：两对按下/抬起，间隔 < 250 ms
    for ($k = 0; $k -lt 2; $k++) {
        [void][U]::PostMessage($h, 0x0201, [IntPtr]1, [U]::LP($px, $py))  # LBUTTONDOWN
        [void][U]::PostMessage($h, 0x0202, [IntPtr]0, [U]::LP($px, $py))  # LBUTTONUP
        Start-Sleep -Milliseconds 60
    }
    Start-Sleep -Milliseconds 900
    Shot $h "D:\AIAngent\SpectraScope\build\app_live.png"
    "已抓 app_live.png"
}
finally {
    if (-not $p.HasExited) { $p.Kill(); $p.WaitForExit(3000) }
}
