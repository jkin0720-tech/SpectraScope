# 抓本进程窗口的截图（只用 PrintWindow，不用全屏 CopyFromScreen —— 后者会抓到
# 桌面上其他窗口的内容，M1 时已经踩过一次）。
#
# 用法（必须用 pwsh 7 跑：文件是 UTF-8 无 BOM，Windows PowerShell 5.1 会按 GBK 读，
# 中文注释会把引号吃掉然后报语法错误）：
#   pwsh -File tools\shot_window.ps1 -Exe build\spectrascope.exe -Args @("testdata\iridium_demo.sigmf-meta") -Out build\app_window.png
param(
    [Parameter(Mandatory = $true)][string]$Exe,
    [string[]]$Args = @(),
    # 传以 -- 开头的参数时用这个（PowerShell 会把 "--row-height" 当成本脚本的命名参数）
    [string]$ArgsLine = "",
    [Parameter(Mandatory = $true)][string]$Out,
    [int]$WaitMs = 4500,
    # 非 0 时先把窗口改到这个尺寸，用来验证窄屏折叠右栏
    [int]$ResizeW = 0,
    [int]$ResizeH = 0
)

Add-Type -AssemblyName System.Drawing

# 每次 PowerShell 调用都是新进程，PATH 不会带过来；Start-Process 找不到 Qt DLL 会直接退出，
# 表现就是"窗口没出现"。所以脚本自己把 mingw 与 Qt 的 bin 放到最前面。
$env:PATH = "C:\Qt\Tools\mingw1310_64\bin;C:\Qt\6.8.3\mingw_64\bin;" + $env:PATH

$sig = @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
public class W32 {
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }
    [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
    [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h, IntPtr after,
        int x, int y, int cx, int cy, uint flags);
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
    [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);

    delegate bool EnumProc(IntPtr h, IntPtr p);
    [DllImport("user32.dll")] static extern bool EnumWindows(EnumProc cb, IntPtr p);

    // 同一个进程可能有控制台窗口，挑面积最大的那个可见窗口
    public static IntPtr LargestWindow(uint pid) {
        IntPtr best = IntPtr.Zero;
        long bestArea = 0;
        EnumWindows((h, p) => {
            uint wp; GetWindowThreadProcessId(h, out wp);
            if (wp != pid || !IsWindowVisible(h)) return true;
            RECT r; if (!GetWindowRect(h, out r)) return true;
            long a = (long)(r.Right - r.Left) * (r.Bottom - r.Top);
            if (a > bestArea) { bestArea = a; best = h; }
            return true;
        }, IntPtr.Zero);
        return best;
    }
}
'@
if (-not ([System.Management.Automation.PSTypeName]'W32').Type) { Add-Type $sig }

$p = if ($ArgsLine) { Start-Process -FilePath $Exe -ArgumentList $ArgsLine -PassThru }
     else { Start-Process -FilePath $Exe -ArgumentList $Args -PassThru }
try {
    $deadline = (Get-Date).AddMilliseconds($WaitMs + 8000)
    $h = [IntPtr]::Zero
    while ($h -eq [IntPtr]::Zero -and (Get-Date) -lt $deadline) {
        Start-Sleep -Milliseconds 200
        $h = [W32]::LargestWindow([uint32]$p.Id)
    }
    if ($h -eq [IntPtr]::Zero) { throw "窗口没出现" }

    Start-Sleep -Milliseconds $WaitMs
    $h = [W32]::LargestWindow([uint32]$p.Id)
    if ($h -eq [IntPtr]::Zero) { throw "窗口消失了" }

    if ($ResizeW -gt 0 -and $ResizeH -gt 0) {
        # SWP_NOZORDER 0x4 | SWP_NOMOVE 0x2：只改大小，别把窗口挪到角落
        [void][W32]::SetWindowPos($h, [IntPtr]::Zero, 0, 0, $ResizeW, $ResizeH, 0x6)
        Start-Sleep -Milliseconds 1200
        $h = [W32]::LargestWindow([uint32]$p.Id)
    }

    $r = New-Object W32+RECT
    [void][W32]::GetWindowRect($h, [ref]$r)
    $w = $r.Right - $r.Left
    $hgt = $r.Bottom - $r.Top
    if ($w -le 0 -or $hgt -le 0) { throw "窗口尺寸异常: ${w}x${hgt}" }

    $bmp = New-Object System.Drawing.Bitmap $w, $hgt
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $hdc = $g.GetHdc()
    # 2 = PW_RENDERFULLCONTENT，DWM 合成的窗口（含 GL 子控件）必须用这个标志
    $ok = [W32]::PrintWindow($h, $hdc, 2)
    $g.ReleaseHdc($hdc)
    $g.Dispose()
    if (-not $ok) { $bmp.Dispose(); throw "PrintWindow 失败" }

    $dir = Split-Path -Parent $Out
    if ($dir -and -not (Test-Path $dir)) { New-Item -ItemType Directory -Path $dir | Out-Null }
    $bmp.Save($Out, [System.Drawing.Imaging.ImageFormat]::Png)
    $bmp.Dispose()
    "已保存 $Out（${w}x${hgt}）"
}
finally {
    if (-not $p.HasExited) { $p.Kill(); $p.WaitForExit(3000) }
}
