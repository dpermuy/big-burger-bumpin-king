#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

// Xenos texture layouts on the CPU: fetch constant decoding, tiling, and
// conversion to plain linear pixel data. No Metal dependency.

// Pixel layout of the converted data, named after the matching Metal format.
enum class HostTextureFormat
{
    R8, RG8, RGBA8, RGB10A2, R16, RG16, RGBA16, R16F, RG16F, RGBA16F, R32F, RG32F, RGBA32F,
    BC1, BC2, BC3, BC4, BC5,
};

struct TextureFetchConstant
{
    uint32_t address; // physical byte address of the base level
    uint32_t pitch;   // texels
    uint32_t width, height;
    uint32_t format;  // xenos::TextureFormat
    uint32_t endian;
    uint32_t dimension; // 0 1D, 1 2D or stacked, 2 3D, 3 cube
    uint32_t swizzle;   // 3 bits per component: 0-3 xyzw, 4 zero, 5 one
    uint32_t clampX, clampY, clampZ;
    uint32_t magFilter, minFilter;
    bool tiled;
    bool packedMips;
    bool valid;
};
TextureFetchConstant DecodeTextureFetchConstant(const uint32_t dwords[6]);

struct TextureFormatInfo
{
    bool supported;
    HostTextureFormat host;
    uint32_t blockSize;     // texels per block edge
    uint32_t bytesPerBlock; // in guest memory
};
TextureFormatInfo GetTextureFormatInfo(uint32_t format);

// Byte offset of a block in a tiled 2D surface. The pitch is in blocks.
uint32_t TiledOffset2D(uint32_t x, uint32_t y, uint32_t pitch, uint32_t log2BytesPerBlock);

// Blocks that follow each other in memory within a tiled row, starting at a
// multiple of this number.
uint32_t TiledRunLength(uint32_t bytesPerBlock);

// Stores one row of blocks into a tiled surface.
void WriteTiledRow(uint8_t* surface, size_t surfaceSize, const uint8_t* row, uint32_t x0, uint32_t y, uint32_t width, uint32_t pitch, uint32_t bytesPerBlock);

// Swaps bytes in place: mode 1 8-in-16, 2 8-in-32, 3 16-in-32.
void SwapEndian(uint8_t* data, size_t size, uint32_t mode);

// Bytes of guest memory one 2D face takes, and the distance between faces.
uint32_t GuestTextureSize(const TextureFetchConstant& fetch);

// Converts the base level of one face to tightly packed host rows.
struct DecodedTexture
{
    std::vector<uint8_t> data;
    uint32_t rowBytes = 0;
};
DecodedTexture DecodeTexture(const TextureFetchConstant& fetch, const uint8_t* source, uint32_t sourceSize);

// 64-bit content hash, fast enough to run on every bound texture.
uint64_t HashMemory(const uint8_t* data, size_t size);

// 20e4 depth float (D24FS8), and 7e3 colour float (2_10_10_10_FLOAT).
float Float20e4ToFloat(uint32_t value);
uint32_t FloatToFloat20e4(float value);
float Float7e3ToFloat(uint32_t value);
uint32_t FloatToFloat7e3(float value);
