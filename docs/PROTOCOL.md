# eden-autotest Developer & Protocol Reference

Low-level architecture, HTTP RPC endpoints, and `EDNSHM01` shared-memory ABI for developers integrating custom bots, test harnesses, or inference engines (such as `game-pilot` or custom Rust/C++ Vision-Language-Action runtimes).

## Repository Layout

- `bridge/` — Self-contained C++ localhost RPC bridge (`autotest_types.h`, `autotest_input.*`, `autotest_recorder.*`, `autotest_shm.*`, `autotest_server.*`) with vendored single-header `httplib.h`, `json.hpp`, and `stb_image_write.h` (`bridge/vendor/`) and `InputCommon::VirtualGamepad`. Compiles cleanly against both stable Eden (SDL2) and nightly Eden (SDL3, when `EDEN_AUTOTEST_SDL3` is defined).
- `patches/` — Minimal tracked hooks against Eden:
  - `eden-v0.2.1-hooks.patch` *(default — stable release, SDL2)*
  - `eden-db6678994b-hooks.patch` *(experimental `-Nightly` opt-in, SDL3)*
- `mcp/` — Python MCP stdio server (`client.py`, `staging.py`, `session.py`, `video.py`, `server.py`) with isolated config/mod staging, MD5-verified NAND save snapshots, `eden_extract_frames` image fallback, and `eden_autopilot`.
- `player/` — Standalone local VLM loop (`vlm_player.py`) and zero-dependency shared-memory reader/benchmark (`shm_reader.py`).

## HTTP RPC Endpoints (`127.0.0.1:<port>`)

- `GET /health` — Status, `title_id`, `paused`, `visible`, `frame_count`, `current_fps`, `recording`, `shm_active`, `shm_name`.
- `GET /status?frames=60` — Health + per-frame frametime array and stats (`avg_fps`, `median_ms`, `p95_ms`, `p99_ms`, `stutter_count`, `stutter_pct`).
- `GET /screenshot?width=1280&height=720&format=png` — Captures a frame (`format=png` or `format=raw` uncompressed `BGRA8`). Sets `X-Width`, `X-Height`, `X-Frame-Index`, `X-Timestamp-Us`.
- `POST /input` — Synchronous button tap/hold, analog sticks (`-1.0..1.0`), motion/gyro, or timed `sequence` array.
- `POST /input/chunk` — Non-blocking, latest-chunk-wins 30 Hz action-chunk playback:
  ```json
  {
    "player": 0,
    "slice_ms": 33,
    "release_at_end": false,
    "idle_release_ms": 1200,
    "slices": [
      {"buttons": ["A"], "left_stick": [0.0, 1.0], "right_stick": [0.0, 0.0]}
    ]
  }
  ```
  Preempts any in-flight chunk seamlessly without releasing continuously held buttons.
- `POST /input/release` — Cancels any active chunk and releases all held buttons and sticks immediately.
- `POST /pause`, `POST /resume`, `POST /step` (`{"frames": 1, "timeout_ms": 5000}`).
- `POST /record/start`, `GET /record/status`, `POST /record/stop` — Zero-stall native Vulkan → `ffmpeg` capture (`auto` encoder probe: `h264_amf` → `h264_nvenc` → `h264_qsv` → `libx264`).
- `POST /window` (`{"visible": true|false}`), `POST /shutdown`.

## Low-Latency Shared-Memory Frame Stream (`ABI v1` / `EDNSHM01`)

For ultra-low-latency local vision consumers, `eden-autotest` can publish every rendered frame into a lock-free, triple-buffered shared-memory ring (`CreateFileMappingW` on Windows, `shm_open` on POSIX) — skipping PNG/JPEG encoding, base64, and HTTP frame transfers completely. Works simultaneously alongside `/record/start` (with automatic 2×2 box downscaling when resolutions differ).

### Control Endpoints

- `POST /shm/start` — Body (all fields optional): `{"width": 640, "height": 360, "name": "Local\\eden-autotest-frame-27770"}`. Returns `name`, `total_bytes`, `header_size`, `slot_count`, `slot_stride`, `width`, `height`, `pixel_format` (`"bgra8"`), and `writer_pid`.
- `GET /shm/status` — Current state, `frames_published`, `last_frame_index`, and `last_timestamp_us`.
- `POST /shm/stop` — Clears the `active` flag (`flags = 0`) and unmaps/closes the shared memory.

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
