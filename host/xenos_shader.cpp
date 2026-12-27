#include "xenos_shader.h"
#include <cstdarg>
#include <cstdio>

namespace
{
constexpr uint32_t kMaxInterpolators = 16;

const char* const kCommonSource = R"(#include <metal_stdlib>
using namespace metal;

struct DrawUniforms {
    float4 ndcScale;
    float4 ndcOffset;
    uint fetch[192];
    uint bools[8];
    uint loops[32];
    uint vteControl;
    uint alphaTest;
    float alphaRef;
    float pointSize;
    float4 colorScale;
};

struct Interpolants {
    float4 position [[position]];
    float pointSize [[point_size]];
    float4 i0; float4 i1; float4 i2; float4 i3; float4 i4; float4 i5; float4 i6; float4 i7;
    float4 i8; float4 i9; float4 i10; float4 i11; float4 i12; float4 i13; float4 i14; float4 i15;
};

// Xenos multiplication: zero times anything, also infinity or NaN, is zero.
static float4 xmul(float4 a, float4 b) { return select(a * b, float4(0.0), (a == 0.0) | (b == 0.0)); }
static float xmul(float a, float b) { return (a == 0.0 || b == 0.0) ? 0.0 : a * b; }
static float xsum(float4 v) { return v.x + v.y + v.z + v.w; }
static float finite(float v) { return clamp(v, -FLT_MAX, FLT_MAX); }

static float4 constantAt(constant float4* c, int index) {
    return (index >= 0 && index < 256) ? c[index] : float4(0.0);
}

static float4 cubeOp(float4 a, float4 b) {
    // a = src.zzxy, b = src.yxzz
    float3 v = float3(a.z, a.w, a.x);
    float3 m = abs(v);
    if (m.z >= m.x && m.z >= m.y) return float4(-v.y, v.z < 0.0 ? -v.x : v.x, 2.0 * v.z, v.z < 0.0 ? 5.0 : 4.0);
    if (m.y >= m.x) return float4(v.y < 0.0 ? -v.z : v.z, v.x, 2.0 * v.y, v.y < 0.0 ? 3.0 : 2.0);
    return float4(-v.y, v.x < 0.0 ? v.z : -v.z, 2.0 * v.x, v.x < 0.0 ? 1.0 : 0.0);
}

static uint swapEndian(uint v, uint mode) {
    if (mode == 1 || mode == 2) v = ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu);
    if (mode == 2 || mode == 3) v = (v << 16) | (v >> 16);
    return v;
}

static float unpackBits(uint v, uint shift, uint bits, bool isSigned, bool isInteger) {
    if (isSigned) {
        int s = int(v << (32 - bits - shift)) >> (32 - bits);
        return isInteger ? float(s) : max(float(s) / float((1u << (bits - 1)) - 1u), -1.0);
    }
    uint u = extract_bits(v, shift, bits);
    return isInteger ? float(u) : float(u) / float((1u << bits) - 1u);
}

static float4 vertexFetch(device const uint* memory, constant DrawUniforms& u, uint slot, float index,
                          int stride, int offset, uint format, bool isSigned, bool isInteger, float scale) {
    uint base = u.fetch[slot * 2] & 0x1FFFFFFCu;
    uint endian = u.fetch[slot * 2 + 1] & 3u;
    uint address = ((base >> 2) + uint(int(floor(index + 0.5)) * stride + offset)) & 0x07FFFFFFu;
    uint4 d = uint4(memory[address], memory[(address + 1) & 0x07FFFFFFu], memory[(address + 2) & 0x07FFFFFFu], memory[(address + 3) & 0x07FFFFFFu]);
    for (int i = 0; i < 4; i++) d[i] = swapEndian(d[i], endian);
    float4 r = float4(0.0, 0.0, 0.0, 1.0);
    switch (format) {
        case 6: for (int i = 0; i < 4; i++) r[i] = unpackBits(d.x, i * 8, 8, isSigned, isInteger); break;
        case 7: for (int i = 0; i < 3; i++) r[i] = unpackBits(d.x, i * 10, 10, isSigned, isInteger);
                r.w = unpackBits(d.x, 30, 2, isSigned, isInteger); break;
        case 16: r.x = unpackBits(d.x, 0, 11, isSigned, isInteger); r.y = unpackBits(d.x, 11, 11, isSigned, isInteger);
                 r.z = unpackBits(d.x, 22, 10, isSigned, isInteger); break;
        case 17: r.x = unpackBits(d.x, 0, 10, isSigned, isInteger); r.y = unpackBits(d.x, 10, 11, isSigned, isInteger);
                 r.z = unpackBits(d.x, 21, 11, isSigned, isInteger); break;
        case 25: case 26:
            for (int i = 0; i < (format == 25 ? 2 : 4); i++) r[i] = unpackBits(d[i / 2], (i & 1) * 16, 16, isSigned, isInteger);
            break;
        case 31: r.xy = float2(as_type<half2>(d.x)); break;
        case 32: r = float4(float2(as_type<half2>(d.x)), float2(as_type<half2>(d.y))); break;
        case 33: case 34: case 35:
            for (int i = 0; i < (format == 33 ? 1 : (format == 34 ? 2 : 4)); i++) {
                r[i] = isSigned ? float(int(d[i])) : float(d[i]);
                if (!isInteger) r[i] /= isSigned ? 2147483647.0 : 4294967295.0;
            }
            break;
        case 36: r.x = as_type<float>(d.x); break;
        case 37: r.xy = as_type<float2>(d.xy); break;
        case 38: r = as_type<float4>(d); break;
        case 57: r.xyz = as_type<float3>(d.xyz); break;
        default: break;
    }
    return r * scale;
}

