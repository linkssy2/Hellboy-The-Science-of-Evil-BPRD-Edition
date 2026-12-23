"""Merge clean private D3D12 runs. Example (from the project root):

    python -B tools/collect_shaders.py --baseline PRIVATE/cache out/levels/C1/cache out/levels/C2/cache

Use an empty cache per route, XEX_DIAGNOSTICS=1, XEX_SHADER_TRACE=1 and
XEX_PREWARM_SHADERS=1. Close normally. Keep logs/hellboy.log beside cache.
Use an empty private setup of the current recipes as --baseline to recognize
equivalent compiled variants. Supply --output path/to/shader_recipes.h for review.
After rebuilding, use --verify CLEAN/cache instead to check the prepared
shaders (including all built-in render passes) and pipelines against each route.
Only source indices, translation options and draw states enter the header.
"""
import argparse
from collections import Counter
import hashlib
import json
from pathlib import Path
import re
import shlex
import struct
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "launcher"))
from setup_backend import ASSETS, BUILD, IMAGE_SHA1, manifest
from shader_setup import RECEIPT, _programs, verify_shaders

HEADER = ROOT / "src/common/shader_recipes.h"
MASK = (1 << 64) - 1
VARIANT = struct.Struct("<QQIB182s")
PIPELINE = struct.Struct("<QQ20I4I")
SHADER_TRACE = re.compile(r"ShaderTrace shader path=(hit|async|sync) guest=(\w+) recipe=(\w+) dxil=(\w+) ms=([\d.]+)")
PIPELINE_TRACE = re.compile(r"ShaderTrace pipeline path=(async|sync) key=(\w+) vs=(\w+) ps=(\w+) samples=(\d+) ms=([\d.]+) hr=(\w+)")


def check(ok, message):
    if not ok:
        raise ValueError(message)


def hash64(data, seed=0):
    """gpu::Hash64, including its final multiplication for an empty tail."""
    mul = 0x9E3779B97F4A7C15
    h = seed ^ (len(data) * mul & MASK)
    end = len(data) & ~7
    for (v,) in struct.iter_unpack("<Q", data[:end]):
        h = (h ^ v) * mul & MASK
        h ^= h >> 29
    h = (h ^ int.from_bytes(data[end:], "little")) * mul & MASK
    return h ^ (h >> 32)


def rows(header, name):
    body = header.split(name + "[] = {\n", 1)[1].split("};", 1)[0]
    return [tuple(int(v.replace("ULL", "").replace("true", "1").replace("false", "0"), 0)
                  for v in row.split(",")) for row in re.findall(r"\{([^{}]+)\}", body)]


def sources(header):
    files = manifest()
    for name in ("default.xex", "Packages_X3.rkv"):
        data = (ASSETS / name).read_bytes()
        check((len(data), hashlib.sha256(data).hexdigest()) == files[name], f"Unexpected {name}")
    records = list(_programs(data))
    digest = int(re.search(r"kMaterialHash = (0x\w+)ULL", header)[1], 16)
    check(hash64(b"".join(records)) == digest, "Material source order changed")
    order = [(hash64(r[8:]), *struct.unpack_from("<II", r)) for r in records]
    order += [(key, stage, words) for _, stage, words, key in rows(header, "kEmbedded")]
    order += [(key, stage, words) for _, _, _, stage, words, key in rows(header, "kMovie")]
    result = {item: i for i, item in enumerate(order)}
    check(len(result) == len(order), "Ambiguous source identity")
    return result


def variants(data, programs, unknown):
    recipes = {}
    for checkword, guest, words, stage, opt in VARIANT.iter_unpack(data):
        h = 14695981039346656037
        for b in struct.pack("<QIB", guest, words, stage) + opt:
            h = (h ^ b) * 1099511628211 & MASK
        check(checkword == h and stage in (0, 1) and words and words % 3 == 0, "Corrupt variant")
        key = hash64(opt, guest)
        index = programs.get((guest, stage, words))
        # Stack filters do not affect translation unless stacked[] is enabled.
        vpos, alpha = struct.unpack_from("<bB", opt, 16)
        if index is None or opt[:16] != bytes(range(16)) or any(opt[18:146]) or \
                opt[178:] != b"\0\1\0\0" or alpha > 1 or not -1 <= vpos <= 64:
            unknown.add(f"{guest:016x}/{stage}/{words} {'source' if index is None else 'options'}")
            recipes[key] = None
            continue
        recipes[key] = (guest, stage, (index, vpos, alpha))
    return recipes


