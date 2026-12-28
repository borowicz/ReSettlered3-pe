#!/usr/bin/env python3
"""Download and install community Settlers III maps from settlers-united/s3-maps.

Maps are installed into Settlers III's Map/User directory so they appear immediately
under Single Player -> Scenario -> User Maps (and Multiplayer -> User Maps).

Examples:
  python3 tools/install_maps.py                     # Install 12 curated starter maps
  python3 tools/install_maps.py --list              # Browse all 700+ community maps
  python3 tools/install_maps.py --search river      # Install maps matching "river"
  python3 tools/install_maps.py --players 2         # Install 2-player skirmish maps
  python3 tools/install_maps.py --all               # Install the full map library
  python3 tools/install_maps.py --user              # Install into macOS user folder
"""
from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import re
import sys
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

REPO = "settlers-united/s3-maps"
API_REPO = f"https://api.github.com/repos/{REPO}"
API_TREE = f"https://api.github.com/repos/{REPO}/git/trees/HEAD?recursive=1"
USER_AGENT = "ReSettlered3-MapInstaller/1.0"
ALLOWED_HOSTS = {"api.github.com", "raw.githubusercontent.com"}
MAX_BODY = 8 * 1024 * 1024


class GuardRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        parts = urllib.parse.urlsplit(newurl)
        if parts.scheme != "https" or parts.hostname not in ALLOWED_HOSTS:
            raise urllib.error.URLError(f"refusing redirect to {newurl}")
        return super().redirect_request(req, fp, code, msg, headers, newurl)

# Preferred player-count buckets when picking a balanced starter pack
STARTER_BUCKETS = [2, 2, 2, 4, 4, 4, 6, 6, 8, 8, 10, 12]


def branch_name_ok(branch: str) -> bool:
    if not branch or len(branch) > 31 or branch.startswith("/") or branch.endswith("/"):
        return False
    if ".." in branch.split("/"):
        return False
    return all(part and re.fullmatch(r"[A-Za-z0-9._-]+", part) for part in branch.split("/"))


def map_name_ok(name: str) -> bool:
    if not name or name != Path(name).name or name.startswith(".") or len(name) >= 128:
        return False
    if any(c in name for c in "/\\:") or any(ord(c) < 32 for c in name):
        return False
    return name.lower().endswith(".map")


def http_get(url: str, timeout: int = 30) -> bytes:
    parts = urllib.parse.urlsplit(url)
    if parts.scheme != "https" or parts.hostname not in ALLOWED_HOSTS:
        raise urllib.error.URLError(f"refusing {url}")
    req = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
    opener = urllib.request.build_opener(GuardRedirect)
    with opener.open(req, timeout=timeout) as resp:
        data = resp.read(MAX_BODY + 1)
    if len(data) > MAX_BODY:
        raise urllib.error.URLError("response exceeds 8 MiB")
    return data


def detect_default_branch() -> str:
    try:
        info = json.loads(http_get(API_REPO, timeout=15).decode("utf-8"))
        branch = info.get("default_branch")
        if isinstance(branch, str) and branch_name_ok(branch):
            return branch
    except Exception:
        pass
    return "master"


def fetch_catalog() -> list[dict]:
    data = json.loads(http_get(API_TREE, timeout=30).decode("utf-8"))
    maps = []
    for entry in data.get("tree", []):
        if entry.get("type") != "blob":
            continue
        path = entry.get("path", "")
        if not path.lower().endswith(".map"):
            continue
        name = Path(path).name
        if not map_name_ok(name) or ".." in Path(path).parts:
            continue
        stem = Path(path).stem
        players = infer_players(stem)
        maps.append({
            "path": path,
            "name": name,
            "stem": stem,
            "size": int(entry.get("size") or 0),
            "players": players,
        })
    maps.sort(key=lambda m: m["name"].lower())
    return maps


def infer_players(stem: str) -> int | None:
    """Extract leading player count from common S3 naming conventions (e.g. 2er_, 4-, 8er-)."""
    m = re.match(r"^(\d{1,2})(?:er)?(?:[-_. ]|$)", stem, re.IGNORECASE)
    if m:
        n = int(m.group(1))
        if 1 <= n <= 20:
            return n
    m = re.search(r"(\d)v(\d)", stem, re.IGNORECASE)
    if m:
        n = int(m.group(1)) + int(m.group(2))
        if 2 <= n <= 20:
            return n
    return None


