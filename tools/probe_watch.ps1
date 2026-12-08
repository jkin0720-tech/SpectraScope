# 验证「监视目录」：起窗后盯一个空目录，3 s 后往里丢一个样本，
# 看程序是否自动打开它（stdout 里会打「监视目录: 已自动打开 …」）。
#
# 用法：pwsh -File tools\probe_watch.ps1 [-Sample testdata\iridium_small.sigmf-meta]
param(
    [string]$Sample = "testdata\iridium_small.sigmf-meta",
    [string]$Exe = "build\spectrascope.exe",
    [int]$DropAfterMs = 3000,
    [int]$TotalMs = 8000
)

$env:PATH = "C:\Qt\Tools\mingw1310_64\bin;C:\Qt\6.8.3\mingw_64\bin;" + $env:PATH

$dir = Join-Path (Get-Location) "build\watchdir"
if (Test-Path $dir) { Remove-Item $dir -Recurse -Force }
New-Item -ItemType Directory -Path $dir | Out-Null

$log = Join-Path (Get-Location) "build\watch_probe.log"
if (Test-Path $log) { Remove-Item $log -Force }

$p = Start-Process -FilePath $Exe -ArgumentList "--watch `"$dir`"" -PassThru `
    -RedirectStandardOutput $log -RedirectStandardError "$log.err"
try {
    Start-Sleep -Milliseconds $DropAfterMs
    # 样本是 .sigmf-meta + .sigmf-data 一对，得一起落到目录里（先 data 再 meta，
    # 否则轮询可能抓到只有 meta 的瞬间）
    Copy-Item ($Sample -replace '\.sigmf-meta$', '.sigmf-data') $dir -Force
    Copy-Item $Sample $dir -Force
    Start-Sleep -Milliseconds ($TotalMs - $DropAfterMs)
}
finally {
    if (-not $p.HasExited) { $p.Kill(); $p.WaitForExit(3000) }
}

$out = if (Test-Path $log) { Get-Content $log -Raw } else { "" }
Write-Output "--- stdout ---"
Write-Output $out
if ($out -match "已自动打开") {
    Write-Output "PASS：监视目录自动打开了新文件"
    exit 0
}
Write-Output "FAIL：没有看到「已自动打开」"
exit 3
