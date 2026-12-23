"""Inventory an Xbox disc and extract default.xex or all files, without changing it."""

import argparse
import ctypes
import errno
import hashlib
import io
import json
import os
from pathlib import Path
import struct
import sys
import tempfile


SECTOR = 2048
MAGIC = b"MICROSOFT*XBOX*MEDIA"
PARTITIONS = (0, 0xFD90000, 0x2080000, 0x18300000)
CHUNK = 1024 * 1024


def publish_noreplace(source, target):
    """Publish an owned temporary without overwrite or an exFAT hard-link requirement."""
    if os.name == "nt":
        os.rename(source, target)
    elif sys.platform.startswith("linux"):
        rename = getattr(ctypes.CDLL(None, use_errno=True), "renameat2", None)
        if rename is None:
            raise OSError(errno.ENOSYS, "Atomic no-replace rename is unavailable; choose a native Linux filesystem such as ext4", str(target))
        rename.argtypes = [ctypes.c_int, ctypes.c_char_p, ctypes.c_int, ctypes.c_char_p, ctypes.c_uint]
        rename.restype = ctypes.c_int
        # AT_FDCWD, RENAME_NOREPLACE. Unsupported filesystems fail closed.
        if rename(-100, os.fsencode(source), -100, os.fsencode(target), 1):
            code = ctypes.get_errno()
            if code in (errno.EINVAL, errno.ENOSYS, errno.EOPNOTSUPP):
                raise OSError(code, "This filesystem does not support atomic no-replace publishing; choose a native Linux filesystem such as ext4", str(target))
            raise OSError(code, os.strerror(code), str(source), None, str(target))
    else:
        os.link(source, target)
        source.unlink()


def destination(root, relative):
    parts = relative.split("/")
    reserved = {"CON", "PRN", "AUX", "NUL", *(f"COM{i}" for i in range(1, 10)), *(f"LPT{i}" for i in range(1, 10))}
    for part in parts:
        if (not part or part in (".", "..") or part.endswith((" ", "."))
                or any(ord(c) < 32 or c in '<>:"\\|?*' for c in part)
                or part.split(".")[0].upper() in reserved):
            raise ValueError(f"Unsafe output path: {relative!r}")
    target = root.joinpath(*parts).resolve()
    if not target.is_relative_to(root.resolve()):
        raise ValueError(f"Output path escapes extraction directory: {relative!r}")
    return target


def extract_file(source, entry, target):
    target.parent.mkdir(parents=True, exist_ok=True)
    digest = hashlib.sha256()
    source.seek(entry["offset"])
    if target.exists():
        if not target.is_file() or target.stat().st_size != entry["size"]:
            raise FileExistsError(f"Refusing to replace different file: {target}")
        with target.open("rb") as existing:
            remaining = entry["size"]
            while remaining:
                chunk = source.read(min(CHUNK, remaining))
                if not chunk or chunk != existing.read(len(chunk)):
                    raise FileExistsError(f"Refusing to replace different file: {target}")
                digest.update(chunk)
                remaining -= len(chunk)
    else:
        with tempfile.NamedTemporaryFile(dir=target.parent, prefix=".xdvdfs-", delete=False) as output:
            temporary = Path(output.name)
            try:
                remaining = entry["size"]
                while remaining:
                    chunk = source.read(min(CHUNK, remaining))
                    if not chunk:
                        raise ValueError(f"Truncated source extent: {entry['path']}")
                    output.write(chunk)
                    digest.update(chunk)
                    remaining -= len(chunk)
                output.flush()
                os.fsync(output.fileno())
                output.close()
                publish_noreplace(temporary, target)
            finally:
                output.close()
                temporary.unlink(missing_ok=True)
    return digest.hexdigest()


def read_at(source, total, offset, size):
    if offset < 0 or size < 0 or offset + size > total:
        raise ValueError(f"Extent outside image: offset={offset}, size={size}")
    source.seek(offset)
    data = source.read(size)
    if len(data) != size:
        raise ValueError("Truncated image read")
    return data


