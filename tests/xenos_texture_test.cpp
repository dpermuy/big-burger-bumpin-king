#include "../host/xenos_texture.h"
#include <cmath>
#include <cstdio>
#include <cstring>
#include <set>

static int g_failures = 0;
static void Check(bool ok, const char* what)
{
    if (!ok) { fprintf(stderr, "FAILED: %s\n", what); g_failures++; }
}

int main()
{
    // Known offsets inside the first 32x32 tile of a 4-byte format.
    Check(TiledOffset2D(0, 0, 32, 2) == 0, "tile origin");
    Check(TiledOffset2D(4, 0, 32, 2) == 32, "second run of a row");
    Check(TiledOffset2D(0, 1, 32, 2) == 16, "second row");
    Check(TiledOffset2D(32, 0, 64, 2) == 4096, "second tile");

    // Every block of a surface has its own place, for all block sizes.
    for (uint32_t log2 = 0; log2 <= 4; log2++)
    {
        std::set<uint32_t> seen;
        for (uint32_t y = 0; y < 64; y++)
            for (uint32_t x = 0; x < 64; x++) seen.insert(TiledOffset2D(x, y, 64, log2));
        Check(seen.size() == 64 * 64 && *seen.rbegin() < (64u * 64u << log2), "tiling is a permutation");
    }

    // What WriteTiledRow stores, DecodeTexture reads back.
    for (uint32_t format : { 2u, 10u, 6u, 32u, 38u })
    {
        TextureFetchConstant f{};
        f.format = format; f.width = 100; f.height = 70; f.pitch = 128; f.tiled = true; f.dimension = 1; f.valid = true;
        uint32_t bytes = GetTextureFormatInfo(format).bytesPerBlock;
        std::vector<uint8_t> image(100 * 70 * bytes), memory(GuestTextureSize(f));
        for (size_t i = 0; i < image.size(); i++) image[i] = uint8_t(i * 31 + i / 251);
        for (uint32_t y = 0; y < 70; y++) WriteTiledRow(memory.data(), memory.size(), image.data() + y * 100 * bytes, 0, y, 100, 128, bytes);
        DecodedTexture d = DecodeTexture(f, memory.data(), uint32_t(memory.size()));
        Check(d.rowBytes == 100 * bytes && d.data == image, "tiled round trip");
    }

    uint8_t swap[4] = { 1, 2, 3, 4 };
    SwapEndian(swap, 4, 2);
    Check(swap[0] == 4 && swap[3] == 1, "8-in-32 swap");
    SwapEndian(swap, 4, 1);
    Check(swap[0] == 3 && swap[1] == 4, "8-in-16 swap");

    // A linear 1280x720 8-bit texture at 0x0430E000.
    const uint32_t dwords[6] = { 0x0A004802, 0x0430E002, 0x0059E4FF, 0x00A81400, 0x00000003, 0x00000200 };
    TextureFetchConstant f = DecodeTextureFetchConstant(dwords);
    Check(f.valid && !f.tiled && f.width == 1280 && f.height == 720 && f.pitch == 1280 && f.format == 2 && f.address == 0x0430E000 && f.dimension == 1, "fetch constant");

    Check(Float20e4ToFloat(0) == 0.0f && Float20e4ToFloat(0xF00000) == 1.0f, "20e4 values");
    Check(FloatToFloat20e4(1.0f) == 0xF00000 && FloatToFloat20e4(5.0f) == 0xFFFFFF && FloatToFloat20e4(-1.0f) == 0, "20e4 encoding");
    for (uint32_t v = 0; v < 1024; v++) Check(FloatToFloat7e3(Float7e3ToFloat(v)) == v, "7e3 round trip");
    for (uint32_t v = 0; v < 0x1000000; v += 4099) Check(FloatToFloat20e4(Float20e4ToFloat(v)) == v, "20e4 round trip");
    Check(Float7e3ToFloat(3 << 7) == 1.0f, "7e3 one");

    if (g_failures == 0) printf("xenos_texture_test: OK\n");
    return g_failures == 0 ? 0 : 1;
}
