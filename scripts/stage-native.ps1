[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [ValidatePattern('^[0-9a-f]{40}$')]
    [string]$Revision,

    [Parameter(Mandatory)]
    [string]$SourceRoot,

    [Parameter(Mandatory)]
    [string]$Destination
)

$ErrorActionPreference = 'Stop'
$root = (Resolve-Path -LiteralPath $SourceRoot).Path
$actualRevision = git -C $root rev-parse HEAD
if ($LASTEXITCODE -ne 0 -or $actualRevision -cne $Revision) {
    throw "Expected MCDGR-Lib revision $Revision, found $actualRevision"
}

$header = Get-Content -Raw -LiteralPath (Join-Path $root 'include/mcdr_abi.h')
$abiDeclaration = [regex]::Match($header, '(?m)^#define\s+MCDR_ABI_VERSION\s+([0-9]+)[uU]?\s*$')
if (!$abiDeclaration.Success) {
    throw 'Cannot read MCDR_ABI_VERSION from include/mcdr_abi.h'
}
$expectedAbi = [uint32]$abiDeclaration.Groups[1].Value

$dll = 'target/x64_Release/MCDR.dll'
$vcpkg = 'vcpkg_installed/x64-windows/x64-windows'
$releaseFiles = @(
    $dll
    'external/xess/bin/libxess.dll'
    'external/xess/bin/libxess_fg.dll'
    'external/xess/bin/libxell.dll'
    'external/xess/LICENSE.txt'
    'external/dlss/NVIDIAImageScaling/samples/third_party/imgui/LICENSE.txt'
    "$vcpkg/bin/D3D12Core.dll"
    "$vcpkg/bin/dxcompiler.dll"
    "$vcpkg/bin/dxil.dll"
    "$vcpkg/share/directx12-agility/copyright"
    "$vcpkg/share/directx-dxc/copyright"
)

foreach ($path in $releaseFiles) {
    $source = Get-Item -LiteralPath (Join-Path $root $path)
    if ($source.PSIsContainer -or $source.Length -le 0) {
        throw "Empty or invalid distribution file $path"
    }
}

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;

public static class McdrAbiExport
{
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate uint AbiVersion();

    public static uint ReadVersion(string path)
    {
        var library = NativeLibrary.Load(path);
        try
        {
            var export = NativeLibrary.GetExport(library, "mcdrABIVersion");
            return Marshal.GetDelegateForFunctionPointer<AbiVersion>(export)();
        }
        finally
        {
            NativeLibrary.Free(library);
        }
    }
}
'@

$actualAbi = [McdrAbiExport]::ReadVersion((Join-Path $root $dll))
if ($actualAbi -ne $expectedAbi) {
    throw "MCDR.dll ABI is $actualAbi, expected $expectedAbi"
}

if (Test-Path -LiteralPath $Destination) {
    throw "Distribution destination already exists: $Destination"
}
foreach ($path in $releaseFiles) {
    $target = Join-Path $Destination $path
    New-Item -ItemType Directory -Force (Split-Path -Parent $target) | Out-Null
    Copy-Item -LiteralPath (Join-Path $root $path) -Destination $target
}
[ordered]@{ revision = $actualRevision; abi = $actualAbi } |
    ConvertTo-Json |
    Set-Content -LiteralPath (Join-Path $Destination 'native.json') -Encoding utf8
