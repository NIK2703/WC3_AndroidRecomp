/*
 * direct_touch_names.h - one debug spelling for routes and event kinds.
 *
 * The host recognizer, the controls router and the guest executor all log
 * the same two enums.  Keeping their switches here means a new route or kind
 * cannot acquire a name in one trace and "?" in another.  This is diagnostics
 * only: in release the functions do not exist and no strings are linked.
 */
#ifndef WC3_DIRECT_TOUCH_NAMES_H
#define WC3_DIRECT_TOUCH_NAMES_H

#include <stdint.h>

#include "direct_touch_event.h"
#include "wc3_debug.h"

#if WC3_DEBUG && WC3_DEBUG_INPUT
static inline const char *wc3_dt_route_name(uint32_t route)
{
    switch (route) {
    case WC3_DIRECT_TOUCH_ROUTE_LEGACY: return "LEGACY";
    case WC3_DIRECT_TOUCH_ROUTE_FIELD: return "FIELD";
    case WC3_DIRECT_TOUCH_ROUTE_NATIVE: return "NATIVE";
    case WC3_DIRECT_TOUCH_ROUTE_PORTRAIT: return "PORTRAIT";
    case WC3_DIRECT_TOUCH_ROUTE_MINIMAP: return "MINIMAP";
    case WC3_DIRECT_TOUCH_ROUTE_MENU: return "MENU";
    case WC3_DIRECT_TOUCH_ROUTE_HERO: return "HERO";
    default: return "?";
    }
}

static inline const char *wc3_dt_kind_name(uint32_t kind)
{
    switch (kind) {
    case WC3_DIRECT_TOUCH_NONE: return "NONE";
    case WC3_DIRECT_TOUCH_TAP: return "TAP";
    case WC3_DIRECT_TOUCH_LONG_PRESS: return "LONG_PRESS";
    case WC3_DIRECT_TOUCH_POINTER_DOWN: return "POINTER_DOWN";
    case WC3_DIRECT_TOUCH_POINTER_MOVE: return "POINTER_MOVE";
    case WC3_DIRECT_TOUCH_POINTER_UP: return "POINTER_UP";
    case WC3_DIRECT_TOUCH_POINTER_CANCEL: return "POINTER_CANCEL";
    case WC3_DIRECT_TOUCH_HOLD_RELEASE: return "HOLD_RELEASE";
    case WC3_DIRECT_TOUCH_FOLLOW_START: return "FOLLOW_START";
    case WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN: return "FIELD_CAMERA_BEGIN";
    case WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE: return "FIELD_CAMERA_MOVE";
    case WC3_DIRECT_TOUCH_FIELD_CAMERA_END: return "FIELD_CAMERA_END";
    case WC3_DIRECT_TOUCH_FIELD_SELECT_BEGIN: return "FIELD_SELECT_BEGIN";
    case WC3_DIRECT_TOUCH_FIELD_SELECT_MOVE: return "FIELD_SELECT_MOVE";
    case WC3_DIRECT_TOUCH_FIELD_SELECT_END: return "FIELD_SELECT_END";
    case WC3_DIRECT_TOUCH_FIELD_SELECT_DRAG_BEGIN:
        return "FIELD_SELECT_DRAG_BEGIN";
    case WC3_DIRECT_TOUCH_FIELD_HOVER: return "FIELD_HOVER";
    case WC3_DIRECT_TOUCH_KEY_SIGNAL: return "KEY_SIGNAL";
    case WC3_DIRECT_TOUCH_GROUP_SIGNAL: return "GROUP_SIGNAL";
    default: return "?";
    }
}
#endif

#endif /* WC3_DIRECT_TOUCH_NAMES_H */
