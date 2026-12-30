# gen_cjk_font.ps1 — 生成 CC 会话名中文字库 font_cjk14（14px / 2bpp / 微软雅黑）
#
# 字符集来自 pcdash-server\config\cjk14_charset.txt（服务端过滤会话名用同一份）。
# 字符集变化时：先运行 build_charset.py，再运行本脚本，然后重新编译固件。
# 依赖：Node.js（npx 自动拉取 lv_font_conv@1.5.3，与 SquareLine 生成器一致）
param(
    [int]$Size = 14,
    [int]$Bpp  = 2
)
$ErrorActionPreference = 'Stop'
$root    = Resolve-Path (Join-Path $PSScriptRoot '..\..')
$charset = Join-Path $root 'pcdash-server\config\cjk14_charset.txt'
$ttf     = Join-Path $root 'PCDash\SquareLineStudioProje\assets\fonts\MicrosoftYaHei.ttf'
$out     = Join-Path $root 'PCDash\font_cjk14.c'

# 只去掉换行，不能 Trim()：字符集第一个字符就是空格 U+0020
$symbols = [IO.File]::ReadAllText($charset, [Text.Encoding]::UTF8).TrimEnd("`r", "`n")
Write-Host "字符数: $($symbols.Length)  字号: ${Size}px  bpp: $Bpp"

# 生成到临时文件，成功后再覆盖，避免失败时留下半截文件
$tmp = Join-Path ([IO.Path]::GetTempPath()) 'font_cjk14.c'
npx --yes --registry https://registry.npmmirror.com lv_font_conv@1.5.3 `
    --bpp $Bpp --size $Size --font $ttf --symbols $symbols `
    --format lvgl --no-compress --no-prefilter `
    --lv-include lvgl.h --lv-font-name font_cjk14 -o $tmp
if ($LASTEXITCODE -ne 0) { throw "lv_font_conv 失败: $LASTEXITCODE" }

Copy-Item $tmp $out -Force
Write-Host ("已生成 {0}（{1:N0} KB）" -f $out, ((Get-Item $out).Length / 1KB))
