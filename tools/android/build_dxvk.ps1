# Build the vendored DXVK trees for Android arm64.
#
# The source is in third_party/dxvk/{1.10.3,3.1.1,low-latency}; the only Win32
# surface DXVK sees is third_party/dxvk/shim.  This is a target build, not the
# old tree's probe: it writes the static archives that Wc3LegacyBoot.cmake links
# into libwc3gameactivity.so.  Every compiler call goes through ccache (BP-12).
#
# Exit codes: 0 built, 1 failure, 2 unavailable (SDK/NDK/ccache missing).
#
#   powershell -File tools\android\build_dxvk.ps1 -Variant debug
#   powershell -File tools\android\build_dxvk.ps1 -Variant release -Full
#
# There is deliberately no -Clean switch.  -Full recompiles every object but
# never deletes the shared cache; delete build\android\dxvk by hand for a true
# clean.
#
# DXVK objects are profile-independent and live in a shared cache.  Only the
# Win32 shim object and the isolated archives are per-variant, because the shim
# carries the WC3_DEBUG_GRAPHICS and WC3_DEBUG_DXVK_DEBUG branches.

[CmdletBinding()]
param(
    [ValidateSet('release', 'debug')]
    [string]$Variant = 'release',
    [int]$Api = 26,
    [int]$Jobs = 0,
    [switch]$Full,
    [ValidateSet('0', '1', '2', '3')]
    [string]$OptStage = '0',
    [ValidateSet('', 'O2', 'O3')]
    [string]$OptLevel = '',
    [string]$Ndk = ''
)

$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
. (Join-Path $root 'tools\ccache.ps1')
. (Join-Path $root 'tools\build_warnings.ps1')
. (Join-Path $root 'tools\dist\distributed_env.ps1')

# A standalone DXVK target uses every reachable worker exactly like the app
# build.  If build_app.ps1 already owns the transport this returns without
# opening a second tunnel.  The job count is resolved after the trampoline so
# it can include both local and remote slots.
if ($env:WC3_DIST_AUTO -eq '0') {
    Clear-Wc3DistEnv
}
Invoke-Wc3AutoDistributedBuild -ScriptPath $PSCommandPath `
    -Parameters $PSBoundParameters -Root $root -Variant $Variant
if ($env:WC3_DIST_ACTIVE -ne '1' -and $env:WC3_DIST -ne '1') {
    $env:WC3_DIST_AUTO = '0'
    Clear-Wc3DistEnv
}
if ($Jobs -le 0) { $Jobs = Get-Wc3BuildJobCount }

# Native tools write progress to stderr.  Windows PowerShell turns that into a
# NativeCommandError under ErrorActionPreference Stop even when the tool exits
# 0, so run each native step with Continue and check its real exit code.
$script:LastNativeExit = 0
function Invoke-Native {
    param(
        [string]$FilePath,
        [string[]]$Arguments,
        [string]$Phase = 'dxvk'
    )
    $prev = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    $output = @(& $FilePath @Arguments 2>&1)
    $output | Out-Host
    $script:LastNativeExit = $LASTEXITCODE
    Add-Wc3BuildWarnings -Lines $output -Phase $Phase
    $ErrorActionPreference = $prev
}

function Get-AndroidSdk {
    $candidates = @()
    if ($env:WC3_SDK)          { $candidates += $env:WC3_SDK }
    if ($env:ANDROID_SDK_ROOT) { $candidates += $env:ANDROID_SDK_ROOT }
    if ($env:ANDROID_HOME)     { $candidates += $env:ANDROID_HOME }
    if ($env:LOCALAPPDATA)     { $candidates += (Join-Path $env:LOCALAPPDATA 'Android\Sdk') }
    if ($env:USERPROFILE)      { $candidates += (Join-Path $env:USERPROFILE 'Android\Sdk') }
    if ($env:ProgramFiles)     { $candidates += (Join-Path $env:ProgramFiles 'Android\Sdk') }
    $candidates += 'C:\Android\Sdk'
    $candidates += 'E:\Android\Sdk'
    foreach ($c in ($candidates | Select-Object -Unique)) {
        if (-not $c -or -not (Test-Path $c)) { continue }
        if (Test-Path (Join-Path $c 'platform-tools\adb.exe')) {
            return (Resolve-Path $c).Path
        }
        $bt = Get-ChildItem (Join-Path $c 'build-tools') -Directory `
            -ErrorAction SilentlyContinue |
            Where-Object { Test-Path (Join-Path $_.FullName 'aapt2.exe') } |
            Select-Object -First 1
        if ($bt) { return (Resolve-Path $c).Path }
    }
    return $null
}

function Get-AndroidNdk {
    param([string]$Explicit)
    $roots = @()
    if ($Explicit) { $roots += $Explicit }
    if (-not $Explicit -and $env:WC3_NDK) { $roots += $env:WC3_NDK }
    if ($env:ANDROID_NDK_HOME) { $roots += $env:ANDROID_NDK_HOME }
    if ($env:ANDROID_NDK_ROOT) { $roots += $env:ANDROID_NDK_ROOT }
    if ($env:ANDROID_NDK)      { $roots += $env:ANDROID_NDK }
    if ($env:USERPROFILE) {
        $roots += (Join-Path $env:USERPROFILE 'tools\android-ndk-r29')
        $roots += (Join-Path $env:USERPROFILE 'android-ndk-r29')
    }
    $sdk = Get-AndroidSdk
    if ($sdk) {
        $parent = Join-Path $sdk 'ndk'
        if (Test-Path $parent) {
            $roots += @(Get-ChildItem $parent -Directory |
                Sort-Object Name -Descending |
                ForEach-Object { $_.FullName })
        }
    }
    $scan = @()
    foreach ($r in ($roots | Select-Object -Unique)) {
        if (-not $r -or -not (Test-Path $r)) { continue }
        $scan += $r
        if (-not (Test-Path (Join-Path $r 'source.properties'))) {
            $scan += @(Get-ChildItem $r -Directory -ErrorAction SilentlyContinue |
                Sort-Object Name -Descending |
                ForEach-Object { $_.FullName })
        }
    }
    foreach ($r in ($scan | Select-Object -Unique)) {
        $clang = Join-Path $r 'toolchains\llvm\prebuilt\windows-x86_64\bin\clang.exe'
        if (Test-Path $clang) {
            return [pscustomobject]@{
                Root     = (Resolve-Path $r).Path
                Clang    = (Resolve-Path $clang).Path
                ClangXX  = (Resolve-Path (Join-Path $r 'toolchains\llvm\prebuilt\windows-x86_64\bin\clang++.exe')).Path
                Sysroot  = (Resolve-Path (Join-Path $r 'toolchains\llvm\prebuilt\windows-x86_64\sysroot')).Path
                Bin      = (Resolve-Path (Join-Path $r 'toolchains\llvm\prebuilt\windows-x86_64\bin')).Path
            }
        }
    }
    return $null
}

$sdk = Get-AndroidSdk
if (-not $sdk) {
    Write-Host '[dxvk] note: Android SDK not found; using the explicit NDK'
}
$ndkInfo = Get-AndroidNdk -Explicit $Ndk
if (-not $ndkInfo) {
    Write-Host '[dxvk] unavailable: Android NDK with clang.exe not found'
    throw 'DXVK build unavailable (SDK/NDK/ccache)'
}
$ccache = Get-Wc3Ccache
if (-not $ccache) {
    Write-Host '[dxvk] unavailable: ccache not found (BP-12 requires it)'
    throw 'DXVK build unavailable (SDK/NDK/ccache)'
}

