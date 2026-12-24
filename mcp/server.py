"""Global multi-game MCP server for driving Eden (eden-autotest.exe) in the background."""

from __future__ import annotations

import json
import logging
import os
import sys
import tempfile
from pathlib import Path
from typing import Any

from mcp.server.mcpserver import Image, MCPServer
from mcp.types import ImageContent, TextContent

_PLAYER_DIR = Path(__file__).resolve().parent.parent / "player"
if str(_PLAYER_DIR) not in sys.path:
    sys.path.insert(0, str(_PLAYER_DIR))

from session import (
    DEFAULT_AUDIO,
    DEFAULT_AUTO_PAUSE,
    DEFAULT_DISPLAY,
    DEFAULT_ENCODER,
    DEFAULT_FFMPEG_EXE,
    DEFAULT_FPS,
    DEFAULT_GAMES_DIR,
    DEFAULT_HIDDEN,
    DEFAULT_QP,
    DEFAULT_VLM_MODEL,
    DEFAULT_VLM_URL,
    SessionManager,
)
from staging import discover_games, save_snapshot_op
from video import extract_frames
from vlm_player import run_vlm_autopilot

logging.getLogger("httpx").setLevel(logging.WARNING)
logging.getLogger("httpcore").setLevel(logging.WARNING)

mcp = MCPServer("eden-autotest")
manager = SessionManager()


@mcp.tool()
def eden_list_games(games_dir: str = "") -> dict[str, Any]:
    """List Nintendo Switch ROMs (.nsp/.xci/.nsz) and their Title IDs in games_dir (or EDEN_GAMES_DIR)."""
    target_dir = games_dir or DEFAULT_GAMES_DIR
    if not target_dir:
        return {
            "ok": False,
            "error": "No games_dir provided and EDEN_GAMES_DIR env var is not set.",
        }
    games = discover_games(target_dir)
    return {"ok": True, "games_dir": target_dir, "count": len(games), "games": games}


@mcp.tool()
def eden_launch(
    rom_path: str,
    mods: list[str] | None = None,
    title_id: str = "",
    hidden: bool = DEFAULT_HIDDEN,
    display: int = DEFAULT_DISPLAY,
    audio: bool = DEFAULT_AUDIO,
    auto_pause: bool = DEFAULT_AUTO_PAUSE,
    cpu_boost: bool = False,
    speed_limit: int = 100,
    docked: bool = True,
    save_snapshot: str = "",
    snapshot_dir: str = "",
    user_profile: str = "",
    wait_frames: int = 1,
    session_id: str = "default",
) -> dict[str, Any]:
    """Launch any Switch ROM in eden-autotest.exe (muted & auto_pause=True by default; set auto_pause=False for continuous live play)."""
    return manager.launch(
        rom_path,
        session_id=session_id,
        mods=mods,
        title_id=title_id,
        hidden=hidden,
        display=display,
        audio=audio,
        auto_pause=auto_pause,
        cpu_boost=cpu_boost,
        speed_limit=speed_limit,
        docked=docked,
        save_snapshot=save_snapshot,
        snapshot_dir=snapshot_dir,
        user_profile=user_profile,
        wait_frames=wait_frames,
    )


@mcp.tool()
def eden_sessions() -> dict[str, Any]:
    """List active eden-autotest sessions (session_id, alive, pid, port, title_id, staged_mods)."""
    sessions = manager.list_sessions()
    return {"ok": True, "count": len(sessions), "sessions": sessions}


@mcp.tool()
def eden_status(frames: int = 60, session_id: str = "default") -> dict[str, Any]:
    """Get live emulator status, FPS, paused/visible state, and recent frametime percentiles."""
    sess = manager.get(session_id)
    data = sess.client.status(frames=frames)
    data["session_id"] = session_id
    data["staged_mods"] = sess.staged_mods
    return data


