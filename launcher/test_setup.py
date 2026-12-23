"""Exercise setup on temporary synthetic media, profiles and shader results only."""
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest
from unittest.mock import patch
from zipfile import ZipFile

import setup_backend as setup


def checksum(data):
    return len(data), hashlib.sha256(data).hexdigest()


class SetupTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(TemporaryDirectory())).resolve()
        self.assets = self.root / "assets"
        self.assets.mkdir()
        self.game = self.root / "out/build/release"
        self.game.mkdir(parents=True)
        self.marker = self.assets / setup.READY
        for name in setup.RUNTIME:
            (self.game / name).write_bytes(b"MZ" + setup.IMAGE_SHA1.encode() + b"Hellboy.exe\0")
        xex = bytearray(64)
        xex[:4] = b"XEX2"
        struct.pack_into(">7I", xex, 20, 1, 0x40006, 32, 0x67B56283, 1, 1, 0x4B4E07D3)
        self.source = {"default.xex": bytes(xex), "movie.bik": b"12345"}
        self.files = {k: checksum(v) for k, v in self.source.items()}
        self.packs = {"army": b"LIVE-A", "gas": b"LIVE-BB"}
        packs = {role: (role, role + "-id", *checksum(data)) for role, data in self.packs.items()}
        self.enterContext(patch.multiple(setup, ROOT=self.root, ASSETS=self.assets, BUILD=self.game,
                                         PACKS=packs, manifest=lambda: self.files))
        self.shaders = SimpleNamespace(warm_shaders=self.warm, verify_shaders=self.verify)
        self.enterContext(patch.dict(sys.modules, shader_setup=self.shaders))
        self.warmed = False

    def warm(self, assets, build, progress):
        self.assertEqual(build, self.game)
        self.assertTrue((assets / "default.xex").exists())
        progress(90, "Preparing")
        self.warmed = True

    def verify(self, assets, build):
        if not self.warmed:
            raise ValueError("Missing shader data")

    def args(self, action="prepare", **overrides):
        return SimpleNamespace(**dict({"action": action, "game": None, "army": None, "gas": None}, **overrides))

    def run_setup(self, action="prepare", **overrides):
        setup.setup(self.args(action, **overrides), lambda *_: None)

    def detect(self, role="game", selected=None):
        return setup.detect(role, selected, self.files, lambda *_: None)

    def folder(self):
        source = self.assets / "Extracted copy"
        source.mkdir()
        for name, data in self.source.items():
            (source / name).write_bytes(data)
        return source

    def iso(self, path):
        sec = setup.dvd.SECTOR
        image = bytearray(36 * sec)
        image[32*sec:32*sec+20] = setup.dvd.MAGIC
        image[33*sec-20:33*sec] = setup.dvd.MAGIC
        struct.pack_into("<II", image, 32*sec+20, 33, 64)
        for i, (name, data) in enumerate(self.source.items()):
            offset = 33*sec + i*32
            struct.pack_into("<HHIIBB", image, offset, 0, 8 if not i else 0, 34+i, len(data), 0x20, len(name))
            image[offset+14:offset+14+len(name)] = name.encode()
            image[(34+i)*sec:(34+i)*sec+len(data)] = data
        path.write_bytes(image)
        return path

    def test_fresh_renamed_setup_and_reuse(self):
        disc = self.iso(self.assets / "renamed.img")
        army = self.root / "rename.dat"
        with ZipFile(army, "w") as f:
            f.writestr("a/subfolder/container", self.packs["army"])
        gas = self.assets / "other"
        gas.write_bytes(self.packs["gas"])
        before = list(self.root.rglob("*"))
        for role, expected in (("game", disc), ("army", army), ("gas", gas)):
            self.assertEqual(self.detect(role)[0], expected)
        self.assertEqual(before, list(self.root.rglob("*")))
        self.assertFalse(self.marker.exists())
        self.run_setup(game=disc, army=army, gas=gas)
        self.assertTrue(self.marker.exists())
        self.assertFalse((self.assets / setup.DLC_DIR).exists())
        self.run_setup("install-dlc", army=army, gas=gas)
        for role in self.packs:
            self.assertEqual((self.assets / setup.pack_path(role)).read_bytes(), self.packs[role])
        paths = [self.assets / k for k in self.source] + [disc, army, gas]
        stamps = [p.stat().st_mtime_ns for p in paths]
        self.run_setup("verify")
        self.run_setup()
        self.assertEqual(stamps, [p.stat().st_mtime_ns for p in paths])
        self.assertEqual(self.detect()[0], self.assets)

    def test_ambiguous_selection_then_reset(self):
        self.assertIsNone(self.detect()[0])
        one = self.folder()
        two = self.iso(self.root / "second.iso")
        self.assertIn("Choose one", self.detect()[1])
        self.assertEqual(self.detect(selected=one)[0], one)
        self.assertIsNone(self.detect()[0])
        two.write_bytes(b"bad")
        self.assertEqual(self.detect()[0], one)
        (one / "default.xex").write_bytes(b"X" * 64)
        self.assertIsNone(self.detect()[0])

    def test_invalid_media_and_revision(self):
        for field in (32, 36, 40, 44):
            xex = bytearray(self.source["default.xex"])
            xex[field] ^= 1
            with self.assertRaisesRegex(ValueError, "revision"):
                setup.check_xex(xex)

    def test_detected_source_changed_no_partial_copy(self):
        source = self.folder()
        self.assertEqual(self.detect()[0], source)
        (source / "movie.bik").write_bytes(b"54321")
        with self.assertRaisesRegex(ValueError, "verification failed"):
            self.run_setup(game=source)
        self.assertEqual(list(self.assets.iterdir()), [source])

    def test_optional_dlc_independent_and_ambiguous(self):
        source = self.folder()
        self.assertEqual(self.detect("army")[1], "Optional DLC not found")
        bad = self.assets / "bad.zip"
        with ZipFile(bad, "w") as f:
            f.writestr("army-id", b"LIVE-X")
        self.assertIn("failed", self.detect("army")[1])
        self.assertIn("not found", self.detect("gas")[1])
        with self.assertRaises(ValueError):
            self.run_setup("install-dlc", army=bad)
        self.assertFalse((self.assets / "default.xex").exists())
        for i in range(2):
            (self.root / f"gas{i}").write_bytes(self.packs["gas"])
        self.assertIn("Choose one", self.detect("gas")[1])
        self.run_setup(game=source)
        self.run_setup("verify")
        self.assertFalse((self.assets / setup.DLC_DIR).exists())

    def test_explicit_repair_keeps_previous_data(self):
        source = self.folder()
        self.run_setup()
        bad = self.assets / "movie.bik"
        bad.write_bytes(b"other")
        with self.assertRaises(ValueError):
            self.run_setup("verify")
        with self.assertRaisesRegex(ValueError, "Preserving"):
            self.run_setup(game=source)
        self.assertEqual(bad.read_bytes(), b"other")
        self.run_setup("repair", game=source)
        self.assertEqual(bad.read_bytes(), b"12345")
        self.assertEqual(next(self.assets.glob(".hellboy-backup-*/movie.bik")).read_bytes(), b"other")
        bad.unlink()
        self.run_setup()
        self.run_setup("verify")

    def test_cancellation_and_resume(self):
        source = self.folder()
        def cancel(n, message):
            if n > 2:
                raise InterruptedError
        with self.assertRaises(InterruptedError):
            setup.setup(self.args(game=source), cancel)
        self.assertEqual(list(self.assets.iterdir()), [source])
        with patch.object(self.shaders, "warm_shaders", side_effect=InterruptedError):
            with self.assertRaises(InterruptedError):
                self.run_setup(game=source)
        self.assertFalse(self.marker.exists())
        self.assertTrue((self.assets / "movie.bik").exists())
        self.run_setup("shaders")
        self.run_setup("verify")

    def test_zip_in_installed_directory_requires_repair(self):
        self.folder()
        raw = self.root / "source.live"
        raw.write_bytes(self.packs["army"])
        self.run_setup()
        self.run_setup("install-dlc", army=raw)
        package = self.assets / setup.pack_path("army")
        with ZipFile(package, "w") as z:
            z.writestr("army-id", raw.read_bytes())
        with self.assertRaisesRegex(ValueError, "Damaged installed"):
            self.run_setup("verify-dlc", army="installed")
        self.run_setup("verify")
        self.assertEqual(self.detect("army")[0], raw)
        self.run_setup("repair-dlc", army=raw)
        self.assertEqual(package.read_bytes(), raw.read_bytes())
        self.run_setup("verify-dlc", army="installed")

    def test_dlc_assets_preferred_over_root_and_repair_source(self):
        root_copy = self.root / "backup.live"
        root_copy.write_bytes(self.packs["army"])
        dropped = self.assets / "renamed.bin"
        with ZipFile(dropped, "w") as f:
            f.writestr("container", self.packs["army"])
        self.assertEqual(self.detect("army")[0], dropped)
        second = self.assets / "second"
        second.write_bytes(self.packs["army"])
        self.assertIn("Choose one", self.detect("army")[1])
        second.unlink()
        self.run_setup("install-dlc", army=dropped)
        target = self.assets / setup.pack_path("army")
        self.assertEqual(self.detect("army")[0], target)
        target.write_bytes(b"broken")
        self.assertEqual(self.detect("army")[0], dropped)
        with self.assertRaisesRegex(ValueError, "Preserving"):
            self.run_setup("install-dlc", army=dropped)
        self.run_setup("repair-dlc", army=dropped)
        self.assertEqual(target.read_bytes(), self.packs["army"])
        self.assertFalse(self.marker.exists())

    def test_base_never_reads_or_changes_bad_dlc(self):
        self.folder()
        bad = self.assets / setup.pack_path("army")
        bad.parent.mkdir(parents=True)
        bad.write_bytes(b"broken")
        with patch.object(setup, "package", side_effect=AssertionError("DLC checked during base setup")):
            self.assertIsNotNone(self.detect()[0])
            self.run_setup(army="nonexistent")
            receipt = json.loads(self.marker.read_bytes())
            self.assertNotIn("dlc", receipt)
            receipt["dlc"] = ["army", "gas"]
            self.marker.write_text(json.dumps(receipt))
            self.run_setup("verify")
            self.run_setup("repair")
            self.run_setup("shaders")
        self.assertEqual(bad.read_bytes(), b"broken")

    def test_single_selection_dlc_never_touches_base_or_other_pack(self):
        self.marker.write_bytes(b"keep")
        stamp = self.marker.stat().st_mtime_ns
        army = self.assets / "a.dat"
        army.write_bytes(self.packs["army"])
        gas = self.assets / "b.dat"
        gas.write_bytes(self.packs["gas"])
        with patch.object(setup, "manifest", side_effect=AssertionError("base scanned")), \
                patch.object(setup, "check_runtime", side_effect=AssertionError("runtime scanned")):
            self.run_setup("install-dlc", army=army)
            self.assertFalse((self.assets / setup.pack_path("gas")).exists())
            (self.assets / setup.pack_path("army")).write_bytes(b"broken")
            self.run_setup("install-dlc", gas=gas)
            self.run_setup("verify-dlc", gas="installed")
            self.assertEqual((self.assets / setup.pack_path("army")).read_bytes(), b"broken")
            with self.assertRaises(ValueError):
                self.run_setup("verify-dlc", gas=gas)
            with self.assertRaises(ValueError):
                self.run_setup("install-dlc")
            with self.assertRaises(ValueError):
                self.run_setup("repair-dlc", army="installed")
        self.assertFalse(self.warmed)
        self.assertEqual((self.marker.read_bytes(), self.marker.stat().st_mtime_ns), (b"keep", stamp))

    def test_failed_repair_restores_original(self):
        source = self.folder()
        self.run_setup()
        target = self.assets / "movie.bik"
        target.write_bytes(b"other")
        publish = setup.dvd.publish_noreplace
        def reject_stage(src, dest):
            if src.parent.name.startswith(".hellboy-stage-"):
                raise PermissionError("locked")
            publish(src, dest)
        with patch.object(setup.dvd, "publish_noreplace", side_effect=reject_stage):
            with self.assertRaises(PermissionError):
                self.run_setup("repair", game=source)
        self.assertEqual(target.read_bytes(), b"other")
        self.assertFalse(self.marker.exists())
        self.run_setup("repair", game=source)
        self.run_setup("verify")

    def test_stale_receipt_and_runtime(self):
        self.folder()
        self.run_setup()
        self.marker.write_bytes(b"truncated")
        with self.assertRaisesRegex(ValueError, "out of date"):
            self.run_setup("verify")
        self.run_setup()
        self.run_setup("verify")
        (self.game / "dxil.dll").unlink()
        with self.assertRaisesRegex(ValueError, "Missing dxil.dll"):
            self.run_setup("verify")

    def test_lock_and_wrong_build(self):
        with setup.exclusive():
            with self.assertRaisesRegex(ValueError, "Another setup"):
                with setup.exclusive():
                    self.fail()
        (self.game / "Hellboy.dll").write_bytes(b"MZother.exe\0")
        with self.assertRaisesRegex(ValueError, "matching"):
            self.run_setup()

    def test_portable_setup_paths(self):
        payload = self.root / "Windows kit" / "support/payload"
        (payload / "tools").mkdir(parents=True)
        (payload / "setup_backend.py").write_bytes(Path(setup.__file__).read_bytes())
        (payload / "tools/extract_xdvdfs.py").write_bytes(Path(setup.dvd.__file__).read_bytes())
        # A packaged process may be started from an unrelated directory.
        check = """import sys
from pathlib import Path
sys.path.insert(0, sys.argv[1])
import setup_backend as backend
root = Path(sys.argv[2])
assert backend.ASSETS == root / 'assets'
assert backend.BUILD == root / 'game'
assert Path(backend.dvd.__file__) == root / 'support/payload/tools/extract_xdvdfs.py'
with backend.exclusive():
    assert (root / 'support/launcher/.setup.lock').is_file()
"""
        subprocess.run([sys.executable, "-I", "-B", "-c", check, payload, payload.parents[1]],
                       cwd=self.root, check=True)
        self.assertEqual([p.name for p in payload.parents[1].iterdir()], ["support"])

    def test_cli_cancel_is_read_only(self):
        cancel = self.root / "cancel"
        cancel.touch()
        for action in ("detect", "detect-game", "detect-dlc", "prepare", "verify", "repair", "shaders",
                       "verify-dlc", "install-dlc", "repair-dlc"):
            proc = subprocess.run([sys.executable, "-B", setup.__file__, action, "--cancel-file", cancel],
                                  capture_output=True, text=True)
            self.assertEqual(proc.returncode, 2, proc.stderr)
            self.assertTrue(proc.stdout.startswith("Cancelled."))
            self.assertTrue(cancel.exists())


if __name__ == "__main__":
    unittest.main()

