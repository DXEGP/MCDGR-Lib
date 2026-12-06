[CmdletBinding()]
param(
    [ValidateSet('Debug', 'Release')]
    [string]$Configuration = 'Release',
    [string]$DependencyRoot = (Split-Path -Parent $PSScriptRoot)
)

$ErrorActionPreference = 'Stop'
$DependencyRoot = (Resolve-Path -LiteralPath $DependencyRoot).Path
$nrdSource = Join-Path $DependencyRoot 'external/nrd'
$buildRoot = Join-Path $DependencyRoot 'build/nrd'
$buildDirectory = Join-Path $buildRoot $Configuration

cmake -S (Join-Path $PSScriptRoot 'nrd') -B $buildDirectory -A x64 -T v145 `
    "-DMCDR_NRD_SOURCE=$nrdSource" "-DMCDR_NRD_LIBRARY_DIR=$buildRoot/lib"
if ($LASTEXITCODE -ne 0) { throw 'NRD configuration failed' }

cmake --build $buildDirectory --config $Configuration --target NRD ShaderMakeBlob --parallel
if ($LASTEXITCODE -ne 0) { throw 'NRD build failed' }
