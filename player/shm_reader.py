"""Zero-dependency reference reader for eden-autotest shared-memory frames (ABI v1 / EDNSHM01).

Reads lock-free, tear-free BGRA8 frames published by `POST /shm/start` on eden-autotest.exe.
Works out of the box on Windows via `mmap` named shared memory (and POSIX via `shm_open`).
"""

from __future__ import annotations

import argparse
import mmap
import os
import struct
import sys
import time
from dataclasses import dataclass
from typing import Any

SHM_MAGIC = b"EDNSHM01"
SHM_VERSION = 1
SHM_HEADER_FMT = "<8sIIIIIIIIQIIQ"  # 64 bytes
SHM_SLOT_HDR_FMT = "<QQQIIIIIIQQ"    # 64 bytes
SHM_HEADER_SIZE = struct.calcsize(SHM_HEADER_FMT)
SHM_SLOT_HDR_SIZE = struct.calcsize(SHM_SLOT_HDR_FMT)
SHM_FLAG_ACTIVE = 1 << 0
SHM_PIXEL_FORMAT_BGRA8 = 1

assert SHM_HEADER_SIZE == 64
assert SHM_SLOT_HDR_SIZE == 64


@dataclass(frozen=True)
class ShmHeaderInfo:
    version: int
    header_size: int
    slot_count: int
    slot_stride: int
    width: int
    height: int
    pixel_format: int
    flags: int
    publish_seq: int
    latest_slot: int
    writer_pid: int

    @property
    def active(self) -> bool:
        return bool(self.flags & SHM_FLAG_ACTIVE)


@dataclass(frozen=True)
class ShmFrame:
    publish_seq: int
    slot_index: int
    slot_seq: int
    frame_index: int
    timestamp_us: int
    width: int
    height: int
    stride_bytes: int
    pixel_format: int
    bgra: bytes


class ShmFrameReader:
    """Lock-free latest-frame-wins reader for eden-autotest EDNSHM01 shared memory."""

    def __init__(self, name: str, total_bytes: int) -> None:
        self.name = name
        self.total_bytes = total_bytes
        self._fd: int | None = None
        if os.name == "nt":
            self._mm = mmap.mmap(-1, total_bytes, tagname=name, access=mmap.ACCESS_READ)
        else:
            shm_path = f"/dev/shm{name}" if name.startswith("/") else f"/dev/shm/{name}"
            self._fd = os.open(shm_path, os.O_RDONLY)
            self._mm = mmap.mmap(self._fd, total_bytes, access=mmap.ACCESS_READ)
        self._buf = memoryview(self._mm)

        hdr = self.header()
        if hdr.version != SHM_VERSION or hdr.header_size != SHM_HEADER_SIZE:
            self.close()
            raise ValueError(
                f"Unsupported SHM header: version={hdr.version}, header_size={hdr.header_size}"
            )
        self._slot_count = hdr.slot_count
        self._slot_stride = hdr.slot_stride
        self._header_size = hdr.header_size

    def close(self) -> None:
        if getattr(self, "_buf", None) is not None:
            self._buf.release()
            self._buf = None  # type: ignore[assignment]
        if getattr(self, "_mm", None) is not None:
            self._mm.close()
            self._mm = None  # type: ignore[assignment]
        if self._fd is not None:
            os.close(self._fd)
            self._fd = None

    def __enter__(self) -> ShmFrameReader:
        return self

    def __exit__(self, *_: Any) -> None:
        self.close()

    def header(self) -> ShmHeaderInfo:
        raw = struct.unpack_from(SHM_HEADER_FMT, self._buf, 0)
        if raw[0] != SHM_MAGIC:
            raise ValueError(f"Invalid SHM magic: {raw[0]!r} (expected {SHM_MAGIC!r})")
        return ShmHeaderInfo(
            version=raw[1],
            header_size=raw[2],
            slot_count=raw[3],
            slot_stride=raw[4],
            width=raw[5],
            height=raw[6],
            pixel_format=raw[7],
            flags=raw[8],
            publish_seq=raw[9],
            latest_slot=raw[10],
            writer_pid=raw[11],
        )

    def read_latest(self, max_retries: int = 8) -> ShmFrame | None:
        """Read the newest complete frame without tearing (returns None if none published yet)."""
        for _ in range(max_retries):
            hdr = self.header()
            if hdr.publish_seq == 0:
                return None
            slot_idx = hdr.latest_slot
            if slot_idx >= self._slot_count:
                continue

            slot_off = self._header_size + slot_idx * self._slot_stride
            slot_hdr = struct.unpack_from(SHM_SLOT_HDR_FMT, self._buf, slot_off)
            seq1 = slot_hdr[0]
            if seq1 == 0 or (seq1 & 1) != 0:
                continue

            frame_index, timestamp_us, width, height, stride_bytes, byte_size, pixel_fmt = (
                slot_hdr[1:8]
            )
            pix_off = slot_off + SHM_SLOT_HDR_SIZE
            if pix_off + byte_size > self.total_bytes:
                continue

            # Copy pixels out of the shared ring slot
            bgra = bytes(self._buf[pix_off : pix_off + byte_size])

            # Confirm seqlock did not advance during copy (guarantees tear-free frame)
            seq2 = struct.unpack_from("<Q", self._buf, slot_off)[0]
            if seq1 == seq2:
                return ShmFrame(
                    publish_seq=hdr.publish_seq,
                    slot_index=slot_idx,
                    slot_seq=seq1,
                    frame_index=frame_index,
                    timestamp_us=timestamp_us,
                    width=width,
                    height=height,
                    stride_bytes=stride_bytes,
                    pixel_format=pixel_fmt,
                    bgra=bgra,
                )
        return None

    def wait_next(self, last_publish_seq: int, timeout_s: float = 2.0) -> ShmFrame | None:
        """Poll until publish_seq > last_publish_seq and return the latest complete frame."""
        deadline = time.perf_counter() + timeout_s
        while time.perf_counter() < deadline:
            hdr = self.header()
            if hdr.publish_seq > last_publish_seq:
                frame = self.read_latest()
                if frame is not None and frame.publish_seq > last_publish_seq:
                    return frame
            if not hdr.active:
                return None
            time.sleep(0.001)
        return None


