#pragma once
#include <cstdint>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#include "scimitar/x87.h"

namespace scimitar {

class GuestMemory;

// i386 register state for one guest thread. Generated code reads and writes
// these fields directly; condition flags are materialised only when needed.
struct Context {
    uint32_t eax = 0, ecx = 0, edx = 0, ebx = 0;
    uint32_t esp = 0, ebp = 0, esi = 0, edi = 0;
    uint32_t eflags = 0x202;  // IF set, reserved bit 1 set
    uint8_t df = 0;           // direction flag (cld/std), used by string instructions

    // On arm64 the vector member makes the compiler keep a register's local copy
    // in one vector register; as bytes alone it is cut into pieces.
#if defined(__aarch64__)
    union alignas(16) Xmm { uint8x16_t v; uint8_t b[16]; };
#else
    struct alignas(16) Xmm { uint8_t b[16]; };
#endif
    Xmm xmm[8] = {};
    uint32_t mxcsr = 0x1f80;
    X87 fpu;

    GuestMemory* mem = nullptr;
    // Windows code addresses its thread environment block through fs (SEH
    // frames at fs:[0], TLS at fs:[0x2c]): the guest address fs points to.
    uint32_t fs_base = 0;
};

}  // namespace scimitar
