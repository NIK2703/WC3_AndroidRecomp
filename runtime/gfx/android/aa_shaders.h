/* AUTO-GENERATED from the SPIR-V files in runtime/gfx/android/shaders
 * and the reference SMAA AreaTex/SearchTex (see shaders/upstream).
 * Do not edit. */
#ifndef WC3_GFX_ANDROID_AA_SHADERS_H
#define WC3_GFX_ANDROID_AA_SHADERS_H
#include <stdint.h>

#include "aa_shaders_fullscreen_vert.h"
#include "aa_shaders_fxaa_depth_frag.h"
#include "aa_shaders_smaa_edges_frag.h"
#include "aa_shaders_smaa_weights_frag.h"
#include "aa_shaders_smaa_blend_frag.h"
#include "aa_shaders_present_grid_frag.h"

/* The SMAA lookup tables are generated into the build from the
 * canonical .bin files, so this header only repeats their sizes. */
extern const uint8_t aa_smaa_area_rgba[];
#define AA_SMAA_AREA_RGBA_SIZE 358400
extern const uint8_t aa_smaa_search_rgba[];
#define AA_SMAA_SEARCH_RGBA_SIZE 4096

#endif /* WC3_GFX_ANDROID_AA_SHADERS_H */
