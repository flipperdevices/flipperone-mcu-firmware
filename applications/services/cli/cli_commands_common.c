#include "cli_commands_common.h"

#include <furi_hal.h>
#include <pico/stdio.h>
#include <cli/cli_ansi.h>
#include <cli/args.h>
#include <cli/cli_command.h>
#include <time.h>
#include <furi_bsp.h>
#include <led/led.h>
#include <furi_hal_clock.h>
#include <furi_hal_otp.h>
#include <toolbox/strint.h>
#include <host/host.h>
#include <furi_hal_nvm.h>

void cli_command_uptime(PipeSide* pipe, FuriString* args, void* context) {
    UNUSED(pipe);
    UNUSED(args);
    UNUSED(context);
    uint32_t uptime = furi_get_tick() / furi_kernel_get_tick_frequency();
    printf("Uptime: %luh%lum%lus", uptime / 60 / 60, uptime / 60 % 60, uptime % 60);
}

static void cli_command_log_tx_callback(const uint8_t* buffer, size_t size, void* context) {
    PipeSide* pipe = context;
    pipe_send(pipe, buffer, size);
}

static bool cli_command_log_level_set_from_string(FuriString* level) {
    FuriLogLevel log_level;
    if(furi_log_level_from_string(furi_string_get_cstr(level), &log_level)) {
        furi_log_set_level(log_level);
        return true;
    } else {
        printf("<log> — start logging using the current level from the system settings\r\n");
        printf("<log error> — only critical errors and other important messages\r\n");
        printf("<log warn> — non-critical errors and warnings including <log error>\r\n");
        printf("<log info> — non-critical information including <log warn>\r\n");
        printf("<log default> — the default system log level (equivalent to <log info>)\r\n");
        printf("<log debug> — debug information including <log info> (may impact system performance)\r\n");
        printf("<log trace> — system traces including <log debug> (may impact system performance)\r\n");
    }
    return false;
}

void cli_command_log(PipeSide* pipe, FuriString* args, void* context) {
    UNUSED(context);
    FuriLogLevel previous_level = furi_log_get_level();
    bool restore_log_level = false;

    if(furi_string_size(args) > 0) {
        if(!cli_command_log_level_set_from_string(args)) {
            return;
        }
        restore_log_level = true;
    }

    const char* current_level;
    furi_log_level_to_string(furi_log_get_level(), &current_level);
    printf("Current log level: %s\r\n", current_level);

    FuriLogHandler log_handler = {
        .callback = cli_command_log_tx_callback,
        .context = pipe,
    };

    furi_log_add_handler(log_handler);

    printf("Use <log ?> to list available log levels\r\n");
    printf("Press CTRL+C to stop...\r\n");
    while(!cli_is_pipe_broken_or_is_etx_next_char(pipe)) {
        furi_delay_ms(100);
    }

    furi_log_remove_handler(log_handler);

    if(restore_log_level) {
        // There will be strange behaviour if log level is set from settings while log command is running
        furi_log_set_level(previous_level);
    }
}

