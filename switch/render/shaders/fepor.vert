#version 460
// FEPoR-Switch vertex shader for GX draws.
// The CPU transform in gx.cpp already gives clip-space positions and GX
// texture coordinates. The GX viewport is applied here (the GX viewport can
// have a negative height). Guest pixels map 1:1 to the scaled 640x528 EFB.
// Attribute layout: pos f32x4, colour 0/1 unorm8x4, uv sets f32x3.
layout(location = 0) in vec4 a_pos;
layout(location = 1) in vec4 a_col0;
layout(location = 2) in vec4 a_col1;
layout(location = 3) in vec3 a_uv0;
layout(location = 4) in vec3 a_uv1;
layout(location = 5) in vec3 a_uv2;
layout(location = 6) in vec3 a_uv3;
layout(location = 7) in vec3 a_uv4;
layout(location = 8) in vec3 a_uv5;
layout(location = 9) in vec3 a_uv6;
layout(location = 10) in vec3 a_uv7;

layout(location = 0) out vec4 v_col0;
layout(location = 1) out vec4 v_col1;
layout(location = 2) out vec3 v_uv0;
layout(location = 3) out vec3 v_uv1;
layout(location = 4) out vec3 v_uv2;
layout(location = 5) out vec3 v_uv3;
layout(location = 6) out vec3 v_uv4;
layout(location = 7) out vec3 v_uv5;
layout(location = 8) out vec3 v_uv6;
layout(location = 9) out vec3 v_uv7;

// Fog terms (see write_fog); only in the variant tools/embed_shaders.py builds with FOG.
#ifdef FOG
layout(location = 2, component = 3) out float v_fogW;
layout(location = 3, component = 3) out float v_fogD;
layout(location = 4, component = 3) out float v_fogX;
#endif

layout(std140, binding = 0) uniform Vert
{
    vec4 vp;   // .x, .y, .z (width), .w (height): GX viewport in guest pixels
    vec4 efb;  // clip space of the GX viewport to that of the whole EFB: x scale, x offset, y scale, y offset
    vec4 pick; // .x = texture coordinate set for the 1-stage shader (unused here)
    vec4 fogA, fogColor, fogRange;  // VertUbo in renderer.h
} V;

// Fog. GX: f = A / (B - z) * range(x) - C, with z = zw / w. Three terms that are
// linear in clip space travel in the unused fourth component of the first three
// texture coordinates: distance = x / y and range offset = z / w ratios, formed per
// pixel by apply_fog() in tools/embed_shaders.py, the way projected textures are.
// (Two locations of their own come out wrong on the console.)
#ifdef FOG
void write_fog(float zw, float w, float sx)
{
    v_fogW = w;
    v_fogD = V.fogA.w != 0.0 ? 0.0 : V.fogA.y * w - zw;
    v_fogX = V.fogA.w != 0.0 ? zw : (sx - V.fogRange.x) * V.fogRange.y * w;
}
#endif

void main()
{
    const float w = a_pos.w;
    // Without a division, and like the end of map.vert: layers in one plane need the same bits.
    gl_Position = vec4(fma(a_pos.x, V.efb.x, w * V.efb.y), fma(a_pos.y, V.efb.z, w * V.efb.w), a_pos.z, w);
#ifdef FOG
    write_fog(a_pos.z, w, V.vp.x + (a_pos.x / w * 0.5 + 0.5) * V.vp.z);
#endif
    v_col0 = a_col0;
    v_col1 = a_col1;
    v_uv0 = a_uv0;
    v_uv1 = a_uv1;
    v_uv2 = a_uv2;
    v_uv3 = a_uv3;
    v_uv4 = a_uv4;
    v_uv5 = a_uv5;
    v_uv6 = a_uv6;
    v_uv7 = a_uv7;
}
