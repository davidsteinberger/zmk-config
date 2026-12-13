zephyr_include_directories(include)

target_sources_ifdef(CONFIG_INPUT_PINNACLE_ROBUST app PRIVATE drivers/input_pinnacle_robust.c)
target_sources_ifdef(CONFIG_ZMK_BEHAVIOR_PINNACLE_CALIBRATE app PRIVATE
                     drivers/behavior_pinnacle_calibrate.c)
