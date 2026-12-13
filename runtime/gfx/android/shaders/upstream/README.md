# Upstream shader sources

These files are verbatim copies of the implementations the adapted Vulkan
GLSL shaders in the parent directory are derived from.  They are kept for
provenance only and are not compiled.

* `FXAAShader.js` — three.js `examples/jsm/shaders/FXAAShader.js`
  (FXAA 3.11, algorithm from NVIDIA, C# port by Jasper Flick, GLSL port by
  Dave Hoskins). MIT license, three.js project.
  <https://github.com/mrdoob/three.js>

* `smaa-*.frag`, `smaa-*.vert`, `presets.glsl`, `LICENSE.md` —
  `dmnsgn/shaders-smaa`, package `packages/glsl-smaa`
  (GLSL port of iryoku SMAA 2.8). MIT license; the upstream LICENSE.md is
  included.
  <https://github.com/dmnsgn/shaders-smaa>

The SMAA area/search reference textures were taken from the same package's
`textures.js` (reference PNGs from `iryoku/smaa`), decoded to raw RGBA in
`smaa_*.bin` and embedded by the build.  They are AA lookup tables, not game
assets.

Local adaptations (only these, the algorithms are upstream):

* `#version 450 core`, Vulkan descriptor bindings and a UBO instead of WebGL
  uniforms/varyings;
* `gl_FragCoord` replaces `vUv`; vertex-shader-computed offsets are computed
  at the top of each fragment shader;
* `texture2D` -> `texture`, `gl_FragColor` -> a location-0 output;
* FXAA main() adds the depth gate (second derivative of depth, copied
  bit-exact where there is no 3D edge);
* SMAA edges uses the upstream `SMAA_EDGES_DEPTH` path (depth edge detection),
  so 2D UI is excluded by construction.
