# Build the canonical Android arm64 native product library.
#
# This script only invokes the new tree's CMake target.  It does not run any
# script from the old working tree.  Exit codes: 0 built, 1 failure,
# 2 unavailable (SDK/NDK/CMake or the GameActivity AAR is missing).
#
# ADR-030 / BV-3: -Variant is the single atomic input.  It selects the output
# directory, WC3_DEBUG and the diagnostic tag set, so the native half of an
# APK can no longer disagree with its Gradle half.  There are exactly two
# variants: release and debug.  Release is the optimized product (O3, ThinLTO,
# PGO and the layout/visibility profile); debug stays optimised too (BV-1.1),
# but keeps O2 and the conservative code generation.
#
# Release consumes a merged PGO profile by default.  The training pass is not
# a third variant: -Variant release -Pgo generate writes to
# build/android_app/release-pgo and produces wc3-release-pgo.apk, which is used
# only to collect counters.  build_release.ps1 runs the two stages.
#
# There is deliberately no -Clean switch; delete build\android_app\<variant>
# and build\android\dxvk by hand if a true clean rebuild is required.
#
# All native variants automatically use whichever distributed workers are
# reachable: IDEAPAD and/or the hotspot phone.  Each is optional, and the
# normal local path runs when neither is available.  Release uses IDEAPAD by
# default and excludes the phone unless WC3_DIST_PHONE_OPTIMIZED=1.
# Debug-info commands still compile locally by construction.  Release also
# allows PGO/LTO commands; a final release build copies its merged profile to
# IDEAPAD before compiling when IDEAPAD is used.  See tools/dist/README.md.
# Set WC3_DIST_AUTO=0 for a forced local build, WC3_DIST_IDEAPAD=0 to use the
# phone only, or WC3_DIST_PHONE=0 to use IDEAPAD only.

[CmdletBinding()]
param(
    [ValidateSet('release', 'debug')]
    [string]$Variant = 'release',
    [string]$GamesActivityAar = '',
    [string]$AdrenotoolsDir = '',
    # Release is the optimized product: ThinLTO plus a two-stage PGO profile.
    # 'generate' is the internal on-device training pass (no LTO, separate
    # build directory and APK); the default 'use' consumes the merged profile.
    # 'off' is an explicit optimized-no-PGO A/B build.
    [ValidateSet('off', 'generate', 'use')]
    [string]$Pgo = 'off',
    [string]$PgoProfile = 'build/pgo/wc3.profdata',
    [string]$PgoRawDir = '/data/data/wc3.recomp/files/pgo',
    # Instrumentation kind.  Release defaults to IRPGO; 'instr' is retained
    # only for reproducing the historical front-end profile.
    [ValidateSet('instr', 'ir')]
    [string]$PgoKind = 'instr',
    # Release-only code generation profile.  These parameters are rejected for
    # debug so the diagnostic build keeps its conservative code generation.
    [ValidateSet('O2', 'O3')]
    [string]$OptLevel = 'O2',
    [ValidateSet('', 'O2', 'O3')]
    [string]$CorpusOptLevel = '',
    # Explicit AArch64 ISA baseline.  arm64-v8a only guarantees ARMv8.0+NEON,
    # so the default build keeps that baseline.  armv8.2-a+dotprod+fp16 is the
    # opt-in modern profile for devices that advertise the features; it must
    # not become the default without an ADR and a device-park decision.  An
    # explicit -Arch is accepted for debug too, because testing that profile
    # is the reason the switch exists.
    [string]$Arch = '',
    [string]$Mtune = '',
    [switch]$OmitFramePointer,
    [switch]$SplitMachineFunctions,
    [ValidateSet('none', 'hfsort', 'cdsort')]
    [string]$CallGraphSort = 'none',
    [ValidateSet('O2', 'O3')]
    [string]$LtoOptLevel = 'O2',
    [switch]$LtoWholeProgramVisibility,
    [switch]$NoThinLtoCache,
    [switch]$EmitRelocs,
    [switch]$Polly,
    [switch]$MachineOutliner,
    [switch]$HiddenVisibility,
    [switch]$NoSemanticInterposition,
    [string]$SymbolOrderFile = '',
    # Product builds require the relifted corpus.  The prebuilt legacy corpus
    # predates the current CPU ABI and is not a linkable product input.
    [string]$CorpusRoot = 'build/corpus-full',
    # Default: reuse the corpus while its sealed identity and lifter stamp
    # match; relift the default corpus when they do not.  A custom -CorpusRoot
    # is never deleted unless -Relift is explicit.
    [switch]$Relift,
    [switch]$NoRelift,
    # O-52: initial-exec is rejected by bionic for a dlopen'ed app library.
    # Only global-dynamic is accepted; the switch remains so old A/B commands
    # fail loudly instead of silently changing TLS models.
    [ValidateSet('global-dynamic')]
    [string]$TlsModel = 'global-dynamic',
    # O-55: opt-out A/B only.  The default keeps the NDK stack canary and
    # Fortify on every non-corpus target.  This is a security control, not a
    # performance optimization.
    [switch]$NoHostHardening,
    # W3L/PvPGN/rubattle compat profile.  The default is rubattle so a plain
    # product build can log in to rubattle.net without an extra flag; off is
    # the explicit exact baseline.
    [ValidateSet('auto', 'rubattle', 'pvpgn', 'off')]
    [string]$W3LCompat = 'rubattle',
    [ValidateRange(30, 255)]
    [int]$W3LLatency = 100,
    # 12/24/40 selection / adaptive panel (gameplay/UI, not HLE).  The
    # profile is structural (fixed 40-entry layout, replaced helpers, changed
    # save stream), so a runtime cap of 12 cannot restore the original game.
    # It is an explicit debug-only lab opt-in: auto and off both keep the
    # exact unpatched 12-unit corpus, release rejects on, and the on profile
    # also refuses turn start unless WC3_SELECTION_CAP is 24/40 and blocks
    # every guest network socket (LAN and internet).  The headless DUT never
    # receives this profile.
    # The alias keeps older -Selection24 invocations working.
    [Alias('Selection24')]
    [ValidateSet('auto', 'on', 'off')]
    [string]$Selection = 'auto',
    [string]$CMakeArgs = '',
    [string]$NativeBuildArgs = '',
    # DXVK codegen policy (BP-13.8).  Empty keeps the build_dxvk.ps1 default:
    # -O2 for every renderer tree; levels below -O2 are rejected.  See
    # third_party/dxvk/README.md, "Codegen policy".
    [ValidateSet('', '0', '1', '2', '3')]
    [string]$DxvkOptStage = '',
    [ValidateSet('', 'O2', 'O3')]
    [string]$DxvkOptLevel = ''
)

