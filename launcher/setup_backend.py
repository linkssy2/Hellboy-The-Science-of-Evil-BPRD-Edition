"""Offline Hellboy disc, optional LIVE package and shader setup for the launcher."""
import argparse
from contextlib import contextmanager, nullcontext
import hashlib
from itertools import chain
import json
import os
from pathlib import Path
import stat
import struct
import sys
from tempfile import TemporaryDirectory
from zipfile import BadZipFile, ZipFile
from zlib import error as ZlibError

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
PACKAGED = HERE.name == "payload" and HERE.parent.name == "support"
ROOT = HERE.parents[1] if PACKAGED else HERE.parent
if PACKAGED and sys.platform == "linux" and os.environ.get("HELLBOY_APPIMAGE") == "1":
    # AppImage payloads are read-only. AppRun resolves the manager or standalone data folder.
    data = Path(os.environ.get("HELLBOY_DATA", ""))
    if not data.is_absolute():
        raise ValueError("Start the Hellboy AppImage to select a writable data folder.")
    ROOT = data.resolve()
ASSETS = ROOT / "assets"
BUILD = ROOT / ("game" if PACKAGED else "out/build/release")
sys.path[:0] = [str(HERE), str((HERE if PACKAGED else ROOT) / "tools")]
import extract_xdvdfs as dvd

READY = ".hellboy-ready.json"
TITLE = "4B4E07D3"
MEDIA = "67B56283"
IMAGE_SHA1 = "0c20bf550303c2f0e5f34d26c482e086cf0c2299"
DLC_DIR = f"dlc-packages/{TITLE}/00000002"
PACKS = {
    "army": ("Disposable Army", "47E06A75B669685527EA15C2232FFC0B8055520E4B", 105689088,
             "80f0e372450d66776bdf330af6ed9fb84e8014b407103f272a7c9917b7dcacaf"),
    "gas": ("Out of Gas", "921DAF282790ED7332E711A345D8809630CBAB704B", 75722752,
            "7921f2c989905746e6ce486c47e6cf140e726921730f2df7f22c2e4b8d213581"),
}
RUNTIME = ("Hellboy.exe", "Hellboy.dll", "avcodec-62.dll", "avutil-60.dll",
           "swresample-6.dll", "dxcompiler.dll", "dxil.dll")
PORTABLE = HERE / "portable.json"
if PORTABLE.is_file():
    # The isolated shader worker needs the same app-local runtime as the game.
    RUNTIME += ("msvcp140.dll", "msvcp140_atomic_wait.dll", "vcruntime140.dll", "vcruntime140_1.dll")
ERRORS = (ValueError, OSError, BadZipFile, EOFError, RuntimeError, struct.error, ZlibError)


def manifest():
    raw = (HERE / "files.sha256").read_bytes()
    # Normalize the checkout's line endings. The disc list excludes console system updates.
    raw = raw.replace(b"\r\n", b"\n")
    if hashlib.sha256(raw).hexdigest() != "358601d2f62572df9535c85f843c243eb0a60e923aed42cfd068c7acd764da67":
        raise ValueError(f"Restore the original {HERE / 'files.sha256'} before installing.")
    files = {}
    for line in raw.decode("ascii").splitlines():
        digest, size, name = line.split(" ", 2)
        files[name] = (int(size), digest)
    return files


def local(path):
    # Never install through a redirected asset path. Reject dangling links too.
    if path.resolve() != path or path.is_symlink():
        raise ValueError(f"Redirected path. Check {path}")
    return path


def destination(name):
    path = local(ASSETS / name)
    if dvd.destination(ASSETS, name) != path:
        raise ValueError(f"Redirected destination. Check {name}")
    return path


def check_xex(header):
    if header[:4] != b"XEX2" or len(header) < 24:
        raise ValueError("Invalid default.xex")
    count = struct.unpack_from(">I", header, 20)[0]
    if count > (len(header) - 24) // 8:
        raise ValueError("Damaged XEX header")
    for i in range(count):
        key, offset = struct.unpack_from(">II", header, 24 + 8*i)
        if key == 0x40006:
            media, revision, base, title = struct.unpack_from(">IIII", header, offset)
            if (media, revision, base, title) == (int(MEDIA, 16), 1, 1, int(TITLE, 16)):
                return
    raise ValueError(f"Expected Hellboy disc {TITLE}, media {MEDIA}, revision 1")


def transfer(stream, name, expected, target=None, advance=None):
    size, digest = expected
    h = hashlib.sha256()
    if target:
        target.parent.mkdir(parents=True, exist_ok=True)
    with target.open("xb") if target else nullcontext() as output:
        remaining = size
        while remaining:
            block = stream.read(min(4 << 20, remaining))
            if not block:
                raise ValueError(f"Truncated file. Check {name}")
            if name == "default.xex" and remaining == size:
                check_xex(block)
            if output:
                output.write(block)
            h.update(block)
            remaining -= len(block)
            if advance:
                advance(len(block))
    if h.hexdigest() != digest:
        raise ValueError(f"File verification failed. Check {name}")


