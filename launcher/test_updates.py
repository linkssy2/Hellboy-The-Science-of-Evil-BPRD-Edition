"""Offline release tests with synthetic platform packages and anonymous release responses."""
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

github_feed = check.github
REPO = check.PROJECT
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


SHA = "3" * 40
URL = f"https://gitlab.com/{REPO}/-/raw/{SHA}/{TAG}/{update.PACKAGE}?inline=false"


def release(tag=TAG):
    return {"tag_name": tag, "released_at": "2026-01-01T00:00:00Z", "upcoming_release": False,
            "_links": {"self": f"https://gitlab.com/{REPO}/-/releases/{tag}"},
            "assets": {"links": [{"name": update.PACKAGE, "url": URL}]}}


def pointer(data):
    return (f"version https://git-lfs.github.com/spec/v1\noid sha256:{hashlib.sha256(data).hexdigest()}\n"
            f"size {len(data)}\n").encode()


class ReleaseTests(unittest.TestCase):
    def setUp(self):
        stack = ExitStack()
        self.addCleanup(stack.close)
        work = Path(stack.enter_context(TemporaryDirectory())).resolve()
        self.base, self.stage = work / "Test installation", work / "stage"
        self.stage.mkdir()
        self.data = package("1.2.0", {update.LICENSES + "new.txt": b"new"})
        self.release = release()
        update.extract(io.BytesIO(package("1.1.0", {update.LICENSES + "old.txt": b"old"})), self.base)
        self.identity = self.base / update.IDENTITY
        stack.enter_context(patch.object(check, "RELEASE", self.identity))
        stack.enter_context(patch.object(check, "github", return_value=b"[]"))
        stack.enter_context(patch.object(check, "cooldown", side_effect=lambda host: self.stage / host))
        stack.enter_context(patch.dict(os.environ, RECOMPLAUNCHER="0"))
        stack.enter_context(patch.object(setup_backend, "ROOT", self.base))

    def github_release(self, tag=TAG):
        name = check.package_names(tag)[0]
        base = f"https://github.com/{check.GITHUB}/releases"
        return dict(tag_name=tag, html_url=f"{base}/tag/{tag}", draft=False, prerelease=False,
                    published_at="2025-01-01T00:00:00Z", assets=[dict(name=name, size=len(self.data),
                    digest="sha256:" + hashlib.sha256(self.data).hexdigest(), state="uploaded",
                    browser_download_url=f"{base}/download/{tag}/{name}")])

    def test_both_hosts_and_backoff(self):
        requests = []
        unavailable = set()
        github = "api.github.com"
        gitlab = "gitlab.com"

        def connect(host, timeout):
            self.assertLessEqual(timeout, 8)
            from unittest.mock import Mock
            client = Mock()

            def request(method, path, headers):
                self.assertEqual(method, "GET")
                self.assertNotIn("Authorization", headers)
                requests.append(host)
                if host in unavailable:
                    raise TimeoutError
                if host == github:
                    self.assertEqual(path, f"/repos/{check.GITHUB}/releases?per_page=30")
                    data = json.dumps([self.github_release()]).encode()
                else:
                    self.assertEqual(host, gitlab)
                    data = (json.dumps([self.release]).encode() if "/releases?" in path else pointer(self.data))
                reply = client.getresponse.return_value
                reply.status = 200
                reply.read.return_value = data
            client.request.side_effect = request
            return client

        with patch.object(check, "github", github_feed), patch.object(check, "HTTPSConnection", side_effect=connect):
            with patch.dict(os.environ, RECOMPLAUNCHER="1"):
                self.assertIn("RecompLauncher", check.check())
                self.assertEqual(requests, [])
            unavailable.update((github, gitlab))
            self.assertEqual(check.check(), check.UNAVAILABLE)
            self.assertCountEqual(requests, [github, gitlab])
            unavailable.remove(gitlab)
            self.assertEqual(check.check(), "update|" + TAG + "|GitHub unavailable.")
            unavailable.clear()
            unavailable.add(gitlab)
            self.assertEqual(check.check(), "update|" + TAG + "|GitLab unavailable.")
            unavailable.clear()
            self.assertEqual(check.check(), "update|" + TAG)
            with patch.object(check, "HTTPSConnection") as client:
                reply = client.return_value.getresponse.return_value
                reply.status, reply.getheader.return_value = 429, "60"
                with self.assertRaises(check.HTTPException):
                    github_feed()
            requests.clear()
            self.assertEqual(check.check(), "update|" + TAG + "|GitHub unavailable.")
            self.assertNotIn(github, requests)
            with patch.object(check.time, "time", return_value=check.time.time() + 65):
                self.assertEqual(check.check(), "update|" + TAG)

    def test_version_selection_and_conflicts(self):
        def gitlab(path, limit):
            return json.dumps([self.release]).encode() if "/releases?" in path else pointer(self.data)

        with patch.object(check, "gitlab", side_effect=gitlab):
            for tag in ("v1.1.1", "v1.10.0"):
                rows = [self.github_release(tag), dict(self.github_release("v9.0"), draft=True),
                        dict(self.github_release("v8.0"), prerelease=True),
                        dict(self.github_release("v7.0"), published_at="2999-01-01T00:00:00Z"),
                        dict(self.github_release("v6.0"), html_url="https://example.org/")]
                for order in (rows, rows[::-1]):
                    check.github.return_value = json.dumps(order).encode()
                    got = check.latest_release(REPO)
                    self.assertEqual(got["tag_name"], TAG if tag == "v1.1.1" else tag)
                    self.assertNotIn("mirror", got["item"])
            for field, value in (("digest", "sha256:" + "f" * 64), ("size", 1)):
                row = self.github_release()
                row["assets"][0][field] = value
                check.github.return_value = json.dumps([row]).encode()
                with self.assertRaisesRegex(ValueError, "Conflicting"):
                    check.latest_release(REPO)

    def test_interrupted_transfer_and_corruption(self):
        check.github.return_value = json.dumps([self.github_release()]).encode()
        with patch.object(check, "gitlab", side_effect=[json.dumps([self.release]).encode(), pointer(self.data)]):
            item = check.latest_release(REPO)["item"]
        urls = [item["url"], item["mirror"]]

        def stream(data):
            reply = io.BytesIO(data)
            reply.status, reply.length = 200, len(self.data)
            return reply

        for index, (first, second) in enumerate((urls, urls[::-1])):
            target = self.stage / f"update{index}"
            with patch.object(update, "HTTPSConnection") as cdn:
                cdn.return_value.getresponse.side_effect = [stream(self.data[:7]), stream(self.data)]
                update.download(REPO, TAG, dict(item, url=first, mirror=second), target)
                self.assertEqual(target.read_bytes(), self.data)
                self.assertEqual([call.args[0] for call in cdn.call_args_list],
                                 [update.urlsplit(url).netloc for url in (first, second)])
            for data in (self.data[:7], b"!" * len(self.data)):
                selection = dict(item, url=first, mirror=second)
                if len(data) < len(self.data):
                    del selection["mirror"]
                failed = self.stage / "failed"
                with patch.object(update, "HTTPSConnection") as cdn:
                    cdn.return_value.getresponse.return_value = stream(data)
                    with self.assertRaises(ValueError):
                        update.download(REPO, TAG, selection, failed)
                    self.assertEqual(cdn.call_count, 1)
                    self.assertFalse(failed.exists())

    def test_github_asset_and_redirect(self):
        row = self.github_release()
        asset = row["assets"][0]
        for wrong in (dict(asset, digest=None), dict(asset, browser_download_url="https://example.org/bad"),
                      dict(asset, size=-1), dict(asset, state="open")):
            self.assertIsNone(check.github_asset(TAG, wrong))
        item = check.github_asset(TAG, asset)
        with patch.object(update, "HTTPSConnection") as cdn:
            from unittest.mock import Mock
            redirect = Mock(status=302)
            redirect.getheader.return_value = "https://example.org/file"
            cdn.return_value.getresponse.return_value = redirect
            with self.assertRaises(ValueError):
                update.download(REPO, TAG, item, self.stage / "untrusted")
            self.assertEqual(cdn.call_count, 1)
            redirect.getheader.return_value = "https://release-assets.githubusercontent.com/file?sig=abc"
            reply = io.BytesIO(self.data)
            reply.status, reply.length = 200, len(self.data)
            cdn.return_value.getresponse.side_effect = [redirect, reply]
            target = self.stage / "trusted"
            update.download(REPO, TAG, item, target)
            self.assertEqual(target.read_bytes(), self.data)
            self.assertEqual(cdn.return_value.request.call_args.args[1], "/file?sig=abc")

    def test_versioned_appimage_and_legacy_archive(self):
        name = "Hellboy-BPRD-1.2.0-Linux-x86_64.AppImage"
        link = dict(name=name, url=URL.replace(update.PACKAGE, name))
        row = release()
        row["assets"]["links"].append(link)
        with patch.object(check, "APPIMAGE", True), patch.object(check, "HTTPSConnection") as web:
            web.return_value.getresponse.return_value.status = 200
            check.github.return_value = json.dumps([self.github_release()]).encode()
            with patch.object(check, "gitlab", side_effect=[json.dumps([row]).encode(), pointer(self.data)]) as gl:
                message = check.check()
                self.assertIn(f"{TAG}%2F{name}/raw", gl.call_args.args[0])
                self.assertIn(name, message)
                self.assertEqual(message.count("https://"), 1)
                self.assertIn("https://github.com/", message)
                self.assertEqual(web.call_count, 1)
            with patch.object(check, "gitlab", side_effect=[json.dumps([row]).encode(), pointer(self.data)]):
                check.github.side_effect = TimeoutError
                self.assertIn("https://gitlab.com/", check.check())
            with patch.object(check, "gitlab", return_value=json.dumps([release()]).encode()):
                self.assertIsNone(check.candidate("GitLab"))

    def test_appimage_leaves_payload_untouched(self):
        with patch.object(update, "APPIMAGE", True), patch.object(update, "latest_release") as fetch:
            with self.assertRaisesRegex(ValueError, "replace the AppImage"):
                update.install(self.base, TAG, 1)
            fetch.assert_not_called()

    def test_manual_page_fallback(self):
        check.github.return_value = json.dumps([self.github_release()]).encode()
        with patch.object(check, "gitlab", side_effect=[json.dumps([self.release]).encode(), pointer(self.data)]):
            release_info = check.latest_release(REPO)
        with patch.object(check, "HTTPSConnection") as network:
            reply = network.return_value.getresponse.return_value
            reply.status = 200
            network.return_value.getresponse.side_effect = [TimeoutError, reply]
            result = check.manual_update(release_info)
            self.assertIn(release_info["alternate"], result)
            self.assertEqual(network.call_count, 2)
            self.assertEqual(network.return_value.request.call_args.args[0], "HEAD")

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
        rows = [self.release, dict(release("v4.0"), draft=True),
                dict(release("v3.0"), prerelease=True), dict(release("v3.1"), upcoming_release=True),
                dict(release("v3.2"), released_at="2999-01-01T00:00:00Z"),
                dict(release("v3.3"), _links={"self": "https://example.org/"}), release("v4.0-rc")]
        with patch.object(check, "HTTPSConnection") as api:
            response = api.return_value.getresponse.return_value
            response.status = 200
            response.read.side_effect = [json.dumps(rows).encode(), pointer(self.data), pointer(self.data)]
            self.assertEqual(check.check(), "update|" + TAG)
            self.assertEqual(api.call_args.args[0], "gitlab.com")
            calls = api.return_value.request.call_args_list
            self.assertEqual(calls[0].args[1], check.API + "/releases?per_page=30")
            self.assertEqual(calls[1].args[1],
                             f"{check.API}/repository/files/{TAG}%2F{update.PACKAGE}/raw?ref={SHA}&lfs=false")
            item = check.install_asset(self.release)
        blob = self.stage / update.PACKAGE
        with patch.object(update, "HTTPSConnection") as client:
            stream = io.BytesIO(self.data)
            stream.status, stream.length = 200, len(self.data)
            client.return_value.getresponse.return_value = stream
            update.download(REPO, TAG, item, blob)
            self.assertEqual(client.call_args.args[0], "gitlab.com")
            self.assertEqual(client.return_value.request.call_args.args[1], URL.removeprefix("https://gitlab.com"))
        self.assertEqual(blob.read_bytes(), self.data)

    def test_invalid_asset_or_downgrade(self):
        with patch.object(check, "HTTPSConnection") as network:
            for url in (URL.replace("https:", "http:"), URL.replace(REPO, "other/project"),
                        URL.replace(SHA, "main"), URL.replace(TAG, "v1.3"), URL + "&x", None):
                with patch.dict(self.release["assets"]["links"][0], url=url):
                    self.assertIsNone(check.install_asset(self.release))
            repeated = self.release["assets"]["links"] * 2
            self.assertIsNone(check.install_asset(dict(self.release, assets={"links": repeated})))
            with self.assertRaises(ValueError):
                check.latest_release("other/project")
            network.assert_not_called()
        for bad in (b"", b"<html>not a pointer</html>", pointer(self.data).replace(b"sha256:", b"sha1:"),
                    pointer(self.data).split(b"size ")[0] + b"size 2147483649\n"):
            with patch.object(check, "gitlab", return_value=bad):
                self.assertIsNone(check.install_asset(self.release))
        with patch.object(check, "gitlab", return_value=json.dumps([release("v1.0")]).encode()):
            self.assertIn("up to date", check.check())
        with self.assertRaises(ValueError):
            update.install(self.base, "v1.0", 1)

    def test_bad_digest_and_redirect(self):
        with patch.object(check, "gitlab", return_value=pointer(self.data)):
            item = check.install_asset(self.release)
        for status in (301, 302, 307, 200):
            with patch.object(update, "HTTPSConnection") as client, self.assertRaises(ValueError):
                reply = client.return_value.getresponse.return_value
                reply.status, reply.length = status, len(self.data)
                reply.read.side_effect = (b"X" * len(self.data), b"")
                update.download(REPO, TAG, item, self.stage / "test.zip")
            self.assertEqual(client.call_count, 1)

    def test_update_and_recheck(self):
        def finish(root, stage, pid, changes):
            self.assertEqual(pid, 42)
            with update.exclusive(root):
                update.commit(root, stage, changes)

        rows = json.dumps([self.release]).encode()
        with patch.object(check, "gitlab", side_effect=[rows, pointer(self.data), rows, pointer(self.data), rows]), \
                patch.object(update, "HTTPSConnection") as client, patch.object(update, "handoff", side_effect=finish):
            stream = io.BytesIO(self.data)
            stream.status, stream.length = 200, len(self.data)
            client.return_value.getresponse.return_value = stream
            self.assertEqual(check.check(), "update|" + TAG)
            update.install(self.base, TAG, 42)
            self.assertIn("up to date", check.check())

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
        with patch.object(check, "gitlab", side_effect=[json.dumps([self.release]).encode(), pointer(self.data)]), patch.object(check, "manual_update", return_value="Manual"):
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
        with patch.object(check, "gitlab", side_effect=[json.dumps([self.release]).encode(), pointer(data)] * 2), \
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

        with patch.object(check, "gitlab", side_effect=[json.dumps([self.release]).encode(), pointer(self.data)] * 2), \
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