void cli_command_top(PipeSide* pipe, FuriString* args, void* context) {
    UNUSED(context);

    int interval = 1000;
    args_read_int_and_trim(args, &interval);

    printf(ANSI_ERASE_DISPLAY(ANSI_ERASE_ENTIRE)); // Clear display

    FuriThreadList* thread_list = furi_thread_list_alloc();
    while(!cli_is_pipe_broken_or_is_etx_next_char(pipe)) {
        uint32_t tick = furi_get_tick();
        furi_thread_enumerate(thread_list);

        if(interval) printf(ANSI_CURSOR_POS("1", "1"));

        uint32_t uptime = tick / furi_kernel_get_tick_frequency();
        printf(
            "Threads: %zu, ISR Time: %0.2f%%, Uptime: %luh%lum%lus" ANSI_ERASE_LINE(ANSI_ERASE_FROM_CURSOR_TO_END) "\r\n",
            furi_thread_list_size(thread_list),
            (double)furi_thread_list_get_isr_time(thread_list),
            uptime / 60 / 60,
            uptime / 60 % 60,
            uptime % 60);

        printf(
            "Heap: total %zu, free %zu, minimum %zu, max block %zu" ANSI_ERASE_LINE(ANSI_ERASE_FROM_CURSOR_TO_END) "\r\n" ANSI_ERASE_LINE(
                ANSI_ERASE_FROM_CURSOR_TO_END) "\r\n",
            memmgr_get_total_heap(),
            memmgr_get_free_heap(),
            memmgr_get_minimum_free_heap(),
            memmgr_heap_get_max_free_block());

        printf(
            "%-25s %-20s %-10s %5s %12s %6s %10s %7s %5s" ANSI_ERASE_LINE(ANSI_ERASE_FROM_CURSOR_TO_END) "\r\n",
            "AppID",
            "Name",
            "State",
            "Prio",
            "Stack start",
            "Stack",
            "Stack Min",
            "Heap",
            "%CPU");

        for(size_t i = 0; i < furi_thread_list_size(thread_list); i++) {
            const FuriThreadListItem* item = furi_thread_list_get_at(thread_list, i);
            printf(
                "%-25s %-20s %-10s %5d   0x%08lx %6lu %10lu %7zu %5.1f" ANSI_ERASE_LINE(ANSI_ERASE_FROM_CURSOR_TO_END) "\r\n",
                item->app_id,
                item->name,
                item->state,
                item->priority,
                item->stack_address,
                item->stack_size,
                item->stack_min_free,
                item->heap,
                (double)item->cpu);
        }

        printf(ANSI_ERASE_DISPLAY(ANSI_ERASE_FROM_CURSOR_TO_END));
        stdio_flush();

        if(interval > 0) {
            furi_delay_ms(interval);
        } else {
            break;
        }
    }
    furi_thread_list_free(thread_list);
}

void cli_command_free(PipeSide* pipe, FuriString* args, void* context) {
    UNUSED(pipe);
    UNUSED(args);
    UNUSED(context);

    printf("Free heap size: %zu\r\n", memmgr_get_free_heap());
    printf("Total heap size: %zu\r\n", memmgr_get_total_heap());
    printf("Minimum heap size: %zu\r\n", memmgr_get_minimum_free_heap());
    printf("Maximum heap block: %zu\r\n", memmgr_heap_get_max_free_block());

    printf("Pool free: %zu\r\n", memmgr_pool_get_free());
    printf("Maximum pool block: %zu\r\n", memmgr_pool_get_max_block());
}

void cli_command_free_blocks(PipeSide* pipe, FuriString* args, void* context) {
    UNUSED(pipe);
    UNUSED(args);
    UNUSED(context);

    memmgr_heap_printf_free_blocks();
}

static void cli_command_expander_ext_help(PipeSide* pipe, FuriString* args, void* context) {
    UNUSED(pipe);
    UNUSED(args);
    UNUSED(context);
    printf(
        "Usage:  <GPIO_OUT_NUMBER> <VALUE>\r\n"
        "Where <GPIO_OUT_NUMBER> is:\r\n"
        "\tUSB2.0_SEL \t\t0 \r\n"
        "\tHUB_PWR_EN \t\t1\r\n"
        "\tTYPE-A_UP_SW_EN \t2 \r\n"
        "\tVCC5V0_DEVICE_S0_EN \t3 \r\n"
        "\tVCC5V0_SYS_S5_EN \t4 \r\n"
        "\tGPIO_5V0_EN \t\t5 \r\n"
        "\tGPIO_3V3_EN \t\t6 \r\n"
        "\tEXPANDER_P17 \t\t7 \r\n"
        "\tnMUX_EN \t\t8 \r\n"
        "Where <VALUE> is:\r\n"
        "\tSet output low \t\t0 \r\n"
        "\tSet output high \t1\r\n");
}

static OutputExpMain cli_command_expander_ext_set(OutputExpMain expander_gpio_out_read, OutputExpMain expander_gpio_out, int expander_gpio_out_value) {
    if(expander_gpio_out_value == 1) {
        expander_gpio_out_read |= expander_gpio_out;
    } else {
        expander_gpio_out_read &= ~expander_gpio_out;
    }
    return expander_gpio_out_read;
}