def inventory(source, total):
    for base in PARTITIONS:
        offset = base + 32 * SECTOR
        if offset + SECTOR > total:
            continue
        volume = read_at(source, total, offset, SECTOR)
        if volume[:20] == MAGIC and volume[0x7EC:] == MAGIC:
            break
    else:
        raise ValueError("No XDVDFS descriptor at a known partition offset")
    root_sector, root_size = struct.unpack_from("<II", volume, 20)
    directories = [("", root_sector, root_size, 0)]
    seen_directories = set()
    paths = set()
    entries = []
    while directories:
        parent, sector, size, depth = directories.pop()
        if depth > 32 or size > 16 * 1024 * 1024:
            raise ValueError("Directory exceeds supported depth or size")
        if not size:
            continue
        if sector in seen_directories:
            raise ValueError("Repeated directory extent")
        seen_directories.add(sector)
        table = read_at(source, total, base + sector * SECTOR, size)
        pending, seen = [0], set()
        while pending:
            pos = pending.pop()
            if pos in seen:
                raise ValueError("Directory tree contains a repeated node")
            seen.add(pos)
            if pos + 14 > size:
                raise ValueError("Directory node outside table")
            left, right, child_sector, child_size, attributes, length = struct.unpack_from("<HHIIBB", table, pos)
            if left == 0xFFFF:
                continue
            if not length or pos + 14 + length > size:
                raise ValueError("Invalid directory name length")
            name = table[pos + 14:pos + 14 + length].decode("ascii")
            if name in (".", "..") or any(c in name for c in '/\\:\x00'):
                raise ValueError(f"Unsafe directory entry name: {name!r}")
            path = f"{parent}/{name}" if parent else name
            if path.casefold() in paths:
                raise ValueError(f"Duplicate path: {path}")
            paths.add(path.casefold())
            offset = base + child_sector * SECTOR
            if offset + child_size > total:
                raise ValueError(f"File extent outside image: {path}")
            is_dir = bool(attributes & 0x10)
            entries.append({"path": path, "offset": offset, "size": child_size, "directory": is_dir})
            if len(entries) > 100000:
                raise ValueError("Directory entry limit exceeded")
            if is_dir:
                directories.append((path, child_sector, child_size, depth + 1))
            pending.extend(child * 4 for child in (left, right) if child)
    return {"partition_offset": base, "root_sector": root_sector,
            "root_size": root_size, "entries": sorted(entries, key=lambda e: e["path"].casefold())}


def xex_libraries(data):
    if len(data) < 24 or data[:4] != b"XEX2":
        raise ValueError("Extracted executable is not XEX2")
    count = struct.unpack_from(">I", data, 20)[0]
    if 24 + count * 8 > len(data):
        raise ValueError("XEX optional headers exceed file bounds")
    libraries = []
    for index in range(count):
        key, offset = struct.unpack_from(">II", data, 24 + index * 8)
        if key != 0x000200FF:
            continue
        if offset + 4 > len(data):
            raise ValueError("XEX library table exceeds file bounds")
        size = struct.unpack_from(">I", data, offset)[0]
        if size < 4 or (size - 4) % 16 or offset + size > len(data):
            raise ValueError("Invalid XEX library version table")
        for pos in range(offset + 4, offset + size, 16):
            name, major, minor, build, flags = struct.unpack_from(">8sHHHH", data, pos)
            libraries.append({"name": name.rstrip(b"\x00").decode("ascii"), "major": major,
                              "minor": minor, "build": build, "flags": flags})
    return libraries


