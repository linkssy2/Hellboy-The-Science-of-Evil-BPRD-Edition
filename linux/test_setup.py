"""Offline Linux release and launcher checks. No disc, Vulkan or display needed."""
from hashlib import sha256
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
import frontend
import setup
import install_update
from check_updates import release_info


class LinuxSetup(unittest.TestCase):
    def test_shader_receipt_allows_only_appended_shaders(self):
        with TemporaryDirectory() as tmp, patch.object(setup, "GAME", Path(tmp)):
            data = b"SPRV" + struct.pack("<I", 2) + b"compiled"
            cache = Path(tmp) / "cache" / setup.SPIRV
            cache.parent.mkdir()
            record = {"spirv": [len(data), sha256(data).hexdigest()]}
            self.assertFalse(setup.cache_ok(record))
            cache.write_bytes(data + b"gameplay")
            self.assertTrue(setup.cache_ok(record))
            cache.write_bytes(data[:-1])
            self.assertFalse(setup.cache_ok(record))
            cache.write_bytes(data[:-1] + b"X")
            self.assertFalse(setup.cache_ok(record))
            self.assertFalse(setup.cache_ok({"spirv": None}))

    def test_setup_does_not_share_game_lock(self):
        with TemporaryDirectory() as tmp:
            root = Path(tmp)
            with patch.object(setup.backend, "ROOT", root), patch.object(
                    frontend, "LOCK", root / "out/launcher/.setup.lock"):
                with setup.backend.exclusive():
                    with self.assertRaisesRegex(ValueError, "already running"):
                        frontend.launch()

    def test_missing_receipt_blocks_launch(self):
        with TemporaryDirectory() as tmp, patch.object(setup, "MARKER", Path(tmp) / "missing"):
            with patch.object(frontend, "LOCK", Path(tmp) / ".lock"):
                with self.assertRaisesRegex(ValueError, "Prepare game"):
                    frontend.launch()

    def test_shortcut_falls_back_only_for_missing_setup(self):
        with TemporaryDirectory() as tmp, patch.object(frontend, "LOCK", Path(tmp) / ".lock"), \
                patch.object(setup, "ready", side_effect=[False, True]), \
                patch.object(frontend, "gui", return_value=0) as gui, \
                patch.object(frontend.subprocess, "Popen") as child:
            self.assertEqual(frontend.main(["--play", "--setup-if-needed"]), 0)
            child.assert_not_called()
            child.return_value.wait.return_value = 37
            self.assertEqual(frontend.main(["--play", "--setup-if-needed"]), 37)
            self.assertEqual(child.call_args.args[0], [setup.GAME / "Hellboy"])
            self.assertEqual(child.call_args.kwargs["cwd"], setup.GAME)
            gui.assert_called_once_with()

    def test_preferences_refuse_redirect(self):
        with TemporaryDirectory() as tmp:
            folder = Path(tmp)
            target = folder / "save"
            target.write_bytes(b"keep")
            prefs = folder / "prefs.json"
            prefs.symlink_to(target)
            with patch.object(frontend, "PREFS", prefs):
                with self.assertRaises(ValueError):
                    frontend.save_prefs({"minimize": True})
            self.assertEqual(target.read_bytes(), b"keep")