def shader_keys(data, magic=b"DXIL"):
    check(data[:8] == struct.pack("<4sI", magic, 2), "Unexpected shader cache format")
    at = 8
    keys = set()
    while at < len(data):
        source, secondary, length, checksum = struct.unpack_from("<QQII", data, at)
        at += 24
        check(length and at + length <= len(data), "Truncated shader record")
        key = hash64(data[at:at + length])
        check(key & 0xffffffff == checksum, "Shader checksum failed")
        keys.add((source, secondary, key))
        at += length
    return keys


def pipelines(data):
    check(data[:8] == struct.pack("<4sI", b"XSP3", PIPELINE.size), "Unexpected pipeline format")
    at = 8
    while at < len(data):
        vs, ps, *state, v, p, blob, reserved = PIPELINE.unpack_from(data, at)
        key = hash64(data[at:at + 96])
        at += PIPELINE.size
        check(v and at + v + p + blob <= len(data) and not reserved and not state[-1], "Corrupt pipeline record")
        check(state[5] in (1, 2, 4, 8), "Invalid sample count")
        check(hash64(data[at:at + v]) == vs and (hash64(data[at + v:at + v + p]) if p else 0) == ps,
              "Pipeline bytecode checksum failed")
        at += v + p + blob
        yield key, (vs, ps, tuple(state))


def identity(folder):
    exe = (folder / "Hellboy.exe").read_bytes()
    check(IMAGE_SHA1.encode() in exe, f"Wrong game build in {folder}")
    return (hashlib.sha256(exe).hexdigest(), *(hashlib.sha256((folder / name).read_bytes()).hexdigest()
             for name in ("Hellboy.dll", "dxcompiler.dll", "dxil.dll")))


def equivalent_hosts(folders):
    """Optional capture-only host differences. Require identical renderer objects."""
    hashes = set()
    expected = None
    for folder in folders:
        host = folder / "Hellboy.exe"
        stamp = host.stat().st_mtime_ns
        objects = [BUILD / name for name in shlex.split((folder / "link.rsp").read_text())
                   if name.endswith(".obj") and Path(name).name not in
                   ("main.cpp.obj", "menu.cpp.obj", "threaded.cpp.obj")]
        check({"d3d12.cpp.obj", "compiler.cpp.obj", "shaders.cpp.obj"} <= {p.name for p in objects}
              and all(p.stat().st_mtime_ns <= stamp for p in objects), f"Stale link inputs at {folder}")
        check(expected is None or objects == expected, f"Different renderer objects at {folder}")
        expected = objects
        hashes.add(hashlib.sha256(host.read_bytes()).hexdigest())
    return hashes


def verify_unplayed(cache):
    # Play can append to a valid receipt prefix. Such appends cannot establish
    # that offline preparation covered a shader or pipeline before first use.
    check(cache.name == "cache" and cache.absolute() == cache.resolve(), "Expected an unredirected setup cache")
    verify_shaders(ASSETS, cache.parent.resolve())
    receipt = json.loads((cache / RECEIPT).read_bytes())
    check(receipt["pipelines"] and all((cache / name).stat().st_size == size
          for name, (size, _) in receipt["files"].items()), "Expected fresh setup with no runtime cache appends")


def load_baseline(cache, reference, header, programs, mapping):
    check(identity(cache.parent)[1:] == reference[1:], "Baseline title or shader compilers differ")
    verify_unplayed(cache)
    states, draws = rows(header, "kStates"), rows(header, "kDraws")
    jobs = [(i, -1, 0) for i in range(len(programs))] + rows(header, "kVariants")
    # A fresh setup writes in kDraws order. Never infer IDs from a played cache.
    records = list(pipelines((cache / "pipelines.bin").read_bytes()))
    check(len(records) == len(draws), "Expected an unplayed baseline prepared from the current recipes")
    for (vi, pi, si), (_, (vs, ps, state)) in zip(draws, records):
        check(state == states[si] and bool(ps) == (pi != -1), "Baseline order or state differs")
        for stage, index, dxil in ((0, vi, vs), (1, pi, ps)):
            if index >= 0:
                check(mapping.setdefault(jobs[index], (stage, dxil)) == (stage, dxil), "Ambiguous baseline")


