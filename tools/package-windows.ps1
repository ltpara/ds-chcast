# Assembles the single-file Windows installer dist/chast-<version>-setup.exe
# from an already built viewer tree, host binaries and the Go setup stub.
#
# Inputs (build them first):
#   cmake --build build --config Release --target chast-host chast-service
#   cd app; flutter build windows --release
#
# Usage:
#   powershell -ExecutionPolicy Bypass -File tools/package-windows.ps1 -Version 0.1.0
#   powershell ... -Version 0.1.0 -PublisherKey D:\keys\publisher.seed
#     (the host must be built with the matching
#      CHAST_PORTABLE_HELPER_RELEASE_PUBKEY/KEY_ID pair or the
#      CHAST_PORTABLE_HELPER_RELEASE_KEYS rotation set; use -BuildDir for a
#      non-default CMake build root. The same set is compiled into the
#      installer and the bundled chast-tunnel.exe update helper.)
#   powershell ... -Version 0.1.0 -AllowUnsignedInstaller
#     (development only: ordinary installs normally refuse to run without a
#      pinned publisher key and a signed manifest)
#
# The optional usbmmidd_v2 driver package (fixed hash, Amyuni redistribution
# permission required) is bundled only when it is present:
#   powershell ... -VirtualDisplayPackageDir <path-to-usbmmidd_v2>
# or when the repository already has drivers\usbmmidd_v2. Without it the
# installer still builds, but --virtual-display installs are rejected.

param(
    [string]$Version = "0.1.0",
    [string]$Configuration = "Release",
    [string]$OutDir = "dist",
    [string]$VirtualDisplayPackageDir = "",
    [string]$PublisherKey = "",
    [string]$SoftwareURL = "",
    [string]$BuildId = "",
    [string]$BuildDir = "",
    [switch]$AllowUnsignedInstaller
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot 'package-payload.ps1')
if ($PublisherKey -and $AllowUnsignedInstaller) {
    throw 'PublisherKey and AllowUnsignedInstaller are mutually exclusive; a signed build cannot permit unsigned installs'
}
if ($SoftwareURL -and -not $PublisherKey) {
    throw 'SoftwareURL requires PublisherKey; the hosted .pubsig is signed by the release key'
}
if ($Version -notmatch '^[0-9A-Za-z][0-9A-Za-z._-]*$') {
    throw 'version must contain only letters, numbers, dots, underscores and hyphens'
}
if ($Version.Length -gt 91) {
    throw 'version is too long for the installer sidecar file names (maximum 91 characters)'
}
$root = Split-Path -Parent $PSScriptRoot
$viewerDir = Join-Path $root "app\build\windows\x64\runner\Release"
$cmakeBuildDir = if ($BuildDir) {
    (Resolve-Path -LiteralPath $BuildDir).Path
} else {
    Join-Path $root "build"
}
$hostDir = Join-Path $cmakeBuildDir $Configuration
$serverDir = Join-Path $root "server"
$stage = Join-Path $root "build\package\chast-$Version-$([Guid]::NewGuid().ToString('N'))"
$zip = Join-Path $root "build\package\chast-$Version.zip"
$stub = Join-Path $root "build\package\chast-setup-$Version.exe"
$outRoot = if ([System.IO.Path]::IsPathRooted($OutDir)) {
    $OutDir
} else {
    Join-Path $root $OutDir
}
$out = Join-Path $outRoot "chast-$Version-setup.exe"
$embeddedPublisherKeys = @()

function Require-File([string]$Path, [string]$Hint) {
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) {
        throw "missing $Path; $Hint"
    }
}

function Get-CMakeCacheValue([string]$CachePath, [string]$Name) {
    if (-not (Test-Path -LiteralPath $CachePath -PathType Leaf)) {
        return $null
    }
    $prefix = "$Name" + ":"
    foreach ($line in Get-Content -LiteralPath $CachePath) {
        if ($line.StartsWith($prefix, [System.StringComparison]::Ordinal)) {
            $separator = $line.IndexOf('=')
            if ($separator -ge 0) { return $line.Substring($separator + 1) }
        }
    }
    return $null
}

function Get-PublisherKeyId([string]$PublicKey) {
    $base64 = $PublicKey.Replace('-', '+').Replace('_', '/')
    switch ($base64.Length % 4) {
        2 { $base64 += '==' }
        3 { $base64 += '=' }
    }
    $bytes = [System.Convert]::FromBase64String($base64)
    if ($bytes.Length -ne 32) {
        throw "publisher public key $PublicKey is not a 32-byte Ed25519 key"
    }
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        $hash = $sha.ComputeHash($bytes)
    }
    finally {
        $sha.Dispose()
    }
    return -join ($hash[0..7] | ForEach-Object { $_.ToString('x2') })
}

