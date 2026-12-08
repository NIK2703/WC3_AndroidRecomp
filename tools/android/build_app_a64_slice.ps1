# Build the Android product with one generated A64 integer slice.
#
# This wrapper is opt-in and does not modify build_app.ps1.  It runs
# tools/android/gen_a64_slice.py, copies the host emitter to a space-free path
# inside the build tree, then forwards the three CMake definitions through the
# existing -CMakeArgs parameter:
#
#   -DWC3_WITH_X86AOT=ON
#   -DWC3_X86AOT_DRIVER=<copy>
#   -DWC3_A64_SLICE_OBJECTS=<slice.o>;<slice_table.o>
#
# build_app.ps1 splits -CMakeArgs on whitespace, so every forwarded value must
# stay free of spaces.  That is why the emitter is copied instead of passed
# from its original (possibly spaced) location.
#
# Examples:
#   # Generate and compile only; do not start the product build.
#   ./tools/android/build_app_a64_slice.ps1 `
#       -Image 'E:/Games/Warcraft III/war3.exe' `
#       -Emitter 'E:/projects/x86toARM64_static recompiler/build/ci_local/src/x86aot_s1emit.exe' `
#       -Entry 0x40C050:0xE,0x40C240:0x3E -Name war3_getbyte `
#       -Clang '<ndk>/toolchains/llvm/prebuilt/windows-x86_64/bin/clang.exe' `
#       -Ccache '<ccache.exe>' `
#       -Cflag '--target=aarch64-linux-android26','--sysroot=<ndk>/toolchains/llvm/prebuilt/windows-x86_64/sysroot' `
#       -Asmflag '--target=aarch64-linux-android26' `
#       -GenerateOnly
#
#   # Generate and start the product build (explicit product-build command).
#   ./tools/android/build_app_a64_slice.ps1 ... -Variant release
#
#   # Inspect the commands without generating or building.
#   ./tools/android/build_app_a64_slice.ps1 ... -DryRun
#
#   # Opt into the recompiler frame-elision pass for this slice.
#   ./tools/android/build_app_a64_slice.ps1 ... -EmitArg '--elide-unused-frame'
#
# NDK discovery stays in build_app.ps1; this wrapper only needs the exact
# target clang wrapper and ccache launcher.  -Entry, -Cflag and -Asmflag are
# PowerShell arrays: pass one comma-separated argument, not repeated switches.
# -EmitArg is forwarded through gen_a64_slice.py to slice_table.py, which
# records the accepted list in the manifest as emit_args.
# -SymbolPrefix renames the generated L_XXXXXXXX symbols (default wc3_a64_) so
# the product corpus keeps its canonical C names and the bridge table can
# dispatch the same guest VAs to the prefixed A64 bodies.  Pass an empty string
# only for a standalone slice test that links without the corpus.
# ExtraCMakeArgs is split on whitespace by build_app.ps1, so it must not carry
# values with spaces.

[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$Image,
    [Parameter(Mandatory = $true)]
    [string]$Emitter,
    [Parameter(Mandatory = $true)]
    # Array parameter: pass one comma-separated argument, e.g.
    # -Entry 0x40C050:0xE,0x40C240:0x3E.  Repeating -Entry binds twice and
    # PowerShell rejects it.
    [string[]]$Entry,
    [string]$Name = 'war3_slice',
    [string]$OutDir = '',
    [Parameter(Mandatory = $true)]
    [string]$Clang,
    [Parameter(Mandatory = $true)]
    [string]$Ccache,
    [string]$Python = 'python',
    [ValidateSet('release', 'debug')]
    [string]$Variant = 'release',
    [string[]]$Cflag = @(),
    [string[]]$Asmflag = @(),
    # Extra x86aot_s1emit flags, e.g. -EmitArg --elide-unused-frame.
    [string[]]$EmitArg = @(),
    # Product default: keep the C corpus names and dispatch to prefixed A64.
    [string]$SymbolPrefix = 'wc3_a64_',
    [string]$ExtraCMakeArgs = '',
    [hashtable]$BuildParameters = @{},
    [switch]$GenerateOnly,
    [switch]$DryRun
)

$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$helper = Join-Path $PSScriptRoot 'gen_a64_slice.py'
$buildScript = Join-Path $PSScriptRoot 'build_app.ps1'

foreach ($path in @($helper, $buildScript, $Image, $Emitter, $Clang)) {
    if (-not (Test-Path -LiteralPath $path -PathType Leaf)) {
        throw "missing file: $path"
    }
}
if ($Name -notmatch '^[A-Za-z_][A-Za-z0-9_]*$') {
    throw "unsafe slice name: $Name"
}
foreach ($key in @('Variant', 'CMakeArgs')) {
    if ($BuildParameters.ContainsKey($key)) {
        throw "BuildParameters cannot override $key"
    }
}

