#version 460
// FEPoR-Switch vertex shader for the one-TEV-stage fast path.
// Same transform as fepor.vert, but outputs only the two colours and the one
// texture coordinate set the stage samples. Fewer varyings mean less vertex
// export and fragment interpolation work for the many 1-stage UI/2D draws.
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
layout(location = 2) out vec3 v_uv;

layout(std140, binding = 0) uniform Vert
{
    vec4 vp;   // .x, .y, .z (width), .w (height): GX viewport in guest pixels
    vec4 efb;  // clip space of the GX viewport to that of the whole EFB: x scale, x offset, y scale, y offset
    vec4 pick; // .x = texture coordinate set the stage samples (0..7)
} V;

void main()
{
    const float w = a_pos.w;
    // Without a division, and like the end of map.vert: layers in one plane need the same bits.
    gl_Position = vec4(fma(a_pos.x, V.efb.x, w * V.efb.y), fma(a_pos.y, V.efb.z, w * V.efb.w), a_pos.z, w);
    v_col0 = a_col0;
    v_col1 = a_col1;
    const int i = int(V.pick.x);
    vec3 uv = a_uv0;
    if (i == 1) uv = a_uv1;
    else if (i == 2) uv = a_uv2;
    else if (i == 3) uv = a_uv3;
    else if (i == 4) uv = a_uv4;
    else if (i == 5) uv = a_uv5;
    else if (i == 6) uv = a_uv6;
    else if (i == 7) uv = a_uv7;
    v_uv = uv;
}
