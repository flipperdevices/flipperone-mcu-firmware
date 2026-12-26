# FlipCTL Control Board: a display and buttons for a Raspberry Pi header or a USB port
fw_base(f2)

fw_sources(
    lib/drivers/pio_pwm/*.c
    lib/lz4_stream/*.c
)

fw_remove(
    applications/debug/haptic_test/*.c
    applications/debug/hmi_test/*.c
    applications/debug/touchpad_test/*.c
    applications/debug/touchpad_test_v2/*.c
    applications/debug/unit_test_app/*.c
    applications/main/cpu/*.c
    applications/main/saradc/*.c
    applications/main/self_check/*.c
    applications/services/haptic/*.c
    applications/services/headphones/*.c
    applications/services/i2c_negotiator/i2c_negotiator_haptic.c
    applications/services/i2c_negotiator/i2c_negotiator_headphones.c
    applications/services/i2c_negotiator/i2c_negotiator_leds.c
    applications/services/i2c_negotiator/i2c_negotiator_touchpad.c
    applications/services/input_touch/*.c
    applications/services/pd/*.c
    applications/services/power/*.c
    applications/services/usb_mux/*.c
    lib/drivers/bq2579x/*.c
    lib/drivers/bq28z620/*.c
    lib/drivers/drv2605l/*.c
    lib/drivers/fusb302/*.c
    lib/drivers/hd3ss3220/*.c
    lib/drivers/headphones/*.c
    lib/drivers/ina219/*.c
    lib/drivers/ina4230/*.c
    lib/drivers/iqs7211e/*.c
    lib/drivers/tca6416a/*.c
)

# The screens of the Flipper One; the board has its own in src/desktop_screens.c
fw_remove(
    applications/services/desktop/desktop_screens.c
    applications/services/desktop/scene.c
    applications/services/desktop/scenes/*.c
)

# The board has a vendor interface besides the CLI port: src/usb_descriptors.c
fw_remove(lib/tusb/usb_descriptors.c)

fw_target_remove(
    src/cli_command_expander_ext.c
    furi_bsp/furi_bsp_linux.c
    furi_bsp/furi_bsp_saradc.c
    furi_bsp/furi_bsp_vci.c
    furi_hal/furi_hal_i2c_config_main.c
)