$dxvkRoot = Join-Path $root 'third_party\dxvk'
$dxvk1 = Join-Path $dxvkRoot '1.10.3'
$dxvk3 = Join-Path $dxvkRoot '3.1.1'
$dxvkLL = Join-Path $dxvkRoot 'low-latency'
$shim = Join-Path $dxvkRoot 'shim'
$directx = Join-Path $dxvk3 'include\native\directx'
foreach ($p in @($dxvk1, $dxvk3, $dxvkLL, $shim, (Join-Path $dxvk1 'build-win64-ucrt\compile_commands.json'),
        (Join-Path $dxvk3 'build-win64-ucrt\compile_commands.json'),
        (Join-Path $dxvkLL 'build-win64-ucrt\compile_commands.json'))) {
    if (-not (Test-Path $p)) { throw "vendored DXVK input missing: $p" }
}
$patch = Join-Path $dxvkRoot 'patches\dxvk-3.1.1-wc3-d3d9.patch'
if (-not (Test-Path $patch)) { throw "DXVK compatibility patch missing: $patch" }
$featureSource = Join-Path $dxvk3 'src\dxvk\dxvk_device_info.cpp'
if (-not (Select-String -LiteralPath $featureSource -Pattern 'storageBuffer8BitAccess, false' -Quiet)) {
    throw "DXVK 3.1.1 source does not contain the WC3 storageBuffer8BitAccess patch"
}
$cmdlistSource = Join-Path $dxvk3 'src\dxvk\dxvk_cmdlist.h'
if (-not (Select-String -LiteralPath $featureSource -Pattern 'khrMaintenance6, maintenance6, false' -Quiet) -or
    -not (Select-String -LiteralPath $cmdlistSource -Pattern 'vkCmdBindDescriptorSets2KHR != nullptr' -Quiet) -or
    -not (Select-String -LiteralPath $cmdlistSource -Pattern 'vkCmdPushConstants2KHR != nullptr' -Quiet)) {
    throw "DXVK 3.1.1 source does not contain the WC3 maintenance6 fallback"
}
$optionsSource = Join-Path $dxvk3 'src\dxvk\dxvk_options.cpp'
$optionsHeader = Join-Path $dxvk3 'src\dxvk\dxvk_options.h'
$deviceHeader = Join-Path $dxvk3 'src\dxvk\dxvk_device_info.h'
$graphicsSource = Join-Path $dxvk3 'src\dxvk\dxvk_graphics.cpp'
$contextSource = Join-Path $dxvk3 'src\dxvk\dxvk_context.cpp'
$shaderSource = Join-Path $dxvk3 'src\dxvk\dxvk_shader.cpp'
$shaderHeader = Join-Path $dxvk3 'src\dxvk\dxvk_shader.h'
$fixedFunctionSource = Join-Path $dxvk3 'src\d3d9\d3d9_fixed_function.cpp'
$utilBitSource3 = Join-Path $dxvk3 'src\util\util_bit.h'
if (-not (Select-String -LiteralPath $optionsSource -Pattern 'WC3_DXVK_VERSION' -Quiet) -or
    -not (Select-String -LiteralPath $optionsSource -Pattern 'ignoreMissingExtensions' -Quiet) -or
    -not (Select-String -LiteralPath $optionsHeader -Pattern 'ignoreMissingExtensions' -Quiet) -or
    -not (Select-String -LiteralPath $featureSource -Pattern 'Ignoring missing required extension feature' -Quiet) -or
    -not (Select-String -LiteralPath $featureSource -Pattern 'm_ignoreMissingExtensions' -Quiet) -or
    -not (Select-String -LiteralPath $deviceHeader -Pattern 'm_ignoreMissingExtensions' -Quiet) -or
    -not (Select-String -LiteralPath $cmdlistSource -Pattern 'vkCmdBindIndexBuffer2KHR != nullptr' -Quiet) -or
    -not (Select-String -LiteralPath $cmdlistSource -Pattern 'vkCmdSetDepthClipEnableEXT != nullptr' -Quiet) -or
    -not (Select-String -LiteralPath $graphicsSource -Pattern 'extDepthClipEnable.depthClipEnable' -Quiet) -or
    -not (Select-String -LiteralPath $contextSource -Pattern 'khrLoadStoreOpNone' -Quiet) -or
    -not (Select-String -LiteralPath $optionsSource -Pattern 'useShaderModules' -Quiet) -or
    -not (Select-String -LiteralPath $optionsHeader -Pattern 'useShaderModules' -Quiet) -or
    -not (Select-String -LiteralPath $shaderSource -Pattern 'useShaderModules' -Quiet) -or
    -not (Select-String -LiteralPath $shaderSource -Pattern 'vkCreateShaderModule' -Quiet) -or
    -not (Select-String -LiteralPath $shaderHeader -Pattern 'm_modules' -Quiet) -or
    -not (Select-String -LiteralPath $utilBitSource3 -Pattern 'DXVK_ARCH_ARM64_NEON' -Quiet) -or
    -not (Select-String -LiteralPath $utilBitSource3 -Pattern 'vmaxvq_u32' -Quiet) -or
    -not (Select-String -LiteralPath $utilBitSource3 -SimpleMatch -Pattern '__BYTE_ORDER__ && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__' -Quiet) -or
    -not (Select-String -LiteralPath $utilBitSource3 -SimpleMatch -Pattern 'switch (size - idx)' -Quiet)) {
    throw "DXVK 3.1.1 source does not contain the WC3 forced-compatibility fallbacks"
}
# Adreno 0.786 accepts SPIR-V 1.3 and rejects the SPIR-V 1.6 fixed-function
# shaders at pipeline creation.  The C++ static_asserts are the actual guard;
# this marker fails the script early if the source pin is reverted.
if (-not (Select-String -LiteralPath $fixedFunctionSource -Pattern 'must be SPIR-V 1.3' -Quiet)) {
    throw "DXVK 3.1.1 fixed-function shaders are not pinned to SPIR-V 1.3"
}
# Check the actual headers consumed by the compiler, not only the source marker.
$fixedFunctionHeaderDir = Join-Path $dxvk3 'build-win64-ucrt\src\d3d9\libd3d9.a.p'
foreach ($fixedFunctionName in @('vert', 'frag', 'frag_sample')) {
    $fixedFunctionHeader = Join-Path $fixedFunctionHeaderDir "d3d9_fixed_function_$fixedFunctionName.h"
    if (-not (Test-Path $fixedFunctionHeader)) {
        throw "DXVK 3.1.1 fixed-function shader header missing: $fixedFunctionHeader"
    }
    $fixedFunctionHeaderText = Get-Content -LiteralPath $fixedFunctionHeader -Raw
    if ($fixedFunctionHeaderText -notmatch '0x07230203,\s*0x00010300') {
        throw "DXVK 3.1.1 fixed-function shader $fixedFunctionName is not SPIR-V 1.3"
    }
    if ($fixedFunctionHeaderText -notmatch 'SPIRV_VERSION 0x00010300u') {
        throw "DXVK 3.1.1 fixed-function shader $fixedFunctionName is missing the WC3 SPIR-V version macro"
    }
}
$lowmemPatch = Join-Path $dxvkRoot 'patches\dxvk-3.1.1-lowmem-placed.patch'
if (-not (Test-Path $lowmemPatch)) { throw "DXVK low-memory placed patch missing: $lowmemPatch" }
$lowmemSource = Join-Path $dxvk3 'src\dxvk\dxvk_memory.cpp'
if (-not (Select-String -LiteralPath $lowmemSource -Pattern 'wc3_lowmem.h' -Quiet) -or
    -not (Select-String -LiteralPath $lowmemSource -Pattern 'm_usePlacedMemory' -Quiet) -or
    -not (Select-String -LiteralPath $featureSource -Pattern 'extMapMemoryPlaced' -Quiet)) {
    throw "DXVK 3.1.1 source does not contain the WC3 low-memory placed-mapping patch"
}
$lowmemHeader = Join-Path $dxvkRoot 'shim\wc3_lowmem.h'
if (-not (Test-Path $lowmemHeader)) { throw "DXVK low-memory shim header missing: $lowmemHeader" }