def disc(source, files, progress, stage=None, needed=()):
    total = sum(size for size, _ in files.values())
    done = 0

    def advance(n):
        nonlocal done
        done += n
        progress(2 + 65 * done // total, "Preparing game files" if needed else "Checking disc files")

    source = local(source)
    if not source.is_dir() and not source.is_file():
        raise ValueError("Choose the Hellboy ISO or an extracted folder containing default.xex.")
    with nullcontext() if source.is_dir() else source.open("rb") as image:
        if image:
            entries = dvd.inventory(image, os.fstat(image.fileno()).st_size)["entries"]
            listing = {e["path"].casefold(): e for e in entries if not e["directory"]}
        for name, expected in files.items():
            if image:
                entry = listing.get(name.casefold())
                if not entry or entry["size"] != expected[0]:
                    raise ValueError(f"Wrong or incomplete Hellboy ISO. Check {name}")
                image.seek(entry["offset"])
            else:
                path = local(source / name)
                if not path.is_file() or path.stat().st_size != expected[0]:
                    raise ValueError(f"Wrong or incomplete disc folder. Check {name}")
            with nullcontext(image) if image else path.open("rb") as stream:
                transfer(stream, name, expected, stage / name if name in needed else None, advance)


def pack_path(role):
    return f"{DLC_DIR}/{PACKS[role][1]}"


def package(source, role, target=None):
    label, _, size, digest = PACKS[role]
    if not local(source).is_file():
        raise ValueError(f"Choose the {label} ZIP or LIVE file.")
    with source.open("rb") as f:
        magic = f.read(4)
        if magic == b"LIVE":
            if os.fstat(f.fileno()).st_size != size:
                raise ValueError(f"Wrong size for {label}")
            f.seek(0)
            transfer(f, label, (size, digest), target)
            return
        if source == ASSETS / pack_path(role):
            raise ValueError(f"Damaged installed {label} package. Select Repair with a verified source.")
        if magic != b"PK\x03\x04":
            raise ValueError(f"Choose the {label} ZIP or LIVE file.")
        with ZipFile(f) as archive:
            matches = [e for e in archive.infolist() if e.file_size == size and not e.is_dir()]
            if len(matches) != 1:
                raise ValueError(f"Expected one {label} LIVE package in the ZIP")
            with archive.open(matches[0]) as stream:
                transfer(stream, label, (size, digest), target)


def candidates(role, files):
    # Existing managed assets are checked separately, never counted again as external media.
    for folder in (ASSETS, ROOT):
        if not local(folder).is_dir():
            continue
        for path in sorted(folder.iterdir()):
            if (path == ASSETS or path.name in files or path.name.startswith(".hellboy-")
                    or path.name.casefold() == "dlc-packages"):
                continue
            try:
                if path.is_symlink() or path.resolve() != path:
                    continue
                if role == "game" and path.is_dir() and (path / "default.xex").is_file():
                    yield path
                elif path.is_file():
                    size = path.stat().st_size
                    if role == "game":
                        if path.suffix.lower() == ".iso" or size >= sum(v[0] for v in files.values()):
                            yield path
                    elif size == PACKS[role][2]:
                        yield path
                    elif size >= 4:
                        with path.open("rb") as f:
                            if f.read(4) != b"PK\x03\x04":
                                continue
                            with ZipFile(f) as z:
                                if any(e.file_size == PACKS[role][2] or e.filename.endswith(PACKS[role][1])
                                       for e in z.infolist()):
                                    yield path
            except ERRORS:
                continue


def detect(role, selected, files, progress):
    game = role == "game"
    label = "Disc" if game else PACKS[role][0]
    installed = ASSETS if game else ASSETS / pack_path(role)
    if selected == "skip" and not game:
        return None, "Optional DLC skipped"
    prior = (ASSETS / "default.xex").exists() if game else installed.exists()
    paths = [Path(selected).absolute()] if selected else candidates(role, files)
    matches, error = [], None
    if prior and not selected:
        paths = chain([installed], paths)
    for path in paths:
        if not game and matches and path.parent != matches[0].parent:
            break  # A verified drop in assets takes precedence over a project-root archive.
        try:
            if game:
                disc(path, files, progress)
            else:
                package(path, role)
        except InterruptedError:
            raise
        except ERRORS as exc:
            error = str(exc)
            continue
        if path == installed:
            return path, f"{label} installed and verified"
        matches.append(path)
        if len(matches) > 1:
            return None, f"Choose one of the matching {label} sources"
    if matches:
        suffix = " for repair" if prior and not game and not selected else ""
        return matches[0], f"{label} verified{suffix}"
    if error:
        return None, f"{label} verification failed. {error}"
    return None, "Add the ISO or extracted disc to assets" if game else "Optional DLC not found"


def check_runtime():
    for name in RUNTIME:
        path = local(BUILD / name)
        if not path.is_file():
            raise ValueError(f"Missing {name}. Restore the Windows release or run build.cmd.")
        with path.open("rb") as f:
            if f.read(2) != b"MZ":
                raise ValueError(f"Invalid {name}. Restore the Windows release.")
    exe = (BUILD / "Hellboy.exe").read_bytes()
    dll = (BUILD / "Hellboy.dll").read_bytes()
    if IMAGE_SHA1.encode() not in exe or b"Hellboy.exe\0" not in dll:
        raise ValueError("Restore the matching Hellboy executable and game DLL.")
    return {"format": 1, "title": TITLE, "media": MEDIA, "revision": 1, "image_sha1": IMAGE_SHA1,
            "exe": hashlib.sha256(exe).hexdigest(), "dll": hashlib.sha256(dll).hexdigest()}


def lock_path():
    return ROOT / ("support/launcher" if PACKAGED else "out/launcher") / ".setup.lock"


@contextmanager
def exclusive():
    lock = lock_path()
    local(lock.parent).mkdir(parents=True, exist_ok=True)
    with local(lock).open("a+b") as f:
        try:
            if os.name == "nt":
                import msvcrt
                msvcrt.locking(f.fileno(), msvcrt.LK_NBLCK, 1)
            else:
                import fcntl
                fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError as exc:
            raise ValueError("Another setup is running. Wait for it to finish.") from exc
        yield


def missing(files, repair, progress):
    needed = {}
    for name, expected in files.items():
        path = destination(name)
        if not path.exists():
            needed[name] = None
            continue
        info = path.stat()
        if not stat.S_ISREG(info.st_mode):
            raise ValueError(f"Expected a regular file at {path}")
        try:
            if info.st_size != expected[0]:
                raise ValueError(name)
            with path.open("rb") as f:
                transfer(f, name, expected, advance=lambda _: progress(1, "Checking installed files"))
        except (ValueError, struct.error):
            if not repair:
                raise ValueError(f"Preserving different file {name}. Select Repair with a verified source.") from None
            needed[name] = info
    return needed


def publish(stage, needed):
    backup = None
    for name, previous in needed.items():
        target = destination(name)
        target.parent.mkdir(parents=True, exist_ok=True)
        if previous is not None:
            info = target.stat()
            if not os.path.samestat(previous, info) or (previous.st_size, previous.st_mtime_ns) != (info.st_size, info.st_mtime_ns):
                raise ValueError(f"{name} changed during setup. Refresh and retry.")
            if backup is None:
                from tempfile import mkdtemp
                backup = Path(mkdtemp(dir=ASSETS, prefix=".hellboy-backup-"))
                print(f"Saved previous files in {backup}", flush=True)
            old = backup / name
            old.parent.mkdir(parents=True, exist_ok=True)
            dvd.publish_noreplace(target, old)
        try:
            dvd.publish_noreplace(stage / name, target)
        except OSError:
            if previous is not None and not target.exists():
                dvd.publish_noreplace(old, target)
            raise


class WrongGame(ValueError):
    """The supplied base disc failed verification."""


def install(args, files, progress):
    local(ASSETS).mkdir(exist_ok=True)
    needed = missing(files, args.action == "repair", progress)
    with TemporaryDirectory(prefix=".hellboy-stage-", dir=ASSETS) as tmp:
        stage = Path(tmp)
        source = Path(args.game).absolute() if args.game else None
        if (source and source != ASSETS) or needed:
            if not source:
                source, status = detect("game", None, files, progress)
                if not source:
                    raise ValueError(status)
            try:
                disc(source, files, progress, stage, needed)
            except (ValueError, EOFError, struct.error) as exc:
                if not args.game or source == ASSETS:
                    raise
                raise WrongGame(str(exc) or "Choose a complete Hellboy disc.") from exc
        progress(78, "Publishing verified files")
        if needed:
            local(ASSETS / READY).unlink(missing_ok=True)
            publish(stage, needed)


def setup_dlc(args, progress):
    selected = {role: getattr(args, role) for role in PACKS if getattr(args, role) not in (None, "", "skip")}
    if not selected:
        raise ValueError("Select a DLC package first.")
    verify = args.action == "verify-dlc"
    for role, source in selected.items():
        if verify != (source == "installed"):
            choice = "installed" if verify else "a ZIP or LIVE file"
            raise ValueError(f"Choose {choice} for {PACKS[role][0]}.")
    if verify:
        for i, role in enumerate(selected):
            progress(5 + 80 * i // len(selected), f"Checking installed {PACKS[role][0]}")
            path = destination(pack_path(role))
            if not path.is_file():
                raise ValueError(f"{PACKS[role][0]} is not installed.")
            package(path, role)
    else:
        local(ASSETS).mkdir(exist_ok=True)
        files = {pack_path(role): PACKS[role][2:] for role in selected}
        needed = missing(files, args.action == "repair-dlc", progress)
        with TemporaryDirectory(prefix=".hellboy-stage-", dir=ASSETS) as tmp:
            stage = Path(tmp)
            for i, (role, source) in enumerate(selected.items()):
                progress(5 + 80 * i // len(selected), f"Verifying {PACKS[role][0]}")
                name = pack_path(role)
                package(Path(source).absolute(), role, stage / name if name in needed else None)
            progress(95, "Installing verified DLC")
            publish(stage, needed)
    progress(100, "DLC verified" if verify else "DLC installed")


def setup(args, progress):
    if args.action in ("install-dlc", "repair-dlc", "verify-dlc"):
        return setup_dlc(args, progress)
    try:
        from shader_setup import warm_shaders, verify_shaders
    except ImportError as exc:
        raise ValueError(f"Restore the shader preparation helper. {exc}") from exc
    files = manifest()
    portable = local(PORTABLE).is_file()
    if PACKAGED and not portable:
        raise ValueError("Restore support/payload/portable.json from the Windows ZIP.")
    if portable:
        try:
            import portable_build
        except ImportError as exc:
            raise ValueError(f"Restore the compiler helper from the Windows ZIP. {exc}") from exc
        recipe = portable_build.verify_kit(BUILD, PORTABLE)
    else:
        record = check_runtime()
    marker = local(ASSETS / READY)
    if args.action in ("prepare", "repair"):
        install(args, files, progress)
    else:
        disc(ASSETS, files, progress)
    if portable:
        portable_build.ensure(BUILD, destination("default.xex"), IMAGE_SHA1, recipe,
                              progress, args.action != "verify")
        record = check_runtime()
    if args.action == "verify":
        progress(80, "Verifying shader caches")
        verify_shaders(ASSETS, BUILD)
        try:
            previous = json.loads(marker.read_bytes()) if marker.is_file() else None
        except ValueError:
            previous = None
        if isinstance(previous, dict):
            previous.pop("dlc", None)  # Earlier setup included optional DLC in the disc receipt.
        if previous != record:
            raise ValueError("Setup is incomplete or out of date. Run Prepare to refresh it.")
    else:
        warm_shaders(ASSETS, BUILD, progress)
        verify_shaders(ASSETS, BUILD)
        progress(99, "Finalizing Hellboy")
        with TemporaryDirectory(prefix=".hellboy-ready-", dir=ASSETS) as tmp:
            staged = Path(tmp) / READY
            staged.write_text(json.dumps(record, sort_keys=True), encoding="utf-8")
            staged.replace(marker)
    progress(100, "Hellboy ready")


def main():
    sys.stdout.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("detect", "detect-game", "detect-dlc",
                                           "prepare", "repair", "verify", "shaders",
                                           "install-dlc", "repair-dlc", "verify-dlc"))
    parser.add_argument("--game")
    parser.add_argument("--army")
    parser.add_argument("--gas")
    parser.add_argument("--cancel-file", type=Path)
    args = parser.parse_args()
    managed = args.action == "prepare" and os.environ.get("RECOMPLAUNCHER") == "1"
    last = None

    def progress(percent, message):
        nonlocal last
        if percent < 100 and args.cancel_file and args.cancel_file.exists():
            raise InterruptedError
        if last:
            percent = max(last[0], percent)
        if last != (percent, message):
            prefix = f"progress {percent / 100:g}" if managed else f"PROGRESS {percent}"
            print(f"{prefix} {message}", flush=True)
            last = percent, message

    try:
        progress(0, "Checking installation")
        if args.action.startswith("detect"):
            files = {} if args.action == "detect-dlc" else manifest()
            rows = [("game", 1, "disc")] if files else []
            if args.action != "detect-game":
                rows.extend((role, n, PACKS[role][0]) for role, n in zip(PACKS, (70, 85) if files else (1, 50)))
            for role, n, label in rows:
                progress(n, f"Checking {label}")
                path, status = detect(role, getattr(args, role), files, progress)
                print(f"{role}\t{path or ''}\t{status.replace(chr(9), ' ')}", flush=True)
            progress(100, "Source check complete")
        elif args.action in ("verify", "verify-dlc"):
            setup(args, progress)
        else:
            with exclusive():
                setup(args, progress)
    except InterruptedError:
        print("Cancelled. Verified files are available for retry.")
        return 2
    except WrongGame as error:
        print(f"wrong-input game {error}" if managed else str(error))
        return 1
    except ERRORS as error:
        print(str(error))
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

