"""Check a portable ZIP offline, without staging any disc files or using installed packages."""
import hashlib
import json
from pathlib import Path, PurePosixPath
import sys
from tempfile import TemporaryDirectory
import subprocess
import os
from zipfile import ZipFile

from package_windows import BINARIES, COMPILER, CRT, GAME, NAME, PYTHON, ROOT, PY_MODULES
from check_updates import parse_release


def verify(path):
    with path.open("rb") as f:
        digest = hashlib.file_digest(f, "sha256").hexdigest()
    assert path.with_suffix(".zip.sha256").read_text("ascii").strip() == f"{digest}  {path.name}"
    with ZipFile(path) as z:
        files = set(z.namelist())
        assert len({name.casefold() for name in files}) == len(z.namelist())
        assert {n for n in files if n.startswith("assets/")} == {"assets/SETUP.txt"}
        assert {"Hellboy Launcher.exe", "recomplauncher.json", "launcher/portable.json",
                "launcher/setup_backend.py", "launcher/shader_setup.py", "launcher/portable_build.py",
                "launcher/check_updates.py", "launcher/install_update.py", "launcher/release.json",
                "launcher/files.sha256", "launcher/windows-defaults.txt",
                "tools/extract_xdvdfs.py", "licenses/XEXRecomp/LICENSE", "licenses/XEXRecomp/THIRD_PARTY.txt",
                "licenses/RexLiveless/assets/fonts/OFL.txt", "README.md", "SHA256SUMS"} <= files
        expected = {*BINARIES, *CRT, "FFmpeg-LICENSE.txt",
                    *("compiler/" + n for n in (*COMPILER, *CRT)),
                    *("compiler/config/" + n for n in ("game.toml", "graphics.toml", "resources.toml",
                                                       "audio.toml", "game.overrides"))}
        assert {n.removeprefix(GAME) for n in files if n.startswith(GAME)} == expected
        assert {PYTHON + n for n in ("LICENSE.txt", "python312.dll", "python.exe", "python312._pth",
                                    "DLLs/_ctypes.pyd", "Lib/zipfile/__init__.py", "Lib/concurrent/futures/thread.py")} <= files
        assert {PYTHON + "DLLs/" + name for name in PY_MODULES} <= files
        repo, version, _ = parse_release(z.read("launcher/release.json").decode())
        assert repo == "linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition"
        manager = json.loads(z.read("recomplauncher.json"))
        assert manager["start"]["program"] == manager["prepare"]["program"] == ["Hellboy Launcher.exe"]
        assert manager["start"]["args"] == ["launch"]
        assert manager["prepare"]["args"] == ["prepare", "--game={input:game}"]
        assert len(manager["inputs"]) == 1 and manager["inputs"][0]["role"] == "game"
        assert all("rexliveless" not in name.lower() for name in manager["saves"])
        print("PASS runtime, standalone compiler, setup helpers, Python, notices and manager inputs")
        recipe = json.loads(z.read("launcher/portable.json"))
        assert set(recipe) == {n for n in expected if not n.endswith(".txt")}
        sums = {name: sha for sha, name in (row.split("  ", 1) for row in z.read("SHA256SUMS").decode().splitlines())}
        assert set(sums) == files - {"SHA256SUMS"}
        for name, sha in sums.items():
            item = PurePosixPath(name)
            assert not item.is_absolute() and not set(item.parts) & {"..", "hdd", "cache", "logs", "work",
                     "generated", "evidence", ".git", "dlc-packages", "__pycache__", "site-packages"}, name
            assert "\\" not in name and ":" not in name and name == item.as_posix()
            assert item.suffix.lower() not in {".sav", ".iso", ".xex", ".bik", ".rkv", ".zip", ".pdb", ".pyc"}, name
            assert item.name.lower() not in {"hellboy.dll", "settings.toml", "preferences.ini", ".hellboy-ready.json"}
            assert not name.startswith("out/") or name.startswith((GAME, PYTHON)), name
            with z.open(name) as entry:
                assert hashlib.file_digest(entry, "sha256").hexdigest() == sha, name
            if name.startswith(GAME) and not name.endswith(".txt"):
                assert recipe[name.removeprefix(GAME)] == sha, name
        print(f"PASS all {len(files)} entries verified, no installed game, DLC, saves, preferences or caches")
        if sys.platform == "win32":
            with TemporaryDirectory() as tmp:
                z.extractall(tmp, (name for name in files if name.startswith(PYTHON)))
                env = dict(os.environ, PATH=str(Path(os.environ["SystemRoot"]) / "System32"))
                subprocess.run([Path(tmp) / PYTHON / "python.exe", "-I", "-B", "-c",
                                "import ssl, http.client, hashlib, ctypes, zipfile, zlib; "
                                "ssl.create_default_context(); print('PASS embedded HTTPS', ssl.OPENSSL_VERSION)"],
                               cwd=tmp, env=env, check=True)
        print("PASS updater", repo, version)
        print(f"SHA256 {digest}")


if __name__ == "__main__":
    if not __debug__:
        sys.exit("Run without -O to enable package checks.")
    verify(Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / "out/portable" / (NAME + ".zip"))
