#include "xenos_texture.h"
#include <algorithm>
#include <cstring>

TextureFetchConstant DecodeTextureFetchConstant(const uint32_t d[6])
{
    TextureFetchConstant f{};
    f.valid = (d[0] & 3) == 2;
    f.clampX = (d[0] >> 10) & 7;
    f.clampY = (d[0] >> 13) & 7;
    f.clampZ = (d[0] >> 16) & 7;
    f.pitch = ((d[0] >> 22) & 0x1FF) << 5;
    f.tiled = (d[0] >> 31) & 1;
    f.format = d[1] & 0x3F;
    f.endian = (d[1] >> 6) & 3;
    f.address = d[1] & 0x1FFFF000;
    f.swizzle = (d[3] >> 1) & 0xFFF;
    f.magFilter = (d[3] >> 19) & 3;
    f.minFilter = (d[3] >> 21) & 3;
    f.dimension = (d[5] >> 9) & 3;
    f.packedMips = (d[5] >> 11) & 1;
    switch (f.dimension)
    {
        case 0: f.width = (d[2] & 0xFFFFFF) + 1; f.height = 1; break;
        case 2: f.width = (d[2] & 0x7FF) + 1; f.height = ((d[2] >> 11) & 0x7FF) + 1; break;
        default: f.width = (d[2] & 0x1FFF) + 1; f.height = ((d[2] >> 13) & 0x1FFF) + 1; break;
    }
    if (f.pitch < f.width) f.pitch = f.width;
    return f;
}

TextureFormatInfo GetTextureFormatInfo(uint32_t format)
{
    using H = HostTextureFormat;
    switch (format)
    {
        case 2: return { true, H::R8, 1, 1 };
        case 3: case 4: case 5: case 15: return { true, H::RGBA8, 1, 2 }; // 1555, 565, 655, 4444: expanded
        case 6: case 14: case 50: return { true, H::RGBA8, 1, 4 };
        case 7: case 54: return { true, H::RGB10A2, 1, 4 };
        case 10: return { true, H::RG8, 1, 2 };
        case 18: case 51: return { true, H::BC1, 4, 8 };
        case 19: case 52: return { true, H::BC2, 4, 16 };
        case 20: case 53: return { true, H::BC3, 4, 16 };
        case 22: case 23: return { true, H::R32F, 1, 4 }; // depth, converted
        case 24: return { true, H::R16, 1, 2 };
        case 25: return { true, H::RG16, 1, 4 };
        case 26: return { true, H::RGBA16, 1, 8 };
        case 27: case 30: return { true, H::R16F, 1, 2 };
        case 28: case 31: return { true, H::RG16F, 1, 4 };
        case 29: case 32: return { true, H::RGBA16F, 1, 8 };
        case 36: return { true, H::R32F, 1, 4 };
        case 37: return { true, H::RG32F, 1, 8 };
        case 38: return { true, H::RGBA32F, 1, 16 };
        case 49: return { true, H::BC5, 4, 16 };
        case 59: return { true, H::BC4, 4, 8 };
        default: return { false, H::RGBA8, 1, 4 };
    }
}

uint32_t TiledOffset2D(uint32_t x, uint32_t y, uint32_t pitch, uint32_t log2Bytes)
{
    pitch = (pitch + 31) & ~31u;
    uint32_t macro = ((x >> 5) + (y >> 5) * (pitch >> 5)) << (log2Bytes + 7);
    uint32_t micro = ((x & 7) + ((y & 0xE) << 2)) << log2Bytes;
    uint32_t offset = macro + ((micro & ~0xFu) << 1) + (micro & 0xF) + ((y & 1) << 4);
    return ((offset & ~0x1FFu) << 3) + ((y & 16) << 7) + ((offset & 0x1C0) << 2)
        + (((((y & 8) >> 2) + (x >> 3)) & 3) << 6) + (offset & 0x3F);
}

void SwapEndian(uint8_t* data, size_t size, uint32_t mode)
{
    if (mode == 0) return;
    for (size_t i = 0; i + 4 <= size; i += 4)
    {
        uint32_t v;
        std::memcpy(&v, data + i, 4);
        if (mode == 1) v = ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu);
        else if (mode == 2) v = __builtin_bswap32(v);
        else v = (v << 16) | (v >> 16);
        std::memcpy(data + i, &v, 4);
    }
    // A last odd 16-bit value of a narrow 16-bit texture.
    if ((size & 3) >= 2 && mode != 3) std::swap(data[size & ~size_t(3)], data[(size & ~size_t(3)) + 1]);
}