$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
. (Join-Path $root 'tools\build_warnings.ps1')
# Release and debug builds automatically use the IDEAPAD distcc worker when it
# is reachable.  A failed probe is a normal local build; see tools/dist/README.md.
. (Join-Path $root 'tools\dist\distributed_env.ps1')

function ConvertTo-CMakeBool {
    param([bool]$Value)
    if ($Value) { return 'ON' }
    return 'OFF'
}
$isDebug = $Variant -eq 'debug'
$isRelease = -not $isDebug
if ($isDebug -and $Pgo -ne 'off') {
    throw "-Pgo is only valid with -Variant release"
}
if ($isRelease -and -not $PSBoundParameters.ContainsKey('Pgo')) {
    $Pgo = 'use'
}
$isProfileBuild = $Pgo -eq 'generate'
$isFinalRelease = $isRelease -and -not $isProfileBuild
# The training pass keeps WC3_VARIANT=release but gets its own directory and
# artifact suffix so it can never overwrite the final release product.
$artifactVariant = if ($isProfileBuild) { 'release-pgo' } else { $Variant }

# Arch is an explicit ISA override, not a release code-generation profile:
# both variants must be able to build and run the same opt-in target for an
# A/B or a device check.  Everything else in this list stays release-only.
$experimentalParams = @(
    'PgoKind', 'OptLevel', 'CorpusOptLevel', 'Mtune', 'OmitFramePointer',
    'SplitMachineFunctions', 'CallGraphSort', 'LtoOptLevel',
    'LtoWholeProgramVisibility', 'NoThinLtoCache', 'EmitRelocs', 'Polly',
    'MachineOutliner', 'HiddenVisibility', 'NoSemanticInterposition',
    'SymbolOrderFile'
)
if ($isDebug) {
    foreach ($name in $experimentalParams) {
        if ($PSBoundParameters.ContainsKey($name)) {
            throw "-$name is only valid with -Variant release; debug keeps " +
                  'its conservative code generation'
        }
    }
}
if ($Arch -and $Arch -notmatch '^[A-Za-z0-9+_.-]+$') {
    throw "-Arch contains unsupported characters: '$Arch'"
}
if ($Mtune -and $Mtune -notmatch '^[A-Za-z0-9+_.-]+$') {
    throw "-Mtune contains unsupported characters: '$Mtune'"
}

# Variant defaults.  Release is the measured O3/IRPGO profile; the training
# build keeps the same base code-generation and instrumentation flags so its
# counters map to the final build, but it skips LTO and machine-function
# splitting.
$effectivePgoKind = if ($PSBoundParameters.ContainsKey('PgoKind')) {
    $PgoKind
} elseif ($isRelease) {
    'ir'
} else {
    'instr'
}
$effectiveOptLevel = if ($PSBoundParameters.ContainsKey('OptLevel')) {
    $OptLevel
} elseif ($isRelease) {
    'O3'
} else {
    'O2'
}
$effectiveCorpusOptLevel = if ($PSBoundParameters.ContainsKey('CorpusOptLevel')) {
    $CorpusOptLevel
} else {
    $effectiveOptLevel
}
if (-not $effectiveCorpusOptLevel) {
    $effectiveCorpusOptLevel = $effectiveOptLevel
}
# The default target is plain armv8-a.  NEON is mandatory in the arm64-v8a
# ABI, so the old +simd spelling added nothing to the generated code.  The
# opt-in modern profile (-Arch armv8.2-a+dotprod+fp16) stays a deliberate
# choice; the default is the same ISA baseline for both variants, and an
# explicit -Arch overrides it for either one.
$effectiveArch = if ($PSBoundParameters.ContainsKey('Arch')) {
    $Arch
} else {
    'armv8-a'
}
# -mtune changes scheduling only, never the ISA baseline.  The test device is
# Cortex-X2/A710/A510; A710 is the closest widely accepted NDK tune target.
$effectiveMtune = if ($PSBoundParameters.ContainsKey('Mtune')) {
    $Mtune
} elseif ($isRelease) {
    'cortex-a710'
} else {
    ''
}
$effectiveOmitFramePointer = if ($PSBoundParameters.ContainsKey('OmitFramePointer')) {
    [bool]$OmitFramePointer
} elseif ($isRelease) {
    $true
} else {
    $false
}
$effectiveSplitMachineFunctions =
    if ($PSBoundParameters.ContainsKey('SplitMachineFunctions')) {
        [bool]$SplitMachineFunctions
    } elseif ($isFinalRelease -and $Pgo -eq 'use') {
        $true
    } else {
        $false
    }
$effectiveCallGraphSort = if ($PSBoundParameters.ContainsKey('CallGraphSort')) {
    $CallGraphSort
} elseif ($isFinalRelease) {
    'cdsort'
} else {
    'none'
}
$effectiveLtoOptLevel = if ($PSBoundParameters.ContainsKey('LtoOptLevel')) {
    $LtoOptLevel
} elseif ($isFinalRelease) {
    'O3'
} else {
    'O2'
}
$effectiveLtoWholeProgramVisibility =
    if ($PSBoundParameters.ContainsKey('LtoWholeProgramVisibility')) {
        [bool]$LtoWholeProgramVisibility
    } elseif ($isFinalRelease) {
        $true
    } else {
        $false
    }
$effectiveThinLtoCache = if ($PSBoundParameters.ContainsKey('NoThinLtoCache')) {
    -not [bool]$NoThinLtoCache
} elseif ($isFinalRelease) {
    $true
} else {
    $false
}
$effectiveEmitRelocs = if ($PSBoundParameters.ContainsKey('EmitRelocs')) {
    [bool]$EmitRelocs
} else {
    $false
}
$effectivePolly = if ($PSBoundParameters.ContainsKey('Polly')) {
    [bool]$Polly
} elseif ($isRelease) {
    # Polly is part of the release profile by default, including the PGO
    # training pass.  It can be disabled explicitly with -Polly:$false when
    # isolating a suspected FP/codegen regression.
    $true
} else {
    $false
}
# The AArch64 machine outliner removes the call_outline per-function growth
# without touching the generated C and is enabled for release by explicit
# user request.  -MachineOutliner:$false keeps the PM-19 A/B path open; the
# debug variant keeps it off with the rest of the conservative profile.
$effectiveMachineOutliner =
    if ($PSBoundParameters.ContainsKey('MachineOutliner')) {
        [bool]$MachineOutliner
    } elseif ($isRelease) {
        $true
    } else {
        $false
    }
$effectiveHiddenVisibility = if ($PSBoundParameters.ContainsKey('HiddenVisibility')) {
    [bool]$HiddenVisibility
} elseif ($isRelease) {
    $true
} else {
    $false
}
$effectiveNoSemanticInterposition =
    if ($PSBoundParameters.ContainsKey('NoSemanticInterposition')) {
        [bool]$NoSemanticInterposition
    } elseif ($isRelease) {
        $true
    } else {
        $false
    }
