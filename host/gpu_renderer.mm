#include "gpu_renderer.h"
#include "xenos_shader.h"
#include "xenos_texture.h"

#import <AppKit/AppKit.h>
#import <Metal/Metal.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <unordered_map>

namespace
{
using Clock = std::chrono::steady_clock;
constexpr uint32_t kPhysicalSize = 0x20000000;
constexpr uint32_t kTargetHeight = 1088; // tallest surface; EDRAM surfaces have no height

// Registers used here (Xenia's register_table.inc names).
enum : uint32_t
{
    RB_SURFACE_INFO = 0x2000, RB_COLOR_INFO = 0x2001, RB_DEPTH_INFO = 0x2002, RB_COLOR1_INFO = 0x2003,
    PA_SC_WINDOW_OFFSET = 0x2080, PA_SC_WINDOW_SCISSOR_TL = 0x2081, PA_SC_WINDOW_SCISSOR_BR = 0x2082,
    RB_COLOR_MASK = 0x2104, RB_BLEND_RED = 0x2105, RB_STENCILREFMASK_BF = 0x210C, RB_STENCILREFMASK = 0x210D,
    RB_ALPHA_REF = 0x210E, PA_CL_VPORT_XSCALE = 0x210F,
    RB_DEPTHCONTROL = 0x2200, RB_BLENDCONTROL0 = 0x2201, RB_COLORCONTROL = 0x2202, PA_CL_CLIP_CNTL = 0x2204,
    PA_SU_SC_MODE_CNTL = 0x2205, PA_CL_VTE_CNTL = 0x2206, RB_MODECONTROL = 0x2208, RB_BLENDCONTROL1 = 0x2209,
    PA_SU_POINT_SIZE = 0x2280, PA_SU_VTX_CNTL = 0x2302,
    RB_COPY_CONTROL = 0x2318, RB_COPY_DEST_BASE = 0x2319, RB_COPY_DEST_PITCH = 0x231A, RB_COPY_DEST_INFO = 0x231B,
    RB_DEPTH_CLEAR = 0x231D, RB_COLOR_CLEAR = 0x231E, RB_COLOR_CLEAR_LO = 0x231F,
    ALU_CONSTANTS = 0x4000, FETCH_CONSTANTS = 0x4800, BOOL_CONSTANTS = 0x4900, LOOP_CONSTANTS = 0x4908,
};
enum : uint32_t { kModeDepthOnly = 5, kModeCopy = 6 };
enum : uint32_t { kPrimRectangleList = 8 };

struct RenderTarget
{
    id<MTLTexture> texture;
    bool initialized = false; // when false, the next use clears it to clearColor
    float clearColor[4] = {};
};

struct Shader
{
    uint32_t hash = 0;
    TranslatedShader translation;
    id<MTLFunction> main, rect;
};

struct CachedTexture
{
    id<MTLTexture> texture;
    uint64_t contentHash = 0;
    uint64_t checkedEpoch = 0;
    std::vector<uint64_t> pieces; // serial numbers of the resolves it was made from
};

// The result of a resolve that has not been written to guest memory. Tiled
// rendering resolves one surface in several pieces.
struct ResolvedPiece
{
    id<MTLTexture> texture; // same format as the render target; depth as R32Float
    uint64_t serial;
    uint32_t base;          // guest address of the 32x32 tile that holds the piece's corner
    uint32_t left, top;     // position inside that tile
    uint32_t width, height;
    uint32_t pitch, bytes;  // of the guest surface, in pixels and bytes per pixel
    uint32_t format, endian;
    bool swapRedBlue, depth, depthIsFloat;
    uint64_t memoryHash;    // sample of the memory it stands for, to notice CPU writes
    uint64_t checkedEpoch;

    uint32_t TileBytes() const { return 1024 * bytes; }
    uint32_t PitchTiles() const { return (pitch + 31) / 32; }
    uint32_t End() const { return base + (((top + height + 31) / 32 - 1) * PitchTiles() + (left + width + 31) / 32) * TileBytes(); }
};

struct Statistics
{
    uint64_t draws = 0, skippedDraws = 0, resolves = 0, resolvesToMemory = 0, swaps = 0, textureUploads = 0;
    double finishSeconds = 0, textureSeconds = 0;
};

uint8_t* g_memory = nullptr;
std::string g_screenshotDirectory;
Clock::time_point g_nextScreenshot;
int g_screenshotCount = 0;
bool g_active = false;

id<MTLDevice> g_device;
id<MTLCommandQueue> g_queue;
id<MTLBuffer> g_memoryBuffer;
id<MTLTexture> g_blackTexture;
id<MTLCommandBuffer> g_commands, g_lastSubmitted;
id<MTLRenderCommandEncoder> g_encoder;
RenderTarget* g_boundColor[4] = {};
RenderTarget* g_boundDepth = nullptr;

std::map<uint64_t, RenderTarget> g_colorTargets, g_depthTargets;
std::unordered_map<uint32_t, Shader> g_shaders[2];
Shader* g_currentShader[2] = {};
std::map<std::vector<uint32_t>, id<MTLRenderPipelineState>> g_pipelines;
std::map<std::vector<uint32_t>, id<MTLDepthStencilState>> g_depthStates;
std::map<uint32_t, id<MTLSamplerState>> g_samplers;
std::map<std::vector<uint32_t>, CachedTexture> g_textures;
std::vector<ResolvedPiece> g_pieces;
uint64_t g_nextSerial = 1;
// Grows whenever the title may have changed memory: textures are compared
// with guest memory at most once per epoch.
uint64_t g_epoch = 1;
Statistics g_statistics;

std::mutex g_frontBufferMutex;
id<MTLTexture> g_frontBuffer;

// Reports each distinct problem once.
void LogOnce(const std::string& message)
{
    static std::set<std::string> seen;
    if (seen.insert(message).second) fprintf(stderr, "[gpu] %s\n", message.c_str());
}

double SecondsSince(Clock::time_point start) { return std::chrono::duration<double>(Clock::now() - start).count(); }
float AsFloat(uint32_t v) { float f; std::memcpy(&f, &v, 4); return f; }

// ---- Command submission ----

void EndEncoder()
{
    [g_encoder endEncoding];
    g_encoder = nil;
}

id<MTLCommandBuffer> Commands()
{
    if (!g_commands) g_commands = [g_queue commandBuffer];
    return g_commands;
}

// Lets the GPU start on the work so far.
void Submit()
{
    EndEncoder();
    if (!g_commands) return;
    [g_commands commit];
    g_lastSubmitted = g_commands;
    g_commands = nil;
}

void SubmitAndWait()
{
    Submit();
    if (!g_lastSubmitted) return;
    auto start = Clock::now();
    [g_lastSubmitted waitUntilCompleted]; // the queue runs its buffers in order
    if (g_lastSubmitted.error) LogOnce(std::string("command buffer failed: ") + g_lastSubmitted.error.localizedDescription.UTF8String);
    g_lastSubmitted = nil;
    g_statistics.finishSeconds += SecondsSince(start);
}

// Copies data into a buffer that lives until the GPU has used it.
struct BufferRange { id<MTLBuffer> buffer; NSUInteger offset; };

BufferRange Upload(const void* data, size_t size)
{
    constexpr size_t kBlockSize = 4 << 20;
    static id<MTLBuffer> block;
    static size_t used = 0;
    if (size > kBlockSize) return { [g_device newBufferWithBytes:data length:size options:MTLResourceStorageModeShared], 0 };
    if (!block || used + size > kBlockSize)
    {
        block = [g_device newBufferWithLength:kBlockSize options:MTLResourceStorageModeShared];
        used = 0;
    }
    BufferRange range = { block, used };
    std::memcpy(static_cast<uint8_t*>(block.contents) + used, data, size);
    used = (used + size + 255) & ~size_t(255);
    return range;
}

// ---- Render targets ----

MTLPixelFormat ColorTargetFormat(uint32_t format)
{
    switch (format)
    {
        case 0: case 1: return MTLPixelFormatRGBA8Unorm;
        case 2: case 10: return MTLPixelFormatRGB10A2Unorm;
        case 14: return MTLPixelFormatR32Float;
        case 15: return MTLPixelFormatRG32Float;
        default: return MTLPixelFormatRGBA16Float; // the float formats and the -32..32 fixed-point ones
    }
}

RenderTarget& GetTarget(uint32_t info, uint32_t pitch, bool depth)
{
    MTLPixelFormat format = depth ? MTLPixelFormatDepth32Float_Stencil8 : ColorTargetFormat((info >> 16) & 0xF);
    uint64_t key = (uint64_t(format) << 32) | (uint64_t(pitch) << 12) | (info & 0xFFF);
    RenderTarget& target = (depth ? g_depthTargets : g_colorTargets)[key];
    if (!target.texture)
    {
        MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:std::max(pitch, 1u) height:kTargetHeight mipmapped:NO];
        d.usage = MTLTextureUsageRenderTarget;
        d.storageMode = depth ? MTLStorageModePrivate : MTLStorageModeShared;
        target.texture = [g_device newTextureWithDescriptor:d];
    }
    return target;
}

