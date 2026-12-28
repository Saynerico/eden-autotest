# Builds Eden CLI (yuzu-cmd) with the autotest bridge and installs the standalone
# binary to -InstallDir (default: ./dist).
#
# Modes:
#   Default (stable): builds official Eden release v0.2.1 via VS 2022 + Ninja (recommended).
#   -Nightly        : builds pinned Eden nightly (db6678994b, SDL3/C++23) via portable llvm-mingw + Ninja.
#                     Experimental — frequent upstream nightly changes may break newer commits.
param(
    [switch]$Nightly,
    [string]$EdenTag = "",
    [string]$Arch = "x86-64-v3",
    [string]$InstallDir = "",
    [switch]$Upgrade,
    [switch]$Clean,
    [switch]$SkipInstall
)

$ErrorActionPreference = "Stop"

$ToolRoot   = $PSScriptRoot
$BridgeDir  = Join-Path $ToolRoot "bridge"
$PatchDir   = Join-Path $ToolRoot "patches"
$GlslangDir = Join-Path $ToolRoot "tools\glslang"
$LlvmDir    = Join-Path $ToolRoot "tools\llvm"

if ($Nightly) {
    if (-not $EdenTag) { $EdenTag = "db6678994b3e10eba37c7d7b39601c7224f966c1" }
    $SrcDir   = Join-Path $ToolRoot "eden-src-nightly"
    $BuildDir = Join-Path $ToolRoot "build-nightly"
} else {
    if (-not $EdenTag) { $EdenTag = "v0.2.1" }
    $SrcDir   = Join-Path $ToolRoot "eden-src"
    $BuildDir = Join-Path $ToolRoot "build"
}

$RefShort  = if ($EdenTag.Length -gt 12 -and $EdenTag -match '^[0-9a-fA-F]+$') { $EdenTag.Substring(0, 10) } else { $EdenTag }
$PatchFile = Join-Path $PatchDir "eden-$RefShort-hooks.patch"

if (-not $InstallDir) {
    if ($env:EDEN_AUTOTEST_INSTALL_DIR) {
        $InstallDir = $env:EDEN_AUTOTEST_INSTALL_DIR
    } else {
        $InstallDir = Join-Path $ToolRoot "dist"
    }
}

# 0. Ensure source checkout exists (clones/checks out $EdenTag + applies matching hooks patch)
if (-not (Test-Path (Join-Path $SrcDir ".git"))) {
    if ($Nightly) {
        Write-Host "==> Cloning Eden nightly ($RefShort) into $SrcDir..."
        & git clone --depth 1 https://git.eden-emu.dev/eden-emu/eden.git $SrcDir
        if ($LASTEXITCODE -ne 0) { throw "git clone failed" }
        & git -C $SrcDir fetch --depth 1 origin $EdenTag
        if ($LASTEXITCODE -ne 0) { throw "git fetch $EdenTag failed" }
        & git -C $SrcDir checkout -B autotest FETCH_HEAD
        if ($LASTEXITCODE -ne 0) { throw "git checkout failed" }
        & git -C $SrcDir submodule update --init --recursive --depth 1
        if ($LASTEXITCODE -ne 0) { throw "submodule update failed" }
    } else {
        Write-Host "==> Cloning Eden stable ($EdenTag) into $SrcDir..."
        & git clone --branch $EdenTag --depth 1 --recurse-submodules --shallow-submodules https://git.eden-emu.dev/eden-emu/eden.git $SrcDir
        if ($LASTEXITCODE -ne 0) { throw "git clone failed" }
        & git -C $SrcDir checkout -b autotest
    }

    $ApplyPatch = $PatchFile
    if (-not (Test-Path $ApplyPatch)) {
        $LatestPatch = Get-ChildItem -Path $PatchDir -Filter "eden-*-hooks.patch" -ErrorAction SilentlyContinue | Sort-Object LastWriteTime -Descending | Select-Object -First 1
        if ($LatestPatch) { $ApplyPatch = $LatestPatch.FullName }
    }
    if (Test-Path $ApplyPatch) {
        Write-Host "==> Applying hooks patch $ApplyPatch..."
        & git -C $SrcDir apply $ApplyPatch
        if ($LASTEXITCODE -ne 0) { throw "git apply failed (resolve conflicts against $RefShort)" }
    }
} elseif ($Upgrade) {
    Write-Host "==> Fetching Eden ref $EdenTag and rebasing local autotest branch..."
    if ($Nightly) {
        & git -C $SrcDir fetch --depth 1 origin $EdenTag
        if ($LASTEXITCODE -ne 0) { throw "git fetch for $EdenTag failed" }
        & git -C $SrcDir rebase FETCH_HEAD
    } else {
        & git -C $SrcDir fetch --tags --depth 1 origin "refs/tags/${EdenTag}:refs/tags/${EdenTag}"
        if ($LASTEXITCODE -ne 0) { throw "git fetch for tag $EdenTag failed" }
        & git -C $SrcDir rebase $EdenTag
    }
    if ($LASTEXITCODE -ne 0) {
        throw "git rebase hit a conflict. Resolve it inside $SrcDir, run 'git rebase --continue', then re-run build.ps1."
    }
    & git -C $SrcDir submodule sync --recursive
    & git -C $SrcDir submodule update --init --recursive --depth 1
}

