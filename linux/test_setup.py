"""Offline Linux release and launcher checks. No disc, Vulkan or display needed."""
from hashlib import sha256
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


def check_archive(archive):
    # Use the same parser and inventory checks as an installed launcher.
    with TemporaryDirectory() as tmp:
        root = Path(tmp) / "unpacked"
        install_update.extract(archive, root)
        assert release_info(root / "launcher/release.json") == release_info(setup.ROOT / "launcher/release.json")
        for name in install_update.PROGRAMS:
            assert (root / name).stat().st_mode & 0o111, name
        assert sorted(p.name for p in (root / "assets").iterdir()) == ["SETUP.txt"]
        assert not (root / "out").exists()
        forbidden = {"cache", "hdd", "logs", "saves", "settings.toml", "Hellboy.so", ".hellboy-ready.json"}
        for path in root.rglob("*"):
            assert path.name not in forbidden, path
            assert path.suffix.casefold() not in (".exe", ".dll", ".xex", ".rkv", ".iso", ".zip", ".bik"), path
        for command in (["./Hellboy.sh", "--play"], ["./Hellboy.sh", "--prepare"]):
            assert subprocess.run(command, cwd=root).returncode == 1
        assert not (root / "game/Hellboy.so").exists()
        assert not (root / "assets/.hellboy-ready.json").exists()
        print("PASS Linux archive inventory, executable modes, clean launch and setup guards")


if __name__ == "__main__":
    if len(sys.argv) == 2 and sys.argv[1].endswith(".tar.gz"):
        check_archive(Path(sys.argv.pop()))
    unittest.main()
