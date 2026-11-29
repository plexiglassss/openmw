param([Parameter(Mandatory)][string]$Root)
$ErrorActionPreference = 'Stop'
$rootPath = [System.IO.Path]::GetFullPath($Root)
$lock = Get-Content -Raw (Join-Path $PSScriptRoot 'dependency-lock.json') | ConvertFrom-Json
$downloads = Join-Path $rootPath 'downloads'
$source = Join-Path $rootPath 'source'
$prefix = Join-Path $rootPath 'vulkan'
New-Item -ItemType Directory -Force $downloads, $source, $prefix | Out-Null

function Get-VerifiedArchive([string]$Url, [string]$Path, [string]$Algorithm, [string]$Hash, [bool]$Asset = $false) {
    if (Test-Path -LiteralPath $Path) {
        if ((Get-FileHash -LiteralPath $Path -Algorithm $Algorithm).Hash.ToLowerInvariant() -eq $Hash) { return }
        Remove-Item -LiteralPath $Path -Force
    }
    $arguments = @('--fail', '--retry', '3', '--connect-timeout', '20', '--max-time', '600', '-L', '-o', $Path)
    if ($Asset) {
        $arguments += @('-H', 'Accept: application/octet-stream', '-H', "Authorization: Bearer $env:OPENMW_RELEASE_TOKEN")
    }
    & curl.exe @arguments $Url
    if ($LASTEXITCODE) { throw "Download failed: $Url" }
    if ((Get-FileHash -LiteralPath $Path -Algorithm $Algorithm).Hash.ToLowerInvariant() -ne $Hash) {
        throw "Verified dependency archive digest mismatch: $Path"
    }
}

$manifest = Join-Path $downloads 'openmw-dependency-manifest.txt'
& curl.exe --fail --retry 3 --connect-timeout 20 --max-time 120 -L -o $manifest $lock.openmw.manifest_url
if ($LASTEXITCODE) { throw 'Official OpenMW dependency manifest download failed' }
$lines = Get-Content -LiteralPath $manifest
$parts = -split $lines[1]
if ($lines[0] -ne $lock.openmw.release_url -or $parts.Count -ne 2 -or
    $parts[0].ToLowerInvariant() -ne $lock.openmw.sha512 -or $parts[1] -ne $lock.openmw.archive) {
    throw 'OpenMW dependency manifest no longer identifies the exact accepted 2026-10-10 archive'
}
$archive = Join-Path $downloads $lock.openmw.archive
Get-VerifiedArchive $lock.openmw.asset_url $archive 'SHA512' $lock.openmw.sha512 $true
$vcpkg = Join-Path $rootPath 'vcpkg'
& 7z x -y "-o$vcpkg" $archive
if ($LASTEXITCODE) { throw 'OpenMW dependency extraction failed' }

$sources = @{}
foreach ($item in $lock.khronos) {
    $archive = Join-Path $downloads "$($item.repository)-$($item.commit).tar.gz"
    Get-VerifiedArchive $item.url $archive 'SHA256' $item.sha256
    & tar -xzf $archive -C $source
    if ($LASTEXITCODE) { throw "Source archive extraction failed: $($item.repository)" }
    $sources[$item.repository] = Join-Path $source "$($item.repository)-$($item.commit)"
}

& cmake -S $sources['Vulkan-Headers'] -B "$rootPath/headers-build" -G Ninja `
    -D CMAKE_BUILD_TYPE=Release -D "CMAKE_INSTALL_PREFIX=$prefix" `
    -D VULKAN_HEADERS_ENABLE_TESTS=OFF -D VULKAN_HEADERS_ENABLE_MODULE=OFF -D VULKAN_HEADERS_ENABLE_INSTALL=ON
if ($LASTEXITCODE) { throw 'Pinned Vulkan-Headers configuration failed' }
& cmake --install "$rootPath/headers-build"
if ($LASTEXITCODE) { throw 'Pinned Vulkan-Headers installation failed' }
& cmake -S $sources['Vulkan-Loader'] -B "$rootPath/loader-build" -G Ninja `
    -D CMAKE_BUILD_TYPE=Release -D "CMAKE_PREFIX_PATH=$prefix" -D "CMAKE_INSTALL_PREFIX=$prefix" `
    -D BUILD_TESTS=OFF -D BUILD_WERROR=OFF -D LOADER_CODEGEN=OFF -D UPDATE_DEPS=OFF
if ($LASTEXITCODE) { throw 'Pinned Vulkan-Loader configuration failed' }
& cmake --build "$rootPath/loader-build" --parallel 2
if ($LASTEXITCODE) { throw 'Pinned Vulkan-Loader compilation failed' }
& cmake --install "$rootPath/loader-build"
if ($LASTEXITCODE) { throw 'Pinned Vulkan-Loader installation failed' }
foreach ($required in @('include/vulkan/vulkan.h', 'lib/vulkan-1.lib', 'bin/vulkan-1.dll')) {
    if (-not (Test-Path -LiteralPath (Join-Path $prefix $required) -PathType Leaf)) {
        throw "The built Vulkan runtime is incomplete: $required"
    }
}
$receipt = @{ result = 'PASS'; dependencies = $lock; loader_sha256 = (Get-FileHash "$prefix/bin/vulkan-1.dll" -Algorithm SHA256).Hash.ToLowerInvariant() }
$receipt | ConvertTo-Json -Depth 10 | Set-Content -Encoding utf8 (Join-Path $rootPath 'dependency-receipt.json')
if ($env:GITHUB_ENV) {
    "PREVIEW_VCPKG=$vcpkg" | Add-Content $env:GITHUB_ENV
    "PREVIEW_VULKAN=$prefix" | Add-Content $env:GITHUB_ENV
}