$effectiveSymbolOrderFile = if ($PSBoundParameters.ContainsKey('SymbolOrderFile')) {
    $SymbolOrderFile
} else {
    ''
}

if ($effectiveSplitMachineFunctions -and $Pgo -ne 'use') {
    throw '-SplitMachineFunctions requires -Pgo use; the split decision ' +
          'needs a profile'
}
if (-not $isFinalRelease -and $effectiveCallGraphSort -ne 'none') {
    throw '-CallGraphSort requires the final release build with ThinLTO'
}
if (-not $isFinalRelease -and $effectiveLtoWholeProgramVisibility) {
    throw '-LtoWholeProgramVisibility requires final release ThinLTO'
}
if (-not $isFinalRelease -and $effectiveThinLtoCache) {
    throw 'ThinLTO cache requires final release ThinLTO'
}
if ($effectiveSymbolOrderFile) {
    $orderPath = if ([IO.Path]::IsPathRooted($effectiveSymbolOrderFile)) {
        $effectiveSymbolOrderFile
    } else {
        Join-Path $root $effectiveSymbolOrderFile
    }
    if (-not (Test-Path -LiteralPath $orderPath)) {
        throw "symbol ordering file not found: $orderPath"
    }
    $effectiveSymbolOrderFile =
        ((Resolve-Path -LiteralPath $orderPath).Path) -replace '\\', '/'
}


# BV-5.3: the debug tag list lives in config/debug_tags.txt, not in this
# script.  The file is parsed here so a build only needs the variant; there is
# no command-line tag override.  Tags are checked against the single registry
# in wc3_debug.h so a typo cannot silently disable a subsystem.
function Get-DeclaredDebugTags {
    param([string]$HeaderPath)
    if (-not (Test-Path -LiteralPath $HeaderPath)) {
        throw "debug tag registry not found: $HeaderPath"
    }
    $known = @{}
    $text = [IO.File]::ReadAllText($HeaderPath)
    foreach ($m in [regex]::Matches($text,
                '#define\s+WC3_DEBUG_([A-Za-z0-9_]+)')) {
        $known[$m.Groups[1].Value.ToUpperInvariant()] = $true
    }
    return $known
}

function ConvertTo-DebugTagList {
    param(
        [string]$Text,
        [string]$Source,
        [hashtable]$Known
    )
    $tags = New-Object System.Collections.Generic.List[string]
    foreach ($line in ($Text -split "`r?`n")) {
        $line = $line -replace '#.*$', ''
        foreach ($piece in ($line -split '[;,\s]+')) {
            $tag = $piece.Trim().ToUpperInvariant()
            if (-not $tag) { continue }
            if ($tag.StartsWith('WC3_DEBUG_')) {
                $tag = $tag.Substring('WC3_DEBUG_'.Length)
            }
            if (-not $Known.ContainsKey($tag)) {
                throw "unknown debug tag '$piece' in $Source; " +
                      'declare it in runtime/diag/wc3_debug.h'
            }
            if (-not $tags.Contains($tag)) {
                $tags.Add($tag)
            }
        }
    }
    return $tags
}

function Read-DebugTagsFile {
    param(
        [string]$Path,
        [hashtable]$Known
    )
    if (-not (Test-Path -LiteralPath $Path)) {
        throw "debug tag file not found: $Path"
    }
    $text = [IO.File]::ReadAllText($Path)
    return @(ConvertTo-DebugTagList -Text $text -Source $Path -Known $Known)
}

# Resolve the tag set before the first side effect (SDK checks, AAR
# extraction).  A broken tag file must fail the build before it touches
# output.
if (-not $isDebug) {
    $DebugTags = ''
} else {
    $tagPath = Join-Path $root 'config\debug_tags.txt'
    $knownTags = Get-DeclaredDebugTags `
        -HeaderPath (Join-Path $root 'runtime\diag\wc3_debug.h')
    $tagList = @(Read-DebugTagsFile -Path $tagPath -Known $knownTags)
    $DebugTags = $tagList -join ';'
    Write-Host "[app] debug_tags '$DebugTags' (from $tagPath)"
}

if ($Relift -and $NoRelift) {
    throw '-Relift and -NoRelift are mutually exclusive'
}
if ($CorpusRoot) {
    $corpusPath = if ([IO.Path]::IsPathRooted($CorpusRoot)) {
        $CorpusRoot
    } else {
        Join-Path $root $CorpusRoot
    }
    if (Test-Path -LiteralPath $corpusPath) {
        $CorpusRoot = (Resolve-Path -LiteralPath $corpusPath).Path
    } else {
        # corpus_ensure.py creates the default corpus when it is stale or
        # missing; a custom path still has to be supplied by the caller.
        $CorpusRoot = [IO.Path]::GetFullPath($corpusPath)
    }
    $python = Get-Command python -ErrorAction SilentlyContinue
    if (-not $python) {
        $python = Get-Command python3 -ErrorAction SilentlyContinue
    }
    if (-not $python) {
        throw 'python not found (needed for the corpus lifecycle check)'
    }
    $ensureMode = if ($Relift) {
        '--relift'
    } elseif ($NoRelift) {
        '--no-relift'
    } else {
        $defaultCorpus = [IO.Path]::GetFullPath((Join-Path $root 'build/corpus-full'))
        if ([IO.Path]::GetFullPath($CorpusRoot) -ieq $defaultCorpus) {
            '--ensure'
        } else {
            '--no-relift'
        }
    }
    & $python.Source (Join-Path $root 'tools/lift/corpus_ensure.py') `
        --root $root --corpus $CorpusRoot $ensureMode
    if ($LASTEXITCODE -ne 0) {
        throw 'corpus ensure failed'
    }
}

# The compat profile edits generated C, so it needs the relifted corpus.  An
# explicit rubattle/pvpgn request without -CorpusRoot is a caller error, not a
# silent downgrade to the baseline.
$w3lProfile = 'rubattle'
switch ($W3LCompat) {
    'off' { $w3lCompatValue = 'OFF' }
    'pvpgn' { $w3lCompatValue = 'ON'; $w3lProfile = 'pvpgn' }
    'rubattle' { $w3lCompatValue = 'ON' }
    default {
        $w3lCompatValue = if ($CorpusRoot) { 'ON' } else { 'OFF' }
    }
}
if ($w3lCompatValue -eq 'ON' -and -not $CorpusRoot) {
    Write-Host '[app] -W3LCompat rubattle/pvpgn requires -CorpusRoot'
    exit 1
}

