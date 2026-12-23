"""Build local shaders without starting the game. Run setup_backend.py shaders."""
import array
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
from tempfile import TemporaryDirectory

from setup_backend import RUNTIME, local, manifest

RECEIPT = "hellboy-shaders-v1.json"
PIPELINES = "pipelines.bin"
SHADERS = {"shaders.bin": b"DXIL", "shaders_dxbc.bin": b"DXBC", "shaders_spirv.bin": b"SPRV"}
SOURCES = ("default.xex", "Packages_X3.rkv")
COMPILERS = ("Hellboy.exe", "dxcompiler.dll", "dxil.dll")


def _entries(data):
    magic, count, names, _, _, _, table, size = struct.unpack_from("<4s7I", data)
    strings = table + 32 * count
    if magic != b"RKV4" or not strings + names <= table + size <= len(data):
        raise ValueError("Invalid Hellboy material archive")
    for at in range(table, strings, 32):
        index, _, offset, _, length, packed = struct.unpack_from("<6I", data, at)
        if index >= names or offset + packed > len(data):
            raise ValueError("Invalid material entry")
        end = data.index(b"\0", strings + index, strings + names)
        yield data[strings + index:end].lower(), data[offset:offset + packed], length


def _material(data, length):
    if len(data) == length:
        return data
    # Type 2 entries use LZF with overlapping back references.
    if not data or data[0] != 2 or length > 0x100000:
        raise ValueError("Unknown material compression")
    out = bytearray()
    pos = 1
    while pos < len(data):
        op = data[pos]
        pos += 1
        if op < 32:
            out.extend(data[pos:pos + op + 1])
            pos += op + 1
        else:
            run = op >> 5
            if run == 7:
                run += data[pos]
                pos += 1
            distance = ((op & 31) << 8) + data[pos] + 1
            pos += 1
            for _ in range(run + 2):
                out.append(out[-distance])
        if len(out) > length:
            raise ValueError("Oversized material")
    if len(out) != length or pos != len(data):
        raise ValueError("Truncated material")
    return bytes(out)


def _programs(pack):
    # Disc hash checked before parsing. Container layout from tools/verify_resources.py.
    unique = set()
    for _, archive, _ in _entries(pack):
        if not archive.startswith(b"RKV4"):
            continue
        for name, packed, length in _entries(archive):
            if not name.endswith(b".mfb"):
                continue
            data = _material(packed, length)
            for m in re.finditer(rb"\x10\x2a\x11[\x00\x01]", data):
                pos = m.start()
                header, size, physical = struct.unpack_from(">III", data, pos)
                end = pos + size
                info = pos + struct.unpack_from(">I", data, pos + 24)[0]
                if not pos + 36 <= info <= end - 32 or end + physical > len(data):
                    raise ValueError("Invalid shader header")
                offset, n = struct.unpack_from(">II", data, info)
                if not n or n % 12 or offset % 4 or offset + n > physical:
                    raise ValueError("Invalid shader code size")
                unique.add((header & 1, data[end + offset:end + offset + n]))
    if len(unique) != 907:
        raise ValueError("Unexpected shader count. Check Packages_X3.rkv.")
    for vertex, data in sorted(unique):
        code = array.array("I", data)
        code.byteswap()
        yield struct.pack("<II", 1 - vertex, len(code)) + code.tobytes()


def _fingerprint(path, size=None):
    with local(path).open("rb") as f:
        n = path.stat().st_size if size is None else size
        if type(n) is not int or not 0 <= n <= path.stat().st_size:
            raise ValueError(f"Incomplete {path.name}")
        digest = hashlib.sha256()
        remaining = n
        while remaining:
            block = f.read(min(remaining, 4 << 20))
            if not block:
                raise ValueError(f"Truncated {path.name}")
            digest.update(block)
            remaining -= len(block)
    return [n, digest.hexdigest()]


def _sources(assets, build):
    files = manifest()
    for name in SOURCES:
        if tuple(_fingerprint(assets / name)) != files[name]:
            raise ValueError(f"Shader source mismatch. Repair {name}.")
    return {name: _fingerprint(build / name) for name in COMPILERS}


def _check(cache, runtime):
    record = json.loads(local(cache / RECEIPT).read_bytes())
    items = record["files"]
    expected = set(SHADERS) | ({PIPELINES} if record["pipelines"] else set())
    if type(record["pipelines"]) is not bool or record["runtime"] != runtime or set(items) != expected:
        raise ValueError("Shader setup changed")
    # The normal renderer appends cache misses, leaving the verified prefix intact.
    for name in expected:
        size, digest = items[name]
        path = local(cache / name)
        with path.open("rb") as f:
            header = f.read(8)
        magic = SHADERS.get(name, b"XSP3")
        version = 112 if name == PIPELINES else 2
        if (header != struct.pack("<4sI", magic, version) or type(size) is not int or size <= 8
                or _fingerprint(path, size)[1] != digest):
            raise ValueError(f"Stale shader cache {name}")
    return True


