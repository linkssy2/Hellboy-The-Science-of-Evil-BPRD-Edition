"""Build the Linux x86-64 guest from this installation's verified disc image."""
from concurrent.futures import ThreadPoolExecutor, as_completed
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
from tempfile import TemporaryDirectory

from setup_backend import IMAGE_SHA1, local


def digest(path):
    h = hashlib.sha256()
    with path.open('rb') as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b''):
            h.update(chunk)
    return h.hexdigest()


def compiler_tools(kit):
    bundled = (kit / "clang++", kit / "ld.lld")
    if any(path.exists() or path.is_symlink() for path in bundled):
        return tuple(local(path) for path in bundled)
    # A developer installation may use a matching system LLVM pair.
    for suffix in ("-22", ""):
        cc, ld = (shutil.which(name + suffix) for name in ("clang++", "ld.lld"))
        if cc and ld:
            return Path(cc).absolute(), Path(ld).absolute()
    raise ValueError("Restore compiler/clang++ and compiler/ld.lld or install Clang and LLD.")


def check_elf(path, *, shared=False):
    with path.open("rb") as stream:
        header = stream.read(20)
    if (header[:6] != b"\x7fELF\x02\x01" or header[18:20] != b"\x3e\0"
            or header[16:18] not in ((b"\x03\0",) if shared else (b"\x02\0", b"\x03\0"))):
        raise ValueError(f"Expected a Linux x86-64 {'shared object' if shared else 'executable'} at {path}")


def ensure_guest(root, assets, previous, prepare, progress):
    kit = local(root / "compiler")
    host = local(root / "Hellboy")
    module = local(root / "Hellboy.so")
    translator = local(kit / "xex_recomp")
    cc, ld = compiler_tools(kit)
    for path in (host, translator, cc, ld):
        if not path.is_file() or not os.access(path, os.X_OK):
            raise ValueError(f"Restore {path} and ensure it has execute permission.")
    check_elf(host)
    image = local(assets / "default.xex")
    if hashlib.sha1(image.read_bytes()).hexdigest() != IMAGE_SHA1:
        raise ValueError("Expected the verified Hellboy disc image.")

    progress(90, "Checking the Linux game module")
    recipe = hashlib.sha256(Path(__file__).read_bytes())
    for path in (translator, cc, ld):
        recipe.update(bytes.fromhex(digest(path)))
    for directory in ("config", "include"):
        base = local(kit / directory)
        if not base.is_dir():
            raise ValueError(f"Restore {base} from the Linux archive.")
        for path in sorted(base.rglob("*")):
            if local(path).is_file():
                recipe.update(path.relative_to(kit).as_posix().encode() + b"\0" + bytes.fromhex(digest(path)))
    identity = {"format": 1, "title": "4B4E07D3", "image_sha1": IMAGE_SHA1,
                "host": digest(host), "recipe": recipe.hexdigest()}
    if (all(previous.get(key) == value for key, value in identity.items())
            and module.is_file() and previous.get("module") == digest(module)):
        check_elf(module, shared=True)
        progress(98, "Reusing verified Linux game code")
        return previous
    if not prepare:
        raise ValueError("Linux game code is missing or outdated. Choose Prepare game.")

    with TemporaryDirectory(dir=root, prefix=".compile-") as temp:
        work = Path(temp)

        def run(label, command):
            result = subprocess.run(command, cwd=work, stdin=subprocess.DEVNULL,
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            if result.returncode:
                detail = result.stdout.decode("utf-8", "replace").strip()
                raise ValueError(f"{label} failed ({result.returncode}). {detail}")

        progress(91, "Translating Hellboy disc")
        run("XEXRecomp", [translator, kit / "config/game.toml", image, work])
        mapping = (work / "ppc_func_mapping.cpp").read_bytes()
        if (IMAGE_SHA1 not in (work / "image_sha1.cpp").read_text("utf-8")
                or b"PPCEntryPoint = 0x8254B078u;" not in mapping or b'PPCUpdate[] = "";' not in mapping):
            raise ValueError("Translation did not produce the expected Hellboy disc module.")

        include = kit / "include"
        flags = [cc, "-std=c++20", "-O2", "-march=x86-64-v2", "-ffp-contract=off", "-fno-math-errno",
                 "-fno-strict-aliasing", "-fPIC", "-fno-exceptions", "-fno-rtti", "-DNDEBUG", "-w",
                 "-nostdinc", "-nostdinc++", "-isystem", include / "freestanding", "-I", include]
        # exports.h gives guest bodies protected visibility and keeps host overrides interposable.
        (work / "build.h").write_text('#include "exports.h"\n#include "ppc_recomp_shared.h"\n', "ascii")
        run("Compiler setup", [*flags, "-x", "c++-header", "build.h", "-o", "build.pch"])
        units = ["ppc_func_mapping", *(f"ppc_recomp.{i}" for i in range(64))]

        def compile_unit(unit):
            run(unit, [*flags, "-include-pch", "build.pch", "-c", unit + ".cpp", "-o", unit + ".o"])

        pool = ThreadPoolExecutor(max_workers=min(6, os.cpu_count() or 1))
        try:
            jobs = [pool.submit(compile_unit, unit) for unit in units]
            for index, job in enumerate(as_completed(jobs), 1):
                job.result()
                progress(92 + 5 * index // len(units), f"Compiling Linux game code ({index}/{len(units)})")
        finally:
            pool.shutdown(wait=True, cancel_futures=True)
        progress(98, "Linking Hellboy.so")
        run("Linking", [ld, "-shared", "-o", module.name, *(unit + ".o" for unit in units)])
        built = work / module.name
        check_elf(built, shared=True)
        identity["module"] = digest(built)
        built.replace(module)
        return identity
