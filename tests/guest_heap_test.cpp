// Checks host/guest_heap.h.

#include "../host/guest_heap.h"

#include <cstdio>

static int g_failed = 0;

static void Check(const char* name, bool ok)
{
    if (!ok) { g_failed++; printf("FAIL: %s\n", name); }
}

int main()
{
    constexpr uint32_t kGap = GuestHeap::kGap;
    GuestHeap heap(0xA0000000, 0xA0100000);

    uint32_t a = heap.Allocate(0x10000);
    uint32_t b = heap.Allocate(0x10000);
    uint32_t c = heap.Allocate(0x10000);
    Check("first at the start", a == 0xA0000000);
    Check("gap after each", b == a + 0x10000 + kGap && c == b + 0x10000 + kGap);

    Check("unknown address", heap.Free(b + 4) == 0);
    Check("free returns the size", heap.Free(b) == 0x10000);
    Check("double free", heap.Free(b) == 0);
    Check("hole is reused", heap.Allocate(0x8000) == b);

    uint32_t aligned = heap.Allocate(0x1000, 0x20000);
    Check("alignment", aligned != 0 && (aligned & 0x1FFFF) == 0);
    Check("too large", heap.Allocate(0x100000) == 0);

    // Everything merges back into one block, whatever the order.
    heap.Free(b); heap.Free(aligned); heap.Free(a); heap.Free(c);
    uint32_t all = heap.Allocate(0x100000 - kGap);
    Check("blocks merge", all == 0xA0000000);

    // A heap that ends at the top of the address space must not overflow.
    GuestHeap top(0xFFFF0000, 0xFFFFF000);
    Check("no overflow", top.Allocate(0xFFFFF000) == 0);

    if (g_failed == 0) printf("OK\n");
    return g_failed == 0 ? 0 : 1;
}
