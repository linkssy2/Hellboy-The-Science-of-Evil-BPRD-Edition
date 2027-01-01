"""Build a self-contained Windows kit. Only Install creates Hellboy.dll from the user's disc."""
import argparse
import hashlib
import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
import tomllib
from zipfile import ZipFile, ZIP_DEFLATED

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "launcher"))
from check_updates import PACKAGE, release_info
from install_update import owned
BUILD = ROOT / "out/build/release"
GAME = "game/"
PAYLOAD = "support/payload/"
PYTHON = PAYLOAD + "python/"
NAME = PACKAGE.removesuffix(".zip")
PROGRAMS = Path("C:/Program Files (x86)")
VC = PROGRAMS / "Microsoft Visual Studio/2022/BuildTools/VC/Redist/MSVC"
CRT = ("msvcp140.dll", "vcruntime140.dll", "vcruntime140_1.dll", "msvcp140_atomic_wait.dll")
COMPILER = ("clang.exe", "lld-link.exe", "xex_recomp.exe", "Hellboy.lib", "LLVM-LICENSE.txt",
            "include/cpu/ppc_context.h", "include/cpu/ppc_ops.h", "include/cpu/ppc_vmx.h",
            *("include/freestanding/" + name for name in ("cmath", "csetjmp", "cstdint", "cstring",
                                                         "limits", "type_traits")))
BINARIES = ("Hellboy.exe", "dxcompiler.dll", "dxil.dll", "avcodec-62.dll", "avutil-60.dll",
            "swresample-6.dll")
PY_MODULES = ("_bz2.pyd", "_ctypes.pyd", "_hashlib.pyd", "_lzma.pyd", "_socket.pyd", "_ssl.pyd",
              "libcrypto-3.dll", "libffi-8.dll", "libssl-3.dll", "zlib1.dll", "pyexpat.pyd", "select.pyd",
              "unicodedata.pyd")
PY_PACKAGES = ("collections", "concurrent", "ctypes", "email", "encodings", "html", "http",
               "importlib", "json", "logging", "re", "tomllib", "urllib", "xml", "zipfile")


def python_files(base):
    if (base / "python312._pth").read_text("ascii").splitlines() != ["DLLs", "Lib", "."]:
        raise ValueError("Expected the isolated Python 3.12 setup interpreter.")
    for name in ("LICENSE.txt", "python.exe", "python3.dll", "python312.dll", "python312._pth",
                 "vcruntime140.dll", "vcruntime140_1.dll"):
        yield PYTHON + name, base / name
    for name in PY_MODULES:
        yield PYTHON + "DLLs/" + name, base / "DLLs" / name
    for path in sorted((base / "Lib").rglob("*.py")):
        name = path.relative_to(base)
        if len(name.parts) == 2 or name.parts[1] in PY_PACKAGES:
            yield PYTHON + name.as_posix(), path


def notices():
    for name in ("LICENSE", "THIRD_PARTY.txt"):
        yield "XEXRecomp/" + name, ROOT / "sdk" / name
    for name in ("assets/fonts/OFL.txt", "assets/gamerpics/README.md", "assets/keys/LICENSE.txt",
                 "third_party/stb/LICENSE.txt", "third_party/nlohmann/LICENSE.MIT"):
        yield "RexLiveless/" + name, ROOT / "third_party/rexliveless" / name
    shared = BUILD / "_deps"
    for name in ("imgui-src/LICENSE.txt", "sdl3-src/LICENSE.txt", "vulkan_headers-src/LICENSE.md",
                 "vulkan_headers-src/LICENSES/Apache-2.0.txt", "vulkan_headers-src/LICENSES/MIT.txt"):
        yield name, shared / name
    tools = shared
    yield "tomlplusplus/LICENSE", tools / "tomlplusplus-src/LICENSE"
    for name in ("LICENSE-LLVM.txt", "LICENSE-MIT.txt", "LICENSE-MS.txt"):
        yield "DXC/" + name, tools / "dxc-src" / name
    for name in ("sdk_license.rtf", "sdk_third_party_notices.rtf"):
        yield "Windows-SDK/" + name, PROGRAMS / "Windows Kits/10/Licenses/10.0.26100.0" / name


def inputs(python, redist):
    if not release_info(ROOT / "launcher/release.json"):
        raise ValueError("Set the release repository and version before packaging.")
    for name in ("Hellboy Launcher.exe", "Play Hellboy.exe"):
        yield name, ROOT / "out/launcher/portable" / name
    yield "recomplauncher.json", ROOT / "recomplauncher.json"
    for name in ("setup_backend.py", "shader_setup.py", "portable_build.py", "check_updates.py",
                 "install_update.py", "release.json", "files.sha256", "Cathedral.png", "RightHand.cur"):
        yield PAYLOAD + name, ROOT / "launcher" / name
    yield "assets/SETUP.txt", ROOT / "launcher/SETUP.txt"
    yield "support/Read me.md", ROOT / "launcher/PORTABLE.md"
    yield PAYLOAD + "windows-defaults.txt", ROOT / "config/windows-defaults.txt"
    yield PAYLOAD + "tools/extract_xdvdfs.py", ROOT / "tools/extract_xdvdfs.py"
    yield from python_files(python)
    for name, source in notices():
        yield "support/licenses/" + name, source
    for name in (*BINARIES, "FFmpeg-LICENSE.txt"):
        yield GAME + name, BUILD / name
    for name in CRT:
        yield GAME + name, redist / name
        yield GAME + "compiler/" + name, redist / name
    compiler = BUILD / "compiler"
    for name in COMPILER:
        yield GAME + "compiler/" + name, compiler / name
    config = tomllib.loads((ROOT / "config/game.toml").read_text("utf-8"))
    if config["xex"]["library"] != "Hellboy.dll" or config["xex"]["partitions"] != 64:
        raise ValueError("Review the portable compiler flags for this configuration.")
    for name in ("game.toml", *config["includes"], "game.overrides"):
        if name != Path(name).name or name not in ("game.overrides", "game.toml", "audio.toml",
                                                   "resources.toml", "graphics.toml"):
            raise ValueError(f"Review compiler configuration {name}")
        src = ROOT / "generated/game/overrides.txt" if name == "game.overrides" else ROOT / "config" / name
        dest = compiler / "config" / name
        if src.read_bytes() != dest.read_bytes():
            raise ValueError(f"Rebuild the compiler kit for {name}.")
        yield GAME + "compiler/config/" + name, dest