// Per-component sign mode and exponent bias of a texture fetch constant.
static float4 textureResult(float4 v, constant DrawUniforms& u, uint slot) {
    uint d0 = u.fetch[slot * 6];
    for (int i = 0; i < 4; i++) {
        uint mode = (d0 >> (2 + i * 2)) & 3u;
        if (mode == 2) v[i] = v[i] * 2.0 - 1.0;
        else if (mode == 3) v[i] = v[i] <= 0.04045 ? v[i] / 12.92 : pow((v[i] + 0.055) / 1.055, 2.4);
    }
    int bias = int(u.fetch[slot * 6 + 3] << 13) >> 26;
    return bias == 0 ? v : v * exp2(float(bias));
}

static bool compareAlpha(float a, float ref, uint func) {
    switch (func) {
        case 0: return false;
        case 1: return a < ref;
        case 2: return a == ref;
        case 3: return a <= ref;
        case 4: return a > ref;
        case 5: return a != ref;
        case 6: return a >= ref;
        default: return true;
    }
}
)";

const char* const kVertexMainSource = R"(
static Interpolants finishVertex(Interpolants o, constant DrawUniforms& u) {
    float4 p = o.position;
    if (!(u.vteControl & 0x400u)) p.w = 1.0 / p.w;
    if (u.vteControl & 0x100u) p.xy *= p.w;
    if (u.vteControl & 0x200u) p.z *= p.w;
    p.xyz = p.xyz * u.ndcScale.xyz + u.ndcOffset.xyz * p.w;
    // The title draws its videos on the far plane, which is depth 0 here, with
    // a GREATER test against a buffer cleared to 0. Exact rounding gives 0 and
    // hides them; the console evidently ends up just above it. Projected
    // vertices this close to 0 move to the first 24-bit depth step (Finding 208).
    const float step = 1.0 / 16777216.0;
    if ((u.vteControl & 0x10u) && abs(p.z) < step * abs(p.w)) p.z = step * p.w;
    o.position = p;
    return o;
}

vertex Interpolants vs_main(uint vid [[vertex_id]], device const uint* memory [[buffer(0)]],
                            constant float4* c [[buffer(1)]], constant DrawUniforms& u [[buffer(2)]],
                            device const uint* indices [[buffer(3)]] TEXTURE_PARAMS) {
    return finishVertex(guestVertex(float(indices[vid]), memory, c, u TEXTURE_ARGS), u);
}

static Interpolants combine(Interpolants a, Interpolants b, Interpolants d) {
    // a + b - d, the corner opposite to d
    Interpolants o;
    o.position = float4(a.position.xy + b.position.xy - d.position.xy, d.position.zw);
    o.pointSize = 1.0;
    RECT_INTERPOLANTS
    return o;
}

// Rectangle list: three corners given, the fourth completes the parallelogram.
// The corner with the right angle is the one opposite to the longest edge.
vertex Interpolants vs_rect(uint vid [[vertex_id]], device const uint* memory [[buffer(0)]],
                            constant float4* c [[buffer(1)]], constant DrawUniforms& u [[buffer(2)]],
                            device const uint* indices [[buffer(3)]] TEXTURE_PARAMS) {
    uint first = vid / 6 * 3;
    uint corner = vid % 6;
    Interpolants v[3];
    for (uint i = 0; i < 3; i++) v[i] = finishVertex(guestVertex(float(indices[first + i]), memory, c, u TEXTURE_ARGS), u);
    if (corner < 3) return v[corner];
    float2 p0 = v[0].position.xy, p1 = v[1].position.xy, p2 = v[2].position.xy;
    float e01 = distance_squared(p0, p1), e12 = distance_squared(p1, p2), e20 = distance_squared(p2, p0);
    uint right = (e12 >= e01 && e12 >= e20) ? 0 : ((e20 >= e01) ? 1 : 2);
    uint a = (right + 1) % 3, b = (right + 2) % 3;
    if (corner == 3) return v[a];
    if (corner == 4) return v[b];
    return combine(v[a], v[b], v[right]);
}
)";

