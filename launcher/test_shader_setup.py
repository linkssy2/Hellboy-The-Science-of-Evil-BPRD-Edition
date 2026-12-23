"""Exercise the release shader-only command in a disposable directory."""
import os
from pathlib import Path
import shutil
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

from setup_backend import ASSETS, BUILD, RUNTIME
import shader_setup as shader


class ShaderTests(unittest.TestCase):
    def test_receipt_failure_rolls_back(self):
        folder = Path(self.enterContext(TemporaryDirectory())).resolve()
        stage = folder / "stage"
        stage.mkdir()
        files = ["shaders.bin", shader.RECEIPT]
        for name in files:
            (folder / name).write_bytes(b"original")
            (stage / name).write_bytes(b"replacement")
        old = {name: shader._fingerprint(folder / name) for name in files}
        replace = Path.replace

        def locked(path, target):
            if path.name == shader.RECEIPT:
                raise PermissionError("Locked receipt")
            return replace(path, target)

        with patch.object(Path, "replace", locked), self.assertRaises(PermissionError):
            shader._publish(folder, stage, old, files)
        for name in files:
            self.assertEqual((folder / name).read_bytes(), b"original")

    @unittest.skipUnless(os.name == "nt" and all((BUILD / n).is_file() for n in RUNTIME)
                         and all((ASSETS / n).is_file() for n in shader.SOURCES),
                         "Requires Windows release and verified local game materials")
    def test_local_shader_compilation(self):
        build = Path(self.enterContext(TemporaryDirectory())).resolve()
        for name in RUNTIME:
            shutil.copyfile(BUILD / name, build / name)
        cache = build / "cache"

        def snapshot():
            return {p.name: (p.stat().st_mtime_ns, shader._fingerprint(p)) for p in cache.iterdir()}

        def cancel(percent, message):
            if percent >= 82:
                raise InterruptedError

        def prepare():
            shader.warm_shaders(ASSETS, build, lambda *_: None)
            self.assertTrue(shader.verify_shaders(ASSETS, build))

        prepare()
        previous = snapshot()
        prepare()
        self.assertEqual(previous, snapshot())
        with self.assertRaises(InterruptedError):
            shader.warm_shaders(ASSETS, build, cancel)
        self.assertEqual(previous, snapshot())
        self.assertFalse(list(build.glob(".hellboy-shaders-*")))
        self.assertFalse((build / "settings.toml").exists())

        dxil = cache / "shaders.bin"
        with dxil.open("ab") as f:
            f.write(b"runtime append")
        self.assertTrue(shader.shaders_ready(ASSETS, build))
        with dxil.open("r+b") as f:
            f.truncate(previous[dxil.name][1][0] - 1)
        self.assertFalse(shader.shaders_ready(ASSETS, build))
        prepare()


if __name__ == "__main__":
    unittest.main()