# DXVK 1.10.3 bundles Vulkan headers that predate the extension; the fallback
# header and the same source markers must survive a vendor refresh too.
$lowmem1Patch = Join-Path $dxvkRoot 'patches\dxvk-1.10.3-lowmem-placed.patch'
if (-not (Test-Path $lowmem1Patch)) { throw "DXVK 1.10.3 low-memory placed patch missing: $lowmem1Patch" }
$lowmem1VkHeader = Join-Path $dxvkRoot 'shim\wc3_vulkan_lowmem.h'
if (-not (Test-Path $lowmem1VkHeader)) { throw "DXVK low-memory Vulkan header missing: $lowmem1VkHeader" }
$lowmem1Memory = Join-Path $dxvk1 'src\dxvk\dxvk_memory.cpp'
$lowmem1Adapter = Join-Path $dxvk1 'src\dxvk\dxvk_adapter.cpp'
$lowmem1Options = Join-Path $dxvk1 'src\dxvk\dxvk_options.cpp'
if (-not (Select-String -LiteralPath $lowmem1Memory -Pattern 'm_usePlacedMemory' -Quiet) -or
    -not (Select-String -LiteralPath $lowmem1Memory -Pattern 'wc3_lowmem_acquire' -Quiet) -or
    -not (Select-String -LiteralPath $lowmem1Adapter -Pattern 'extMapMemoryPlaced' -Quiet) -or
    -not (Select-String -LiteralPath $lowmem1Adapter -Pattern 'khrMapMemory2' -Quiet) -or
    -not (Select-String -LiteralPath $lowmem1Options -Pattern 'lowMemoryPlaced' -Quiet)) {
    throw "DXVK 1.10.3 source does not contain the WC3 low-memory placed-mapping patch"
}

# DXVK 1.10.3 optional-feature compatibility.  Forced
# VkPhysicalDeviceFeatures flags come from adapter support; BC is additionally
# requested when the BC formats are actually usable (Adreno reports the
# feature bit false), and the dependent paths must stay gated.
$compat1Patch = Join-Path $dxvkRoot 'patches\dxvk-1.10.3-wc3-d3d9.patch'
if (-not (Test-Path $compat1Patch)) { throw "DXVK 1.10.3 compatibility patch missing: $compat1Patch" }
$bcFix1Patch = Join-Path $dxvkRoot 'patches\dxvk-1.10.3-wc3-bc-feature.patch'
if (-not (Test-Path $bcFix1Patch)) { throw "DXVK 1.10.3 BC feature patch missing: $bcFix1Patch" }
$vertexInput1Patch = Join-Path $dxvkRoot 'patches\dxvk-1.10.3-vertex-input-limit.patch'
if (-not (Test-Path $vertexInput1Patch)) { throw "DXVK 1.10.3 vertex-input limit patch missing: $vertexInput1Patch" }
$device1 = Join-Path $dxvk1 'src\d3d9\d3d9_device.cpp'
$device1Header = Join-Path $dxvk1 'src\d3d9\d3d9_device.h'
$adapter1 = Join-Path $dxvk1 'src\d3d9\d3d9_adapter.cpp'
$commonTexture1 = Join-Path $dxvk1 'src\d3d9\d3d9_common_texture.cpp'
$query1 = Join-Path $dxvk1 'src\d3d9\d3d9_query.cpp'
$fixed1 = Join-Path $dxvk1 'src\d3d9\d3d9_fixed_function.cpp'
$dxsoOptions1 = Join-Path $dxvk1 'src\dxso\dxso_options.h'
$dxsoCompiler1 = Join-Path $dxvk1 'src\dxso\dxso_compiler.cpp'
$cmdlist1 = Join-Path $dxvk1 'src\dxvk\dxvk_cmdlist.cpp'
$unbound1 = Join-Path $dxvk1 'src\dxvk\dxvk_unbound.cpp'
$vkAdapter1 = Join-Path $dxvk1 'src\dxvk\dxvk_adapter.cpp'
if (-not (Select-String -LiteralPath $device1 -SimpleMatch -Pattern 'enabled.core.features.fillModeNonSolid = supported.core.features.fillModeNonSolid' -Quiet) -or
    -not (Select-String -LiteralPath $device1 -SimpleMatch -Pattern 'enabled.core.features.shaderClipDistance = supported.core.features.shaderClipDistance' -Quiet) -or
    -not (Select-String -LiteralPath $device1 -SimpleMatch -Pattern 'supported.core.features.textureCompressionBC || bcFormats' -Quiet) -or
    -not (Select-String -LiteralPath $device1 -SimpleMatch -Pattern 'BC formats usable=' -Quiet) -or
    -not (Select-String -LiteralPath $device1 -SimpleMatch -Pattern 'enabled.extHostQueryReset.hostQueryReset = supported.extHostQueryReset.hostQueryReset' -Quiet) -or
    -not (Select-String -LiteralPath $device1 -SimpleMatch -Pattern 'if (!m_dxvkDevice->features().core.features.fillModeNonSolid)' -Quiet) -or
    -not (Select-String -LiteralPath $device1 -SimpleMatch -Pattern 'if (!m_dxvkDevice->features().core.features.samplerAnisotropy)' -Quiet) -or
    -not (Select-String -LiteralPath $device1 -SimpleMatch -Pattern 'supported.extCustomBorderColor.customBorderColors' -Quiet) -or
    -not (Select-String -LiteralPath $device1 -SimpleMatch -Pattern 'enabled.extVertexAttributeDivisor.vertexAttributeInstanceRateZeroDivisor = supported.extVertexAttributeDivisor.vertexAttributeInstanceRateDivisor' -Quiet) -or
    -not (Select-String -LiteralPath $device1Header -SimpleMatch -Pattern 'GetMaxClipPlanes' -Quiet) -or
    -not (Select-String -LiteralPath $adapter1 -SimpleMatch -Pattern 'core.features.shaderClipDistance' -Quiet) -or
    -not (Select-String -LiteralPath $adapter1 -SimpleMatch -Pattern 'textureCompressionBC' -Quiet) -or
    -not (Select-String -LiteralPath $adapter1 -SimpleMatch -Pattern 'D3DPRASTERCAPS_ANISOTROPY' -Quiet) -or
    -not (Select-String -LiteralPath $adapter1 -SimpleMatch -Pattern 'MaxAnisotropy' -Quiet) -or
    -not (Select-String -LiteralPath $commonTexture1 -SimpleMatch -Pattern 'textureCompressionBC' -Quiet) -or
    -not (Select-String -LiteralPath $query1 -SimpleMatch -Pattern 'occlusionQueryPrecise' -Quiet) -or
    -not (Select-String -LiteralPath $query1 -SimpleMatch -Pattern 'pipelineStatisticsQuery' -Quiet) -or
    -not (Select-String -LiteralPath $fixed1 -SimpleMatch -Pattern 'if (m_vsKey.Data.Contents.VertexClipping)' -Quiet) -or
    -not (Select-String -LiteralPath $dxsoOptions1 -SimpleMatch -Pattern 'supportsClipDistance' -Quiet) -or
    -not (Select-String -LiteralPath $dxsoCompiler1 -SimpleMatch -Pattern 'm_moduleInfo.options.supportsClipDistance' -Quiet) -or
    -not (Select-String -LiteralPath $cmdlist1 -SimpleMatch -Pattern 'extHostQueryReset' -Quiet) -or
    -not (Select-String -LiteralPath $cmdlist1 -SimpleMatch -Pattern 'vkResetQueryPoolEXT' -Quiet) -or
    -not (Select-String -LiteralPath $cmdlist1 -SimpleMatch -Pattern 'vkCmdResetQueryPool' -Quiet) -or
    -not (Select-String -LiteralPath $vkAdapter1 -SimpleMatch -Pattern 'vkCreateDevice rejected forced' -Quiet) -or
    -not (Select-String -LiteralPath $unbound1 -SimpleMatch -Pattern 'core.features.imageCubeArray' -Quiet)) {
    throw "DXVK 1.10.3 source does not contain the WC3 optional-feature fallbacks"
}