class InstallFolder(unittest.TestCase):
    def test_removable_drive_and_overrides(self):
        import appimage
        with TemporaryDirectory() as tmp, patch.dict(os.environ, {"HOME": tmp, "XDG_CONFIG_HOME": "",
                "XDG_DATA_HOME": "", "HELLBOY_DATA": "", "RECOMPLAUNCHER_DATA": ""}):
            base = Path(tmp)
            self.assertEqual(appimage.target(), base / ".local/share/Hellboy-BPRD")
            card = base / "SD cartão" / appimage.TITLE
            appimage.choose(card)
            self.assertEqual(appimage.target(), card)
            marker = card / appimage.MARKER
            marker.rename(card / "saved")
            with self.assertRaisesRegex(ValueError, "missing"):
                appimage.target()
            self.assertFalse(marker.exists())
            marker.write_text("0" * 32)
            with self.assertRaisesRegex(ValueError, "missing"):
                appimage.target()
            (card / "saved").replace(marker)
            self.assertEqual(appimage.target(), card)
            with patch.object(appimage, "probe", side_effect=ValueError("noexec")):
                with self.assertRaisesRegex(ValueError, "noexec"):
                    appimage.choose(base / "other")
            self.assertEqual(appimage.target(), card)
            os.environ["HELLBOY_DATA"] = str(base / "explicit")
            self.assertEqual(appimage.target(), base / "explicit")
            os.environ["RECOMPLAUNCHER_DATA"] = str(base / "managed")
            self.assertEqual(appimage.target(), base / "managed")
            os.environ["RECOMPLAUNCHER_DATA"] = "relative"
            with self.assertRaisesRegex(ValueError, "absolute"):
                appimage.target()
            os.environ["HELLBOY_DATA"] = os.environ["RECOMPLAUNCHER_DATA"] = ""
            appimage.preference().unlink()
            self.assertEqual(appimage.target(), base / ".local/share/Hellboy-BPRD")
            self.assertTrue(marker.exists())


def check_appimage(image):
    with TemporaryDirectory() as tmp:
        parent = Path(tmp)
        subprocess.run([image, "--appimage-extract"], cwd=parent, check=True, stdout=subprocess.DEVNULL)
        app = parent / "squashfs-root"
        files, _ = install_update.inventory(app)
        assert all(install_update.digest(app / path) == sha for path, sha in files.items())
        assert all(os.access(app / path, os.X_OK) for path in install_update.PROGRAMS | {"AppRun"})
        profile = json.loads((app / "recomplauncher.json").read_bytes())
        assert profile == json.loads(Path(__file__).with_name("recomplauncher.json").read_bytes())
        assert "repo" not in profile and "{install}" not in json.dumps(profile)
        for action in ("prepare", "start"):
            assert profile[action]["program"] == [image.name, "Play Hellboy.exe", "support/payload/recomplauncher.sh"]
        assert profile["start"]["opens"] == "game" and profile["prepare"]["keeps_copy"]
        assert profile["config"][0]["file"][0]["path"] == "{data}/game/settings.toml"
        assert [setting["id"] for setting in profile["settings"]] == ["fps_cap", "vsync", "msaa"]
        assert profile["saves"] == ["{data}/game/" + path for path in (
            "hdd/hdd/Content/E000000000000001/4B4E07D3/00000001", "hdd/profile.bin",
            "hdd/achievements.bin", "settings.toml")]
        forbidden = {"cache", "hdd", "logs", "saves", "settings.toml", "Hellboy.so", ".hellboy-ready.json"}
        for path in app.rglob("*"):
            assert path.name not in forbidden and path.suffix.casefold() not in (
                ".exe", ".dll", ".xex", ".rkv", ".iso", ".zip", ".bik"), path
        data = parent / "Managed Linux Å"
        env = dict(os.environ, HOME=tmp, APPDIR=str(app), RECOMPLAUNCHER="1",
                   RECOMPLAUNCHER_DATA=str(data), HELLBOY_DATA=str(parent / "ignored"))
        env.pop("APPIMAGE", None)
        wrong = parent / "wrong.iso"
        wrong.write_bytes(b"invalid")
        for program in (app / "AppRun", app / "support/payload/recomplauncher.sh"):
            args = [arg.replace("{input:game}", str(wrong)) for arg in profile["prepare"]["args"]]
            result = subprocess.run([program, *args], cwd=tmp, env=env, capture_output=True, text=True, timeout=30)
            assert result.returncode == 1 and result.stdout.startswith("progress 0 "), result
            assert result.stdout.count("wrong-input game ") == 1, result
            result = subprocess.run([program, *profile["start"]["args"]], cwd=tmp, env=env,
                                    capture_output=True, text=True, timeout=30)
            assert result.returncode == 1 and "Prepare game files" in result.stderr, result
        assert (data / "game/Hellboy").is_file() and not (parent / "ignored").exists()
        assert not (data / "game/Hellboy.so").exists() and not (data / "assets/.hellboy-ready.json").exists()
        assert not (app / "support/launcher").exists()
        print("PASS Linux AppImage inventory, clean setup guards, manager path and save slots")