# The selection profile edits generated C too, so an explicit on without a
# corpus is a caller error.  auto is always OFF: the selection corpus cannot
# serve the standard 12-unit game or any network session, so only an explicit
# debug-only lab opt-in turns it on.
$selectionValue = switch ($Selection) {
    'on' {
        if ($Variant -ne 'debug') {
            Write-Host '[app] selection profile is an explicit debug-only lab opt-in; release/perf builds must use -Selection off'
            exit 1
        }
        'ON'
    }
    'off' { 'OFF' }
    default { 'OFF' }
}
if ($selectionValue -eq 'ON' -and -not $CorpusRoot) {
    Write-Host '[app] -Selection on requires -CorpusRoot'
    exit 1
}
if ($selectionValue -eq 'ON') {
    Write-Host '[app] selection profile: offline debug lab only; guest sockets are blocked and WC3_SELECTION_CAP must be 24 or 40'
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
        # The native build needs build-tools; platform-tools/adb is only
        # required later by build_apk.ps1.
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
    $roots = @()
    if ($env:WC3_NDK)          { $roots += $env:WC3_NDK }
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
        # Accept <sdk>\ndk or any other parent that contains version folders.
        if (-not (Test-Path (Join-Path $r 'source.properties'))) {
            $scan += @(Get-ChildItem $r -Directory -ErrorAction SilentlyContinue |
                Sort-Object Name -Descending |
                ForEach-Object { $_.FullName })
        }
    }
    foreach ($r in ($scan | Select-Object -Unique)) {
        $clang = Join-Path $r 'toolchains\llvm\prebuilt\windows-x86_64\bin\clang.exe'
        if (Test-Path $clang) {
            $profdata = Join-Path $r 'toolchains\llvm\prebuilt\windows-x86_64\bin\llvm-profdata.exe'
            return [pscustomobject]@{
                Root     = (Resolve-Path $r).Path
                Clang    = (Resolve-Path $clang).Path
                Profdata = if (Test-Path $profdata) {
                    (Resolve-Path $profdata).Path
                } else {
                    $null
                }
            }
        }
    }
    return $null
}

function Get-PgoProfileKind {
    param(
        [string]$Path,
        [string]$Profdata
    )
    if (-not $Profdata -or -not (Test-Path -LiteralPath $Profdata)) {
        throw 'llvm-profdata.exe not found in the selected NDK'
    }
    $lines = @(& $Profdata show $Path 2>&1)
    if ($LASTEXITCODE -ne 0) {
        throw "llvm-profdata show failed for $Path"
    }
    $text = $lines -join "`n"
    if ($text -match 'Instrumentation level:\s*IR\b') {
        return 'ir'
    }
    if ($text -match 'Instrumentation level:\s*Front-end\b') {
        return 'instr'
    }
    throw "cannot determine PGO instrumentation kind for $Path; " +
          'expected llvm-profdata to report IR or Front-end'
}

$sdk = Get-AndroidSdk
if (-not $sdk) {
    Write-Host '[app] note: Android SDK not found; using explicit NDK/CMake/Ninja'
}
$ndk = Get-AndroidNdk
if (-not $ndk) {
    Write-Host '[app] unavailable: Android NDK with clang.exe not found'
    exit 2
}
$cmake = ''
$ninja = ''
if ($env:WC3_CMAKE) {
    if (Test-Path $env:WC3_CMAKE -PathType Container) {
        $candidate = Join-Path $env:WC3_CMAKE 'cmake.exe'
        if (Test-Path $candidate) { $cmake = $candidate }
    } elseif (Test-Path $env:WC3_CMAKE -PathType Leaf) {
        $cmake = (Resolve-Path $env:WC3_CMAKE).Path
    } else {
        $cmd = Get-Command $env:WC3_CMAKE -ErrorAction SilentlyContinue
        if ($cmd) { $cmake = $cmd.Source }
    }
}
if ($env:WC3_NINJA) {
    if (Test-Path $env:WC3_NINJA -PathType Container) {
        $candidate = Join-Path $env:WC3_NINJA 'ninja.exe'
        if (Test-Path $candidate) { $ninja = $candidate }
    } elseif (Test-Path $env:WC3_NINJA -PathType Leaf) {
        $ninja = (Resolve-Path $env:WC3_NINJA).Path
    } else {
        $cmd = Get-Command $env:WC3_NINJA -ErrorAction SilentlyContinue
        if ($cmd) { $ninja = $cmd.Source }
    }
}
$cmakeBins = @()
if ($sdk) {
    $cmakeBins += Join-Path $sdk 'cmake\3.22.1\bin'
    if (Test-Path (Join-Path $sdk 'cmake')) {
        $cmakeBins += @(Get-ChildItem (Join-Path $sdk 'cmake') -Directory `
            -ErrorAction SilentlyContinue |
            Sort-Object Name -Descending |
            ForEach-Object { Join-Path $_.FullName 'bin' })
    }
}
foreach ($bin in $cmakeBins) {
    if (-not $cmake -and (Test-Path (Join-Path $bin 'cmake.exe'))) {
        $cmake = Join-Path $bin 'cmake.exe'
    }
    if (-not $ninja -and (Test-Path (Join-Path $bin 'ninja.exe'))) {
        $ninja = Join-Path $bin 'ninja.exe'
    }
}
if (-not $cmake) {
    $cmd = Get-Command cmake.exe -ErrorAction SilentlyContinue
    if ($cmd) { $cmake = $cmd.Source }
}
if (-not $ninja) {
    $cmd = Get-Command ninja.exe -ErrorAction SilentlyContinue
    if ($cmd) { $ninja = $cmd.Source }
}
$toolchain = Join-Path $ndk.Root 'build\cmake\android.toolchain.cmake'
if (-not (Test-Path $cmake) -or -not (Test-Path $ninja) -or
    -not (Test-Path $toolchain)) {
    Write-Host '[app] unavailable: CMake, Ninja or the NDK toolchain is missing'
    Write-Host "[app] cmake='$cmake' ninja='$ninja' toolchain='$toolchain'"
    exit 2
}

# One trampoline call: when at least one worker is reachable (IDEAPAD and the
# phone are independent), the helper starts the tunnels and re-runs this same
# script with WC3_DIST_ACTIVE=1.  The original body below
# then executes unchanged in the child scope; no try/finally wraps it.  If the
# peer is unavailable or WC3_DIST_AUTO=0, this returns and the body runs locally.
# The profile is copied before the child starts so every profile-use compile
# sees the same absolute path locally and on IDEAPAD.
$distPgoProfile = ''
if ($isRelease -and $Pgo -eq 'use' -and $PgoProfile) {
    $profileCandidate = if ([IO.Path]::IsPathRooted($PgoProfile)) {
        $PgoProfile
    } else {
        Join-Path $root $PgoProfile
    }
    if (Test-Path -LiteralPath $profileCandidate -PathType Leaf) {
        $distPgoProfile = (Resolve-Path -LiteralPath $profileCandidate).Path
    }
}
if ($env:WC3_DIST_AUTO -eq '0') {
    Clear-Wc3DistEnv
}
Invoke-Wc3AutoDistributedBuild -ScriptPath $PSCommandPath `
    -Parameters $PSBoundParameters -Root $root -Variant $Variant `
    -PgoProfile $distPgoProfile
if ($env:WC3_DIST_ACTIVE -ne '1' -and $env:WC3_DIST -ne '1') {
    # The parent already probed the workers.  Keep nested targets (DXVK,
    # adrenotools) from repeating the same timeout when none was reachable,
    # and drop a stale transport from an earlier shell.
    $env:WC3_DIST_AUTO = '0'
    Clear-Wc3DistEnv
}

# DXVK is a target product now: both archives are built from
# third_party/dxvk by the target script, not consumed from the legacy tree.
# Pass the effective job count explicitly so a standalone build_dxvk.ps1
# cannot fall back to a fixed local number after auto-distribution has already
# measured every worker.
$dxvkScript = Join-Path $PSScriptRoot 'build_dxvk.ps1'
$dxvkVariant = if ($isDebug) { 'debug' } else { 'release' }
$dxvkJobs = Get-Wc3BuildJobCount
$dxvkArgs = @{
    Variant = $dxvkVariant
    Api = 26
    Ndk = $ndk.Root
    Jobs = $dxvkJobs
}
if (-not $DxvkOptStage -and $env:WC3_DXVK_OPT_STAGE) {
    $DxvkOptStage = $env:WC3_DXVK_OPT_STAGE
}
if (-not $DxvkOptLevel -and $env:WC3_DXVK_OPT_LEVEL) {
    $DxvkOptLevel = $env:WC3_DXVK_OPT_LEVEL
}
if ($DxvkOptStage) { $dxvkArgs.OptStage = $DxvkOptStage }
if ($DxvkOptLevel) { $dxvkArgs.OptLevel = $DxvkOptLevel }
& $dxvkScript @dxvkArgs

if (-not $GamesActivityAar -and $env:WC3_GAMEACTIVITY_AAR) {
    $GamesActivityAar = $env:WC3_GAMEACTIVITY_AAR
}
if ($GamesActivityAar -and -not [IO.Path]::IsPathRooted($GamesActivityAar)) {
    $GamesActivityAar = Join-Path $root $GamesActivityAar
}
if (-not $GamesActivityAar) {
    $previous = Join-Path $root "build\android_app\$artifactVariant\games-activity-4.4.2.aar"
    $candidates = @($previous)
    if ($artifactVariant -ne $Variant) {
        $candidates += Join-Path $root `
            "build\android_app\$Variant\games-activity-4.4.2.aar"
    }
    if ($env:GRADLE_USER_HOME) {
        $candidates += Join-Path $env:GRADLE_USER_HOME `
            'caches\modules-2\files-2.1\androidx.games\games-activity\4.4.2'
    }
    if ($env:USERPROFILE) {
        $candidates += Join-Path $env:USERPROFILE `
            '.gradle\caches\modules-2\files-2.1\androidx.games\games-activity\4.4.2'
        $candidates += Join-Path $env:USERPROFILE `
            '.m2\repository\androidx\games\games-activity\4.4.2\games-activity-4.4.2.aar'
    }
    foreach ($candidate in $candidates) {
        if (-not (Test-Path $candidate)) { continue }
        if (Test-Path $candidate -PathType Leaf) {
            $GamesActivityAar = $candidate
        } else {
            $GamesActivityAar = Get-ChildItem $candidate -Recurse `
                -Filter 'games-activity-4.4.2.aar' -ErrorAction SilentlyContinue |
                Select-Object -First 1 -ExpandProperty FullName
        }
        if ($GamesActivityAar) { break }
    }
}
if (-not $GamesActivityAar -or -not (Test-Path $GamesActivityAar)) {
    Write-Host '[app] unavailable: games-activity-4.4.2.aar not found'
    exit 2
}
$GamesActivityAar = (Resolve-Path $GamesActivityAar).Path

