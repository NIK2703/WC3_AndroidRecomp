#version 450 core

/* FXAA 3.11. Algorithm: three.js FXAAShader.js (Dave Hoskins GLSL port of
 * NVIDIA FXAA 3.11).  Local changes: Vulkan bindings and the fragment
 * coordinate; the FXAA body below is upstream.
 *
 * The input is the finished frame, not the 3D layer: the present pass copies
 * DXVK's swap-chain image after the 3D scene and the 2D UI are both drawn and
 * runs this filter once per presented frame.  The file name still says "depth"
 * from the retired in-frame variant; no depth buffer is read.
 *
 * layerMask: WC3_AA_MODE=layer-fxaa / layer-smaa restricts this filter to the
 * three 3D layers.  The bridge (runtime/hle/d3d9/layer_aa.cpp) keeps the alpha
 * channel of the guest backbuffer as "1 = only 3D layers touched this pixel,
 * 0 = a non-layer element touched it".  With layerMask set, the filter runs
 * only when its whole 3x3 kernel is layer, so no non-layer colour can enter
 * the kernel and no non-layer pixel is ever written.  The output tap is at
 * most one source texel from the centre (uv += pixelStep * finalBlend,
 * finalBlend <= 1, pixelStep = one texel), so the 3x3 kernel bounds every
 * texel whose colour reaches the output.  The edge-length search reads
 * further (EDGE_STEPS + EDGE_GUESS, up to ~20 texels) but only decides the
 * blend amount, never the colour.
 * Plain fxaa/smaa modes leave layerMask at 0 and the filter is bit-identical
 * to the previous revision. */
layout(set = 0, binding = 0) uniform sampler2D tDiffuse;
layout(set = 0, binding = 1) uniform Params {
    vec2 invRes;
    float layerMask;   /* 0 = fullscreen (plain fxaa), 1 = 3D layers only */
} u;
/* Destination texels per source texel.  (1,1) on the ordinary path; the fused
 * present path renders at the screen target extent and passes the integer
 * ratio, so the whole filter runs once at output resolution instead of
 * filtering at guest resolution and scaling afterwards. */