namespace
{
uint32_t Log2(uint32_t v) { return 31 - __builtin_clz(v); }

struct Layout
{
    TextureFormatInfo info;
    uint32_t widthBlocks, heightBlocks, pitchBlocks, rowBytes;
};

Layout GetLayout(const TextureFetchConstant& f)
{
    Layout l;
    l.info = GetTextureFormatInfo(f.format);
    l.widthBlocks = (f.width + l.info.blockSize - 1) / l.info.blockSize;
    l.heightBlocks = (f.height + l.info.blockSize - 1) / l.info.blockSize;
    l.pitchBlocks = (std::max(f.pitch / l.info.blockSize, l.widthBlocks) + 31) & ~31u;
    l.rowBytes = l.pitchBlocks * l.info.bytesPerBlock;
    if (!f.tiled) l.rowBytes = (l.rowBytes + 255) & ~255u;
    return l;
}

// Small textures with packed mips keep the base level inside a 32x32 block
// tile shared with the mip tail.
void PackedBaseOffset(const TextureFetchConstant& f, uint32_t& x, uint32_t& y)
{
    x = y = 0;
    if (!f.packedMips || std::min(f.width, f.height) > 16) return;
    auto ceilLog2 = [](uint32_t v) { return v <= 1 ? 0u : 32u - __builtin_clz(v - 1); };
    if (ceilLog2(f.width) > ceilLog2(f.height)) y = 16;
    else x = 16;
}
}

uint32_t TiledRunLength(uint32_t bytesPerBlock) { return std::max(1u, std::min(8u, 16u / bytesPerBlock)); }

void WriteTiledRow(uint8_t* surface, size_t surfaceSize, const uint8_t* row, uint32_t x0, uint32_t y, uint32_t width, uint32_t pitch, uint32_t bytes)
{
    const uint32_t run = TiledRunLength(bytes), log2Bytes = Log2(bytes);
    for (uint32_t x = 0; x < width;)
    {
        uint32_t count = std::min(run - ((x0 + x) & (run - 1)), width - x);
        size_t offset = TiledOffset2D(x0 + x, y, pitch, log2Bytes);
        if (offset + count * bytes <= surfaceSize) std::memcpy(surface + offset, row + size_t(x) * bytes, count * bytes);
        x += count;
    }
}

uint32_t GuestTextureSize(const TextureFetchConstant& f)
{
    Layout l = GetLayout(f);
    uint32_t size = l.rowBytes * ((l.heightBlocks + 31) & ~31u);
    if (!f.tiled && f.dimension <= 1) size = l.rowBytes * l.heightBlocks; // no padding needed to read it
    return (size + 4095) & ~4095u;
}

DecodedTexture DecodeTexture(const TextureFetchConstant& f, const uint8_t* source, uint32_t sourceSize)
{
    DecodedTexture result;
    Layout l = GetLayout(f);
    if (!l.info.supported) return result;
    uint32_t bytes = l.info.bytesPerBlock, log2Bytes = Log2(bytes);
    uint32_t packedX, packedY;
    PackedBaseOffset(f, packedX, packedY);
    packedX /= l.info.blockSize;
    packedY /= l.info.blockSize;

    result.rowBytes = l.widthBlocks * bytes;
    const uint32_t run = TiledRunLength(bytes);
    result.data.resize(size_t(result.rowBytes) * l.heightBlocks);
    for (uint32_t y = 0; y < l.heightBlocks; y++)
    {
        uint8_t* row = result.data.data() + size_t(y) * result.rowBytes;
        if (!f.tiled)
        {
            size_t offset = size_t(y + packedY) * l.rowBytes + packedX * bytes;
            if (offset + result.rowBytes <= sourceSize) std::memcpy(row, source + offset, result.rowBytes);
            continue;
        }
        for (uint32_t x = 0; x < l.widthBlocks; x += run)
        {
            uint32_t offset = TiledOffset2D(x + packedX, y + packedY, l.pitchBlocks, log2Bytes);
            uint32_t length = std::min(run, l.widthBlocks - x) * bytes;
            if (offset + length <= sourceSize) std::memcpy(row + x * bytes, source + offset, length);
        }
    }
    SwapEndian(result.data.data(), result.data.size(), f.endian);

    size_t texels = size_t(l.widthBlocks) * l.heightBlocks;
    if (l.info.host == HostTextureFormat::RGBA8 && bytes == 2)
    {
        std::vector<uint8_t> expanded(texels * 4);
        for (size_t i = 0; i < texels; i++)
        {
            uint16_t v;
            std::memcpy(&v, result.data.data() + i * 2, 2);
            auto part = [&](uint32_t shift, uint32_t bits) { uint32_t m = (1u << bits) - 1; return uint8_t((((v >> shift) & m) * 255 + m / 2) / m); };
            uint8_t* o = expanded.data() + i * 4;
            switch (f.format)
            {
                case 3: o[0] = part(0, 5); o[1] = part(5, 5); o[2] = part(10, 5); o[3] = part(15, 1); break;
                case 4: o[0] = part(0, 5); o[1] = part(5, 6); o[2] = part(11, 5); o[3] = 255; break;
                case 5: o[0] = part(0, 5); o[1] = part(5, 5); o[2] = part(10, 6); o[3] = 255; break;
                default: o[0] = part(0, 4); o[1] = part(4, 4); o[2] = part(8, 4); o[3] = part(12, 4); break;
            }
        }
        result.data = std::move(expanded);
        result.rowBytes = l.widthBlocks * 4;
    }
    else if (f.format == 22 || f.format == 23)
    {
        for (size_t i = 0; i < texels; i++)
        {
            uint32_t v;
            std::memcpy(&v, result.data.data() + i * 4, 4);
            float depth = f.format == 22 ? float(v >> 8) / 16777215.0f : Float20e4ToFloat(v >> 8);
            std::memcpy(result.data.data() + i * 4, &depth, 4);
        }
    }
    return result;
}