# BV-3.1: per-variant build tree prevents a stale .so from another variant.
$out = Join-Path $root "build\android_app\$artifactVariant"
$ga = Join-Path $out 'gameactivity-aar'
New-Item -ItemType Directory -Force $out | Out-Null
$outAar = Join-Path $out 'games-activity-4.4.2.aar'
if ($GamesActivityAar -ne $outAar) {
    Copy-Item -LiteralPath $GamesActivityAar -Destination $outAar -Force
}
Remove-Item $ga -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $ga | Out-Null
Add-Type -AssemblyName System.IO.Compression.FileSystem
[System.IO.Compression.ZipFile]::ExtractToDirectory($GamesActivityAar, $ga)

$warningState = Initialize-Wc3BuildWarningLog -Root $root -Kind 'native' `
    -Variant $artifactVariant

$debugValue = if ($isDebug) { 'ON' } else { 'OFF' }
$configure = @(
    '-S', $root,
    '-B', (Join-Path $out 'cmake'),
    '-G', 'Ninja',
    "-DCMAKE_MAKE_PROGRAM=$ninja",
    "-DCMAKE_TOOLCHAIN_FILE=$toolchain",
    '-DANDROID_ABI=arm64-v8a',
    '-DANDROID_PLATFORM=android-26',
    "-DANDROID_NDK=$($ndk.Root)",
    '-DCMAKE_BUILD_TYPE=Release',
    "-DWC3_VARIANT=$Variant",
    "-DWC3_DEBUG=$debugValue",
    "-DWC3_DEBUG_TAGS=$DebugTags",
    '-DWC3_USE_CCACHE=ON',
    '-DWC3_REQUIRE_CCACHE=ON',
    '-DWC3_BUILD_PLATFORM_TEST=OFF',
    '-DWC3_BUILD_APP=ON',
    "-DGAMEACTIVITY_ROOT=$ga"
)

# Prefer the source-built vendor archives when they exist.  Windows otherwise
# falls back to the pinned legacy tree through CMake's default, so an existing
# PC pipeline keeps working unchanged.
$adrenotools = $AdrenotoolsDir
if (-not $adrenotools -and $env:WC3_ADRENOTOOLS_DIR) {
    $adrenotools = $env:WC3_ADRENOTOOLS_DIR
}
if (-not $adrenotools) {
    $candidate = Join-Path $root 'build\android-shared\adrenotools'
    if ((Test-Path (Join-Path $candidate 'libadrenotools.a')) -and
        (Test-Path (Join-Path $candidate 'liblinkernsbypass.a'))) {
        $adrenotools = $candidate
    }
}
if ($adrenotools) {
    if (-not [IO.Path]::IsPathRooted($adrenotools)) {
        $adrenotools = Join-Path $root $adrenotools
    }
    if (-not (Test-Path $adrenotools)) {
        Write-Host "[app] unavailable: adrenotools directory $adrenotools"
        exit 2
    }
    $adrenotools = (Resolve-Path $adrenotools).Path
    $configure += "-DWC3_ADRENOTOOLS_DIR=$adrenotools"
    $trust = if (Test-Path (Join-Path $adrenotools 'source-build.json')) {
        'ON'
    } else {
        'OFF'
    }
    $configure += "-DWC3_ADRENOTOOLS_TRUST_MANIFEST=$trust"
} else {
    # Clear a cached ON from an earlier source-built configure.
    $configure += '-DWC3_ADRENOTOOLS_TRUST_MANIFEST=OFF'
}
if (-not $CorpusRoot) {
    throw 'A product build requires the relifted corpus. Pass -CorpusRoot build/corpus-full.'
}
$configure += "-DWC3_RELIFTED_CORPUS_ROOT=$CorpusRoot"
# Pass the compat mode on every configure: a cached ON from an earlier
# rubattle build must not survive an explicit -W3LCompat off.
$configure += "-DWC3_W3L_COMPAT=$w3lCompatValue"
$configure += "-DWC3_W3L_PROFILE=$w3lProfile"
$configure += "-DWC3_W3L_LATENCY=$W3LLatency"
$configure += "-DWC3_SELECTION=$selectionValue"
# The product build always uses the registry pipeline.  Callers keep the
# existing build command; the explicit -CMakeArgs override below can still
# select the old fallback for an A/B check.
$configure += '-DWC3_PATCH_PIPELINE=ON'
# Codegen optimizations adopted on 2026-11-21 by explicit user request.
# -CMakeArgs, appended below, can still override any of them for A/B.
$configure += '-DWC3_OUTLINE_CLEAN_DRAIN=ON'
# W9/P-23 lazy PF (2026-12-14).  CPU.pf keeps the result byte and WC3_PF(c)
# converts, which drops parity8() from ~154k static flag sites.  The gate in
# cmake/Wc3ReliftedCorpus.cmake refuses a corpus whose generated C reads CPU.pf
# directly, so this cannot silently lose the parity bit.  The gain is
# unmeasured (PM-19); pass -CMakeArgs "-DWC3_LAZY_PF=OFF" for an A/B.
$configure += '-DWC3_LAZY_PF=ON'
$configure += '-DWC3_LEAF_GS_COOKIE=ON'
$configure += '-DWC3_GUEST_BASE_LOCAL=ON'
# C-lift codegen adopted on 2026-12-11 by explicit user request: function-scope
# guest GPR locals and the host-pointer guest frame base.  Passed on every
# configure so a stale cache cannot drop them; -CMakeArgs can still override.
$configure += '-DWC3_GPR_LOCAL=ON'
$configure += '-DWC3_EBP_HOST=ON'
# The product/debug native builds keep the measured host-pointer pass on.  The
# pass is independent of ebp_host (it owns the other GPRs) and requires
# gpr_local; CMake now defaults it ON with the pipeline, and passing it here
# every configure prevents a stale cache from dropping it.
$configure += '-DWC3_GPR_HOST=ON'
$configure += '-DWC3_CORPUS_WERROR=OFF'
# Release is the optimized product.  The final release build (PGO use and the
# explicit -Pgo off A/B mode) uses ThinLTO; the internal training pass skips LTO
# because it exists only to collect counters.
$ltoValue = if ($isRelease -and -not $isProfileBuild) { 'THIN' } else { 'OFF' }
$configure += "-DWC3_LTO=$ltoValue"
if ($isRelease -and $Pgo -eq 'use') {
    $profilePath = if ([IO.Path]::IsPathRooted($PgoProfile)) {
        $PgoProfile
    } else {
        Join-Path $root $PgoProfile
    }
    if (-not (Test-Path -LiteralPath $profilePath)) {
        throw "PGO profile not found: $profilePath (run the training build first)"
    }
    $PgoProfile = ((Resolve-Path -LiteralPath $profilePath).Path) -replace '\\', '/'
    # clang's -fprofile-use silently consumes a profile of the wrong kind
    # and the resulting binary has no useful profile data.  Check the
    # actual instrumentation level instead of trusting the file extension
    # or an earlier build's sidecar.
    $actualPgoKind = Get-PgoProfileKind -Path $PgoProfile `
        -Profdata $ndk.Profdata
    if ($actualPgoKind -ne $effectivePgoKind) {
        throw "PGO profile kind '$actualPgoKind' does not match requested " +
              "'$effectivePgoKind' ($PgoProfile). Rebuild the training " +
              "profile with -PgoKind $effectivePgoKind."
    }
    $configure += '-DWC3_PGO_MODE=use'
    $configure += "-DWC3_PGO_PROFILE=$PgoProfile"
    # This script builds the canonical product, never the renderer-only training
    # image, so pin the scope instead of inheriting a cached 'renderer' value
    # from an earlier training configure.
    $configure += '-DWC3_PGO_SCOPE=all'
} elseif ($isRelease -and $Pgo -eq 'generate') {
    if (-not $PgoRawDir) {
        throw '-PgoRawDir is required for profile generation'
    }
    $configure += '-DWC3_PGO_MODE=generate'
    $configure += "-DWC3_PGO_RAW_DIR=$PgoRawDir"
} else {
    $configure += '-DWC3_PGO_MODE=off'
}
$configure += "-DWC3_PGO_KIND=$effectivePgoKind"
# The release code-generation profile is explicit and optimized; debug keeps
# the conservative defaults.  Passing every value also prevents a stale CMake
# cache from a previous optimized configure from leaking into a canonical build.
$configure += "-DWC3_OPT_LEVEL=$effectiveOptLevel"
$configure += "-DWC3_CORPUS_OPT_LEVEL=$effectiveCorpusOptLevel"
$configure += "-DWC3_ARCH=$effectiveArch"
$configure += "-DWC3_MTUNE=$effectiveMtune"
$configure += "-DWC3_OMIT_FRAME_POINTER=$(ConvertTo-CMakeBool $effectiveOmitFramePointer)"
$configure += "-DWC3_SPLIT_MACHINE_FUNCTIONS=$(ConvertTo-CMakeBool $effectiveSplitMachineFunctions)"
$configure += "-DWC3_CALL_GRAPH_SORT=$effectiveCallGraphSort"
$configure += "-DWC3_LTO_OPT_LEVEL=$effectiveLtoOptLevel"
$configure += "-DWC3_LTO_WHOLE_PROGRAM_VISIBILITY=$(ConvertTo-CMakeBool $effectiveLtoWholeProgramVisibility)"
$configure += "-DWC3_THINLTO_CACHE=$(ConvertTo-CMakeBool $effectiveThinLtoCache)"
$configure += "-DWC3_EMIT_RELOCS=$(ConvertTo-CMakeBool $effectiveEmitRelocs)"
$configure += "-DWC3_POLLY=$(ConvertTo-CMakeBool $effectivePolly)"
$configure += "-DWC3_CORPUS_MACHINE_OUTLINER=$(ConvertTo-CMakeBool $effectiveMachineOutliner)"
$configure += "-DWC3_HIDDEN_VISIBILITY=$(ConvertTo-CMakeBool $effectiveHiddenVisibility)"
$configure += "-DWC3_NO_SEMANTIC_INTERPOSITION=$(ConvertTo-CMakeBool $effectiveNoSemanticInterposition)"
$configure += "-DWC3_SYMBOL_ORDER_FILE=$effectiveSymbolOrderFile"
# Optimization policy: the generated-corpus transformations (P0-1/P0-2/P0-6,
# D1, D2, D3b, D4) are unconditional in CMake/liftcore.  There are no
# per-optimization command-line switches to pass here.  -fno-plt is not passed
# for either variant.
$packDynRelocsValue = 'ON'
$packDynRelocsMode = 'android'
# O-51/O-52: this is not an A/B switch in the product script.  Both variants
# use native ELF TLS; the only supported model is global-dynamic.
$nativeTlsValue = 'ON'
if ($nativeTlsValue -ne 'ON') {
    throw 'product native TLS must be ON'
}
$thinSkipCopyinValue = 'ON'
$configure += "-DWC3_PACK_DYN_RELOCS=$packDynRelocsValue"
$configure += "-DWC3_PACK_DYN_RELOCS_MODE=$packDynRelocsMode"
$configure += "-DWC3_NATIVE_TLS=$nativeTlsValue"
$configure += "-DWC3_TLS_MODEL=$TlsModel"
$configure += "-DWC3_THIN_SKIP_WRITEONLY_COPYIN=$thinSkipCopyinValue"
$hostHardeningValue = if ($NoHostHardening) { 'OFF' } else { 'ON' }
$configure += "-DWC3_HOST_HARDENING=$hostHardeningValue"
$icfValue = 'ON'
$configure += "-DWC3_ICF=$icfValue"
$configure += "-DWC3_ICF_MODE=safe"
$configure += "-DWC3_ICF_PRINT_SECTIONS=ON"
# Keep the original serial corpus for every variant.  The post-lift parallel
# pass rewrites guest call sites (raycast/vertex/triangle/phase); with the pass
# off the generated C keeps the untouched lifted calls and the game executes
# the sequential path.  This is passed explicitly so a stale ON in the CMake
# cache cannot re-enable it.  Use -CMakeArgs "-DWC3_PARALLEL_RAYCAST=ON" only
# for an explicit parallel experiment.
$configure += '-DWC3_PARALLEL_RAYCAST=OFF'
if ($CMakeArgs) {
    $configure += ($CMakeArgs -split '\s+')
}
Write-Host "[app] ndk   $($ndk.Root)"
Write-Host "[app] pack_dyn_relocs $($packDynRelocsValue -eq 'ON') ($packDynRelocsMode)"
Write-Host "[app] icf $($icfValue -eq 'ON') (safe)"
Write-Host "[app] native_tls $($nativeTlsValue -eq 'ON') model $TlsModel"
Write-Host "[app] lift_p0_1/2/6 unconditional"
Write-Host "[app] thin_skip_writeonly_copyin $($thinSkipCopyinValue -eq 'ON')"
Write-Host "[app] w3l_compat $w3lCompatValue ($w3lProfile, latency $W3LLatency)"
Write-Host "[app] selection $selectionValue"
Write-Host "[app] patch   registry pipeline (default ON; -CMakeArgs can override)"
Write-Host "[app] host_hardening $($hostHardeningValue -eq 'ON')"
Write-Host "[app] lto   $ltoValue"
Write-Host "[app] pgo   $Pgo kind $effectivePgoKind"
Write-Host "[app] opt   $effectiveOptLevel corpus $effectiveCorpusOptLevel arch '$effectiveArch' mtune '$effectiveMtune'"
Write-Host "[app] frame_pointer $(-not $effectiveOmitFramePointer) split_mf $effectiveSplitMachineFunctions"
Write-Host "[app] layout cg_sort $effectiveCallGraphSort lto_opt $effectiveLtoOptLevel wpv $effectiveLtoWholeProgramVisibility thinlto_cache $effectiveThinLtoCache"
Write-Host "[app] codegen hidden_visibility $effectiveHiddenVisibility no_semantic_interposition $effectiveNoSemanticInterposition polly $effectivePolly machine_outliner $effectiveMachineOutliner emit_relocs $effectiveEmitRelocs"
if ($effectiveSymbolOrderFile) {
    Write-Host "[app] symbol_order $effectiveSymbolOrderFile"
}
if ($isRelease) {
    if ($Pgo -eq 'use') {
        Write-Host "[app] pgo_profile $PgoProfile"
    } elseif ($Pgo -eq 'generate') {
        Write-Host "[app] pgo_raw_dir $PgoRawDir"
    }
}
Write-Host "[app] aar   $GamesActivityAar"
Write-Host "[app] variant $Variant"
Write-Host "[app] output  $artifactVariant"
Write-Host "[app] debug $isDebug"
$ErrorActionPreference = 'Continue'
$configureOut = @(& $cmake @configure 2>&1)
$configureOut | ForEach-Object { Write-Host $_ }
Add-Wc3BuildWarnings -Lines $configureOut -Phase 'cmake-configure'
$rc = $LASTEXITCODE
if ($rc -eq 0) {
    $cmakeBuildArgs = @('--build', (Join-Path $out 'cmake'), '--config', 'Release')
    if ($NativeBuildArgs) {
        $cmakeBuildArgs += '--'
        $cmakeBuildArgs += ($NativeBuildArgs -split '\s+')
    }
    $buildOut = @(& $cmake @cmakeBuildArgs 2>&1)
    $buildOut | ForEach-Object { Write-Host $_ }
    Add-Wc3BuildWarnings -Lines $buildOut -Phase 'cmake-build'
    $rc = $LASTEXITCODE
}
$ErrorActionPreference = 'Stop'
if ($rc -ne 0) {
    Complete-Wc3BuildWarningLog -Status failed -ExitCode $rc
    Write-Host "[app] build failed ($rc)"
    exit 1
}

