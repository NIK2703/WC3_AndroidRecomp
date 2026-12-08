# Emit the whole A64 corpus with an explicit emitter profile.
#
# The corpus was first produced by a sequence of ad-hoc commands, so the only
# record of the emitter flags was the command history.  This script makes the
# step reproducible and keeps the profile in the module manifest.
#
#   .\tools\x86aot_s1\emit_corpus.ps1                       # optimized profile
#   .\tools\x86aot_s1\emit_corpus.ps1 -Profile stack        # reproduce the old corpus
#   .\tools\x86aot_s1\emit_corpus.ps1 -SkipEmit             # only re-split + report
#
# It writes, under -OutDir:
#   asm\<module>.s          one assembly file per guest image
#   asm\split\game.NN.s     the large module split at whole-function boundaries
#   a64_modules.c           the module table consumed by CMake
#   a64_modules.json        the table manifest, including emit_profile/emit_args
#   build-args.txt          the -D arguments for the product CMake configure
param(
    [string]$Emitter = 'E:\projects\x86toARM64_static recompiler\build\dev\src\x86aot_s1emit.exe',
    [ValidateSet('stack', 'peephole', 'optimized')]
    [string]$Profile = 'optimized',
    [string]$OutDir = 'build/a64-full/opt',
    [string]$Corpus = 'build/corpus-full',
    [string]$Images = 'build/corpus-inputs',
    [int]$SplitMaxBytes = 140000000,
    [string]$SplitTool = 'build/tmp/a64_split_asm.exe',
    # Reference corpus whose function symbols are added back as extra entries.
    # The current closure no longer reaches every VA the shipped corpus
    # exposed (import thunks and callback tables are referenced from data, not
    # from a call site), so the union keeps those VAs dispatchable.  Pass an
    # empty string to emit the bare closure.
    [string]$UnionWith = 'build/a64-full',
    [switch]$SkipEmit
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
Push-Location $root
try {
    if (-not (Test-Path $Emitter)) { throw "emitter not found: $Emitter" }
    $emitterHash = (Get-FileHash $Emitter -Algorithm SHA256).Hash.ToLower()
    Write-Host "emitter   $Emitter"
    Write-Host "sha256    $emitterHash"
    Write-Host "profile   $Profile"
    Write-Host "out       $OutDir"

    # Small modules first: a failure in the 17-minute game module must not
    # throw away the small ones.
    $modules = @('Storm_a35', 'Mss32_a35', 'Mssfast_a35', 'Mp3dec_a35',
                 'ver_IX86_3_a35', 'ijl15', 'war3', 'game')

    if (-not $SkipEmit) {
        $tableArgs = @()
        foreach ($m in $modules) { $tableArgs += @('--module', $m) }
        if ($UnionWith) {
            foreach ($m in $modules) {
                $ref = Join-Path $UnionWith "asm/$m.s"
                if (-not (Test-Path $ref)) { $ref = Join-Path $UnionWith "$m/$m.s" }
                if (Test-Path $ref) { $tableArgs += "--union-with=$m=$ref" }
                else { Write-Host "union     $m has no reference asm, no union" }
            }
        }
        & python tools/x86aot_s1/module_table.py --emit --emitter $Emitter `
            --emit-profile $Profile --corpus $Corpus --images $Images `
            --out "$OutDir/a64_modules.c" --manifest "$OutDir/a64_modules.json" `
            @tableArgs
        if ($LASTEXITCODE -ne 0) { throw "module_table failed: $LASTEXITCODE" }
    }

    # Split the large module so clang assembles it in parallel with bounded
    # peak memory; the split is byte-preserving and verified below.
    $gameAsm = Join-Path $OutDir 'asm/game.s'
    $splitDir = Join-Path $OutDir 'asm/split'
    if (Test-Path $gameAsm) {
        New-Item -ItemType Directory -Force $splitDir | Out-Null
        Get-ChildItem $splitDir -Filter 'game.*.s' -ErrorAction SilentlyContinue | Remove-Item -Force
        & $SplitTool split --in $gameAsm --out-dir $splitDir --base game `
            --max-bytes $SplitMaxBytes --manifest "$splitDir/game.split.json" `
            --list "$splitDir/game.list.txt"
        if ($LASTEXITCODE -ne 0) { throw "split failed: $LASTEXITCODE" }
        & $SplitTool verify --in $gameAsm --list "$splitDir/game.list.txt"
        if ($LASTEXITCODE -ne 0) { throw "split verify failed: $LASTEXITCODE" }
        $parts = (Get-ChildItem $splitDir -Filter 'game.*.s' | Sort-Object Name).FullName
        Write-Host ("split     {0} parts, {1:N1} MB total" -f $parts.Count,
            ((Get-ChildItem $splitDir -Filter 'game.*.s' | Measure-Object Length -Sum).Sum / 1MB))
    } else {
        $parts = @($gameAsm)
        Write-Host 'split     game.s absent, not split'
    }

    $asm = @()
    foreach ($m in $modules) {
        $single = Join-Path $OutDir "asm/$m.s"
        if ($m -eq 'game') { $asm += $parts }
        elseif (Test-Path $single) { $asm += (Resolve-Path $single).Path }
    }
    $tableAbs = (Resolve-Path (Join-Path $OutDir 'a64_modules.c')).Path
    $asmValue = ($asm | ForEach-Object { $_ }) -join ';'
    $driver = (Resolve-Path $Emitter).Path
    $argsText = "-DWC3_WITH_X86AOT=ON -DWC3_A64_EXCLUSIVE=ON " +
                "-DWC3_A64_MODULE_TABLE=`"$tableAbs`" " +
                "-DWC3_A64_MODULE_ASM=`"$asmValue`" " +
                "-DWC3_X86AOT_DRIVER=`"$driver`""
    Set-Content -Path (Join-Path $OutDir 'build-args.txt') -Value $argsText -Encoding UTF8
    Write-Host ("asm units {0} ({1} game parts)" -f $asm.Count, $parts.Count)
    Write-Host "wrote $(Join-Path $OutDir 'build-args.txt')"
}
finally {
    Pop-Location
}