void cli_command_expander_ext(PipeSide* pipe, FuriString* args, void* context) {
    UNUSED(pipe);
    UNUSED(context);

    if(furi_string_size(args) < 2) {
        cli_command_expander_ext_help(pipe, args, context);
        return;
    }

    int expander_gpio_out_number = 0;
    if(!args_read_int_and_trim(args, &expander_gpio_out_number)) {
        cli_command_expander_ext_help(pipe, args, context);
        return;
    }
    if(expander_gpio_out_number < 0 || expander_gpio_out_number > 8) {
        cli_command_expander_ext_help(pipe, args, context);
        return;
    }

    int expander_gpio_out_value = 0;
    if(!args_read_int_and_trim(args, &expander_gpio_out_value)) {
        cli_command_expander_ext_help(pipe, args, context);
        return;
    }
    if(expander_gpio_out_value != 0 && expander_gpio_out_value != 1) {
        cli_command_expander_ext_help(pipe, args, context);
        return;
    }

    printf("Setting expander GPIO out %d to %d\r\n", expander_gpio_out_number, expander_gpio_out_value);

    OutputExpMain output = furi_bsp_expander_main_read_output();

    switch(expander_gpio_out_number) {
    case 0:
        output = cli_command_expander_ext_set(output, OutputExpMainUsb20Sel, expander_gpio_out_value);
        break;
    case 1:
        output = cli_command_expander_ext_set(output, OutputExpMainHubPwrEn, expander_gpio_out_value);
        break;
    case 2:
        output = cli_command_expander_ext_set(output, OutputExpMainTypeAUpSwEn, expander_gpio_out_value);
        break;
    case 3:
        output = cli_command_expander_ext_set(output, OutputExpMainVcc5v0DevS0En, expander_gpio_out_value);
        break;
    case 4:
        output = cli_command_expander_ext_set(output, OutputExpMainVcc5v0SysS5En, expander_gpio_out_value);
        break;
    case 5:
        output = cli_command_expander_ext_set(output, OutputExpMainGpio5v0En, expander_gpio_out_value);
        break;
    case 6:
        output = cli_command_expander_ext_set(output, OutputExpMainGpio3v3En, expander_gpio_out_value);
        break;
    case 7:
        output = cli_command_expander_ext_set(output, OutputExpMainMaskromEn, expander_gpio_out_value);
        break;
    case 8:
        output = cli_command_expander_ext_set(output, OutputExpMainNMuxEn, expander_gpio_out_value);
        break;
    }

    furi_bsp_expander_main_write_output(output);
}

FuriHalClockSource cli_clock_sources[] = {
    FuriHalClockSourceNone,
    FuriHalClockSourcePllSys,
    FuriHalClockSourcePllUsb,
    FuriHalClockSourcePllUsbPrimaryRefOpcg,
    FuriHalClockSourceRosc,
    FuriHalClockSourceXosc,
    FuriHalClockSourceLposc,
    FuriHalClockSourceSys,
    FuriHalClockSourceUsb,
    FuriHalClockSourceAdc,
    FuriHalClockSourceRef,
    FuriHalClockSourcePeri,
    FuriHalClockSourceHstx,
    FuriHalClockSourceOtp2fc,
    FuriHalClockSourceMax,
};

static void cli_command_clock_out_help(PipeSide* pipe, FuriString* args, void* context) {
    UNUSED(pipe);
    UNUSED(args);
    UNUSED(context);
    printf(
        "Usage: Outputting clock to GPIO13 with divider <CLOCK_SOURCE> <DIV>\r\n"
        "Where <CLOCK_SOURCE> is:\r\n"
        "\tNone \t\t\t0\r\n"
        "\tPllSys \t\t\t1\r\n"
        "\tPllUsb \t\t\t2\r\n"
        "\tPllUsbPrimaryRefOpcg \t3\r\n"
        "\tRosc \t\t\t4\r\n"
        "\tXosc \t\t\t5\r\n"
        "\tLposc \t\t\t6\r\n"
        "\tSys \t\t\t7\r\n"
        "\tUsb \t\t\t8\r\n"
        "\tAdc \t\t\t9\r\n"
        "\tRef \t\t\t10\r\n"
        "\tPeri \t\t\t11\r\n"
        "\tHstx \t\t\t12\r\n"
        "\tOtp2fc \t\t\t13\r\n");
    printf(
        "Where <DIV> is: a divider for the clock, for example 1, 2, 4, 8, \r\n"
        "\tetc. The output frequency will be CLOCK_SOURCE_FREQ / DIV\r\n");
}