struct ControlFlow
{
    uint32_t w0, w1;
    uint32_t Opcode() const { return w1 >> 12; }
    bool IsExec() const { uint32_t o = Opcode(); return (o >= 1 && o <= 6) || o == 13 || o == 14; }
    bool IsEnd() const { uint32_t o = Opcode(); return o == 2 || o == 4 || o == 6 || o == 14; }
};

class Translator
{
public:
    Translator(const uint32_t* dwords, uint32_t count, XenosShaderType type) : d_(dwords), count_(count), pixel_(type == XenosShaderType::Pixel) {}

    TranslatedShader Run()
    {
        std::vector<ControlFlow> cfs;
        uint32_t end = count_ / 3;
        for (uint32_t i = 0; i < end; i++)
        {
            const uint32_t* p = d_ + i * 3;
            ControlFlow pair[2] = { { p[0], p[1] & 0xFFFF }, { (p[1] >> 16) | (p[2] << 16), p[2] >> 16 } };
            for (const ControlFlow& cf : pair)
            {
                cfs.push_back(cf);
                // Instructions start where the first exec block points.
                if (cf.IsExec() && ((cf.w0 >> 12) & 7) != 0 && (cf.w0 & 0xFFF) < end)
                {
                    end = cf.w0 & 0xFFF;
                }
            }
        }
        // Loops and jumps need a program counter; everything else is straight-line.
        for (const ControlFlow& cf : cfs)
        {
            uint32_t op = cf.Opcode();
            if (op == 7 || op == 8 || op == 11) usePc_ = true;
            if (op == 9 || op == 10) Fail("subroutine calls are not supported");
        }
        if (usePc_) Emit("int pc = 0;\nfor (int guard = 0; guard < 65536; guard++) {\nswitch (pc) {\ncase 0:\n");
        bool ended = false;
        for (size_t i = 0; i < cfs.size() && (usePc_ || !ended); i++)
        {
            if (usePc_ && i != 0) Emit("case %zu:\n", i);
            ended = TranslateControlFlow(cfs[i]);
        }
        if (usePc_) Emit("default: break;\n}\nbreak;\n}\n");
        return Finish();
    }

private:
    const uint32_t* d_;
    uint32_t count_;
    bool pixel_;
    bool usePc_ = false;
    std::string body_;
    TranslatedShader out_;

    void Fail(const std::string& why)
    {
        if (out_.error.empty()) out_.error = why;
    }

    __attribute__((format(printf, 2, 3))) void Emit(const char* format, ...)
    {
        char buffer[1024];
        va_list args;
        va_start(args, format);
        vsnprintf(buffer, sizeof(buffer), format, args);
        va_end(args);
        body_ += buffer;
    }

    __attribute__((format(printf, 1, 2))) static std::string Str(const char* format, ...)
    {
        char buffer[512];
        va_list args;
        va_start(args, format);
        vsnprintf(buffer, sizeof(buffer), format, args);
        va_end(args);
        return buffer;
    }

    bool TranslateControlFlow(const ControlFlow& cf)
    {
        uint32_t op = cf.Opcode();
        uint32_t boolAddress = (cf.w1 >> 2) & 0xFF;
        uint32_t condition = (cf.w1 >> 10) & 1;
        uint32_t loopId = (cf.w0 >> 16) & 0x1F;
        if (cf.IsExec())
        {
            std::string test;
            if (op == 3 || op == 4 || op == 13 || op == 14) test = Str("if (((u.bools[%u] >> %u) & 1u) == %uu) ", boolAddress / 32, boolAddress % 32, condition);
            if (op == 5 || op == 6) test = condition ? "if (p0) " : "if (!p0) ";
            Emit("%s{\n", test.c_str());
            uint32_t address = cf.w0 & 0xFFF, count = (cf.w0 >> 12) & 7, sequence = (cf.w0 >> 16) & 0xFFF;
            for (uint32_t i = 0; i < count; i++)
            {
                if ((address + i) * 3 + 2 >= count_) { Fail("instruction address past the end"); break; }
                const uint32_t* w = d_ + (address + i) * 3;
                if ((sequence >> (i * 2)) & 1) TranslateFetch(w);
                else TranslateAlu(w);
            }
            if (cf.IsEnd() && usePc_) Emit("pc = -1; continue;\n");
            Emit("}\n");
            // A conditional end only ends the program when its condition held,
            // but nothing meaningful follows it in compiled shaders.
            return cf.IsEnd();
        }
        switch (op)
        {
            case 7: // loop start: skip the body when the count is zero
                Emit("loopCount[loopDepth + 1] = 0; loopDepth++;\n");
                Emit("aL = int((u.loops[%u] >> 8) & 0xFFu);\n", loopId);
                Emit("if ((u.loops[%u] & 0xFFu) == 0u) { loopDepth--; pc = %u; continue; }\n", loopId, cf.w0 & 0x1FFF);
                break;
            case 8: // loop end
            {
                std::string stop = Str("++loopCount[loopDepth] >= int(u.loops[%u] & 0xFFu)", loopId);
                if ((cf.w0 >> 21) & 1) stop += condition ? " || p0" : " || !p0";
                Emit("if (!(%s)) { aL += (int(u.loops[%u] << 8) >> 24); pc = %u; continue; }\nloopDepth--;\n", stop.c_str(), loopId, cf.w0 & 0x1FFF);
                break;
            }
            case 11: // jump
                if ((cf.w0 >> 13) & 1) Emit("{ pc = %u; continue; }\n", cf.w0 & 0x1FFF);
                else if ((cf.w0 >> 14) & 1) Emit("if (%sp0) { pc = %u; continue; }\n", condition ? "" : "!", cf.w0 & 0x1FFF);
                else Emit("if (((u.bools[%u] >> %u) & 1u) == %uu) { pc = %u; continue; }\n", boolAddress / 32, boolAddress % 32, condition, cf.w0 & 0x1FFF);
                break;
            default: break; // nop, alloc, end of vertex fetches
        }
        return false;
    }

