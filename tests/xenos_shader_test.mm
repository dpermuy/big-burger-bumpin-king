// Translates small hand-written shaders, compiles them with Metal, and checks
// the pixels they produce.
#include "../host/xenos_shader.h"
#import <Metal/Metal.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

static int g_failures = 0;
static void Check(bool ok, const char* what)
{
    if (!ok) { fprintf(stderr, "FAILED: %s\n", what); g_failures++; }
}

struct Program
{
    std::vector<uint32_t> cf, code;
    // One control-flow pair is three dwords; instructions follow all pairs.
    static void Pair(std::vector<uint32_t>& out, uint32_t a0, uint32_t a1, uint32_t b0, uint32_t b1)
    {
        out.insert(out.end(), { a0, a1 | (b0 << 16), (b0 >> 16) | (b1 << 16) });
    }
};

static constexpr uint32_t kExecEnd = 0x2000, kNop = 0;
static uint32_t Exec(uint32_t address, uint32_t count, uint32_t sequence = 0) { return address | (count << 12) | (sequence << 16); }

struct Source { bool temp; uint32_t reg; uint32_t swizzle; bool negate; };
static void Alu(std::vector<uint32_t>& out, uint32_t vectorOp, uint32_t scalarOp, uint32_t dest, bool exported, uint32_t vectorMask, uint32_t scalarMask,
    Source a, Source b, Source c = { false, 0, 0, false }, uint32_t scalarDest = 0)
{
    out.push_back(dest | (scalarDest << 8) | (exported ? 0x8000u : 0) | (vectorMask << 16) | (scalarMask << 20) | (scalarOp << 26));
    out.push_back((a.swizzle << 16) | (b.swizzle << 8) | c.swizzle | (uint32_t(a.negate) << 26) | (uint32_t(b.negate) << 25) | (uint32_t(c.negate) << 24));
    out.push_back((a.reg << 16) | (b.reg << 8) | c.reg | (vectorOp << 24) | (uint32_t(a.temp) << 31) | (uint32_t(b.temp) << 30) | (uint32_t(c.temp) << 29));
}