void cli_command_clock_out(PipeSide* pipe, FuriString* args, void* context) {
    UNUSED(pipe);
    UNUSED(context);

    if(furi_string_size(args) < 1) {
        cli_command_clock_out_help(pipe, args, context);
        return;
    }

    int source = 0;
    int div = 0;
    if(!args_read_int_and_trim(args, &source)) {
        cli_command_clock_out_help(pipe, args, context);
        return;
    }
    if(source < 0 || source >= sizeof(cli_clock_sources) / sizeof(FuriHalClockSource)) {
        cli_command_clock_out_help(pipe, args, context);
        return;
    }

    if(furi_string_size(args) < 1 && cli_clock_sources[source] != FuriHalClockSourceNone) {
        cli_command_clock_out_help(pipe, args, context);
        return;
    }

    if(cli_clock_sources[source] != FuriHalClockSourceNone) {
        if(!args_read_int_and_trim(args, &div)) {
            cli_command_clock_out_help(pipe, args, context);
            return;
        }
        if(div < 0) {
            cli_command_clock_out_help(pipe, args, context);
            return;
        }
        printf("Outputting clock %d to GPIO13 with divider %d\r\n", source, div);
    } else {
        printf("Disabling clock output to GPIO13\r\n");
    }

    furi_hal_clock_out_to_gpio13(cli_clock_sources[source], (float)div);
}

static void cli_command_otp_help(void) {
    printf("Usage:\r\n");
    printf("otp program <OTP1/OTP2/OTP3> <data>\r\n");
    printf("otp dump <OTP1/OTP2/OTP3>\r\n");
    printf("The blocks, decoded, are in device_info. Blocks are built by scripts/otp.py.\r\n");
}

static bool cli_command_otp_read_block(FuriString* args, FuriString* word, FuriHalOtpBlock* block) {
    static const char* const names[] = {[FuriHalOtpBlock1] = "OTP1", [FuriHalOtpBlock2] = "OTP2", [FuriHalOtpBlock3] = "OTP3"};
    if(args_read_string_and_trim(args, word)) {
        for(FuriHalOtpBlock b = FuriHalOtpBlock1; b <= FuriHalOtpBlockLast; b++) {
            if(furi_string_cmpi_str(word, names[b]) == 0) {
                *block = b;
                return true;
            }
        }
    }
    cli_command_otp_help();
    return false;
}

static void cli_command_otp_dump(FuriString* args) {
    FuriString* word = furi_string_alloc();
    FuriHalOtpBlock block;
    uint8_t data[FURI_HAL_OTP_BLOCK_MAX_SIZE];
    if(cli_command_otp_read_block(args, word, &block)) {
        const size_t size = furi_hal_otp_block_size(block);
        if(furi_hal_otp_block_dump(block, data, size)) {
            for(size_t i = 0; i < size; i++) {
                printf("%02x", data[i]);
            }
            printf("\r\n");
        } else {
            printf("Read error\r\n");
        }
    }
    furi_string_free(word);
}

