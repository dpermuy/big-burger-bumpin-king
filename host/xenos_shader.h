#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// Translates Xenos shader microcode to Metal Shading Language. No Metal or
// PM4 dependency: the input is host-order dwords, the output is source text
// plus the list of textures the shader samples.

enum class XenosShaderType { Vertex, Pixel };

// One texture + sampler slot of the translated shader. The slot number is the
// index in TranslatedShader::textures.
struct TextureBinding
{
    uint32_t fetchConstant; // 0-31, six registers each at 0x4800
    uint32_t magFilter;     // 0 point, 1 linear, 3 = use the fetch constant
    uint32_t minFilter;
    uint32_t dimension;     // 0 1D, 1 2D, 2 3D, 3 cube

    bool operator==(const TextureBinding& o) const
    {
        return fetchConstant == o.fetchConstant && magFilter == o.magFilter && minFilter == o.minFilter && dimension == o.dimension;
    }
};

struct TranslatedShader
{
    bool success = false;
    std::string error;
    // Vertex: functions vs_main and vs_rect. Pixel: function ps_main.
    std::string source;
    std::vector<TextureBinding> textures;
    uint32_t colorTargetsWritten = 0; // bit n = color target n
    bool writesDepth = false;
};

TranslatedShader TranslateXenosShader(const uint32_t* dwords, uint32_t dwordCount, XenosShaderType type);

// Layout shared with the generated source (struct DrawUniforms there).
struct DrawUniforms
{
    float ndcScale[4];
    float ndcOffset[4];
    uint32_t fetch[192];
    uint32_t bools[8];
    uint32_t loops[32];
    uint32_t vteControl; // PA_CL_VTE_CNTL
    uint32_t alphaTest;  // bit 3 enable, bits 0-2 function
    float alphaRef;
    float pointSize;
    float colorScale[4]; // one per color target
};

uint32_t Fnv1aHash(const void* data, size_t length);
