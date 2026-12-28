# eden-autotest

Run and automate the [Eden](https://git.eden-emu.dev/eden-emu/eden) Nintendo Switch emulator in the background with scripts or AI agents.

Launch games, send virtual controller input, take screenshots, record 60 FPS video, and step frames without touching your real keyboard, mouse, or active window. Works on a second monitor, completely hidden, behind other apps, or while Windows is locked (`Win + L`). Game audio is muted by default (`--audio` to turn it on).

## Building

### Stable Eden (Default — Recommended)

Builds against the official **`v0.2.1`** release. Requires Visual Studio 2022 Build Tools (x64), CMake, Ninja, and Git:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1
```

This creates `dist\eden-autotest.exe` (use `-InstallDir <path>` to install elsewhere).

### Nightly Eden (Experimental Opt-In)

> **Warning:** Nightly Eden builds change frequently, so `-Nightly` is pinned to a tested nightly commit (`db6678994b`) and **may break or fail to compile on newer nightly commits** until the hooks are updated. Use the default stable build unless you specifically need nightly fixes.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1 -Nightly
```

Nightly builds download a portable Clang toolchain automatically into `tools\llvm\` (no Visual Studio required) and build in a separate `build-nightly\` folder so switching between stable and nightly won't wipe your build cache.

### Useful Build Flags

- `-InstallDir <path>` — where to copy `eden-autotest.exe` (default `.\dist`).
- `-EdenTag <tag-or-commit>` — target a specific Eden release tag or commit.
- `-Upgrade` — fetch a newer tag/commit and rebase hooks onto it (e.g. `.\build.ps1 -EdenTag v0.3.0 -Upgrade`).
- `-Arch <cpu>` — CPU optimization target for `-Nightly` (default `x86-64-v3`, e.g. `znver4`).
- `-Clean` — wipe the build folder and rebuild from scratch.

## MCP Server Setup (Claude, Cursor, Antigravity, Hermes, etc.)

Run the setup script to create `mcp\.venv` and print a ready-to-paste MCP config:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\setup-mcp.ps1
```

Paste the printed JSON into your MCP client config (example):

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

### Window & CLI Flags (`eden-autotest.exe`)

- `--autotest-port <port>` — start the local control server on `127.0.0.1:<port>`.
- `--autotest-host <ip>` — bind address (default `127.0.0.1`).
- `--display <index>` — open on a specific monitor (`0` = primary/Monitor 1, `1` = Monitor 2, etc.) without stealing focus on Windows.
- `--hidden` — run completely offscreen with no visible window.
- `--audio` — enable game audio (muted at 0% by default).

### Optional MCP Environment Variables

- `EDEN_AUTOTEST_EXE` — path to `eden-autotest.exe` (default `.\dist\eden-autotest.exe`).
- `EDEN_FFMPEG_EXE` — path to `ffmpeg` (default `ffmpeg` on `PATH`).
- `EDEN_GAMES_DIR` — folder scanned by `eden_list_games`.
- `EDEN_DEFAULT_DISPLAY` — default monitor index (`0` = Monitor 1, `1` = Monitor 2).
- `EDEN_DEFAULT_HIDDEN` — start hidden by default (`true` / `false`, default `false`).
- `EDEN_DEFAULT_AUDIO` — start unmuted by default (`true` / `false`, default `false`).
- `EDEN_DEFAULT_AUTO_PAUSE` — pause the game while an AI thinks between screenshots and inputs (`true` / `false`, default `true`; set `false` for continuous live play with fast local models).
- `EDEN_DEFAULT_ENCODER` — force a video encoder (`auto`, `h264_amf`, `h264_nvenc`, `h264_qsv`, `libx264`; default `auto`).
- `EDEN_DEFAULT_QP` / `EDEN_DEFAULT_FPS` — default recording quality and FPS (`23` and `60`).
- `EDEN_VLM_URL` / `EDEN_VLM_MODEL` — local OpenAI-compatible VLM server for `eden_autopilot` (default `http://127.0.0.1:8085/v1`).

---

## Developer Docs

Building a custom bot, external driver, or low-latency vision engine? See [docs/PROTOCOL.md](docs/PROTOCOL.md) for the HTTP RPC endpoints, 30 Hz `/input/chunk` format, and `EDNSHM01` shared-memory frame spec.
