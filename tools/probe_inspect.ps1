# 导入检查（--inspect）的端到端回归：
#   1) 造一个 4096 样本的 raw ci16（无元数据）→ 必须按 ci16 猜、并报"可疑"
#   2) 把一张 PNG 当数据递进去 → 必须被魔数挡住，退出码 2
# 造数放在临时目录，不往仓库里塞二进制。
param(
    [Parameter(Mandatory = $true)][string]$Exe,
    [string]$OutDir = $env:TEMP
)

$ErrorActionPreference = 'Stop'
$fail = 0

# --- 1) raw ci16 正弦：64 样本一个周期，幅度 0.9（不削波）
$n = 4096
$bytes = New-Object byte[] ($n * 4)
for ($i = 0; $i -lt $n; $i++) {
    $v = [int16](29500 * [math]::Sin(2 * [math]::PI * $i / 64))
    [BitConverter]::GetBytes($v).CopyTo($bytes, $i * 4)
    [BitConverter]::GetBytes([int16]0).CopyTo($bytes, $i * 4 + 2)
}
$raw = Join-Path $OutDir 'inspect_probe.ci16'
[IO.File]::WriteAllBytes($raw, $bytes)

$out = & $Exe --inspect $raw 2>&1 | Out-String
Write-Host $out.Trim()
if ($LASTEXITCODE -ne 0) { Write-Host "[FAIL] raw 体检退出码 $LASTEXITCODE"; $fail++ }
foreach ($needle in @('按 ci16 猜测', '0.004 s', '削波 0.00%')) {
    if ($out -notmatch [regex]::Escape($needle)) { Write-Host "[FAIL] raw 报告缺少：$needle"; $fail++ }
}

# --- 2) 图片冒充数据
$png = Join-Path $PSScriptRoot '..\docs\assets\cover.png'
$out2 = & $Exe --inspect $png 2>&1 | Out-String
Write-Host $out2.Trim()
if ($LASTEXITCODE -ne 2) { Write-Host "[FAIL] 图片应被拒绝（退出码 2），实际 $LASTEXITCODE"; $fail++ }
if ($out2 -notmatch '不像采样数据') { Write-Host "[FAIL] 图片拒绝时没说清原因"; $fail++ }

Remove-Item $raw -ErrorAction SilentlyContinue
if ($fail -gt 0) { Write-Host "probe_inspect: $fail 项失败"; exit 1 }
Write-Host "probe_inspect: PASS"
exit 0

