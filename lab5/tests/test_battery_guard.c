#include "battery_guard.h"
#include <assert.h>
#include <stdio.h>

static void test_arm_button(void)
{
    battery_guard g;
    battery_guard_init(&g);
    battery_guard_sample(&g, 10, 12000, true);
    battery_guard_arm_control(&g, 11, 11, true, true, true);
    assert(!g.armed);  /* Held when the control stream first appeared. */
    battery_guard_arm_control(&g, 12, 12, false, true, true);
    battery_guard_arm_control(&g, 15, 15, true, false, true);
    battery_guard_arm_control(&g, 20, 20, true, true, true);
    assert(!g.armed);  /* Releasing a pedal with the button held cannot arm. */
    battery_guard_arm_control(&g, 25, 25, false, true, true);
    battery_guard_arm_control(&g, 30, 30, true, true, false);
    battery_guard_arm_control(&g, 35, 35, true, true, true);
    assert(!g.armed);
    battery_guard_arm_control(&g, 40, 40, false, true, true);
    battery_guard_sample(&g, 100, 12000, true);
    battery_guard_arm_control(&g, 150, 150, true, true, true);
    assert(!g.armed);  /* Disconnected since the release. */
    battery_guard_arm_control(&g, 155, 155, false, true, true);
    battery_guard_arm_control(&g, 160, 50, true, true, true);
    assert(!g.armed);  /* A queued old press cannot arm. */
    battery_guard_arm_control(&g, 165, 165, false, true, true);
    battery_guard_arm_control(&g, 170, 168, true, true, true);
    assert(g.armed);
    battery_guard_sample(&g, 180, BATTERY_STOP_MV, true);
    battery_guard_sample(&g, 190, 12000, true);
    battery_guard_arm_control(&g, 195, 195, false, true, true);
    battery_guard_arm_control(&g, 200, 200, true, true, true);
    assert(g.fault && !g.armed);
}

int main(void)
{
    battery_guard g;
    uint32_t mv;
    battery_guard_init(&g);
    assert(!battery_guard_can_drive(&g, 0));
    assert(!battery_guard_arm(&g, 0));
    battery_guard_sample(&g, 0, 11099, true);
    assert(!battery_guard_arm(&g, 0));
    battery_guard_sample(&g, 10, 11100, true);
    assert(battery_guard_arm(&g, 10));
    assert(battery_guard_can_drive(&g, 110));
    assert(!battery_guard_can_drive(&g, 111));
    battery_guard_sample(&g, 112, 12600, true);
    assert(!battery_guard_arm(&g, 112)); /* recovery cannot clear the latch */

    battery_guard_init(&g);
    battery_guard_sample(&g, 0, 12600, true);
    assert(battery_guard_arm(&g, 0));
    battery_guard_sample(&g, 10, 10501, true);
    assert(battery_guard_can_drive(&g, 10));
    battery_guard_sample(&g, 20, 10500, true);
    assert(!battery_guard_can_drive(&g, 20));
    battery_guard_sample(&g, 30, 11500, true);
    assert(!battery_guard_arm(&g, 30));

    battery_guard_init(&g);
    battery_guard_sample(&g, UINT32_MAX - 20u, 12600, true);
    assert(battery_guard_arm(&g, UINT32_MAX - 20u));
    battery_guard_sample(&g, 5, 12000, true);
    assert(battery_guard_can_drive(&g, 5));
    battery_guard_sample(&g, 106, 12000, true); /* missed sampling deadline */
    assert(!battery_guard_can_drive(&g, 106));

    battery_guard_init(&g);
    battery_guard_sample(&g, 0, 12600, false);
    assert(!battery_guard_arm(&g, 0));
    battery_guard_init(&g);
    battery_guard_sample(&g, 0, 12901, true);
    assert(!battery_guard_arm(&g, 0));
    assert(!battery_adc_to_mv(4095, 3300, &mv));
    assert(!battery_adc_to_mv(1000, 0, &mv));
    assert(!battery_adc_to_mv(1000, 3300, 0));
    assert(battery_adc_to_mv(0, 3300, &mv) && mv == 0);
    assert(battery_adc_to_mv(1421, 3300, &mv));
    assert(mv >= 12590 && mv <= 12610);
    test_arm_button();
    puts("PASS: battery guard startup, arm gesture, thresholds, invalid/stale samples, latch, clock wrap and ADC conversion");
    return 0;
}