    std::string TempRegister(uint32_t index, bool relative) const
    {
        return relative ? Str("r[(%u + aL) & 63]", index) : Str("r[%u]", index);
    }

    static std::string Swizzled(const std::string& value, const uint32_t comps[4])
    {
        return value + "." + "xyzw"[comps[0]] + "xyzw"[comps[1]] + "xyzw"[comps[2]] + "xyzw"[comps[3]];
    }

    // Source n (1-3) of an ALU instruction, before its swizzle.
    std::string AluSource(const uint32_t* w, uint32_t n) const
    {
        uint32_t reg = (w[2] >> (24 - n * 8)) & 0xFF;
        bool isTemp = (w[2] >> (32 - n)) & 1;
        bool negate = (w[1] >> (27 - n)) & 1;
        std::string s;
        if (isTemp)
        {
            s = TempRegister(reg & 0x3F, reg & 0x40);
            if (reg & 0x80) s = "abs(" + s + ")";
        }
        else
        {
            // The first constant operand uses the constant-0 relative bit,
            // later ones the constant-1 bit.
            bool first = true;
            for (uint32_t k = 1; k < n; k++) first = first && ((w[2] >> (32 - k)) & 1);
            bool relative = (w[1] >> (first ? 31 : 30)) & 1;
            const char* address = ((w[1] >> 29) & 1) ? "a0" : "aL";
            s = relative ? Str("constantAt(c, %u + %s)", reg, address) : Str("c[%u]", reg);
            if ((w[0] >> 7) & 1) s = "abs(" + s + ")";
        }
        return negate ? "(-" + s + ")" : s;
    }

    void WriteResult(const std::string& target, const char* value, uint32_t mask, bool clamp, bool scalar)
    {
        for (uint32_t i = 0; i < 4; i++)
        {
            if (((mask >> i) & 1) == 0) continue;
            std::string v = scalar ? std::string(value) : Str("%s.%c", value, "xyzw"[i]);
            Emit("%s.%c = %s;\n", target.c_str(), "xyzw"[i], clamp ? ("saturate(" + v + ")").c_str() : v.c_str());
        }
    }

    std::string ExportTarget(uint32_t index)
    {
        if (pixel_)
        {
            if (index < 4) { out_.colorTargetsWritten |= 1u << index; return Str("color[%u]", index); }
            if (index == 61) { out_.writesDepth = true; return "depthOut"; }
        }
        else
        {
            if (index < kMaxInterpolators) return Str("inter[%u]", index);
            if (index == 62) return "positionOut";
            if (index == 63) return "pointOut";
        }
        return "unusedExport"; // memory export and reserved registers
    }

    void TranslateAlu(const uint32_t* w)
    {
        uint32_t vectorOp = (w[2] >> 24) & 0x1F, scalarOp = w[0] >> 26;
        uint32_t vectorMask = (w[0] >> 16) & 0xF, scalarMask = (w[0] >> 20) & 0xF;
        bool isExport = (w[0] >> 15) & 1;
        bool predicated = (w[1] >> 28) & 1;

        std::string src[4];
        for (uint32_t n = 1; n <= 3; n++)
        {
            uint32_t swizzle = (w[1] >> (24 - n * 8)) & 0xFF;
            uint32_t comps[4];
            for (uint32_t i = 0; i < 4; i++) comps[i] = ((swizzle >> (i * 2)) + i) & 3;
            src[n] = Swizzled(AluSource(w, n), comps);
        }

        Emit("%s{\n", predicated ? (((w[1] >> 27) & 1) ? "if (p0) " : "if (!p0) ") : "");

        bool vectorSideEffect = (vectorOp >= 20 && vectorOp <= 27) || vectorOp == 29;
        bool haveVector = vectorMask != 0 || vectorSideEffect;
        if (haveVector) EmitVectorOp(vectorOp, src);
        // Both halves read their sources before either writes.
        if (scalarOp != 50) EmitScalarOp(w, scalarOp);

        if (isExport)
        {
            std::string target = ExportTarget(w[0] & 0x3F);
            uint32_t both = vectorMask & scalarMask;
            WriteResult(target, "vr", vectorMask & ~scalarMask, (w[0] >> 24) & 1, false);
            WriteResult(target, "ps", scalarMask & ~vectorMask, (w[0] >> 25) & 1, true);
            WriteResult(target, "1.0", both, false, true);
            if ((w[0] >> 14) & 1) WriteResult(target, "0.0", ~(vectorMask | scalarMask) & 0xF, false, true);
        }
        else
        {
            WriteResult(TempRegister(w[0] & 0x3F, (w[0] >> 6) & 1), "vr", vectorMask, (w[0] >> 24) & 1, false);
            WriteResult(TempRegister((w[0] >> 8) & 0x3F, (w[0] >> 14) & 1), "ps", scalarMask, (w[0] >> 25) & 1, true);
        }
        Emit("}\n");
    }