def _main() -> int:
    import urllib.request
    import json

    parser = argparse.ArgumentParser(description="Benchmark eden-autotest SHM frame stream")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=27770)
    parser.add_argument("--width", type=int, default=640)
    parser.add_argument("--height", type=int, default=360)
    parser.add_argument("--samples", type=int, default=30)
    parser.add_argument("--stop-after", action="store_true")
    args = parser.parse_args()

    base = f"http://{args.host}:{args.port}"
    req = urllib.request.Request(
        f"{base}/shm/start",
        data=json.dumps({"width": args.width, "height": args.height}).encode(),
        headers={"Content-Type": "application/json"},
        method="POST",
    )
    try:
        with urllib.request.urlopen(req, timeout=5) as resp:
            info = json.loads(resp.read().decode())
    except Exception:
        with urllib.request.urlopen(f"{base}/shm/status", timeout=5) as resp:
            info = json.loads(resp.read().decode())

    if not info.get("active"):
        print(f"SHM not active: {info}", file=sys.stderr)
        return 1

    print(
        f"Attached to {info['name']} ({info['width']}x{info['height']}, "
        f"{info['total_bytes']:,} bytes, {info['slot_count']} slots)"
    )

    read_times_ms: list[float] = []
    frame_indices: list[int] = []
    last_pub = 0
    with ShmFrameReader(info["name"], int(info["total_bytes"])) as reader:
        for _ in range(args.samples):
            frame = reader.wait_next(last_pub, timeout_s=3.0)
            if frame is None:
                print("Timed out waiting for next frame", file=sys.stderr)
                break
            t0 = time.perf_counter()
            check = reader.read_latest()
            dt_ms = (time.perf_counter() - t0) * 1000.0
            if check is not None:
                read_times_ms.append(dt_ms)
                frame_indices.append(check.frame_index)
                last_pub = check.publish_seq

    if read_times_ms:
        read_times_ms.sort()
        avg_ms = sum(read_times_ms) / len(read_times_ms)
        p50 = read_times_ms[len(read_times_ms) // 2]
        p95 = read_times_ms[int(len(read_times_ms) * 0.95)]
        print(
            f"Read {len(read_times_ms)} frames (Eden frames {frame_indices[0]}..{frame_indices[-1]}): "
            f"avg={avg_ms:.3f} ms, p50={p50:.3f} ms, p95={p95:.3f} ms"
        )

    if args.stop_after:
        req_stop = urllib.request.Request(f"{base}/shm/stop", data=b"{}", method="POST")
        with urllib.request.urlopen(req_stop, timeout=5) as resp:
            print("Stopped SHM:", resp.read().decode())
    return 0


if __name__ == "__main__":
    raise SystemExit(_main())
