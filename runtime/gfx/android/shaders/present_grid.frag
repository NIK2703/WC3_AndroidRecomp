#version 450 core

/*
 * Half-resolution grid, fused into the present pass (K-7).
 *
 * The source is the finished guest frame; the destination is the screen image
 * at exactly twice its size.  Selection is texelFetch(dst / 2), the same texel
 * vkCmdBlitImage(VK_FILTER_NEAREST) picks at 2x, so the game image itself is
 * unchanged.  The mask is the 2x2 cell of grid_pattern.h evaluated in
 * destination pixels: one transparent hole per cell (selected by phase), the
 * other three pixels are premultiplied black with alpha `alpha`.
 *
 * Compositing premultiplied black over the frame multiplies RGB by
 * (255 - alpha) / 255.  The product is rounded to the 8-bit attachment by the
 * fixed-function UNORM conversion; k * (255 - alpha) / 255 never lands exactly
 * on .5 for integer k and alpha, so the rounded result is unambiguous.  A
 * compositor that truncates instead of rounding can differ by one LSB, which
 * is why this path is compared against the layer with screenshots rather than
 * claimed bit-identical (PRESENT_SCALING PS-5.7).
 */
layout(location = 0) out vec4 outColor;

layout(binding = 0) uniform sampler2D srcTex;

layout(push_constant) uniform GridPush {
    float dstPerSrc; /* 2.0 for the half grid */
    int alpha;       /* 0..255 premultiplied black */
    int phase;       /* 0..3, hole position inside the 2x2 cell */
} pc;

void main()
{
    ivec2 dst = ivec2(gl_FragCoord.xy);
    ivec2 src = ivec2(vec2(dst) / pc.dstPerSrc);
    vec4 c = texelFetch(srcTex, src, 0);

    int holeX = pc.phase & 1;
    int holeY = (pc.phase >> 1) & 1;
    if (!((dst.x & 1) == holeX && (dst.y & 1) == holeY))
        c.rgb *= float(255 - pc.alpha) / 255.0;
    outColor = c;
}