    void Kill(const std::string& condition)
    {
        if (pixel_) Emit("if (%s) discard_fragment();\n", condition.c_str());
    }

    void EmitVectorOp(uint32_t op, const std::string src[4])
    {
        Emit("float4 a = %s, b = %s;\n", src[1].c_str(), src[2].c_str());
        bool threeSources = op == 11 || (op >= 12 && op <= 14) || op == 17;
        if (threeSources) Emit("float4 e = %s;\n", src[3].c_str());
        static const char* const compare[] = { "==", ">", ">=", "!=" };
        static const char* const pushCompare[] = { "==", "!=", ">", ">=" };
        static const char* const killCompare[] = { "==", ">", ">=", "!=" };
        Emit("float4 vr = float4(0.0);\n");
        switch (op)
        {
            case 0: Emit("vr = a + b;\n"); break;
            case 1: Emit("vr = xmul(a, b);\n"); break;
            case 2: Emit("vr = select(b, a, a >= b);\n"); break;
            case 3: Emit("vr = select(b, a, a < b);\n"); break;
            case 4: case 5: case 6: case 7: Emit("vr = float4(a %s b);\n", compare[op - 4]); break;
            case 8: Emit("vr = a - floor(a);\n"); break;
            case 9: Emit("vr = trunc(a);\n"); break;
            case 10: Emit("vr = floor(a);\n"); break;
            case 11: Emit("vr = xmul(a, b) + e;\n"); break;
            case 12: Emit("vr = select(e, b, a == 0.0);\n"); break;
            case 13: Emit("vr = select(e, b, a >= 0.0);\n"); break;
            case 14: Emit("vr = select(e, b, a > 0.0);\n"); break;
            case 15: Emit("vr = float4(xsum(xmul(a, b)));\n"); break;
            case 16: Emit("vr = float4(xsum(float4(xmul(a, b).xyz, 0.0)));\n"); break;
            case 17: Emit("vr = float4(xmul(a.x, b.x) + xmul(a.y, b.y) + e.x);\n"); break;
            case 18: Emit("vr = cubeOp(a, b);\n"); break;
            case 19: Emit("vr = float4(max(max(a.x, a.y), max(a.z, a.w)));\n"); break;
            case 20: case 21: case 22: case 23:
                Emit("p0 = a.w == 0.0 && b.w %s 0.0;\nvr = float4((a.x == 0.0 && b.x %s 0.0) ? 0.0 : a.x + 1.0);\n", pushCompare[op - 20], pushCompare[op - 20]);
                break;
            case 24: case 25: case 26: case 27:
                Emit("vr = float4(any(a %s b) ? 1.0 : 0.0);\n", killCompare[op - 24]);
                Kill("vr.x != 0.0");
                break;
            case 28: Emit("vr = float4(1.0, xmul(a.y, b.y), a.z, b.w);\n"); break;
            case 29: Emit("a0 = clamp(int(floor(a.w + 0.5)), -256, 255);\nvr = select(b, a, a >= b);\n"); break;
            default: Fail(Str("vector opcode %u", op)); break;
        }
    }

