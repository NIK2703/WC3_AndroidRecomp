#include "profile/loader.h"
#include "profile/types.h"

#include <assert.h>
#include <stdio.h>

/*
 * T0: the authored profile carries whole-dp gesture thresholds.  The
 * vendored engine still consumes pixels, so these integers are the source
 * of truth for the controls boundary conversion (round(dp * density)).
 */
int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: %s <profile.icp>\n", argv[0]);
        return 2;
    }

    ProfileData defaults;
    profile_data_init(&defaults);
    assert(defaults.drag_threshold_dp == 0);
    assert(defaults.cursor_accel_threshold_dp == 0);
    assert(defaults.gesture_threshold_dp == 0);
    assert(defaults.gesture_threshold_fallback_dp == 0);
    assert(defaults.double_tap_distance_dp == 0);
    assert(defaults.range_scroll_threshold_dp == 0);
    assert(defaults.scroll_hold_threshold_dp == 0);
    assert(defaults.gesture_settings.scroll_threshold_dp == 0);

    ProfileData profile;
    if (profile_load_from_file(argv[1], &profile) != 0) {
        fprintf(stderr, "profile_dp: failed to load %s\n", argv[1]);
        return 1;
    }

    assert(profile.drag_threshold_dp == 8);
    assert(profile.cursor_accel_threshold_dp == 2);
    assert(profile.gesture_threshold_dp == 8);
    assert(profile.gesture_threshold_fallback_dp == 8);
    assert(profile.double_tap_distance_dp == 20);
    assert(profile.range_scroll_threshold_dp == 4);
    assert(profile.scroll_hold_threshold_dp == 12);
    assert(profile.gesture_settings.scroll_threshold_dp == 12);

    puts("profile_dp: ok");
    return 0;
}
