"""Offline release tests with synthetic platform packages and GitHub responses."""
from contextlib import ExitStack
import hashlib
import io
import json
import os
from pathlib import Path
import tarfile
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch
from zipfile import ZipFile

import check_updates as check
import install_update as update
import setup_backend

REPO = "example/Hellboy"
TAG = "v1.2.0"


def package(version, extra=None, zip_prefix=update.PACKAGE.removesuffix(".zip") + "/"):
    data = {name: b"same" for name in sorted(update.REQUIRED)}
    data[update.IDENTITY] = json.dumps({"repo": REPO, "version": version}).encode()
    data[update.HOST] = version.encode()
    data.update(extra or {})
    data[update.SUMS] = "".join(f"{hashlib.sha256(raw).hexdigest()}  {n}\n" for n, raw in data.items()).encode()
    stream = io.BytesIO()
    if update.WINDOWS:
        with ZipFile(stream, "w") as archive:
            for name, raw in data.items():
                archive.writestr(zip_prefix + name, raw)
    else:
        with tarfile.open(fileobj=stream, mode="w:gz") as archive:
            for name, raw in data.items():
                entry = tarfile.TarInfo(update.PACKAGE.removesuffix(".tar.gz") + "/" + name)
                entry.mode = 0o755 if name in update.PROGRAMS else 0o644
                entry.size = len(raw)
                archive.addfile(entry, io.BytesIO(raw))
    return stream.getvalue()


def release(data):
    return {"draft": False, "prerelease": False, "published_at": "2026-01-01", "tag_name": TAG,
            "assets": [{"name": update.PACKAGE, "state": "uploaded", "size": len(data),
                        "digest": "sha256:" + hashlib.sha256(data).hexdigest()}]}


