param(
    [string]$DepsDirectory = "$PSScriptRoot/../deps"
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

# Match the dependency pins in Clockwork c5e5a9a6362c35512823884753d2d5284af204fa.
# glslang, SPIR-V, Vulkan-Headers and VMA have separate hashes in the CMake files.
$sdkVersion = '1.4.357.0'
$sdlVersion = '2.32.10'
New-Item -ItemType Directory -Force $DepsDirectory | Out-Null
$dependencyRoot = (Resolve-Path $DepsDirectory).Path
$vulkanRoot = Join-Path $dependencyRoot "VulkanSDK-$sdkVersion"
$sdlRoot = Join-Path $dependencyRoot "SDL2-Vulkan-$sdlVersion"

function Get-CheckedDownload {
    param([string]$Url, [string]$Destination, [string]$Sha256)
    if (Test-Path $Destination) {
        if ((Get-FileHash $Destination -Algorithm SHA256).Hash -eq $Sha256) {
            return
        }
        Remove-Item $Destination
    }
    & curl.exe --fail --location --retry 3 --output $Destination $Url
    if ($LASTEXITCODE) { throw "Download failed: $Url" }
    if ((Get-FileHash $Destination -Algorithm SHA256).Hash -ne $Sha256) {
        throw "SHA256 mismatch: $Destination"
    }
}

$sdkName = "vulkansdk-windows-X64-$sdkVersion.exe"
$runtimeName = "VulkanRT-X64-$sdkVersion-Components.zip"
$sdkArchive = Join-Path $dependencyRoot $sdkName
$runtimeArchive = Join-Path $dependencyRoot $runtimeName
$sdlArchive = Join-Path $dependencyRoot "SDL2-release-$sdlVersion.tar.gz"
Get-CheckedDownload "https://sdk.lunarg.com/sdk/download/$sdkVersion/windows/$sdkName" $sdkArchive `
    '81f474711e9042f4cd22b31b2f7a8870db2e428b21586fb43dd80150be97310d'
Get-CheckedDownload "https://sdk.lunarg.com/sdk/download/$sdkVersion/windows/$runtimeName" $runtimeArchive `
    'a14672efed15aafc7f5a16572d35cd3a3416eadf670aeee3cdf50ee32d5fbf83'
Get-CheckedDownload "https://codeload.github.com/libsdl-org/SDL/tar.gz/refs/tags/release-$sdlVersion" $sdlArchive `
    '03f9d7c191a837525c9cda6406af2f2e48be02b5e7eb03d949cc9f1e9ca41c8b'

& python "$PSScriptRoot/extract_vulkan_sdk.py" --sdk $sdkArchive --runtime $runtimeArchive --output $vulkanRoot
if ($LASTEXITCODE) { throw 'Vulkan SDK/runtime extraction failed' }

$sdlSource = Join-Path $dependencyRoot "SDL-release-$sdlVersion"
if (-not (Test-Path "$sdlSource/CMakeLists.txt")) {
    & tar.exe -xzf $sdlArchive -C $dependencyRoot
    if ($LASTEXITCODE) { throw 'SDL source extraction failed' }
}
$sdlBuild = Join-Path $dependencyRoot "SDL2-Vulkan-build-$sdlVersion"
& cmake -S $sdlSource -B $sdlBuild -G Ninja `
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$sdlRoot" `
    -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreadedDLL `
    -DSDL_INSTALL_CMAKEDIR=lib/cmake/SDL2 `
    -DSDL_SHARED=ON -DSDL_STATIC=OFF -DSDL_TEST=OFF -DSDL_TESTS=OFF -DSDL_VULKAN=ON
if ($LASTEXITCODE) { throw 'Vulkan-enabled SDL configure failed' }
& cmake --build $sdlBuild --target install --parallel
if ($LASTEXITCODE) { throw 'Vulkan-enabled SDL build failed' }
New-Item -ItemType Directory -Force "$sdlRoot/share/licenses/SDL2" | Out-Null
Copy-Item "$sdlSource/LICENSE.txt" "$sdlRoot/share/licenses/SDL2/SDL2-License.txt"

$requiredFiles = @(
    "$vulkanRoot/lib/vulkan-1.lib",
    "$vulkanRoot/bin/vulkan-1.dll",
    "$sdlRoot/bin/SDL2.dll",
    "$sdlRoot/lib/cmake/SDL2/SDL2Config.cmake"
)
foreach ($path in $requiredFiles) {
    if (-not (Test-Path $path -PathType Leaf)) { throw "Missing Vulkan build dependency: $path" }
}
$sdlCache = Get-Content "$sdlBuild/CMakeCache.txt" -Raw
if ($sdlCache -notmatch '(?m)^SDL_VULKAN:BOOL=ON\r?$') { throw 'SDL was not configured with Vulkan support' }

if ($env:GITHUB_ENV) {
    "OPENMW_VULKAN_ROOT=$vulkanRoot" >> $env:GITHUB_ENV
    "OPENMW_VULKAN_LIBRARY=$vulkanRoot/lib/vulkan-1.lib" >> $env:GITHUB_ENV
    "OPENMW_VULKAN_SDL_ROOT=$sdlRoot" >> $env:GITHUB_ENV
    "OPENMW_VULKAN_SDL_DIR=$sdlRoot/lib/cmake/SDL2" >> $env:GITHUB_ENV
}
Write-Host "Vulkan loader/import library ready: $vulkanRoot"
Write-Host "Vulkan-enabled SDL ready: $sdlRoot"
