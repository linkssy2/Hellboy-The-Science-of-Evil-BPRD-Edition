"""Run from project root after xex_symbols --image. Checks disc code and global material shaders."""
from pathlib import Path
import hashlib,struct,tomllib,re
layout = tomllib.loads(Path("config/resources.toml").read_text())["layout"]
image = Path("evidence/disc-image.bin").read_bytes()
base,entry = struct.unpack_from("<II",image)
assert (base,entry)==(0x82000000,0x8254B078)
print(f"Disc image base={base:08X} entry={entry:08X} sha256={hashlib.sha256(image).hexdigest()}")
def u32(va, end=base+len(image)-8):
    assert base <= va <= end-4
    return struct.unpack_from(">I",image,8+va-base)[0]
for key,op,va in [
    ("Texture_FetchConstant",0x80650000,0x8256BA40),
    ("VertexDeclaration_Count",0x93DF0000,0x8255BD3C),
    ("VertexDeclaration_Elements",0x395F0000,0x8255BD78),
    ("IndexBuffer_Format",0x81760000,0x82563B1C),
    ("IndexBuffer_Address",0x81160000,0x82563B30),
    ("Query_Device",0x83FD0000,0x8257D28C),
    ("Query_Type",0x817D0000,0x8257D2B0),
    ("VertexShader_Code",0x93DF0000,0x8255B978),
    ("VertexShader_Container",0x387E0000,0x8255E868),
    ("VertexShader_LiteralBase",0x815F0000,0x8255B9B8),
    ("VertexShader_Literals",0x357D0000,0x8255BAF8),
    ("PixelShader_Code",0x93BF0000,0x8255E748),
    ("PixelShader_Container",0x387F0000,0x8255E6C8),
    ("PixelShader_LiteralBase",0x813D0000,0x82578BE8),
    ("PixelShader_Literals",0x397D0000,0x8255B7EC),
    ("ShaderInfo_ProgramControl",0x825C0000,0x82578B84),
    ("ShaderInfo_ContextMisc",0x821C0000,0x82578B88),
    ("ShaderInfo_Interpolators",0x815E0000,0x825785C0),
    ("VertexInfo_Skip",0x815E0000,0x825785E8),
    ("VertexInfo_ElementCount",0x817E0000,0x825785E4),
    ("PixelInfo_Inputs",0x3B870000,0x8257860C)
]:
    assert u32(va) == op+layout[key],(key,hex(va),hex(u32(va)),hex(op+layout[key]))
    print(f"PASS {va:08X} {u32(va):08X} {key}")
assert u32(0x82563B58)==0x54EB0802 and layout['IndexBuffer_Endian']==29
assert u32(0x8257D56C)==0x2B160000+4*layout['Query_ResultWords']
assert 4*(u32(0x825785F8)-0x396B0000)==layout['VertexInfo_Elements']
assert u32(0x825785E0)==0x555ADEFE and 'VertexInfo_OutputCount' not in layout
assert u32(0x82578B64)==0x815D0000+layout['PixelShader_Container']+layout['Shader_Info']
assert u32(0x82578BF0)==0x814A0000+layout['PixelShader_Container']+layout['ShaderInfo_Code']
assert u32(0x82578C1C)==0x814A0000+layout['PixelShader_Container']+layout['ShaderInfo_CodeSize']
print("PASS index endian, query size, element offset, shader info, code and output method")

def shaders(data, origin=0):
    def word(offset, limit=len(data)):
        assert 0 <= offset <= limit - 4 <= len(data) - 4
        return struct.unpack_from(">I", data, offset)[0]

    for m in re.finditer(rb"\x10\x2a\x11[\x00\x01]", data):
        pos = m.start()
        header = word(pos)
        assert header >> 8 == layout["Shader_Magic"]
        vertex = header & 1
        end = pos + word(pos + 4)
        physical = word(pos + 8)
        assert pos % 4 == end % 4 == 0 and pos + 0x24 <= end <= end + physical <= len(data)
        info = pos + word(pos + layout["Shader_Info"], end)
        assert pos + 0x24 <= info <= end - 0x20 and info % 4 == 0
        code = word(info + layout["ShaderInfo_Code"], end)
        size = word(info + layout["ShaderInfo_CodeSize"], end)
        assert code % 4 == size % 12 == 0 and size > 0 and code + size <= physical
        links = word(info + layout["ShaderInfo_Interpolators"], end) >> 5 & 31
        if vertex:
            skip = word(info + layout["VertexInfo_Skip"], end)
            elements = word(info + layout["VertexInfo_ElementCount"], end)
            assert elements <= 64
            start = info + layout["VertexInfo_Elements"] + (skip + elements) * 4
        else:
            start = info + layout["PixelInfo_Inputs"]
        assert links <= 16 and info <= start <= start + links * 4 <= end
        if origin:
            print(f"PASS {origin+pos:08X} {'VS' if vertex else 'PS'} info={origin+info:08X} size={size:04X} links={links}")
        yield vertex, hashlib.sha256(data[end + code:end + code + size]).digest()


def entries(archive):
    magic, count, names, _, _, _, table, size = struct.unpack_from("<4s7I", archive)
    strings = table + count * 32
    assert magic == b"RKV4" and strings + names <= table + size <= len(archive)
    for at in range(table, strings, 32):
        index, _, offset, _, length, packed = struct.unpack_from("<6I", archive, at)
        assert index < names and offset + packed <= len(archive)
        terminator = archive.index(b"\0", strings + index, strings + names)
        name = archive[strings + index:terminator].decode("ascii")
        yield name, archive[offset:offset + packed], length


def decompress(data, length):
    if len(data) == length:
        return data
    # Type 2 entries in global_X3.rkv use an LZF stream.
    assert data[0] == 2 and length <= 0x100000
    out = bytearray()
    pos = 1
    while pos < len(data):
        op = data[pos]
        pos += 1
        if op < 32:
            out += data[pos:pos + op + 1]
            pos += op + 1
        else:
            run = op >> 5
            if run == 7:
                run += data[pos]
                pos += 1
            distance = ((op & 31) << 8) + data[pos] + 1
            pos += 1
            assert distance <= len(out)
            for _ in range(run + 2):
                out.append(out[-distance])
        assert len(out) <= length
    assert len(out) == length and pos == len(data)
    return out


def verify(data, origin=0):
    count = [0, 0]
    for stage, digest in shaders(data, origin):
        count[stage] += 1
        unique.add((stage, digest))
    return count


unique = set()
assert verify(image[8:], base) == [7, 8]
print("PASS 8 vertex, 7 pixel shader containers in loaded disc XEX")
unique.clear()
packages = Path("assets/Packages_X3.rkv").read_bytes()
data, length = next((data, length) for name, data, length in entries(packages) if name == "global_X3.rkv")
assert len(data) == length
files = vs = ps = 0
for name, part, length in entries(data):
    if name.endswith(".mfb"):
        pixel, vertex = verify(decompress(part, length))
        assert pixel + vertex > 0, name
        files += 1
        vs += vertex
        ps += pixel
assert (files, vs, ps, len(unique)) == (97, 509, 508, 807)
print(f"PASS global_X3.rkv: {files} .mfb files, {vs} vertex, {ps} pixel, {len(unique)} distinct stage/microcode pairs")
