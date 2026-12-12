#version 450 core
/* SMAA edge detection on the colour of the finished frame.
 *
 * The present pass runs this once per presented frame, on the swap-chain image
 * after the 3D scene and the 2D UI are both drawn.
 *
 * layerMask: WC3_AA_MODE=layer-smaa restricts the filter to the three 3D
 * layers.  runtime/hle/d3d9/layer_aa.cpp keeps the alpha channel of the guest
 * backbuffer as "1 = only 3D layers touched this pixel, 0 = a non-layer
 * element touched it".  With layerMask set, the edges of a pixel whose 3x3
 * kernel contains any non-layer pixel are suppressed, so the weights pass
 * exports nothing for it.
 *
 * The blend pass reads weights from the pixel itself and from its right and
 * top neighbours, so the centre kernel alone has to be enough: it is, because
 * a non-zero weight exported by a neighbour exists only when that neighbour's
 * own 3x3 is clean, and the neighbour's kernel contains the pixel that reads
 * it.  A pixel can therefore only be blended towards a clean neighbour, both
 * are then layer pixels, and the colour taps are at most one texel from the
 * centre (blending offsets are the normalised areas, each <= 1).  No
 * non-layer pixel is ever written and no non-layer colour ever enters.  Plain
 * smaa leaves layerMask at 0 and the pass is bit-identical to the previous
 * revision. */
#define SMAA_EDGES_COLOR 1

layout(set = 0, binding = 0) uniform sampler2D uColorTexture;
layout(set = 0, binding = 1) uniform Params {
    vec2 invRes;
    float layerMask;   /* 0 = fullscreen (plain smaa), 1 = 3D layers only */
} u;
layout(location = 0) out vec4 outColor;


#ifndef SMAA_THRESHOLD
  #define SMAA_THRESHOLD 0.1
#endif

#ifndef SMAA_PREDICATION
  #define SMAA_PREDICATION 0
#endif

/**
 * Threshold to be used in the additional predication buffer.
 *
 * Range: depends on the input, so you'll have to find the magic number that
 * works for you.
 */
#ifndef SMAA_PREDICATION_THRESHOLD
  #define SMAA_PREDICATION_THRESHOLD 0.01
#endif

/**
 * How much to scale the global threshold used for luma or color edge
 * detection when using predication.
 *
 * Range: [1, 5]
 */
#ifndef SMAA_PREDICATION_SCALE
  #define SMAA_PREDICATION_SCALE 2.0
#endif

/**
 * How much to locally decrease the threshold.
 *
 * Range: [0, 1]
 */
#ifndef SMAA_PREDICATION_STRENGTH
  #define SMAA_PREDICATION_STRENGTH 0.4
#endif

#if defined(SMAA_EDGES_DEPTH) || SMAA_PREDICATION

#endif

#ifdef SMAA_EDGES_DEPTH
  #ifndef SMAA_DEPTH_THRESHOLD
    #define SMAA_DEPTH_THRESHOLD (0.1 * SMAA_THRESHOLD)
  #endif

#else
  #ifndef SMAA_LOCAL_CONTRAST_ADAPTATION_FACTOR
    #define SMAA_LOCAL_CONTRAST_ADAPTATION_FACTOR 2.0
  #endif



  /**
   * Edge detection expects gamma-encoded color: sampling an sRGB texture
   * decodes it to linear, so it has to be re-encoded before thresholding.
   */
  vec3 SMAASampleColor(sampler2D tex, vec2 texcoord) {
    vec3 color = texture(tex, texcoord).rgb;
    #ifdef SMAA_SRGB_INPUT
      return mix(
        color * 12.92,
        1.055 * pow(color, vec3(1.0 / 2.4)) - 0.055,
        step(vec3(0.0031308), color)
      );
    #else
      return color;
    #endif
  }
#endif




#if defined(SMAA_EDGES_DEPTH) || SMAA_PREDICATION
  /**
  * Gathers current pixel, and the top-left neighbors.
  */
  vec3 SMAAGatherNeighbours(vec2 texcoord, vec4 offset[3], sampler2D tex) {
    float P = texture(tex, texcoord).r;
    float Pleft = texture(tex, offset[0].xy).r;
    float Ptop  = texture(tex, offset[0].zw).r;

    return vec3(P, Pleft, Ptop);
  }