$so = Join-Path $out 'cmake\libwc3gameactivity.so'
if (-not (Test-Path $so)) {
    $found = Get-ChildItem (Join-Path $out 'cmake') -Recurse -Filter 'libwc3gameactivity.so' |
        Select-Object -First 1 -ExpandProperty FullName
    if ($found) { $so = $found }
}
if (-not (Test-Path $so)) {
    Write-Host '[app] build produced no libwc3gameactivity.so'
    exit 1
}

$readelf = Join-Path $ndk.Root 'toolchains\llvm\prebuilt\windows-x86_64\bin\llvm-readelf.exe'
$dynSyms = (& $readelf --dyn-syms $so 2>&1) -join "`n"
$hasMain = $dynSyms -match '\bandroid_main\b'
$hasJni = $dynSyms -match '\bJNI_OnLoad\b'
$hasGa = $dynSyms -match 'Java_com_google_androidgamesdk_GameActivity_initializeNativeCode'
Write-Host "[app] so    $so ($((Get-Item $so).Length) bytes)"
Write-Host "[app] syms  android_main=$hasMain JNI_OnLoad=$hasJni GameActivity=$hasGa"
if (-not ($hasMain -and $hasJni -and $hasGa)) {
    Write-Host '[app] required GameActivity symbols are missing'
    exit 1
}