# DXVK 1.10.3 vertex-input limit.  The limit is read from the physical device
# and the filter activates only when a declaration exceeds it.  Maleoon 910
# (limit 16, 18-attribute declaration) is the measured case.
$graphics1 = Join-Path $dxvk1 'src\dxvk\dxvk_graphics.cpp'
if (-not (Select-String -LiteralPath $graphics1 -SimpleMatch -Pattern 'filterUnused' -Quiet) -or
    -not (Select-String -LiteralPath $graphics1 -SimpleMatch -Pattern 'maxVertexInputAttributes' -Quiet) -or
    -not (Select-String -LiteralPath $graphics1 -SimpleMatch -Pattern 'm_vsIn & (1u << attribute.location())' -Quiet)) {
    throw "DXVK 1.10.3 source does not contain the vertex-input limit fix"
}

# DXVK 1.10.3 ARM64 bcmpeq backport.  This is the same NEON path as 3.1.1,
# upstream commit 3d584633, applied to the older tree's header.
$utilBitSource1 = Join-Path $dxvk1 'src\util\util_bit.h'
if (-not (Select-String -LiteralPath $utilBitSource1 -Pattern 'DXVK_ARCH_ARM64_NEON' -Quiet) -or
    -not (Select-String -LiteralPath $utilBitSource1 -Pattern 'vmaxvq_u32' -Quiet)) {
    throw "DXVK 1.10.3 source does not contain the ARM64 bcmpeq path"
}

# DXVK 1.10.3 startup diagnostics.  These are debug-level vendor log lines
# activated by DXVK_LOG_LEVEL=debug (ELF constructor before dxvk::Logger,
# repeated in wc3_dxvk_prepare()); they name the device-creation stage and
# the exact optional features that were dropped.
$interface1 = Join-Path $dxvk1 'src\d3d9\d3d9_interface.cpp'
$swapchain1diag = Join-Path $dxvk1 'src\d3d9\d3d9_swapchain.cpp'
$adapter1diag = Join-Path $dxvk1 'src\dxvk\dxvk_adapter.cpp'
if (-not (Select-String -LiteralPath $interface1 -SimpleMatch -Pattern 'WC3 D3D9: CreateDeviceEx' -Quiet) -or
    -not (Select-String -LiteralPath $device1 -SimpleMatch -Pattern 'WC3 D3D9: missing adapter core features' -Quiet) -or
    -not (Select-String -LiteralPath $device1 -SimpleMatch -Pattern 'WC3 D3D9: InitialReset: ResetSwapChain begin' -Quiet) -or
    -not (Select-String -LiteralPath $swapchain1diag -SimpleMatch -Pattern 'WC3 D3D9: Presenter extent=' -Quiet) -or
    -not (Select-String -LiteralPath $adapter1diag -SimpleMatch -Pattern 'WC3 DXVK: vkCreateDevice result=' -Quiet)) {
    throw "DXVK 1.10.3 source does not contain the WC3 debug tracing"
}

# Device profile 2026-11-11: the Android build defines _WIN32 for the DXVK
# shim, so DXVK's Windows timer branch (1 ms granularity, 4 ms + duration/6
# busy-wait) was compiled into the target.  At 60 FPS the presenter thread
# spun ~6.8 ms per frame and 66.85% of its CPU was clock_gettime.  Both trees
# must keep the Android absolute-clock_nanosleep path; fail early if a vendor
# refresh drops it.
$sleepHeader3 = Join-Path $dxvk3 'src\util\util_sleep.h'
$sleepSource3 = Join-Path $dxvk3 'src\util\util_sleep.cpp'
$fpsLimiter1 = Join-Path $dxvk1 'src\util\util_fps_limiter.cpp'
if (-not (Select-String -LiteralPath $sleepHeader3 -SimpleMatch -Pattern 'defined(_WIN32) && !defined(__ANDROID__)' -Quiet) -or
    -not (Select-String -LiteralPath $sleepSource3 -SimpleMatch -Pattern 'clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME' -Quiet) -or
    -not (Select-String -LiteralPath $fpsLimiter1 -SimpleMatch -Pattern 'clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME' -Quiet)) {
    throw "DXVK source does not contain the Android no-busy-wait pacing patch"
}

# Android's WSI reports VK_SUBOPTIMAL_KHR from vkQueuePresentKHR whenever the
# swap chain is not pre-rotated.  DXVK 3.1.1 treated every non-success result
# as dirty and recreated the whole swap chain per frame.  1.10.3's presenter
# accepted the result, but its D3D9 layer still recreated the swap chain from
# SynchronizePresent on the next frame.  Fail early if either path regresses.
$presenter3 = Join-Path $dxvk3 'src\dxvk\dxvk_presenter.cpp'
if (-not (Select-String -LiteralPath $presenter3 -SimpleMatch -Pattern 'if (m_acquireStatus < 0 || !m_swapchain)' -Quiet) -or
    -not (Select-String -LiteralPath $presenter3 -SimpleMatch -Pattern 'Presenter: VK_SUBOPTIMAL_KHR (surface is not pre-rotated), keeping swapchain' -Quiet)) {
    throw "DXVK 3.1.1 source does not contain the Android suboptimal-present patch"
}

