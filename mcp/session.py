"""Session lifecycle manager for background eden-autotest.exe instances."""

from __future__ import annotations

import atexit
import os
import shutil
import socket
import subprocess
import tempfile
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Any

from client import AutotestClient
from staging import extract_title_id, save_snapshot_op, stage_mods, write_isolated_config

_REPO_ROOT = Path(__file__).resolve().parent.parent


def _resolve_default_eden_exe() -> str:
    env_val = os.environ.get("EDEN_AUTOTEST_EXE", "").strip()
    if env_val:
        return env_val
    local_dist = _REPO_ROOT / "dist" / "eden-autotest.exe"
    if local_dist.is_file():
        return str(local_dist)
    return shutil.which("eden-autotest") or str(local_dist)


def _resolve_default_ffmpeg_exe() -> str:
    env_val = os.environ.get("EDEN_FFMPEG_EXE", "").strip()
    if env_val:
        return env_val
    return shutil.which("ffmpeg") or "ffmpeg"


DEFAULT_EDEN_EXE = _resolve_default_eden_exe()
DEFAULT_FFMPEG_EXE = _resolve_default_ffmpeg_exe()
DEFAULT_GAMES_DIR = os.environ.get("EDEN_GAMES_DIR", "").strip()
DEFAULT_DISPLAY = int(os.environ.get("EDEN_DEFAULT_DISPLAY", "0"))
DEFAULT_HIDDEN = os.environ.get("EDEN_DEFAULT_HIDDEN", "false").lower() in ("1", "true", "yes")
DEFAULT_AUDIO = os.environ.get("EDEN_DEFAULT_AUDIO", "false").lower() in ("1", "true", "yes")
DEFAULT_AUTO_PAUSE = os.environ.get("EDEN_DEFAULT_AUTO_PAUSE", "true").lower() in (
    "1",
    "true",
    "yes",
)
DEFAULT_ENCODER = os.environ.get("EDEN_DEFAULT_ENCODER", "auto").strip() or "auto"
DEFAULT_QP = int(os.environ.get("EDEN_DEFAULT_QP", "23"))
DEFAULT_FPS = int(os.environ.get("EDEN_DEFAULT_FPS", "60"))
DEFAULT_VLM_URL = os.environ.get("EDEN_VLM_URL", "http://127.0.0.1:8085/v1").strip()
DEFAULT_VLM_MODEL = os.environ.get("EDEN_VLM_MODEL", "").strip()


def _find_free_port(start: int = 18900, end: int = 18999) -> int:
    for port in range(start, end + 1):
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
            try:
                s.bind(("127.0.0.1", port))
                return port
            except OSError:
                continue
    raise RuntimeError(f"No free localhost port found in {start}..{end}")


@dataclass
class EdenSession:
    session_id: str
    rom_path: str
    title_id: str
    port: int
    process: subprocess.Popen[bytes]
    client: AutotestClient
    temp_dir: Path
    staged_mods: list[str]
    hidden: bool
    audio: bool
    auto_pause: bool = True
    is_paused: bool = False
    recording: bool = False

    def is_alive(self) -> bool:
        return self.process.poll() is None

    def stop(self) -> dict[str, Any]:
        exit_code: int | None = self.process.poll()
        if exit_code is None:
            try:
                self.client.shutdown()
            except Exception:
                pass
            try:
                exit_code = self.process.wait(timeout=8.0)
            except subprocess.TimeoutExpired:
                self.process.kill()
                exit_code = self.process.wait(timeout=3.0)

        self.client.close()
        shutil.rmtree(self.temp_dir, ignore_errors=True)
        return {
            "ok": True,
            "session_id": self.session_id,
            "pid": self.process.pid,
            "exit_code": exit_code,
        }


