#version 450 core

layout(set = 0, binding = 0) uniform sampler2D uColorTexture;
layout(set = 0, binding = 1) uniform sampler2D uBlendTexture;
layout(set = 0, binding = 2) uniform Params {
    vec2 invRes;
} u;
/* Destination texels per source texel, (1,1) unless the fused present path
 * renders this pass at the scaled screen extent. */
layout(push_constant) uniform Scale {
    vec2 dstScale;
} pc;
#define uTexelSize u.invRes
layout(location = 0) out vec4 outColor;


#ifndef SMAA_REPROJECTION
  #define SMAA_REPROJECTION 0
#endif

/**
 * Decodes the velocity buffer: override it when velocity is stored encoded.
 * Velocity is expected in texture coordinates, pointing from the previous frame
 * to the current one.
 */
#ifndef SMAA_DECODE_VELOCITY
  #define SMAA_DECODE_VELOCITY(sample) sample.rg
#endif

#define mad(a, b, c) (a * b + c)




#if SMAA_REPROJECTION
  uniform sampler2D uVelocityTexture;
#endif






/**
 * Conditional move:
 */
void SMAAMovc(bvec2 cond, inout vec2 variable, vec2 value) {
  if (cond.x) variable.x = value.x;
  if (cond.y) variable.y = value.y;
}

void SMAAMovc(bvec4 cond, inout vec4 variable, vec4 value) {
  SMAAMovc(cond.xy, variable.xy, value.xy);
  SMAAMovc(cond.zw, variable.zw, value.zw);
}

void main() {
  vec2 srcPixel = floor(gl_FragCoord.xy / pc.dstScale);
  vec2 vTexCoord0 = (srcPixel + 0.5) * u.invRes;
  vec4 vOffset = vTexCoord0.xyxy + u.invRes.xyxy * vec4(1.0, 0.0, 0.0, 1.0);
  vec4 color;

  // Fetch the blending weights for current pixel:
  //
  // Invariant for WC3_AA_MODE=layer-smaa (see aa_smaa_edges.frag): the layer
  // mask lets a pixel be blended only towards a neighbour whose own 3x3
  // kernel is clean, and the colour taps below are within one texel, which
  // that kernel covers.  That argument needs exactly these three weight
  // fetches - the pixel itself and its right and top neighbours.  Reading a
  // weight from further away (or from the left/bottom neighbour) would let a
  // suppressed pixel pull colour across a layer boundary and would need the
  // mask widened in the edges pass.
  vec4 a;
  a.x = texture(uBlendTexture, vOffset.xy).a; // Right
  a.y = texture(uBlendTexture, vOffset.zw).g; // Top
  a.wz = texture(uBlendTexture, vTexCoord0).xz; // Bottom / Left

  // Is there any blending weight with a value greater than 0.0?
  if (dot(a, vec4(1.0, 1.0, 1.0, 1.0)) < 1e-5) {
    color = texture(uColorTexture, vTexCoord0); // LinearSampler

    #if SMAA_REPROJECTION
      vec2 velocity = SMAA_DECODE_VELOCITY(texture(uVelocityTexture, vTexCoord0));

      // Pack velocity into the alpha channel:
      color.a = sqrt(5.0 * length(velocity));
    #endif
  } else {
    bool h = max(a.x, a.z) > max(a.y, a.w); // max(horizontal) > max(vertical)

    // Calculate the blending offsets:
    vec4 blendingOffset = vec4(0.0, a.y, 0.0, a.w);
    vec2 blendingWeight = a.yw;
    SMAAMovc(bvec4(h, h, h, h), blendingOffset, vec4(a.x, 0.0, a.z, 0.0));
    SMAAMovc(bvec2(h, h), blendingWeight, a.xz);
    blendingWeight /= dot(blendingWeight, vec2(1.0, 1.0));

    // Calculate the texture coordinates:
    vec4 blendingCoord = mad(blendingOffset, vec4(uTexelSize, -uTexelSize), vTexCoord0.xyxy);

    // We exploit bilinear filtering to mix current pixel with the chosen
    // neighbor:
    color = blendingWeight.x * texture(uColorTexture, blendingCoord.xy); // LinearSampler
    color += blendingWeight.y * texture(uColorTexture, blendingCoord.zw); // LinearSampler

    #if SMAA_REPROJECTION
      // Antialias velocity for proper reprojection in a later stage:
      vec2 velocity = blendingWeight.x * SMAA_DECODE_VELOCITY(texture(uVelocityTexture, blendingCoord.xy));
      velocity += blendingWeight.y * SMAA_DECODE_VELOCITY(texture(uVelocityTexture, blendingCoord.zw));

      // Pack velocity into the alpha channel:
      color.a = sqrt(5.0 * length(velocity));
    #endif
  }

  outColor = color;
}