static void cli_command_otp_program(PipeSide* pipe, FuriString* args) {
    FuriString* word = furi_string_alloc();
    FuriHalOtpBlock block;
    uint8_t data[FURI_HAL_OTP_BLOCK_MAX_SIZE];

    do {
        if(!cli_command_otp_read_block(args, word, &block)) break;
        const size_t size = furi_hal_otp_block_size(block);
        if(!args_read_string_and_trim(args, word) || furi_string_size(word) != size * 2) {
            printf("Error: OTP%u is %u bytes, %u hex chars\r\n", block, size, size * 2);
            break;
        }
        const char* hex = furi_string_get_cstr(word);
        bool hex_ok = true;
        for(size_t i = 0; i < size && hex_ok; i++) {
            hex_ok = args_char_to_hex(hex[i * 2], hex[i * 2 + 1], &data[i]);
        }
        if(!hex_ok) {
            printf("Error: not hex\r\n");
            break;
        }

        FuriHalOtpHeader header;
        memcpy(&header, data, sizeof(header));
        printf("OTP header: magic=0x%08lX, index=%u, version=%u\r\n", header.magic, header.index, header.version);
        printf("Warning! This operation is irreversible! Are you sure? y/n\r\n");
        while(true) {
            char answer;
            if(pipe_receive(pipe, &answer, sizeof(answer)) != sizeof(answer)) break;
            if(answer == 'n' || answer == 'N' || answer == CliKeyETX) {
                printf("Cancelled\r\n");
                break;
            } else if(answer == 'y' || answer == 'Y') {
                printf("Programming OTP...\r\n");
                FuriHalOtpError error = furi_hal_otp_block_program(block, data, size);
                if(error == FuriHalOtpErrorNone) {
                    if(block != FuriHalOtpBlock1) {
                        printf("Done\r\n");
                    } else if(furi_hal_otp_bootsel_led_supported()) {
                        printf("Done: block 1, the USB white label and the BOOTSEL LED\r\n");
                    } else {
                        printf("Done: block 1 and the USB white label\r\n");
                    }
                } else {
                    printf("Programming error: %s\r\n", furi_hal_otp_error_to_string(error));
                }
                break;
            }
        }
    } while(0);

    furi_string_free(word);
}

void cli_command_otp(PipeSide* pipe, FuriString* args, void* context) {
    UNUSED(context);
    FuriString* action = furi_string_alloc();

    if(!args_read_string_and_trim(args, action)) {
        cli_command_otp_help();
    } else if(furi_string_cmp(action, "dump") == 0) {
        cli_command_otp_dump(args);
    } else if(furi_string_cmp(action, "program") == 0) {
        cli_command_otp_program(pipe, args);
    } else {
        cli_command_otp_help();
    }

    furi_string_free(action);
}

void cli_command_flipctl_autostart(PipeSide* pipe, FuriString* args, void* context) {
    UNUSED(pipe);
    UNUSED(context);
    bool enabled;
    bool success;
    if(furi_string_empty(args)) {
        success = host_get_cpu_app_autostart(&enabled);
    } else if(furi_string_cmp(args, "on") == 0 || furi_string_cmp(args, "off") == 0) {
        enabled = furi_string_cmp(args, "on") == 0;
        success = host_set_cpu_app_autostart(enabled);
    } else {
        printf("Usage: flipctl_autostart [on|off]\r\n");
        return;
    }

    if(success) {
        printf("FlipCtl autostart: %s\r\n", enabled ? "on" : "off");
    } else {
        printf("NVM error\r\n");
    }
}

static void cli_command_nvm_help(PipeSide* pipe, FuriString* args, void* context) {
    UNUSED(pipe);
    UNUSED(args);
    UNUSED(context);
    printf(
        "nvm list\r\n"
        "nvm get <type:i|u|b|s> <key>\r\n"
        "nvm wipe\r\n"
        "");
}

static bool cli_command_nvm_parse_args(FuriString* args, char* type, FuriString* key) {
    FuriString* type_str = furi_string_alloc();
    bool result = false;
    do {
        if(!args_read_string_and_trim(args, type_str)) {
            break;
        }
        if(!args_read_string_and_trim(args, key)) {
            break;
        }
        if(furi_string_size(type_str) != 1) {
            break;
        }
        *type = furi_string_get_char(type_str, 0);
        result = true;
    } while(0);
    furi_string_free(type_str);
    return result;
}