@mcp.tool(structured_output=False)
def eden_screenshot(
    output_path: str = "",
    width: int = 1280,
    height: int = 720,
    pause: bool | None = None,
    session_id: str = "default",
) -> list[TextContent | ImageContent]:
    """Capture a native Vulkan framebuffer PNG. Pauses emulation by default when auto_pause=True (pass pause=False for zero-pause live mode)."""
    sess = manager.get(session_id)
    should_pause = pause if pause is not None else (sess.auto_pause and not sess.recording)
    if should_pause and not sess.is_paused:
        sess.client.pause()
        sess.is_paused = True

    png_bytes, meta = sess.client.screenshot(width=width, height=height, fmt="png")

    if output_path:
        out_p = Path(output_path)
        out_p.parent.mkdir(parents=True, exist_ok=True)
    else:
        tmp_dir = Path(tempfile.gettempdir()) / "eden_autotest_shots"
        tmp_dir.mkdir(parents=True, exist_ok=True)
        out_p = tmp_dir / f"{session_id}_f{meta['frame_index']}.png"

    out_p.write_bytes(png_bytes)
    info = {
        "ok": True,
        "path": str(out_p),
        "bytes": len(png_bytes),
        "paused": sess.is_paused,
        **meta,
    }
    return [
        TextContent(type="text", text=json.dumps(info)),
        Image(data=png_bytes, format="png").to_image_content(),
    ]


@mcp.tool()
def eden_input(
    tap: list[str] | None = None,
    buttons: dict[str, bool] | None = None,
    left_stick: list[float] | None = None,
    right_stick: list[float] | None = None,
    motion: dict[str, Any] | None = None,
    hold_ms: int = 0,
    wait_ms: int = 0,
    sequence: list[dict[str, Any]] | None = None,
    reset: bool = False,
    player: int = 0,
    resume: bool = True,
    re_pause: bool | None = None,
    session_id: str = "default",
) -> dict[str, Any]:
    """Send background Pro Controller input into VirtualGamepad. Auto-resumes if paused and re-pauses after when auto_pause=True (pass re_pause=False or auto_pause=False for continuous live play)."""
    sess = manager.get(session_id)
    if resume and sess.is_paused:
        sess.client.resume()
        sess.is_paused = False

    payload: dict[str, Any] = {"player": player}
    if sequence is not None:
        payload["sequence"] = sequence
    else:
        if reset:
            payload["reset"] = True
        if tap is not None:
            payload["tap"] = tap
        if buttons is not None:
            payload["buttons"] = buttons
        if left_stick is not None:
            payload["left_stick"] = left_stick
        if right_stick is not None:
            payload["right_stick"] = right_stick
        if motion is not None:
            payload["motion"] = motion
        if hold_ms > 0:
            payload["hold_ms"] = hold_ms
        if wait_ms > 0:
            payload["wait_ms"] = wait_ms
    resp = sess.client.send_input(payload)

    should_repause = re_pause if re_pause is not None else (sess.auto_pause and not sess.recording)
    if should_repause and not sess.is_paused:
        sess.client.pause()
        sess.is_paused = True

    resp["paused"] = sess.is_paused
    return resp


@mcp.tool()
def eden_pause(session_id: str = "default") -> dict[str, Any]:
    """Pause emulation cleanly (caches latest screenshot before pausing)."""
    sess = manager.get(session_id)
    resp = sess.client.pause()
    sess.is_paused = bool(resp.get("paused", True))
    return resp


@mcp.tool()
def eden_resume(session_id: str = "default") -> dict[str, Any]:
    """Resume emulation after pause."""
    sess = manager.get(session_id)
    resp = sess.client.resume()
    sess.is_paused = bool(resp.get("paused", False))
    return resp


@mcp.tool()
def eden_step_frames(
    frames: int = 1, timeout_ms: int = 5000, session_id: str = "default"
) -> dict[str, Any]:
    """Advance emulation by exactly N rendered frames and re-pause."""
    sess = manager.get(session_id)
    resp = sess.client.step_frames(frames=frames, timeout_ms=timeout_ms)
    sess.is_paused = bool(resp.get("paused", True))
    return resp


@mcp.tool()
def eden_window(visible: bool, session_id: str = "default") -> dict[str, Any]:
    """Show or hide the Eden SDL window on demand without restarting emulation."""
    return manager.get(session_id).client.set_window(visible=visible)