Require-File (Join-Path $viewerDir "chast_viewer.exe") "build the viewer with: cd app; flutter build windows --release"
Require-File (Join-Path $viewerDir "chast-tunnel.exe") "the viewer build ships the bundled tunnel agent"
Require-File (Join-Path $hostDir "chast-host.exe") "build the host with: cmake --build build --config $Configuration --target chast-host"
Require-File (Join-Path $hostDir "chast-service.exe") "build the service with: cmake --build build --config $Configuration --target chast-service"
Require-File (Join-Path $viewerDir "data\app.so") "the viewer release tree is incomplete"

Write-Host "staging chast $Version"
New-Item -ItemType Directory -Path $stage | Out-Null
Copy-PayloadFiles $viewerDir $stage $ViewerPayloadFiles
Copy-Item -LiteralPath (Join-Path $hostDir "chast-host.exe") -Destination $stage -Force
Copy-Item -LiteralPath (Join-Path $hostDir "chast-service.exe") -Destination $stage -Force
Copy-Item -LiteralPath (Join-Path $root "THIRD-PARTY-NOTICES.md") -Destination $stage -Force

# H01 trusts a project-owned Ed25519 manifest beside chast-host.exe. Package a
# manifest when the release key is available; otherwise H01 and ordinary
# installs both stay fail-closed.
$stagedHost = Join-Path $stage "chast-host.exe"
if ($PublisherKey) {
    $keyPath = (Resolve-Path -LiteralPath $PublisherKey).Path
    $cmakeCache = Join-Path $cmakeBuildDir "CMakeCache.txt"
    $configuredPublicKey = Get-CMakeCacheValue $cmakeCache "CHAST_PORTABLE_HELPER_RELEASE_PUBKEY"
    $configuredKeyId = Get-CMakeCacheValue $cmakeCache "CHAST_PORTABLE_HELPER_RELEASE_KEY_ID"
    $configuredKeySet = Get-CMakeCacheValue $cmakeCache "CHAST_PORTABLE_HELPER_RELEASE_KEYS"
    $configuredReleaseName = Get-CMakeCacheValue $cmakeCache "CHAST_PORTABLE_HELPER_RELEASE_NAME"
    $pinnedPublishers = @{}
    if ($configuredPublicKey -or $configuredKeyId) {
        if (-not $configuredPublicKey -or -not $configuredKeyId) {
            throw "host build sets only one of the release public key/key id; configure both"
        }
        if ((Get-PublisherKeyId $configuredPublicKey) -cne $configuredKeyId) {
            throw "host build release key id $configuredKeyId is not derived from its public key"
        }
        $pinnedPublishers[$configuredKeyId] = $configuredPublicKey
    }
    if ($configuredKeySet) {
        foreach ($entry in ($configuredKeySet -split '[,;]')) {
            if ($entry -notmatch '^([0-9a-f]{16}):([A-Za-z0-9_-]{43})$') {
                throw "host build has a malformed release key set entry: $entry"
            }
            $entryId = $Matches[1]
            $entryKey = $Matches[2]
            if ($pinnedPublishers.ContainsKey($entryId)) {
                throw "host build repeats release key id $entryId"
            }
            if ($pinnedPublishers.Values -contains $entryKey) {
                throw "host build repeats a release public key"
            }
            if ((Get-PublisherKeyId $entryKey) -cne $entryId) {
                throw "host build release key id $entryId is not derived from its public key"
            }
            $pinnedPublishers[$entryId] = $entryKey
        }
    }
    if ($pinnedPublishers.Count -eq 0) {
        throw "host build has no release public key/key id; configure $cmakeBuildDir with the same PublisherKey before building chast-host"
    }
    if ($pinnedPublishers.Count -gt 8) {
        throw "host build pins more than eight release keys"
    }
    if (-not $configuredReleaseName) { $configuredReleaseName = "chast-host.exe" }
    if (-not [string]::Equals($configuredReleaseName, "chast-host.exe", [System.StringComparison]::Ordinal)) {
        throw "host build records release name '$configuredReleaseName'; the installed helper must be chast-host.exe"
    }
    $publishArgs = @('run', './cmd/chast-publish', 'manifest',
        '-key', $keyPath,
        '-file', $stagedHost,
        '-version', $Version)
    if ($BuildId) { $publishArgs += @('-build-id', $BuildId) }
    Push-Location $serverDir
    try {
        $publishOutput = & go @publishArgs 2>&1
        $publishOutput | ForEach-Object { Write-Host $_ }
        if ($LASTEXITCODE -ne 0) { throw 'chast-publish manifest failed' }
    }
    finally {
        Pop-Location
    }
    $publishedPublicKey = $null
    $publishedKeyId = $null
    foreach ($line in $publishOutput) {
        $text = [string]$line
        $publicMatch = [regex]::Match($text, '^publisher public key: (.+)$')
        if ($publicMatch.Success) { $publishedPublicKey = $publicMatch.Groups[1].Value }
        $idMatch = [regex]::Match($text, '^publisher key id: (.+)$')
        if ($idMatch.Success) { $publishedKeyId = $idMatch.Groups[1].Value }
    }
    if (-not $publishedPublicKey -or -not $publishedKeyId) {
        throw 'chast-publish did not report the release public key and key id'
    }
    $derivedKeyId = Get-PublisherKeyId $publishedPublicKey
    if ($derivedKeyId -cne $publishedKeyId) {
        throw 'chast-publish reported a key id that is not derived from its public key'
    }
    if (-not $pinnedPublishers.ContainsKey($publishedKeyId) -or
        $pinnedPublishers[$publishedKeyId] -cne $publishedPublicKey) {
        throw 'PublisherKey does not match any release public key/key id compiled into chast-host; rebuild the host with this key'
    }
    $embeddedPublisherKeys = @($pinnedPublishers.Values | Sort-Object)
    foreach ($name in @('chast-release.manifest', 'chast-release.manifest.sig')) {
        if (-not (Test-Path -LiteralPath (Join-Path $stage $name) -PathType Leaf)) {
            throw "release manifest generation did not create $name"
        }
    }
    $manifestName = Get-Content -LiteralPath (Join-Path $stage 'chast-release.manifest') |
        Where-Object { $_ -like 'name=*' } |
        Select-Object -First 1
    if ($manifestName -cne 'name=chast-host.exe') {
        throw "release manifest names '$manifestName' instead of chast-host.exe"
    }
    Push-Location $serverDir
    try {
        go run ./cmd/chast-publish verify `
            -file $stagedHost `
            -manifest (Join-Path $stage 'chast-release.manifest') `
            -sig (Join-Path $stage 'chast-release.manifest.sig') `
            -publisher-key $publishedPublicKey
        if ($LASTEXITCODE -ne 0) {
            throw "the generated host manifest did not verify"
        }
    }
    finally {
        Pop-Location
    }
    # The viewer and the hosted tray both use chast-tunnel's apply-update.
    # Embed the same rotation set here so those updates require a publisher
    # signature even when the user has not configured CHAST_PUBLISHER_KEYS.
    Push-Location $serverDir
    try {
        $tunnelLdflags = "-X main.publisherKeySet=$($embeddedPublisherKeys -join ',')"
        go build -trimpath -ldflags "$tunnelLdflags" -o (Join-Path $stage "chast-tunnel.exe") ./cmd/chast-tunnel
        if ($LASTEXITCODE -ne 0) {
            throw 'go build ./cmd/chast-tunnel with the release publisher key set failed'
        }
    }
    finally {
        Pop-Location
    }
}
else {
    Write-Warning 'no -PublisherKey supplied; the packaged host has no Ed25519 release manifest, H01 stays fail-closed, and ordinary installs will refuse to run'
}

