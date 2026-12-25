# usb_v2 — self-hosted USB-C PD / UCSI service

OS-native shell around the `UcsiPpm` core from `lib/usb`. The core stays a pure state machine; this library owns the runtime around it:

- a dedicated worker thread with a `FuriEventLoop`;
- FUSB302 I2C traffic (bus acquire/release included);
- the FUSB302 interrupt, on a GPIO supplied by the caller;
- all state machine timers;
- an ISR-safe UCSI register channel for an external OPM (host CPU behind `i2c_intercom`).

The runtime is fully event-driven, there is no periodic tick. The worker sleeps until a FUSB302 interrupt, a UCSI write or a power-ready notification arrives, or until the next state-machine deadline reported by the core via `ucsi_ppm_next_timeout_ms()` (Type-C debounce, PE protocol timers) expires — a one-shot timer is re-armed to the exact deadline after every piece of activity. With nothing attached the thread does not wake at all, except for the optional lost-IRQ poll safety net (`phy_poll_period_ms`, default 250 ms, 0 to disable).

The integrator provides only product policy (PDO lists, CC mode, UCSI capability flags) and the power path (VBUS source on/off, supply programming) — those depend on the board, not on the PD stack.

## Usage

```c
#include <usb_pd.h>

static bool vbus_source_prepare(void* ctx) {
    Power* power = ctx;
    return power_bq2579x_set_otg_params(power, 5000, 1500);
}

static bool vbus_source_set(void* ctx, bool enable) {
    Power* power = ctx;
    return power_bq2579x_otg_enable(power, enable);
}

static bool vbus_discharge_set(void* ctx, bool enable) {
    Power* power = ctx;
    return power_bq2579x_vbus_pulldown_enable(power, enable);
}

static bool vbus_read_mv(void* ctx, uint16_t* mv) {
    Power* power = ctx;
    return power_bq2579x_get_vbus_mv(power, mv);
}

static bool power_supply_set(void* ctx, uint16_t mv, uint16_t ma) {
    Power* power = ctx;
    return power_bq2579x_set_otg_params(power, mv, ma);
}

static void ucsi_alert(void* ctx) {
    // Raise the intercom interrupt line so the host reads CCI.
}

void example(void) {
    UsbPdConfig config;
    usb_pd_config_init_default(&config);

    config.callback_context = furi_record_open(RECORD_POWER);
    config.vbus_source_set = vbus_source_set;
    // Optional: the slow part of a switch-on, before the last look at VBUS.
    config.vbus_source_prepare = vbus_source_prepare;
    // Optional: bleeds VBUS to vSafe0V after OTG goes off in a PR_Swap.
    // bq25792's internal 6 kOhm pull-down does for partners without a bleed.
    config.vbus_discharge_set = vbus_discharge_set;
    // Optional: vSafe0V by the ADC at 0.8 V, not the comparator's 0.42 V step;
    // the age is the ADC's round over its channels.
    config.vbus_read_mv = vbus_read_mv;
    config.vbus_read_age_ms = 50;
    config.power_supply_set = power_supply_set;
    config.ucsi_alert = ucsi_alert;

    config.source_caps.pdos[0] = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    config.source_caps.pdos[1] = ucsi_ppm_pdo_fixed_source(9000, 3000, true, false, true, true);
    config.source_caps.count = 2;

    // Who the PD identity says we are; the same VID/PID as the USB device.
    config.identity.vid = FURI_HAL_USB_VID;
    config.identity.pid = FURI_HAL_USB_PID;
    config.identity.hw_version = (uint8_t)furi_hal_version_get_hw_version();
    config.identity.fw_version = 1;

    UsbPd* pd = usb_pd_alloc(&config);
    // Subscribe to usb_pd_get_pubsub(pd) here, before the first event.
    furi_check(usb_pd_start(pd)); // starts the thread, brings up FUSB302
}
```

## OPM (UCSI-over-intercom) glue

The register file image lives in RAM for the life of the instance, so a transport whose reader runs in an ISR serves host reads straight from it; writes go through `usb_pd_ucsi_write`, ISR-safe and non-blocking, in any chunks:

```c
// The intercom's I2C slave ISR reads the image directly (i2c_negotiator):
i2c_register_add_region(0x0500, USB_PD_UCSI_REGFILE_SIZE, usb_pd_ucsi_image(pd), write_cb, pd);

// Host writes MESSAGE_OUT and CONTROL in any chunks, byte by byte included:
usb_pd_ucsi_write(pd, offset, length, data);

// A transport that copies instead:
usb_pd_ucsi_read(pd, USB_PD_UCSI_OFFSET_CCI, USB_PD_UCSI_SIZE_CCI, buf);
```

The image is updated under `ucsi_lock` / `ucsi_unlock` from the config: the worker refreshes the PPM-owned fields and `usb_pd_ucsi_write` stores the OPM's bytes with it held. Give the lock that masks the reader when the reader runs above FURI_CRITICAL (the intercom's slave ISR does: `i2c_registers_lock`), and leave it NULL for FURI_CRITICAL otherwise. The lock is taken from ISR context too, so it must be ISR-safe.

Both directions share one 528-byte image of the register file (plain memory, no queue — nothing to overflow), split by field ownership: the worker refreshes the PPM-owned fields (VERSION, CCI, MESSAGE_IN) from the core, and the OPM writes the OPM-owned ones (CONTROL, MESSAGE_OUT). The two sets never overlap, so a read is a single memcpy over the whole space and MESSAGE_OUT reads back exactly what the host wrote. Writes outside CONTROL / MESSAGE_OUT are rejected, matching UCSI.

The command is dispatched only when the **last byte of CONTROL** (offset 15) is written: that write is the UCSI doorbell, and it is the only one that wakes the worker. Writing the opcode byte first therefore does not trigger a half-written command. `ucsi_alert` fires after the image refresh, so CCI is always coherent by the time the host reacts.

## Notes

- Do not run together with another FUSB302 user (the legacy `pd` service in `applications/services/pd`) — they will race on the chip registers, and the BSP allows only one attached FUSB302 callback at a time.
- `irq_gpio` is the FUSB302 INT_N line, taken directly rather than through the main expander: no I2C round trip to find out who interrupted, and no dependency on the expander's own interrupt configuration. It is claimed on start and released on `usb_pd_free()`, so alloc/free cycles are symmetric.
- `source_supply_settle_ms` is how long the source rail takes to settle after `power_supply_set` returns; PS_RDY goes no earlier.