# Sync standalone bridge files (including bridge/vendor/) into src/yuzu_cmd/autotest/
$TargetAutotestDir = Join-Path $SrcDir "src\yuzu_cmd\autotest"
New-Item -ItemType Directory -Force -Path $TargetAutotestDir | Out-Null
Copy-Item -Path (Join-Path $BridgeDir "*") -Destination $TargetAutotestDir -Recurse -Force
Write-Host "==> Synced bridge/ -> $TargetAutotestDir"

# Keep patches/eden-<ref>-hooks.patch updated with only tracked Eden file diffs
New-Item -ItemType Directory -Force -Path $PatchDir | Out-Null
& git -C $SrcDir rev-parse --verify --quiet $EdenTag 1>$null 2>$null
if ($LASTEXITCODE -eq 0) {
    & git -C $SrcDir diff $EdenTag -- ":(exclude)src/yuzu_cmd/autotest/*" | Set-Content -Path $PatchFile -Encoding UTF8
    Write-Host "==> Exported hooks patch -> $PatchFile"
} else {
    Write-Warning "Ref '$EdenTag' not found locally in $SrcDir; skipping hook patch export."
}

# 1. Ensure portable glslangValidator.exe (host shader compilation)
$GlslangExe    = Join-Path $GlslangDir "bin\glslang.exe"
$GlslangValExe = Join-Path $GlslangDir "bin\glslangValidator.exe"
if (-not (Test-Path $GlslangValExe)) {
    if (-not (Test-Path $GlslangExe)) {
        Write-Host "==> Fetching portable glslang 16.7.0..."
        New-Item -ItemType Directory -Force -Path $GlslangDir | Out-Null
        $ZipPath = Join-Path $ToolRoot "tools\glslang-16.7.0.zip"
        $Url = "https://github.com/KhronosGroup/glslang/releases/download/16.7.0/glslang-16.7.0-windows-x86_64-release.zip"
        Invoke-WebRequest -Uri $Url -OutFile $ZipPath -UseBasicParsing
        Expand-Archive -Path $ZipPath -DestinationPath $GlslangDir -Force
        Remove-Item $ZipPath -Force
    }
    if (-not (Test-Path $GlslangExe)) {
        throw "glslang.exe not found under $GlslangDir"
    }
    Copy-Item -Path $GlslangExe -Destination $GlslangValExe -Force
    Write-Host "    Prepared portable glslangValidator at $GlslangValExe"
}

if ($Clean -and (Test-Path $BuildDir)) {
    Write-Host "==> Cleaning $BuildDir..."
    Remove-Item -Recurse -Force $BuildDir
}

# 2. Configure toolchain & CMake (Nightly: portable llvm-mingw Clang; Stable: VS 2022 MSVC)
$CommonCmakeArgs = @(
    "-S", $SrcDir,
    "-B", $BuildDir,
    "-G", "Ninja",
    "-DCMAKE_BUILD_TYPE=Release",
    "-DENABLE_QT=OFF",
    "-DENABLE_QT_TRANSLATION=OFF",
    "-DYUZU_CMD=ON",
    "-DYUZU_TESTS=OFF",
    "-DYUZU_ROOM=OFF",
    "-DYUZU_ROOM_STANDALONE=OFF",
    "-DENABLE_WEB_SERVICE=OFF",
    "-DENABLE_UPDATE_CHECKER=OFF",
    "-DUSE_DISCORD_PRESENCE=OFF",
    "-DCPM_SOURCE_CACHE=$ToolRoot\cpm-cache"
)