def collect(cache, programs, mapping, draws, unknown, prepared):
    log = (cache.parent / "logs/hellboy.log").read_text(encoding="utf-8", errors="replace")
    check("Exit (0)" in log, f"Missing clean exit in {cache.parent}")
    recipes = variants((cache / "d3d12-variants-v1.bin").read_bytes(), programs, unknown)
    entries = shader_keys((cache / "shaders.bin").read_bytes())
    dxil_keys = {key for _, _, key in entries}
    stored = dict(pipelines((cache / "pipelines.bin").read_bytes()))
    counts = Counter()
    elapsed = Counter()
    observed = set()
    for path, guest, key, dxil, ms in SHADER_TRACE.findall(log):
        counts["shader_" + path] += 1
        elapsed["shader_" + path] += float(ms)
        observed.add(int(key, 16))
        check(int(dxil, 16) in dxil_keys, f"Uncached shader {dxil}")
        if not (recipe := recipes.get(int(key, 16))):
            continue
        expected, stage, job = recipe
        check(int(guest, 16) == expected, f"Invalid shader trace {guest}")
        pair = (stage, int(dxil, 16))
        check(mapping.setdefault(job, pair) == pair, "Different translations for the same job")
    samples = Counter()
    seen = set()
    for path, key, vs, ps, n, ms, hr in PIPELINE_TRACE.findall(log):
        counts["pipeline_" + path] += 1
        elapsed["pipeline_" + path] += float(ms)
        row = stored.get(int(key, 16))
        check(row and (row[0], row[1], row[2][5]) == (int(vs, 16), int(ps, 16), int(n))
              and int(hr, 16) == 0, f"Missing or invalid pipeline {key}")
        draws.add(row)
        seen.add(int(key, 16))
        samples[int(n)] += 1
    check(any(k.startswith("shader_") for k in counts), "No shader trace. Enable XEX_SHADER_TRACE=1")
    # Observe() precedes compilation. Shutdown can flush the final requested
    # variant before its DXIL exists. Never turn that request into a mapping.
    check(observed == set(list(recipes)[:len(observed)]), f"Variant trace mismatch in {cache}")
    for pending in list(recipes)[len(observed):]:
        print(f"{cache.parent.name} skipped unfinished trailing variant {pending:016x}")
    check(prepared or seen == set(stored), "Untraced pipelines. Use a clean capture cache.")
    msaa = re.findall(r"D3D12: MSAA (\d+)x \(asked (\d+)\)", log)
    times = " ".join(f"{k}={v}/{elapsed[k]:.3f}ms" for k, v in sorted(counts.items()))
    print(f"{cache.parent.name} MSAA {msaa} observed samples {dict(samples)} {times}")
    return entries, counts


def verify_coverage(cache, reference, observed, draws):
    verify_unplayed(cache)
    current = identity(cache.parent)
    check(current[2:] == reference[2:], "Different shader compilers in prepared build")
    print("Prepared host and title DLL SHA256:", *current[:2])
    dxil = shader_keys((cache / "shaders.bin").read_bytes())
    dxbc = shader_keys((cache / "shaders_dxbc.bin").read_bytes(), b"DXBC")
    spirv = shader_keys((cache / "shaders_spirv.bin").read_bytes(), b"SPRV")
    available = set(dict(pipelines((cache / "pipelines.bin").read_bytes())).values())
    print(f"Prepared {len(dxil)} DXIL, {len(dxbc)} DXBC, {len(spirv)} SPIR-V and {len(available)} D3D12 pipelines")
    print(f"Covered {len(observed & dxil)}/{len(observed)} DXIL keys including built-ins, "
          f"{len(draws & available)}/{len(draws)} observed pipelines")
    for key, _, code in sorted(observed - dxil):
        print(f"Missing HLSL key {key:016x} DXIL {code:016x}")
    for vs, ps, state in sorted(draws - available):
        print(f"Missing pipeline VS {vs:016x} PS {ps:016x} state {state}")
    check(observed <= dxil and draws <= available, "Incomplete warm cache")


def append_rows(header, name, additions):
    at = header.index("};", header.index(name + "[] = {"))
    return header[:at] + "".join("    {" + ", ".join(map(str, row)) + "},\n" for row in additions) + header[at:]


