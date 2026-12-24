"""Isolated mod/config staging, ROM discovery, and MD5-verified save snapshots for any Switch game."""

from __future__ import annotations

import hashlib
import os
import re
import shutil
from pathlib import Path
from typing import Any

TITLE_ID_RE = re.compile(r"(0100[0-9A-Fa-f]{12})")
ROM_EXTENSIONS = {".nsp", ".xci", ".nsz", ".xcz"}


def get_eden_appdata() -> Path:
    appdata = os.environ.get("APPDATA")
    if appdata:
        return Path(appdata) / "eden"
    return Path.home() / "AppData" / "Roaming" / "eden"


def extract_title_id(path_or_name: str) -> str:
    m = TITLE_ID_RE.search(path_or_name)
    return m.group(1).upper() if m else ""


def discover_games(games_dir: str) -> list[dict[str, Any]]:
    root = Path(games_dir)
    if not root.exists():
        return []
    results: list[dict[str, Any]] = []
    for p in sorted(root.rglob("*")):
        if not p.is_file() or p.suffix.lower() not in ROM_EXTENSIONS:
            continue
        results.append(
            {
                "name": p.stem,
                "title_id": extract_title_id(p.name),
                "path": str(p),
                "ext": p.suffix.lower(),
                "size_mb": round(p.stat().st_size / (1024 * 1024), 1),
            }
        )
    return results


def stage_mods(temp_root: Path, title_id: str, mods: list[str]) -> tuple[Path, list[str]]:
    """Copy requested mod folders or .ips/.pchtxt files into an isolated load_directory."""
    load_dir = temp_root / "load"
    load_dir.mkdir(parents=True, exist_ok=True)
    staged_names: list[str] = []

    if not mods:
        return load_dir, staged_names

    if not title_id:
        raise ValueError("title_id is required when staging mods (not found in ROM filename)")

    tid_dir = load_dir / title_id.upper()
    tid_dir.mkdir(parents=True, exist_ok=True)

    for idx, mod_entry in enumerate(mods):
        src = Path(mod_entry)
        if not src.exists():
            raise FileNotFoundError(f"Mod path does not exist: {src}")

        if src.is_dir():
            dest_name = src.name
            if (tid_dir / dest_name).exists():
                dest_name = f"{idx:02d}_{src.name}"
            dest = tid_dir / dest_name
            # Support both full mod folder (containing exefs/ or romfs/) and direct exefs folder
            if (src / "exefs").is_dir() or (src / "romfs").is_dir() or (src / "cheats").is_dir():
                shutil.copytree(src, dest)
            else:
                shutil.copytree(src, dest / "exefs")
            staged_names.append(dest_name)
        elif src.is_file() and src.suffix.lower() in {".ips", ".pchtxt"}:
            dest_name = f"{idx:02d}_{src.stem}"
            exefs_dir = tid_dir / dest_name / "exefs"
            exefs_dir.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src, exefs_dir / src.name)
            staged_names.append(dest_name)
        else:
            raise ValueError(f"Unsupported mod path (expected folder or .ips/.pchtxt): {src}")

    return load_dir, staged_names


def write_isolated_config(
    ini_path: Path,
    load_dir: Path,
    *,
    cpu_boost: bool = False,
    speed_limit: int = 100,
    docked: bool = True,
) -> None:
    """Write a clean isolated INI for eden-autotest.exe (never touches user's qt-config.ini)."""
    use_limit = "true" if speed_limit > 0 else "false"
    limit_val = max(1, int(speed_limit)) if speed_limit > 0 else 100
    fast_cpu = 1 if cpu_boost else 0
    docked_str = "true" if docked else "false"

    content = f"""[Data%20Storage]
load_directory={load_dir}
load_directory\\default=false

[Core]
use_speed_limit={use_limit}
use_speed_limit\\default=false
speed_limit={limit_val}
speed_limit\\default=false

[Cpu]
fast_cpu_time={fast_cpu}
fast_cpu_time\\default=false

[Renderer]
backend=1
backend\\default=false
use_disk_shader_cache=true
use_disk_shader_cache\\default=false

[System]
use_docked_mode={docked_str}
use_docked_mode\\default=false
"""
    ini_path.parent.mkdir(parents=True, exist_ok=True)
    ini_path.write_text(content, encoding="utf-8")