layout(push_constant) uniform Scale {
    vec2 dstScale;
} pc;
layout(location = 0) out vec4 outColor;



				
		

		#define EDGE_STEP_COUNT 6
		#define EDGE_GUESS 8.0
		#define EDGE_STEPS 1.0, 1.5, 2.0, 2.0, 2.0, 4.0
		const float edgeSteps[EDGE_STEP_COUNT] = float[EDGE_STEP_COUNT]( EDGE_STEPS );

		float _ContrastThreshold = 0.0312;
		float _RelativeThreshold = 0.063;
		float _SubpixelBlending = 1.0;

		vec4 Sample( sampler2D  tex2D, vec2 uv ) {

			return texture( tex2D, uv );

		}

		float SampleLuminance( sampler2D tex2D, vec2 uv ) {

			return dot( Sample( tex2D, uv ).rgb, vec3( 0.3, 0.59, 0.11 ) );

		}

		struct LuminanceData {

			float m, n, e, s, w;
			float ne, nw, se, sw;
			float highest, lowest, contrast;
			/* Smallest alpha of the nine taps.  1 means every tap belongs
			 * to a 3D layer; 0 means a non-layer element is inside the
			 * kernel.  Collected from the taps that FXAA already fetches,
			 * so the mask costs no additional texture reads.  The test
			 * below uses 0.75, not 0.5: the presented image carries the
			 * mask in a 2-bit alpha channel (A2B10G10R10), and a pixel
			 * that is only partly covered has to count as non-layer,
			 * which is the safe direction.  Exact 0 and 1 pass either
			 * threshold, so nothing changes on the ordinary path. */
			float mask;

		};

		float LuminanceOf( vec4 c ) {

			return dot( c.rgb, vec3( 0.3, 0.59, 0.11 ) );

		}

		LuminanceData SampleLuminanceNeighborhood( sampler2D tex2D, vec2 texSize, vec2 uv ) {

			LuminanceData l;
			vec4 c;

			c = Sample( tex2D, uv + texSize * vec2( 0.0, 0.0 ) );
			l.m = LuminanceOf( c );
			l.mask = c.a;
			c = Sample( tex2D, uv + texSize * vec2( 0.0, 1.0 ) );
			l.n = LuminanceOf( c );
			l.mask = min( l.mask, c.a );
			c = Sample( tex2D, uv + texSize * vec2( 1.0, 0.0 ) );
			l.e = LuminanceOf( c );
			l.mask = min( l.mask, c.a );
			c = Sample( tex2D, uv + texSize * vec2( 0.0, -1.0 ) );
			l.s = LuminanceOf( c );
			l.mask = min( l.mask, c.a );
			c = Sample( tex2D, uv + texSize * vec2( -1.0, 0.0 ) );
			l.w = LuminanceOf( c );
			l.mask = min( l.mask, c.a );

			c = Sample( tex2D, uv + texSize * vec2( 1.0, 1.0 ) );
			l.ne = LuminanceOf( c );
			l.mask = min( l.mask, c.a );
			c = Sample( tex2D, uv + texSize * vec2( -1.0, 1.0 ) );
			l.nw = LuminanceOf( c );
			l.mask = min( l.mask, c.a );
			c = Sample( tex2D, uv + texSize * vec2( 1.0, -1.0 ) );
			l.se = LuminanceOf( c );
			l.mask = min( l.mask, c.a );
			c = Sample( tex2D, uv + texSize * vec2( -1.0, -1.0 ) );
			l.sw = LuminanceOf( c );
			l.mask = min( l.mask, c.a );

			l.highest = max( max( max( max( l.n, l.e ), l.s ), l.w ), l.m );
			l.lowest = min( min( min( min( l.n, l.e ), l.s ), l.w ), l.m );
			l.contrast = l.highest - l.lowest;
			return l;

		}

		bool ShouldSkipPixel( LuminanceData l ) {

			float threshold = max( _ContrastThreshold, _RelativeThreshold * l.highest );
			return l.contrast < threshold;

		}

		float DeterminePixelBlendFactor( LuminanceData l ) {

			float f = 2.0 * ( l.n + l.e + l.s + l.w );
			f += l.ne + l.nw + l.se + l.sw;
			f *= 1.0 / 12.0;
			f = abs( f - l.m );
			f = clamp( f / l.contrast, 0.0, 1.0 );

			float blendFactor = smoothstep( 0.0, 1.0, f );
			return blendFactor * blendFactor * _SubpixelBlending;

		}

		struct EdgeData {

			bool isHorizontal;
			float pixelStep;
			float oppositeLuminance, gradient;

		};

		EdgeData DetermineEdge( vec2 texSize, LuminanceData l ) {

			EdgeData e;
			float horizontal =
				abs( l.n + l.s - 2.0 * l.m ) * 2.0 +
				abs( l.ne + l.se - 2.0 * l.e ) +
				abs( l.nw + l.sw - 2.0 * l.w );
			float vertical =
				abs( l.e + l.w - 2.0 * l.m ) * 2.0 +
				abs( l.ne + l.nw - 2.0 * l.n ) +
				abs( l.se + l.sw - 2.0 * l.s );
			e.isHorizontal = horizontal >= vertical;

			float pLuminance = e.isHorizontal ? l.n : l.e;
			float nLuminance = e.isHorizontal ? l.s : l.w;
			float pGradient = abs( pLuminance - l.m );
			float nGradient = abs( nLuminance - l.m );

			e.pixelStep = e.isHorizontal ? texSize.y : texSize.x;

			if (pGradient < nGradient) {

				e.pixelStep = -e.pixelStep;
				e.oppositeLuminance = nLuminance;
				e.gradient = nGradient;

			} else {

				e.oppositeLuminance = pLuminance;
				e.gradient = pGradient;

			}

			return e;

		}

		float DetermineEdgeBlendFactor( sampler2D  tex2D, vec2 texSize, LuminanceData l, EdgeData e, vec2 uv ) {

			vec2 uvEdge = uv;
			vec2 edgeStep;
			if (e.isHorizontal) {

				uvEdge.y += e.pixelStep * 0.5;
				edgeStep = vec2( texSize.x, 0.0 );

			} else {

				uvEdge.x += e.pixelStep * 0.5;
				edgeStep = vec2( 0.0, texSize.y );

			}

			float edgeLuminance = ( l.m + e.oppositeLuminance ) * 0.5;
			float gradientThreshold = e.gradient * 0.25;

			vec2 puv = uvEdge + edgeStep * edgeSteps[0];
			float pLuminanceDelta = SampleLuminance( tex2D, puv ) - edgeLuminance;
			bool pAtEnd = abs( pLuminanceDelta ) >= gradientThreshold;

			for ( int i = 1; i < EDGE_STEP_COUNT && !pAtEnd; i++ ) {

				puv += edgeStep * edgeSteps[i];
				pLuminanceDelta = SampleLuminance( tex2D, puv ) - edgeLuminance;
				pAtEnd = abs( pLuminanceDelta ) >= gradientThreshold;

			}

			if ( !pAtEnd ) {

				puv += edgeStep * EDGE_GUESS;

			}

			vec2 nuv = uvEdge - edgeStep * edgeSteps[0];
			float nLuminanceDelta = SampleLuminance( tex2D, nuv ) - edgeLuminance;
			bool nAtEnd = abs( nLuminanceDelta ) >= gradientThreshold;

			for ( int i = 1; i < EDGE_STEP_COUNT && !nAtEnd; i++ ) {

				nuv -= edgeStep * edgeSteps[i];
				nLuminanceDelta = SampleLuminance( tex2D, nuv ) - edgeLuminance;
				nAtEnd = abs( nLuminanceDelta ) >= gradientThreshold;

			}

			if ( !nAtEnd ) {

				nuv -= edgeStep * EDGE_GUESS;

			}

			float pDistance, nDistance;
			if ( e.isHorizontal ) {

				pDistance = puv.x - uv.x;
				nDistance = uv.x - nuv.x;

			} else {

				pDistance = puv.y - uv.y;
				nDistance = uv.y - nuv.y;

			}

			float shortestDistance;
			bool deltaSign;
			if ( pDistance <= nDistance ) {

				shortestDistance = pDistance;
				deltaSign = pLuminanceDelta >= 0.0;

			} else {

				shortestDistance = nDistance;
				deltaSign = nLuminanceDelta >= 0.0;

			}

			if ( deltaSign == ( l.m - edgeLuminance >= 0.0 ) ) {

				return 0.0;

			}

			return 0.5 - shortestDistance / ( pDistance + nDistance );

		}

		vec4 ApplyFXAA( sampler2D  tex2D, vec2 texSize, vec2 uv ) {

			LuminanceData luminance = SampleLuminanceNeighborhood( tex2D, texSize, uv );
			if ( ( u.layerMask > 0.5 && luminance.mask < 0.75 ) ||
			     ShouldSkipPixel( luminance ) ) {

				return Sample( tex2D, uv );

			}

			float pixelBlend = DeterminePixelBlendFactor( luminance );
			EdgeData edge = DetermineEdge( texSize, luminance );
			float edgeBlend = DetermineEdgeBlendFactor( tex2D, texSize, luminance, edge, uv );
			float finalBlend = max( pixelBlend, edgeBlend );

			if (edge.isHorizontal) {

				uv.y += edge.pixelStep * finalBlend;

			} else {

				uv.x += edge.pixelStep * finalBlend;

			}

			return Sample( tex2D, uv );

		}

		void main() {
    /* Map the fragment centre to the source texel it represents.  With
     * dstScale == (1,1) this is the old gl_FragCoord.xy * u.invRes exactly
     * (gl_FragCoord is at the pixel centre, i.e. i + 0.5). */
    vec2 srcPixel = floor(gl_FragCoord.xy / pc.dstScale);
    vec2 uv = (srcPixel + 0.5) * u.invRes;
    outColor = ApplyFXAA(tDiffuse, u.invRes, uv);
}

