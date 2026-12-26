#include "cli_command_gpio.h"

#include <furi_hal_resources.h>
#include <cli/args.h>

static bool cli_command_gpio_parse_value(FuriString* args, uint8_t* value) {
    bool ret = false;

    int pin_mode; //-V779
    if(args_read_int_and_trim(args, &pin_mode) && (pin_mode == 0 || pin_mode == 1)) {
        ret = true;
        *value = pin_mode;
    }

    return ret;
}

static void gpio_print_pins(void) {
    for(size_t i = 0; i < gpio_pins_count; i++) {
        const char* format = i + 1 == gpio_pins_count ? "%s" : "%s, ";
        printf(format, gpio_pins[i].name);
    }
}

static void cli_command_gpio_print_usage(void) {
    printf("Usage:\r\n");
    printf("gpio <pin_name> <0|1>\t - Set gpio value\r\n");
    printf("Pins: ");
    gpio_print_pins();
}

static bool cli_command_gpio_parse_pin(FuriString* args, const GpioPinRecord** pin) {
    bool result = false;
    FuriString* pin_name = furi_string_alloc();
    do {
        if(!args_read_string_and_trim(args, pin_name)) break;

        for(size_t i = 0; i < gpio_pins_count; i++) {
            if(!furi_string_equal_str(pin_name, gpio_pins[i].name)) continue;
            *pin = &gpio_pins[i];
            result = true;
            break;
        }
    } while(false);
    furi_string_free(pin_name);

    return result;
}

void cli_command_gpio(PipeSide* pipe, FuriString* args, void* context) {
    UNUSED(pipe);
    UNUSED(context);

    do {
        const GpioPinRecord* pin_description = NULL;
        if(!cli_command_gpio_parse_pin(args, &pin_description)) {
            cli_command_gpio_print_usage();
            break;
        }

        uint8_t value;
        if(!cli_command_gpio_parse_value(args, &value)) {
            cli_command_gpio_print_usage();
            break;
        }

        furi_hal_gpio_write(pin_description->pin, value);
        printf("Pin %s => %u", pin_description->name, value);
    } while(false);
}