def verify_shaders(assets, build):
    try:
        return _check(build / "cache", _sources(assets, build))
    except (OSError, ValueError, TypeError, KeyError, IndexError) as exc:
        raise ValueError("Shader verification failed. Run shader preparation again.") from exc


def shaders_ready(assets, build):
    try:
        return verify_shaders(assets, build)
    except ValueError:
        return False


def _run(work, progress):
    log = work / "logs/shader-preparation.log"
    # Progress and compiler diagnostics are scoped to the setup child.
    proc = subprocess.Popen([work / "Hellboy.exe", "--prepare-shaders"], cwd=work,
                            env=dict(os.environ, XEX_DIAGNOSTICS="1"),
                            creationflags=subprocess.CREATE_NO_WINDOW)
    try:
        while proc.poll() is None:
            matches = re.findall(rb"Compiled (\d+)/(\d+)", log.read_bytes()) if log.is_file() else []
            done, total = map(int, matches[-1]) if matches else (0, 0)
            if not total:
                progress(82, "Starting shader compilation")
            elif done < total:
                progress(82 + done * 14 // total, f"Compiling shaders for D3D12, D3D11 and Vulkan ({done}/{total})")
            else:
                progress(96, "Preparing local D3D12 pipelines")
            try:
                proc.wait(timeout=0.25)
            except subprocess.TimeoutExpired:
                pass
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
    if proc.returncode not in (0, 2) or not log.is_file() or b"verified all three caches" not in log.read_bytes():
        raise ValueError(f"Shader preparation failed ({proc.returncode}). Check shader-preparation.log and retry.")
    return proc.returncode == 0


def _publish(cache, staged, before, files):
    # Both directories are on the same volume. Preserve the last working set
    # if the game opened a cache or another writer touched it during setup.
    replaced = []
    try:
        for name in files:
            target = local(cache / name)
            old = _fingerprint(target) if target.exists() else None
            if old != before[name]:
                raise ValueError("Shader cache changed during setup. Close the game and retry.")
            if old == _fingerprint(staged / name):
                continue
            if old:
                shutil.copyfile(target, staged / (name + ".old"))
            (staged / name).replace(target)
            replaced.append(name)
    except BaseException:
        for name in reversed(replaced):
            if before[name]:
                (staged / (name + ".old")).replace(cache / name)
            else:
                (cache / name).unlink()
        raise


def warm_shaders(assets, build, progress):
    progress(80, "Checking Hellboy shader sources")
    runtime = _sources(assets, build)
    cache = local(build / "cache")
    cache.mkdir(exist_ok=True)
    with TemporaryDirectory(prefix=".hellboy-shaders-", dir=build) as tmp:
        work = Path(tmp)
        staged = work / "cache"
        staged.mkdir()
        for name in RUNTIME:
            shutil.copyfile(local(build / name), work / name)
        if b"Hellboy shader preparation v1" not in (work / "Hellboy.exe").read_bytes():
            raise ValueError("Restore the Windows release with shader preparation support.")
        progress(81, "Reading shader programs from Hellboy materials")
        shutil.copyfile(local(assets / SOURCES[0]), work / SOURCES[0])
        pack = local(assets / SOURCES[1]).read_bytes()
        if hashlib.sha256(pack).hexdigest() != manifest()[SOURCES[1]][1]:
            raise ValueError("Packages_X3.rkv changed during setup.")
        (work / "materials.bin").write_bytes(b"".join(_programs(pack)))
        del pack
        before = {}
        for name in [*SHADERS, PIPELINES, RECEIPT]:
            path = local(cache / name)
            before[name] = _fingerprint(path) if path.exists() else None
            if before[name] and name != RECEIPT:
                shutil.copyfile(path, staged / name)
        try:
            pipelines = _run(work, progress)
        finally:
            log = work / "logs/shader-preparation.log"
            if log.is_file():
                local(build / "logs").mkdir(exist_ok=True)
                log.replace(local(build / "logs" / log.name))
        progress(97, "Verifying shader caches" if pipelines else "D3D12 pipelines unavailable. Using runtime creation.")
        files = {name: _fingerprint(staged / name) for name in SHADERS}
        if pipelines:
            files[PIPELINES] = _fingerprint(staged / PIPELINES)
        record = {"runtime": runtime, "files": files, "pipelines": pipelines}
        (staged / RECEIPT).write_text(json.dumps(record, sort_keys=True), encoding="utf-8")
        _check(staged, runtime)
        progress(98, "Saving verified local shader caches")
        _publish(cache, staged, before, [*files, RECEIPT])
    return True
