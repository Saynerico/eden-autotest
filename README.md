# eden-autotest

Local RPC bridge and MCP server for automating the [Eden](https://git.eden-emu.dev/eden-emu/eden) Nintendo Switch emulator in the background.

Lets scripts or AI agents launch games, send controller input, take screenshots, record 60 FPS video, and step frames without taking over your keyboard, mouse, or screen. Works hidden, minimized, behind other windows, and while Windows is locked (`Win + L`). Eden audio is muted by default (`--audio` to turn it on).

## Layout

- `bridge/` — Standalone C++ localhost RPC bridge (`autotest_types.h`, `autotest_input.*`, `autotest_recorder.*`, `autotest_server.*`) using Eden's bundled `cpp-httplib`, `nlohmann/json`, `stb_image_write`, and `InputCommon::VirtualGamepad`.
- `patches/` — Minimal tracked hooks against Eden (`eden-v0.2.1-hooks.patch`) enabling offscreen Vulkan screenshots/streaming when hidden, `--autotest-port`, `--hidden`, and 0% muted null audio by default (`--audio` to opt in).
- `build.ps1` — Clones Eden `v0.2.1` (if absent), applies the hook patch, syncs `bridge/`, builds headless SDL CLI (`yuzu-cmd`) with VS 2022 + Ninja, and installs `eden-autotest.exe` to `./dist` (or `-InstallDir <path>`).
- `mcp/` — Global multi-game Python MCP server (`client.py`, `staging.py`, `session.py`, `video.py`, `server.py`) with isolated config/mod staging, MD5-verified NAND save snapshots, `eden_extract_frames` image-only fallback, and `eden_autopilot` handoff to a local VLM.
- `player/` — Standalone real-time local VLM player loop (`vlm_player.py`) that talks directly to any OpenAI-compatible VLM server (`llama-server`, LM Studio, Ollama) and drives `eden-autotest.exe` continuously without pausing.

## Building

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1
```

Optional flags: `-InstallDir <path>` (default `./dist`), `-EdenTag <tag>` (default `v0.2.1`), `-Clean`.

Requires Visual Studio 2022 Build Tools (x64), CMake, Ninja, and Git. `build.ps1` fetches portable Khronos `glslang` into `tools/glslang/` automatically — no system-wide Vulkan SDK install is required.

## Upgrading to a newer Eden tag (e.g. `v0.2.2`)

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1 -EdenTag v0.2.2 -Upgrade
```

This fetches the new tag, rebases the local `autotest` branch onto it, exports `patches/eden-v0.2.2-hooks.patch`, and rebuilds.

## MCP Server Setup

Run the setup script (uses `uv` if installed, otherwise `python -m venv`) to create `mcp/.venv` and print a ready-to-paste MCP config with your local paths:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\setup-mcp.ps1
```

`mcp/server.py` is a standard **Model Context Protocol (MCP) stdio server** and works with any MCP-compatible client or harness (Claude Desktop, Claude Code, Codex, Cursor, Hermes, Antigravity, etc.). Example config:

```json
{
  "mcpServers": {
    "eden-autotest": {
      "command": "<path-to-repo>\\mcp\\.venv\\Scripts\\python.exe",
      "args": ["<path-to-repo>\\mcp\\server.py"],
      "env": {
        "EDEN_AUTOTEST_EXE": "<path-to-repo>\\dist\\eden-autotest.exe",
        "EDEN_FFMPEG_EXE": "ffmpeg",
        "EDEN_GAMES_DIR": "<path-to-your-switch-games>",
        "EDEN_DEFAULT_DISPLAY": "0",
        "EDEN_DEFAULT_HIDDEN": "false"
      }
    }
  }
}
```

### Window & CLI Flags

- `--autotest-port <port>` — start the localhost HTTP RPC server (`127.0.0.1:<port>`).
- `--autotest-host <ip>` — bind address for the RPC server (default `127.0.0.1`).
- `--display <index>` — open on a specific monitor (`0` = primary/Monitor 1, `1` = Monitor 2, etc.) without stealing focus on Windows.
- `--hidden` — run completely offscreen with no visible window.
- `--audio` — enable audio (muted with null sink by default in autotest mode).

### Optional MCP Environment Defaults

- `EDEN_AUTOTEST_EXE` — path to `eden-autotest.exe` (default `./dist/eden-autotest.exe`).
- `EDEN_FFMPEG_EXE` — path to `ffmpeg` (default `ffmpeg` on `PATH`).
- `EDEN_GAMES_DIR` — default folder scanned by `eden_list_games`.
- `EDEN_DEFAULT_DISPLAY` — default monitor index (default `0`).
- `EDEN_DEFAULT_HIDDEN` — start hidden by default (`true`/`false`, default `false`).
- `EDEN_DEFAULT_AUDIO` — start unmuted by default (`true`/`false`, default `false`).
- `EDEN_DEFAULT_AUTO_PAUSE` — auto-pause on `eden_screenshot` and resume/re-pause around `eden_input` so the game freezes while an LLM thinks (`true`/`false`, default `true`; set `false` or pass `auto_pause=False` / `pause=False` for continuous live play with fast local LLMs).
- `EDEN_DEFAULT_ENCODER` — force video encoder (`auto`, `h264_amf`, `h264_nvenc`, `h264_qsv`, `libx264`; default `auto`).
- `EDEN_DEFAULT_QP` / `EDEN_DEFAULT_FPS` — default recording quality and container FPS (defaults `23` and `60`).
- `EDEN_VLM_URL` / `EDEN_VLM_MODEL` — local OpenAI-compatible VLM endpoint used by `eden_autopilot` and `player/vlm_player.py` (default `http://127.0.0.1:8085/v1`).
