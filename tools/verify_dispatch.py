"""Audit Hellboy's generated instruction records and the two unresolved bctr sites.

Run with Python 3.11+ after build.cmd. The release tools load the original
XEX and the local SDK decodes it again without launching the game.
"""
import hashlib
from pathlib import Path
import re
import struct
import subprocess
import tempfile
import tomllib

if not __debug__:
    raise SystemExit("Run without -O to enable the verifier's assertions")
root = Path(__file__).resolve().parents[1]
game = tomllib.loads((root / "config/game.toml").read_text())
config = game["xex"]
xex = root / config["path"]
out = root / config["out"]
assert hashlib.sha256(xex.read_bytes()).hexdigest() == "70ed12cfe98b27aa6f65234b4e7f14c17723eecc5c25541f2129b419eacffc67"

# Keep the temporary decoder and loaded image outside the generated partitions.
build = root / "out/build/release"
cache = (build / "CMakeCache.txt").read_text(encoding="utf-8")
clang = Path(re.search(r"^CMAKE_LINKER:FILEPATH=(.+)$", cache, re.M)[1]).with_name("clang++.exe")
sdk = root / "sdk/tools/recomp"
start, end = 0x82100000, 0x82D5ABA8
with tempfile.TemporaryDirectory(prefix="hellboy-dispatch-") as tmp:
    subprocess.run([build / "xex_symbols.exe", "--image", xex, "--out", "image.bin"], cwd=tmp, check=True)
    image = (Path(tmp) / "image.bin").read_bytes()
    assert hashlib.sha256(image).hexdigest() == "d7a4ebc5de4ee4772d6ca2698479b46ce91938b4b8615c144da5a2756940202e"
    base, entry = struct.unpack_from("<II", image)
    assert (base, entry) == (0x82000000, 0x8254B078)
    assert config["entry"] == entry and config["title"] == 0x4B4E07D3
    decoder = Path(tmp) / "decode.exe"
    subprocess.run([clang, "-std=c++20", "-O2", "-fuse-ld=lld", "-I", sdk, sdk / "ppc_decode.cpp",
                    "-x", "c++", "-", "-o", decoder], cwd=tmp, check=True, text=True, input=f"""
#include "ppc_decode.h"
#include <cstdio>
int main() {{
    FILE* f;
    if (fopen_s(&f, "image.bin", "rb") || std::fseek(f, {8 + start - base}, SEEK_SET)) return 1;
    for (uint32_t pc = {start}u; pc < {end}u; pc += 4) {{
        uint32_t word;
        if (std::fread(&word, 4, 1, f) != 1) return 1;
        word = __builtin_bswap32(word);
        std::puts(ppc::Text({{pc, word, ppc::Decode(word)}}).c_str());
    }}
}}
""")
    native = subprocess.check_output([decoder], cwd=tmp).splitlines()
    assert len(native) * 4 == end - start


def read(addr, fmt="I"):
    return struct.unpack_from(">" + fmt, image, 8 + addr - base)


def address(high, low, dest=4):
    # addis r11,r0,hi followed by addi dest,r11,signed_lo.
    assert read(high)[0] >> 16 == 0x3D60 and read(low)[0] >> 16 == 0x380B | (dest << 5)
    return (read(high + 2, "H")[0] << 16) + read(low + 2, "h")[0]


# sub_82423AF8 swaps a pointer in a zero-initialized slot and returns the old one.
assert read(0x82423AF8, "6I") == (0x3D6082DA, 0x546A103A, 0x396BFB10, 0x7C6A582E, 0x7C8A592E, 0x4E800020)
assert read(0x82D9FB10, "7I") == (0,) * 7
assert read(0x82423E50, "10I") == (0x3D4082DA, 0x546B103A, 0x394AFB10, 0x38600000, 0x7D6B502E,
                                   0x2B0B0000, 0x4D9A0020, 0x7C832378, 0x7D6903A6, 0x4E800420)
assert read(0x8249BD6C, "2I") == (0x38800000, 0x38600006)  # caller passes slot 6, argument 0
setters = [0x8215EAD4, 0x8215EAE4, 0x8215EAF4, 0x8215EB04, 0x8215EB10,
           0x8215EB1C, 0x8215EB2C, 0x824B8284, 0x824B82A0]
callbacks = {}
for call, slot in zip(setters, [0, 1, 2, 3, 4, 5, 6, 4, 5], strict=True):
    if call in (0x8215EB10, 0x8215EB1C):
        assert read(call - 8, "2I") == (0x38800000, 0x38600000 | slot)
        continue
    if call == 0x824B82A0:
        assert read(call - 4)[0] == 0x38600005
        callbacks[slot] = address(call - 20, call - 12)
    else:
        assert read(call - 8)[0] == 0x38600000 | slot
        callbacks[slot] = address(call - 12, call - 4)
assert callbacks[6] == 0x8215E518 and read(callbacks[6], "2I") == (0x38600000, 0x4E800020)
destinations = set(callbacks.values())
for slot in range(4):  # first four registered callbacks are .xidata thunks
    stub = callbacks[slot]
    assert read(stub + 8, "2I") == (0x7D6903A6, 0x4E800420)
    destinations.add(address(stub, stub + 4, dest=11))

