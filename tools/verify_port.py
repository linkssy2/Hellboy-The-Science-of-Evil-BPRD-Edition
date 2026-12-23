"""Check the generated Hellboy entry points, jump tables and graphics bindings."""
from pathlib import Path
import re
import struct
import tomllib

root = Path(__file__).resolve().parents[1]
game = tomllib.loads((root / "config/game.toml").read_text())
graphics = tomllib.loads((root / "config/graphics.toml").read_text())
image = (root / "evidence/disc-image.bin").read_bytes()
base, entry = struct.unpack_from("<II", image)
assert (base, entry) == (0x82000000, game["xex"]["entry"])
assert game["xex"]["title"] == 0x4B4E07D3
output = root / game["xex"]["out"]
mapping = (output / "ppc_func_mapping.cpp").read_text()
imports = mapping.split("const PPCImport PPCImports[] = {", 1)[1].split("};", 1)[0]
requested = {(lib, int(n)) for lib, n in re.findall(r'\{"([^"]+)", (\d+)\}', imports)}
assert len(requested) == 315
registered = {}
for directory in ("sdk/runtime", "src/common"):
    for source in (root / directory).rglob("*.cpp"):
        for kind, ordinal in re.findall(r"\b(KERNEL|XAM)_EXPORT\(\s*(0x[\da-fA-F]+|\d+)\s*,", source.read_text(encoding="utf-8")):
            key = ("xam.xex" if kind == "XAM" else "xboxkrnl.exe", int(ordinal, 0))
            assert key not in registered, (key, source, registered.get(key))
            registered[key] = source
assert requested <= registered.keys(), requested - registered.keys()
print("PASS 315 generated imports have unique SDK or host registrations")
for address in (entry, 0x82146840):  # boot calls this .xidata stub indirectly
    assert f"{{0x{address:08X}u, sub_{address:08X}," in mapping, hex(address)


def read(address, fmt):
    return struct.unpack_from(">" + fmt, image, 8 + address - base)


switches = {s["at"]: set(s["targets"]) for s in game["switch"]}
for branch, table, fmt, origin in (
    (0x8215E77C, 0x8215E780, "12I", 0),
    (0x825F98F4, 0x82055838, "15H", 0x825F957C),
    (0x826DC1E8, 0x82085CD0, "16H", 0x826DBCC0),
):
    assert read(branch, "I") == (0x4E800420,), hex(branch)
    assert switches[branch] == {origin + n for n in read(table, fmt)}, hex(branch)
print("PASS entry, indirect boot stub and three disc jump tables")

header = set((output / "image_symbols.h").read_text().splitlines())
for name, address in graphics["symbols"].items():
    assert f"#define SUB_{name} sub_{address:08X}" in header, name
for name, value in graphics["layout"].items():
    assert f"#define XDK_{name} 0x{value:X}" in header, name
# Hellboy issues Signal inside a tiling region while turning the chapter page.
assert "#define XDK_PredicatedTilingReplay 0x1" not in header
print("PASS generated D3D bindings and merged tiling configuration")