def merge(header, programs, mapping, draws):
    jobs = [(i, -1, 0) for i in range(len(programs))] + rows(header, "kVariants")
    states = rows(header, "kStates")
    old_draws = rows(header, "kDraws")
    extra = sorted(mapping.keys() - set(jobs))
    jobs.extend(extra)
    choices = {(1, 0): -1}
    for i, job in enumerate(jobs):
        if job in mapping:
            choices.setdefault(mapping[job], i)
    # Preserve every old job ID. Equivalent HLSL from different materials
    # can produce identical DXIL. Collapse those aliases for new draws.
    old = {(choices.get(mapping.get(jobs[v]), v), choices.get(mapping.get(jobs[p]), p) if p >= 0 else -1, st)
           for v, p, st in old_draws}
    pending = set()
    for vs, ps, state in sorted(draws):
        if (0, vs) not in choices or (1, ps) not in choices:
            print(f"Runtime fallback for VS {vs:016x} PS {ps:016x}")
            continue
        if state not in states:
            states.append(state)
        pending.add((choices[0, vs], choices[1, ps], states.index(state)))
    added = sorted(pending - old)
    start = len(rows(header, "kStates"))
    print(f"Added {len(extra)} variants, {len(states)-start} states, {len(added)} pipelines. "
          f"Totals {len(jobs)} jobs, {len(old_draws)+len(added)} pipelines.")
    header = append_rows(header, "kVariants", ((i, v, "true" if a else "false") for i, v, a in extra))
    header = append_rows(header, "kStates", states[start:])
    return append_rows(header, "kDraws", added)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("caches", type=Path, nargs="*")
    parser.add_argument("--tour", type=Path, nargs=2, metavar=("LOG", "FOLDER"),
                        help="Include completed OK rows in a QA tour log")
    parser.add_argument("--verify", type=Path, help="Compare all records against a fresh private setup cache")
    parser.add_argument("--baseline", type=Path, help="Private, unplayed setup cache for existing recipes")
    parser.add_argument("--recipes", type=Path, default=HEADER, help="Header that generated the baseline")
    parser.add_argument("--host", type=Path, action="append", default=[],
                        help="Repeat for linked capture hosts whose only differences are instrumentation")
    parser.add_argument("--output", type=Path)
    parser.add_argument("--prepared", action="store_true", help="Report only new work after private shader setup")
    args = parser.parse_args()
    if args.tour:
        log, folder = args.tour
        for line in log.read_text().splitlines():
            if line.endswith(" OK"):
                name = line.split()[0]
                check(re.fullmatch(r"[\w-]+", name), "Unexpected route name")
                args.caches.append(folder / name / "cache")
    if not args.caches:
        parser.error("No capture caches")
    if args.verify and (args.baseline or args.output or args.prepared):
        parser.error("Compare original cold captures with --verify separately from merging or replay")
    header = args.recipes.read_text(encoding="utf-8")
    programs = sources(header)
    mapping, draws, unknown, entries, total = {}, set(), set(), set(), Counter()
    reference = identity(args.caches[0].parent)
    print(f"SHA256 host, title DLL, dxcompiler, dxil: {' '.join(reference)}")
    hosts = equivalent_hosts(args.host) if args.host else {reference[0]}
    if args.host:
        print("Validated capture hosts:", *sorted(hosts))
    if args.baseline:
        load_baseline(args.baseline, reference, header, programs, mapping)
    elif args.output:
        parser.error("--output requires --baseline for deduplication")
    for cache in args.caches:
        host, *runtime = identity(cache.parent)
        # Read-only comparison can include multiple test hosts after the original
        # objects were rebuilt. Merging always requires verified link identities.
        check((host in hosts or args.verify) and tuple(runtime) == reference[1:], f"Build differs at {cache}")
        shaders, counts = collect(cache, programs, mapping, draws, unknown, args.prepared)
        entries.update(shaders)
        total.update(counts)
    print(f"{len(args.caches)} runs, {len(entries)} DXIL keys and {len(draws)} pipeline keys. {dict(total)}")
    for item in sorted(unknown):
        print(f"Unmapped {item}")
    if args.baseline:
        updated = merge(header, programs, mapping, draws)
    if args.verify:
        verify_coverage(args.verify, reference, entries, draws)
    if args.output:
        check(args.output.name == "shader_recipes.h", "Select a shader_recipes.h output path")
        args.output.write_text(updated, encoding="utf-8", newline="\n")


if __name__ == "__main__":
    try:
        main()
    except (ValueError, OSError, struct.error) as error:
        sys.exit(str(error))