# r4 selects a 12-byte shader register descriptor. The wrapper forwards r4 unchanged.
assert read(0x827BD864, "3I") == (0x7C7F1B78, 0x7CA32B78, 0x80BF0000)
wrapper_args = {  # direct call -> last write of r4 (instruction VA, word)
    0x827AD0F0: (0x827AD0E8, 0x809B0050), 0x827AD1E8: (0x827AD1E0, 0x809A0000),
    0x827BE290: (0x827BE288, 0x7FC4F378), 0x827BE490: (0x827BE480, 0x3880000B),
    0x827CC8E8: (0x827CC8E4, 0x809DFC70), 0x827E2C04: (0x827E2BF4, 0x38800000),
    0x827E2DBC: (0x827E2DAC, 0x38800000), 0x827F4A84: (0x827F4A7C, 0x7F84E378),
    0x827F4BF4: (0x827F4BE8, 0x7EE4BB78),
}
for site, word in wrapper_args.values():
    assert read(site)[0] == word, hex(site)
assert read(0x827E2120, "7I") == (0x3D608209, 0x1D44000C, 0x396B7A00, 0x396B0008,
                                  0x7D6A582E, 0x7D6903A6, 0x4E800420)
table = 0x82097A00
records = [read(table + i * 12, "3I") for i in range(48)]
assert [i for i, (_, _, target) in enumerate(records) if not target] == [4]
assert read(records[4][0], "3s") == (b"EI\0",)
assert hashlib.sha256(read(table + 48 * 12, "15s")[0]).hexdigest() == "8f4365b0ad3890b5d4d06646396cc3fe2db17ce14e0e5fd5ce5fa89e756dadd7"
targets = {t for _, _, t in records if t}
assert len(targets) == 17
mapping = (out / "ppc_func_mapping.cpp").read_bytes()
mapped = {int(a, 16) for a in re.findall(rb"\{0x([A-F0-9]{8})u, sub_\1, __imp__sub_\1\}", mapping)}
required = destinations | targets | {0x82423AF8, 0x82423E50, 0x827BD850, 0x827E2120}
assert required <= mapped, [hex(a) for a in required - mapped]

# Compare every addressed comment, including repeated copies of inlined routines.
switches = {s["at"]: set(s["targets"]) for s in game["switch"]}
assert switches == {
    0x8215E77C: set(read(0x8215E780, "12I")),
    0x825F98F4: {0x825F957C + n for n in read(0x82055838, "15H")},
    0x826DC1E8: {0x826DBCC0 + n for n in read(0x82085CD0, "16H")},
}
tails = {0x82423E74, 0x827E2138}
calls = {f"bl 0x{a:08X}".encode(): set() for a in (0x82423AF8, 0x82423E50, 0x827BD850, 0x827E2120)}
seen = bytearray(len(native))
sites = set()
bodies = set()
comments = 0
for part in range(config["partitions"]):
    path = out / f"ppc_recomp.{part}.cpp"
    data = path.read_bytes()
    bodies.update(int(a, 16) for a in re.findall(rb"PPC_(?:UNOPTIMISED_)?FUNC\(__imp__sub_([A-F0-9]{8})\) {", data))
    before = comments
    for m in re.finditer(rb"// ([A-F0-9]{8}) ([^\r\n]+)", data):
        va, text = int(m[1], 16), m[2]
        assert start <= va < end and not va % 4, hex(va)
        i = (va - start) // 4
        assert text == native[i], f"{path.name} {va:08X} generated {text!r}, native {native[i]!r}"
        comments += 1
        seen[i] = 1
        if text in calls:
            calls[text].add(va)
        if va not in tails and va not in switches:
            continue
        sites.add(va)
        assert text == b"bcctr 20, 0"
        code = data[m.end():data.index(b"\n}", m.end())].strip()
        if va in tails:
            assert b"ctx.ctr = ctr; [[clang::musttail]] return ppc_jump_ctr(ctx, base);" in code.splitlines()[0], hex(va)
        else:
            assert code.startswith(b"switch (uint32_t(ctr)) {")
            cases = re.findall(rb"case 0x([0-9A-F]+)u: .*?goto loc_\1;", code.split(b"default:", 1)[0])
            assert {int(a, 16) for a in cases} == switches[va], hex(va)
    assert comments > before, path
assert sites == tails | switches.keys()
assert required <= bodies, [hex(a) for a in required - bodies]
assert calls[b"bl 0x82423AF8"] == set(setters)
assert calls[b"bl 0x82423E50"] == {0x8249BD74} and calls[b"bl 0x827E2120"] == {0x827BD870}
assert calls[b"bl 0x827BD850"] == wrapper_args.keys()
print(f"PASS {comments} comments, {sum(seen)} unique addresses, {config['partitions']} partitions")
print(f"PASS {len(switches)} configured local switches and two generated CTR tail calls")
print("PASS 82423E74 slots 0..6, nine registration calls, four thunks, null return and direct caller slot 6")
print("PASS 827E2138 shader table, 47 non-null entries, 17 mapped targets, null EI at index 4")
print("PASS nine direct wrapper calls, three immediate indices (11, 0, 0), six dynamic")
print("Limits: no proof of runtime indices, later writes, C++ lowering or live execution")
