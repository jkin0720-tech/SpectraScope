# 长跑观测：启动 spectrascope 跑 N 秒（自检模式会自己退），每 interval 秒记一次内存/CPU。
# 用法：pwsh -File tools\soak.ps1 -File build\soak60.ci16.sigmf-meta -Seconds 900 -Out build\soak.csv
param(
    [Parameter(Mandatory = $true)][string]$File,
    [int]$Seconds = 600,
    [string]$Out = "build\soak.csv",
    [int]$IntervalSec = 15,
    [double]$Speed = 0
)

$root = Split-Path -Parent $PSScriptRoot
Set-Location $root
$env:PATH = "C:\Qt\Tools\mingw1310_64\bin;C:\Qt\6.8.3\mingw_64\bin;" + $env:PATH

$exe = Join-Path $root "build\spectrascope.exe"
$shot = Join-Path $root "build\soak_end.png"
$argList = @($File, "--selftest", "$Seconds", "--shot", $shot)
if ($Speed -gt 0) { $argList += @("--speed", "$Speed") }

$log = Join-Path $root "build\soak_stdout.txt"
$p = Start-Process -FilePath $exe -ArgumentList $argList -PassThru -RedirectStandardOutput $log
Start-Sleep -Seconds 2

$sw = [System.Diagnostics.Stopwatch]::StartNew()
"t_s,working_set_mb,private_mb,handles,threads,cpu_s" | Set-Content -LiteralPath (Join-Path $root $Out) -Encoding utf8
while (-not $p.HasExited -and $sw.Elapsed.TotalSeconds -lt ($Seconds + 60)) {
    try {
        $p.Refresh()
        if ($p.HasExited) { break }
        $t = [math]::Round($sw.Elapsed.TotalSeconds, 1)
        $ws = [math]::Round($p.WorkingSet64 / 1MB, 1)
        $pv = [math]::Round($p.PrivateMemorySize64 / 1MB, 1)
        "$t,$ws,$pv,$($p.HandleCount),$($p.Threads.Count),$([math]::Round($p.TotalProcessorTime.TotalSeconds,1))" |
            Add-Content -LiteralPath (Join-Path $root $Out) -Encoding utf8
    } catch { }
    Start-Sleep -Seconds $IntervalSec
}
if (-not $p.HasExited) { $p.WaitForExit(120000) | Out-Null }
"exit=$($p.ExitCode)"
"--- tail of stdout ---"
Get-Content -LiteralPath $log -Tail 14
