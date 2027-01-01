"""Build the player's verified XEX with the bundled XEXRecomp Windows kit."""
from concurrent.futures import ThreadPoolExecutor, as_completed
import hashlib
import json
import os
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory

from setup_backend import local, dvd


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def verify_kit(build, manifest):
    payload = manifest.read_bytes()
    files = json.loads(payload)
    if not isinstance(files, dict) or "compiler/xex_recomp.exe" not in files or "Hellboy.exe" not in files:
        raise ValueError("Restore support/payload/portable.json from the Windows ZIP.")
    for name, expected in files.items():
        path = local(build / name)
        if not path.is_relative_to(build) or not path.is_file() or digest(path) != expected:
            raise ValueError(f"Restore {name} from the matching Windows ZIP and retry.")
    return hashlib.sha256(payload + Path(__file__).read_bytes()).hexdigest()


def ensure(build, image, image_hash, recipe, progress, prepare):
    kit = build / "compiler"
    host = build / "Hellboy.exe"
    module = local(build / "Hellboy.dll")
    state = local(kit / "work/Hellboy")
    record = local(state / "build.json")
    stamp = local(state / "built.txt")
    settings = local(build / "settings.toml")
    log = local(build / "logs/compile.log")
    if hashlib.sha1(image.read_bytes()).hexdigest() != image_hash:
        raise ValueError("Expected the verified Hellboy disc executable.")
    # Match StampFor in sdk/runtime/app/game_code.cpp, including Windows FILETIME.
    info = host.stat()
    expected = f"{info.st_size} {info.st_mtime_ns // 100 + 116444736000000000} {image_hash}"
    current = False
    if module.is_file() and stamp.is_file() and record.is_file():
        try:
            current = (stamp.read_text("ascii").strip() == expected and
                       json.loads(record.read_bytes()) == {"recipe": recipe, "module": digest(module)})
        except ValueError:
            pass
    if not prepare:
        if not current:
            raise ValueError("Local game code is missing or outdated. Select Install to rebuild.")
        return
    if current:
        progress(79, "Reusing verified game code")
        return

    state.mkdir(parents=True, exist_ok=True)
    log.parent.mkdir(exist_ok=True)
    with TemporaryDirectory(dir=build, prefix=".compile-") as temp, log.open("wb") as output:
        work = Path(temp)

        def run(label, args):
            result = subprocess.run(args, cwd=work, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                    stderr=subprocess.STDOUT, creationflags=subprocess.CREATE_NO_WINDOW)
            output.write(f"{label} exited {result.returncode}\n".encode() + result.stdout)
            output.flush()
            if result.returncode:
                raise ValueError(f"{label} failed ({result.returncode}). See logs/compile.log.")

        progress(78, "Translating Hellboy from the verified disc")
        # The translator takes narrow arguments. Keep the Unicode installation prefix in cwd.
        run("XEXRecomp", [kit / "xex_recomp.exe", os.path.relpath(kit / "config/game.toml", work),
                          os.path.relpath(image, work), "."])
        if (image_hash not in (work / "image_sha1.cpp").read_text("ascii")
                or b"PPCEntryPoint = 0x8254B078u;" not in (work / "ppc_func_mapping.cpp").read_bytes()):
            raise ValueError("Unexpected translation. Check the Windows release and disc.")
        include = kit / "include"
        cc = [kit / "clang.exe", "-target", "x86_64-pc-windows-msvc", "-fms-compatibility-version=19.40",
              "-std=c++20", "-O2", "-march=x86-64-v2", "-ffp-contract=off", "-fno-math-errno",
              "-mno-stack-arg-probe", "-fno-strict-aliasing", "-DNDEBUG", "-DPPC_GAME_CODE",
              "-nostdinc", "-nostdinc++", "-w", "-mllvm", "-inline-threshold=500",
              "-isystem", include / "freestanding", "-I", include]
        (work / "build.h").write_text('#include "ppc_recomp_shared.h"\n', "ascii")
        run("Compiler setup", [*cc, "-x", "c++-header", "build.h", "-o", "build.pch"])
        units = ["ppc_func_mapping", *(f"ppc_recomp.{n}" for n in range(64))]

        def compile_unit(name):
            run(name, [*cc, "-include-pch", "build.pch", "-c", name + ".cpp", "-o", name + ".obj"])

        pool = ThreadPoolExecutor(max_workers=min(8, os.cpu_count() or 1))
        try:
            jobs = [pool.submit(compile_unit, name) for name in units]
            for n, task in enumerate(as_completed(jobs), 1):
                task.result()
                progress(79, f"Compiling game code ({n}/{len(units)})")
        finally:
            pool.shutdown(wait=True, cancel_futures=True)
        progress(79, "Linking Hellboy")
        run("Link", [kit / "lld-link.exe", "/dll", "/noentry", "/nodefaultlib", "/machine:x64", "/opt:noicf",
                     "/def:exports.def", "/implib:code.lib", "/out:Hellboy.dll", kit / "Hellboy.lib",
                     *(unit + ".obj" for unit in units)])
        built = work / module.name
        if b"Hellboy.exe\0" not in built.read_bytes():
            raise ValueError("The generated module does not match the Hellboy runtime.")
        (work / record.name).write_text(json.dumps({"recipe": recipe, "module": digest(built)}), "ascii")
        (work / stamp.name).write_text(expected + "\n", "ascii")
        progress(79, "Saving verified game code")
        if not settings.exists():
            (work / settings.name).write_bytes(Path(__file__).with_name("windows-defaults.txt").read_bytes())
            dvd.publish_noreplace(work / settings.name, settings)
        built.replace(module)
        (work / stamp.name).replace(stamp)
        (work / record.name).replace(record)