if ($Nightly) {
    $ClangC   = Join-Path $LlvmDir "bin\x86_64-w64-mingw32-clang.exe"
    $ClangCxx = Join-Path $LlvmDir "bin\x86_64-w64-mingw32-clang++.exe"
    $Windres  = Join-Path $LlvmDir "bin\x86_64-w64-mingw32-windres.exe"
    $ScanDeps = Join-Path $LlvmDir "bin\clang-scan-deps.exe"
    if (-not (Test-Path $ClangCxx) -or -not (Test-Path $ScanDeps)) {
        Write-Host "==> Fetching portable llvm-mingw (20261215 UCRT x86_64)..."
        New-Item -ItemType Directory -Force -Path $LlvmDir | Out-Null
        $LlvmZip = Join-Path $ToolRoot "tools\llvm-mingw-20261215-ucrt-x86_64.zip"
        $LlvmUrl = "https://github.com/mstorsjo/llvm-mingw/releases/download/20261215/llvm-mingw-20261215-ucrt-x86_64.zip"
        & curl.exe -L --fail --progress-bar -o $LlvmZip $LlvmUrl
        if ($LASTEXITCODE -ne 0) { throw "Failed to download portable llvm-mingw" }
        & tar.exe -xf $LlvmZip -C $LlvmDir --strip-components=1
        if ($LASTEXITCODE -ne 0) { throw "Failed to extract portable llvm-mingw" }
        Remove-Item $LlvmZip -Force
    }
    Write-Host "==> [Nightly] Using portable llvm-mingw: $ClangCxx (arch=$Arch)"
    $env:PATH = "$(Join-Path $LlvmDir 'bin');$(Join-Path $GlslangDir 'bin');$env:PATH"

    $CmakeArgs = $CommonCmakeArgs + @(
        "-DCMAKE_C_COMPILER=$($ClangC.Replace('\','/'))",
        "-DCMAKE_CXX_COMPILER=$($ClangCxx.Replace('\','/'))",
        "-DCMAKE_RC_COMPILER=$($Windres.Replace('\','/'))",
        "-DCMAKE_CXX_COMPILER_CLANG_SCAN_DEPS=$($ScanDeps.Replace('\','/'))",
        "-DCMAKE_C_FLAGS=-march=$Arch",
        "-DCMAKE_CXX_FLAGS=-march=$Arch",
        "-DYUZU_STATIC_BUILD=ON"
    )
    Write-Host "==> Configuring CMake (Nightly / Ninja / llvm-mingw Clang / SDL3)..."
    & cmake @CmakeArgs
    if ($LASTEXITCODE -ne 0) { throw "CMake configure failed with exit code $LASTEXITCODE" }

    # Workaround: sirit v1.0.5 uses std::abort() in stream.h without #include <cstdlib> (libc++ 23)
    $SiritStream = Join-Path $SrcDir ".cache\cpm\sirit\v1.0.5\src\stream.h"
    if (Test-Path $SiritStream) {
        $sc = Get-Content -Raw $SiritStream
        if ($sc -notmatch '#include <cstdlib>') {
            $sc = $sc -replace '#include <cstddef>', "#include <cstddef>`n#include <cstdlib>"
            Set-Content -Path $SiritStream -Value $sc -NoNewline
            Write-Host "==> Patched missing #include <cstdlib> in sirit/v1.0.5/src/stream.h"
        }
    }
} else {
    $VsWhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
    $VsPath = $null
    if (Test-Path $VsWhere) {
        $VsPath = & $VsWhere -version "[17.0,18.0)" -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath | Select-Object -First 1
        if (-not $VsPath) {
            $VsPath = & $VsWhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath | Select-Object -First 1
        }
    }
    if (-not $VsPath) {
        throw "No Visual Studio installation with C++ x64 build tools found (checked via vswhere.exe)."
    }
    $VcVars = Join-Path $VsPath "VC\Auxiliary\Build\vcvars64.bat"
    if (-not (Test-Path $VcVars)) {
        throw "vcvars64.bat not found at $VcVars"
    }
    Write-Host "==> [Stable] Loading MSVC x64 environment from $VsPath..."
    $envLines = cmd /c "`"$VcVars`" >nul && set"
    if ($LASTEXITCODE -ne 0) { throw "vcvars64.bat failed with exit code $LASTEXITCODE" }
    foreach ($line in $envLines) {
        if ($line -match '^([^=]+)=(.*)$') {
            [System.Environment]::SetEnvironmentVariable($matches[1], $matches[2], 'Process')
        }
    }
    $env:PATH = "$(Join-Path $GlslangDir 'bin');$env:PATH"

    Write-Host "==> Configuring CMake (Stable / Ninja / MSVC / SDL2)..."
    & cmake @CommonCmakeArgs
    if ($LASTEXITCODE -ne 0) { throw "CMake configure failed with exit code $LASTEXITCODE" }
}

# 3. Build yuzu-cmd target
Write-Host "==> Building yuzu-cmd..."
& cmake --build $BuildDir --target yuzu-cmd --parallel
if ($LASTEXITCODE -ne 0) {
    throw "Build failed with exit code $LASTEXITCODE"
}

$BuiltExe = Join-Path $BuildDir "bin\eden-cli.exe"
if (-not (Test-Path $BuiltExe)) {
    throw "Expected output binary not found at $BuiltExe"
}
Write-Host "==> Built: $BuiltExe ($((Get-Item $BuiltExe).Length) bytes)"

# 4. Install finished binary + any runtime DLLs into $InstallDir
if (-not $SkipInstall) {
    Write-Host "==> Installing to $InstallDir..."
    New-Item -ItemType Directory -Force -Path $InstallDir | Out-Null
    Copy-Item -Path $BuiltExe -Destination (Join-Path $InstallDir "eden-autotest.exe") -Force
    Get-ChildItem -Path (Join-Path $BuildDir "bin") -Filter "*.dll" | ForEach-Object {
        Copy-Item -Path $_.FullName -Destination $InstallDir -Force
    }
    Write-Host "==> Installed files in ${InstallDir}:"
    Get-ChildItem -Path $InstallDir | Select-Object Name, Length, LastWriteTime | Format-Table -AutoSize
}
