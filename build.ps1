# Builds Eden CLI (yuzu-cmd) from ./eden-src with the autotest bridge
# and installs the finished binary + runtime DLLs to -InstallDir (default: ./dist).
param(
    [string]$EdenTag = "v0.2.1",
    [string]$InstallDir = "",
    [switch]$Upgrade,
    [switch]$Clean,
    [switch]$SkipInstall
)

$ErrorActionPreference = "Stop"

$ToolRoot   = $PSScriptRoot
$SrcDir     = Join-Path $ToolRoot "eden-src"
$BuildDir   = Join-Path $ToolRoot "build"
$BridgeDir  = Join-Path $ToolRoot "bridge"
$PatchDir   = Join-Path $ToolRoot "patches"
$PatchFile  = Join-Path $PatchDir "eden-$EdenTag-hooks.patch"
$GlslangDir = Join-Path $ToolRoot "tools\glslang"

if (-not $InstallDir) {
    if ($env:EDEN_AUTOTEST_INSTALL_DIR) {
        $InstallDir = $env:EDEN_AUTOTEST_INSTALL_DIR
    } else {
        $InstallDir = Join-Path $ToolRoot "dist"
    }
}

# 0. Ensure eden-src exists (clones $EdenTag + applies hooks patch on a fresh checkout)
if (-not (Test-Path (Join-Path $SrcDir ".git"))) {
    Write-Host "==> Cloning Eden $EdenTag into $SrcDir..."
    & git clone --branch $EdenTag --depth 1 --recurse-submodules --shallow-submodules https://git.eden-emu.dev/eden-emu/eden.git $SrcDir
    if ($LASTEXITCODE -ne 0) { throw "git clone failed" }
    & git -C $SrcDir checkout -b autotest

    $ApplyPatch = $PatchFile
    if (-not (Test-Path $ApplyPatch)) {
        $LatestPatch = Get-ChildItem -Path $PatchDir -Filter "eden-*-hooks.patch" -ErrorAction SilentlyContinue | Sort-Object Name -Descending | Select-Object -First 1
        if ($LatestPatch) { $ApplyPatch = $LatestPatch.FullName }
    }
    if (Test-Path $ApplyPatch) {
        Write-Host "==> Applying hooks patch $ApplyPatch..."
        & git -C $SrcDir apply $ApplyPatch
        if ($LASTEXITCODE -ne 0) { throw "git apply failed (resolve conflicts against $EdenTag)" }
    }
} elseif ($Upgrade) {
    Write-Host "==> Fetching Eden tag $EdenTag and rebasing local autotest branch..."
    & git -C $SrcDir fetch --tags --depth 1 origin "refs/tags/${EdenTag}:refs/tags/${EdenTag}"
    if ($LASTEXITCODE -ne 0) { throw "git fetch for tag $EdenTag failed" }
    & git -C $SrcDir rebase $EdenTag
    if ($LASTEXITCODE -ne 0) {
        throw "git rebase $EdenTag hit a conflict. Resolve it inside $SrcDir, run 'git rebase --continue', then re-run build.ps1."
    }
}

# Sync standalone bridge files into eden-src/src/yuzu_cmd/autotest/
$TargetAutotestDir = Join-Path $SrcDir "src\yuzu_cmd\autotest"
New-Item -ItemType Directory -Force -Path $TargetAutotestDir | Out-Null
Copy-Item -Path (Join-Path $BridgeDir "*") -Destination $TargetAutotestDir -Force
Write-Host "==> Synced bridge/ -> $TargetAutotestDir"

# Keep patches/eden-<tag>-hooks.patch updated with only tracked Eden file diffs
New-Item -ItemType Directory -Force -Path $PatchDir | Out-Null
& git -C $SrcDir rev-parse --verify --quiet $EdenTag 1>$null 2>$null
if ($LASTEXITCODE -eq 0) {
    & git -C $SrcDir diff $EdenTag -- ":(exclude)src/yuzu_cmd/autotest/*" | Set-Content -Path $PatchFile -Encoding UTF8
} else {
    Write-Warning "Tag '$EdenTag' not found in $SrcDir; skipping hook patch export (pass -Upgrade to fetch it)."
}

# 1. Ensure portable glslangValidator.exe (only external Vulkan tool Eden needs)
$GlslangExe    = Join-Path $GlslangDir "bin\glslang.exe"
$GlslangValExe = Join-Path $GlslangDir "bin\glslangValidator.exe"
if (-not (Test-Path $GlslangValExe)) {
    if (-not (Test-Path $GlslangExe)) {
        Write-Host "==> Fetching portable glslang 16.7.0 (for host shader compilation)..."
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

# 2. Auto-detect Visual Studio x64 toolchain via vswhere (prefer VS 2022 [17.0, 18.0) for stability)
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
Write-Host "==> Loading MSVC x64 environment from $VsPath..."
$envLines = cmd /c "`"$VcVars`" >nul && set"
if ($LASTEXITCODE -ne 0) {
    throw "vcvars64.bat failed with exit code $LASTEXITCODE"
}
foreach ($line in $envLines) {
    if ($line -match '^([^=]+)=(.*)$') {
        [System.Environment]::SetEnvironmentVariable($matches[1], $matches[2], 'Process')
    }
}

# Prepend portable glslang bin to PATH
$env:PATH = "$(Join-Path $GlslangDir 'bin');$env:PATH"

if ($Clean -and (Test-Path $BuildDir)) {
    Write-Host "==> Cleaning $BuildDir..."
    Remove-Item -Recurse -Force $BuildDir
}

# 3. CMake configure (CPM fetches all libraries automatically on Windows MSVC)
Write-Host "==> Configuring CMake (Ninja / Release / headless SDL CLI)..."
& cmake -S $SrcDir -B $BuildDir -G Ninja `
    -DCMAKE_BUILD_TYPE=Release `
    -DENABLE_QT=OFF `
    -DENABLE_QT_TRANSLATION=OFF `
    -DYUZU_CMD=ON `
    -DYUZU_TESTS=OFF `
    -DYUZU_ROOM=OFF `
    -DYUZU_ROOM_STANDALONE=OFF `
    -DENABLE_WEB_SERVICE=OFF `
    -DENABLE_UPDATE_CHECKER=OFF `
    -DUSE_DISCORD_PRESENCE=OFF `
    -DCPM_SOURCE_CACHE="$ToolRoot\cpm-cache"

if ($LASTEXITCODE -ne 0) {
    throw "CMake configure failed with exit code $LASTEXITCODE"
}

# 4. Build yuzu-cmd target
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

# 5. Install finished binary + any runtime DLLs into $InstallDir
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
