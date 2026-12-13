#pragma once

#include <zephyr/device.h>
#include <zephyr/kernel.h>

/* Schedule a forced calibration of the trackpad after `delay`. */
int pinnacle_robust_calibrate(const struct device *dev, k_timeout_t delay);