@mcp.tool()
def eden_record_start(
    output_path: str,
    fps: int = DEFAULT_FPS,
    qp: int = DEFAULT_QP,
    encoder: str = DEFAULT_ENCODER,
    mode: str = "realtime",
    duration_s: float = 0.0,
    width: int = 1280,
    height: int = 720,
    write_meta: bool = True,
    session_id: str = "default",
) -> dict[str, Any]:
    """Start zero-stall native Vulkan -> ffmpeg video capture (encoder='auto' picks AMF -> NVENC -> QSV -> libx264)."""
    sess = manager.get(session_id)
    payload: dict[str, Any] = {
        "output": output_path,
        "fps": fps,
        "qp": qp,
        "encoder": encoder,
        "mode": mode,
        "duration_s": duration_s,
        "width": width,
        "height": height,
        "write_meta": write_meta,
    }
    if os.path.isfile(DEFAULT_FFMPEG_EXE):
        payload["ffmpeg"] = DEFAULT_FFMPEG_EXE
    if sess.is_paused:
        sess.client.resume()
        sess.is_paused = False
    resp = sess.client.record_start(payload)
    if resp.get("recording"):
        sess.recording = True
    return resp


@mcp.tool()
def eden_record_status(session_id: str = "default") -> dict[str, Any]:
    """Check active recording progress (elapsed_s, frames_received/written/dropped, encoder)."""
    return manager.get(session_id).client.record_status()


@mcp.tool()
def eden_record_stop(session_id: str = "default") -> dict[str, Any]:
    """Stop active video capture, finalize the MP4, and return exact engine frametime stats."""
    sess = manager.get(session_id)
    sess.recording = False
    return sess.client.record_stop()


@mcp.tool(structured_output=False)
def eden_extract_frames(
    video_path: str,
    fps: float = 2.0,
    start_s: float = 0.0,
    end_s: float = 0.0,
    max_frames: int = 8,
    width: int = 640,
    contact_sheet: bool = False,
    output_dir: str = "",
) -> list[TextContent | ImageContent]:
    """Extract PNG frames or a tiled contact sheet from a recorded MP4 for image-only LLMs."""
    info, png_list = extract_frames(
        video_path,
        DEFAULT_FFMPEG_EXE,
        fps=fps,
        start_s=start_s,
        end_s=end_s,
        max_frames=max_frames,
        width=width,
        contact_sheet=contact_sheet,
        output_dir=output_dir,
    )
    out: list[TextContent | ImageContent] = [TextContent(type="text", text=json.dumps(info))]
    for png_bytes in png_list:
        out.append(Image(data=png_bytes, format="png").to_image_content())
    return out


@mcp.tool()
def eden_save_snapshot(
    action: str,
    title_id: str,
    snapshot_dir: str,
    snapshot_name: str = "",
    user_profile: str = "",
) -> dict[str, Any]:
    """Manage MD5-verified Switch NAND save snapshots ('list', 'backup', 'restore') for any Title ID."""
    return save_snapshot_op(
        action=action,
        title_id=title_id,
        snapshot_dir=snapshot_dir,
        snapshot_name=snapshot_name,
        user_profile=user_profile,
    )


@mcp.tool()
def eden_autopilot(
    goal: str,
    duration_s: float = 15.0,
    record_path: str = "",
    vlm_url: str = "",
    model: str = "",
    width: int = 640,
    height: int = 360,
    fast: bool = True,
    temperature: float = 0.35,
    step_interval_ms: int = 0,
    session_id: str = "default",
) -> dict[str, Any]:
    """Hand live real-time gameplay to a local OpenAI-compatible VLM (640x360 fast mode by default; pass 896x504/fast=False for small-text RPG menus)."""
    sess = manager.get(session_id)
    prev_paused = sess.is_paused
    sess.is_paused = False
    res = run_vlm_autopilot(
        sess.client.base_url,
        goal,
        duration_s=duration_s,
        vlm_url=vlm_url or DEFAULT_VLM_URL,
        model=model or DEFAULT_VLM_MODEL,
        width=width,
        height=height,
        fast=fast,
        temperature=temperature,
        step_interval_ms=step_interval_ms,
        record_path=record_path,
        record_fps=DEFAULT_FPS,
        record_qp=DEFAULT_QP,
        record_encoder=DEFAULT_ENCODER,
        ffmpeg_path=DEFAULT_FFMPEG_EXE if os.path.isfile(DEFAULT_FFMPEG_EXE) else "",
    )
    if sess.auto_pause or prev_paused:
        sess.client.pause()
        sess.is_paused = True
    return res


@mcp.tool()
def eden_stop(session_id: str = "default") -> dict[str, Any]:
    """Cleanly shut down eden-autotest.exe (finalizing any recording) and remove temp staging files."""
    return manager.stop(session_id)


if __name__ == "__main__":
    mcp.run(transport="stdio")
