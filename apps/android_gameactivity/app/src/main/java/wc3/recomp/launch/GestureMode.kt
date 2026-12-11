package wc3.recomp.launch

/**
 * The mutually exclusive control schemes exposed by the product settings
 * screen.  The first three are touch schemes; `KEYBOARD_MOUSE` is the
 * hardware-only scheme and disables every touch path in the native host.
 * Keeping this as one enum prevents the old two-boolean state where "single
 * tap" and "direct touch" both looked like `doubleTapGestures=false`.
 */
enum class GestureMode(val id: String) {
    DOUBLE_TAP("double_tap"),
    SINGLE_TAP("single_tap"),
    DIRECT_TOUCH("direct_touch"),
    KEYBOARD_MOUSE(LaunchContract.GESTURE_MODE_KEYBOARD_MOUSE);

    /** The legacy overlay flag written to the native host. */
    val doubleTapGestures: Boolean
        get() = this == DOUBLE_TAP

    /** True for the semantic direct-touch variant; the native side also
     * requires a guest sink before any field touch leaves the overlay. */
    val directTouch: Boolean
        get() = this == DIRECT_TOUCH

    /** False only for the hardware-only scheme.  The native host drops
     * touchscreen motion before the direct-touch/overlay paths. */
    val touchEnabled: Boolean
        get() = this != KEYBOARD_MOUSE

    companion object {
        fun fromId(value: String?): GestureMode? =
            entries.firstOrNull { it.id == value }
    }
}
