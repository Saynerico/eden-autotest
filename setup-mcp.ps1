# Sets up the isolated Python virtual environment for mcp/server.py
# and prints a ready-to-paste MCP client JSON configuration snippet.
param(
    [string]$EdenExe = "",
    [string]$FfmpegExe = "",
    [string]$GamesDir = "",
    [int]$DefaultDisplay = 0,
    [switch]$DefaultHidden,
    [switch]$DefaultAudio,
    [switch]$DisableAutoPause,
    [string]$DefaultEncoder = "auto",
    [int]$DefaultQp = 23,
    [int]$DefaultFps = 60,
    [string]$VlmUrl = "http://127.0.0.1:8085/v1"
)

$ErrorActionPreference = "Stop"

$RepoRoot = $PSScriptRoot
$McpDir   = Join-Path $RepoRoot "mcp"
$VenvDir  = Join-Path $McpDir ".venv"
$VenvPy   = Join-Path $VenvDir "Scripts\python.exe"

if (Get-Command uv -ErrorAction SilentlyContinue) {
    Write-Host "==> Setting up MCP venv using uv..."
    if (-not (Test-Path $VenvPy)) {
        & uv venv $VenvDir
        if ($LASTEXITCODE -ne 0) { throw "uv venv failed" }
    }
    & uv pip install --python $VenvPy "mcp>=1.2.0" "httpx>=0.27.0"
    if ($LASTEXITCODE -ne 0) { throw "uv pip install failed" }
} elseif (Get-Command python -ErrorAction SilentlyContinue) {
    Write-Host "==> Setting up MCP venv using python -m venv..."
    if (-not (Test-Path $VenvPy)) {
        & python -m venv $VenvDir
        if ($LASTEXITCODE -ne 0) { throw "python -m venv failed" }
    }
    & $VenvPy -m pip install --upgrade pip
    & $VenvPy -m pip install "mcp>=1.2.0" "httpx>=0.27.0"
    if ($LASTEXITCODE -ne 0) { throw "pip install failed" }
} else {
    throw "Neither 'uv' nor 'python' was found on PATH. Install Python 3.11+ or uv first."
}

if (-not $EdenExe) {
    $EdenExe = Join-Path $RepoRoot "dist\eden-autotest.exe"
}
if (-not $FfmpegExe) {
    $ffCmd = Get-Command ffmpeg -ErrorAction SilentlyContinue
    $FfmpegExe = if ($ffCmd) { $ffCmd.Source } else { "ffmpeg" }
}

$ServerPy = Join-Path $McpDir "server.py"
$EnvBlock = [ordered]@{
    EDEN_AUTOTEST_EXE    = $EdenExe
    EDEN_FFMPEG_EXE      = $FfmpegExe
    EDEN_DEFAULT_DISPLAY = "$DefaultDisplay"
    EDEN_DEFAULT_HIDDEN     = if ($DefaultHidden) { "true" } else { "false" }
    EDEN_DEFAULT_AUDIO      = if ($DefaultAudio) { "true" } else { "false" }
    EDEN_DEFAULT_AUTO_PAUSE = if ($DisableAutoPause) { "false" } else { "true" }
    EDEN_DEFAULT_ENCODER    = $DefaultEncoder
    EDEN_DEFAULT_QP         = "$DefaultQp"
    EDEN_DEFAULT_FPS        = "$DefaultFps"
    EDEN_VLM_URL            = $VlmUrl
}
if ($GamesDir) {
    $EnvBlock["EDEN_GAMES_DIR"] = $GamesDir
}

$ConfigSnippet = [ordered]@{
    mcpServers = [ordered]@{
        "eden-autotest" = [ordered]@{
            command = $VenvPy
            args    = @($ServerPy)
            env     = $EnvBlock
        }
    }
}

Write-Host ""
Write-Host "==> MCP setup complete! Paste this into your MCP client config:"
Write-Host ($ConfigSnippet | ConvertTo-Json -Depth 6)
