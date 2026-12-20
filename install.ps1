# install.ps1 — 将 chusan_practice.dll + chusan_practice.ini 安装到游戏 bin 目录并修补 start.bat
# 用法:
#   pwsh -File install.ps1 -GameBin "D:\CHUNITHM\bin"
#   pwsh -File install.ps1 -GameBin "D:\CHUNITHM\bin" -NoEditStartBat
param(
    [string]$GameBin = "D:\CHUNITHM\bin",
    [switch]$NoEditStartBat
)

$ErrorActionPreference = "Stop"
$src = $PSScriptRoot

if (-not (Test-Path -LiteralPath $GameBin -PathType Container)) {
    throw "游戏 bin 目录不存在: $GameBin"
}

foreach ($name in @("chusan_practice.dll", "chusan_practice.ini")) {
    $srcPath = Join-Path $src $name
    $dstPath = Join-Path $GameBin $name
    if ([System.IO.Path]::GetFullPath($srcPath) -ne [System.IO.Path]::GetFullPath($dstPath)) {
        Copy-Item -LiteralPath $srcPath -Destination $dstPath -Force
    }
}
Write-Output "已复制 chusan_practice.dll + chusan_practice.ini 到 $GameBin"

if ($NoEditStartBat) {
    Write-Output "已跳过 start.bat 修改。请手动在每个 inject_x86.exe 行的 chusanApp.exe 前加入 -k chusan_practice.dll"
    exit 0
}

$bat = Join-Path $GameBin "start.bat"
if (-not (Test-Path -LiteralPath $bat -PathType Leaf)) {
    throw "未找到 start.bat: $bat"
}

$content = Get-Content -LiteralPath $bat -Raw
if ($content -match "chusan_practice\.dll") {
    Write-Output "start.bat 已包含 chusan_practice.dll，无需修改"
    exit 0
}

$bak = "$bat.bak"
if (-not (Test-Path -LiteralPath $bak)) {
    Copy-Item -LiteralPath $bat -Destination $bak -Force
    Write-Output "已备份 start.bat -> start.bat.bak"
}

# 用 Latin1 按字节读写，避免改变文件原有编码（start.bat 可能是 ANSI/GBK）
$latin1 = [System.Text.Encoding]::GetEncoding(28591)
$text = [System.IO.File]::ReadAllText($bat, $latin1)
$newText = [regex]::Replace($text, '(?m)^.*inject_x86\.exe.*chusanApp\.exe.*$', {
    param($m)
    if ($m.Value -match "chusan_practice\.dll") { return $m.Value }
    return [regex]::Replace($m.Value, '(\s+)(chusanApp\.exe)', '${1}-k chusan_practice.dll ${2}')
})
if ($newText -ne $text) {
    [System.IO.File]::WriteAllText($bat, $newText, $latin1)
    Write-Output "start.bat 已修改：在 inject_x86.exe 行加入 -k chusan_practice.dll（原文件备份为 start.bat.bak）"
} else {
    Write-Output "start.bat 无需修改或未找到合适的 inject_x86 行，请手动在每个 inject_x86.exe 行的 chusanApp.exe 前加入 -k chusan_practice.dll"
}
