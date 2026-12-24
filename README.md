# eden-autotest

Local RPC bridge and MCP server for automating the [Eden](https://git.eden-emu.dev/eden-emu/eden) Nintendo Switch emulator in the background.

Lets scripts or AI agents launch games, send controller input, take screenshots, record 60 FPS video, and step frames without taking over your keyboard, mouse, or screen. Works hidden, minimized, behind other windows, and while Windows is locked (`Win + L`). Eden audio is muted by default (`--audio` to turn it on).

## Layout

- `bridge/` — Standalone C++ localhost RPC bridge (`autotest_types.h`, `autotest_input.*`, `autotest_recorder.*`, `autotest_server.*`) using Eden's bundled `cpp-httplib`, `nlohmann/json`, `stb_image_write`, and `InputCommon::VirtualGamepad`.
- `patches/` — Minimal tracked hooks against Eden (`eden-v0.2.1-hooks.patch`) enabling offscreen Vulkan screenshots/streaming when hidden, `--autotest-port`, `--hidden`, and 0% muted null audio by default (`--audio` to opt in).
- `build.ps1` — Clones Eden `v0.2.1` (if absent), applies the hook patch, syncs `bridge/`, builds headless SDL CLI (`yuzu-cmd`) with VS 2022 + Ninja, and installs `eden-autotest.exe` to `D:\emulators\eden_autotest\`.
- `mcp/` — Global multi-game Python MCP server (`client.py`, `staging.py`, `session.py`, `server.py`) with isolated config/mod staging and MD5-verified NAND save snapshots.

## Building

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1
```

Requires Visual Studio 2022 Build Tools (x64), CMake, Ninja, and Git. `build.ps1` fetches portable Khronos `glslang` into `tools/glslang/` automatically — no system-wide Vulkan SDK install is required.

## Upgrading to a newer Eden tag (e.g. `v0.2.2`)

```powershell
cd eden-src
git fetch --tags
git rebase v0.2.2
cd ..
.\build.ps1
```

## MCP Server Setup

```powershell
cd mcp
uv venv .venv
uv pip install --python .venv\Scripts\python.exe "mcp>=1.2.0" "httpx>=0.27.0"
```

Register in `~/.gemini/config/mcp_config.json` pointing `command` to `mcp\.venv\Scripts\python.exe` and `args` to `[".../mcp/server.py"]`.