void BindTargets(RenderTarget* const color[4], RenderTarget* depth)
{
    if (g_encoder && std::equal(color, color + 4, g_boundColor) && depth == g_boundDepth) return;
    EndEncoder();
    MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    for (int i = 0; i < 4; i++)
    {
        g_boundColor[i] = color[i];
        if (!color[i]) continue;
        pass.colorAttachments[i].texture = color[i]->texture;
        pass.colorAttachments[i].loadAction = color[i]->initialized ? MTLLoadActionLoad : MTLLoadActionClear;
        pass.colorAttachments[i].storeAction = MTLStoreActionStore;
        const float* c = color[i]->clearColor;
        pass.colorAttachments[i].clearColor = MTLClearColorMake(c[0], c[1], c[2], c[3]);
        color[i]->initialized = true;
    }
    g_boundDepth = depth;
    if (depth)
    {
        pass.depthAttachment.texture = pass.stencilAttachment.texture = depth->texture;
        pass.depthAttachment.loadAction = pass.stencilAttachment.loadAction = depth->initialized ? MTLLoadActionLoad : MTLLoadActionClear;
        pass.depthAttachment.storeAction = pass.stencilAttachment.storeAction = MTLStoreActionStore;
        pass.depthAttachment.clearDepth = 0.0;
        depth->initialized = true;
    }
    g_encoder = [Commands() renderCommandEncoderWithDescriptor:pass];
}

// ---- Textures ----

MTLPixelFormat MetalFormat(HostTextureFormat format)
{
    switch (format)
    {
        case HostTextureFormat::R8: return MTLPixelFormatR8Unorm;
        case HostTextureFormat::RG8: return MTLPixelFormatRG8Unorm;
        case HostTextureFormat::RGBA8: return MTLPixelFormatRGBA8Unorm;
        case HostTextureFormat::RGB10A2: return MTLPixelFormatRGB10A2Unorm;
        case HostTextureFormat::R16: return MTLPixelFormatR16Unorm;
        case HostTextureFormat::RG16: return MTLPixelFormatRG16Unorm;
        case HostTextureFormat::RGBA16: return MTLPixelFormatRGBA16Unorm;
        case HostTextureFormat::R16F: return MTLPixelFormatR16Float;
        case HostTextureFormat::RG16F: return MTLPixelFormatRG16Float;
        case HostTextureFormat::RGBA16F: return MTLPixelFormatRGBA16Float;
        case HostTextureFormat::R32F: return MTLPixelFormatR32Float;
        case HostTextureFormat::RG32F: return MTLPixelFormatRG32Float;
        case HostTextureFormat::RGBA32F: return MTLPixelFormatRGBA32Float;
        case HostTextureFormat::BC1: return MTLPixelFormatBC1_RGBA;
        case HostTextureFormat::BC2: return MTLPixelFormatBC2_RGBA;
        case HostTextureFormat::BC3: return MTLPixelFormatBC3_RGBA;
        case HostTextureFormat::BC4: return MTLPixelFormatBC4_RUnorm;
        case HostTextureFormat::BC5: return MTLPixelFormatBC5_RGUnorm;
    }
    return MTLPixelFormatInvalid;
}

MTLTextureSwizzle MetalSwizzle(uint32_t component)
{
    static const MTLTextureSwizzle kSwizzles[] = { MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha,
        MTLTextureSwizzleZero, MTLTextureSwizzleOne, MTLTextureSwizzleZero, MTLTextureSwizzleZero };
    return kSwizzles[component & 7];
}

// ---- Resolved surfaces ----

// Hashes 64 bytes of every 4 KB: enough to notice that the title loaded
// something else there.
uint64_t SampleMemory(uint32_t begin, uint32_t end)
{
    uint64_t hash = 0;
    for (uint32_t a = begin; a + 64 <= end; a += 4096) hash = hash * 31 + HashMemory(g_memory + a, 64);
    return hash;
}

// Where `piece` lies in a surface that starts at `address`. False if it is
// not on that surface's grid.
bool PiecePosition(const ResolvedPiece& piece, uint32_t address, uint32_t pitch, uint32_t bytes, int32_t& x, int32_t& y)
{
    if (piece.bytes != bytes || piece.PitchTiles() != (pitch + 31) / 32) return false;
    int64_t distance = int64_t(piece.base) - address;
    if (distance % piece.TileBytes() != 0) return false;
    int32_t tile = int32_t(distance / piece.TileBytes()), pitchTiles = int32_t(piece.PitchTiles());
    int32_t row = tile >= 0 ? tile / pitchTiles : -((-tile + pitchTiles - 1) / pitchTiles);
    x = (tile - row * pitchTiles) * 32 + int32_t(piece.left);
    y = row * 32 + int32_t(piece.top);
    return true;
}

void WritePieceToMemory(const ResolvedPiece& piece)
{
    SubmitAndWait();
    std::vector<uint8_t> pixels(size_t(piece.width) * piece.height * piece.bytes);
    [piece.texture getBytes:pixels.data() bytesPerRow:piece.width * piece.bytes fromRegion:MTLRegionMake2D(0, 0, piece.width, piece.height) mipmapLevel:0];
    if (piece.depth)
    {
        for (size_t i = 0; i < pixels.size(); i += 4)
        {
            float d;
            std::memcpy(&d, pixels.data() + i, 4);
            uint32_t v = (piece.depthIsFloat ? FloatToFloat20e4(d) : uint32_t(std::min(std::max(d, 0.0f), 1.0f) * 16777215.0f + 0.5f)) << 8;
            std::memcpy(pixels.data() + i, &v, 4);
        }
    }
    if (piece.swapRedBlue)
    {
        for (size_t i = 0; i < pixels.size(); i += 4) std::swap(pixels[i], pixels[i + 2]);
    }
    SwapEndian(pixels.data(), pixels.size(), piece.endian);
    for (uint32_t y = 0; y < piece.height; y++)
    {
        WriteTiledRow(g_memory + piece.base, kPhysicalSize - piece.base, pixels.data() + size_t(y) * piece.width * piece.bytes,
            piece.left, piece.top + y, piece.width, piece.pitch, piece.bytes);
    }
    g_statistics.resolvesToMemory++;
}

void AddPiece(ResolvedPiece&& piece)
{
    // Forget what the new piece overwrites.
    g_pieces.erase(std::remove_if(g_pieces.begin(), g_pieces.end(), [&](const ResolvedPiece& old)
    {
        if (old.End() <= piece.base || piece.End() <= old.base) return false;
        int32_t x, y;
        if (!PiecePosition(old, piece.base, piece.pitch, piece.bytes, x, y)) return true;
        int32_t left = int32_t(piece.left), top = int32_t(piece.top);
        return x < left + int32_t(piece.width) && x + int32_t(old.width) > left && y < top + int32_t(piece.height) && y + int32_t(old.height) > top;
    }), g_pieces.end());
    piece.serial = g_nextSerial++;
    piece.memoryHash = SampleMemory(piece.base, piece.End());
    piece.checkedEpoch = g_epoch;
    g_pieces.push_back(std::move(piece));
}