    void EmitScalarOp(const uint32_t* w, uint32_t op)
    {
        uint32_t swizzle = w[1] & 0xFF;
        std::string source = AluSource(w, 3);
        char aComp = "xyzw"[((swizzle >> 6) + 3) & 3], bComp = "xyzw"[swizzle & 3];
        if (op >= 42 && op <= 47)
        {
            // One constant and one temporary register packed into source 3.
            bool negate = (w[1] >> 24) & 1;
            uint32_t temp = (op & 1) | (((w[2] >> 29) & 1) << 1) | (swizzle & 0x3C);
            const char* wrap = ((w[0] >> 7) & 1) ? "abs" : "";
            Emit("float sa = %s%s(c[%u].%c), sb = %sr[%u].%c;\n", negate ? "-" : "", wrap, w[2] & 0xFF, aComp, negate ? "-" : "", temp, bComp);
        }
        else
        {
            Emit("float sa = %s.%c, sb = %s.%c;\n", source.c_str(), aComp, source.c_str(), bComp);
        }
        static const char* const compare[] = { "==", ">", ">=", "!=" };
        static const char* const setpCompare[] = { "==", "!=", ">", ">=" };
        switch (op)
        {
            case 0: case 44: case 45: Emit("ps = sa + sb;\n"); break;
            case 1: Emit("ps = sa + ps;\n"); break;
            case 2: case 42: case 43: Emit("ps = xmul(sa, sb);\n"); break;
            case 3: Emit("ps = xmul(sa, ps);\n"); break;
            case 4: Emit("ps = (ps == -FLT_MAX || !isfinite(ps) || !isfinite(sb) || sb <= 0.0) ? -FLT_MAX : xmul(sa, ps);\n"); break;
            case 5: Emit("ps = sa >= sb ? sa : sb;\n"); break;
            case 6: Emit("ps = sa < sb ? sa : sb;\n"); break;
            case 7: case 8: case 9: case 10: Emit("ps = float(sa %s 0.0);\n", compare[op - 7]); break;
            case 11: Emit("ps = sa - floor(sa);\n"); break;
            case 12: Emit("ps = trunc(sa);\n"); break;
            case 13: Emit("ps = floor(sa);\n"); break;
            case 14: Emit("ps = exp2(sa);\n"); break;
            case 15: Emit("ps = max(log2(sa), -FLT_MAX);\n"); break;
            case 16: Emit("ps = log2(sa);\n"); break;
            case 17: Emit("ps = finite(1.0 / sa);\n"); break;
            case 18: Emit("ps = 1.0 / sa; if (isinf(ps)) ps = 0.0;\n"); break;
            case 19: Emit("ps = 1.0 / sa;\n"); break;
            case 20: Emit("ps = finite(rsqrt(sa));\n"); break;
            case 21: Emit("ps = rsqrt(sa); if (isinf(ps)) ps = 0.0;\n"); break;
            case 22: Emit("ps = rsqrt(sa);\n"); break;
            case 23: Emit("a0 = clamp(int(floor(sa + 0.5)), -256, 255); ps = sa >= sb ? sa : sb;\n"); break;
            case 24: Emit("a0 = clamp(int(floor(sa)), -256, 255); ps = sa >= sb ? sa : sb;\n"); break;
            case 25: case 46: case 47: Emit("ps = sa - sb;\n"); break;
            case 26: Emit("ps = sa - ps;\n"); break;
            case 27: case 28: case 29: case 30: Emit("p0 = sa %s 0.0; ps = p0 ? 0.0 : 1.0;\n", setpCompare[op - 27]); break;
            case 31: Emit("p0 = sa == 1.0; ps = p0 ? 0.0 : (sa == 0.0 ? 1.0 : sa);\n"); break;
            case 32: Emit("ps = sa - 1.0; p0 = ps <= 0.0; if (p0) ps = 0.0;\n"); break;
            case 33: Emit("ps = FLT_MAX; p0 = false;\n"); break;
            case 34: Emit("ps = sa; p0 = sa == 0.0;\n"); break;
            case 35: case 36: case 37: case 38: Emit("ps = float(sa %s 0.0);\n", compare[op - 35]); Kill("ps != 0.0"); break;
            case 39: Emit("ps = float(sa == 1.0);\n"); Kill("ps != 0.0"); break;
            case 40: Emit("ps = sqrt(sa);\n"); break;
            case 48: Emit("ps = sin(sa);\n"); break;
            case 49: Emit("ps = cos(sa);\n"); break;
            default: Fail(Str("scalar opcode %u", op)); break;
        }
    }

    void WriteFetchResult(const uint32_t* w)
    {
        std::string dest = TempRegister((w[0] >> 12) & 0x3F, (w[0] >> 18) & 1);
        for (uint32_t i = 0; i < 4; i++)
        {
            uint32_t s = (w[1] >> (i * 3)) & 7;
            if (s < 4) Emit("%s.%c = f.%c;\n", dest.c_str(), "xyzw"[i], "xyzw"[s]);
            else if (s == 4) Emit("%s.%c = 0.0;\n", dest.c_str(), "xyzw"[i]);
            else if (s == 5) Emit("%s.%c = 1.0;\n", dest.c_str(), "xyzw"[i]);
        }
    }

    uint32_t vertexSlot_ = 0, vertexStride_ = 0;