def package(target, python, redist):
    target.parent.mkdir(parents=True, exist_ok=True)
    if target.suffix.lower() != ".zip":
        raise ValueError("Specify an output ZIP file.")
    hooks = tomllib.loads((ROOT / "config/game.toml").read_text("utf-8"))["hook"]
    checksums = {}
    recipe = {}
    with TemporaryDirectory(dir=target.parent) as tmp:
        staged = Path(tmp) / target.name
        with ZipFile(staged, "w", ZIP_DEFLATED, compresslevel=3) as archive:
            for name, source in inputs(python, redist):
                if source.resolve() != source or not source.is_file():
                    raise ValueError(f"Missing or redirected input {source}")
                if name.casefold() in checksums or not owned(name):
                    raise ValueError(f"Duplicate or invalid package path {name}")
                data = source.read_bytes()
                if name == "recomplauncher.json":
                    data = data.replace(b"{install}/out/build/release/", b"{install}/game/")
                    manager = json.loads(data)
                    version = release_info(ROOT / "launcher/release.json")[1]
                    programs = ["Play Hellboy.exe", f"Hellboy-BPRD-{version}-Linux-x86_64.AppImage",
                                "support/payload/recomplauncher.sh"]
                    if ("repo" in manager or b"{install}/out/" in data
                            or "{install}/game/Hellboy.exe" not in manager["prepare"]["done"]
                            or any(manager[key]["program"] != programs for key in ("start", "prepare"))):
                        raise ValueError("Unexpected RecompLauncher layout.")
                if name in ("Hellboy Launcher.exe", "Play Hellboy.exe"):
                    if (r"support\payload".encode("utf-16-le") not in data
                            or (b"RecompLauncher" in data) != (name == "Play Hellboy.exe")
                            or b"HellboyLauncher.Cathedral" in data or b"HellboyLauncher.RightHand" in data):
                        raise ValueError("Rebuild both executables with tools/build_launcher.ps1 -Portable.")
                if (not data and not name.endswith(".py")) or (name.endswith((".exe", ".dll", ".pyd")) and not data.startswith(b"MZ")):
                    raise ValueError(f"Invalid package input {source}")
                if name == GAME + "Hellboy.exe" and b"Hellboy shader preparation v1" not in data:
                    raise ValueError("Rebuild Hellboy.exe with shader preparation enabled.")
                if name in (GAME + "Hellboy.exe", GAME + "compiler/Hellboy.lib"):
                    if any(hook["call"].encode() not in data for hook in hooks):
                        raise ValueError("Rebuild the Hellboy host and compiler kit for the latest hooks.")
                    if any(path.encode(encoding) in data for path in (str(ROOT), ROOT.as_posix())
                           for encoding in ("utf8", "utf-16-le")):
                        raise ValueError(f"Remove local build paths from {name}.")
                sha = hashlib.sha256(data).hexdigest()
                if name.startswith(GAME) and not name.endswith(".txt"):
                    recipe[name.removeprefix(GAME)] = sha
                checksums[name.casefold()] = f"{sha}  {name}\n"
                archive.writestr(f"{NAME}/{name}", data)
            manifest = json.dumps(recipe, sort_keys=True, indent=2).encode()
            name = PAYLOAD + "portable.json"
            archive.writestr(f"{NAME}/{name}", manifest)
            checksums[name] = f"{hashlib.sha256(manifest).hexdigest()}  {name}\n"
            archive.writestr(f"{NAME}/support/SHA256SUMS", "".join(checksums.values()).encode())
        with ZipFile(staged) as archive:
            if archive.testzip() or len(archive.namelist()) != len(checksums) + 1:
                raise ValueError("Invalid Windows ZIP.")
        with staged.open("rb") as stream:
            sha = hashlib.file_digest(stream, "sha256").hexdigest()
        staged.replace(target)
        target.with_suffix(".zip.sha256").write_text(f"{sha}  {target.name}\n", "ascii")
        print(f"{target} ({len(checksums)+1} files, {target.stat().st_size} bytes)\nSHA256 {sha}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, default=ROOT / "out/portable" / (NAME + ".zip"))
    parser.add_argument("--python-dir", type=Path, default=ROOT.parent / "Bodycount/out/launcher/python")
    parser.add_argument("--redist", type=Path, default=VC / "14.44.35112/x64/Microsoft.VC143.CRT")
    args = parser.parse_args()
    package(args.output.resolve(), args.python_dir.resolve(), args.redist.resolve())