#endif

#if SMAA_PREDICATION
  vec2 SMAACalculatePredicatedThreshold(vec2 texcoord, vec4 offset[3], sampler2D predicationTex) {
    vec3 neighbours = SMAAGatherNeighbours(texcoord, offset, predicationTex);
    vec2 delta = abs(neighbours.xx - neighbours.yz);
    vec2 edges = step(SMAA_PREDICATION_THRESHOLD, delta);
    return SMAA_PREDICATION_SCALE * SMAA_THRESHOLD * (1.0 - SMAA_PREDICATION_STRENGTH * edges);
  }
#endif

#ifdef SMAA_EDGES_DEPTH
  vec2 SMAADepthEdgeDetection(vec2 texcoord, vec4 offset[3], sampler2D depthTex) {
    vec3 neighbours = SMAAGatherNeighbours(texcoord, offset, depthTex);
    vec2 delta = abs(neighbours.xx - vec2(neighbours.y, neighbours.z));
    vec2 edges = step(SMAA_DEPTH_THRESHOLD, delta);

    if (dot(edges, vec2(1.0, 1.0)) == 0.0)
        discard;

    return edges;
  }
#endif

#ifdef SMAA_EDGES_LUMA
  vec2 SMAALumaEdgeDetection(vec2 texcoord, vec4 offset[3], sampler2D colorTex
  #if SMAA_PREDICATION
  , sampler2D predicationTex
  #endif
  ) {
    #if SMAA_PREDICATION
    vec2 threshold = SMAACalculatePredicatedThreshold(texcoord, offset, predicationTex);
    #else
    vec2 threshold = vec2(SMAA_THRESHOLD);
    #endif

    // Calculate lumas:
    vec3 weights = vec3(0.2126, 0.7152, 0.0722);
    float L = dot(SMAASampleColor(colorTex, texcoord), weights);

    float Lleft = dot(SMAASampleColor(colorTex, offset[0].xy), weights);
    float Ltop  = dot(SMAASampleColor(colorTex, offset[0].zw), weights);

    // We do the usual threshold:
    vec4 delta;
    delta.xy = abs(L - vec2(Lleft, Ltop));
    vec2 edges = step(threshold, delta.xy);

    // Then discard if there is no edge:
    if (dot(edges, vec2(1.0, 1.0)) == 0.0)
        discard;

    // Calculate right and bottom deltas:
    float Lright = dot(SMAASampleColor(colorTex, offset[1].xy), weights);
    float Lbottom  = dot(SMAASampleColor(colorTex, offset[1].zw), weights);
    delta.zw = abs(L - vec2(Lright, Lbottom));

    // Calculate the maximum delta in the direct neighborhood:
    vec2 maxDelta = max(delta.xy, delta.zw);

    // Calculate left-left and top-top deltas:
    float Lleftleft = dot(SMAASampleColor(colorTex, offset[2].xy), weights);
    float Ltoptop = dot(SMAASampleColor(colorTex, offset[2].zw), weights);
    delta.zw = abs(vec2(Lleft, Ltop) - vec2(Lleftleft, Ltoptop));

    // Calculate the final maximum delta:
    maxDelta = max(maxDelta.xy, delta.zw);
    float finalDelta = max(maxDelta.x, maxDelta.y);

    // Local contrast adaptation:
    edges.xy *= step(finalDelta, SMAA_LOCAL_CONTRAST_ADAPTATION_FACTOR * delta.xy);

    return edges;
  }
#endif