class ReleaseTests(unittest.TestCase):
    def setUp(self):
        stack = ExitStack()
        self.addCleanup(stack.close)
        work = Path(stack.enter_context(TemporaryDirectory())).resolve()
        self.base, self.stage = work / "Test installation", work / "stage"
        self.stage.mkdir()
        self.data = package("1.2.0", {update.LICENSES + "new.txt": b"new"})
        self.release = release(self.data)
        update.extract(io.BytesIO(package("1.1.0", {update.LICENSES + "old.txt": b"old"})), self.base)
        self.identity = self.base / update.IDENTITY
        stack.enter_context(patch.object(check, "RELEASE", self.identity))
        stack.enter_context(patch.dict(os.environ, RECOMPLAUNCHER="0"))
        stack.enter_context(patch.object(setup_backend, "ROOT", self.base))

    def test_offline_and_managed(self):
        with patch.object(check, "HTTPSConnection") as network:
            self.identity.write_text('{"repo":null,"version":null}')
            self.assertEqual(check.check(), check.OFFLINE)
            self.identity.unlink()
            self.assertEqual(check.check(), check.OFFLINE)
            self.identity.write_text('{"repo":"example/game","version":"1.0"}')
            os.environ["RECOMPLAUNCHER"] = "1"
            self.assertIn("RecompLauncher", check.check())
            network.assert_not_called()

    def test_check_and_download(self):
        rows = [self.release, dict(self.release, draft=True, tag_name="v4.0"),
                dict(self.release, prerelease=True, tag_name="v3.0")]
        with patch.object(check, "HTTPSConnection") as api:
            response = api.return_value.getresponse.return_value
            response.status = 200
            response.read.return_value = json.dumps(rows).encode()
            self.assertEqual(check.check(), "update|" + TAG)
            self.assertEqual(api.call_args.args[0], "api.github.com")
            self.assertEqual(api.return_value.request.call_args.args[1], f"/repos/{REPO}/releases?per_page=100")
        blob = self.stage / update.PACKAGE
        with patch.object(update, "HTTPSConnection") as cdn:
            redirect, stream = unittest.mock.Mock(), io.BytesIO(self.data)
            redirect.status, stream.status, stream.length = 302, 200, len(self.data)
            redirect.getheader.return_value = "https://release-assets.githubusercontent.com/test"
            cdn.return_value.getresponse.side_effect = (redirect, stream)
            update.download(REPO, TAG, self.release["assets"][0], blob)
            self.assertEqual(cdn.call_args.args[0], "release-assets.githubusercontent.com")
        self.assertEqual(blob.read_bytes(), self.data)

    def test_invalid_asset_or_downgrade(self):
        for changes in ({"digest": None}, {"size": -1}, {"name": "other.zip"}, {"state": "pending"}):
            with patch.dict(self.release["assets"][0], changes):
                self.assertIsNone(check.install_asset(self.release))
        with patch.object(check, "latest_release", return_value=dict(self.release, tag_name="v1.0")):
            self.assertIn("up to date", check.check())
        with self.assertRaises(ValueError):
            update.install(self.base, "v1.0", 1)

    def test_bad_digest_and_redirect(self):
        for bad in ("http://github.com/download", "https://example.org/download", None):
            with patch.object(update, "HTTPSConnection") as cdn, self.assertRaises(ValueError):
                reply = cdn.return_value.getresponse.return_value
                if bad:
                    reply.status = 302
                    reply.getheader.return_value = bad
                else:
                    reply.status, reply.length = 200, len(self.data)
                    reply.read.side_effect = (b"X" * len(self.data), b"")
                update.download(REPO, TAG, self.release["assets"][0], self.stage / "test.zip")

    def test_scope_and_preservation(self):
        protected = ("out/launcher/preferences.ini", "support/launcher/preferences.ini",
                     "assets/default.xex", "assets/dlc-packages/4B4E07D3/00000002/test",
                     *(update.GAME + file for file in ("hdd/profile.bin", "settings.toml", "cache/pipelines.bin",
                                                        "Hellboy.dll", "Hellboy.so", "compiler/work/Hellboy/built.txt")))
        for name in protected:
            self.assertFalse(update.owned(name))
            path = self.base / name
            path.parent.mkdir(exist_ok=True, parents=True)
            path.write_bytes(b"private")
        (self.base / update.READY).write_bytes(b"ready")
        new = self.stage / "new"
        update.extract(io.BytesIO(self.data), new)
        update.commit(self.base, self.stage, update.plan(self.base, new))
        self.assertEqual(check.release_info(self.identity)[2], (1, 2, 0))
        self.assertFalse((self.base / update.READY).exists())
        self.assertFalse((self.base / update.LICENSES / "old.txt").exists())
        if not update.WINDOWS:
            self.assertTrue(os.access(self.base / update.HOST, os.X_OK))
        for name in protected:
            self.assertEqual((self.base / name).read_bytes(), b"private")
        for name, expected in update.inventory(self.base)[0].items():
            self.assertEqual(update.digest(self.base / name), expected)

    def test_invalid_paths(self):
        for i, n in enumerate(("../test", update.LICENSES + "../escape", "game/hdd/save", "game/settings.toml",
                               update.LICENSES + "NUL", update.LICENSES + "test:other", update.LICENSES + "Name.",
                               update.PAYLOAD + "prefs.ini")):
            with self.assertRaises(ValueError):
                update.extract(io.BytesIO(package("1.2.0", {n: b"x"})), self.stage / str(i))

    def test_release_layout(self):
        self.assertEqual(self.identity, self.base / "support/payload/release.json")
        play = "Play Hellboy.exe" if update.WINDOWS else "Play Hellboy.sh"
        self.assertEqual({p.name for p in self.base.iterdir()},
                         {update.LAUNCHER, play, "assets", "game", "support", "recomplauncher.json"})
        for name in (update.HOST, "support/SHA256SUMS",
                     "support/payload/tools/extract_xdvdfs.py", "support/Read me.md"):
            self.assertTrue((self.base / name).is_file(), name)
        if update.WINDOWS:
            self.assertTrue((self.base / "support/payload/python/python.exe").is_file())
            for name in ("Cathedral.png", "RightHand.cur"):
                self.assertTrue((self.base / update.PAYLOAD / name).is_file())
            for prefix in ("", "Other/"):
                with self.assertRaises(ValueError):
                    update.extract(io.BytesIO(package("1.2.0", zip_prefix=prefix)), self.stage / "wrong")
        else:
            for name in (update.LAUNCHER, play, "support/payload/recomplauncher.sh"):
                self.assertTrue(os.access(self.base / name, os.X_OK), name)
        for name in ("licenses/extra.txt", "out/build/release/Hellboy.exe", "tools/extract_xdvdfs.py",
                     "launcher/release.json", "linux/frontend.py", "support/launcher/.setup.lock"):
            self.assertFalse(update.owned(name), name)
        with patch.object(check, "latest_release", return_value=self.release):
            (self.base / update.SUMS).rename(self.base / "SHA256SUMS")
            self.assertNotIn("update|", check.check())

    def test_launcher_only_keeps_preparation(self):
        new = self.stage / "new"
        (self.base / update.READY).write_bytes(b"ready")
        play = "Play Hellboy.exe" if update.WINDOWS else "Play Hellboy.sh"
        changes = {update.HOST: b"1.1.0", update.LAUNCHER: b"new launcher", play: b"new play"}
        if update.WINDOWS:
            changes.update({update.PAYLOAD + "Cathedral.png": b"new artwork", update.PAYLOAD + "RightHand.cur": b"new cursor"})
        data = package("1.2.0", changes)
        update.extract(io.BytesIO(data), new)
        update.commit(self.base, self.stage, update.plan(self.base, new))
        self.assertEqual((self.base / update.READY).read_bytes(), b"ready")
        for name, expected in changes.items():
            self.assertEqual((self.base / name).read_bytes(), expected)
        if not update.WINDOWS:
            self.assertTrue(os.access(self.base / play, os.X_OK))

    def test_version_mismatch(self):
        data = package("1.3.0")
        with patch.object(update, "latest_release", return_value=release(data)), \
                patch.object(update, "download", side_effect=lambda r, t, i, path: path.write_bytes(data)), \
                self.assertRaisesRegex(ValueError, "Wrong game or version"):
            update.install(self.base, TAG, 1)
        self.assertEqual(check.release_info(self.identity)[2], (1, 1, 0))
        self.assertFalse(list(self.base.glob(".hellboy-update-*")))

    def test_busy_then_install(self):
        def finish(root, stage, pid, changes):
            self.assertEqual(pid, 42)
            with update.exclusive(root):
                update.commit(root, stage, changes)

        with patch.object(update, "latest_release", return_value=self.release), \
                patch.object(update, "download", side_effect=lambda r, t, i, path: path.write_bytes(self.data)), \
                patch.object(update, "handoff", side_effect=finish) as handoff:
            with setup_backend.exclusive(), self.assertRaisesRegex(ValueError, "Another setup"):
                update.install(self.base, TAG, 42)
            self.assertFalse(list(self.base.glob(".hellboy-update-*")))
            self.assertEqual(check.release_info(self.identity)[2], (1, 1, 0))
            update.install(self.base, TAG, 42)
            self.assertEqual(handoff.call_count, int(update.WINDOWS))
            self.assertEqual(check.release_info(self.identity)[2], (1, 2, 0))

    def test_conflict_and_rollback(self):
        new = self.stage / "new"
        update.extract(io.BytesIO(self.data), new)
        prior = {p: p.read_bytes() for p in self.base.rglob("*") if p.is_file()}
        changes = update.plan(self.base, new)
        (new / update.IDENTITY).write_bytes(b"changed")
        with self.assertRaises(ValueError):
            update.commit(self.base, self.stage, changes)
        # Force a late failure after replacing the executable and identity.
        update.extract(io.BytesIO(self.data), self.stage / "copy")
        (new / update.IDENTITY).write_bytes((self.stage / "copy" / update.IDENTITY).read_bytes())
        replace = Path.replace
        def fail_final_file(src, dst):
            if src == new / update.SUMS:
                raise PermissionError("locked")
            return replace(src, dst)
        with patch.object(Path, "replace", fail_final_file), self.assertRaises(PermissionError):
            update.commit(self.base, self.stage, changes)
        self.assertEqual(prior, {p: p.read_bytes() for p in self.base.rglob("*") if p.is_file()})
        (self.base / update.HOST).write_bytes(b"locally modified")
        with self.assertRaisesRegex(ValueError, "local edits"):
            update.plan(self.base, self.stage / "copy")


if __name__ == "__main__":
    unittest.main()