// Puts a texture together from resolved pieces. Returns nil when guest memory
// has to be used; pieces the texture overlaps are in memory by then.
id<MTLTexture> ComposeFromPieces(const TextureFetchConstant& fetch, const TextureFormatInfo& info, CachedTexture& cached, bool alwaysNew)
{
    uint32_t size = GuestTextureSize(fetch);
    std::vector<const ResolvedPiece*> found;
    for (size_t i = 0; i < g_pieces.size();)
    {
        ResolvedPiece& piece = g_pieces[i];
        if (piece.base >= fetch.address + size || piece.End() <= fetch.address) { i++; continue; }
        if (piece.checkedEpoch != g_epoch && SampleMemory(piece.base, piece.End()) != piece.memoryHash)
        {
            g_pieces.erase(g_pieces.begin() + i); // the title reused the memory
            continue;
        }
        piece.checkedEpoch = g_epoch;
        i++;
    }
    int64_t covered = 0;
    bool usable = fetch.tiled && fetch.dimension == 1 && info.blockSize == 1 && !(fetch.packedMips && std::min(fetch.width, fetch.height) <= 16);
    struct Placement { const ResolvedPiece* piece; int32_t x, y, width, height; };
    std::vector<Placement> placements;
    std::vector<uint64_t> serials;
    for (const ResolvedPiece& piece : g_pieces)
    {
        if (piece.base >= fetch.address + size || piece.End() <= fetch.address) continue;
        found.push_back(&piece);
        int32_t x, y;
        bool isDepthFetch = fetch.format == 22 || fetch.format == 23;
        MTLPixelFormat wanted = MetalFormat(info.host);
        if (!PiecePosition(piece, fetch.address, fetch.pitch, info.bytesPerBlock, x, y) || piece.endian != fetch.endian || piece.depth != isDepthFetch
            || piece.texture.pixelFormat != wanted || x < 0 || y < 0)
        {
            usable = false;
            continue;
        }
        int32_t width = std::min(int32_t(piece.width), int32_t(fetch.width) - x), height = std::min(int32_t(piece.height), int32_t(fetch.height) - y);
        if (width <= 0 || height <= 0) continue;
        if (!placements.empty() && placements[0].piece->swapRedBlue != piece.swapRedBlue) usable = false;
        placements.push_back({ &piece, x, y, width, height });
        serials.push_back(piece.serial);
        covered += int64_t(width) * height;
    }
    if (found.empty()) return nil;
    if (!usable || covered < int64_t(fetch.width) * fetch.height)
    {
        if (placements.empty() && usable) return nil; // only neighbours
        LogOnce("resolved surface read through memory: format " + std::to_string(fetch.format) + ", " + std::to_string(fetch.width) + "x" + std::to_string(fetch.height));
        std::vector<uint64_t> written;
        for (const ResolvedPiece* piece : found) { WritePieceToMemory(*piece); written.push_back(piece->serial); }
        g_pieces.erase(std::remove_if(g_pieces.begin(), g_pieces.end(), [&](const ResolvedPiece& p) { return std::find(written.begin(), written.end(), p.serial) != written.end(); }), g_pieces.end());
        g_epoch++;
        return nil;
    }
    if (cached.texture && cached.pieces == serials) return cached.texture;

    if (!cached.texture || cached.pieces.empty() || alwaysNew)
    {
        uint32_t swizzle = fetch.swizzle;
        if (placements[0].piece->swapRedBlue)
        {
            // The pieces keep red first; the guest layout has blue first.
            for (int i = 0; i < 4; i++)
            {
                uint32_t component = (swizzle >> (i * 3)) & 7;
                if (component == 0 || component == 2) swizzle ^= 2u << (i * 3);
            }
        }
        MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MetalFormat(info.host) width:fetch.width height:fetch.height mipmapped:NO];
        d.usage = MTLTextureUsageShaderRead;
        d.storageMode = MTLStorageModeShared;
        d.swizzle = MTLTextureSwizzleChannelsMake(MetalSwizzle(swizzle), MetalSwizzle(swizzle >> 3), MetalSwizzle(swizzle >> 6), MetalSwizzle(swizzle >> 9));
        cached.texture = [g_device newTextureWithDescriptor:d];
    }
    EndEncoder();
    id<MTLBlitCommandEncoder> blit = [Commands() blitCommandEncoder];
    for (const Placement& p : placements)
    {
        [blit copyFromTexture:p.piece->texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(p.width, p.height, 1)
                    toTexture:cached.texture destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(p.x, p.y, 0)];
    }
    [blit endEncoding];
    cached.pieces = serials;
    cached.contentHash = 0;
    return cached.texture;
}

// Only the base level is loaded; mip levels are not implemented yet.
// May end the current encoder. forDisplay: the window reads the result on its
// own schedule, so it must not be drawn over later.
id<MTLTexture> GetTexture(const uint32_t dwords[6], bool forDisplay = false)
{
    TextureFetchConstant fetch = DecodeTextureFetchConstant(dwords);
    if (!fetch.valid || fetch.address == 0) { LogOnce("draw samples an unset texture"); return nil; }
    TextureFormatInfo info = GetTextureFormatInfo(fetch.format);
    if (!info.supported || fetch.dimension == 0 || fetch.dimension == 2)
    {
        LogOnce("unsupported texture: format " + std::to_string(fetch.format) + ", dimension " + std::to_string(fetch.dimension));
        return nil;
    }
    uint32_t faces = fetch.dimension == 3 ? 6 : 1;
    uint32_t faceSize = GuestTextureSize(fetch);
    if (uint64_t(fetch.address) + uint64_t(faceSize) * faces > kPhysicalSize) { LogOnce("texture outside physical memory"); return nil; }

    std::vector<uint32_t> key = { dwords[0] & 0xFFC00000, dwords[1], dwords[2], fetch.swizzle, dwords[5] & 0xE00 };
    CachedTexture& cached = g_textures[key];
    if (id<MTLTexture> composed = ComposeFromPieces(fetch, info, cached, forDisplay)) return composed;
    if (!cached.pieces.empty()) cached = CachedTexture{};
    if (cached.texture && cached.checkedEpoch == g_epoch) return cached.texture;
    auto start = Clock::now();
    cached.checkedEpoch = g_epoch;
    const uint8_t* source = g_memory + fetch.address;
    uint64_t hash = HashMemory(source, size_t(faceSize) * faces);
    if (!cached.texture || cached.contentHash != hash)
    {
        MTLPixelFormat format = MetalFormat(info.host);
        MTLTextureDescriptor* d = faces == 6
            ? [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:format size:fetch.width mipmapped:NO]
            : [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:fetch.width height:fetch.height mipmapped:NO];
        d.usage = MTLTextureUsageShaderRead;
        d.storageMode = MTLStorageModeShared;
        d.swizzle = MTLTextureSwizzleChannelsMake(MetalSwizzle(fetch.swizzle), MetalSwizzle(fetch.swizzle >> 3), MetalSwizzle(fetch.swizzle >> 6), MetalSwizzle(fetch.swizzle >> 9));
        // A new object each time: earlier draws may still read the old one.
        cached.texture = [g_device newTextureWithDescriptor:d];
        for (uint32_t face = 0; face < faces; face++)
        {
            DecodedTexture decoded = DecodeTexture(fetch, source + size_t(face) * faceSize, faceSize);
            [cached.texture replaceRegion:MTLRegionMake2D(0, 0, fetch.width, fetch.height) mipmapLevel:0 slice:face
                                withBytes:decoded.data.data() bytesPerRow:decoded.rowBytes bytesPerImage:0];
        }
        cached.contentHash = hash;
        g_statistics.textureUploads++;
    }
    g_statistics.textureSeconds += SecondsSince(start);
    return cached.texture;
}

id<MTLSamplerState> GetSampler(const uint32_t dwords[6], const TextureBinding& binding)
{
    TextureFetchConstant fetch = DecodeTextureFetchConstant(dwords);
    bool magLinear = (binding.magFilter == 3 ? fetch.magFilter : binding.magFilter) == 1;
    bool minLinear = (binding.minFilter == 3 ? fetch.minFilter : binding.minFilter) == 1;
    uint32_t key = magLinear | (minLinear << 1) | (fetch.clampX << 2) | (fetch.clampY << 5) | (fetch.clampZ << 8);
    id<MTLSamplerState> __strong& sampler = g_samplers[key];
    if (!sampler)
    {
        auto address = [](uint32_t clamp)
        {
            switch (clamp)
            {
                case 0: return MTLSamplerAddressModeRepeat;
                case 1: return MTLSamplerAddressModeMirrorRepeat;
                case 3: case 5: case 7: return MTLSamplerAddressModeMirrorClampToEdge;
                case 6: return MTLSamplerAddressModeClampToBorderColor;
                default: return MTLSamplerAddressModeClampToEdge;
            }
        };
        MTLSamplerDescriptor* d = [[MTLSamplerDescriptor alloc] init];
        d.magFilter = magLinear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        d.minFilter = minLinear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        d.sAddressMode = address(fetch.clampX);
        d.tAddressMode = address(fetch.clampY);
        d.rAddressMode = address(fetch.clampZ);
        sampler = [g_device newSamplerStateWithDescriptor:d];
    }
    return sampler;
}

