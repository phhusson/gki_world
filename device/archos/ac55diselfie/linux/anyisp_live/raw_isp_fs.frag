#version 450

// AnyISP Real-Time RAW10 (SRGGB10P) -> BGRA8 Fragment Shader (Adreno 505 GMEM)
// - RawBuf SSBO for packed MIPI RAW10 input (zero extra copy, 41.7 ms GPU!)
// - Hardware sampler3D (17x17x17 RGBA8) for trilinear AnyISP LUT (+3.4 ms)
// - Direct zero-copy dmabuf GMEM BGRA8 scanout (out = 0.0 ms)

layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 oColor;

layout(std430, set = 0, binding = 0) readonly buffer RawBuf {
    uint raw_words[];
};
layout(set = 0, binding = 1) uniform sampler3D uLut3D;

layout(push_constant) uniform PushConstants {
    ivec2 raw_size;
    ivec2 out_size;
    ivec2 cfa_offset;
    uint  flags;         // bit0: fast_2x2, bit2: lut_en, bits4..5: rot (0..3)
    float white_level;

    vec4  black_level;
    vec4  wb_and_exp;
    vec4  ccm_row0;      // (m00, m01, m02, contrast)
    vec4  ccm_row1;      // (m10, m11, m12, lut_strength)
    vec4  ccm_row2;      // (m20, m21, m22, raw_bpl_u32)
    vec4  out_meta;
} pc;

uint readRawByte(uint byte_idx) {
    uint w = raw_words[byte_idx >> 2u];
    return (w >> ((byte_idx & 3u) * 8u)) & 0xffu;
}

vec3 demosaicFast2x2(ivec2 p, out float preWbMax) {
    ivec2 base = clamp(p & ~ivec2(1), ivec2(0), pc.raw_size - ivec2(2));
    uint bpl = uint(pc.ccm_row2.w);
    uint group = uint(base.x) >> 2u;
    uint half_ = uint(base.x) & 2u;
    uint off0 = uint(base.y) * bpl + group * 5u;
    uint off1 = off0 + bpl;

    uint lsb0 = readRawByte(off0 + 4u);
    uint lsb1 = readRawByte(off1 + 4u);
    float r  = float((readRawByte(off0 + half_)      << 2u) | ((lsb0 >> (half_ * 2u))        & 3u));
    float gr = float((readRawByte(off0 + half_ + 1u) << 2u) | ((lsb0 >> ((half_ + 1u) * 2u)) & 3u));
    float gb = float((readRawByte(off1 + half_)      << 2u) | ((lsb1 >> (half_ * 2u))        & 3u));
    float b  = float((readRawByte(off1 + half_ + 1u) << 2u) | ((lsb1 >> ((half_ + 1u) * 2u)) & 3u));

    float inv = 1.0 / max(pc.white_level - pc.black_level.r, 1.0);
    r  = max(r  - pc.black_level.r, 0.0) * inv;
    gr = max(gr - pc.black_level.g, 0.0) * inv;
    gb = max(gb - pc.black_level.b, 0.0) * inv;
    b  = max(b  - pc.black_level.a, 0.0) * inv;
    preWbMax = max(max(r, b), max(gr, gb));
    return vec3(r, 0.5 * (gr + gb), b);
}

vec3 sampleLut3D(vec3 srgb) {
    vec3 coord = (clamp(srgb, vec3(0.0), vec3(1.0)) * 16.0 + 0.5) * (1.0 / 17.0);
    return texture(uLut3D, coord).rgb;
}

vec3 linearToSrgb(vec3 x) {
    vec3 c = max(x, vec3(0.0));
    vec3 s1 = sqrt(c);
    vec3 s2 = sqrt(s1);
    vec3 s3 = sqrt(s2);
    return clamp(0.662002687 * s1 + 0.684122060 * s2 - 0.323583601 * s3 - 0.0225411470 * c, 0.0, 1.0);
}

void main() {
    uint rotMode = (pc.flags >> 4u) & 3u;
    bool swapped = (rotMode == 1u || rotMode == 3u);
    vec2 dispRaw = swapped ? vec2(pc.raw_size.y, pc.raw_size.x) : vec2(pc.raw_size);
    vec2 outF = vec2(pc.out_size);

    float scale = min(outF.x / dispRaw.x, outF.y / dispRaw.y);
    vec2 fitted = dispRaw * scale;
    vec2 origin = 0.5 * (outF - fitted);
    vec2 p = (vUv * outF - origin) / fitted;

    if (p.x < 0.0 || p.x > 1.0 || p.y < 0.0 || p.y > 1.0) {
        oColor = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }

    vec2 uv;
    if (rotMode == 1u)      uv = vec2(p.y, 1.0 - p.x);
    else if (rotMode == 2u) uv = vec2(1.0 - p.x, 1.0 - p.y);
    else if (rotMode == 3u) uv = vec2(1.0 - p.y, p.x);
    else                    uv = p;

    ivec2 rawPx = ivec2(uv * vec2(pc.raw_size));
    float preWbMax = 0.0;
    vec3 camRgb = demosaicFast2x2(rawPx, preWbMax);

    vec3 camWb = camRgb * pc.wb_and_exp.rgb;
    float clipT = smoothstep(0.90, 0.99, preWbMax);
    if (clipT > 0.0) {
        float neutralHi = max(camWb.g, max(camWb.r, camWb.b));
        camWb = mix(camWb, vec3(neutralHi), clipT);
    }

    vec3 linSrgb = vec3(
        dot(pc.ccm_row0.xyz, camWb),
        dot(pc.ccm_row1.xyz, camWb),
        dot(pc.ccm_row2.xyz, camWb)
    );
    linSrgb = max(linSrgb, vec3(0.0)) * pc.wb_and_exp.w;

    float contrast = pc.ccm_row0.w;
    if (contrast > 0.001) {
        float toe = min(0.015 * contrast, 0.04);
        linSrgb = max(linSrgb - vec3(toe), vec3(0.0)) / (1.0 - toe);
        linSrgb = pow(max(linSrgb, vec3(1e-7)), vec3(1.0 + 0.12 * contrast));
    }

    vec3 rolled = clamp((linSrgb * 1.16) / (vec3(1.0) + 0.16 * linSrgb), 0.0, 1.0);
    vec3 srgb   = clamp(linearToSrgb(rolled), 0.0, 1.0);

    if ((pc.flags & 4u) != 0u && pc.ccm_row1.w > 0.001) {
        srgb = mix(srgb, sampleLut3D(srgb), pc.ccm_row1.w);
    }

    oColor = vec4(srgb.bgr, 1.0);
}
