#pragma once

// Keep the host's libc ABI, especially jmp_buf. The SDK's freestanding
// csetjmp and PPC_GAME_CODE branch target the Windows DLL ABI.
#include "cpu/ppc_ops.h"

// Each ELF image owns its __imp__ bodies. A host override may interpose
// on the ordinary name, while calls through the original body stay local.
#undef PPC_HOST_EXPORT
#undef PPC_WEAK_FUNC
#define PPC_HOST_EXPORT __attribute__((visibility("protected")))
#define PPC_WEAK_FUNC(name, impl) \
    extern "C" __attribute__((weak, alias(#impl), visibility("default"))) \
    void name(PPCContext& __restrict ctx, uint8_t* base);
