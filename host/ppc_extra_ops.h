#pragma once

// PowerPC/VMX instructions this title uses that XenonRecomp does not implement.
// XenonRecomp leaves only a comment for them, so they were silently skipped
// (Finding 194). tools/patch_recompiled.py inserts calls to these functions.
//
// Included by private/ppc/ppc_context.h (patches/ppc_context.patch). Vector
// registers are stored byte-reversed, so host lane i is guest lane N-1-i: for
// lane-wise operations that makes no difference, and a pack puts vB in the low
// host lanes. Sources are taken by value because the destination may alias them.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

template<typename To, typename From>
inline To PPC_Saturate(From value)
{
    return (To)std::clamp<From>(value, std::numeric_limits<To>::min(), std::numeric_limits<To>::max());
}

#define PPC_LANES(name, count, expr) \
    inline void name(PPCVRegister& d, const PPCVRegister a, const PPCVRegister b) \
    { \
        for (int i = 0; i < count; i++) { expr; } \
    }

PPC_LANES(PPC_vslh, 8, d.u16[i] = (uint16_t)(a.u16[i] << (b.u16[i] & 15)))
PPC_LANES(PPC_vsrh, 8, d.u16[i] = (uint16_t)(a.u16[i] >> (b.u16[i] & 15)))
PPC_LANES(PPC_vsrah, 8, d.s16[i] = (int16_t)(a.s16[i] >> (b.u16[i] & 15)))
PPC_LANES(PPC_vsrab, 16, d.s8[i] = (int8_t)(a.s8[i] >> (b.u8[i] & 7)))
PPC_LANES(PPC_vrlh, 8, d.u16[i] = __builtin_rotateleft16(a.u16[i], b.u16[i] & 15))
PPC_LANES(PPC_vsubshs, 8, d.s16[i] = PPC_Saturate<int16_t>((int32_t)a.s16[i] - b.s16[i]))
PPC_LANES(PPC_vaddsbs, 16, d.s8[i] = PPC_Saturate<int8_t>((int32_t)a.s8[i] + b.s8[i]))
PPC_LANES(PPC_vaddsws, 4, d.s32[i] = PPC_Saturate<int32_t>((int64_t)a.s32[i] + b.s32[i]))
PPC_LANES(PPC_vsububm, 16, d.u8[i] = (uint8_t)(a.u8[i] - b.u8[i]))
PPC_LANES(PPC_vmaxsh, 8, d.s16[i] = std::max(a.s16[i], b.s16[i]))
PPC_LANES(PPC_vminsh, 8, d.s16[i] = std::min(a.s16[i], b.s16[i]))
PPC_LANES(PPC_vavguh, 8, d.u16[i] = (uint16_t)(((uint32_t)a.u16[i] + b.u16[i] + 1) >> 1))
PPC_LANES(PPC_vandc, 4, d.u32[i] = a.u32[i] & ~b.u32[i])
PPC_LANES(PPC_vcmpequh, 8, d.u16[i] = a.u16[i] == b.u16[i] ? 0xFFFF : 0)
PPC_LANES(PPC_vcmpgtsh, 8, d.u16[i] = a.s16[i] > b.s16[i] ? 0xFFFF : 0)
PPC_LANES(PPC_vcmpgtsw, 4, d.u32[i] = a.s32[i] > b.s32[i] ? 0xFFFFFFFF : 0)
PPC_LANES(PPC_vpkswss, 8, d.s16[i] = PPC_Saturate<int16_t>(i < 4 ? b.s32[i] : a.s32[i - 4]))
PPC_LANES(PPC_vpkswus, 8, d.u16[i] = PPC_Saturate<uint16_t>(i < 4 ? b.s32[i] : a.s32[i - 4]))
PPC_LANES(PPC_vpkshss, 16, d.s8[i] = PPC_Saturate<int8_t>(i < 8 ? b.s16[i] : a.s16[i - 8]))
PPC_LANES(PPC_vpkuhus, 16, d.u8[i] = (uint8_t)std::min<uint16_t>(i < 8 ? b.u16[i] : a.u16[i - 8], 0xFF))

#undef PPC_LANES

inline void PPC_vspltish(PPCVRegister& d, int value)
{
    std::fill(d.s16, d.s16 + 8, (int16_t)value);
}

// d = (c & b) | (~c & a)
inline void PPC_vsel128(PPCVRegister& d, const PPCVRegister a, const PPCVRegister b, const PPCVRegister c)
{
    for (int i = 0; i < 4; i++)
    {
        d.u32[i] = (c.u32[i] & b.u32[i]) | (~c.u32[i] & a.u32[i]);
    }
}

// Float to unsigned word, scaled by 2^scale, saturating; NaN gives 0.
inline void PPC_vctuxs(PPCVRegister& d, const PPCVRegister a, int scale)
{
    for (int i = 0; i < 4; i++)
    {
        const double value = std::ldexp((double)a.f32[i], scale);
        d.u32[i] = !(value > 0.0) ? 0 : value >= 4294967295.0 ? 0xFFFFFFFFu : (uint32_t)value;
    }
}
inline void PPC_vcfpuxws128(PPCVRegister& d, const PPCVRegister a, int scale) { PPC_vctuxs(d, a, scale); }

// cr6 after a record-form vector compare: lt = all lanes true, eq = none true.
inline void PPC_VectorCompareCR(PPCCRRegister& cr, const PPCVRegister& d)
{
    cr.lt = (d.u64[0] & d.u64[1]) == ~0ull;
    cr.gt = 0;
    cr.eq = (d.u64[0] | d.u64[1]) == 0;
    cr.so = 0;
}

inline uint64_t PPC_mulhdu(uint64_t a, uint64_t b) { return (uint64_t)(((unsigned __int128)a * b) >> 64); }
inline uint64_t PPC_mulhd(int64_t a, int64_t b) { return (uint64_t)(((__int128)a * b) >> 64); }
