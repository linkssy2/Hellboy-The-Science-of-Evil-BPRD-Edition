"""Check a portable ZIP offline, without staging any disc files or using installed packages."""
import hashlib
import json
from pathlib import Path, PurePosixPath
import sys
from tempfile import TemporaryDirectory
import subprocess
import os
from zipfile import ZipFile

from package_windows import BINARIES, COMPILER, CRT, GAME, NAME, PAYLOAD, PYTHON, ROOT, PY_MODULES
from check_updates import parse_release


def verify(path):
    with path.open("rb") as f:
        digest = hashlib.file_digest(f, "sha256").hexdigest()
    assert path.with_suffix(".zip.sha256").read_text("ascii").strip() == f"{digest}  {path.name}"
    with ZipFile(path) as z:
        prefix = NAME + "/"
        assert all(name.startswith(prefix) for name in z.namelist())
        files = {name.removeprefix(prefix) for name in z.namelist()}
        assert len({name.casefold() for name in files}) == len(z.namelist())
        assert {n.split("/")[0] for n in files} == {"Hellboy Launcher.exe", "Play Hellboy.exe", "recomplauncher.json",
                                                   "assets", "game", "support"}
        assert {n.split("/")[1] for n in files if n.startswith("support/")} == {
            "payload", "licenses", "Read me.md", "SHA256SUMS"}
        assert {n for n in files if n.startswith("assets/")} == {"assets/SETUP.txt"}
        assert {"Hellboy Launcher.exe", "recomplauncher.json", "support/Read me.md", "support/SHA256SUMS",
                "support/licenses/XEXRecomp/LICENSE", "support/licenses/XEXRecomp/THIRD_PARTY.txt",
                "support/licenses/RexLiveless/assets/fonts/OFL.txt"} <= files
        assert {n.removeprefix(PAYLOAD) for n in files if n.startswith(PAYLOAD) and not n.startswith(PYTHON)} == {
            "portable.json", "setup_backend.py", "shader_setup.py", "portable_build.py", "check_updates.py",
            "install_update.py", "release.json", "files.sha256", "windows-defaults.txt", "tools/extract_xdvdfs.py",
            "Cathedral.png", "RightHand.cur"}
        ui = z.read(prefix + "Hellboy Launcher.exe")
        assert r"support\payload".encode("utf-16-le") in ui and b"HellboyLauncher.MainWindow" in ui
        assert b"RecompLauncher" not in ui
        direct = z.read(prefix + "Play Hellboy.exe")
        assert r"support\payload".encode("utf-16-le") in direct and b"PlayShortcut" in direct
        assert b"RecompLauncher" in direct and b"HellboyLauncher.Hashes" in direct and b"HellboyLauncher.MainWindow" not in direct
        for name in ("Cathedral.png", "RightHand.cur"):
            art = z.read(prefix + PAYLOAD + name)
            assert art == (ROOT / "launcher" / name).read_bytes()
            assert art not in ui and art not in direct
        expected = {*BINARIES, *CRT, "FFmpeg-LICENSE.txt",
                    *("compiler/" + n for n in (*COMPILER, *CRT)),
                    *("compiler/config/" + n for n in ("game.toml", "graphics.toml", "resources.toml",
                                                       "audio.toml", "game.overrides"))}
        assert {n.removeprefix(GAME) for n in files if n.startswith(GAME)} == expected
        assert {PYTHON + n for n in ("LICENSE.txt", "python312.dll", "python.exe", "python312._pth",
                                    "DLLs/_ctypes.pyd", "Lib/zipfile/__init__.py", "Lib/concurrent/futures/thread.py")} <= files
        assert {PYTHON + "DLLs/" + name for name in PY_MODULES} <= files
        repo, version, _ = parse_release(z.read(prefix + PAYLOAD + "release.json").decode())
        assert (repo, version) == parse_release((ROOT / "launcher/release.json").read_text("utf-8"))[:2]
        raw = z.read(prefix + "recomplauncher.json")
        assert b"{install}/out/" not in raw
        manager = json.loads(raw)
        assert "repo" not in manager
        appimage = f"Hellboy-BPRD-{version}-Linux-x86_64.AppImage"
        assert manager["start"]["program"] == manager["prepare"]["program"] == [
            "Play Hellboy.exe", appimage, "support/payload/recomplauncher.sh"]
        assert manager["start"]["args"] == ["launch"] and manager["start"]["opens"] == "game"
        assert manager["folders"]["game"] == [{"path": "{install}/assets", "if": "{install}/assets/default.xex"}]
        assert manager["config"][0]["file"] == [{"path": "{install}/game/settings.toml"}]
        linux = json.loads((ROOT / "linux/recomplauncher.json").read_bytes())
        assert manager["settings"] == linux["settings"]
        assert manager["saves"] == [path.replace("{data}/", "{install}/") for path in linux["saves"]]
        assert manager["saves"] == ["{install}/game/" + path for path in (
            "hdd/hdd/Content/E000000000000001/4B4E07D3/00000001", "hdd/profile.bin",
            "hdd/achievements.bin", "settings.toml")]
        assert [row["id"] for row in manager["settings"]] == ["fps_cap", "vsync", "msaa"]
        assert manager["prepare"]["args"] == ["prepare", "--game={input:game}"]
        assert len(manager["inputs"]) == 1 and manager["inputs"][0]["role"] == "game"
        assert {"{install}/game/Hellboy.exe", "{install}/game/Hellboy.dll",
                "{install}/game/cache/hellboy-shaders-v1.json"} <= set(manager["prepare"]["done"])
        assert manager["folders"]["logs"] == [{"path": "{install}/game/logs"}]
        assert manager["saves"] and all(name.startswith("{install}/game/") for name in manager["saves"])
        assert all("rexliveless" not in name.lower() for name in manager["saves"])
        print("PASS runtime, standalone compiler, setup helpers, Python, notices and manager inputs")
        recipe = json.loads(z.read(prefix + PAYLOAD + "portable.json"))
        assert set(recipe) == {n for n in expected if not n.endswith(".txt")}
        rows = z.read(prefix + "support/SHA256SUMS").decode().splitlines()
        sums = {name: sha for sha, name in (row.split("  ", 1) for row in rows)}
        assert len(sums) == len(rows) and set(sums) == files - {"support/SHA256SUMS"}
        for name, sha in sums.items():
            item = PurePosixPath(name)
            assert not item.is_absolute() and not set(item.parts) & {"..", "hdd", "cache", "logs", "work",
                     "generated", "evidence", ".git", "dlc-packages", "__pycache__", "site-packages"}, name
            assert "\\" not in name and ":" not in name and name == item.as_posix()
            assert item.suffix.lower() not in {".sav", ".iso", ".xex", ".bik", ".rkv", ".zip", ".pdb", ".pyc"}, name
            assert item.name.lower() not in {"hellboy.dll", "settings.toml", "preferences.ini", ".hellboy-ready.json"}
            with z.open(prefix + name) as entry:
                assert hashlib.file_digest(entry, "sha256").hexdigest() == sha, name
            if name.startswith(GAME) and not name.endswith(".txt"):
                assert recipe[name.removeprefix(GAME)] == sha, name
        print(f"PASS all {len(files)} entries verified, no installed game, DLC, saves, preferences or caches")
        if sys.platform == "win32":
            with TemporaryDirectory(prefix="Hellboy test é ") as tmp:
                z.extractall(tmp)
                root = Path(tmp) / NAME
                env = dict(os.environ, PATH=str(Path(os.environ["SystemRoot"]) / "System32"))
                subprocess.run([root / PYTHON / "python.exe", "-I", "-B", "-c",
                                "import ssl, http.client, hashlib, ctypes, zipfile, zlib; "
                                "ssl.create_default_context(); print('PASS embedded HTTPS', ssl.OPENSSL_VERSION)"],
                               cwd=tmp, env=env, check=True)
                managed = dict(env, RECOMPLAUNCHER="1")
                for command, args, code in (("check_updates.py", [], 0),
                                            ("install_update.py", ["--install", version], 1)):
                    run = subprocess.run([root / PYTHON / "python.exe", "-I", "-B", root / PAYLOAD / command, *args],
                                         cwd=tmp, env=managed, capture_output=True, encoding="utf-8", timeout=15)
                    assert run.returncode == code and "RecompLauncher manages" in run.stdout + run.stderr, run
                print("PASS managed mode prevents standalone update discovery and installation")
                for exe in (manager["start"]["program"][0], "Hellboy Launcher.exe"):
                    def reject(*args):
                        run = subprocess.run([root / exe, *args], cwd=tmp, env=env, capture_output=True,
                                             encoding="utf-8", timeout=30)
                        assert run.returncode == 1, run
                        return run
                    assert "Select Install" in reject(*manager["start"]["args"]).stderr
                    assert "Use prepare" in reject("prepare", "--army=bad").stderr
                    invalid = Path(tmp) / "Wrong disc.iso"
                    invalid.write_bytes(b"invalid")
                    args = [a.replace("{input:game}", str(invalid)) for a in manager["prepare"]["args"]]
                    report = reject(*args).stdout
                    assert report.startswith("progress 0 ") and "progress 1 " not in report, report
                    assert report.splitlines()[-1].startswith("wrong-input game "), report
                    assert not (root / "assets/.hellboy-ready.json").exists()
                print("PASS manager and legacy entry reject invalid inputs without opening the UI")
        print("PASS updater", repo, version)
        print(f"SHA256 {digest}")


if __name__ == "__main__":
    if not __debug__:
        sys.exit("Run without -O to enable package checks.")
    verify(Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / "out/portable" / (NAME + ".zip"))