def check_archive(archive, expected_release=None):
    # Use the same parser and inventory checks as an installed launcher.
    with TemporaryDirectory() as tmp:
        root = Path(tmp) / "Hellboy Linux Test"
        install_update.extract(archive, root)
        assert release_info(root / install_update.IDENTITY) == (expected_release or release_info(setup.backend.HERE / "release.json"))
        entries = {"Hellboy.sh", "Play Hellboy.sh", "recomplauncher.json", "assets", "game", "support"}
        assert {p.name for p in root.iterdir()} == entries
        assert {p.name for p in (root / "support").iterdir()} == {"licenses", "payload", "SHA256SUMS", "Read me.md"}
        manager = json.loads((root / "recomplauncher.json").read_bytes())
        for key in ("prepare", "start"):
            assert manager[key]["program"] == ["Play Hellboy.exe", "support/payload/recomplauncher.sh"]
        assert manager["start"]["args"] == ["launch"] and manager["start"]["opens"] == "game"
        assert manager["config"][0]["file"] == [{"path": "{install}/game/settings.toml"}]
        assert manager["folders"]["game"][0]["if"] == "{install}/assets/default.xex"
        assert [row["id"] for row in manager["settings"]] == ["fps_cap", "vsync", "msaa"]
        for name in install_update.PROGRAMS:
            assert (root / name).stat().st_mode & 0o111, name
            if name.endswith(".sh"):
                script = (root / name).read_bytes()
                assert script.startswith(b"#!/bin/sh\n") and b"\r" not in script
                subprocess.run(["sh", "-n", root / name], check=True)
        assert sorted(p.name for p in (root / "assets").iterdir()) == ["SETUP.txt"]
        assert not (root / "out").exists()
        forbidden = {"cache", "hdd", "logs", "saves", "settings.toml", "Hellboy.so", ".hellboy-ready.json"}
        for path in root.rglob("*"):
            assert path.name not in forbidden, path
            assert path.suffix.casefold() not in (".exe", ".dll", ".xex", ".rkv", ".iso", ".zip", ".bik"), path
        for command in (["./Hellboy.sh", "--play"], ["./Hellboy.sh", "--prepare"]):
            assert subprocess.run(command, cwd=root).returncode == 1
        helper = root / manager["start"]["program"][1]
        invalid = Path(tmp) / "Wrong disc.iso"
        invalid.write_bytes(b"invalid")
        args = [arg.replace("{input:game}", str(invalid)) for arg in manager["prepare"]["args"]]
        result = subprocess.run([helper, *args], cwd=tmp, capture_output=True, text=True, timeout=15)
        assert result.returncode == 1 and result.stdout.startswith("progress 0 "), result
        assert result.stdout.splitlines()[-1].startswith("wrong-input game "), result
        result = subprocess.run([helper, *manager["start"]["args"]], cwd=tmp,
                                capture_output=True, text=True, timeout=15)
        assert result.returncode == 1 and "Prepare game files" in result.stderr, result
        # A file manager can start a script from an unrelated directory.
        env = dict(os.environ, GDK_BACKEND="x11", DISPLAY="", WAYLAND_DISPLAY="")
        result = subprocess.run([root / "Play Hellboy.sh"], cwd=tmp, env=env, timeout=15,
                                capture_output=True, text=True)
        assert result.returncode == 1 and ("desktop is required" in result.stderr or
                                           "Install Python 3 with PyGObject" in result.stderr), result.stderr
        assert (root / "support/launcher/.setup.lock").is_file()
        assert {p.name for p in root.iterdir()} == entries
        assert not (root / "game/Hellboy.so").exists()
        assert not (root / "assets/.hellboy-ready.json").exists()
        print("PASS Linux archive inventory, executable modes, clean launch and setup guards")


if __name__ == "__main__":
    if len(sys.argv) == 2 and sys.argv[1].endswith(".AppImage"):
        check_appimage(Path(sys.argv.pop()).absolute())
    elif len(sys.argv) == 2 and sys.argv[1].endswith(".tar.gz"):
        check_archive(Path(sys.argv.pop()))
    unittest.main()