def self_test():
    disc = bytearray(36 * SECTOR)
    volume = 32 * SECTOR
    disc[volume:volume + 20] = MAGIC
    disc[volume + 0x7EC:volume + SECTOR] = MAGIC
    struct.pack_into("<II", disc, volume + 20, 33, 64)
    struct.pack_into("<HHIIBB", disc, 33 * SECTOR, 0, 0, 34, 4, 0x20, 11)
    disc[33 * SECTOR + 14:33 * SECTOR + 25] = b"default.xex"
    disc[34 * SECTOR:34 * SECTOR + 4] = b"XEX2"
    result = inventory(io.BytesIO(disc), len(disc))
    assert result["entries"] == [{"path": "default.xex", "offset": 34 * SECTOR, "size": 4, "directory": False}]
    for position, value in ((33 * SECTOR + 4, 1000), (33 * SECTOR + 2, 1)):
        broken = bytearray(disc)
        struct.pack_into("<I" if position == 33 * SECTOR + 4 else "<H", broken, position, value)
        try:
            inventory(io.BytesIO(broken), len(broken))
        except ValueError:
            pass
        else:
            raise AssertionError("Malformed extent or node was accepted")
    broken = bytearray(disc)
    broken[33 * SECTOR + 14:33 * SECTOR + 25] = b"../evil.xex"
    try:
        inventory(io.BytesIO(broken), len(broken))
    except ValueError:
        pass
    else:
        raise AssertionError("Unsafe path was accepted")
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        for bad in ("../escape", "sub/../../escape", "C:/escape", "sub\\escape", "NUL", "sub/file."):
            try:
                destination(root, bad)
            except ValueError:
                pass
            else:
                raise AssertionError(f"Unsafe output path accepted: {bad}")
        target = destination(root, "sub/file.bin")
        entry = {"path": "sub/file.bin", "offset": 0, "size": 4}
        for _ in range(2):
            assert extract_file(io.BytesIO(b"test"), entry, target) == hashlib.sha256(b"test").hexdigest()
        try:
            extract_file(io.BytesIO(b"oops"), entry, target)
        except FileExistsError:
            assert target.read_bytes() == b"test"
        else:
            raise AssertionError("Different existing file was overwritten")
        assert not list(target.parent.glob(".xdvdfs-*"))
        if os.name == "nt":
            raced = destination(root, "sub/raced.bin")
            rename = os.rename
            def create_then_rename(source, target):
                target.write_bytes(b"mine")
                return rename(source, target)
            os.rename = create_then_rename
            try:
                try:
                    extract_file(io.BytesIO(b"test"), entry, raced)
                except FileExistsError:
                    assert raced.read_bytes() == b"mine"
                else:
                    raise AssertionError("Concurrent destination was overwritten")
            finally:
                os.rename = rename
            assert not list(raced.parent.glob(".xdvdfs-*"))
    print("XDVDFS self-test passed: bounds, malformed nodes, safe paths, extraction, equal-file reuse, mismatch refusal")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iso", nargs="?", type=Path)
    parser.add_argument("--output", type=Path, default=Path("assets/default.xex"))
    parser.add_argument("--report", type=Path, default=Path("evidence/extraction.json"))
    parser.add_argument("--all", action="store_true", help="Extract every file beside --output")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        self_test()
    if args.iso is None:
        if not args.self_test:
            parser.error("ISO is required unless --self-test is used")
        return
    if len({args.iso.resolve(), args.output.resolve(), args.report.resolve()}) != 3:
        raise ValueError("ISO, output executable, and report must be different files")
    with args.iso.open("rb") as source:
        total = args.iso.stat().st_size
        report = inventory(source, total)
        entry = next((e for e in report["entries"] if e["path"].casefold() == "default.xex" and not e["directory"]), None)
        if entry is None:
            raise ValueError("No root default.xex in image")
        data = read_at(source, total, entry["offset"], entry["size"])
        libraries = xex_libraries(data)
        if args.all:
            root = args.output.parent.resolve()
            targets = [(item, destination(root, item["path"])) for item in report["entries"]]
            if any(target in (args.iso.resolve(), args.report.resolve()) for _, target in targets):
                raise ValueError("An extracted file would collide with the ISO or report")
            for item, target in targets:
                if item["directory"]:
                    target.mkdir(parents=True, exist_ok=True)
                else:
                    item["sha256"] = extract_file(source, item, target)
                    print(f"{item['path']}: {item['size']} bytes, SHA256 {item['sha256']}", flush=True)
        else:
            extract_file(source, entry, args.output)
    report.update({"iso": str(args.iso.resolve()), "iso_size": total,
                   "output": str(args.output.resolve()), "sha256": hashlib.sha256(data).hexdigest(),
                   "sha1": hashlib.sha1(data).hexdigest(), "libraries": libraries})
    args.report.parent.mkdir(parents=True, exist_ok=True)
    args.report.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({k: v for k, v in report.items() if k != "entries"}, indent=2))
    print(f"Inventoried {len(report['entries'])} entries; report: {args.report}")


if __name__ == "__main__":
    main()