# 3.1.1 has no D3D9-level present-status wait: DxvkDevice::presentImage is
# void and the D3D9 swapchain only inspects acquireNextImage status.  A
# SynchronizePresent-style check here would reintroduce the 1.10.3 bug, so
# fail the vendor refresh if one appears.
$swapchain3 = Join-Path $dxvk3 'src\d3d9\d3d9_swapchain.cpp'
if ((Select-String -LiteralPath $swapchain3 -SimpleMatch -Pattern 'SynchronizePresent' -Quiet) -or
    (Select-String -LiteralPath $swapchain3 -SimpleMatch -Pattern 'm_presentStatus' -Quiet)) {
    throw "DXVK 3.1.1 D3D9 layer contains a present-status recreation check"
}

$swapchain1 = Join-Path $dxvk1 'src\d3d9\d3d9_swapchain.cpp'
if (-not (Select-String -LiteralPath $swapchain1 -SimpleMatch -Pattern 'if (status != VK_SUCCESS && status != VK_SUBOPTIMAL_KHR)' -Quiet) -or
    -not (Select-String -LiteralPath $swapchain1 -SimpleMatch -Pattern 'the frame was displayed, so that result must not destroy' -Quiet)) {
    throw "DXVK 1.10.3 source does not contain the Android suboptimal-present fix"
}

# The low-latency fork is DXVK 3.1.1 plus upstream's framepacer.  It carries the
# same WC3 patch set, replayed by hand across the fork's changed files, so the
# same markers must survive a fork refresh.  The lock-free Vulkan loader setter
# is required here too: this archive does not link the 1.10.3 Win32 shim.
# The fork's new sync headers must keep the Android futex/std path, and the
# forced-compatibility option must recognize "ll" as well as "3".
$llFeatureSource = Join-Path $dxvkLL 'src\dxvk\dxvk_device_info.cpp'
$llCmdlistSource = Join-Path $dxvkLL 'src\dxvk\dxvk_cmdlist.h'
$llOptionsSource = Join-Path $dxvkLL 'src\dxvk\dxvk_options.cpp'
$llOptionsHeader = Join-Path $dxvkLL 'src\dxvk\dxvk_options.h'
$llDeviceHeader = Join-Path $dxvkLL 'src\dxvk\dxvk_device_info.h'
$llGraphicsSource = Join-Path $dxvkLL 'src\dxvk\dxvk_graphics.cpp'
$llContextSource = Join-Path $dxvkLL 'src\dxvk\dxvk_context.cpp'
$llShaderSource = Join-Path $dxvkLL 'src\dxvk\dxvk_shader.cpp'
$llShaderHeader = Join-Path $dxvkLL 'src\dxvk\dxvk_shader.h'
$llMemorySource = Join-Path $dxvkLL 'src\dxvk\dxvk_memory.cpp'
$llSleepSource = Join-Path $dxvkLL 'src\util\util_sleep.cpp'
$llPresenterSource = Join-Path $dxvkLL 'src\dxvk\dxvk_presenter.cpp'
$llSwapchainSource = Join-Path $dxvkLL 'src\d3d9\d3d9_swapchain.cpp'
$llFixedFunctionSource = Join-Path $dxvkLL 'src\d3d9\d3d9_fixed_function.cpp'
$llDeviceSource = Join-Path $dxvkLL 'src\d3d9\d3d9_device.cpp'
$llDeviceHeaderD3d9 = Join-Path $dxvkLL 'src\d3d9\d3d9_device.h'
$llLoaderSource = Join-Path $dxvkLL 'src\vulkan\vulkan_loader.cpp'
$llSyncSignalSource = Join-Path $dxvkLL 'src\util\sync\sync_signal.h'
$llSyncAtomicSource = Join-Path $dxvkLL 'src\util\sync\sync_atomic_signal.h'
$utilBitSourceLL = Join-Path $dxvkLL 'src\util\util_bit.h'
if (-not (Select-String -LiteralPath $llFeatureSource -SimpleMatch -Pattern 'storageBuffer8BitAccess, false' -Quiet) -or
    -not (Select-String -LiteralPath $llFeatureSource -SimpleMatch -Pattern 'khrMaintenance6, maintenance6, false' -Quiet) -or
    -not (Select-String -LiteralPath $llFeatureSource -SimpleMatch -Pattern 'm_ignoreMissingExtensions' -Quiet) -or
    -not (Select-String -LiteralPath $llFeatureSource -SimpleMatch -Pattern 'extMapMemoryPlaced' -Quiet) -or
    -not (Select-String -LiteralPath $llCmdlistSource -SimpleMatch -Pattern 'vkCmdBindDescriptorSets2KHR != nullptr' -Quiet) -or
    -not (Select-String -LiteralPath $llCmdlistSource -SimpleMatch -Pattern 'vkCmdPushConstants2KHR != nullptr' -Quiet) -or
    -not (Select-String -LiteralPath $llCmdlistSource -SimpleMatch -Pattern 'vkCmdBindIndexBuffer2KHR != nullptr' -Quiet) -or
    -not (Select-String -LiteralPath $llCmdlistSource -SimpleMatch -Pattern 'vkCmdSetDepthClipEnableEXT != nullptr' -Quiet) -or
    -not (Select-String -LiteralPath $llOptionsSource -SimpleMatch -Pattern 'lowMemoryPlaced' -Quiet) -or
    -not (Select-String -LiteralPath $llOptionsSource -SimpleMatch -Pattern 'ignoreMissingExtensions' -Quiet) -or
    -not (Select-String -LiteralPath $llOptionsHeader -SimpleMatch -Pattern 'ignoreMissingExtensions' -Quiet) -or
    -not (Select-String -LiteralPath $llDeviceHeader -SimpleMatch -Pattern 'm_ignoreMissingExtensions' -Quiet) -or
    -not (Select-String -LiteralPath $llOptionsSource -SimpleMatch -Pattern "forcedVersion[0] == 'l'" -Quiet) -or
    -not (Select-String -LiteralPath $llOptionsSource -SimpleMatch -Pattern 'useShaderModules' -Quiet) -or
    -not (Select-String -LiteralPath $llOptionsHeader -SimpleMatch -Pattern 'useShaderModules' -Quiet) -or
    -not (Select-String -LiteralPath $llShaderSource -SimpleMatch -Pattern 'useShaderModules' -Quiet) -or
    -not (Select-String -LiteralPath $llShaderSource -SimpleMatch -Pattern 'vkCreateShaderModule' -Quiet) -or
    -not (Select-String -LiteralPath $llShaderHeader -SimpleMatch -Pattern 'm_modules' -Quiet) -or
    -not (Select-String -LiteralPath $llGraphicsSource -SimpleMatch -Pattern 'extDepthClipEnable.depthClipEnable' -Quiet) -or
    -not (Select-String -LiteralPath $llContextSource -SimpleMatch -Pattern 'khrLoadStoreOpNone' -Quiet) -or
    -not (Select-String -LiteralPath $llDeviceSource -SimpleMatch -Pattern 'm_ffViewValid' -Quiet) -or
    -not (Select-String -LiteralPath $llDeviceHeaderD3d9 -SimpleMatch -Pattern 'm_ffCachedLights' -Quiet) -or
    -not (Select-String -LiteralPath $llMemorySource -SimpleMatch -Pattern 'wc3_lowmem.h' -Quiet) -or
    -not (Select-String -LiteralPath $llSleepSource -SimpleMatch -Pattern 'clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME' -Quiet) -or
    -not (Select-String -LiteralPath $llPresenterSource -SimpleMatch -Pattern 'keeping swapchain' -Quiet) -or
    -not (Select-String -LiteralPath $llPresenterSource -SimpleMatch -Pattern 'm_lastSignaled = frameId' -Quiet) -or
    (Select-String -LiteralPath $llPresenterSource -SimpleMatch -Pattern 'if (m_hasPresentWait) {' -Quiet) -or
    -not (Select-String -LiteralPath $llFixedFunctionSource -SimpleMatch -Pattern 'must be SPIR-V 1.3' -Quiet) -or
    -not (Select-String -LiteralPath $llLoaderSource -SimpleMatch -Pattern 'dxvk_set_vulkan_get_instance_proc_addr' -Quiet) -or
    -not (Select-String -LiteralPath $llSyncSignalSource -SimpleMatch -Pattern 'defined(_WIN32) && !defined(__ANDROID__)' -Quiet) -or
    -not (Select-String -LiteralPath $llSyncAtomicSource -SimpleMatch -Pattern 'defined(_WIN32) && !defined(__ANDROID__)' -Quiet) -or
    -not (Select-String -LiteralPath $utilBitSourceLL -SimpleMatch -Pattern 'DXVK_ARCH_ARM64_NEON' -Quiet) -or
    -not (Select-String -LiteralPath $utilBitSourceLL -SimpleMatch -Pattern 'vmaxvq_u32' -Quiet) -or
    -not (Select-String -LiteralPath $utilBitSourceLL -SimpleMatch -Pattern '__BYTE_ORDER__ && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__' -Quiet) -or
    -not (Select-String -LiteralPath $utilBitSourceLL -SimpleMatch -Pattern 'switch (size - idx)' -Quiet) -or
    (Select-String -LiteralPath $llSwapchainSource -SimpleMatch -Pattern 'SynchronizePresent' -Quiet) -or
    (Select-String -LiteralPath $llSwapchainSource -SimpleMatch -Pattern 'm_presentStatus' -Quiet)) {
    throw "DXVK low-latency source does not contain the WC3 3.1.1 patch set or the frame-queue drain fix"
}
$llFixedFunctionHeaderDir = Join-Path $dxvkLL 'build-win64-ucrt\src\d3d9\libd3d9.a.p'
foreach ($fixedFunctionName in @('vert', 'frag', 'frag_sample')) {
    $fixedFunctionHeader = Join-Path $llFixedFunctionHeaderDir "d3d9_fixed_function_$fixedFunctionName.h"
    if (-not (Test-Path $fixedFunctionHeader)) {
        throw "DXVK low-latency fixed-function shader header missing: $fixedFunctionHeader"
    }
    $fixedFunctionHeaderText = Get-Content -LiteralPath $fixedFunctionHeader -Raw
    if ($fixedFunctionHeaderText -notmatch '0x07230203,\s*0x00010300' -or
        $fixedFunctionHeaderText -notmatch 'SPIRV_VERSION 0x00010300u') {
        throw "DXVK low-latency fixed-function shader $fixedFunctionName is not SPIR-V 1.3"
    }
}
$llCompileCommands = Join-Path $dxvkLL 'build-win64-ucrt\compile_commands.json'
foreach ($llUnit in @('dxvk_hud_item_latency.cpp', 'dxvk_framepacer.cpp',
        'dxvk_framepacer_mode_low_latency.cpp', 'dxvk_calibrated_device_timestamps.cpp',
        'dxvk_calibrated_swapchain_timestamps.cpp')) {
    if (-not (Select-String -LiteralPath $llCompileCommands -SimpleMatch -Pattern $llUnit -Quiet)) {
        throw "DXVK low-latency build recipe is missing $llUnit"
    }
}

