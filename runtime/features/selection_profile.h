/*
 * selection_profile.h - lazy per-world selection profile for the adaptive
 * WC3_SELECTION_DUAL corpus (default in release and debug product builds).
 *
 * The generated dual-body wrappers run the exact OFF body until the world's
 * player slots are ready and the first affected call commits the profile.
 * There is no boot-time layout flag and no fail-closed abort: a network or
 * otherwise unsupported world stays on the exact OFF/12 body, while a solo
 * world with explicit WC3_SELECTION_CAP=24/40 commits SEL and rebuilds the
 * persistent selection structures into the 40-entry layout before the first
 * ON body.  The default cap 12 (and absent/empty) never leaves OFF.
 *
 * No locks, no static TLS and no debug output outside
 * WC3_DEBUG && WC3_DEBUG_SELECTION.
 */
#ifndef WC3_FEATURES_SELECTION_PROFILE_H
#define WC3_FEATURES_SELECTION_PROFILE_H

#include <stdatomic.h>
#include <stdint.h>

#include "cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WC3_SD_PROFILE_MASK  3u
#define WC3_SD_PROVISIONAL   0u
#define WC3_SD_ORIG          1u
#define WC3_SD_SEL           2u
#define WC3_SD_READY_BIT     0x10u
#define WC3_SD_NET_BIT       0x20u

/* Layout of the persistent selection structures that are live right now.
 * Unlike the retired LAYOUT_BIT this is not a boot-time promise: it describes
 * the structures actually built, changes only at a completed rebuild, and is
 * never used to run an ON body on OFF structures (or the reverse). */
#define WC3_SD_LAYOUT_OFF    0u
#define WC3_SD_LAYOUT_SEL    1u

/* Provider classification from the successful slot 0xE object vtable. */
#define WC3_SD_PROVIDER_NONE    0u
#define WC3_SD_PROVIDER_LOOP    1u
#define WC3_SD_PROVIDER_BNET    2u
#define WC3_SD_PROVIDER_TCPN    3u
#define WC3_SD_PROVIDER_UNKNOWN 4u

extern _Atomic uint32_t wc3_sel_state;

/* Parses WC3_SELECTION_CAP at boot.  Only explicit 24/40 leave the profile
 * PROVISIONAL; absent/empty (default 12), explicit 12 and invalid commit ORIG
 * immediately.  No structural layout is chosen here: both cases run the exact
 * OFF bodies until a world commits. */
void wc3_sel_profile_boot_check(void);

/* Session hooks.  session_reset clears the per-world decision on entry to
 * L_6F1E7C20; slots_success marks the successful return of L_6F2A01D0;
 * save_ready marks the successful return of L_6F29DFB0 in L_6F2A24C0. */
void wc3_sel_profile_session_reset(CPU *c);
void wc3_sel_profile_slots_success(void);
void wc3_sel_profile_save_ready(void);
void wc3_sel_profile_provider_request(CPU *c);
void wc3_sel_profile_provider_set(CPU *c);
void wc3_sel_profile_provider_clear(void);
/* Replay veto: hooked only for the 0x100 replay flag in L_6F2A0FD0; the
 * 0x200 save/load launches are not replays and must stay eligible for SEL. */
void wc3_sel_profile_mark_replay(void);

/* Called by dual wrappers.  Returns ORIG or SEL; the first call after
 * READY_BIT evaluates the veto set once and, for SEL, rebuilds the persistent
 * structures into the 40-entry layout before returning. */
uint32_t wc3_sel_profile_commit(CPU *c);

/* Layout currently built in guest memory (WC3_SD_LAYOUT_OFF/SEL). */
uint32_t wc3_sel_profile_layout(void);

/* Single-player classification shared with the adaptive selection commit:
 * no sticky NET_BIT, local provider (LOOP/NONE), not a replay, and a live
 * 12-slot world with exactly one human local active slot.  Independent of
 * WC3_SELECTION_CAP and the per-session profile latch, so a product build
 * with the default 12-unit cap can still tell solo from network. */
int wc3_sel_profile_is_single_player(void);

/* Network HLE hook: sets sticky NET_BIT; returns 1 when the socket call must
 * fail with WSAEACCES (old profile already SEL). */
int wc3_sel_profile_net_enter(CPU *c, const char *call);

/* Save-stream marker peek (third dword of slot 0).  The peek never advances
 * the stream and never invokes the refill callback. */
#define WC3_SD_MARKER_ABSENT   0u /* readable, no 24/40 width marker */
#define WC3_SD_MARKER_PRESENT  1u /* readable, marker 0x57430000|24 or 40 */
#define WC3_SD_MARKER_UNKNOWN  2u /* header/window unreadable without refill */

/* Save-load decision:
 *   ALLOW  run the current profile's body (ORIG without marker, SEL with it);
 *   REFUSE fail closed: ORIG with marker, SEL without/unknown marker;
 *   DEFER  only non-SEL with an unreadable peek: run the _orig body, then
 *          re-check rd32(self+0x24) with marker_is_sel() before returning. */
#define WC3_SD_SAVE_ALLOW      0u
#define WC3_SD_SAVE_REFUSE     1u
#define WC3_SD_SAVE_DEFER      2u

uint32_t wc3_sel_profile_peek_save_marker(uint32_t stream);
uint32_t wc3_sel_profile_check_save_marker(uint32_t stream);
int wc3_sel_profile_marker_is_sel(uint32_t marker);

#ifdef __cplusplus
}
#endif

#endif /* WC3_FEATURES_SELECTION_PROFILE_H */
