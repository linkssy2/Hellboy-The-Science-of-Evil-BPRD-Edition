"""Package the native Linux host and compiler without a game module, disc, DLC or caches."""
import argparse
import gi
import gzip
import hashlib
import io
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
from tempfile import TemporaryDirectory

gi.require_version("GdkPixbuf", "2.0")
from gi.repository import GdkPixbuf

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "launcher"))
from check_updates import PACKAGE, release_info
from install_update import owned, PAYLOAD, PROGRAMS, REQUIRED, SUMS

NAME = PACKAGE.removesuffix(".tar.gz")
BUILD = ROOT / "out/build/linux-native"
DEPS = ROOT / ".deps/native-linux"
LIB = Path("/usr/lib/x86_64-linux-gnu")
CONFIG = ("graphics.toml", "resources.toml", "audio.toml")
SCRIPTS = {name for name in PROGRAMS if name.endswith(".sh")}


def relocated(path, stage, rpath):
    # Only edit a private copy. DT_RPATH also covers indirect LLVM dependencies.
    target = stage / path.name
    shutil.copyfile(path, target)
    subprocess.run(["patchelf", "--force-rpath", "--set-rpath", rpath, target], check=True)
    return target


def libraries(stage):
    yield "compiler/clang++", relocated(Path("/usr/bin/clang++-22"), stage, "$ORIGIN/../lib")
    yield "compiler/ld.lld", relocated(Path("/usr/bin/ld.lld-22"), stage, "$ORIGIN/../lib")
    for name in ("libavcodec.so.62", "libavutil.so.60", "libdxcompiler.so", "libFAudio.so.0",
                 "libstb.so.0", "libSDL2-2.0.so.0"):
        yield "lib/" + name, BUILD / "lib" / name
    # The LLVM 22, PNG, crypto and atomic libraries from the Ubuntu 22.04 build environment.
    for name in ("libclang-cpp.so.22.1", "libLLVM.so.22.1", "libffi.so.8", "libedit.so.2", "libz3.so.4",
                 "libz.so.1", "libzstd.so.1", "libxml2.so.2", "libtinfo.so.6", "libbsd.so.0", "libicuuc.so.70",
                 "liblzma.so.5", "libmd.so.0", "libicudata.so.70", "libcrypto.so.3", "libpng16.so.16", "libatomic.so.1"):
        yield "lib/" + name, (LIB / name).resolve()


def licenses():
    for name in ("LICENSE", "THIRD_PARTY.txt"):
        yield "licenses/XEXRecomp/" + name, ROOT / "sdk" / name
    for name in ("assets/fonts/OFL.txt", "assets/gamerpics/README.md", "assets/keys/LICENSE.txt",
                 "third_party/stb/LICENSE.txt", "third_party/nlohmann/LICENSE.MIT"):
        yield "licenses/RexLiveless/" + name, ROOT / "third_party/rexliveless" / name
    shared = ROOT / "out/build/release/_deps"
    for name in ("imgui-src/LICENSE.txt", "sdl3-src/LICENSE.txt", "vulkan_headers-src/LICENSE.md",
                 "vulkan_headers-src/LICENSES/Apache-2.0.txt", "vulkan_headers-src/LICENSES/MIT.txt"):
        yield "licenses/" + name, shared / name
    yield "licenses/tomlplusplus/LICENSE", ROOT / "out/build/release/_deps/tomlplusplus-src/LICENSE"
    yield "licenses/SDL2/LICENSE.txt", Path("/usr/local/share/licenses/SDL2/LICENSE.txt")
    for name in ("LICENSE-LLVM.txt", "LICENSE-MS.txt"):
        yield "licenses/DXC/" + name, DEPS / "dxc-1.8.2505.1" / name
    for name in ("COPYING.LGPLv2.1", "LICENSE.md"):
        yield "licenses/FFmpeg/" + name, DEPS / "ffmpeg" / name
    for package in ("clang-22", "lld-22", "libclang-cpp22", "libllvm22", "libffi8", "libedit2", "libz3-4",
                    "zlib1g", "libzstd1", "libxml2", "libtinfo6", "libbsd0", "libicu70", "liblzma5", "libmd0",
                    "libssl3", "libpng16-16", "libatomic1", "libfaudio0", "libstb0"):
        yield f"licenses/native/{package}.copyright", (Path("/usr/share/doc") / package / "copyright").resolve()


