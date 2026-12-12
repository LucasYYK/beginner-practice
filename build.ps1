# 一键编译：生成图标资源 -> 编译 practice.exe
# 需要 MinGW-w64（g++ / windres 在 PATH 里）
param(
    [string]$Gxx = 'g++',
    [string]$Windres = 'windres',
    [string]$Out = 'practice.exe'
)

$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
Set-Location -LiteralPath $here

if (Test-Path -LiteralPath 'app.rc') {
    & $Windres app.rc -o app_res.o
    if ($LASTEXITCODE -ne 0) { throw 'windres 失败' }
    $extra = @('main.cpp', 'app_res.o')
} else {
    $extra = @('main.cpp')
}

# -O0 是为了在内存紧张的机器上也能编译；机器够用可以自己改成 -O2
$args = @('-std=c++17', '-O0', '-static',
          '-finput-charset=UTF-8', '-fexec-charset=UTF-8',
          '-Wall', '-Wextra') + $extra + @('-o', $Out, '-lwinhttp')

Write-Host "编译：$Gxx $($args -join ' ')" -ForegroundColor Cyan
& $Gxx @args
if ($LASTEXITCODE -ne 0) { throw "编译失败（exit=$LASTEXITCODE）" }

$size = (Get-Item -LiteralPath $Out).Length
Write-Host ("完成：{0}（{1:N0} 字节）" -f $Out, $size) -ForegroundColor Green