if (-not $OutDir) {
    $OutDir = Join-Path $root "build/a64_slice/$Name"
} elseif (-not [System.IO.Path]::IsPathRooted($OutDir)) {
    $OutDir = Join-Path $root $OutDir
}
$OutDir = [System.IO.Path]::GetFullPath($OutDir)
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

# build_app.ps1 splits -CMakeArgs on whitespace.  Keep the forwarded driver on
# a path without spaces; the original emitter is still what the generator runs.
$driver = Join-Path $OutDir 'x86aot_s1emit.exe'
$sourceEmitter = [System.IO.Path]::GetFullPath($Emitter)
$targetDriver = [System.IO.Path]::GetFullPath($driver)
if ($sourceEmitter -ne $targetDriver) {
    Copy-Item -LiteralPath $sourceEmitter -Destination $targetDriver -Force
}

$debug = if ($Variant -eq 'debug') { '1' } else { '0' }

# ccache resolves the compiler by name through PATH; an absolute Windows path
# is rejected by the MSYS2 build even when its directory is present.  Append
# the compiler directory (never prepend: the emitter's MinGW runtime must keep
# its normal search order) and pass the leaf name to the helper.
$compilerDir = Split-Path -Parent $Clang
$compilerName = Split-Path -Leaf $Clang
if ($compilerDir) {
    $pathEntries = $env:PATH -split ';'
    if ($pathEntries -notcontains $compilerDir) {
        $env:PATH = "$env:PATH;$compilerDir"
    }
}
$helperArgs = @(
    $helper,
    '--image', $Image,
    '--emit', $Emitter,
    '--name', $Name,
    '--out-dir', $OutDir,
    '--cc', $Ccache,
    '--cc-arg', $compilerName
)
foreach ($sliceEntry in $Entry) {
    $helperArgs += @('--entry', $sliceEntry)
}
$helperArgs += "--cflag=-DWC3_DEBUG=$debug"
$helperArgs += '--cflag=-DWC3_WITH_X86AOT=1'
foreach ($flag in $Cflag) {
    $helperArgs += "--cflag=$flag"
}
foreach ($flag in $Asmflag) {
    $helperArgs += "--asmflag=$flag"
}
foreach ($arg in $EmitArg) {
    $helperArgs += "--emit-arg=$arg"
}
if ($SymbolPrefix) {
    $nm = Join-Path $compilerDir 'llvm-nm.exe'
    $objcopy = Join-Path $compilerDir 'llvm-objcopy.exe'
    foreach ($tool in @($nm, $objcopy)) {
        if (-not (Test-Path -LiteralPath $tool -PathType Leaf)) {
            throw "missing LLVM tool: $tool"
        }
    }
    $helperArgs += @(
        '--symbol-prefix', $SymbolPrefix,
        '--nm', $nm,
        '--objcopy', $objcopy
    )
}

$object = Join-Path $OutDir "$Name.o"
$tableObject = Join-Path $OutDir "${Name}_table.o"
$cmakeArgs = (
    '-DWC3_WITH_X86AOT=ON ' +
    "-DWC3_X86AOT_DRIVER=$driver " +
    "-DWC3_A64_SLICE_OBJECTS=$object;$tableObject"
)
if ($ExtraCMakeArgs) {
    $cmakeArgs = "$cmakeArgs $ExtraCMakeArgs"
}

Write-Host "[a64-slice] image   $Image"
Write-Host "[a64-slice] driver  $driver (copy)"
Write-Host "[a64-slice] objects $object;$tableObject"
Write-Host "[a64-slice] cmake   $cmakeArgs"

if ($DryRun) {
    Write-Host '[a64-slice] dry run: neither the generator nor the build runs'
    Write-Host ("  {0} {1}" -f $Python, ($helperArgs -join ' '))
    Write-Host ("  {0} -Variant {1} -CMakeArgs `"{2}`"" -f $buildScript, $Variant, $cmakeArgs)
    return
}

& $Python @helperArgs
if ($LASTEXITCODE -ne 0) {
    throw "gen_a64_slice.py failed with exit code $LASTEXITCODE"
}
foreach ($path in @($object, $tableObject)) {
    if (-not (Test-Path -LiteralPath $path -PathType Leaf)) {
        throw "missing object: $path"
    }
    if ((Get-Item -LiteralPath $path).Length -le 0) {
        throw "empty object: $path"
    }
}

if ($GenerateOnly) {
    Write-Host '[a64-slice] generated; product build not started (-GenerateOnly)'
    return
}

$params = @{
    Variant = $Variant
    CMakeArgs = $cmakeArgs
}
foreach ($key in $BuildParameters.Keys) {
    $params[$key] = $BuildParameters[$key]
}
& $buildScript @params
if (-not $?) {
    throw 'build_app.ps1 failed'
}
