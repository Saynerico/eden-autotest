"""Real-time local VLM player loop for eden-autotest.exe.

Connects to any OpenAI-compatible Vision-Language Model endpoint (llama-server,
LM Studio, Ollama, vLLM) and drives Eden's localhost HTTP bridge continuously
without pausing (auto_pause=False).
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import json
import os
import re
import time
from typing import Any

import httpx

FAST_SYSTEM_PROMPT = """Nintendo Switch Pro Controller autopilot.
Look at the game screenshot and output ONE tiny JSON object for the next action.
Allowed fields:
- "tap": button list (valid: A, B, X, Y, L, R, ZL, ZR, PLUS, MINUS, DUP, DDOWN, DLEFT, DRIGHT, LSTICK, RSTICK)
- "left_stick": [x, y] in -1.0..1.0 (x: -1 left, +1 right; y: -1 down, +1 up)
- "right_stick": [x, y] in -1.0..1.0
- "hold_ms": int 50..600 (default 150)
Output ONLY valid JSON. Do NOT include any explanation or reason field.
Example: {"tap":["A"]}"""

SYSTEM_PROMPT = """You are a fast Nintendo Switch Pro Controller autopilot.
Look at the game screenshot and output ONE compact JSON object for the next immediate action.
Allowed fields (include only what you need):
- "tap": list of buttons to tap, e.g. ["A"] (valid: A, B, X, Y, L, R, ZL, ZR, PLUS, MINUS, DUP, DDOWN, DLEFT, DRIGHT, LSTICK, RSTICK)
- "left_stick": [x, y] floats in -1.0..1.0 (x: -1 left, +1 right; y: -1 down, +1 up)
- "right_stick": [x, y] floats in -1.0..1.0 (camera)
- "hold_ms": integer milliseconds to hold buttons/sticks (default 150, range 50..600)
- "wait_ms": integer milliseconds to wait after (optional, 0..500)
- "reason": 3-6 word summary of what you saw