def wordmark():
    # Reuse the launcher lettering without requiring WPF at runtime.
    title = (ROOT / "launcher/Title.cs").read_text(encoding="utf-8")
    geometry = title.split("Geometry.Parse(", 1)[1].split(");", 1)[0]
    path = "".join(re.findall(r'"(M[^"]+)"', geometry))
    if not path or not re.fullmatch("[MLCZHV0-9, ]+", path):
        raise ValueError("Check the Hellboy launcher title artwork.")
    loader = GdkPixbuf.PixbufLoader.new_with_type("svg")
    loader.write(f"""<svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink"
        width="430" height="135" viewBox="-12 -9 652 208">
        <defs><linearGradient id="gold" x2="0" y2="1">
            <stop stop-color="#ffeec5"/><stop offset="1" stop-color="#e4a560"/></linearGradient>
            <path id="letters" fill-rule="evenodd" d="{path}"/></defs>
        <g stroke-linejoin="round" stroke="black" stroke-width="13">
            <use xlink:href="#letters" y="10"/><use xlink:href="#letters"/>
            <use xlink:href="#letters" y="7" fill="#9b150c" stroke="#9b150c" stroke-width="2"/>
            <use xlink:href="#letters" fill="url(#gold)" stroke-width="2.4"/>
        </g></svg>""".encode())
    loader.close()
    return loader.get_pixbuf().save_to_bufferv("png", [], [])[1]


def inputs(stage):
    if not release_info(ROOT / "launcher/release.json"):
        raise ValueError("Set the release repository and version before packaging.")
    yield "Hellboy.sh", ROOT / "linux/Hellboy.sh"
    yield "Play Hellboy.sh", ROOT / "linux/Play Hellboy.sh"
    yield "support/Read me.md", ROOT / "linux/README.md"
    yield "recomplauncher.json", ROOT / "linux/recomplauncher.json"
    yield "assets/SETUP.txt", (b"Place your Hellboy ISO or extracted disc folder here. Run Hellboy.sh and choose Install.\n"
                               b"For optional chapters, put the ZIP or LIVE files here and choose DLC in the launcher.\n")
    yield PAYLOAD + "windows-defaults.txt", ROOT / "config/windows-defaults.txt"
    yield PAYLOAD + "tools/extract_xdvdfs.py", ROOT / "tools/extract_xdvdfs.py"
    for name in ("linux/frontend.py", "linux/setup.py", "linux/build_guest.py", "linux/recomplauncher.sh",
                 "launcher/setup_backend.py", "launcher/shader_setup.py",
                 "launcher/check_updates.py", "launcher/install_update.py", "launcher/release.json",
                 "launcher/files.sha256", "launcher/Cathedral.png"):
        yield PAYLOAD + Path(name).name, ROOT / name
    yield "game/linux/Hellboy.png", ROOT / "out/launcher/Hellboy.png"
    yield "game/linux/RightHand.cur", ROOT / "launcher/RightHand.cur"
    yield PAYLOAD + "Title.png", wordmark()
    for name, source in runtime(stage):
        yield "game/" + name, source
    for name, source in licenses():
        yield "support/" + name, source


def runtime(stage):
    yield "Hellboy", BUILD / "Hellboy"
    yield "compiler/xex_recomp", BUILD / "compiler/xex_recomp"
    yield "compiler/include/exports.h", ROOT / "linux/guest/exports.h"
    for name in ("ppc_context.h", "ppc_ops.h", "ppc_vmx.h"):
        yield "compiler/include/cpu/" + name, ROOT / "sdk/runtime/cpu" / name
    for name in ("cmath", "csetjmp", "cstdint", "cstring", "limits", "type_traits"):
        base = "linux/guest" if name == "csetjmp" else "sdk/runtime/cpu"
        yield "compiler/include/freestanding/" + name, ROOT / base / "freestanding" / name
    config = ROOT / "config"
    includes = re.search(r"^includes = (\[.*\])$", (config / "game.toml").read_text(), re.MULTILINE)
    if not includes or tuple(json.loads(includes[1])) != CONFIG:
        raise ValueError("Review the Linux compiler configuration before packaging.")
    for name in ("game.toml", *CONFIG):
        yield "compiler/config/" + name, config / name
    # Only host override addresses are needed. No translated code or guest stub table.
    overrides = (ROOT / "generated/game/overrides.txt").read_bytes()
    if not re.fullmatch(rb"(?:[0-9a-f]{8}\r?\n)+", overrides):
        raise ValueError("Unexpected host overrides.")
    yield "compiler/config/game.overrides", overrides
    yield from libraries(stage)