    void TranslateFetch(const uint32_t* w)
    {
        bool predicated = (w[1] >> 31) & 1;
        Emit("%s{\n", predicated ? ((w[2] >> 31) ? "if (p0) " : "if (!p0) ") : "");
        std::string source = TempRegister((w[0] >> 5) & 0x3F, (w[0] >> 11) & 1);
        uint32_t op = w[0] & 0x1F;
        if (op == 0)
        {
            if (((w[1] >> 30) & 1) == 0)
            {
                // A mini fetch reuses the slot, stride and index of the last full one.
                vertexSlot_ = ((w[0] >> 20) & 0x1F) * 3 + ((w[0] >> 25) & 3);
                vertexStride_ = w[2] & 0xFF;
                Emit("fetchIndex = %s.%c;\n", source.c_str(), "xyzw"[w[0] >> 30]);
            }
            int32_t offset = int32_t(w[2] << 1) >> 9;
            int32_t exponent = int32_t(w[1] << 2) >> 26;
            if (pixel_) Fail("vertex fetch in a pixel shader");
            Emit("float4 f = vertexFetch(memory, u, %u, fetchIndex, %u, %d, %u, %s, %s, %g);\n", vertexSlot_, vertexStride_, offset,
                (w[1] >> 16) & 0x3F, ((w[1] >> 12) & 1) ? "true" : "false", ((w[1] >> 13) & 1) ? "true" : "false", exponent == 0 ? 1.0 : __builtin_ldexp(1.0, exponent));
            WriteFetchResult(w);
        }
        else if (op == 1)
        {
            EmitTextureFetch(w, source);
        }
        else if (op == 24)
        {
            Emit("lod = %s.%c;\n", source.c_str(), "xyzw"[(w[0] >> 26) & 3]);
        }
        else if (op == 25 || op == 26)
        {
            Emit("%s = %s.%c%c%c;\n", op == 25 ? "gradH" : "gradV", source.c_str(), "xyzw"[(w[0] >> 26) & 3], "xyzw"[(w[0] >> 28) & 3], "xyzw"[w[0] >> 30]);
        }
        else
        {
            Fail(Str("fetch opcode %u", op));
        }
        Emit("}\n");
    }

    void EmitTextureFetch(const uint32_t* w, const std::string& source)
    {
        TextureBinding binding;
        binding.fetchConstant = (w[0] >> 20) & 0x1F;
        binding.magFilter = (w[1] >> 12) & 3;
        binding.minFilter = (w[1] >> 14) & 3;
        binding.dimension = (w[2] >> 14) & 3;
        size_t slot = 0;
        while (slot < out_.textures.size() && !(out_.textures[slot] == binding)) slot++;
        if (slot == out_.textures.size()) out_.textures.push_back(binding);
        if (slot >= 16) { Fail("more than 16 textures"); return; }

        char x = "xyzw"[(w[0] >> 26) & 3], y = "xyzw"[(w[0] >> 28) & 3], z = "xyzw"[w[0] >> 30];
        Emit("float3 uv = %s.%c%c%c;\n", source.c_str(), x, y, z);
        float offsetX = float(int32_t(w[2] << 11) >> 27) * 0.5f, offsetY = float(int32_t(w[2] << 6) >> 27) * 0.5f;
        float lodBias = float(int32_t(w[2] << 23) >> 25) / 16.0f;
        bool denormalized = (w[0] >> 25) & 1;
        std::string coordinates;
        std::string size = Str("float2(t%zu.get_width(), t%zu.get_height())", slot, slot);
        if (binding.dimension <= 1)
        {
            if (binding.dimension == 0) Emit("uv.y = 0.0;\n");
            if (denormalized) Emit("uv.xy /= %s;\n", size.c_str());
            if (offsetX != 0 || offsetY != 0) Emit("uv.xy += float2(%f, %f) / %s;\n", offsetX, offsetY, size.c_str());
            coordinates = "uv.xy";
        }
        else if (binding.dimension == 2)
        {
            coordinates = "uv";
        }
        else
        {
            // Coordinates from the cube instruction: s and t in 1..2, z = face.
            Emit("float2 st = uv.xy * 2.0 - 3.0; int face = int(uv.z);\n"
                 "uv = face == 0 ? float3(1.0, -st.y, -st.x) : face == 1 ? float3(-1.0, -st.y, st.x) : face == 2 ? float3(st.x, 1.0, st.y)\n"
                 "   : face == 3 ? float3(st.x, -1.0, -st.y) : face == 4 ? float3(st.x, -st.y, 1.0) : float3(-st.x, -st.y, -1.0);\n");
            coordinates = "uv";
        }
        std::string option;
        if (!pixel_) option = ", level(0.0)";
        else if ((w[1] >> 29) & 1) option = Str(", level(lod + %f)", lodBias);
        else if (w[2] & 1) option = binding.dimension <= 1 ? ", gradient2d(gradH.xy, gradV.xy)" : (binding.dimension == 2 ? ", gradient3d(gradH, gradV)" : ", gradientcube(gradH, gradV)");
        else if (lodBias != 0) option = Str(", bias(%f)", lodBias);
        Emit("float4 f = textureResult(t%zu.sample(s%zu, %s%s), u, %u);\n", slot, slot, coordinates.c_str(), option.c_str(), binding.fetchConstant);
        WriteFetchResult(w);
    }