// ---- Pipeline state ----

MTLBlendFactor BlendFactor(uint32_t f)
{
    switch (f)
    {
        case 1: return MTLBlendFactorOne;
        case 4: return MTLBlendFactorSourceColor;
        case 5: return MTLBlendFactorOneMinusSourceColor;
        case 6: return MTLBlendFactorSourceAlpha;
        case 7: return MTLBlendFactorOneMinusSourceAlpha;
        case 8: return MTLBlendFactorDestinationColor;
        case 9: return MTLBlendFactorOneMinusDestinationColor;
        case 10: return MTLBlendFactorDestinationAlpha;
        case 11: return MTLBlendFactorOneMinusDestinationAlpha;
        case 12: return MTLBlendFactorBlendColor;
        case 13: return MTLBlendFactorOneMinusBlendColor;
        case 14: return MTLBlendFactorBlendAlpha;
        case 15: return MTLBlendFactorOneMinusBlendAlpha;
        case 16: return MTLBlendFactorSourceAlphaSaturated;
        default: return MTLBlendFactorZero;
    }
}

MTLBlendOperation BlendOperation(uint32_t op)
{
    static const MTLBlendOperation kOps[] = { MTLBlendOperationAdd, MTLBlendOperationSubtract, MTLBlendOperationMin, MTLBlendOperationMax,
        MTLBlendOperationReverseSubtract, MTLBlendOperationAdd, MTLBlendOperationAdd, MTLBlendOperationAdd };
    return kOps[op & 7];
}

id<MTLRenderPipelineState> GetPipeline(const Shader& vs, const Shader* ps, bool rect, RenderTarget* const color[4], bool depth, uint32_t colorMask, const uint32_t blend[4])
{
    std::vector<uint32_t> key = { vs.hash, ps ? ps->hash : 0, rect, depth };
    for (int i = 0; i < 4; i++)
    {
        key.push_back(color[i] ? uint32_t(color[i]->texture.pixelFormat) : 0);
        key.push_back(color[i] ? (colorMask >> (i * 4)) & 0xF : 0);
        key.push_back(color[i] ? blend[i] : 0);
    }
    auto found = g_pipelines.find(key);
    if (found != g_pipelines.end()) return found->second;

    MTLRenderPipelineDescriptor* d = [[MTLRenderPipelineDescriptor alloc] init];
    d.vertexFunction = rect ? vs.rect : vs.main;
    d.fragmentFunction = ps ? ps->main : nil;
    if (depth) d.depthAttachmentPixelFormat = d.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    for (int i = 0; i < 4; i++)
    {
        if (!color[i]) continue;
        MTLRenderPipelineColorAttachmentDescriptor* a = d.colorAttachments[i];
        a.pixelFormat = color[i]->texture.pixelFormat;
        uint32_t mask = (colorMask >> (i * 4)) & 0xF;
        a.writeMask = ((mask & 1) ? MTLColorWriteMaskRed : 0) | ((mask & 2) ? MTLColorWriteMaskGreen : 0)
            | ((mask & 4) ? MTLColorWriteMaskBlue : 0) | ((mask & 8) ? MTLColorWriteMaskAlpha : 0);
        uint32_t b = blend[i];
        a.blendingEnabled = (b & 0x1FFF1FFF) != 0x00010001; // one, zero, add
        a.sourceRGBBlendFactor = BlendFactor(b & 0x1F);
        a.rgbBlendOperation = BlendOperation(b >> 5);
        a.destinationRGBBlendFactor = BlendFactor((b >> 8) & 0x1F);
        a.sourceAlphaBlendFactor = BlendFactor((b >> 16) & 0x1F);
        a.alphaBlendOperation = BlendOperation(b >> 21);
        a.destinationAlphaBlendFactor = BlendFactor((b >> 24) & 0x1F);
    }
    NSError* error = nil;
    id<MTLRenderPipelineState> pipeline = [g_device newRenderPipelineStateWithDescriptor:d error:&error];
    if (!pipeline) LogOnce(std::string("pipeline creation failed: ") + error.localizedDescription.UTF8String);
    g_pipelines[key] = pipeline;
    return pipeline;
}

id<MTLDepthStencilState> GetDepthState(uint32_t control, uint32_t refMask, uint32_t refMaskBack)
{
    std::vector<uint32_t> key = { control, refMask & 0xFFFF00, refMaskBack & 0xFFFF00 };
    id<MTLDepthStencilState> __strong& state = g_depthStates[key];
    if (state) return state;
    MTLDepthStencilDescriptor* d = [[MTLDepthStencilDescriptor alloc] init];
    // The Xenos compare functions and stencil operations have Metal's numbering.
    bool depthTest = control & 2;
    d.depthCompareFunction = depthTest ? MTLCompareFunction((control >> 4) & 7) : MTLCompareFunctionAlways;
    d.depthWriteEnabled = depthTest && (control & 4);
    if (control & 1)
    {
        auto face = [](uint32_t bits, uint32_t masks)
        {
            MTLStencilDescriptor* s = [[MTLStencilDescriptor alloc] init];
            s.stencilCompareFunction = MTLCompareFunction(bits & 7);
            s.stencilFailureOperation = MTLStencilOperation((bits >> 3) & 7);
            s.depthStencilPassOperation = MTLStencilOperation((bits >> 6) & 7);
            s.depthFailureOperation = MTLStencilOperation((bits >> 9) & 7);
            s.readMask = (masks >> 8) & 0xFF;
            s.writeMask = (masks >> 16) & 0xFF;
            return s;
        };
        d.frontFaceStencil = face(control >> 8, refMask);
        d.backFaceStencil = (control & 0x80) ? face(control >> 20, refMaskBack) : d.frontFaceStencil;
    }
    state = [g_device newDepthStencilStateWithDescriptor:d];
    return state;
}

// ---- Geometry ----

// Turns any primitive type into a point, line, triangle or rectangle list.
bool ExpandPrimitives(uint32_t type, const std::vector<uint32_t>& in, bool resetEnabled, uint32_t resetIndex, std::vector<uint32_t>& out, MTLPrimitiveType& metalType)
{
    metalType = MTLPrimitiveTypeTriangle;
    size_t n = in.size();
    auto strips = [&](auto&& emit)
    {
        size_t start = 0;
        for (size_t i = 0; i <= n; i++)
        {
            if (i == n || (resetEnabled && in[i] == resetIndex)) { emit(start, i); start = i + 1; }
        }
    };
    switch (type)
    {
        case 1: metalType = MTLPrimitiveTypePoint; out = in; return true;
        case 2: metalType = MTLPrimitiveTypeLine; out = in; out.resize(n / 2 * 2); return true;
        case 3: case 12: // line strip, line loop
            metalType = MTLPrimitiveTypeLine;
            strips([&](size_t a, size_t b)
            {
                for (size_t i = a; i + 1 < b; i++) out.insert(out.end(), { in[i], in[i + 1] });
                if (type == 12 && b - a > 2) out.insert(out.end(), { in[b - 1], in[a] });
            });
            return true;
        case 4: case kPrimRectangleList: out = in; out.resize(n / 3 * 3); return true;
        case 5: // fan
            strips([&](size_t a, size_t b) { for (size_t i = a + 1; i + 1 < b; i++) out.insert(out.end(), { in[a], in[i], in[i + 1] }); });
            return true;
        case 6: // strip
            strips([&](size_t a, size_t b)
            {
                for (size_t i = a; i + 2 < b; i++)
                {
                    bool odd = (i - a) & 1;
                    out.insert(out.end(), { in[i], in[i + (odd ? 2 : 1)], in[i + (odd ? 1 : 2)] });
                }
            });
            return true;
        case 13: // quad list
            for (size_t i = 0; i + 3 < n; i += 4) out.insert(out.end(), { in[i], in[i + 1], in[i + 2], in[i], in[i + 2], in[i + 3] });
            return true;
        case 14: // quad strip
            for (size_t i = 0; i + 3 < n; i += 2) out.insert(out.end(), { in[i], in[i + 1], in[i + 3], in[i], in[i + 3], in[i + 2] });
            return true;
        default: return false;
    }
}

