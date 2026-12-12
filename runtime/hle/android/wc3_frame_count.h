/* Presented-frame counter for the CP-6 measurement.
 *
 * CP-6 (throttling dt_snapshot_all on the idle pump) cannot be decided from
 * the pump count alone: the question is how many control snapshots a *frame*
 * carries, and how many of them come from the idle path.  That needs a frame
 * counter, which is what this header exposes.
 *
 * Debug-only, like every counter that feeds a plan decision: in a product
 * build nothing is declared and nothing is defined, so neither the call nor
 * the symbol survives (the same rule as wc3_thin_frame_boundary()).
 */
#ifndef WC3_FRAME_COUNT_H
#define WC3_FRAME_COUNT_H

#include "wc3_debug.h"

#if WC3_DEBUG && WC3_DEBUG_INPUT
/* Frames the D3D9 bridge has actually presented (device and swapchain). */
unsigned long long wc3_present_frames(void);
#endif

#endif /* WC3_FRAME_COUNT_H */