$buildRoot = Join-Path $root 'build\android\dxvk'
$obj1 = Join-Path $buildRoot 'obj\1.10.3'
$obj3 = Join-Path $buildRoot 'obj\3.1.1'
$objLL = Join-Path $buildRoot 'obj\low-latency'
$outDir = Join-Path $buildRoot $Variant
foreach ($d in @($obj1, $obj3, $objLL, $outDir, (Join-Path $buildRoot 'tmp'))) {
    New-Item -ItemType Directory -Force -Path $d | Out-Null
}
$warningState = Initialize-Wc3BuildWarningLog -Root $root -Kind 'dxvk' -Variant $Variant

# --stale-only compares only the .cpp timestamp against its object.  The
# low-memory patch adds fields to DxvkDeviceFeatures, so a header change must
# rebuild every translation unit, not just the edited one.
function Test-DxvkSourcesNewerThanObjects {
    param([string[]]$SourceRoots, [string]$ObjDir)
    $newestObj = Get-ChildItem -LiteralPath $ObjDir -Recurse -File -Filter '*.o' -ErrorAction SilentlyContinue |
        Sort-Object LastWriteTimeUtc -Descending | Select-Object -First 1
    if (-not $newestObj) { return $true }
    $newestSrc = Get-ChildItem -LiteralPath $SourceRoots -Recurse -File -ErrorAction SilentlyContinue |
        Where-Object { $_.Extension -in '.h', '.hpp', '.inl', '.c', '.cpp' } |
        Sort-Object LastWriteTimeUtc -Descending | Select-Object -First 1
    return [bool]($newestSrc -and ($newestSrc.LastWriteTimeUtc -gt $newestObj.LastWriteTimeUtc))
}

$tlsFlags = @('-fno-emulated-tls', '-ftls-model=global-dynamic')
$tlsStamp = $tlsFlags -join ' '