int32_t SignExtend15(uint32_t v) { return int32_t(v << 17) >> 17; }

struct Rect { int32_t left, top, right, bottom; };

Rect GetScissor(const GpuRegisterState& regs)
{
    uint32_t tl = regs.ReadRegister(PA_SC_WINDOW_SCISSOR_TL), br = regs.ReadRegister(PA_SC_WINDOW_SCISSOR_BR), offset = regs.ReadRegister(PA_SC_WINDOW_OFFSET);
    Rect r = { int32_t(tl & 0x7FFF), int32_t((tl >> 16) & 0x7FFF), int32_t(br & 0x7FFF), int32_t((br >> 16) & 0x7FFF) };
    if ((tl & 0x80000000u) == 0)
    {
        int32_t x = SignExtend15(offset), y = SignExtend15(offset >> 16);
        r.left += x; r.right += x; r.top += y; r.bottom += y;
    }
    return r;
}

// ---- Resolve ----

float HalfToFloat(uint16_t h) { __fp16 v; std::memcpy(&v, &h, 2); return v; }
uint16_t FloatToHalf(float f) { __fp16 v = f; uint16_t h; std::memcpy(&h, &v, 2); return h; }

void UnpackPixel(MTLPixelFormat format, const uint8_t* p, float out[4])
{
    out[0] = out[1] = out[2] = 0; out[3] = 1;
    uint32_t v;
    switch (format)
    {
        case MTLPixelFormatRGBA8Unorm: for (int i = 0; i < 4; i++) out[i] = p[i] / 255.0f; break;
        case MTLPixelFormatRGB10A2Unorm:
            std::memcpy(&v, p, 4);
            for (int i = 0; i < 3; i++) out[i] = ((v >> (i * 10)) & 0x3FF) / 1023.0f;
            out[3] = (v >> 30) / 3.0f;
            break;
        case MTLPixelFormatRGBA16Float: for (int i = 0; i < 4; i++) { uint16_t h; std::memcpy(&h, p + i * 2, 2); out[i] = HalfToFloat(h); } break;
        case MTLPixelFormatR32Float: std::memcpy(out, p, 4); break;
        case MTLPixelFormatRG32Float: std::memcpy(out, p, 8); break;
        default: break;
    }
}

bool PackPixel(uint32_t format, const float c[4], uint8_t* p)
{
    auto unorm = [](float v, uint32_t max) { return uint32_t(std::min(std::max(v, 0.0f), 1.0f) * float(max) + 0.5f); };
    uint32_t v;
    uint16_t h;
    switch (format)
    {
        case 2: p[0] = uint8_t(unorm(c[0], 255)); return true;
        case 4: h = uint16_t(unorm(c[0], 31) | (unorm(c[1], 63) << 5) | (unorm(c[2], 31) << 11)); std::memcpy(p, &h, 2); return true;
        case 6: case 14: case 50: for (int i = 0; i < 4; i++) p[i] = uint8_t(unorm(c[i], 255)); return true;
        case 7: case 54: v = unorm(c[0], 1023) | (unorm(c[1], 1023) << 10) | (unorm(c[2], 1023) << 20) | (unorm(c[3], 3) << 30); std::memcpy(p, &v, 4); return true;
        case 10: p[0] = uint8_t(unorm(c[0], 255)); p[1] = uint8_t(unorm(c[1], 255)); return true;
        case 24: case 25: case 26:
            for (int i = 0; i < (format == 24 ? 1 : format == 25 ? 2 : 4); i++) { h = uint16_t(unorm(c[i], 65535)); std::memcpy(p + i * 2, &h, 2); }
            return true;
        case 27: case 30: case 28: case 31: case 29: case 32:
            for (int i = 0; i < ((format == 27 || format == 30) ? 1 : (format == 28 || format == 31) ? 2 : 4); i++) { h = FloatToHalf(c[i]); std::memcpy(p + i * 2, &h, 2); }
            return true;
        case 36: std::memcpy(p, c, 4); return true;
        case 37: std::memcpy(p, c, 8); return true;
        case 38: std::memcpy(p, c, 16); return true;
        default: return false;
    }
}

uint32_t BytesPerPixel(MTLPixelFormat format)
{
    return (format == MTLPixelFormatRGBA16Float || format == MTLPixelFormatRG32Float) ? 8 : 4;
}

// The registers hold a pixel in the render target's own format.
void ClearPixel(const RenderTarget& target, uint32_t info, uint32_t high, uint32_t low, uint8_t pixel[8])
{
    float c[4] = { 0, 0, 0, 1 };
    uint32_t format = (info >> 16) & 0xF;
    MTLPixelFormat pixelFormat = target.texture.pixelFormat;
    if (pixelFormat != MTLPixelFormatRGBA16Float)
    {
        std::memcpy(pixel, &high, 4);
        std::memcpy(pixel + 4, &low, 4);
        return;
    }
    if (format == 3 || format == 12)
    {
        for (int i = 0; i < 3; i++) c[i] = Float7e3ToFloat((high >> (i * 10)) & 0x3FF);
        c[3] = (high >> 30) / 3.0f;
    }
    else if (format == 6 || format == 7)
    {
        const uint16_t h[4] = { uint16_t(high), uint16_t(high >> 16), uint16_t(low), uint16_t(low >> 16) };
        for (int i = 0; i < 4; i++) c[i] = HalfToFloat(h[i]);
    }
    PackPixel(32, c, pixel);
}

void ColorFromClearValue(const RenderTarget& target, uint32_t info, uint32_t high, uint32_t low, float color[4])
{
    uint8_t pixel[8] = {};
    ClearPixel(target, info, high, low, pixel);
    UnpackPixel(target.texture.pixelFormat, pixel, color);
}

void ClearColorRect(RenderTarget& target, uint32_t info, const Rect& r, uint32_t high, uint32_t low)
{
    MTLPixelFormat pixelFormat = target.texture.pixelFormat;
    uint8_t pixel[8] = {};
    ClearPixel(target, info, high, low, pixel);
    uint32_t bytes = BytesPerPixel(pixelFormat), width = r.right - r.left, height = r.bottom - r.top;
    std::vector<uint8_t> data(size_t(width) * height * bytes);
    for (size_t i = 0; i < size_t(width) * height; i++) std::memcpy(data.data() + i * bytes, pixel, bytes);
    [target.texture replaceRegion:MTLRegionMake2D(r.left, r.top, width, height) mipmapLevel:0 withBytes:data.data() bytesPerRow:width * bytes];
    target.initialized = true;
}

// Clears the whole surface: EDRAM contents outside the resolved rectangle of
// a depth buffer are not needed again by any title pass seen so far.
void ClearDepth(RenderTarget& target, uint32_t info, uint32_t value)
{
    MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.depthAttachment.texture = pass.stencilAttachment.texture = target.texture;
    pass.depthAttachment.loadAction = pass.stencilAttachment.loadAction = MTLLoadActionClear;
    pass.depthAttachment.storeAction = pass.stencilAttachment.storeAction = MTLStoreActionStore;
    pass.depthAttachment.clearDepth = ((info >> 16) & 1) ? std::min(Float20e4ToFloat(value >> 8), 1.0f) : float(value >> 8) / 16777215.0f;
    pass.stencilAttachment.clearStencil = value & 0xFF;
    [[Commands() renderCommandEncoderWithDescriptor:pass] endEncoding];
    target.initialized = true;
}