# A linked helper library is not evidence that the generated corpus actually
# calls it.  An incremental build once reused pre-selection leaf_call
# objects, so the .so contained wc3_sel_* but every call site still had the
# original 12-unit code.  The corpus archive is the artifact that must carry
# the undefined references; check it before trusting the product marker.
# Conversely, the selection=off product must not carry any selection call
# site or helper symbol at all.
$nm = Join-Path $ndk.Root 'toolchains\llvm\prebuilt\windows-x86_64\bin\llvm-nm.exe'
$corpusArchive = Join-Path $out 'cmake\libwc3_corpus_relifted.a'
if ($selectionValue -eq 'ON') {
    if (-not (Test-Path -LiteralPath $corpusArchive)) {
        Write-Host "[app] selection corpus archive missing: $corpusArchive"
        exit 1
    }
    $corpusSyms = (& $nm -u $corpusArchive 2>&1) -join "`n"
    foreach ($sym in @(
        'wc3_sel_grid_init',
        'wc3_sel_panel_note',
        'wc3_sel_panel_select',
        'wc3_sel_panel_hide',
        'wc3_sel_panel_fill',
        'wc3_sel_cap')) {
        if ($corpusSyms -notmatch ('\b' + [regex]::Escape($sym) + '\b')) {
            Write-Host "[app] selection call site is absent from the corpus archive: $sym"
            exit 1
        }
    }
    Write-Host '[app] selection corpus calls present'
} elseif (Test-Path -LiteralPath $corpusArchive) {
    $corpusSyms = (& $nm -u $corpusArchive 2>&1) -join "`n"
    if ($corpusSyms -match '(?m)(^|[^A-Za-z0-9_])wc3_sel_[A-Za-z0-9_]+') {
        Write-Host '[app] selection call sites are present in a selection=off corpus archive'
        exit 1
    }
    Write-Host '[app] selection corpus calls absent (selection=off)'
}