    TranslatedShader Finish()
    {
        out_.success = out_.error.empty();
        if (!out_.success) return out_;

        std::string params, helperParams, args;
        for (size_t i = 0; i < out_.textures.size(); i++)
        {
            static const char* const types[] = { "texture2d<float>", "texture2d<float>", "texture3d<float>", "texturecube<float>" };
            const char* type = types[out_.textures[i].dimension];
            params += Str(", %s t%zu [[texture(%zu)]], sampler s%zu [[sampler(%zu)]]", type, i, i, i, i);
            helperParams += Str(", %s t%zu, sampler s%zu", type, i, i);
            args += Str(", t%zu, s%zu", i, i);
        }
        const char* const locals =
            "    float4 r[64];\n    for (int i = 0; i < 64; i++) r[i] = float4(0.0);\n"
            "    float ps = 0.0; bool p0 = false; int a0 = 0; int aL = 0;\n"
            "    int loopCount[8] = {}; int loopDepth = 0;\n"
            "    float lod = 0.0; float3 gradH = float3(0.0), gradV = float3(0.0); float fetchIndex = 0.0;\n"
            "    float4 unusedExport = float4(0.0);\n"
            "    (void)ps; (void)p0; (void)a0; (void)aL; (void)loopCount; (void)loopDepth; (void)lod; (void)gradH; (void)gradV; (void)fetchIndex; (void)unusedExport;\n";

        std::string& s = out_.source;
        s = kCommonSource;
        if (!pixel_)
        {
            s += "static Interpolants guestVertex(float vertexIndex, device const uint* memory, constant float4* c, constant DrawUniforms& u" + helperParams + ") {\n";
            s += locals;
            s += "    r[0].x = vertexIndex;\n    float4 inter[16];\n    for (int i = 0; i < 16; i++) inter[i] = float4(0.0);\n"
                 "    float4 positionOut = float4(0.0, 0.0, 0.0, 1.0), pointOut = float4(u.pointSize, 0.0, 0.0, 0.0);\n";
            s += body_;
            s += "    Interpolants o;\n    o.position = positionOut;\n    o.pointSize = max(pointOut.x, 1.0);\n";
            std::string rect;
            for (uint32_t i = 0; i < kMaxInterpolators; i++)
            {
                s += Str("    o.i%u = inter[%u];\n", i, i);
                rect += Str("o.i%u = a.i%u + b.i%u - d.i%u; ", i, i, i, i);
            }
            s += "    return o;\n}\n";
            std::string mains = kVertexMainSource;
            auto replaceAll = [&](const char* from, const std::string& to)
            {
                for (size_t at = mains.find(from); at != std::string::npos; at = mains.find(from, at + to.size())) mains.replace(at, std::string(from).size(), to);
            };
            replaceAll("TEXTURE_PARAMS", params);
            replaceAll("TEXTURE_ARGS", args);
            replaceAll("RECT_INTERPOLANTS", rect);
            s += mains;
            return out_;
        }

        s += "struct PixelOut {\n";
        for (uint32_t i = 0; i < 4; i++)
        {
            if (out_.colorTargetsWritten & (1u << i)) s += Str("    float4 color%u [[color(%u)]];\n", i, i);
        }
        if (out_.writesDepth) s += "    float depth [[depth(any)]];\n";
        bool empty = out_.colorTargetsWritten == 0 && !out_.writesDepth;
        s += "};\n";
        s += std::string("fragment ") + (empty ? "void" : "PixelOut") + " ps_main(Interpolants in [[stage_in]], constant float4* c [[buffer(1)]], constant DrawUniforms& u [[buffer(2)]]" + params + ") {\n";
        s += locals;
        for (uint32_t i = 0; i < kMaxInterpolators; i++) s += Str("    r[%u] = in.i%u;\n", i, i);
        s += "    float4 color[4] = { float4(0.0), float4(0.0), float4(0.0), float4(0.0) }; float4 depthOut = float4(0.0);\n    (void)depthOut;\n";
        s += body_;
        s += "    if ((u.alphaTest & 8u) != 0u && !compareAlpha(color[0].w, u.alphaRef, u.alphaTest & 7u)) discard_fragment();\n";
        if (!empty)
        {
            s += "    PixelOut o;\n";
            for (uint32_t i = 0; i < 4; i++)
            {
                if (out_.colorTargetsWritten & (1u << i)) s += Str("    o.color%u = color[%u] * u.colorScale[%u];\n", i, i, i);
            }
            if (out_.writesDepth) s += "    o.depth = depthOut.x;\n";
            s += "    return o;\n";
        }
        s += "}\n";
        return out_;
    }
};
}

TranslatedShader TranslateXenosShader(const uint32_t* dwords, uint32_t dwordCount, XenosShaderType type)
{
    return Translator(dwords, dwordCount, type).Run();
}

uint32_t Fnv1aHash(const void* data, size_t length)
{
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < length; i++)
    {
        hash = (hash ^ static_cast<const uint8_t*>(data)[i]) * 16777619u;
    }
    return hash;
}
