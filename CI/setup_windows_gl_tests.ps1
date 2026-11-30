param(
    [ValidateSet('Stage', 'Clear')][string]$Action = 'Stage',
    [string]$BuildDirectory = "$PSScriptRoot/../build",
    [string]$DepsDirectory = "$PSScriptRoot/../deps"
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$build = (Resolve-Path -LiteralPath $BuildDirectory).Path
$receiptPath = Join-Path $build 'windows-gl-test-runtime.json'
$expected = [ordered]@{
    'opengl32.dll' = '2ae2472a335b400bbc0d16b99981feacb3a7653eb4add6f694ac0e6d6351bbb3'
    'libgallium_wgl.dll' = '8f6a0670aaf73604ea0ad8241af583a4ebc21d8a0c112102fafe2bf7695ef6c4'
}

if ($Action -eq 'Clear') {
    # Never delete an existing application DLL merely because its name matches.
    $receipt = Get-Content -LiteralPath $receiptPath -Raw | ConvertFrom-Json
    if ($receipt.build -ne $build -or $receipt.state -ne 'staged') {
        throw 'The temporary OpenGL test runtime does not belong to this build'
    }
    foreach ($name in $expected.Keys) {
        $path = Join-Path $build $name
        if ((Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash -ne $expected[$name]) {
            throw "Temporary test DLL changed; refusing removal: $path"
        }
    }
    foreach ($name in $expected.Keys) { Remove-Item -LiteralPath (Join-Path $build $name) }
    $receipt.state = 'removed-before-packaging-or-after-tests'
    $receipt | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath $receiptPath -Encoding utf8
    Write-Host 'Removed the two verified test-only Mesa WGL files.'
    return
}

# Exact published x64 MSVC release; only its two WGL files enter the test folder.
$version = '26.3.1'
$archiveHash = '64e84cf13d67dd354640bf443ed0445e6a83afd06a5729f0750b3744d633b3f1'
$url = "https://github.com/pal1000/mesa-dist-win/releases/download/$version/mesa3d-$version-release-msvc.7z"
New-Item -ItemType Directory -Force $DepsDirectory | Out-Null
$deps = (Resolve-Path -LiteralPath $DepsDirectory).Path
$archive = Join-Path $deps "mesa3d-$version-release-msvc.7z"
if (-not (Test-Path -LiteralPath $archive)) {
    & curl.exe --fail --location --retry 3 --output $archive $url
    if ($LASTEXITCODE) { throw 'Mesa WGL test dependency download failed' }
}
if ((Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash -ne $archiveHash) {
    throw 'Mesa WGL test archive SHA256 mismatch'
}
$extracted = Join-Path $deps "mesa-wgl-tests-$version"
& 7z x $archive "-o$extracted" 'x64/opengl32.dll' 'x64/libgallium_wgl.dll' -y
if ($LASTEXITCODE) { throw 'Mesa WGL test dependency extraction failed' }
foreach ($name in $expected.Keys) {
    $source = Join-Path $extracted "x64/$name"
    if ((Get-FileHash -LiteralPath $source -Algorithm SHA256).Hash -ne $expected[$name]) {
        throw "Mesa WGL test DLL SHA256 mismatch: $source"
    }
    if (Test-Path -LiteralPath (Join-Path $build $name)) {
        throw "Refusing to overwrite an existing build DLL: $name"
    }
}
foreach ($name in $expected.Keys) {
    Copy-Item -LiteralPath (Join-Path $extracted "x64/$name") -Destination (Join-Path $build $name)
}
[ordered]@{
    state = 'staged'; build = $build; version = $version; source = $url
    archive_sha256 = $archiveHash; files = $expected
    scope = 'Temporary application-local WGL for native tests; never installed into the delivered engine.'
} | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath $receiptPath -Encoding utf8
Write-Host 'Staged hash-verified x64 Mesa WGL for native shader tests.'
