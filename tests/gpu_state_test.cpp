// Checks host/gpu_state: which scratch register writes are mirrored to memory.

#include "../host/gpu_state.h"

#include <cstdio>

static int g_failed = 0;

static void Check(const char* name, bool ok)
{
    if (!ok) { g_failed++; printf("FAIL: %s\n", name); }
}

int main()
{
    static GpuRegisterState state;
    uint32_t address = 0;

    Check("nothing mirrored before the mask is set", !state.GetScratchWriteBack(0x057C, address));

    state.WriteRegister(GpuRegisterState::kScratchAddrRegister, 0x18D1F000);
    state.WriteRegister(GpuRegisterState::kScratchUmskRegister, 0x30); // registers 4 and 5

    Check("register 4 mirrored", state.GetScratchWriteBack(0x057C, address));
    Check("register 4 address", address == 0x18D1F010);
    Check("register 5 mirrored", state.GetScratchWriteBack(0x057D, address));
    Check("register 5 address", address == 0x18D1F014);
    Check("masked-off register", !state.GetScratchWriteBack(0x0578, address));

    state.WriteRegister(GpuRegisterState::kScratchUmskRegister, 0xFFFFFFFF);
    Check("register before the range", !state.GetScratchWriteBack(0x0577, address));
    Check("register 7 mirrored", state.GetScratchWriteBack(0x057F, address));
    Check("register after the range", !state.GetScratchWriteBack(0x0580, address));

    if (g_failed == 0) printf("OK\n");
    return g_failed == 0 ? 0 : 1;
}
