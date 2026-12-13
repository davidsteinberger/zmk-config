/*
 * SPDX-License-Identifier: MIT
 *
 * Key behavior that recalibrates the Cirque trackpads. Its locality is
 * global, so it runs on every half and each half recalibrates its own pad.
 * If a pad's setup failed, the key retries the setup instead.
 */

#define DT_DRV_COMPAT zmk_behavior_pinnacle_calibrate

#include <zephyr/device.h>
#include <zephyr/logging/log.h>
#include <drivers/behavior.h>
#include <zmk/behavior.h>

#include <pinnacle_robust.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

/* Time to lift the finger from the key before the pad measures its baseline. */
#define CALIBRATE_DELAY K_MSEC(500)

#define PAD_DEVICE(node_id) DEVICE_DT_GET(node_id),

static const struct device *pads[] = {
    DT_FOREACH_STATUS_OKAY(cirque_pinnacle_robust, PAD_DEVICE)};

static int on_keymap_binding_pressed(struct zmk_behavior_binding *binding,
                                     struct zmk_behavior_binding_event event) {
    for (size_t i = 0; i < ARRAY_SIZE(pads); i++) {
        int rc = pinnacle_robust_calibrate(pads[i], CALIBRATE_DELAY);
        if (rc) {
            LOG_WRN("Can't calibrate trackpad %s (%d)", pads[i]->name, rc);
        }
    }

    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_keymap_binding_released(struct zmk_behavior_binding *binding,
                                      struct zmk_behavior_binding_event event) {
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api behavior_pinnacle_calibrate_driver_api = {
    .binding_pressed = on_keymap_binding_pressed,
    .binding_released = on_keymap_binding_released,
    .locality = BEHAVIOR_LOCALITY_GLOBAL,
};

BEHAVIOR_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, POST_KERNEL,
                        CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
                        &behavior_pinnacle_calibrate_driver_api);
