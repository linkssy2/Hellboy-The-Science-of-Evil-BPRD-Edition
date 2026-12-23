"""Check XAUD 5632 against the original image written by xex_symbols --image."""
import hashlib
from pathlib import Path
import struct
import tomllib

root = Path(__file__).resolve().parents[1]
config = tomllib.loads((root / "config/audio.toml").read_text())
symbols, layout = config["symbols"], config["layout"]
assert hashlib.sha256((root / "assets/default.xex").read_bytes()).hexdigest() == (
    "70ed12cfe98b27aa6f65234b4e7f14c17723eecc5c25541f2129b419eacffc67")
image = (root / "evidence/disc-image.bin").read_bytes()
base, entry = struct.unpack_from("<II", image)
assert (base, entry) == (0x82000000, 0x8254B078)


def word(address):
    return struct.unpack_from(">I", image, 8 + address - base)[0]


def check(address, expected):
    assert word(address) == expected, f"{address:08X} expected {expected:08X}, got {word(address):08X}"


def branch(address, target, link=True):
    check(address, 0x48000000 | ((target - address) & 0x03FFFFFC) | link)


assert len(set(symbols.values())) == len(symbols)
for name, address in symbols.items():
    check(address, 0x7D8802A6)
    # The title's pdata includes both the wrapper and its length.
    assert struct.pack(">I", address) in image[0xEA2D0 + 8:0xEB000 + 8], name

branch(0x8250FB50, 0x82803498)
branch(0x8280349C, symbols["XAudioInitialize"], False)
branch(0x8250F30C, symbols["XAudioShutDown"])
branch(0x8250FB20, symbols["XAudioGetMasteringVoice"])
branch(0x823F41BC, symbols["XAudioCreateSourceVoice"])
branch(0x823F4F5C, symbols["XAudioCreateSubmixVoice"])
# XHV adds effect 127 via the extension chain. Its context is a voice engine,
# separate from the in-place effect the guest factory allocates.
check(0x82D61658, 0x823F3400)
branch(0x823F3434, 0x823F31D0)
table = config["data"]["XAudioExtensionEffects"]
check(0x823F320C, 0x3D600000 | ((table + 0x8000) >> 16))
check(0x823F3210, 0x3B8B0000 | (table & 0xFFFF))
check(table, 0x04000000)
effect = word(table + 4) + 3 * 12
check(effect, 0x7F000000)
check(effect + 8, 0x823F4BB8)
check(0x823F4DD4, 0x3960007F)
check(0x823F4BDC, 0x816B0014)
check(0x82D6D84C + 8, 0x823F4AE0)
check(0x82D6D84C + 0x18, 0x823F4C30)
branch(0x823F4C64, 0x82803858)
print("PASS XHV extension table, effect 127 guest factory and in-place processor")
branch(0x828034D0, 0x82810318)
branch(0x82803530, symbols["XAudioCreateSubmixVoiceInner"])
branch(0x8280280C, symbols["XAudioSourceVoice_StartInner"])
branch(0x8289D5F0, symbols["XAudioSourceVoice_FlushPackets"], False)
branch(0x823F3CDC, symbols["XAudioSourceVoice_Start"])
for name, offset, target in (
        ("RegisterRenderCallback", 0x64, 0x8280AF38), ("UnregisterRenderCallback", 0x50, 0x8280BA08),
        ("RegisterEffects", 0x5C, 0x8280E508), ("UnregisterEffects", 0x5C, 0x8280E528),
        ("StartDeferredVoices", 0x48, 0x8280BCA0)):
    branch(symbols["XAudio" + name] + offset, target)
check(symbols["XAudioVoice_GetVolume"] + 0x28, 0xC01E008C)
check(symbols["XAudioVoice_SetVolume"] + 0x34, 0xD3FF008C)

for name, slot in layout.items():
    if "Slot_" not in name:
        continue
    source = name.startswith("XAudioSourceSlot_")
    method = name.replace("XAudioSourceSlot_", "XAudioSourceVoice_").replace("VoiceSlot_", "Voice_")
    wrapper = {"XAudioVoice_GetFormat": 0x82802D50, "XAudioSourceVoice_SubmitBuffer": 0x82802728}.get(method)
    if wrapper is None:
        wrapper = symbols[method]
    instructions = [word(wrapper + i) for i in range(0, 0x50, 4)]
    assert (0x816B0000 | slot) in instructions, name
    assert ((0x807E0000 | layout["XAudio_VoiceSourcePart"]) in instructions) == source, name
    table = 0x82098C50 if source else 0x82098D28
    assert 0x827FF000 <= word(table + slot) < 0x82840000, name
print(f"PASS {len(symbols)} distinct XAUD functions and all wrapper slots")

check(0x82098C50 + layout["XAudioSourceSlot_SubmitPacket"], 0x82808F18)
branch(0x82808F1C, 0x82808680, False)
check(0x828088D8, 0x817A0000 | layout["XAudio_PacketContext"])
check(0x828088E0, 0x917E0024)
check(0x8280A2D4, 0x81590024)
check(0x8280FA4C, 0x817F0000 | layout["XAudio_SourceDoneContext"])
check(0x8280FA90, 0x817F0000 | layout["XAudio_SourceDoneCallback"])
assert layout["XAudio_PacketPositionPointer"] == 1
check(0x82098C50 + layout["XAudioSourceSlot_SetPacketPosition"], 0x828095F0)
check(0x82809600, 0x7C9B2378)
check(0x82809654, 0x817B0000)
check(0x82809660, 0x7D6B4B96)
check(0x82809668, 0x917E0078)
print("PASS packet callback, context, pointer-based PCM seek")

check(0x8280F4A8, 0x81630000 | layout["XAudio_SourceOutput"])
check(0x8280F4AC, 0x9164001C)
check(0x8282FA9C, 0x809C001C)
check(0x8282FAA0, 0x816B0000 | layout["XAudioVoiceSlot_SetVoiceOutput"])
check(0x8280EF6C, 0x2B0B0000 | layout["XAudio_SourceXma"])
for name, size, target in (("Float", 4, 0x828213A8), ("Pcm8", 1, 0x82823F48)):
    index = layout["XAudio_Source" + name]
    check(0x82098CC8 + 4 * index, size)
    check(0x82098E48 + 20 * index, target)
check(0x8282167C, 0x7DA6442E)
check(0x82824240, 0x7C8930AE)
check(0x828105A8, 0x616B0000 | layout["XAudio_SubmixFixedRate"])
check(0x8280CCB4, 0x81780000 | layout["XAudio_InitializeEffects"])
assert layout["XAudio_DefaultMap"] == layout["XAudio_ReverbNative"] == layout["XAudio_OutputRamp"] == 1
branch(0x8282FB60, 0x82803D60)
check(0x8281197C, 0xC1BF0028)
check(0x82811988, 0xC1BF002C)
check(0x82800DA0, 0xC01F0004)
check(0x82800DAC, 0xEC0D0028)
check(0x82800E28, 0xD1BF0004)
print("PASS source routing, encoding types, rate, effects, default map, packed reverb, gain ramp")

header = root / "generated/game/image_symbols.h"
if header.exists():
    definitions = set(header.read_text().splitlines())
    for name, address in symbols.items():
        assert f"#define SUB_{name} sub_{address:08X}" in definitions, name
    for name, value in layout.items():
        assert f"#define XDK_{name} 0x{value:X}" in definitions, name
    print(f"PASS generated header contains all {len(symbols)} functions and {len(layout)} layout fields")