def pick_starter_pack(catalog: list[dict], limit: int) -> list[dict]:
    """Pick a well-rounded mix of 2p/4p/6p/8p/10p+ community maps with clean names."""
    # Prefer maps with reasonably sized files (<= 5 MB) and clean ASCII names (S3 Win-1252 UI)
    ascii_maps = [m for m in catalog if m["name"].isascii() and 4096 <= m["size"] <= 5_500_000]
    pool = ascii_maps if len(ascii_maps) >= limit else catalog

    by_players: dict[int, list[dict]] = {}
    for m in pool:
        if m["players"] is not None:
            by_players.setdefault(m["players"], []).append(m)

    picked: list[dict] = []
    seen: set[str] = set()
    used_idx: dict[int, int] = {}

    for want_p in STARTER_BUCKETS:
        if len(picked) >= limit:
            break
        bucket = by_players.get(want_p, [])
        idx = used_idx.get(want_p, 0)
        while idx < len(bucket) and bucket[idx]["path"] in seen:
            idx += 1
        if idx < len(bucket):
            picked.append(bucket[idx])
            seen.add(bucket[idx]["path"])
            used_idx[want_p] = idx + 1

    # Fill any remaining slots evenly across catalog
    if len(picked) < limit:
        step = max(1, len(pool) // max(1, limit - len(picked)))
        for m in pool[::step]:
            if len(picked) >= limit:
                break
            if m["path"] not in seen:
                picked.append(m)
                seen.add(m["path"])
    return picked[:limit]


def default_dest(use_user_dir: bool) -> Path:
    if use_user_dir:
        if sys.platform == "darwin":
            return Path.home() / "Library" / "Application Support" / "ReSettlered3" / "Map" / "User"
        return Path.home() / ".local" / "share" / "ReSettlered3" / "Map" / "User"
    repo_root = Path(__file__).resolve().parent.parent
    local_game = repo_root / "game_data"
    if local_game.is_dir():
        return local_game / "Map" / "User"
    return default_dest(True)


def raw_url(branch: str, rel_path: str) -> str:
    if not branch_name_ok(branch):
        raise ValueError(f"refusing branch {branch!r}")
    parts = rel_path.split("/")
    if any(part in ("", ".", "..") for part in parts):
        raise ValueError(f"refusing path {rel_path!r}")
    quoted = "/".join(urllib.parse.quote(part) for part in parts)
    return f"https://raw.githubusercontent.com/{REPO}/{branch}/{quoted}"


def download_one(branch: str, item: dict, dest_dir: Path, force: bool) -> tuple[str, str]:
    if not map_name_ok(item["name"]):
        raise ValueError(f"refusing map name {item['name']!r}")
    target = dest_dir / item["name"]
    if target.exists() and not force and target.stat().st_size >= 4096:
        return ("skipped", item["name"])
    url = raw_url(branch, item["path"])
    data = http_get(url, timeout=45)
    if len(data) < 4096 or len(data) > MAX_BODY:
        raise ValueError(f"unexpected file size ({len(data)} bytes)")
    tmp = target.with_suffix(target.suffix + ".tmp")
    tmp.write_bytes(data)
    os.replace(tmp, target)
    return ("installed", item["name"])


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Install Settlers III community maps from settlers-united/s3-maps."
    )
    ap.add_argument("--dest", type=Path, help="Destination Map/User directory")
    ap.add_argument("--user", action="store_true",
                    help="Install into the per-user ReSettlered3 folder (works with ReSettlered III.app)")
    ap.add_argument("--list", action="store_true", help="List available community maps and exit")
    ap.add_argument("--search", type=str, default="", help="Filter maps by name substring (case-insensitive)")
    ap.add_argument("--players", type=int, default=0, help="Filter maps by inferred player count (e.g. 2, 4, 6, 8)")
    ap.add_argument("--limit", type=int, default=12, help="Number of maps to install (default: 12)")
    ap.add_argument("--all", action="store_true", help="Install all available community maps (700+ files)")
    ap.add_argument("--force", action="store_true", help="Re-download maps that already exist")
    ap.add_argument("--jobs", type=int, default=6, help="Parallel downloads (default: 6)")
    args = ap.parse_args()

    print(f"Fetching map catalog from https://github.com/{REPO} ...")
    try:
        branch = detect_default_branch()
        catalog = fetch_catalog()
    except urllib.error.URLError as exc:
        print(f"Error: could not reach GitHub ({exc})", file=sys.stderr)
        return 1

    print(f"Found {len(catalog)} community maps (branch: {branch}).")

    filtered = catalog
    if args.search:
        q = args.search.lower()
        filtered = [m for m in filtered if q in m["stem"].lower() or q in m["path"].lower()]
    if args.players > 0:
        filtered = [m for m in filtered if m["players"] == args.players]

    if args.list:
        for m in filtered:
            p_str = f"{m['players']:2d}p" if m["players"] else "  ?"
            kb = m["size"] // 1024
            print(f"  [{p_str}] {m['name']:<48} ({kb:4d} KB)")
        print(f"\nShowing {len(filtered)} of {len(catalog)} maps.")
        return 0

    if not filtered:
        print("No maps matched your filter.", file=sys.stderr)
        return 1

    if args.all:
        selected = filtered
    elif args.search or args.players > 0:
        selected = filtered[: max(1, args.limit)]
    else:
        selected = pick_starter_pack(filtered, max(1, args.limit))

    dest_dir = args.dest if args.dest else default_dest(args.user)
    dest_dir.mkdir(parents=True, exist_ok=True)
    print(f"Installing {len(selected)} map(s) into {dest_dir} ...")

    installed = 0
    skipped = 0
    failed = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, min(args.jobs, 12))) as ex:
        futs = {ex.submit(download_one, branch, m, dest_dir, args.force): m for m in selected}
        for i, fut in enumerate(concurrent.futures.as_completed(futs), 1):
            item = futs[fut]
            try:
                status, name = fut.result()
                if status == "installed":
                    installed += 1
                    print(f"  [{i:3d}/{len(selected)}] Installed: {name}")
                else:
                    skipped += 1
                    print(f"  [{i:3d}/{len(selected)}] Exists:    {name}")
            except Exception as exc:
                failed += 1
                print(f"  [{i:3d}/{len(selected)}] FAILED:    {item['name']} ({exc})", file=sys.stderr)

    print(f"\nDone: {installed} installed, {skipped} already present, {failed} failed.")
    print("Open Single Player -> Scenario -> User Maps in Settlers III to play them!")
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
