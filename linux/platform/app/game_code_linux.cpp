#include "app/app.h"
#include "cpu/dispatch.h"
#include "cpu/ppc_ops.h"
#include "core/log.h"
#include "kernel/crypto.h"
#include <fstream>

extern const char kImageSha1[];

// Verify ELF interposition before boot, then dispatch directly to the guest body.
PPC_EXTERN_FUNC(__imp__sub_8254B078);
PPC_FUNC(sub_8254B078) {
    LOGR("Hellboy: entering disc module");
    __imp__sub_8254B078(ctx, base);
}

namespace app {
std::string Sha1(const std::vector<uint8_t>& data) {
    alignas(8) uint8_t ctx[128];
    uint8_t digest[20];
    crypto::ShaInit(ctx);
    crypto::ShaUpdate(ctx, data.data(), data.size());
    crypto::ShaFinal(ctx, digest);
    std::string hex;
    for (uint8_t b : digest) {
        hex += "0123456789abcdef"[b >> 4];
        hex += "0123456789abcdef"[b & 15];
    }
    return hex;
}

bool FindGame(GameFiles& game) {
    game.dir = ExeDir().parent_path() / "assets";
    std::ifstream file(game.dir / "default.xex", std::ios::binary);
    game.xex.resize(15642624);
    return file.read(reinterpret_cast<char*>(game.xex.data()), game.xex.size()) && file.peek() == EOF;
}

bool PrepareGameCode(const GameFiles& game) {
    return Sha1(game.xex) == kImageSha1 &&
           dispatch::Load(ExeDir() / "Hellboy.so", "", 0x8254B078, sub_8254B078);
}
}  // namespace app
