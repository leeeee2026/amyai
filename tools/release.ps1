# ---------------------------------------------------------------------------
# 编译 → 生成版本号 → 把固件和清单丢到升级服务器目录
#
# 用法（在普通 PowerShell 里跑）：
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\release.ps1
#
# 产物：
#   E:\work\amyai_music\fw\amyai.bin        固件
#   E:\work\amyai_music\fw\manifest.json    版本清单（网页 OTA 读它）
#
# 版本号来自 CMakeLists.txt（1.0.<git 提交数>），从 build/project_description.json 读，
# 保证和固件里 esp_app_get_description()->version 完全一致。
# ---------------------------------------------------------------------------
param(
    [string]$ServeDir = 'E:\work\amyai_music\fw',
    [string]$BaseUrl  = 'http://192.168.5.6:8000/fw'
)

$ErrorActionPreference = 'Stop'
$env:PYTHONUTF8 = '1'

# 1) 编译
& { . 'C:\Espressif\tools\Microsoft.051e4c4.PowerShell_profile.ps1' }
Set-Location 'E:\work\amyai'

# 测试构建号 +1（版本号第四位）：每次发布都不同，OTA 才会认新版本
$buildNoFile = 'E:\work\amyai\.build_no'
$buildNo = 0
if (Test-Path $buildNoFile) {
    $raw = (Get-Content $buildNoFile -Raw).Trim()
    if ($raw -match '^\d+$') { $buildNo = [int]$raw }
}
$buildNo++
[System.IO.File]::WriteAllText($buildNoFile, "$buildNo", (New-Object System.Text.UTF8Encoding($false)))
Write-Output "BUILD_NO=$buildNo"

# 版本号是 1.0.<git 提交数>.<构建号>，CMake 会缓存它；每次发布前强制重新配置
idf.py reconfigure
if ($LASTEXITCODE -ne 0) {
    Write-Output 'RECONFIGURE_FAILED'
    exit 1
}
idf.py build
if ($LASTEXITCODE -ne 0) {
    Write-Output 'BUILD_FAILED'
    exit 1
}

# 2) 读版本号（和固件内一致）
$desc = Get-Content 'build\project_description.json' -Raw -Encoding UTF8 | ConvertFrom-Json
$ver  = $desc.project_version
if (-not $ver) { Write-Output 'NO_VERSION'; exit 1 }

# 3) 拷固件 + 算摘要
New-Item -ItemType Directory -Force -Path $ServeDir | Out-Null
$dst = Join-Path $ServeDir 'amyai.bin'
Copy-Item 'build\amyai.bin' $dst -Force
$size = (Get-Item $dst).Length
$sha  = (Get-FileHash $dst -Algorithm SHA256).Hash.ToLower()

# 3.5) 音量素材（storage 分区资源包，OTA 一起更新）
$assetSrc = 'E:\work\amyai\tools\volume_prompts.bin'
$assetDst = Join-Path $ServeDir 'volume_prompts.bin'
Copy-Item $assetSrc $assetDst -Force
$assetSize = (Get-Item $assetDst).Length
$assetSha  = (Get-FileHash $assetDst -Algorithm SHA256).Hash.ToLower()
$fb = [System.IO.File]::ReadAllBytes($assetDst)
$assetVer = [BitConverter]::ToUInt32($fb, 16)
Write-Output "ASSET version=$assetVer size=$assetSize"

# 4) 写清单
$manifest = [ordered]@{
    version = $ver
    url     = "$BaseUrl/amyai.bin"
    size    = $size
    sha256  = $sha
    asset_version = $assetVer
    asset_url     = "$BaseUrl/volume_prompts.bin"
    asset_size    = $assetSize
    asset_sha256  = $assetSha
    built   = (Get-Date -Format 'yyyy-MM-dd HH:mm:ss')
}
$json = $manifest | ConvertTo-Json
[System.IO.File]::WriteAllText((Join-Path $ServeDir 'manifest.json'), $json, (New-Object System.Text.UTF8Encoding($false)))

Write-Output "RELEASE_OK version=$ver size=$size"
Write-Output ($json)
