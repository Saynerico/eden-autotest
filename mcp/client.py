"""HTTP RPC client for eden-autotest.exe (127.0.0.1:<port>)."""

from __future__ import annotations

from typing import Any

import httpx


class AutotestClient:
    """Thin synchronous client over eden-autotest.exe's localhost HTTP bridge."""

    def __init__(self, port: int, host: str = "127.0.0.1") -> None:
        self.host = host
        self.port = port
        self.base_url = f"http://{host}:{port}"
        self._http = httpx.Client(base_url=self.base_url, timeout=15.0)

    def close(self) -> None:
        self._http.close()

    def _json(self, resp: httpx.Response) -> dict[str, Any]:
        try:
            data = resp.json()
        except Exception:
            data = {"ok": False, "error": resp.text, "status_code": resp.status_code}
        if resp.status_code >= 400 and "ok" not in data:
            data["ok"] = False
        return data

    def health(self, timeout: float = 2.0) -> dict[str, Any]:
        return self._json(self._http.get("/health", timeout=timeout))

    def status(self, frames: int = 60) -> dict[str, Any]:
        return self._json(self._http.get("/status", params={"frames": frames}))

    def screenshot(
        self, width: int = 1280, height: int = 720, fmt: str = "png"
    ) -> tuple[bytes, dict[str, str]]:
        resp = self._http.get(
            "/screenshot",
            params={"width": width, "height": height, "format": fmt},
            timeout=10.0,
        )
        resp.raise_for_status()
        meta = {
            "width": resp.headers.get("X-Width", str(width)),
            "height": resp.headers.get("X-Height", str(height)),
            "frame_index": resp.headers.get("X-Frame-Index", "0"),
            "timestamp_us": resp.headers.get("X-Timestamp-Us", "0"),
        }
        return resp.content, meta

    def send_input(self, payload: dict[str, Any], timeout: float = 60.0) -> dict[str, Any]:
        return self._json(self._http.post("/input", json=payload, timeout=timeout))

    def send_input_chunk(self, payload: dict[str, Any], timeout: float = 5.0) -> dict[str, Any]:
        return self._json(self._http.post("/input/chunk", json=payload, timeout=timeout))

    def release_input(self, player: int = 0) -> dict[str, Any]:
        return self._json(self._http.post("/input/release", json={"player": player}))

    def pause(self) -> dict[str, Any]:
        return self._json(self._http.post("/pause"))

    def resume(self) -> dict[str, Any]:
        return self._json(self._http.post("/resume"))

    def step_frames(self, frames: int = 1, timeout_ms: int = 5000) -> dict[str, Any]:
        return self._json(
            self._http.post(
                "/step",
                json={"frames": frames, "timeout_ms": timeout_ms},
                timeout=max(10.0, timeout_ms / 1000.0 + 5.0),
            )
        )

    def set_window(self, visible: bool) -> dict[str, Any]:
        return self._json(self._http.post("/window", json={"visible": visible}))

    def record_start(self, payload: dict[str, Any]) -> dict[str, Any]:
        return self._json(self._http.post("/record/start", json=payload))

    def record_stop(self) -> dict[str, Any]:
        return self._json(self._http.post("/record/stop", timeout=30.0))

    def record_status(self) -> dict[str, Any]:
        return self._json(self._http.get("/record/status"))

    def shm_start(
        self, width: int = 640, height: int = 360, name: str = ""
    ) -> dict[str, Any]:
        payload: dict[str, Any] = {"width": width, "height": height}
        if name:
            payload["name"] = name
        return self._json(self._http.post("/shm/start", json=payload))

    def shm_stop(self) -> dict[str, Any]:
        return self._json(self._http.post("/shm/stop"))

    def shm_status(self) -> dict[str, Any]:
        return self._json(self._http.get("/shm/status"))

    def shutdown(self) -> dict[str, Any]:
        return self._json(self._http.post("/shutdown", timeout=5.0))