# Every renderer tree is compiled at -O2 or above; levels below -O2 are not
# accepted anywhere in the project.  -OptStage 0..3 stays accepted for
# command-line compatibility, but every value now selects the same -O2 policy
# for 1.10.3, 3.1.1 and low-latency.  -OptLevel overrides all three (O2 or O3
# only) for explicit A/B and profiling runs.
#
# The policy level is -O2 for every variant: every -O3 DXVK build so far killed
# the product during startup (EXIT_SELF 139), and the PGO profile is trained and
# consumed at -O2.
$stageLevel = 'O2'
$stage = if ($OptStage) { $OptStage } else { '0' }
switch ($stage) {
    '0' { $opt1 = $stageLevel; $opt3 = $stageLevel; $optLL = $stageLevel }
    '1' { $opt1 = $stageLevel; $opt3 = $stageLevel; $optLL = $stageLevel }
    '2' { $opt1 = $stageLevel; $opt3 = $stageLevel; $optLL = $stageLevel }
    '3' { $opt1 = $stageLevel; $opt3 = $stageLevel; $optLL = $stageLevel }
    default { throw "bad optimization stage: $stage" }
}
if ($OptLevel) { $opt1 = $OptLevel; $opt3 = $OptLevel; $optLL = $OptLevel }
# Every input that changes the object file belongs in the stamp, otherwise a
# cached object is silently reused under a different policy.  Besides the
# optimization level and the TLS model that means the API level, the NDK (it
# supplies clang and sysroot), the two WC3-local build tools that build the
# command line, and the replayed Meson recipe of that tree.
function Get-FileSha256 {
    param([string]$Path)
    (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToLower()
}
$probeSha = Get-FileSha256 (Join-Path $root 'tools\lift\csrc_local\dxvk_android_probe.c')
$isolateSha = Get-FileSha256 (Join-Path $root 'tools\lift\csrc_local\dxvk_isolate_archive_elf.c')
$stampBase = "api=$Api ndk=$($ndkInfo.Root) probe=$probeSha isolate=$isolateSha $tlsStamp"
$stamp1 = "opt=$opt1 recipe=$(Get-FileSha256 (Join-Path $dxvk1 'build-win64-ucrt\compile_commands.json')) $stampBase"
$stamp3 = "opt=$opt3 recipe=$(Get-FileSha256 (Join-Path $dxvk3 'build-win64-ucrt\compile_commands.json')) $stampBase"
$stampLL = "opt=$optLL recipe=$(Get-FileSha256 (Join-Path $dxvkLL 'build-win64-ucrt\compile_commands.json')) $stampBase"

# Objects and their cache are shared across variants and stages, so the
# codegen policy (optimization level and TLS model) is part of a per-tree
# stamp.  A stamp change invalidates only that tree, not all three.
function Test-DxvkStageStale {
    param([string]$ObjDir, [string]$Stamp, [string]$Name)
    $stampPath = Join-Path $ObjDir 'build-flags.txt'
    $current = if (Test-Path -LiteralPath $stampPath) {
        (Get-Content -LiteralPath $stampPath -Raw).Trim()
    } else { '' }
    if ($current -ne $Stamp) {
        Write-Host "[dxvk] $Name codegen policy changed or object cache is new; forcing full rebuild"
        return $true
    }
    Remove-Item -LiteralPath (Join-Path $ObjDir 'tls-flags.txt') -ErrorAction SilentlyContinue
    return $false
}

$full1 = [bool]$Full
$full3 = [bool]$Full
$fullLL = [bool]$Full
if (Test-DxvkStageStale -ObjDir $obj1 -Stamp $stamp1 -Name '1.10.3') { $full1 = $true }
if (Test-DxvkStageStale -ObjDir $obj3 -Stamp $stamp3 -Name '3.1.1') { $full3 = $true }
if (Test-DxvkStageStale -ObjDir $objLL -Stamp $stampLL -Name 'low-latency') { $fullLL = $true }
foreach ($tree in @(
        @{ Name = '1.10.3'; Root = $dxvk1; Obj = $obj1; Full = $full1 },
        @{ Name = '3.1.1'; Root = $dxvk3; Obj = $obj3; Full = $full3 },
        @{ Name = 'low-latency'; Root = $dxvkLL; Obj = $objLL; Full = $fullLL })) {
    if ($tree.Full) { continue }
    if (Test-DxvkSourcesNewerThanObjects -SourceRoots @($tree.Root, $shim) -ObjDir $tree.Obj) {
        Write-Host "[dxvk] $($tree.Name) source or header newer than cached objects; forcing full rebuild"
        if ($tree.Name -eq '1.10.3') { $full1 = $true }
        elseif ($tree.Name -eq '3.1.1') { $full3 = $true }
        else { $fullLL = $true }
    }
}

$debug = ($Variant -eq 'debug')
$graphicsDebug = $false
$dxvkDebug = $false
if ($debug) {
    $tagPath = Join-Path $root 'config\debug_tags.txt'
    if (Test-Path $tagPath) {
        # Strip comments per line.  Joining the whole file first would let the
        # first '#' swallow every tag after it.
        $tags = @(Get-Content -LiteralPath $tagPath | ForEach-Object {
            ($_ -replace '#.*', '').Trim()
        } | Where-Object { $_ }) -join ';'
        $graphicsDebug = [bool]($tags -match '(^|[\s;,])GRAPHICS([\s;,]|$)')
        $dxvkDebug = [bool]($tags -match '(^|[\s;,])DXVK_DEBUG([\s;,]|$)')
    }
}
$debugFlags = @()
if ($debug) { $debugFlags += '-DWC3_DEBUG=1' }
if ($graphicsDebug) { $debugFlags += '-DWC3_DEBUG_GRAPHICS=1' }
if ($dxvkDebug) { $debugFlags += '-DWC3_DEBUG_DXVK_DEBUG=1' }

Write-Host "[dxvk] variant $Variant api $Api -> $outDir"
Write-Host "[dxvk] opt stage $stage`: 1.10.3=-$opt1 3.1.1=-$opt3 low-latency=-$optLL"
Write-Host "[dxvk] ndk $($ndkInfo.Root)"
Write-Host "[dxvk] ccache $ccache"

$probe = Join-Path $root 'build\lift-tools\dxvk_android_probe.exe'
if (-not (Test-Path $probe)) {
    throw "dxvk_android_probe.exe missing; run tools/lift/build_tools.ps1"
}
$probeArgs = @('--dxvk', $dxvk1, '--ndk', $ndkInfo.Root,
    '--api', $Api, '--objdir', $obj1, '--codegen', '--jobs', $Jobs,
    '--ccache', $ccache, '--opt-level', $opt1)
if (-not $full1) { $probeArgs += '--stale-only' }
Write-Host "[dxvk] compiling 1.10.3 objects (-$opt1)"
Invoke-Native $probe $probeArgs 'dxvk-1.10.3-compile'
if ($script:LastNativeExit -ne 0) { throw "DXVK 1.10.3 object build failed: $script:LastNativeExit" }

$probeArgs3 = @('--dxvk', $dxvk3, '--ndk', $ndkInfo.Root,
    '--api', $Api, '--objdir', $obj3, '--codegen', '--jobs', $Jobs,
    '--ccache', $ccache, '--opt-level', $opt3)
if (-not $full3) { $probeArgs3 += '--stale-only' }
Write-Host "[dxvk] compiling 3.1.1 objects (-$opt3)"
Invoke-Native $probe $probeArgs3 'dxvk-3.1.1-compile'
if ($script:LastNativeExit -ne 0) { throw "DXVK 3.1.1 object build failed: $script:LastNativeExit" }

$probeArgsLL = @('--dxvk', $dxvkLL, '--ndk', $ndkInfo.Root,
    '--api', $Api, '--objdir', $objLL, '--codegen', '--jobs', $Jobs,
    '--ccache', $ccache, '--opt-level', $optLL)
if (-not $fullLL) { $probeArgsLL += '--stale-only' }
Write-Host "[dxvk] compiling low-latency objects (-$optLL)"
Invoke-Native $probe $probeArgsLL 'dxvk-low-latency-compile'
if ($script:LastNativeExit -ne 0) { throw "DXVK low-latency object build failed: $script:LastNativeExit" }

$objects1 = @(Get-ChildItem $obj1 -File -Filter '*.o' | ForEach-Object { $_.FullName })
$objects3 = @(Get-ChildItem $obj3 -File -Filter '*.o' | ForEach-Object { $_.FullName })
$objectsLL = @(Get-ChildItem $objLL -File -Filter '*.o' | ForEach-Object { $_.FullName })
if ($objects1.Count -lt 100) { throw "only $($objects1.Count) DXVK 1.10.3 objects; run with -Full" }
if ($objects3.Count -lt 190) { throw "only $($objects3.Count) DXVK 3.1.1 objects; run with -Full" }
if ($objectsLL.Count -lt 201) { throw "only $($objectsLL.Count) DXVK low-latency objects; run with -Full" }
Set-Content -LiteralPath (Join-Path $obj1 'build-flags.txt') -Value $stamp1 -NoNewline
Set-Content -LiteralPath (Join-Path $obj3 'build-flags.txt') -Value $stamp3 -NoNewline
Set-Content -LiteralPath (Join-Path $objLL 'build-flags.txt') -Value $stampLL -NoNewline

# ---- Win32 surface -------------------------------------------------------
$win32Src = Join-Path $shim 'dxvk_win32.cpp'
$win32Obj = Join-Path $outDir 'dxvk_win32.o'
$commonFlags = @(
    "--target=aarch64-linux-android$Api",
    "--sysroot=$($ndkInfo.Sysroot)",
    '-std=c++17', '-O2', '-fPIC', '-fshort-wchar', '-fdeclspec',
    '-DNOMINMAX', '-D_WIN32_WINNT=0xa00',
    '-I', $shim, '-I', $directx,
    '-fno-emulated-tls', '-ftls-model=global-dynamic'
) + $debugFlags
$wrapper = Join-Path $root 'build\lift-tools\ccache_wrapper.exe'
if (-not (Test-Path $wrapper)) {
    throw "ccache_wrapper.exe missing; run tools/lift/build_tools.ps1"
}
# The shim object is per variant (it carries the WC3_DEBUG tags), but the API
# level, the NDK and the sources are not in the variant path.  Record them so a
# changed toolchain or shim source cannot silently reuse an old object.
$shimStamp = Join-Path $outDir 'dxvk_win32.build-flags.txt'
$shimStampValue = "api=$Api ndk=$($ndkInfo.Root) " +
    "shim=$(Get-FileSha256 $win32Src) lowmem=$(Get-FileSha256 $lowmemHeader) $tlsStamp"
$needsShim = [bool]$Full -or -not (Test-Path $win32Obj) -or
    -not (Test-Path $shimStamp) -or
    ((Get-Content -LiteralPath $shimStamp -Raw).Trim() -ne $shimStampValue) -or
    ((Get-Item $win32Src).LastWriteTimeUtc -gt (Get-Item $win32Obj).LastWriteTimeUtc) -or
    ((Get-Item $lowmemHeader).LastWriteTimeUtc -gt (Get-Item $win32Obj).LastWriteTimeUtc)
if ($needsShim) {
    Write-Host "[dxvk] compiling dxvk_win32.cpp ($Variant)"
    Invoke-Native $wrapper (@($ccache, $ndkInfo.ClangXX) + $commonFlags + @('-c', $win32Src, '-o', $win32Obj)) 'dxvk-win32'

    if ($script:LastNativeExit -ne 0) { throw "dxvk_win32.cpp failed: $script:LastNativeExit" }
    Set-Content -LiteralPath $shimStamp -Value $shimStampValue -NoNewline
}

# ---- static archives and symbol isolation --------------------------------
$archive1 = Join-Path $outDir 'libdxvk1.a'
$archive3 = Join-Path $outDir 'libdxvk3.a'
$archiveLL = Join-Path $outDir 'libdxvkll.a'
$iso1 = Join-Path $outDir 'libdxvk1_iso.a'
$iso3 = Join-Path $outDir 'libdxvk3_iso.a'
$isoLL = Join-Path $outDir 'libdxvkll_iso.a'
foreach ($a in @($archive1, $archive3, $archiveLL, $iso1, $iso3, $isoLL)) {
    if (Test-Path $a) { Remove-Item $a -Force }
}
$ar = Join-Path $ndkInfo.Bin 'llvm-ar.exe'
Write-Host "[dxvk] archiving $($objects1.Count) 1.10.3 objects -> $archive1"
Invoke-Native $ar (@('rcs', $archive1) + $objects1 + @($win32Obj)) 'dxvk-archive-1.10.3'
if ($script:LastNativeExit -ne 0) { throw 'llvm-ar failed for DXVK 1.10.3' }
Write-Host "[dxvk] archiving $($objects3.Count) 3.1.1 objects -> $archive3"
Invoke-Native $ar (@('rcs', $archive3) + $objects3) 'dxvk-archive-3.1.1'
if ($script:LastNativeExit -ne 0) { throw 'llvm-ar failed for DXVK 3.1.1' }
Write-Host "[dxvk] archiving $($objectsLL.Count) low-latency objects -> $archiveLL"
Invoke-Native $ar (@('rcs', $archiveLL) + $objectsLL) 'dxvk-archive-low-latency'
if ($script:LastNativeExit -ne 0) { throw 'llvm-ar failed for DXVK low-latency' }

$oldTemp = $env:TEMP
$oldTmp = $env:TMP
$env:TEMP = Join-Path $buildRoot 'tmp'
$env:TMP = $env:TEMP
try {
    $env:AR = Join-Path $ndkInfo.Bin 'llvm-ar.exe'
    $env:NM = Join-Path $ndkInfo.Bin 'llvm-nm.exe'
    $env:OBJCOPY = Join-Path $ndkInfo.Bin 'llvm-objcopy.exe'
    $isolate = Join-Path $root 'build\lift-tools\dxvk_isolate_archive_elf.exe'
    if (-not (Test-Path $isolate)) {
        throw "dxvk_isolate_archive_elf.exe missing; run tools/lift/build_tools.ps1"
    }
    Write-Host "[dxvk] isolating 1.10.3 symbols -> $iso1"
    Invoke-Native $isolate @('wc3_dxvk1_', $iso1, $archive1) 'dxvk-isolate-1.10.3'
    if ($script:LastNativeExit -ne 0) { throw "DXVK 1.10.3 symbol isolation failed: $script:LastNativeExit" }
    Write-Host "[dxvk] isolating 3.1.1 symbols -> $iso3"
    Invoke-Native $isolate @('wc3_dxvk3_', $iso3, $archive3) 'dxvk-isolate-3.1.1'
    if ($script:LastNativeExit -ne 0) { throw "DXVK 3.1.1 symbol isolation failed: $script:LastNativeExit" }
    Write-Host "[dxvk] isolating low-latency symbols -> $isoLL"
    Invoke-Native $isolate @('wc3_dxvkll_', $isoLL, $archiveLL) 'dxvk-isolate-low-latency'
    if ($script:LastNativeExit -ne 0) { throw "DXVK low-latency symbol isolation failed: $script:LastNativeExit" }
} finally {
    $env:TEMP = $oldTemp
    $env:TMP = $oldTmp
}

$nm = Join-Path $ndkInfo.Bin 'llvm-nm.exe'
foreach ($a in @($iso1, $iso3, $isoLL)) {
    if (-not (Test-Path $a)) { throw "DXVK archive was not produced: $a" }
    $refs = & $nm -u $a 2>$null
    if ($LASTEXITCODE -ne 0) { throw "llvm-nm failed for DXVK archive: $a" }
    if ($refs -match '__emutls_get_address') {
        throw "DXVK archive still references emulated TLS: $a"
    }
    Write-Host "[dxvk] $(Split-Path -Leaf $a) $((Get-Item $a).Length) bytes"
}
Complete-Wc3BuildWarningLog -Status ok -ExitCode 0
Write-Host "[dxvk] built ($Variant)"
return