class SessionManager:
    """Manages one or more live background eden-autotest.exe sessions."""

    def __init__(self) -> None:
        self._sessions: dict[str, EdenSession] = {}
        atexit.register(self.stop_all)

    def get(self, session_id: str = "default") -> EdenSession:
        sess = self._sessions.get(session_id)
        if not sess:
            raise KeyError(
                f"No active Eden session '{session_id}'. Call eden_launch first."
            )
        if not sess.is_alive():
            code = sess.process.poll()
            self._sessions.pop(session_id, None)
            sess.client.close()
            shutil.rmtree(sess.temp_dir, ignore_errors=True)
            raise RuntimeError(
                f"Eden session '{session_id}' already exited (exit_code={code})."
            )
        return sess

    def list_sessions(self) -> list[dict[str, Any]]:
        out: list[dict[str, Any]] = []
        for sid, sess in list(self._sessions.items()):
            out.append(
                {
                    "session_id": sid,
                    "alive": sess.is_alive(),
                    "pid": sess.process.pid,
                    "port": sess.port,
                    "title_id": sess.title_id,
                    "rom_path": sess.rom_path,
                    "staged_mods": sess.staged_mods,
                }
            )
        return out

    def launch(
        self,
        rom_path: str,
        *,
        session_id: str = "default",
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
        port: int = 0,
        wait_frames: int = 1,
        boot_timeout_s: float = 30.0,
    ) -> dict[str, Any]:
        rom = Path(rom_path)
        if not rom.is_file():
            return {"ok": False, "error": f"ROM file not found: {rom}"}

        exe = Path(DEFAULT_EDEN_EXE)
        if not exe.is_file():
            return {"ok": False, "error": f"eden-autotest.exe not found at: {exe}"}

        # Cleanly replace any existing session with the same id
        if session_id in self._sessions:
            self.stop(session_id)

        resolved_tid = (title_id or extract_title_id(rom.name)).upper()

        # Optional save snapshot restore BEFORE boot
        save_result: dict[str, Any] | None = None
        if save_snapshot:
            if not resolved_tid or not snapshot_dir:
                return {
                    "ok": False,
                    "error": "Both title_id and snapshot_dir are required when using save_snapshot",
                }
            save_result = save_snapshot_op(
                "restore", resolved_tid, snapshot_dir, save_snapshot, user_profile
            )
            if not save_result.get("ok"):
                return {"ok": False, "error": f"Save restore failed: {save_result}"}

        temp_dir = Path(tempfile.mkdtemp(prefix=f"eden_autotest_{session_id}_"))
        try:
            load_dir, staged_names = stage_mods(temp_dir, resolved_tid, mods or [])
            ini_path = temp_dir / "autotest-config.ini"
            write_isolated_config(
                ini_path,
                load_dir,
                cpu_boost=cpu_boost,
                speed_limit=speed_limit,
                docked=docked,
            )

            rpc_port = port if port > 0 else _find_free_port()
            cmd = [str(exe), "--autotest-port", str(rpc_port), "--config", str(ini_path)]
            if hidden:
                cmd.append("--hidden")
            elif display >= 0:
                cmd.extend(["--display", str(display)])
            if audio:
                cmd.append("--audio")
            cmd.append(str(rom))

            creation_flags = getattr(subprocess, "CREATE_NO_WINDOW", 0)
            proc = subprocess.Popen(
                cmd,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                creationflags=creation_flags,
            )
            client = AutotestClient(rpc_port)
        except Exception:
            shutil.rmtree(temp_dir, ignore_errors=True)
            raise

        # Wait until RPC server responds and reaches wait_frames
        deadline = time.monotonic() + boot_timeout_s
        last_health: dict[str, Any] | None = None
        while time.monotonic() < deadline:
            if proc.poll() is not None:
                client.close()
                shutil.rmtree(temp_dir, ignore_errors=True)
                return {
                    "ok": False,
                    "error": f"eden-autotest.exe exited prematurely (code={proc.returncode})",
                }
            try:
                h = client.health(timeout=1.5)
                if h.get("ok"):
                    last_health = h
                    if h.get("frame_count", 0) >= wait_frames:
                        break
            except Exception:
                pass
            time.sleep(0.25)

        if not last_health:
            proc.kill()
            proc.wait(timeout=3.0)
            client.close()
            shutil.rmtree(temp_dir, ignore_errors=True)
            return {
                "ok": False,
                "error": f"Timed out after {boot_timeout_s}s waiting for RPC on port {rpc_port}",
            }

        actual_tid = last_health.get("title_id") or resolved_tid
        sess = EdenSession(
            session_id=session_id,
            rom_path=str(rom),
            title_id=actual_tid,
            port=rpc_port,
            process=proc,
            client=client,
            temp_dir=temp_dir,
            staged_mods=staged_names,
            hidden=hidden,
            audio=audio,
            auto_pause=auto_pause,
        )
        self._sessions[session_id] = sess

        resp: dict[str, Any] = {
            "ok": True,
            "session_id": session_id,
            "pid": proc.pid,
            "port": rpc_port,
            "title_id": actual_tid,
            "staged_mods": staged_names,
            "hidden": hidden,
            "audio": audio,
            "auto_pause": auto_pause,
            "health": last_health,
        }
        if save_result is not None:
            resp["save_restore"] = save_result
        return resp

    def stop(self, session_id: str = "default") -> dict[str, Any]:
        sess = self._sessions.pop(session_id, None)
        if not sess:
            return {"ok": False, "error": f"No active session '{session_id}'"}
        return sess.stop()

    def stop_all(self) -> None:
        for sid in list(self._sessions.keys()):
            try:
                self.stop(sid)
            except Exception:
                pass