// Copies a rectangle of a render target into a texture of its own. Depth
// becomes R32Float; stencil is dropped.
id<MTLTexture> CopyTarget(RenderTarget& target, const Rect& r, bool depth)
{
    uint32_t width = r.right - r.left, height = r.bottom - r.top;
    MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:depth ? MTLPixelFormatR32Float : target.texture.pixelFormat
                                                                                 width:width height:height mipmapped:NO];
    d.usage = MTLTextureUsageShaderRead;
    d.storageMode = MTLStorageModeShared;
    id<MTLTexture> copy = [g_device newTextureWithDescriptor:d];
    if (!target.initialized)
    {
        RenderTarget* color[4] = { depth ? nullptr : &target };
        BindTargets(color, depth ? &target : nullptr); // performs the pending clear
    }
    EndEncoder();
    id<MTLBlitCommandEncoder> blit = [Commands() blitCommandEncoder];
    MTLOrigin origin = MTLOriginMake(r.left, r.top, 0);
    MTLSize size = MTLSizeMake(width, height, 1);
    if (depth)
    {
        // Metal copies depth to color only by way of a buffer.
        id<MTLBuffer> buffer = [g_device newBufferWithLength:size_t(width) * height * 4 options:MTLResourceStorageModePrivate];
        [blit copyFromTexture:target.texture sourceSlice:0 sourceLevel:0 sourceOrigin:origin sourceSize:size toBuffer:buffer destinationOffset:0
            destinationBytesPerRow:width * 4 destinationBytesPerImage:0 options:MTLBlitOptionDepthFromDepthStencil];
        [blit copyFromBuffer:buffer sourceOffset:0 sourceBytesPerRow:width * 4 sourceBytesPerImage:0 sourceSize:size
                   toTexture:copy destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    }
    else
    {
        [blit copyFromTexture:target.texture sourceSlice:0 sourceLevel:0 sourceOrigin:origin sourceSize:size
                    toTexture:copy destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    }
    [blit endEncoding];
    return copy;
}

void Resolve(const GpuRegisterState& regs, const std::vector<uint32_t>& indices)
{
    if (indices.size() < 3) return;
    // The rectangle comes as three vertices of two floats, in pixels.
    uint32_t fetch0 = regs.ReadRegister(FETCH_CONSTANTS), fetch1 = regs.ReadRegister(FETCH_CONSTANTS + 1);
    float minX = INFINITY, minY = INFINITY, maxX = -INFINITY, maxY = -INFINITY;
    for (int i = 0; i < 3; i++)
    {
        uint32_t address = (fetch0 & 0x1FFFFFFC) + indices[i] * 8;
        if (address + 8 > kPhysicalSize) return;
        uint32_t v[2];
        std::memcpy(v, g_memory + address, 8);
        SwapEndian(reinterpret_cast<uint8_t*>(v), 8, fetch1 & 3);
        minX = std::min(minX, AsFloat(v[0])); maxX = std::max(maxX, AsFloat(v[0]));
        minY = std::min(minY, AsFloat(v[1])); maxY = std::max(maxY, AsFloat(v[1]));
    }
    int32_t offsetX = 0, offsetY = 0;
    if (regs.ReadRegister(PA_SU_SC_MODE_CNTL) & 0x10000)
    {
        uint32_t offset = regs.ReadRegister(PA_SC_WINDOW_OFFSET);
        offsetX = SignExtend15(offset);
        offsetY = SignExtend15(offset >> 16);
    }
    uint32_t pitch = regs.ReadRegister(RB_SURFACE_INFO) & 0x3FFF;
    Rect scissor = GetScissor(regs);
    Rect r = { std::max({ int32_t(std::lround(minX)) + offsetX, scissor.left, 0 }), std::max({ int32_t(std::lround(minY)) + offsetY, scissor.top, 0 }),
        std::min({ int32_t(std::lround(maxX)) + offsetX, scissor.right, int32_t(pitch) }), std::min({ int32_t(std::lround(maxY)) + offsetY, scissor.bottom, int32_t(kTargetHeight) }) };
    if (r.left >= r.right || r.top >= r.bottom) { LogOnce("resolve with an empty rectangle"); return; }

    uint32_t control = regs.ReadRegister(RB_COPY_CONTROL), destInfo = regs.ReadRegister(RB_COPY_DEST_INFO);
    uint32_t sourceSelect = control & 7, command = (control >> 20) & 3;
    bool depth = sourceSelect == 4;
    uint32_t depthInfo = regs.ReadRegister(RB_DEPTH_INFO);
    uint32_t colorInfo = regs.ReadRegister(sourceSelect == 0 || depth ? uint32_t(RB_COLOR_INFO) : RB_COLOR1_INFO + (sourceSelect & 3) - 1);
    if (sourceSelect > 4) { LogOnce("resolve source " + std::to_string(sourceSelect)); return; }

    // Clears without a copy also come through here (command 3).
    if (command <= 1)
    {
        uint32_t width = r.right - r.left, height = r.bottom - r.top;
        uint32_t destFormat = (destInfo >> 7) & 0x3F, destPitch = regs.ReadRegister(RB_COPY_DEST_PITCH) & 0x3FFF;
        TextureFormatInfo format = GetTextureFormatInfo(destFormat);
        uint32_t base = regs.ReadRegister(RB_COPY_DEST_BASE) & 0x1FFFFFFF;
        bool swap = (destInfo >> 24) & 1;
        float scale = __builtin_ldexpf(1.0f, int32_t(destInfo << 10) >> 26);
        RenderTarget& target = GetTarget(depth ? depthInfo : colorInfo, pitch, depth);
        MTLPixelFormat sourceFormat = target.texture.pixelFormat;
        bool sameLayout = depth || (scale == 1.0f && ((sourceFormat == MTLPixelFormatRGBA8Unorm && destFormat == 6)
            || (sourceFormat == MTLPixelFormatRGB10A2Unorm && destFormat == 7 && !swap) || (sourceFormat == MTLPixelFormatRGBA16Float && destFormat == 32 && !swap)));
        g_statistics.resolves++;
        if (sameLayout)
        {
            ResolvedPiece piece = {};
            piece.texture = CopyTarget(target, r, depth);
            piece.bytes = depth ? 4 : format.bytesPerBlock;
            piece.pitch = destPitch;
            // The base already points at the 32x32 tile grid origin the
            // rectangle's coordinates count from.
            piece.base = base + ((uint32_t(r.top) / 32) * piece.PitchTiles() + uint32_t(r.left) / 32) * piece.TileBytes();
            piece.left = uint32_t(r.left) % 32;
            piece.top = uint32_t(r.top) % 32;
            piece.width = width;
            piece.height = height;
            piece.format = destFormat;
            piece.endian = destInfo & 7;
            piece.swapRedBlue = swap && !depth;
            piece.depth = depth;
            piece.depthIsFloat = (depthInfo >> 16) & 1;
            if (uint64_t(piece.base) < kPhysicalSize && piece.End() <= kPhysicalSize) AddPiece(std::move(piece));
        }
        else
        {
            // The layout changes: convert on the CPU, straight to memory.
            SubmitAndWait();
            uint32_t bytes = format.bytesPerBlock, sourceBytes = BytesPerPixel(sourceFormat);
            std::vector<uint8_t> source(size_t(width) * height * sourceBytes), pixels(size_t(width) * height * bytes);
            [target.texture getBytes:source.data() bytesPerRow:width * sourceBytes fromRegion:MTLRegionMake2D(r.left, r.top, width, height) mipmapLevel:0];
            for (size_t i = 0; i < size_t(width) * height; i++)
            {
                float c[4];
                UnpackPixel(sourceFormat, source.data() + i * sourceBytes, c);
                for (float& v : c) v *= scale;
                if (swap) std::swap(c[0], c[2]);
                if (!format.supported || !PackPixel(destFormat, c, pixels.data() + i * bytes)) { LogOnce("resolve to format " + std::to_string(destFormat)); return; }
            }
            SwapEndian(pixels.data(), pixels.size(), destInfo & 7);
            for (uint32_t y = 0; y < height; y++)
            {
                WriteTiledRow(g_memory + base, kPhysicalSize - base, pixels.data() + size_t(y) * width * bytes, r.left, r.top + y, width, destPitch, bytes);
            }
            g_epoch++;
            g_statistics.resolvesToMemory++;
        }
    }
    else if (command == 2)
    {
        LogOnce("constant-fill resolve is not implemented");
    }

    if ((control & 0x100) && r.left == 0 && r.top == 0 && r.right == int32_t(pitch))
    {
        // The rectangle starts the surface and spans it: nothing below is live,
        // so clearing on next use, without waiting for the GPU, is enough.
        RenderTarget& target = GetTarget(colorInfo, pitch, false);
        EndEncoder();
        target.initialized = false;
        ColorFromClearValue(target, colorInfo, regs.ReadRegister(RB_COLOR_CLEAR), regs.ReadRegister(RB_COLOR_CLEAR_LO), target.clearColor);
    }
    else if (control & 0x100)
    {
        SubmitAndWait();
        ClearColorRect(GetTarget(colorInfo, pitch, false), colorInfo, r, regs.ReadRegister(RB_COLOR_CLEAR), regs.ReadRegister(RB_COLOR_CLEAR_LO));
    }
    if (control & 0x200)
    {
        EndEncoder();
        ClearDepth(GetTarget(depthInfo, pitch, true), depthInfo, regs.ReadRegister(RB_DEPTH_CLEAR));
    }
    Submit(); // keep the GPU busy while the next tile is recorded
}

void SaveScreenshot(id<MTLTexture> texture)
{
    MTLPixelFormat format = texture.pixelFormat;
    if (g_screenshotDirectory.empty() || Clock::now() < g_nextScreenshot || (format != MTLPixelFormatRGBA8Unorm && format != MTLPixelFormatRGB10A2Unorm)) return;
    g_nextScreenshot = Clock::now() + std::chrono::seconds(1);
    size_t width = texture.width, height = texture.height;
    std::vector<uint8_t> pixels(width * height * 4);
    [texture getBytes:pixels.data() bytesPerRow:width * 4 fromRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:0];
    // getBytes ignores the texture's swizzle.
    MTLTextureSwizzleChannels swizzle = texture.swizzle;
    const MTLTextureSwizzle channels[3] = { swizzle.red, swizzle.green, swizzle.blue };
    NSBitmapImageRep* image = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:nullptr pixelsWide:width pixelsHigh:height bitsPerSample:8
        samplesPerPixel:3 hasAlpha:NO isPlanar:NO colorSpaceName:NSDeviceRGBColorSpace bytesPerRow:width * 3 bitsPerPixel:24];
    uint8_t* out = image.bitmapData;
    for (size_t i = 0; i < width * height; i++)
    {
        float c[6] = { 0, 1, 0, 0, 0, 0 }; // indexed by MTLTextureSwizzle: zero, one, red, green, blue, alpha
        UnpackPixel(format, pixels.data() + i * 4, c + 2);
        for (int k = 0; k < 3; k++) out[i * 3 + k] = uint8_t(c[channels[k]] * 255.0f + 0.5f);
    }
    NSData* png = [image representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
    char name[32];
    snprintf(name, sizeof(name), "/frame_%04d.png", g_screenshotCount++);
    if (![png writeToFile:@((g_screenshotDirectory + name).c_str()) atomically:NO]) LogOnce("could not write a screenshot to " + g_screenshotDirectory);
    static uint64_t lastSwaps = 0;
    fprintf(stderr, "[gpu] saved %s, %llu swaps since the previous one\n", name + 1, g_statistics.swaps - lastSwaps);
    lastSwaps = g_statistics.swaps;
}

bool CompileShader(Shader& shader, bool pixel)
{
    NSError* error = nil;
    MTLCompileOptions* options = [[MTLCompileOptions alloc] init];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    options.fastMathEnabled = NO; // the translation relies on zero, infinity and NaN rules
#pragma clang diagnostic pop
    id<MTLLibrary> library = [g_device newLibraryWithSource:@(shader.translation.source.c_str()) options:options error:&error];
    if (!library)
    {
        LogOnce(std::string("shader compilation failed: ") + error.localizedDescription.UTF8String);
        return false;
    }
    shader.main = [library newFunctionWithName:pixel ? @"ps_main" : @"vs_main"];
    if (!pixel) shader.rect = [library newFunctionWithName:@"vs_rect"];
    return shader.main != nil;
}

void Draw(const GpuRegisterState& regs, uint32_t primitiveType, const std::vector<uint32_t>& guestIndices)
{
    uint32_t mode = regs.ReadRegister(RB_MODECONTROL) & 7;
    if (mode == kModeCopy) { Resolve(regs, guestIndices); return; }

    Shader* vs = g_currentShader[0];
    Shader* ps = mode == kModeDepthOnly ? nullptr : g_currentShader[1];
    if (!vs || !vs->main || (mode != kModeDepthOnly && (!ps || !ps->main))) { g_statistics.skippedDraws++; return; }

    std::vector<uint32_t> indices;
    MTLPrimitiveType metalType;
    uint32_t modeControl = regs.ReadRegister(PA_SU_SC_MODE_CNTL);
    if (!ExpandPrimitives(primitiveType, guestIndices, modeControl & 0x200000, regs.ReadRegister(0x2103), indices, metalType))
    {
        LogOnce("unsupported primitive type " + std::to_string(primitiveType));
        g_statistics.skippedDraws++;
        return;
    }
    if (indices.empty()) return;
    bool rect = primitiveType == kPrimRectangleList;

    // Render targets.
    uint32_t pitch = regs.ReadRegister(RB_SURFACE_INFO) & 0x3FFF;
    if (pitch == 0) { g_statistics.skippedDraws++; return; }
    uint32_t colorMask = ps ? regs.ReadRegister(RB_COLOR_MASK) : 0;
    uint32_t depthControl = regs.ReadRegister(RB_DEPTHCONTROL);
    RenderTarget* color[4] = {};
    uint32_t colorInfo[4], blend[4];
    for (uint32_t i = 0; i < 4; i++)
    {
        colorInfo[i] = regs.ReadRegister(i == 0 ? uint32_t(RB_COLOR_INFO) : RB_COLOR1_INFO + i - 1);
        blend[i] = regs.ReadRegister(i == 0 ? uint32_t(RB_BLENDCONTROL0) : RB_BLENDCONTROL1 + i - 1);
        if (ps && ((colorMask >> (i * 4)) & 0xF) && (ps->translation.colorTargetsWritten & (1u << i))) color[i] = &GetTarget(colorInfo[i], pitch, false);
    }
    RenderTarget* depth = (depthControl & 3) ? &GetTarget(regs.ReadRegister(RB_DEPTH_INFO), pitch, true) : nullptr;
    if (!color[0] && !color[1] && !color[2] && !color[3] && !depth) return; // no visible effect

    Rect scissor = GetScissor(regs);
    scissor.left = std::max(scissor.left, 0);
    scissor.top = std::max(scissor.top, 0);
    scissor.right = std::min(scissor.right, int32_t(pitch));
    scissor.bottom = std::min(scissor.bottom, int32_t(kTargetHeight));
    if (scissor.left >= scissor.right || scissor.top >= scissor.bottom) return;

    id<MTLRenderPipelineState> pipeline = GetPipeline(*vs, ps, rect, color, depth != nullptr, colorMask, blend);
    if (!pipeline) { g_statistics.skippedDraws++; return; }

    // Uniforms. Guest positions become pixels through the viewport (when its
    // parts are enabled) and the window offset, then host clip space.
    DrawUniforms uniforms = {};
    uint32_t vte = regs.ReadRegister(PA_CL_VTE_CNTL);
    auto viewport = [&](uint32_t bit, uint32_t index, float otherwise) { return ((vte >> bit) & 1) ? AsFloat(regs.ReadRegister(PA_CL_VPORT_XSCALE + index)) : otherwise; };
    float scaleX = viewport(0, 0, 1), offsetX = viewport(1, 1, 0), scaleY = viewport(2, 2, 1), offsetY = viewport(3, 3, 0);
    if (modeControl & 0x10000)
    {
        uint32_t offset = regs.ReadRegister(PA_SC_WINDOW_OFFSET);
        offsetX += float(SignExtend15(offset));
        offsetY += float(SignExtend15(offset >> 16));
    }
    if ((regs.ReadRegister(PA_SU_VTX_CNTL) & 1) == 0)
    {
        offsetX += 0.5f; // Direct3D 9 rule: pixel centers at whole coordinates
        offsetY += 0.5f;
    }
    float width = float(pitch), height = float(kTargetHeight);
    uniforms.ndcScale[0] = scaleX * 2 / width;
    uniforms.ndcScale[1] = -scaleY * 2 / height;
    uniforms.ndcScale[2] = viewport(4, 4, 1);
    uniforms.ndcOffset[0] = offsetX * 2 / width - 1;
    uniforms.ndcOffset[1] = 1 - offsetY * 2 / height;
    uniforms.ndcOffset[2] = viewport(5, 5, 0);
    for (uint32_t i = 0; i < 192; i++) uniforms.fetch[i] = regs.ReadRegister(FETCH_CONSTANTS + i);
    for (uint32_t i = 0; i < 8; i++) uniforms.bools[i] = regs.ReadRegister(BOOL_CONSTANTS + i);
    for (uint32_t i = 0; i < 32; i++) uniforms.loops[i] = regs.ReadRegister(LOOP_CONSTANTS + i);
    uniforms.vteControl = vte;
    uniforms.alphaTest = regs.ReadRegister(RB_COLORCONTROL) & 0xF;
    uniforms.alphaRef = AsFloat(regs.ReadRegister(RB_ALPHA_REF));
    uniforms.pointSize = float(regs.ReadRegister(PA_SU_POINT_SIZE) & 0xFFFF) / 8.0f;
    for (int i = 0; i < 4; i++) uniforms.colorScale[i] = __builtin_ldexpf(1.0f, int32_t(colorInfo[i] << 6) >> 26);

    // Textures first: they may need copies, which end the current encoder.
    struct BoundTexture { id<MTLTexture> texture; id<MTLSamplerState> sampler; };
    std::vector<BoundTexture> bound[2];
    for (int stage = 0; stage < 2; stage++)
    {
        const Shader* shader = stage == 0 ? vs : ps;
        if (!shader) continue;
        for (const TextureBinding& binding : shader->translation.textures)
        {
            const uint32_t* fetch = uniforms.fetch + binding.fetchConstant * 6;
            id<MTLTexture> texture = GetTexture(fetch);
            bound[stage].push_back({ texture ? texture : g_blackTexture, GetSampler(fetch, binding) });
        }
    }
    BindTargets(color, depth);
    id<MTLRenderCommandEncoder> e = g_encoder;
    [e setRenderPipelineState:pipeline];
    [e setViewport:(MTLViewport){ 0, 0, width, height, 0, 1 }];
    [e setScissorRect:(MTLScissorRect){ NSUInteger(scissor.left), NSUInteger(scissor.top), NSUInteger(scissor.right - scissor.left), NSUInteger(scissor.bottom - scissor.top) }];
    if (depth)
    {
        uint32_t refMask = regs.ReadRegister(RB_STENCILREFMASK), refMaskBack = regs.ReadRegister(RB_STENCILREFMASK_BF);
        [e setDepthStencilState:GetDepthState(depthControl, refMask, refMaskBack)];
        [e setStencilFrontReferenceValue:refMask & 0xFF backReferenceValue:((depthControl & 0x80) ? refMaskBack : refMask) & 0xFF];
    }
    [e setDepthClipMode:(regs.ReadRegister(PA_CL_CLIP_CNTL) & 0x10000) ? MTLDepthClipModeClamp : MTLDepthClipModeClip];
    [e setFrontFacingWinding:(modeControl & 4) ? MTLWindingClockwise : MTLWindingCounterClockwise];
    bool cullable = !rect && metalType == MTLPrimitiveTypeTriangle;
    [e setCullMode:!cullable ? MTLCullModeNone : (modeControl & 1) ? MTLCullModeFront : (modeControl & 2) ? MTLCullModeBack : MTLCullModeNone];
    [e setBlendColorRed:AsFloat(regs.ReadRegister(RB_BLEND_RED)) green:AsFloat(regs.ReadRegister(RB_BLEND_RED + 1))
                   blue:AsFloat(regs.ReadRegister(RB_BLEND_RED + 2)) alpha:AsFloat(regs.ReadRegister(RB_BLEND_RED + 3))];

    uint32_t constants[2][1024];
    for (uint32_t i = 0; i < 1024; i++)
    {
        constants[0][i] = regs.ReadRegister(ALU_CONSTANTS + i);
        constants[1][i] = regs.ReadRegister(ALU_CONSTANTS + 1024 + i);
    }
    [e setVertexBuffer:g_memoryBuffer offset:0 atIndex:0];
    [e setVertexBytes:constants[0] length:sizeof(constants[0]) atIndex:1];
    [e setVertexBytes:&uniforms length:sizeof(uniforms) atIndex:2];
    BufferRange indexData = Upload(indices.data(), indices.size() * 4);
    if (rect) [e setVertexBuffer:indexData.buffer offset:indexData.offset atIndex:3];
    [e setFragmentBytes:constants[1] length:sizeof(constants[1]) atIndex:1];
    [e setFragmentBytes:&uniforms length:sizeof(uniforms) atIndex:2];
    for (int stage = 0; stage < 2; stage++)
    {
        for (size_t i = 0; i < bound[stage].size(); i++)
        {
            if (stage == 1)
            {
                [e setFragmentTexture:bound[stage][i].texture atIndex:i];
                [e setFragmentSamplerState:bound[stage][i].sampler atIndex:i];
            }
            else
            {
                [e setVertexTexture:bound[stage][i].texture atIndex:i];
                [e setVertexSamplerState:bound[stage][i].sampler atIndex:i];
            }
        }
    }
    if (rect)
    {
        [e drawPrimitives:metalType vertexStart:0 vertexCount:indices.size() * 2];
    }
    else
    {
        [e drawIndexedPrimitives:metalType indexCount:indices.size() indexType:MTLIndexTypeUInt32 indexBuffer:indexData.buffer indexBufferOffset:indexData.offset];
    }
    g_statistics.draws++;
}
}

