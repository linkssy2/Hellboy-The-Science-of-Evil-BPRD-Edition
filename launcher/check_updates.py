"""Read the published GitHub releases for a configured standalone build."""
from http.client import HTTPSConnection, HTTPException
import json
import os
from pathlib import Path
import re
import sys

RELEASE = Path(__file__).with_name("release.json")
LIMIT = 1024 * 1024
WINDOWS = os.name == "nt"
# v0.1 rejects the external Windows artwork and the new Linux layout.
# Distinct asset names make those clients offer the release page once.
PACKAGE = "Hellboy-BPRD-Windows-x86_64.zip" if WINDOWS else "Hellboy-BPRD-Linux-x64.tar.gz"
OFFLINE = "Update checks will be available after the first GitHub release."


def version(tag):
    if isinstance(tag, str) and re.fullmatch(r"v?(?:0|[1-9][0-9]{0,5})(?:\.(?:0|[1-9][0-9]{0,5})){1,2}", tag):
        parts = tuple(map(int, tag.removeprefix("v").split(".")))
        return parts + (0,) * (3 - len(parts))


def release_info(path):
    return parse_release(path.read_text(encoding="utf-8"))


def parse_release(text):
    info = json.loads(text)
    if info == {"repo": None, "version": None}:
        return None
    if not isinstance(info, dict) or set(info) != {"repo", "version"}:
        raise ValueError
    repo, current = info.get("repo"), info.get("version")
    installed = version(current)
    if not installed or not isinstance(repo, str) or not re.fullmatch(
            r"[a-zA-Z0-9][a-zA-Z0-9-]{0,38}/(?!\.{1,2}$)[a-zA-Z0-9_.-]{1,100}", repo):
        raise ValueError

    return repo, current, installed


def latest_release(repo):
    # A direct connection keeps this anonymous and never follows redirects.
    client = HTTPSConnection("api.github.com", timeout=8)
    try:
        client.request("GET", f"/repos/{repo}/releases?per_page=100",
                       headers={"Accept": "application/vnd.github+json", "User-Agent": "HellboyBPRD"})
        response = client.getresponse()
        if response.status != 200:
            raise HTTPException
        data = response.read(LIMIT + 1)
    finally:
        client.close()
    if len(data) > LIMIT:
        raise ValueError
    rows = json.loads(data)
    if not isinstance(rows, list):
        raise ValueError
    latest, release = None, None
    for row in rows:
        if not isinstance(row, dict) or type(row.get("draft")) is not bool:
            raise ValueError
        if row["draft"] or row.get("prerelease") or not row.get("published_at"):
            continue
        if not isinstance(row["published_at"], str) or not isinstance(row.get("tag_name"), str):
            raise ValueError
        candidate = version(row.get("tag_name"))
        if candidate and (latest is None or candidate > latest):
            latest, release = candidate, row
    return release


def install_asset(release):
    assets = release.get("assets")
    if not isinstance(assets, list):
        return None
    matches = [a for a in assets if isinstance(a, dict) and a.get("name") == PACKAGE]
    if len(matches) == 1:
        item = matches[0]
        if (item.get("state") == "uploaded" and type(item.get("size")) is int
                and 0 < item["size"] <= 2 << 30
                and re.fullmatch("sha256:[0-9a-f]{64}", str(item.get("digest")))):
            return item


def check():
    if os.environ.get("RECOMPLAUNCHER") == "1":
        return "RecompLauncher manages updates for this installation."
    try:
        info = release_info(RELEASE)
    except FileNotFoundError:
        return OFFLINE
    if not info:
        return OFFLINE
    repo, current, installed = info
    release = latest_release(repo)
    if release is None:
        return "No numbered GitHub release has been published yet."
    tag = release["tag_name"]
    if version(tag) > installed:
        payload = RELEASE.parent
        portable = payload.name == "payload" and payload.parent.name == "support"
        if portable and (payload.parent / "SHA256SUMS").is_file() and install_asset(release):
            return "update|" + tag
        return f"Version {tag.removeprefix('v')} is available. https://github.com/{repo}/releases/tag/{tag}"
    return f"Version {current.removeprefix('v')} is up to date."


def main():
    try:
        print(check())
    except (ValueError, OSError, HTTPException, RecursionError):
        print("Could not check GitHub releases. Check your connection and release settings, then try again.")
        return 1
    return 0


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    sys.exit(main())
