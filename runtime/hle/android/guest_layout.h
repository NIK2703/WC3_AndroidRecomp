/* guest_layout.h - HLE-local forwarder to the single guest layout owner.
 *
 * This file used to be a full copy of the layout.  The copy silently went
 * stale: it kept the Windows reference branch and missed the A64 host-entry
 * slot, which broke the Android build as soon as the exclusive A64 path
 * started using GUEST_AOT_SLOT_BASE.  The canonical layout is
 * runtime/guest/guest_layout.h; do not add definitions here.
 */
#ifndef WC3_HLE_ANDROID_GUEST_LAYOUT_FORWARD_H
#define WC3_HLE_ANDROID_GUEST_LAYOUT_FORWARD_H

#include "../../guest/guest_layout.h"

#endif /* WC3_HLE_ANDROID_GUEST_LAYOUT_FORWARD_H */
