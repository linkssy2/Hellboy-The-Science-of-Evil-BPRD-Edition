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
            assert manager[key]["program"] == ["support/payload/recomplauncher.sh"]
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
    if len(sys.argv) == 2 and sys.argv[1].endswith(".tar.gz"):
        check_archive(Path(sys.argv.pop()))
    unittest.main()