static bool cli_command_nvm_list_callback(const char* key, void* context) {
    PipeSide* pipe = context;
    printf("%s\r\n", key);
    return !cli_is_pipe_broken_or_is_etx_next_char(pipe);
}

void cli_command_nvm(PipeSide* pipe, FuriString* args, void* context) {
    FuriString* action = furi_string_alloc();
    do {
        if(!args_read_string_and_trim(args, action)) {
            cli_command_nvm_help(pipe, args, context);
            break;
        }

        if(furi_string_cmp(action, "list") == 0) {
            FuriHalNvmStorage res = furi_hal_nvm_list_keys(cli_command_nvm_list_callback, pipe);
            if(res == FuriHalNvmStorageError) {
                printf("NVM error\r\n");
            }
        } else if(furi_string_cmp(action, "get") == 0) {
            FuriString* key = furi_string_alloc();
            char type;
            if(!cli_command_nvm_parse_args(args, &type, key)) {
                cli_command_nvm_help(pipe, args, context);
                furi_string_free(key);
                break;
            }

            FuriHalNvmStorage res = FuriHalNvmStorageError;
            if(type == 'i') {
                int32_t value;
                res = furi_hal_nvm_get_int32(furi_string_get_cstr(key), &value);
                if(res == FuriHalNvmStorageOK) printf("%s: %ld\r\n", furi_string_get_cstr(key), value);
            } else if(type == 'u') {
                uint32_t value;
                res = furi_hal_nvm_get_uint32(furi_string_get_cstr(key), &value);
                if(res == FuriHalNvmStorageOK) printf("%s: %lu\r\n", furi_string_get_cstr(key), value);
            } else if(type == 'b') {
                bool value;
                res = furi_hal_nvm_get_bool(furi_string_get_cstr(key), &value);
                if(res == FuriHalNvmStorageOK) printf("%s: %s\r\n", furi_string_get_cstr(key), value ? "true" : "false");
            } else if(type == 's') {
                FuriString* value = furi_string_alloc();
                res = furi_hal_nvm_get_str(furi_string_get_cstr(key), value);
                if(res == FuriHalNvmStorageOK) printf("%s: %s\r\n", furi_string_get_cstr(key), furi_string_get_cstr(value));
                furi_string_free(value);
            } else {
                cli_command_nvm_help(pipe, args, context);
                furi_string_free(key);
                break;
            }

            if(res == FuriHalNvmStorageItemNotFound) {
                printf("Key %s is missing\r\n", furi_string_get_cstr(key));
            } else if(res == FuriHalNvmStorageError) {
                printf("NVM error\r\n");
            }
            furi_string_free(key);
        } else if(furi_string_cmp(action, "wipe") == 0) {
            furi_hal_nvm_wipe();
            printf("Done\r\n");
            break;
        } else {
            cli_command_nvm_help(pipe, args, context);
        }
    } while(0);
    furi_string_free(action);
}

void cli_command_crash(PipeSide* pipe, FuriString* args, void* context) {
    UNUSED(pipe);
    UNUSED(context);
    FuriString* kind = furi_string_alloc();
    if(args_read_string_and_trim(args, kind)) {
        const char* name = furi_string_get_cstr(kind);
        printf("Crashing: %s\r\n", name);
        if(strcmp(name, "check") == 0) {
            furi_check(false);
        } else if(strcmp(name, "message") == 0) {
            furi_crash("crash command");
        } else if(strcmp(name, "assert") == 0) {
            furi_assert(false);
            // A release build compiles furi_assert out
            printf("furi_assert is compiled out, use check\r\n");
        } else if(strcmp(name, "halt") == 0) {
            furi_halt("crash command");
        } else if(strcmp(name, "fault") == 0) {
            // Unmapped private peripheral bus
            *(volatile uint32_t*)0xE0100000u = 1;
        } else if(strcmp(name, "usage") == 0) {
            // Undefined instruction
            __asm volatile("udf #0");
        } else {
            printf("Usage: crash check|message|assert|halt|fault|usage\r\n");
        }
    } else {
        printf("Usage: crash check|message|assert|halt|fault|usage\r\n");
    }
    furi_string_free(kind);
}