# V10/T2-save: a rebuild is not "the product" unless both known save fixes are
# in the artifact.  The CMake configure step writes the corpus/fix contract;
# these checks read the actual .so instead of trusting the command line.
$fixReport = Join-Path $root 'reports\generated\required_fixes.json'
if (-not (Test-Path -LiteralPath $fixReport)) {
    Write-Host "[app] required-fix report missing: $fixReport"
    exit 1
}
$fixes = Get-Content -LiteralPath $fixReport -Raw | ConvertFrom-Json
if ($null -eq $fixes.fixes.save_list_display -or
    [int]$fixes.fixes.save_list_display.sites -lt 1) {
    Write-Host '[app] required-fix report does not declare the save-list fix'
    exit 1
}
if ($null -eq $fixes.fixes.overlapped_save_io) {
    Write-Host '[app] required-fix report does not declare the overlapped save-I/O fix'
    exit 1
}

$strings = Join-Path $ndk.Root 'toolchains\llvm\prebuilt\windows-x86_64\bin\llvm-strings.exe'
if (-not (Test-Path $strings)) {
    Write-Host '[app] unavailable: NDK llvm-strings not found'
    exit 2
}
$soStrings = (& $strings $so 2>&1) -join "`n"
if ($soStrings -notmatch 'WC3_SAVE_LIST_STRIP_W3Z') {
    Write-Host '[app] save-list display fix marker is absent from the product .so'
    exit 1
}
if ($selectionValue -eq 'ON') {
    if ($soStrings -notmatch 'WC3_SELECTION') {
        Write-Host '[app] selection marker is absent from the product .so'
        exit 1
    }
    if ($soStrings -notmatch 'WC3_SELECTION_CAP') {
        Write-Host '[app] selection-cap runtime marker is absent from the product .so'
        exit 1
    }
} else {
    if ($soStrings -match 'WC3_SELECTION(_CAP)?') {
        Write-Host '[app] selection markers are present in a selection=off product .so'
        exit 1
    }
    $offSoSyms = (& $nm $so 2>&1) -join "`n"
    if ($offSoSyms -match '(?m)(^|[^A-Za-z0-9_])wc3_sel(ection)?_[A-Za-z0-9_]+') {
        Write-Host '[app] selection symbols are present in a selection=off product .so'
        exit 1
    }
    Write-Host '[app] selection markers/symbols absent (selection=off)'
}
# The cursor switch is a runtime launch setting, but it can only work when the
# product link kept the --wrap member and resolved the generated corpus call
# through it.  Check the marker and the wrapper symbol in the actual .so.
if ($soStrings -notmatch 'WC3_HIDE_CURSOR') {
    Write-Host '[app] cursor-hide build marker is absent from the product .so'
    exit 1
}
# DXVK 1.10.3 is a target product; a stale archive must fail here, not on Mali.
foreach ($marker in @(
    'WC3 DXVK: createDevice begin',
    'WC3 DXVK: vkCreateDevice result=',
    'WC3 D3D9: InitialReset',
    'WC3 D3D9: missing adapter core features',
    'WC3 D3D9: BC formats usable=')) {
    if (-not $soStrings.Contains($marker)) {
        Write-Host "[app] DXVK WC3 marker is absent from the product .so: $marker"
        Write-Host "[app] rebuild DXVK: tools/android/build_dxvk.ps1 -Variant $Variant"
        exit 1
    }
}
$soSymbols = (& $nm $so 2>&1) -join "`n"
if ($soSymbols -notmatch '\b__wrap_L_6F1A47B0\b' -or
    $soSymbols -notmatch '\b__wrap_L_6F342220\b') {
    Write-Host '[app] cursor-hide wrapper is absent from the product .so'
    exit 1
}
if ($dynSyms -notmatch '\bpwrite\b' -or $dynSyms -notmatch '\bpread\b') {
    Write-Host '[app] overlapped save I/O is absent from the product .so'
    exit 1
}
Write-Host "[app] fixes save-list=$($fixes.fixes.save_list_display.sites) site(s), overlapped-save-io=present, selection=$($selectionValue -eq 'ON'), cursor-hide=present"
Complete-Wc3BuildWarningLog -Status ok -ExitCode 0
Write-Host '[app] built'
exit 0
