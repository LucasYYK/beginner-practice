# 一键编译：图标资源 -> 可执行文件
# 需要 MinGW-w64（g++ / windres 在 PATH 里）
#   .\build.ps1              编译图形界面版（默认，-mwindows）
#   .\build.ps1 -Target cli  编译命令行版
param(
    [string]$Gxx = 'g++',
    [string]$Windres = 'windres',
    [ValidateSet('gui', 'cli')]
    [string]$Target = 'gui'
)

$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
Set-Location -LiteralPath $here

$src = if ($Target -eq 'gui') { 'gui_main.cpp' } else { 'main.cpp' }
$outName = if ($Target -eq 'gui') { 'practice-gui.exe' } else { 'practice.exe' }

$files = @($src)
if (Test-Path -LiteralPath 'app.rc') {
    & $Windres app.rc -o app_res.o
    if ($LASTEXITCODE -ne 0) { throw 'windres 失败' }
    $files += 'app_res.o'
}

# -O0：内存紧张的机器也能编过；机器够用可以自己改成 -O2
$gxxArgs = @('-std=c++17', '-O0', '-static',
             '-finput-charset=UTF-8', '-fexec-charset=UTF-8',
             '-Wall', '-Wextra')
if ($Target -eq 'gui') {
    # -mwindows：不要控制台黑框；-municode：让 wWinMain 成为入口；UNICODE：控件全部走宽字符
    $gxxArgs += @('-mwindows', '-municode', '-DUNICODE', '-D_UNICODE')
}
$gxxArgs += $files
$gxxArgs += @('-o', $outName, '-lwinhttp', '-lgdi32', '-luser32')

Write-Host "编译：$Gxx $($gxxArgs -join ' ')" -ForegroundColor Cyan
& $Gxx @gxxArgs
if ($LASTEXITCODE -ne 0) { throw "编译失败（exit=$LASTEXITCODE）" }

$size = (Get-Item -LiteralPath $outName).Length
Write-Host ("完成：{0}（{1:N0} 字节）" -f $outName, $size) -ForegroundColor Green