def _tree_md5(root: Path) -> dict[str, str]:
    hashes: dict[str, str] = {}
    if not root.exists():
        return hashes
    for p in sorted(root.rglob("*")):
        if p.is_file():
            rel = str(p.relative_to(root)).replace("\\", "/")
            hashes[rel] = hashlib.md5(p.read_bytes()).hexdigest()
    return hashes


def find_nand_save_dir(title_id: str, user_profile: str = "") -> Path:
    tid = title_id.upper()
    save_root = get_eden_appdata() / "nand" / "user" / "save" / "0000000000000000"
    if not save_root.exists():
        raise FileNotFoundError(f"Eden NAND save root not found: {save_root}")

    if user_profile:
        candidate = save_root / user_profile / tid
        if not candidate.exists():
            raise FileNotFoundError(f"Save dir not found: {candidate}")
        return candidate

    matches = [p / tid for p in sorted(save_root.iterdir()) if p.is_dir() and (p / tid).is_dir()]
    if not matches:
        raise FileNotFoundError(f"No NAND save directory found for title_id={tid} under {save_root}")
    if len(matches) > 1:
        profiles = [m.parent.name for m in matches]
        raise ValueError(
            f"Multiple user profiles have saves for {tid}: {profiles}. Pass user_profile explicitly."
        )
    return matches[0]


def save_snapshot_op(
    action: str,
    title_id: str,
    snapshot_dir: str,
    snapshot_name: str = "",
    user_profile: str = "",
) -> dict[str, Any]:
    snap_root = Path(snapshot_dir)
    snap_root.mkdir(parents=True, exist_ok=True)

    if action == "list":
        snaps = [
            {"name": p.name, "files": len(_tree_md5(p))}
            for p in sorted(snap_root.iterdir())
            if p.is_dir()
        ]
        return {"ok": True, "snapshot_dir": str(snap_root), "snapshots": snaps}

    if not snapshot_name:
        return {"ok": False, "error": "snapshot_name is required for backup/restore"}

    nand_dir = find_nand_save_dir(title_id, user_profile)
    target_snap = snap_root / snapshot_name

    if action == "backup":
        if target_snap.exists():
            shutil.rmtree(target_snap)
        shutil.copytree(nand_dir, target_snap)
        src_h = _tree_md5(nand_dir)
        dst_h = _tree_md5(target_snap)
        return {
            "ok": src_h == dst_h,
            "action": "backup",
            "title_id": title_id.upper(),
            "nand_dir": str(nand_dir),
            "snapshot": str(target_snap),
            "files": len(dst_h),
            "verified": src_h == dst_h,
        }

    if action == "restore":
        if not target_snap.exists():
            return {"ok": False, "error": f"Snapshot not found: {target_snap}"}
        # Safety net: always keep an untouched original_backup before the first restore
        orig_backup = snap_root / "original_backup"
        auto_backed_up = False
        if not orig_backup.exists():
            shutil.copytree(nand_dir, orig_backup)
            auto_backed_up = True

        for item in list(nand_dir.iterdir()):
            if item.is_dir():
                shutil.rmtree(item)
            else:
                item.unlink()
        for item in target_snap.iterdir():
            dest = nand_dir / item.name
            if item.is_dir():
                shutil.copytree(item, dest)
            else:
                shutil.copy2(item, dest)

        src_h = _tree_md5(target_snap)
        dst_h = _tree_md5(nand_dir)
        return {
            "ok": src_h == dst_h,
            "action": "restore",
            "title_id": title_id.upper(),
            "nand_dir": str(nand_dir),
            "snapshot": str(target_snap),
            "files": len(dst_h),
            "verified": src_h == dst_h,
            "auto_created_original_backup": auto_backed_up,
        }

    return {"ok": False, "error": f"Unknown action '{action}' (expected list, backup, restore)"}
