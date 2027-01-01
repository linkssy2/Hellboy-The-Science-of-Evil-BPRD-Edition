"""Prepare the native Linux game and shaders from a player's verified disc."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
if HERE.name == "linux":  # Source checkout
    sys.path.insert(1, str(HERE.parent / "launcher"))
import setup_backend as backend
from setup_backend import ASSETS, ROOT, local
from build_guest import ensure_guest, digest
import shader_setup as shader

GAME = ROOT / "game"
MARKER = ASSETS / backend.READY
SPIRV = "shaders_spirv.bin"
LOCK = backend.lock_path()


def read_json(path):
    try:
        data = json.loads(local(path).read_bytes())
        return data if isinstance(data, dict) else {}
    except (OSError, ValueError):
        return {}


def cache_ok(record):
    try:
        n, sha = record["spirv"]
        cache = local(GAME / "cache" / SPIRV)
        with cache.open("rb") as f:
            if f.read(8) != struct.pack("<4sI", b"SPRV", 2) or type(n) != int or n <= 8:
                return False
        return shader._fingerprint(cache, n)[1] == sha
    except (OSError, ValueError, KeyError, TypeError):
        return False


def ready():
    record = read_json(MARKER)
    if (record.get("format") != 1 or record.get("title") != backend.TITLE
            or record.get("image_sha1") != backend.IMAGE_SHA1):
        return False
    try:
        # Full disc hashes are checked by setup. Check all files and the
        # executable again before Play without reading 4.9 GB on every start.
        for name, (size, sha) in backend.manifest().items():
            path = local(ASSETS / name)
            if not path.is_file() or path.stat().st_size != size or (name == "default.xex" and digest(path) != sha):
                return False
        return (record.get("host") == digest(local(GAME / "Hellboy"))
                and record.get("module") == digest(local(GAME / "Hellboy.so")) and cache_ok(record))
    except (OSError, ValueError):
        return False


def warm_shaders(progress):
    progress(98, "Reading shader programs from verified Hellboy materials")
    cache = local(GAME / "cache")
    cache.mkdir(exist_ok=True)
    target = local(cache / SPIRV)
    before = {SPIRV: shader._fingerprint(target) if target.exists() else None}
    with TemporaryDirectory(prefix=".hellboy-shaders-", dir=GAME) as tmp:
        work = Path(tmp)
        staged = work / "cache"
        staged.mkdir()
        shutil.copy(local(GAME / "Hellboy"), work / "Hellboy")
        (work / "lib").symlink_to(local(GAME / "lib"), target_is_directory=True)
        shutil.copyfile(local(ASSETS / "default.xex"), work / "default.xex")
        materials = local(ASSETS / "Packages_X3.rkv").read_bytes()
        if hashlib.sha256(materials).hexdigest() != backend.manifest()["Packages_X3.rkv"][1]:
            raise ValueError("Packages_X3.rkv changed. Repair your disc files.")
        (work / "materials.bin").write_bytes(b"".join(shader._programs(materials)))
        del materials
        progress(99, "Compiling the local Vulkan shader cache")
        result = subprocess.run([work / "Hellboy", "--prepare-shaders"], cwd=work,
                                stdin=subprocess.DEVNULL, env=dict(os.environ, XEX_DIAGNOSTICS="1"))
        log = work / "logs/shader-preparation.log"
        if log.is_file():
            logs = local(GAME / "logs")
            logs.mkdir(exist_ok=True)
            log.replace(local(logs / log.name))
        if result.returncode:
            raise ValueError(f"Shader preparation failed ({result.returncode}). See game/logs/shader-preparation.log.")
        with (staged / SPIRV).open("rb") as f:
            if f.read(8) != struct.pack("<4sI", b"SPRV", 2) or not f.read(1):
                raise ValueError("Incomplete Vulkan shader cache.")
        identity = shader._fingerprint(staged / SPIRV)
        shader._publish(cache, staged, before, [SPIRV])
    return identity


def setup(args, progress):
    with backend.exclusive():
        if args.action in ("install-dlc", "repair-dlc", "verify-dlc"):
            return backend.setup_dlc(args, progress)
        prepare = args.action != "verify"
        previous = read_json(MARKER)
        files = backend.manifest()
        if args.action in ("prepare", "repair"):
            backend.install(args, files, progress)
        else:
            backend.disc(ASSETS, files, progress)
        identity = ensure_guest(local(GAME), ASSETS, previous, prepare, progress)
        if not prepare:
            if not cache_ok(identity):
                raise ValueError("Vulkan shader cache missing or changed. Run Prepare game.")
        else:
            if args.action == "shaders" or not cache_ok(identity):
                identity["spirv"] = warm_shaders(progress)
            else:
                progress(99, "Reusing verified Vulkan shaders")
            settings = local(GAME / "settings.toml")
            with TemporaryDirectory(dir=ASSETS, prefix=".hellboy-ready-") as tmp:
                if not settings.exists():
                    seed = Path(tmp) / "settings.toml"
                    shutil.copyfile(local(backend.HERE / "windows-defaults.txt"), seed)
                    backend.dvd.publish_noreplace(seed, settings)
                staged = Path(tmp) / backend.READY
                staged.write_text(json.dumps(identity, sort_keys=True), encoding="utf-8")
                staged.replace(local(MARKER))
        progress(100, "Hellboy ready")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    actions = parser.add_mutually_exclusive_group(required=True)
    for flag, action in (("prepare","prepare"), ("check","verify"), ("repair","repair"), ("shaders","shaders"),
                         ("install-dlc","install-dlc"), ("verify-dlc","verify-dlc"), ("repair-dlc","repair-dlc")):
        actions.add_argument("--" + flag, dest="action", action="store_const", const=action)
    for arg in ("game", "army", "gas", "cancel-file"):
        parser.add_argument("--" + arg)
    args = parser.parse_args(argv)
    managed = os.environ.get("RECOMPLAUNCHER") == "1"
    last = None

    def progress(percent, text):
        nonlocal last
        if percent < 100 and args.cancel_file and Path(args.cancel_file).exists():
            raise InterruptedError
        if last:
            percent = max(percent, last[0])
        if last != (percent, text):
            prefix = f"progress {percent / 100:g}" if managed else f"PROGRESS {percent}"
            print(f"{prefix} {text}", flush=True)
            last = percent, text

    try:
        progress(0, "Checking installation")
        setup(args, progress)
    except (InterruptedError, KeyboardInterrupt):
        print("Cancelled. Verified files are available for retry.", file=sys.stderr)
        return 2
    except backend.WrongGame as exc:
        if managed:
            print(f"wrong-input game {exc}")
        else:
            print(str(exc), file=sys.stderr)
        return 1
    except backend.ERRORS as exc:
        print(str(exc), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
