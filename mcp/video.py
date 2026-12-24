"""FFmpeg-based frame extraction and contact-sheet storyboard generator for image-only LLMs."""

from __future__ import annotations

import json
import math
import subprocess
import tempfile
from pathlib import Path
from typing import Any


def extract_frames(
    video_path: str,
    ffmpeg_exe: str,
    *,
    fps: float = 2.0,
    start_s: float = 0.0,
    end_s: float = 0.0,
    max_frames: int = 8,
    width: int = 640,
    contact_sheet: bool = False,
    output_dir: str = "",
) -> tuple[dict[str, Any], list[bytes]]:
    """Extract PNG frames (or a single tiled contact sheet) from a recorded MP4."""
    src = Path(video_path)
    if not src.is_file():
        return {"ok": False, "error": f"Video file not found: {src}"}, []

    max_frames = max(1, min(int(max_frames), 32))
    width = max(160, min(int(width), 1920))
    fps = max(0.1, min(float(fps), 60.0))

    if output_dir:
        out_dir = Path(output_dir)
        out_dir.mkdir(parents=True, exist_ok=True)
    else:
        out_dir = Path(tempfile.mkdtemp(prefix="eden_frames_"))

    # Build ffmpeg input range flags
    cmd: list[str] = [ffmpeg_exe, "-y", "-hide_banner", "-loglevel", "error"]
    if start_s > 0.0:
        cmd.extend(["-ss", f"{start_s:.3f}"])
    cmd.extend(["-i", str(src)])
    if end_s > start_s:
        cmd.extend(["-t", f"{end_s - start_s:.3f}"])

    # Load matching .meta.json telemetry if present beside the MP4
    meta_stats: dict[str, Any] | None = None
    meta_file = Path(str(src) + ".meta.json")
    if meta_file.is_file():
        try:
            raw_meta = json.loads(meta_file.read_text(encoding="utf-8"))
            meta_stats = {
                "duration_s": raw_meta.get("duration_s"),
                "unique_frames": raw_meta.get("unique_frames"),
                "frames_dropped": raw_meta.get("frames_dropped"),
                "encoder": raw_meta.get("encoder"),
                "stats": raw_meta.get("stats"),
            }
        except Exception:
            pass

    creation_flags = getattr(subprocess, "CREATE_NO_WINDOW", 0)

    if contact_sheet:
        cols = min(4, max(1, int(math.ceil(math.sqrt(max_frames)))))
        rows = int(math.ceil(max_frames / cols))
        sheet_path = out_dir / f"{src.stem}_sheet.png"
        vf = (
            f"fps={fps:.4f},"
            f"scale={width}:-2:flags=lanczos,"
            f"tile={cols}x{rows}:padding=4:margin=4:color=black"
        )
        cmd.extend(["-vf", vf, "-frames:v", "1", str(sheet_path)])
        proc = subprocess.run(cmd, capture_output=True, text=True, creationflags=creation_flags)
        if proc.returncode != 0 or not sheet_path.is_file():
            return {
                "ok": False,
                "error": f"ffmpeg contact_sheet failed (code={proc.returncode}): {proc.stderr.strip()}",
            }, []

        png_bytes = sheet_path.read_bytes()
        info: dict[str, Any] = {
            "ok": True,
            "mode": "contact_sheet",
            "video_path": str(src),
            "path": str(sheet_path),
            "grid": f"{cols}x{rows}",
            "fps": fps,
            "start_s": start_s,
            "end_s": end_s,
            "bytes": len(png_bytes),
        }
        if meta_stats:
            info["meta"] = meta_stats
        return info, [png_bytes]

    # Individual frame PNGs
    pattern = str(out_dir / "frame_%03d.png")
    vf = f"fps={fps:.4f},scale={width}:-2:flags=lanczos"
    cmd.extend(["-vf", vf, "-frames:v", str(max_frames), pattern])
    proc = subprocess.run(cmd, capture_output=True, text=True, creationflags=creation_flags)
    if proc.returncode != 0:
        return {
            "ok": False,
            "error": f"ffmpeg extract failed (code={proc.returncode}): {proc.stderr.strip()}",
        }, []

    frame_files = sorted(out_dir.glob("frame_*.png"))
    if not frame_files:
        return {"ok": False, "error": "No frames extracted from video"}, []

    images: list[bytes] = []
    frame_entries: list[dict[str, Any]] = []
    for idx, fp in enumerate(frame_files):
        data = fp.read_bytes()
        images.append(data)
        frame_entries.append(
            {
                "index": idx,
                "approx_time_s": round(start_s + idx / fps, 3),
                "path": str(fp),
                "bytes": len(data),
            }
        )

    info = {
        "ok": True,
        "mode": "frames",
        "video_path": str(src),
        "count": len(frame_entries),
        "fps": fps,
        "start_s": start_s,
        "end_s": end_s,
        "frames": frame_entries,
    }
    if meta_stats:
        info["meta"] = meta_stats
    return info, images