$driverSource = $VirtualDisplayPackageDir
if (-not $driverSource) {
    $defaultDriverSource = Join-Path $root "drivers\usbmmidd_v2"
    if (Test-Path -LiteralPath $defaultDriverSource -PathType Container) {
        $driverSource = $defaultDriverSource
    }
}
if ($driverSource) {
    $driverStage = Join-Path $stage "drivers\usbmmidd_v2"
    Copy-DriverPayload $driverSource $driverStage
    Write-Host "bundled the usbmmidd virtual display driver"
}
else {
    Write-Warning "no usbmmidd_v2 package found; --virtual-display installs will be rejected"
}

Write-Host "archiving $zip"
if (Test-Path -LiteralPath $zip) {
    Remove-Item -LiteralPath $zip -Force
}
Compress-Archive -Path (Join-Path $stage "*") -DestinationPath $zip -CompressionLevel Optimal

Write-Host "building the setup stub"
Push-Location $serverDir
try {
    $ldflags = "-X main.version=$Version"
    if ($embeddedPublisherKeys.Count -gt 0) {
        $ldflags += " -X main.publisherKeySet=$($embeddedPublisherKeys -join ',')"
    }
    elseif ($AllowUnsignedInstaller) {
        $ldflags += " -X main.allowUnsignedInstaller=1"
        Write-Warning 'building a development-only installer that accepts unsigned installs'
    }
    else {
        Write-Warning 'building an installer with no pinned publisher key; ordinary installation will be rejected'
    }
    go build -trimpath -ldflags "$ldflags" -o $stub ./cmd/chast-setup
    if ($LASTEXITCODE -ne 0) {
        throw "go build ./cmd/chast-setup failed"
    }
    if (-not (Test-Path -LiteralPath (Split-Path -Parent $out))) {
        New-Item -ItemType Directory -Path (Split-Path -Parent $out) -Force | Out-Null
    }
    go run ./cmd/chast-package --stub $stub --payload $zip --output $out
    if ($LASTEXITCODE -ne 0) {
        throw "chast-package failed"
    }
}
finally {
    Pop-Location
}

