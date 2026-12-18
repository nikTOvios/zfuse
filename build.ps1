<#
.SYNOPSIS
    构建 zfuse 并打成可分发的 zip（编译 → 自检 → 回归 → 打包 → 解包复核）。

.EXAMPLE
    .\build.ps1
.EXAMPLE
    .\build.ps1 -Version v1.6.1 -SkipGui
#>
[CmdletBinding()]
param(
    [string]$Version = 'v1.6.0',
    [switch]$SkipGui,
    [switch]$SkipTests
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
Set-Location $root
$envSave = @{ ZFUSE_BIN = $env:ZFUSE_BIN; ZFUSE_PASS = $env:ZFUSE_PASS; ZFUSE_KDF_ITERS = $env:ZFUSE_KDF_ITERS; ZFUSE_BWT_LOG = $env:ZFUSE_BWT_LOG }
$env:ZFUSE_BIN = $null; $env:ZFUSE_PASS = $null; $env:ZFUSE_KDF_ITERS = $null; $env:ZFUSE_BWT_LOG = $null

function Say($msg) { Write-Host $msg }
function Restore-Env {
    $env:ZFUSE_BIN = $envSave.ZFUSE_BIN; $env:ZFUSE_PASS = $envSave.ZFUSE_PASS
    $env:ZFUSE_KDF_ITERS = $envSave.ZFUSE_KDF_ITERS; $env:ZFUSE_BWT_LOG = $envSave.ZFUSE_BWT_LOG
}

try {
# ---------- 1. 编译 + 模块自检 ----------
Say "[1/6] 编译 zfuse-core / zfuse-pack"
New-Item -ItemType Directory -Force -Path 'build' | Out-Null

& gcc -O3 -Wall -Wextra -fstack-protector-strong '-Wl,--dynamicbase' '-Wl,--nxcompat' '-Wl,--high-entropy-va' -I 'src' -o 'build/zfuse-core.exe' 'src/zfuse-core.c' 'src/zfuse-bwt.c' 'src/zfuse-crypto.c' -lshell32 -lbcrypt
if ($LASTEXITCODE -ne 0) { throw 'zfuse-core 编译失败' }

& gcc -O3 -Wall -Wextra -fstack-protector-strong '-Wl,--dynamicbase' '-Wl,--nxcompat' '-Wl,--high-entropy-va' -o 'build/zfuse-pack.exe' 'src/zfuse-pack.c' 'src/zfuse-crypto.c' -lshell32 -lbcrypt
if ($LASTEXITCODE -ne 0) { throw 'zfuse-pack 编译失败' }

Say '    Python 语法检查'
& python -m py_compile 'gui/zfuse_gui.py' 'regress.py' 'bench_verify.py' 'bench_ab.py' 'bench_silesia.py' 'zfuse_manifest.py'
if ($LASTEXITCODE -ne 0) { throw 'Python 语法检查失败' }

Say '    加密模块自检（FIPS-197 / RFC 4231 / PBKDF2 向量）'
& gcc -O2 -Wall -Wextra -DZFUSE_CRYPTO_TEST -I 'src' -o 'build/zcrypto-selftest.exe' 'src/zfuse-crypto.c' -lbcrypt
if ($LASTEXITCODE -ne 0) { throw '加密自检编译失败' }
& 'build/zcrypto-selftest.exe' > 'build/zcrypto-selftest.log'
if ($LASTEXITCODE -ne 0) { throw '加密自检失败' }

Say '    BWT 模块自测（SA-IS 对照 / 往返矩阵 / 截断拒绝 / 16MiB 边界）'
& gcc -std=gnu11 -O3 -DZBWT_TEST -o 'build/bwt_test.exe' 'src/zfuse-bwt.c'
if ($LASTEXITCODE -ne 0) { throw 'BWT 自测编译失败' }
& 'build/bwt_test.exe' > 'build/bwt_test.log'
if ($LASTEXITCODE -ne 0) { throw 'BWT 自测失败' }

# ---------- 2. 冻结图形界面 ----------
$guiExe = $null
if (-not $SkipGui) {
    Say "[2/6] 冻结图形界面（PyInstaller）"
    $pyi = @('--noconfirm', '--onefile', '--windowed', '--name', 'zfuse-gui',
             '--distpath', 'build/gui', '--workpath', 'build/gui-work', '--specpath', 'build/gui',
             'gui/zfuse_gui.py')
    & python -m PyInstaller @pyi
    if ($LASTEXITCODE -ne 0) { throw 'PyInstaller 失败' }
    $guiExe = (Resolve-Path 'build/gui/zfuse-gui.exe').Path
} else {
    Say "[2/6] 跳过图形界面冻结"
}

# ---------- 3. 组装 ----------
Say "[3/6] 组装 dist/zfuse-win64-$Version"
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
if ($SkipGui) {
    $readme = $readme -replace '(?m)^zfuse-gui\.exe.*\r?\n', ''
    $readme = $readme -replace '(?m)^zfuse_gui\.py.*\r?\n', ''
    $readme = [regex]::Replace($readme, '(?s)自检\r?\n─+\r?\n.*?(?=注意)', "自检$($nl)────────────────────────────────────────$($nl)本包未包含图形界面。$($nl)$($nl)")
}
if ($SkipTests) {
    $readme += "$($nl)本包为未验证开发构建：构建时跳过了回归套件。$($nl)"
}
[System.IO.File]::WriteAllText((Join-Path $stage 'README.txt'), $readme, [System.Text.UTF8Encoding]::new($false))

# ---------- 4. 自检 ----------
Say "[4/6] 自检"
if ($guiExe) {
    $selftest = Join-Path $stage 'zfuse-gui.exe'
    $p = Start-Process -FilePath $selftest -ArgumentList '--selftest' -Wait -PassThru -WindowStyle Hidden
    $report = Join-Path $stage 'zfuse-gui-selftest.txt'
    if (Test-Path $report) {
        Get-Content $report -Encoding UTF8 | ForEach-Object { Say "    $_" }
        Remove-Item $report
    }
    if ($p.ExitCode -ne 0) { throw '图形界面自检失败：找不到包内引擎或归档分派/往返断言未通过' }
} else {
    Say '    （无图形界面，跳过）'
}

if (-not $SkipTests) {
    Say '    跑回归套件'
    & python 'regress.py' (Join-Path $stage 'zfuse-core.exe') 'build/rt-dist' (Join-Path $stage 'zfuse-pack.exe')
    if ($LASTEXITCODE -ne 0) { throw 'regress.py 未全绿' }
} else {
    Say '    （跳过回归套件，产物会标记为未验证开发构建）'
}

# ---------- 5. 校验和 + 打包 ----------
Say "[5/6] 写校验和并打包"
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
[System.IO.File]::WriteAllText("$zip.sha256", "$zipHash  zfuse-win64-$Version.zip$nl", [System.Text.UTF8Encoding]::new($false))

# ---------- 6. 解开最终 ZIP 再复核（确保发布物自身可用） ----------
Say "[6/6] 解开最终 ZIP 复核"
$zk = Join-Path $root 'build/zip-check'
$rtz = Join-Path $root 'build/rt-zip'
if (Test-Path $zk) { Remove-Item -Recurse -Force $zk }
if (Test-Path $rtz) { Remove-Item -Recurse -Force $rtz }
Expand-Archive -Path $zip -DestinationPath $zk -Force
$bad = 0
foreach ($ln in (Get-Content (Join-Path $zk 'SHA256SUMS.txt') -Encoding UTF8)) {
    if (-not $ln.Trim()) { continue }
    $parts = $ln -split '  ', 2
    $h = $parts[0]; $n = $parts[1]
    $got = (Get-FileHash (Join-Path $zk $n) -Algorithm SHA256).Hash.ToLower()
    if ($got -ne $h) { $bad++ }
}
if ($bad -ne 0) { throw 'ZIP 内文件与 SHA256SUMS.txt 不一致' }
if (Test-Path (Join-Path $zk 'zfuse-gui.exe')) {
    $p2 = Start-Process -FilePath (Join-Path $zk 'zfuse-gui.exe') -ArgumentList '--selftest' -Wait -PassThru -WindowStyle Hidden
    $report2 = Join-Path $zk 'zfuse-gui-selftest.txt'
    if (Test-Path $report2) { Remove-Item $report2 }
    if ($p2.ExitCode -ne 0) { throw '解开 ZIP 后的界面自检失败' }
}
if (-not $SkipTests) {
    & python 'regress.py' (Join-Path $zk 'zfuse-core.exe') 'build/rt-zip' (Join-Path $zk 'zfuse-pack.exe') | Out-Null
    if ($LASTEXITCODE -ne 0) { throw '解开 ZIP 后的回归失败' }
}
Remove-Item -Recurse -Force $zk, $rtz

Say ''
Say "完成：$zip"
Say "大小：$zipSize 字节"
Say "SHA256：$zipHash"
Say "摘要文件：$zip.sha256"
} finally {
    Restore-Env
}