bool GpuRenderer_Init(uint8_t* physicalMemory, const std::string& screenshotDirectory)
{
    @autoreleasepool
    {
        g_memory = physicalMemory;
        g_screenshotDirectory = screenshotDirectory;
        g_nextScreenshot = Clock::now();
        g_device = MTLCreateSystemDefaultDevice();
        if (!g_device) return false;
        g_queue = [g_device newCommandQueue];
        g_memoryBuffer = [g_device newBufferWithBytesNoCopy:physicalMemory length:kPhysicalSize options:MTLResourceStorageModeShared deallocator:nil];
        if (!g_memoryBuffer) { fprintf(stderr, "[gpu] cannot map guest memory for the GPU\n"); return false; }
        MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:1 height:1 mipmapped:NO];
        d.usage = MTLTextureUsageShaderRead;
        g_blackTexture = [g_device newTextureWithDescriptor:d];
        const uint8_t black[4] = { 0, 0, 0, 255 };
        [g_blackTexture replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:black bytesPerRow:4];
        g_active = true;
        return true;
    }
}

bool GpuRenderer_IsActive() { return g_active; }

void GpuRenderer_SetShader(bool pixelShader, std::vector<uint32_t>&& microcode)
{
    @autoreleasepool
    {
        uint32_t hash = Fnv1aHash(microcode.data(), microcode.size() * 4);
        auto [it, isNew] = g_shaders[pixelShader].try_emplace(hash);
        Shader& shader = it->second;
        if (isNew)
        {
            shader.hash = hash;
            shader.translation = TranslateXenosShader(microcode.data(), uint32_t(microcode.size()), pixelShader ? XenosShaderType::Pixel : XenosShaderType::Vertex);
            char name[32];
            snprintf(name, sizeof(name), "%s shader %08X", pixelShader ? "pixel" : "vertex", hash);
            if (!shader.translation.success) LogOnce(std::string(name) + " not translated: " + shader.translation.error);
            else if (CompileShader(shader, pixelShader)) fprintf(stderr, "[gpu] %s ready\n", name);
        }
        g_currentShader[pixelShader] = &shader;
    }
}