foreach ($legacyManifest in @("$out.manifest", "$out.manifest.sig")) {
    if (Test-Path -LiteralPath $legacyManifest -PathType Leaf) {
        Remove-Item -LiteralPath $legacyManifest -Force
        Write-Warning "removed $legacyManifest; Windows treats <exe>.manifest as an external application manifest and drops arguments"
    }
}

$info = Get-Item -LiteralPath $out
$hash = (Get-FileHash -LiteralPath $out -Algorithm SHA256).Hash.ToLowerInvariant()
Write-Host ""
Write-Host "installer: $($info.FullName)"
Write-Host "size:      $($info.Length)"
Write-Host "sha256:    $hash"

# The single-file installer embeds the payload zip, including the host's H01
# manifest. Sign the installer itself as well so a user can verify the whole
# file, payload included, against a publisher key obtained out of band.
if ($PublisherKey) {
    $installerManifest = "$out.release-manifest"
    $installerSignature = "$installerManifest.sig"
    $releaseRecord = Join-Path $outRoot "chast-$Version-release.json"
    Push-Location $serverDir
    try {
        go run ./cmd/chast-publish manifest `
            -key $keyPath `
            -file $out `
            -name $info.Name `
            -version $Version `
            -out $installerManifest `
            -sig-out $installerSignature
        if ($LASTEXITCODE -ne 0) {
            throw "chast-publish manifest for the installer failed"
        }
        go run ./cmd/chast-publish verify `
            -file $out `
            -manifest $installerManifest `
            -sig $installerSignature `
            -publisher-key $publishedPublicKey
        if ($LASTEXITCODE -ne 0) {
            throw "the generated installer manifest did not verify"
        }
        go run ./cmd/chast-publish record `
            -key $keyPath `
            -version $Version `
            -artifact $out `
            -out $releaseRecord
        if ($LASTEXITCODE -ne 0) {
            throw "chast-publish record failed"
        }
        go run ./cmd/chast-publish verify-record `
            -record $releaseRecord `
            -publisher-key $publishedPublicKey
        if ($LASTEXITCODE -ne 0) {
            throw "the generated release record did not verify"
        }
        if ($SoftwareURL) {
            # chast-server refuses to start with --software-publisher-key
            # unless the hosted installer has this notice signature.
            go run ./cmd/chast-publish `
                -key $keyPath `
                -file $out `
                -version $Version `
                -url $SoftwareURL
            if ($LASTEXITCODE -ne 0) {
                throw "chast-publish update notice sidecar failed"
            }
            go run ./cmd/chast-publish verify-sidecar `
                -file $out `
                -version $Version `
                -url $SoftwareURL `
                -publisher-key $publishedPublicKey
            if ($LASTEXITCODE -ne 0) {
                throw "the generated update notice sidecar did not verify"
            }
        }
    }
    finally {
        Pop-Location
    }
    Write-Host "manifest:  $installerManifest"
    Write-Host "signature: $installerSignature"
    Write-Host "record:    $releaseRecord"
    if ($SoftwareURL) {
        Write-Host "pubsig:    $out.pubsig"
    }
    Write-Host "distribute the installer, manifest and signature together; ordinary install rejects a missing manifest"
    $verifyOutput = & $out --verify-release --publisher-key $publishedPublicKey 2>&1
    $verifyOutput | ForEach-Object { Write-Host $_ }
    if ($LASTEXITCODE -ne 0) {
        throw 'the packaged installer did not verify its own release manifest'
    }
    Write-Host "verify with: $($info.Name) --verify-release --publisher-key <published public key>"
}
else {
    Write-Warning 'no -PublisherKey supplied; the installer has no signed manifest, ordinary installs refuse to run, and only the printed SHA-256 is available'
}
Write-Host ""
if ($SoftwareURL) {
    Write-Host "To serve this build as an automatic update, copy the installer, .release-manifest, .sig and .pubsig into --software-dir and set"
    Write-Host "  --software-version $Version --software-url $SoftwareURL --software-publisher-key <published public key>"
}
else {
    Write-Host "To serve this build as an automatic update, copy the installer plus its .release-manifest and .sig into --software-dir and set"
    Write-Host "  --software-version $Version --software-url <public base URL>/software/$($info.Name)"
    if ($PublisherKey) {
        Write-Host "With --software-publisher-key, also generate the notice sidecar after choosing the URL:"
        Write-Host "  go run ./cmd/chast-publish -key <publisher seed> -file <software dir>/$($info.Name) -version $Version -url <public URL>"
    }
}