Output ONLY valid JSON. No markdown, no extra text.
Example: {"tap": ["A"], "hold_ms": 120, "reason": "press A prompt"}"""

JSON_OBJ_RE = re.compile(r"\{.*\}", re.DOTALL)


def _extract_json_action(text: str) -> dict[str, Any] | None:
    cleaned = text.strip()
    # Strip <think>...</think> if a thinking-capable model emits one
    cleaned = re.sub(r"<think>.*?</think>", "", cleaned, flags=re.DOTALL).strip()
    if cleaned.startswith("```"):
        cleaned = re.sub(r"^```(?:json)?\s*|\s*```$", "", cleaned, flags=re.DOTALL).strip()

    for candidate in (cleaned,):
        try:
            obj = json.loads(candidate)
            if isinstance(obj, dict):
                return obj
        except Exception:
            pass

    m = JSON_OBJ_RE.search(cleaned)
    if m:
        try:
            obj = json.loads(m.group(0))
            if isinstance(obj, dict):
                return obj
        except Exception:
            pass
    return None


def _sanitize_input_payload(action: dict[str, Any]) -> dict[str, Any]:
    payload: dict[str, Any] = {}
    if isinstance(action.get("tap"), list):
        payload["tap"] = [str(b).upper() for b in action["tap"][:4]]
    if isinstance(action.get("buttons"), dict):
        payload["buttons"] = {str(k).upper(): bool(v) for k, v in action["buttons"].items()}
    for stick_key in ("left_stick", "right_stick"):
        val = action.get(stick_key)
        if isinstance(val, list) and len(val) == 2:
            try:
                x = max(-1.0, min(1.0, float(val[0])))
                y = max(-1.0, min(1.0, float(val[1])))
                payload[stick_key] = [x, y]
            except (TypeError, ValueError):
                pass
    hold_ms = action.get("hold_ms", 150)
    try:
        hold_ms = max(50, min(800, int(hold_ms)))
    except (TypeError, ValueError):
        hold_ms = 150
    if payload:
        payload["hold_ms"] = hold_ms
    if "wait_ms" in action:
        try:
            payload["wait_ms"] = max(0, min(500, int(action["wait_ms"])))
        except (TypeError, ValueError):
            pass
    return payload


def run_vlm_autopilot(
    eden_base_url: str,
    goal: str,
    *,
    duration_s: float = 15.0,
    vlm_url: str = "http://127.0.0.1:8085/v1",
    model: str = "",
    width: int = 640,
    height: int = 360,
    fast: bool = True,
    max_tokens: int = 0,
    temperature: float = 0.35,
    step_interval_ms: int = 0,
    record_path: str = "",
    record_fps: int = 60,
    record_qp: int = 23,
    record_encoder: str = "auto",
    ffmpeg_path: str = "",
    api_key: str = "not-needed",
) -> dict[str, Any]:
    """Run a live continuous local-VLM gameplay loop against eden-autotest.exe."""
    vlm_endpoint = vlm_url.rstrip("/")
    if not vlm_endpoint.endswith("/chat/completions"):
        vlm_endpoint = f"{vlm_endpoint}/chat/completions"

    eden = httpx.Client(base_url=eden_base_url.rstrip("/"), timeout=15.0)
    vlm = httpx.Client(
        timeout=30.0,
        headers={"Authorization": f"Bearer {api_key}"},
    )

    recording_result: dict[str, Any] | None = None
    started_recording = False
    actions_log: list[dict[str, Any]] = []
    vlm_latencies_ms: list[float] = []
    loop_latencies_ms: list[float] = []
    parse_errors = 0
    last_frame_hash = ""
    unchanged_streak = 0
    last_action_sig = ""
    repeat_streak = 0
    sys_prompt = FAST_SYSTEM_PROMPT if fast else SYSTEM_PROMPT
    resolved_max_tokens = max_tokens if max_tokens > 0 else (28 if fast else 64)

    try:
        # Ensure emulation is running live
        eden.post("/resume")

        if record_path:
            rec_payload: dict[str, Any] = {
                "output": record_path,
                "fps": record_fps,
                "qp": record_qp,
                "encoder": record_encoder,
                "mode": "realtime",
            }
            if ffmpeg_path:
                rec_payload["ffmpeg"] = ffmpeg_path
            rec_resp = eden.post("/record/start", json=rec_payload).json()
            if not rec_resp.get("recording"):
                return {"ok": False, "error": f"Failed to start recording: {rec_resp}"}
            started_recording = True

        t_start = time.monotonic()
        t_end = t_start + max(1.0, float(duration_s))

        while time.monotonic() < t_end:
            loop_t0 = time.monotonic()

            # 1. Grab compact GPU-scaled PNG frame
            shot_resp = eden.get(
                "/screenshot",
                params={"width": width, "height": height, "format": "png"},
                timeout=5.0,
            )
            shot_resp.raise_for_status()
            png_bytes = shot_resp.content
            frame_idx = int(shot_resp.headers.get("X-Frame-Index", "0"))

            frame_hash = hashlib.md5(png_bytes).hexdigest()
            if frame_hash == last_frame_hash:
                unchanged_streak += 1
            else:
                unchanged_streak = 0
                last_frame_hash = frame_hash

            b64_img = base64.b64encode(png_bytes).decode("ascii")

            # 2. Build compact non-echoing prompt (avoids repeating one action forever)
            user_lines = [f"Goal: {goal}"]
            if last_action_sig:
                if repeat_streak >= 3:
                    user_lines.append(
                        f"Last input: {last_action_sig} (repeated {repeat_streak}x — vary your move if not making progress)."
                    )
                else:
                    user_lines.append(f"Last input: {last_action_sig}")
            if unchanged_streak >= 3:
                user_lines.append(
                    f"Screen unchanged for {unchanged_streak} steps; try a different button or direction."
                )
            user_text = "\n".join(user_lines)

            req_body: dict[str, Any] = {
                "messages": [
                    {"role": "system", "content": sys_prompt},
                    {
                        "role": "user",
                        "content": [
                            {"type": "text", "text": user_text},
                            {
                                "type": "image_url",
                                "image_url": {"url": f"data:image/png;base64,{b64_img}"},
                            },
                        ],
                    },
                ],
                "max_tokens": resolved_max_tokens,
                "temperature": temperature,
                "response_format": {"type": "json_object"},
                "chat_template_kwargs": {"enable_thinking": False},
            }
            if model:
                req_body["model"] = model

            vlm_t0 = time.monotonic()
            vlm_resp = vlm.post(vlm_endpoint, json=req_body)
            vlm_resp.raise_for_status()
            vlm_ms = (time.monotonic() - vlm_t0) * 1000.0
            vlm_latencies_ms.append(vlm_ms)

            data = vlm_resp.json()
            raw_text = (
                data.get("choices", [{}])[0].get("message", {}).get("content", "") or ""
            )

            action = _extract_json_action(raw_text)
            if action is None:
                parse_errors += 1
                actions_log.append(
                    {
                        "t_s": round(time.monotonic() - t_start, 3),
                        "frame": frame_idx,
                        "vlm_ms": round(vlm_ms, 1),
                        "parse_error": raw_text[:120],
                    }
                )
            else:
                payload = _sanitize_input_payload(action)
                reason = "" if fast else str(action.get("reason", ""))[:80]
                if payload:
                    eden.post("/input", json=payload)
                sig_parts = []
                if "tap" in payload:
                    sig_parts.append("+".join(payload["tap"]))
                if "left_stick" in payload:
                    sig_parts.append(f"LS={payload['left_stick']}")
                if "right_stick" in payload:
                    sig_parts.append(f"RS={payload['right_stick']}")
                sig = " ".join(sig_parts) or "none"
                if sig == last_action_sig:
                    repeat_streak += 1
                else:
                    last_action_sig = sig
                    repeat_streak = 1
                entry: dict[str, Any] = {
                    "t_s": round(time.monotonic() - t_start, 3),
                    "frame": frame_idx,
                    "vlm_ms": round(vlm_ms, 1),
                    "input": payload,
                }
                if reason:
                    entry["reason"] = reason
                actions_log.append(entry)

            loop_ms = (time.monotonic() - loop_t0) * 1000.0
            loop_latencies_ms.append(loop_ms)

            if step_interval_ms > 0:
                rem = (step_interval_ms / 1000.0) - (time.monotonic() - loop_t0)
                if rem > 0:
                    time.sleep(rem)

        elapsed_s = time.monotonic() - t_start
    finally:
        try:
            eden.post("/input", json={"reset": True})
        except Exception:
            pass
        if started_recording:
            try:
                recording_result = eden.post("/record/stop", timeout=30.0).json()
            except Exception as e:
                recording_result = {"ok": False, "error": str(e)}
        eden.close()
        vlm.close()

    steps = len(loop_latencies_ms)
    avg_vlm = sum(vlm_latencies_ms) / len(vlm_latencies_ms) if vlm_latencies_ms else 0.0
    avg_loop = sum(loop_latencies_ms) / len(loop_latencies_ms) if loop_latencies_ms else 0.0
    result: dict[str, Any] = {
        "ok": True,
        "goal": goal,
        "elapsed_s": round(elapsed_s, 3),
        "steps": steps,
        "decisions_per_sec": round(steps / elapsed_s, 2) if elapsed_s > 0 else 0.0,
        "avg_vlm_ms": round(avg_vlm, 1),
        "min_vlm_ms": round(min(vlm_latencies_ms), 1) if vlm_latencies_ms else 0.0,
        "max_vlm_ms": round(max(vlm_latencies_ms), 1) if vlm_latencies_ms else 0.0,
        "avg_loop_ms": round(avg_loop, 1),
        "parse_errors": parse_errors,
        "actions": actions_log[-40:],
    }
    if recording_result is not None:
        result["recording"] = recording_result
    return result


def main() -> None:
    ap = argparse.ArgumentParser(description="Live local VLM autopilot for eden-autotest")
    ap.add_argument("--eden-port", type=int, default=18900)
    ap.add_argument("--eden-host", default="127.0.0.1")
    ap.add_argument(
        "--vlm-url", default=os.environ.get("EDEN_VLM_URL", "http://127.0.0.1:8085/v1")
    )
    ap.add_argument("--model", default=os.environ.get("EDEN_VLM_MODEL", ""))
    ap.add_argument("--goal", required=True)
    ap.add_argument("--duration", type=float, default=15.0)
    ap.add_argument("--width", type=int, default=640)
    ap.add_argument("--height", type=int, default=360)
    ap.add_argument("--with-reason", action="store_true", help="Include short reason field (slower)")
    ap.add_argument("--temperature", type=float, default=0.35)
    ap.add_argument("--record", default="")
    args = ap.parse_args()

    res = run_vlm_autopilot(
        f"http://{args.eden_host}:{args.eden_port}",
        args.goal,
        duration_s=args.duration,
        vlm_url=args.vlm_url,
        model=args.model,
        width=args.width,
        height=args.height,
        fast=not args.with_reason,
        temperature=args.temperature,
        record_path=args.record,
    )
    print(json.dumps(res, indent=2))


if __name__ == "__main__":
    main()