def package(output):
    symbols = subprocess.check_output(["nm", "-D", "--defined-only", BUILD / "Hellboy"])
    if b" SDL_" in symbols:
        raise ValueError("Exported SDL3 functions conflict with FAudio's SDL2 runtime")
    output.parent.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory() as temp, TemporaryDirectory(dir=output.parent) as staging:
        archive = Path(staging) / output.name
        hashes = {}
        seen = {SUMS.casefold()}
        with archive.open("wb") as file, gzip.GzipFile(filename="", fileobj=file, mode="wb", mtime=0,
                                                       compresslevel=3) as gz, tarfile.open(mode="w", fileobj=gz) as tar:
            def add(name, data):
                entry = tarfile.TarInfo(f"{NAME}/{name}")
                entry.mode = 0o755 if name in PROGRAMS else 0o644
                entry.size = len(data)
                entry.mtime = 1609459200
                tar.addfile(entry, io.BytesIO(data))

            for name, source in inputs(Path(temp)):
                if not owned(name):
                    raise ValueError(f"Unexpected launcher file: {name}")
                if (name.casefold() in seen or "\\" in name or ":" in name or
                        any(part in ("", ".", "..") for part in name.split("/"))):
                    raise ValueError(f"Duplicate or invalid path {name}")
                seen.add(name.casefold())
                if isinstance(source, Path) and source.is_symlink():
                    raise ValueError(f"Refusing linked input {source}")
                data = source if isinstance(source, bytes) else source.read_bytes()
                if not data:
                    raise ValueError(f"Empty input {name}")
                if name in SCRIPTS:
                    data = data.replace(b"\r\n", b"\n")
                    if not data.startswith(b"#!/bin/sh\n") or b"\r" in data:
                        raise ValueError(f"Invalid Linux script {name}")
                if name in PROGRAMS - SCRIPTS or name.startswith("game/lib/"):
                    if not data.startswith(b"\x7fELF\x02\x01") or data[18:20] != b"\x3e\0":
                        raise ValueError(f"Invalid x86-64 ELF file {name}")
                if name == "game/Hellboy":
                    if b"Hellboy.so\0" not in data or b"--prepare-shaders\0" not in data:
                        raise ValueError("Rebuild the native Hellboy host before packaging.")
                    if str(ROOT).encode() in data:
                        raise ValueError("Build paths in game/Hellboy")
                hashes[name] = hashlib.sha256(data).hexdigest()
                add(name, data)
            if not REQUIRED <= hashes.keys():
                raise ValueError("Incomplete Linux distribution")
            manifest = "".join(f"{value}  {name}\n" for name, value in hashes.items()).encode()
            add(SUMS, manifest)
        hashes[SUMS] = hashlib.sha256(manifest).hexdigest()
        with tarfile.open(archive, "r|gz") as tar:
            for entry in tar:
                root, _, name = entry.name.partition("/")
                if (root != NAME or not entry.isfile() or entry.mode != (0o755 if name in PROGRAMS else 0o644) or
                        hashlib.sha256(tar.extractfile(entry).read()).hexdigest() != hashes.pop(name, None)):
                    raise ValueError(f"Archive verification failed at {entry.name}")
        if hashes:
            raise ValueError("Incomplete Linux archive")
        sha = hashlib.sha256(archive.read_bytes()).hexdigest()
        archive.replace(output)
        output.with_name(output.name + ".sha256").write_text(f"{sha}  {output.name}\n", "ascii")
        print(f"{output} ({len(seen)} files, {output.stat().st_size} bytes)\nSHA256 {sha}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, default=ROOT / "out/portable" / (NAME + ".tar.gz"))
    package(parser.parse_args().output.absolute())