int main()
{
    @autoreleasepool
    {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) { printf("xenos_shader_test: no Metal device, skipped\n"); return 77; }

        // Vertex: position = fetch(slot 0, two floats), z = 0, w = 1.
        std::vector<uint32_t> vs;
        Program::Pair(vs, Exec(1, 2, 1), kExecEnd, 0, kNop);
        vs.insert(vs.end(), { 0x00080000u, 0x00250000u | 0xB08u, 2u }); // r0.xy01, slot 0, stride 2
        Alu(vs, 2, 50, 62, true, 0xF, 0, { true, 0, 0, false }, { true, 0, 0, false });

        // Pixel: r1 = c0 * c1 + c2, r2.x = c3.w * r1.x (packed scalar multiply),
        // color = (r1.x, -r1.y + r2.x, r1.z, 1).
        std::vector<uint32_t> ps;
        Program::Pair(ps, Exec(1, 4), kExecEnd, 0, kNop);
        Alu(ps, 11, 50, 1, false, 0xF, 0, { false, 0, 0, false }, { false, 1, 0, false }, { false, 2, 0, false });
        Alu(ps, 0, 43, 0, false, 0, 1, { true, 0, 0, false }, { true, 0, 0, false }, { false, 3, 0, false }, 2);
        Alu(ps, 2, 50, 0, true, 0xD, 8, { true, 1, 0, false }, { true, 1, 0, false });
        Alu(ps, 0, 50, 0, true, 2, 0, { true, 1, 0, true }, { true, 2, 0xFF & (3u << 2), false });

        TranslatedShader v = TranslateXenosShader(vs.data(), uint32_t(vs.size()), XenosShaderType::Vertex);
        TranslatedShader p = TranslateXenosShader(ps.data(), uint32_t(ps.size()), XenosShaderType::Pixel);
        Check(v.success, v.error.c_str());
        Check(p.success && p.colorTargetsWritten == 1, p.error.c_str());

        // A shader with a texture fetch, a loop and a predicate has to compile.
        std::vector<uint32_t> loop;
        Program::Pair(loop, 3u, 0x7000, Exec(2, 2, 1), 0x1000);
        Program::Pair(loop, 1u, 0x8000, Exec(4, 1), kExecEnd);
        loop.insert(loop.end(), { 0x10081001u, 0x1F1FF688u, 0x00004000u });
        Alu(loop, 20, 27, 3, false, 0xF, 1, { true, 1, 0, false }, { false, 7, 0, false }, { true, 1, 0, false }, 4);
        Alu(loop, 2, 50, 0, true, 0xF, 0, { true, 1, 0, false }, { true, 3, 0, false });
        TranslatedShader l = TranslateXenosShader(loop.data(), uint32_t(loop.size()), XenosShaderType::Pixel);
        Check(l.success && l.textures.size() == 1 && l.textures[0].dimension == 1, "loop shader translates");

        NSError* error = nil;
        id<MTLLibrary> vl = [device newLibraryWithSource:@(v.source.c_str()) options:nil error:&error];
        if (!vl) { fprintf(stderr, "%s\n", error.localizedDescription.UTF8String); return 1; }
        id<MTLLibrary> pl = [device newLibraryWithSource:@(p.source.c_str()) options:nil error:&error];
        if (!pl) { fprintf(stderr, "%s\n", error.localizedDescription.UTF8String); return 1; }
        id<MTLLibrary> ll = [device newLibraryWithSource:@(l.source.c_str()) options:nil error:&error];
        if (!ll) { fprintf(stderr, "%s\n", error.localizedDescription.UTF8String); return 1; }

        // Draw a rectangle list over the left half of an 8x8 target.
        MTLRenderPipelineDescriptor* d = [[MTLRenderPipelineDescriptor alloc] init];
        d.vertexFunction = [vl newFunctionWithName:@"vs_rect"];
        d.fragmentFunction = [pl newFunctionWithName:@"ps_main"];
        d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
        id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:d error:&error];
        if (!pipeline) { fprintf(stderr, "%s\n", error.localizedDescription.UTF8String); return 1; }
        MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> target = [device newTextureWithDescriptor:td];

        // Big-endian vertices at byte 64: (0,0) (4,0) (0,8), so the right angle comes first.
        id<MTLBuffer> memory = [device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        const float corners[] = { 0, 0, 4, 0, 0, 8 };
        for (int i = 0; i < 6; i++)
        {
            uint32_t bits;
            memcpy(&bits, &corners[i], 4);
            static_cast<uint32_t*>(memory.contents)[16 + i] = __builtin_bswap32(bits);
        }
        DrawUniforms u = {};
        u.fetch[0] = 64 | 3;
        u.fetch[1] = 2;
        u.vteControl = 0x300;
        u.ndcScale[0] = 2.0f / 8; u.ndcScale[1] = -2.0f / 8; u.ndcScale[2] = 1;
        u.ndcOffset[0] = -1; u.ndcOffset[1] = 1;
        for (float& s : u.colorScale) s = 1;
        const float constants[256][4] = { { 2, 3, 0, 1 }, { 0.25f, 0.5f, INFINITY, 1 }, { 0.125f, 0, 0.75f, 0 }, { 0, 0, 0, 4 } };
        const uint32_t indices[] = { 0, 1, 2 };

        id<MTLCommandBuffer> commands = [[device newCommandQueue] commandBuffer];
        MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(9, 9, 9, 9);
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e = [commands renderCommandEncoderWithDescriptor:pass];
        [e setRenderPipelineState:pipeline];
        [e setVertexBuffer:memory offset:0 atIndex:0];
        [e setVertexBytes:constants length:sizeof(constants) atIndex:1];
        [e setVertexBytes:&u length:sizeof(u) atIndex:2];
        [e setVertexBytes:indices length:sizeof(indices) atIndex:3];
        [e setFragmentBytes:constants length:sizeof(constants) atIndex:1];
        [e setFragmentBytes:&u length:sizeof(u) atIndex:2];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [e endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        float pixels[8][8][4];
        [target getBytes:pixels bytesPerRow:sizeof(pixels[0]) fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];

        // r1 = (0.625, 1.5, 0 * inf + 0.75 = 0.75, 1), r2.x = 4 * 0.625 = 2.5.
        const float expected[4] = { 0.625f, 1.0f, 0.75f, 1.0f };
        bool inside = true, outside = true;
        for (int y = 0; y < 8; y++)
            for (int x = 0; x < 8; x++)
                for (int k = 0; k < 4; k++)
                {
                    if (x < 4) inside = inside && std::fabs(pixels[y][x][k] - expected[k]) < 1e-5f;
                    else outside = outside && pixels[y][x][k] == 9.0f;
                }
        if (!inside) fprintf(stderr, "pixel: %g %g %g %g\n", pixels[7][3][0], pixels[7][3][1], pixels[7][3][2], pixels[7][3][3]);
        Check(inside, "pixels inside the rectangle");
        Check(outside, "pixels outside the rectangle");
    }
    if (g_failures == 0) printf("xenos_shader_test: OK\n");
    return g_failures == 0 ? 0 : 1;
}
