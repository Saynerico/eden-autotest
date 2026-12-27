# eden-autotest

Local RPC bridge and MCP server for automating the [Eden](https://git.eden-emu.dev/eden-emu/eden) Nintendo Switch emulator in the background.

Lets scripts or AI agents launch games, send controller input, take screenshots, record 60 FPS video, and step frames without taking over your keyboard, mouse, or screen. Works hidden, minimized, behind other windows, and while Windows is locked (`Win + L`). Eden audio is muted by default (`--audio` to turn it on).

## Layout

- `bridge/` — Standalone, self-contained C++ localhost RPC bridge (`autotest_types.h`, `autotest_input.*`, `autotest_recorder.*`, `autotest_shm.*`, `autotest_server.*`) with vendored single-header `httplib.h`, `json.hpp`, and `stb_image_write.h` (`bridge/vendor/`) and `InputCommon::VirtualGamepad`. Compiles cleanly against both stable Eden (SDL2) and nightly Eden (SDL3).
- `patches/` — Minimal tracked hooks against Eden:
  - `eden-v0.2.1-hooks.patch` *(default — stable release)*
  - `eden-8aeb5cdd3d-hooks.patch` *(experimental `-Nightly` opt-in)*
- `build.ps1` — Clones Eden (`v0.2.1` stable by default, or pinned nightly `8aeb5cdd3d` with `-Nightly`), applies the matching hook patch, syncs `bridge/`, builds headless CLI (`yuzu-cmd`) with Ninja, and installs `eden-autotest.exe` to `./dist` (or `-InstallDir <path>`).
- `mcp/` — Global multi-game Python MCP server (`client.py`, `staging.py`, `session.py`, `video.py`, `server.py`) with isolated config/mod staging, MD5-verified NAND save snapshots, `eden_extract_frames` image-only fallback, and `eden_autopilot` handoff to a local VLM.
- `player/` — Standalone real-time local VLM player loop (`vlm_player.py`) and zero-dependency shared-memory frame reader (`shm_reader.py`).

## Building

### Stable Eden (Default — Recommended)

Builds against the official **`v0.2.1`** release using Visual Studio 2022 Build Tools (x64), CMake, Ninja, and Git (`glslang` is fetched automatically into `tools/glslang/`):

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1
```

### Nightly Eden (Experimental Opt-In)

> **Warning:** Nightly Eden builds change frequently (compiler toolchains, C++20 modules, SDL3, and internal APIs). `-Nightly` is pinned to a tested nightly commit (`8aeb5cdd3d`) and **may break or fail to patch/compile on newer nightly commits** until hooks are updated. Use the default stable build unless you specifically need nightly fixes.

Builds against the pinned nightly commit (`8aeb5cdd3d`) in a separate `eden-src-nightly/` + `build-nightly/` directory using portable `llvm-mingw` (auto-fetched into `tools/llvm/`, no Visual Studio required):

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1 -Nightly
```

Optional flags for either mode: `-InstallDir <path>` (default `./dist`), `-EdenTag <tag-or-commit>`, `-Arch <cpu>` (nightly only, default `x86-64-v3`, e.g. `znver4`), `-Clean`.

## Upgrading to a newer Eden release or nightly commit

```powershell
# Stable release tag (e.g. future v0.3.0):
powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1 -EdenTag v0.3.0 -Upgrade

# Nightly commit (experimental):
powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1 -Nightly -EdenTag <commit-sha> -Upgrade
```

This fetches the new ref, rebases the local `autotest` branch onto it, exports `patches/eden-<ref>-hooks.patch`, and rebuilds.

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
- `--audio` — enable audio (muted at 0% volume by default in autotest mode).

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

## Low-Latency Shared-Memory Frame Stream (`ABI v1` / `EDNSHM01`)

For ultra-low-latency local vision consumers (such as custom inference engines or real-time bots), `eden-autotest` can publish every rendered frame into a lock-free, triple-buffered shared-memory ring (`CreateFileMappingW` on Windows, `shm_open` on POSIX) — skipping PNG/JPEG encoding, base64, and HTTP frame transfers completely. Works simultaneously alongside `/record/start`.

### Control Endpoints

- `POST /shm/start` — Body (all fields optional): `{"width": 640, "height": 360, "name": "Local\\eden-autotest-frame-27770"}`. Returns `name`, `total_bytes`, `header_size`, `slot_count`, `slot_stride`, `width`, `height`, `pixel_format` (`"bgra8"`), and `writer_pid`.
- `GET /shm/status` — Current state, `frames_published`, `last_frame_index`, and `last_timestamp_us`.
- `POST /shm/stop` — Clears the `active` flag (`flags = 0`) and unmaps/closes the shared memory.
- `POST /input/chunk` — Non-blocking, latest-chunk-wins 30 Hz action-chunk playback (`{"slice_ms": 33, "release_at_end": false, "idle_release_ms": 1200, "slices": [{"buttons": ["A"], "left_stick": [0, 1], "right_stick": [0, 0]}, ...]}`). Preempts any in-flight chunk seamlessly without releasing continuously held buttons.
- `POST /input/release` — Cancels any active chunk and releases all held buttons and sticks immediately.

### Binary Layout (`ABI v1`, Little-Endian, 64-Byte Aligned)

Total mapping size: `64 + slot_count * slot_stride`, where `slot_count = 3` and `slot_stride = 64 + align_up(width * height * 4, 64)`.

```rust
#[repr(C)]
pub struct ShmHeader {
    pub magic: [u8; 8],    // Offset  0: *b"EDNSHM01"
    pub version: u32,      // Offset  8: 1
    pub header_size: u32,  // Offset 12: 64
    pub slot_count: u32,   // Offset 16: 3
    pub slot_stride: u32,  // Offset 20: 64 + align_up(width * height * 4, 64)
    pub width: u32,        // Offset 24: frame width in pixels
    pub height: u32,       // Offset 28: frame height in pixels
    pub pixel_format: u32, // Offset 32: 1 = BGRA8 (B,G,R,A top-to-bottom, no row padding)
    pub flags: u32,        // Offset 36: bit 0 = active (1 while streaming, 0 on stop)
    pub publish_seq: u64,  // Offset 40: monotonic published frame count (atomic Release/Acquire)
    pub latest_slot: u32,  // Offset 48: index [0..slot_count-1] of newest completed slot
    pub writer_pid: u32,   // Offset 52: OS PID of eden-autotest.exe
    pub reserved: u64,     // Offset 56: 0
} // sizeof == 64

#[repr(C)]
pub struct ShmSlotHeader {
    pub seq: u64,          // Offset  0: seqlock (odd = writer active, even = complete frame)
    pub frame_index: u64,  // Offset  8: Eden Vulkan compositor frame counter
    pub timestamp_us: u64, // Offset 16: steady_clock microseconds when captured
    pub width: u32,        // Offset 24: frame width in pixels
    pub height: u32,       // Offset 28: frame height in pixels
    pub stride_bytes: u32, // Offset 32: width * 4
    pub byte_size: u32,    // Offset 36: width * height * 4
    pub pixel_format: u32, // Offset 40: 1 = BGRA8
    pub reserved0: u32,    // Offset 44: 0
    pub reserved1: u64,    // Offset 48: 0
    pub reserved2: u64,    // Offset 56: 0
} // sizeof == 64; pixel payload starts immediately at slot_offset + 64
```

### Lock-Free Reader Protocol (Latest-Frame-Wins)

1. Open mapping read-only (`OpenFileMappingW(FILE_MAP_READ, FALSE, name)` + `MapViewOfFile`, or `mmap` in Python) using `name` and `total_bytes` from `POST /shm/start`.
2. Verify `magic == b"EDNSHM01"`, `version == 1`, `header_size == 64`.
3. Load `publish_seq` (Acquire). If `0`, no frame has been published yet.
4. Load `s = latest_slot` (Acquire), compute `slot_base = header_size + s * slot_stride`.
5. Load `seq1 = slot[s].seq` (Acquire). If `seq1 == 0 || (seq1 & 1) != 0`, retry (writer active).
6. Read metadata and copy `byte_size` BGRA8 bytes from `slot_base + 64`.
7. Load `seq2 = slot[s].seq` (Acquire). If `seq1 != seq2`, retry; otherwise the frame is guaranteed tear-free.

See `player/shm_reader.py` for a zero-dependency Python reference reader and latency benchmark.
