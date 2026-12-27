// Checks host/ppc_extra_ops.h. Guest lanes are given in guest (big-endian)
// order and stored reversed, as the recompiled code does.

#include "ppc_context.h"

#include <cstdio>
#include <vector>

static int g_failed = 0;

template<typename T>
static PPCVRegister V(std::vector<T> guest)
{
    PPCVRegister v{};
    const size_t n = 16 / sizeof(T);
    for (size_t i = 0; i < n; i++) reinterpret_cast<T*>(&v)[n - 1 - i] = guest[i % guest.size()];
    return v;
}

template<typename T>
static void Check(const char* name, const PPCVRegister& actual, std::vector<T> guest)
{
    const PPCVRegister expected = V<T>(guest);
    if (memcmp(&actual, &expected, 16) != 0) { g_failed++; printf("FAIL: %s\n", name); }
}

static void Check(const char* name, bool ok)
{
    if (!ok) { g_failed++; printf("FAIL: %s\n", name); }
}

int main()
{
    PPCVRegister d{};
    using H = int16_t; using UH = uint16_t; using B = int8_t; using UB = uint8_t; using W = int32_t; using UW = uint32_t;

    PPC_vslh(d, V<UH>({ 0x8001, 3 }), V<UH>({ 1, 0x12 })); Check<UH>("vslh", d, { 2, 12 });
    PPC_vsrh(d, V<UH>({ 0x8000, 4 }), V<UH>({ 15, 17 })); Check<UH>("vsrh", d, { 1, 2 });
    PPC_vsrah(d, V<H>({ -32768, 16 }), V<UH>({ 15, 2 })); Check<H>("vsrah", d, { -1, 4 });
    PPC_vsrab(d, V<B>({ -128, 64 }), V<UB>({ 7, 9 })); Check<B>("vsrab", d, { -1, 32 });
    PPC_vrlh(d, V<UH>({ 0x8001 }), V<UH>({ 1 })); Check<UH>("vrlh", d, { 3 });
    PPC_vsubshs(d, V<H>({ -32768, 32767, 5 , 0}), V<H>({ 1, -1, 7, 0 })); Check<H>("vsubshs", d, { -32768, 32767, -2, 0 });
    PPC_vaddsbs(d, V<B>({ 127, -128 }), V<B>({ 1, -1 })); Check<B>("vaddsbs", d, { 127, -128 });
    PPC_vaddsws(d, V<W>({ INT32_MAX, INT32_MIN, 1, 2 }), V<W>({ 1, -1, 2, 3 })); Check<W>("vaddsws", d, { INT32_MAX, INT32_MIN, 3, 5 });
    PPC_vsububm(d, V<UB>({ 0, 9 }), V<UB>({ 1, 4 })); Check<UB>("vsububm", d, { 255, 5 });
    PPC_vmaxsh(d, V<H>({ -1, 5 }), V<H>({ 1, 4 })); Check<H>("vmaxsh", d, { 1, 5 });
    PPC_vminsh(d, V<H>({ -1, 5 }), V<H>({ 1, 4 })); Check<H>("vminsh", d, { -1, 4 });
    PPC_vavguh(d, V<UH>({ 0xFFFF, 1 }), V<UH>({ 0xFFFF, 2 })); Check<UH>("vavguh", d, { 0xFFFF, 2 });
    PPC_vandc(d, V<UW>({ 0xFF00FF00 }), V<UW>({ 0x0F000F00 })); Check<UW>("vandc", d, { 0xF000F000 });
    PPC_vspltish(d, -3); Check<H>("vspltish", d, { -3 });
    PPC_vsel128(d, V<UW>({ 0x11111111 }), V<UW>({ 0x22222222 }), V<UW>({ 0xFFFF0000 })); Check<UW>("vsel128", d, { 0x22221111 });

    // A pack puts vA in the first (guest) half and vB in the second.
    PPC_vpkswss(d, V<W>({ 70000, -70000, 1, 2 }), V<W>({ 3, 4, 5, 6 })); Check<H>("vpkswss", d, { 32767, -32768, 1, 2, 3, 4, 5, 6 });
    PPC_vpkswus(d, V<W>({ 70000, -1, 1, 2 }), V<W>({ 3, 4, 5, 6 })); Check<UH>("vpkswus", d, { 65535, 0, 1, 2, 3, 4, 5, 6 });
    PPC_vpkshss(d, V<H>({ 300, -300 }), V<H>({ 7, 8 })); Check<B>("vpkshss", d, { 127, -128, 127, -128, 127, -128, 127, -128, 7, 8, 7, 8, 7, 8, 7, 8 });
    PPC_vpkuhus(d, V<UH>({ 300, 5 }), V<UH>({ 7, 8 })); Check<UB>("vpkuhus", d, { 255, 5, 255, 5, 255, 5, 255, 5, 7, 8, 7, 8, 7, 8, 7, 8 });

    PPC_vctuxs(d, V<float>({ 1.5f, -2.0f, 1e20f, NAN }), 1); Check<UW>("vctuxs", d, { 3, 0, 0xFFFFFFFF, 0 });

    PPCCRRegister cr{};
    PPC_vcmpgtsh(d, V<H>({ 1, -1 }), V<H>({ 0, 0 })); Check<UH>("vcmpgtsh", d, { 0xFFFF, 0 });
    PPC_VectorCompareCR(cr, d); Check("cr6 mixed", !cr.lt && !cr.eq);
    PPC_vcmpgtsw(d, V<W>({ 1 }), V<W>({ -1 })); PPC_VectorCompareCR(cr, d); Check("cr6 all", cr.lt && !cr.eq);
    PPC_vcmpequh(d, V<H>({ 1 }), V<H>({ 2 })); PPC_VectorCompareCR(cr, d); Check("cr6 none", !cr.lt && cr.eq);

    // The destination may be one of the sources.
    d = V<W>({ 1, 2, 3, 4 }); PPC_vpkswss(d, d, d); Check<H>("aliasing", d, { 1, 2, 3, 4, 1, 2, 3, 4 });

    Check("mulhdu", PPC_mulhdu(~0ull, 2) == 1);
    Check("mulhd", PPC_mulhd(-1, 2) == ~0ull);

    printf("%s\n", g_failed == 0 ? "all passed" : "FAILED");
    return g_failed != 0;
}
