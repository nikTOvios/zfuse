<#
.SYNOPSIS
    构建 zfuse 并打成可分发的 zip。

.EXAMPLE
    .\build.ps1
.EXAMPLE
    .\build.ps1 -Version v1.3.1 -SkipGui
#>
[CmdletBinding()]
param(
    [string]$Version = 'v1.3.0',
    [switch]$SkipGui,
    [switch]$SkipTests
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
Set-Location $root

function Say($msg) { Write-Host $msg }

# ---------- 1. 编译 ----------
Say "[1/5] 编译 zfuse-core / zfuse-pack"
New-Item -ItemType Directory -Force -Path 'build' | Out-Null

& gcc -O3 -Wall -Wextra -I 'src' -o 'build/zfuse-core.exe' 'src/zfuse-core.c' 'src/zfuse-bwt.c' -lshell32
if ($LASTEXITCODE -ne 0) { throw 'zfuse-core 编译失败' }

& gcc -O3 -Wall -Wextra -o 'build/zfuse-pack.exe' 'src/zfuse-pack.c' -lshell32
if ($LASTEXITCODE -ne 0) { throw 'zfuse-pack 编译失败' }

# ---------- 2. 冻结图形界面 ----------
$guiExe = $null
if (-not $SkipGui) {
    Say "[2/5] 冻结图形界面（PyInstaller）"
    $pyi = @('--noconfirm', '--onefile', '--windowed', '--name', 'zfuse-gui',
             '--distpath', 'build/gui', '--workpath', 'build/gui-work', '--specpath', 'build/gui',
             'gui/zfuse_gui.py')
    & python -m PyInstaller @pyi
    if ($LASTEXITCODE -ne 0) { throw 'PyInstaller 失败' }
    $guiExe = (Resolve-Path 'build/gui/zfuse-gui.exe').Path
} else {
    Say "[2/5] 跳过图形界面冻结"
}

# ---------- 3. 组装 ----------
Say "[3/5] 组装 dist/zfuse-win64-$Version"
# .NET 文件 API 用的是进程工作目录，不跟 PowerShell 的 Set-Location 走，所以这里一律给绝对路径
$distRoot = Join-Path $root 'dist'
New-Item -ItemType Directory -Force -Path $distRoot | Out-Null
$stage = Join-Path $distRoot "zfuse-win64-$Version"
if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
New-Item -ItemType Directory -Force -Path $stage | Out-Null
$stage = (Resolve-Path $stage).Path

Copy-Item 'build/zfuse-core.exe' $stage
Copy-Item 'build/zfuse-pack.exe' $stage
Copy-Item 'LICENSE' $stage
Copy-Item 'gui/zfuse_gui.py' (Join-Path $stage 'zfuse_gui.py')
if ($guiExe) { Copy-Item $guiExe (Join-Path $stage 'zfuse-gui.exe') }

$nl = [char]10
$readme = (Get-Content 'packaging/README.txt' -Raw -Encoding UTF8).Replace('{{VERSION}}', $Version)
[System.IO.File]::WriteAllText((Join-Path $stage 'README.txt'), $readme, [System.Text.UTF8Encoding]::new($false))

# ---------- 4. 自检 ----------
Say "[4/5] 自检"
if ($guiExe) {
    $selftest = Join-Path $stage 'zfuse-gui.exe'
    $p = Start-Process -FilePath $selftest -ArgumentList '--selftest' -Wait -PassThru -WindowStyle Hidden
    $report = Join-Path $stage 'zfuse-gui-selftest.txt'
    if (Test-Path $report) {
        Get-Content $report -Encoding UTF8 | ForEach-Object { Say "    $_" }
        Remove-Item $report
    }
    if ($p.ExitCode -ne 0) { throw '图形界面自检失败：找不到 zfuse-core.exe / zfuse-pack.exe' }
} else {
    Say '    （无图形界面，跳过）'
}

if (-not $SkipTests) {
    Say '    跑回归套件'
    & python 'regress.py' (Join-Path $stage 'zfuse-core.exe') 'build/rt-dist' (Join-Path $stage 'zfuse-pack.exe')
    if ($LASTEXITCODE -ne 0) { throw 'regress.py 未全绿' }
} else {
    Say '    （跳过回归套件）'
}

# ---------- 5. 校验和 + 打包 ----------
Say "[5/5] 写校验和并打包"
$lines = Get-ChildItem -File $stage | Sort-Object Name | ForEach-Object {
    $h = (Get-FileHash $_.FullName -Algorithm SHA256).Hash.ToLower()
    "$h  $($_.Name)"
}
[System.IO.File]::WriteAllText((Join-Path $stage 'SHA256SUMS.txt'),
    (($lines -join $nl) + $nl), [System.Text.UTF8Encoding]::new($false))

Add-Type -AssemblyName System.IO.Compression.FileSystem
$zip = Join-Path $distRoot "zfuse-win64-$Version.zip"
if (Test-Path $zip) { Remove-Item -Force $zip }
[System.IO.Compression.ZipFile]::CreateFromDirectory($stage, $zip)

$zipHash = (Get-FileHash $zip -Algorithm SHA256).Hash.ToLower()
$zipSize = (Get-Item $zip).Length
Say ''
Say "完成：$zip"
Say "大小：$zipSize 字节"
Say "SHA256：$zipHash"