uint64_t HashMemory(const uint8_t* data, size_t size)
{
    constexpr uint64_t kPrime = 0x9E3779B97F4A7C15ull;
    uint64_t lanes[4] = { size, kPrime, ~uint64_t(size), 0x517CC1B727220A95ull };
    size_t i = 0;
    for (; i + 32 <= size; i += 32)
    {
        uint64_t v[4];
        std::memcpy(v, data + i, 32);
        for (int k = 0; k < 4; k++)
        {
            lanes[k] = (lanes[k] ^ v[k]) * kPrime;
            lanes[k] ^= lanes[k] >> 29;
        }
    }
    uint64_t hash = lanes[0] ^ (lanes[1] * 3) ^ (lanes[2] * 5) ^ (lanes[3] * 7);
    for (; i < size; i++) hash = (hash ^ data[i]) * kPrime;
    return hash ^ (hash >> 32);
}

namespace
{
// Small unsigned floats without infinity: the top exponent is a normal value.
float SmallToFloat(uint32_t v, uint32_t mantissaBits, uint32_t exponentBits)
{
    uint32_t mantissa = v & ((1u << mantissaBits) - 1);
    uint32_t exponent = (v >> mantissaBits) & ((1u << exponentBits) - 1);
    int bias = (1 << (exponentBits - 1)) - 1;
    // 20e4 has its bias at 15 and 7e3 at 3: the largest value is just below 2 and 32.
    if (exponentBits == 4) bias = 15;
    if (exponent == 0) return __builtin_ldexpf(float(mantissa), 1 - bias - int(mantissaBits));
    return __builtin_ldexpf(float(mantissa | (1u << mantissaBits)), int(exponent) - bias - int(mantissaBits));
}

uint32_t FloatToSmall(float value, uint32_t mantissaBits, uint32_t exponentBits)
{
    uint32_t maxValue = (1u << (mantissaBits + exponentBits)) - 1;
    if (!(value > 0)) return 0;
    if (value >= SmallToFloat(maxValue, mantissaBits, exponentBits)) return maxValue;
    int bias = exponentBits == 4 ? 15 : (1 << (exponentBits - 1)) - 1;
    int exponent;
    __builtin_frexpf(value, &exponent);
    exponent = std::max(exponent - 1 + bias, 1);
    uint32_t mantissa = uint32_t(__builtin_ldexpf(value, int(mantissaBits) + bias - exponent) + 0.5f);
    // A mantissa without its leading bit is a denormal: exponent field zero.
    return mantissa + (uint32_t(exponent - 1) << mantissaBits);
}
}

float Float20e4ToFloat(uint32_t v) { return SmallToFloat(v, 20, 4); }
uint32_t FloatToFloat20e4(float v) { return FloatToSmall(v, 20, 4); }
float Float7e3ToFloat(uint32_t v) { return SmallToFloat(v, 7, 3); }
uint32_t FloatToFloat7e3(float v) { return FloatToSmall(v, 7, 3); }