#ifdef SMAA_EDGES_COLOR
  vec2 SMAAColorEdgeDetection(vec2 texcoord, vec4 offset[3], sampler2D colorTex
  #if SMAA_PREDICATION
  , sampler2D predicationTex
  #endif
  ) {
    // Calculate the threshold:
    #if SMAA_PREDICATION
    vec2 threshold = SMAACalculatePredicatedThreshold(texcoord, offset, predicationTex);
    #else
    vec2 threshold = vec2(SMAA_THRESHOLD);
    #endif

    // Calculate color deltas:
    vec4 delta;
    vec3 c = SMAASampleColor(colorTex, texcoord);

    vec3 cLeft = SMAASampleColor(colorTex, offset[0].xy);
    vec3 t = abs(c - cLeft);
    delta.x = max(max(t.r, t.g), t.b);

    vec3 cTop  = SMAASampleColor(colorTex, offset[0].zw);
    t = abs(c - cTop);
    delta.y = max(max(t.r, t.g), t.b);

    // We do the usual threshold:
    vec2 edges = step(threshold, delta.xy);

    // Then discard if there is no edge:
    if (dot(edges, vec2(1.0, 1.0)) == 0.0)
        discard;

    // Calculate right and bottom deltas:
    vec3 cRight = SMAASampleColor(colorTex, offset[1].xy);
    t = abs(c - cRight);
    delta.z = max(max(t.r, t.g), t.b);

    vec3 cBottom  = SMAASampleColor(colorTex, offset[1].zw);
    t = abs(c - cBottom);
    delta.w = max(max(t.r, t.g), t.b);

    // Calculate the maximum delta in the direct neighborhood:
    vec2 maxDelta = max(delta.xy, delta.zw);

    // Calculate left-left and top-top deltas:
    vec3 cLeftLeft  = SMAASampleColor(colorTex, offset[2].xy);
    t = abs(c - cLeftLeft);
    delta.z = max(max(t.r, t.g), t.b);

    vec3 cTopTop = SMAASampleColor(colorTex, offset[2].zw);
    t = abs(c - cTopTop);
    delta.w = max(max(t.r, t.g), t.b);

    // Calculate the final maximum delta:
    maxDelta = max(maxDelta.xy, delta.zw);
    float finalDelta = max(maxDelta.x, maxDelta.y);

    // Local contrast adaptation:
    edges.xy *= step(finalDelta, SMAA_LOCAL_CONTRAST_ADAPTATION_FACTOR * delta.xy);

    return edges;
  }
#endif

void main() {
  vec2 vTexCoord0 = gl_FragCoord.xy * u.invRes;
  vec4 vOffset[3];
  vOffset[0] = vTexCoord0.xyxy + u.invRes.xyxy * vec4(-1.0, 0.0, 0.0, -1.0);
  vOffset[1] = vTexCoord0.xyxy + u.invRes.xyxy * vec4( 1.0, 0.0, 0.0,  1.0);
  vOffset[2] = vTexCoord0.xyxy + u.invRes.xyxy * vec4(-2.0, 0.0, 0.0, -2.0);
  vec4 color;

  #ifdef SMAA_EDGES_DEPTH
    color.xy = SMAADepthEdgeDetection(vTexCoord0, vOffset, uDepthTexture);
  #elif defined(SMAA_EDGES_LUMA)
    color.xy = SMAALumaEdgeDetection(vTexCoord0, vOffset, uColorTexture
      #if SMAA_PREDICATION
      , uDepthTexture
      #endif
    );
  #elif defined(SMAA_EDGES_COLOR)
    color.xy = SMAAColorEdgeDetection(vTexCoord0, vOffset, uColorTexture
      #if SMAA_PREDICATION
      , uDepthTexture
      #endif
    );
  #endif

  if (u.layerMask > 0.5) {
    /* Suppress the edge when any pixel in its 3x3 kernel is not part of a 3D
     * layer, so the weight this pixel exports can only describe layer
     * colours.  The threshold is 0.75 because the mask travels in a 2-bit
     * alpha channel (A2B10G10R10): a partly covered pixel must count as
     * non-layer, and exact 0/1 behave the same as with 0.5. */
    float mask = 1.0;
    for (int i = -1; i <= 1; i++) {
      for (int j = -1; j <= 1; j++) {
        mask = min(mask, texture(uColorTexture,
                                 vTexCoord0 + u.invRes * vec2(i, j)).a);
      }
    }
    if (mask < 0.75) color.xy = vec2(0.0);
  }

  outColor = color;
}