void GpuRenderer_Draw(const GpuRegisterState& regs, uint32_t primitiveType, const std::vector<uint32_t>& indices)
{
    @autoreleasepool { Draw(regs, primitiveType, indices); }
}

void GpuRenderer_Finish()
{
    @autoreleasepool { SubmitAndWait(); }
    g_epoch++;
}

void GpuRenderer_Swap(const uint32_t fetchConstant[6])
{
    @autoreleasepool
    {
        g_epoch++;
        id<MTLTexture> texture = GetTexture(fetchConstant, true);
        GpuRenderer_Finish();
        if (!texture) return;
        {
            std::lock_guard<std::mutex> lock(g_frontBufferMutex);
            g_frontBuffer = texture;
        }
        SaveScreenshot(texture);
        g_statistics.swaps++;
    }
}

void GpuRenderer_PrintStatistics()
{
    const Statistics& s = g_statistics;
    fprintf(stderr, "[gpu] %llu draws (%llu skipped), %llu resolves (%llu through memory), %llu swaps, %llu texture uploads; seconds waiting %.2f, loading textures %.2f\n",
        s.draws, s.skippedDraws, s.resolves, s.resolvesToMemory, s.swaps, s.textureUploads, s.finishSeconds, s.textureSeconds);
}

id<MTLDevice> GpuRenderer_Device() { return g_device; }

id<MTLTexture> GpuRenderer_FrontBuffer()
{
    std::lock_guard<std::mutex> lock(g_frontBufferMutex);
    return g_frontBuffer;
}
