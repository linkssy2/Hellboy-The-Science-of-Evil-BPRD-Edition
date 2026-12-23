// Exercise the real guest exports and frame parser. Without libav each complete
// mono frame emits four blocks of silence, so offsets expose skipped or stale frames.
#include <cassert>
#include <cstdio>
#include "audio/xma_decoder.cpp"
#include "audio/xma.cpp"

namespace audio { const Av* Libav() { return nullptr; } }
namespace logx { void Write(Level, const char*, ...) {} }
namespace mem {
uint32_t AllocSystem(uint32_t, uint32_t) { return 0x80; }
void FreeSystem(uint32_t) {}
uint32_t VirtualFromPhysical(uint32_t address) { return address; }
}
namespace kernel {
uint8_t* g_base = nullptr;
ExportFn exports[0x240]{};
void RegisterExport(Library library, uint32_t ordinal, ExportFn fn) {
    assert(library == Library::Kernel && ordinal < std::size(exports) && !exports[ordinal]);
    exports[ordinal] = fn;
}
}

static uint32_t call(uint32_t ordinal, uint32_t first, uint32_t second = 0) {
    PPCContext ctx{};
    ctx.r[3] = first;
    ctx.r[4] = second;
    assert(kernel::exports[ordinal]);
    kernel::exports[ordinal](ctx, kernel::g_base);
    return uint32_t(ctx.r[3]);
}

static void test_final_packet(uint32_t marker, uint32_t start, uint32_t length) {
    // Two observed splits in Media_x3.rkv. At 16377 even the length straddles
    // the boundary. Plant a plausible length in padding to catch extra frames.
    constexpr uint32_t bytes = audio::XmaDecoder::kPacketBytes;
    uint8_t first[bytes]{}, last[bytes]{}, header[2]{};
    audio::WriteBits(first, 32, start - 32, 15);
    audio::WriteBit(first, start - 1, 1);
    audio::WriteBits(header, 0, length, 15);
    const uint32_t available = std::min(15u, bytes * 8 - start);
    audio::CopyBits(first, start, header, 0, available);
    audio::WriteBits(last, 6, marker, 15);
    audio::CopyBits(last, 32, header, available, 15 - available);
    audio::WriteBits(last, 32 + length - (bytes * 8 - start), 20, 15);

    audio::XmaDecoder decoder(32000, 1);
    std::vector<int16_t> pcm;
    decoder.Packet(last, pcm);
    assert(pcm.empty()); // no open frame
    decoder.Packet(first, pcm);
    assert(pcm.size() == 512);
    decoder.Packet(last, pcm);
    assert(pcm.size() == 1024); // exactly one continuation, no padding
    decoder.Packet(last, pcm);
    assert(pcm.size() == 1024);
    decoder.Packet(first, pcm);
    decoder.Jump();
    decoder.Packet(last, pcm);
    assert(pcm.size() == 1536); // a seek abandons the split frame
}

static void test_packet_padding() {
    // Like mus_c1_a1_01.xma, end a packet on a short frame followed by
    // plausible lengths in padding. A later packet is still a valid input.
    uint8_t packet[audio::XmaDecoder::kPacketBytes]{};
    audio::WriteBits(packet, 32, 62, 15);
    audio::WriteBits(packet, 94, 144, 15);
    audio::XmaDecoder decoder(48000, 2);
    std::vector<int16_t> pcm;
    decoder.Packet(packet, pcm);
    assert(pcm.size() == 512 * 2);
    audio::WriteBit(packet, 93, 1);
    decoder.Packet(packet, pcm);
    assert(pcm.size() == 3 * 512 * 2);
}

int main() {
    for (uint32_t marker : {0x4000u, 0x7FFFu}) {
        test_final_packet(marker, 15861, 1239);
        test_final_packet(marker, 16377, 295);
    }
    std::puts("PASS XMA final packet markers, split frame and length, ignored padding and abandoned frame");
    test_packet_padding();
    std::puts("PASS XMA1 last-frame bit prevents decoding trailing padding and preserves following packets");
    uint8_t memory[16384]{};
    kernel::g_base = memory;
    constexpr uint32_t init = 0x100, input = 0x800, packet = audio::XmaDecoder::kPacketBytes;
    constexpr uint32_t seek = 0x237, tell = 0x238, fail = 0x80004005;
    assert(call(0x224, 4) == 0);
    const auto handle = kernel::R32(4);
    assert(call(seek, handle, 32) == fail); // uninitialized
    kernel::W32(init, input);
    kernel::W32(init + 4, 2);
    kernel::W32(init + 8, input + packet * 2);
    kernel::W32(init + 12, 1);
    kernel::W32(init + 0x14, 0x2000);
    kernel::W32(init + 0x18, 24);
    assert(call(0x225, handle, init) == 0);
    assert(call(tell, handle) == 32);

    auto* data = memory + input;
    audio::WriteBits(data, 32, 20, 15);
    audio::WriteBits(data + packet, 6, 5, 15); // continuation then two frames
    audio::WriteBits(data + packet, 37, 20, 15);
    audio::WriteBit(data + packet, 56, 1);
    audio::WriteBits(data + packet, 57, 20, 15);
    audio::WriteBits(data + packet * 2, 32, 20, 15);
    assert(call(0x22E, handle) == 0);
    assert(call(0x227, handle) == 0); // queue one frame with no output space
    assert(call(0x228, handle) == 0);
    assert(call(tell, handle) == packet * 8 + 32);

    constexpr auto offset = packet * 8 + 57;
    assert(call(seek, handle, offset) == 0);
    assert(call(seek, handle, packet * 16) == fail);
    assert(call(seek, handle, UINT32_MAX) == fail);
    assert(call(tell, handle) == offset);
    assert(call(0x22C, handle) == 0);
    assert(call(0x227, handle) == 0);
    assert(call(0x229, handle) == 4); // only the requested frame survived
    assert(call(0x22F, handle) == 0);
    assert(call(tell, handle) == 32);
    assert(call(seek, handle, packet * 8) == fail); // second input only has one packet
    assert(call(0x230, handle) == 0);
    assert(call(0x229, handle) == 8);
    assert(call(0x226, handle) == 0);
    assert(call(seek, handle, 32) == fail && call(tell, handle) == 0);
    std::puts("PASS XMA bit seek, pending PCM discard, packet continuation, input switch, invalid offsets and handles");
}
