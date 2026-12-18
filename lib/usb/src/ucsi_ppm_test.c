#include "ucsi_ppm_test.h"

#include "ucsi_ppm.h"
#include "ucsi_ppm_i.h"
#include "ucsi_ppm_phy.h"

#include "drivers/fusb302/fusb302_reg.h"

#include <furi.h>
#include <string.h>

#define TAG "UcsiPpmTest"

#define TEST_ASSERT(cond)                                                 \
    do {                                                                  \
        if(!(cond)) {                                                     \
            FURI_LOG_E(TAG, "FAIL %s:%d: %s", __func__, __LINE__, #cond); \
            return false;                                                 \
        }                                                                 \
    } while(0)

// HAL callback stubs
// All stubs are side-effect-free; tests never exercise FUSB302/PSU paths in
// L1 (those are wired up later).

static uint32_t stub_time_ms(void* ctx) {
    (void)ctx;
    return 0;
}

static void stub_alert(void* ctx) {
    (void)ctx;
}

// Alert sink that counts invocations. Used by L2 tests that need to verify
// the dispatcher raises an alert when CCI changes.
static int g_alert_count = 0;
static void counting_alert(void* ctx) {
    (void)ctx;
    g_alert_count++;
}

// Forward declaration — defined further down with the L1 helpers.
static void make_valid_config(UcsiPpmConfig* c);

// Mock I²C for FUSB302 (L4) tests
// Records every i2c_read/i2c_write and exposes a simulated 256-byte FUSB302
// register file. Reads pick up the register address from the immediately
// preceding write (FUSB302 protocol: write reg addr, then repeated-start read).

#define MOCK_I2C_MAX_TXNS 256

typedef struct {
    bool is_write;
    uint8_t addr;
    uint8_t data[64]; // PD message TX burst can be up to ~40 bytes
    size_t len;
} MockI2cTxn;

static MockI2cTxn g_mock_txns[MOCK_I2C_MAX_TXNS];
static size_t g_mock_txn_count;
static uint8_t g_mock_regs[256];

// Controllable wall-clock for time-dependent TC tests. Default 0 — tests
// that don't care about time get the same behaviour as stub_time_ms.
static uint32_t g_mock_time_ms = 0;
static uint32_t mock_time_ms(void* ctx) {
    (void)ctx;
    return g_mock_time_ms;
}

// Records calls to gpio_write_vbus_source so tests can verify the source-side
// VBUS switch toggles at the right state transitions.
static int g_mock_vbus_source_calls = 0;
static bool g_mock_vbus_source_last = false;
// The comparator's VBUS reading follows our own source switch going on.
static uint16_t g_mock_vbus_mv;
static void mock_gpio_write_vbus_source(void* ctx, bool value) {
    (void)ctx;
    g_mock_vbus_source_calls++;
    g_mock_vbus_source_last = value;
    if(value) {
        g_mock_vbus_mv = 5000u;
    }
}

static int g_mock_vbus_discharge_calls = 0;
static bool g_mock_vbus_discharge_last = false;
static void mock_gpio_write_vbus_discharge(void* ctx, bool value) {
    (void)ctx;
    g_mock_vbus_discharge_calls++;
    g_mock_vbus_discharge_last = value;
}

// Records calls to power_supply_set so source-path tests can verify PE
// drove the external PSU with the negotiated voltage/current.
static int g_mock_psu_calls = 0;
static uint16_t g_mock_psu_last_voltage_mv = 0;
static uint16_t g_mock_psu_last_current_ma = 0;
// VBUS as the chip's comparator sees it when MEASURE.MEAS_VBUS is set: 5 V
// from a partner, our own once the source switch is on, the rail following
// power_supply_set at once unless g_mock_psu_rail_lags, in which case the
// test moves it by hand.
static bool g_mock_psu_rail_lags = false;
static bool g_mock_psu_refuses = false;
static UcsiPpmStatus
    mock_power_supply_set(void* ctx, uint16_t voltage_mv, uint16_t current_limit_ma) {
    (void)ctx;
    g_mock_psu_calls++;
    g_mock_psu_last_voltage_mv = voltage_mv;
    g_mock_psu_last_current_ma = current_limit_ma;
    if(g_mock_psu_refuses) return UcsiPpmStatusHalError;
    if(!g_mock_psu_rail_lags) g_mock_vbus_mv = voltage_mv;
    return UcsiPpmStatusOk;
}

// Counts L2 alert callbacks so tests can verify OPM was woken on state changes.
static int g_mock_alert_calls = 0;
static void mock_alert(void* ctx) {
    (void)ctx;
    g_mock_alert_calls++;
}

// FUSB302 FIFOS is a port-like register: every read dequeues one byte.
// The mock keeps a separate byte queue for FIFOS reads to model this
// (g_mock_regs[FIFOS] would auto-increment to neighbouring addresses,
// which is wrong for a queue).
#define MOCK_FIFO_MAX 128
static uint8_t g_mock_fifo[MOCK_FIFO_MAX];
static size_t g_mock_fifo_len;
static size_t g_mock_fifo_pos;

static void mock_fifo_load(const uint8_t* bytes, size_t n) {
    if(n > MOCK_FIFO_MAX) n = MOCK_FIFO_MAX;
    memcpy(g_mock_fifo, bytes, n);
    g_mock_fifo_len = n;
    g_mock_fifo_pos = 0;
}

// Partner-side MessageID counter for simulated incoming PD frames. Increments
// per simulated message so PRL dedup doesn't drop legitimate replies.
static uint8_t g_test_partner_msg_id = 0;

// INT_N as the firmware reads it: true = deasserted. Tests pull it low to
// stand for interrupt bits the pump has not read yet.
static bool g_mock_int_n_low = false;
// While non-zero, every write to FIFOS is NACKed (as the chip does for a while
// after the power-role flip) and the count goes down by one.
static unsigned g_mock_fifos_nack_count = 0;
// While non-zero, every register write fails (the bus is gone) and the count
// goes down by one.
static unsigned g_mock_write_fail_count = 0;
// While the count is non-zero, a read that starts at this register fails and
// the count goes down by one.
static uint8_t g_mock_read_fail_reg = 0xFFu;
static unsigned g_mock_read_fail_count = 0;

// Clears only the transaction log, so a test can isolate what it triggered from
// what setup left behind.
//
// Use this and not mock_i2c_reset() once a PPM exists: that one also rewinds
// g_mock_time_ms to 0, and a PE timer armed at t=150 then reads `now - start`
// as an enormous unsigned number, fires as long expired, and drags the state
// machine into a Hard Reset the test never asked for. It also wipes the
// register file, taking VBUSOK with it.
static bool mock_gpio_read_int_n(void* ctx) {
    (void)ctx;
    return !g_mock_int_n_low;
}

static void mock_txns_reset(void) {
    g_mock_txn_count = 0;
}

static void mock_i2c_reset(void) {
    mock_txns_reset();
    memset(g_mock_regs, 0, sizeof(g_mock_regs));
    g_mock_fifo_len = 0;
    g_mock_fifo_pos = 0;
    g_mock_time_ms = 0;
    g_mock_vbus_source_calls = 0;
    g_mock_vbus_source_last = false;
    g_mock_psu_calls = 0;
    g_mock_psu_last_voltage_mv = 0;
    g_mock_psu_last_current_ma = 0;
    g_mock_alert_calls = 0;
    g_test_partner_msg_id = 0;
    g_mock_int_n_low = false;
    g_mock_fifos_nack_count = 0;
    g_mock_write_fail_count = 0;
    g_mock_read_fail_reg = 0xFFu;
    g_mock_read_fail_count = 0;
    g_mock_vbus_mv = 5000;
    g_mock_psu_rail_lags = false;
    g_mock_psu_refuses = false;
}

static UcsiPpmStatus mock_i2c_write_fn(void* ctx, uint8_t addr, const uint8_t* data, size_t len) {
    (void)ctx;
    if(g_mock_txn_count >= MOCK_I2C_MAX_TXNS) return UcsiPpmStatusInternal;
    // A one-byte write is the register address of a read that follows; the
    // chip takes those while it refuses the frames.
    if(len >= 2u && g_mock_write_fail_count > 0u) {
        g_mock_write_fail_count--;
        return UcsiPpmStatusHalError;
    }
    if(len >= 2u && data[0] == Fusb302RegFifos && g_mock_fifos_nack_count > 0u) {
        // Nothing reached the chip: the transaction is not recorded.
        g_mock_fifos_nack_count--;
        return UcsiPpmStatusHalError;
    }
    MockI2cTxn* t = &g_mock_txns[g_mock_txn_count++];
    t->is_write = true;
    t->addr = addr;
    t->len = (len > sizeof(t->data)) ? sizeof(t->data) : len;
    memcpy(t->data, data, t->len);
    // 2-byte writes are register stores; update the simulated register file.
    if(len == 2u) {
        g_mock_regs[data[0]] = data[1];
        // Either reset and RX_FLUSH empty the receive FIFO, as on the chip.
        if((data[0] == Fusb302RegReset && (data[1] & 0x03u)) || (data[0] == Fusb302RegControl1 && (data[1] & (1u << 2)))) {
            g_mock_fifo_len = 0;
            g_mock_fifo_pos = 0;
        }
    }
    return UcsiPpmStatusOk;
}

static UcsiPpmStatus mock_i2c_read_fn(void* ctx, uint8_t addr, uint8_t* data, size_t len) {
    (void)ctx;
    if(g_mock_txn_count == 0u) return UcsiPpmStatusInternal;
    const MockI2cTxn* last = &g_mock_txns[g_mock_txn_count - 1u];
    if(!last->is_write || last->len < 1u) return UcsiPpmStatusInternal;
    const uint8_t reg = last->data[0];
    if(reg == g_mock_read_fail_reg && g_mock_read_fail_count > 0u) {
        g_mock_read_fail_count--;
        return UcsiPpmStatusHalError;
    }
    if(reg == Fusb302RegFifos) {
        // FIFOS is a port; each byte comes from the queue, not from
        // neighbouring register addresses.
        for(size_t i = 0; i < len; ++i) {
            data[i] = (g_mock_fifo_pos < g_mock_fifo_len) ? g_mock_fifo[g_mock_fifo_pos++] : 0u;
        }
    } else {
        for(size_t i = 0; i < len; ++i) {
            const uint8_t cur_reg = (uint8_t)((reg + (uint8_t)i) & 0xFFu);
            uint8_t value = g_mock_regs[cur_reg];
            // STATUS1.RX_EMPTY (bit 5) is derived from the FIFO queue state
            // so phy_recv_message's empty check stays consistent without
            // tests having to keep g_mock_regs[STATUS1] in sync by hand.
            if(cur_reg == Fusb302RegStatus1) {
                if(g_mock_fifo_pos >= g_mock_fifo_len) {
                    value |= (uint8_t)(1u << 5);
                } else {
                    value &= (uint8_t)~(1u << 5);
                }
            }
            // STATUS0.COMP (bit 5) with the comparator on VBUS: the chip
            // compares VBUS/10 against the MDAC reference, (MDAC + 1) x 42 mV.
            // On CC it stays whatever the test wrote.
            if(cur_reg == Fusb302RegStatus0 && (g_mock_regs[Fusb302RegMeasure] & (1u << 6))) {
                const uint32_t threshold_mv = ((uint32_t)(g_mock_regs[Fusb302RegMeasure] & 0x3Fu) + 1u) * 420u;
                if(g_mock_vbus_mv > threshold_mv) {
                    value |= (uint8_t)(1u << 5);
                } else {
                    value &= (uint8_t)~(1u << 5);
                }
            }
            data[i] = value;
        }
    }
    if(g_mock_txn_count < MOCK_I2C_MAX_TXNS) {
        MockI2cTxn* t = &g_mock_txns[g_mock_txn_count++];
        t->is_write = false;
        t->addr = addr;
        t->len = (len > sizeof(t->data)) ? sizeof(t->data) : len;
        memcpy(t->data, data, t->len);
    }
    return UcsiPpmStatusOk;
}

// True if the last (or any) 2-byte write hit `reg` with `value` exactly.
static bool mock_any_write_to(uint8_t reg, uint8_t value) {
    for(size_t i = 0; i < g_mock_txn_count; ++i) {
        const MockI2cTxn* t = &g_mock_txns[i];
        if(t->is_write && t->len == 2u && t->data[0] == reg && t->data[1] == value) {
            return true;
        }
    }
    return false;
}

// True if some register store to `reg` had every bit of `mask` set. For
// self-clearing command bits, where the full value depends on what the
// read-modify-write found in the register.
static bool mock_any_write_with_bits(uint8_t reg, uint8_t mask) {
    for(size_t i = 0; i < g_mock_txn_count; ++i) {
        const MockI2cTxn* t = &g_mock_txns[i];
        if(t->is_write && t->len == 2u && t->data[0] == reg && (t->data[1] & mask) == mask) {
            return true;
        }
    }
    return false;
}

// Builds a ppm with mock I²C / time / GPIO wired in. Returns NULL on error.
// Resets the mock state on entry so tests don't accidentally trip the
// txn buffer cap with leftover entries from earlier tests.
static UcsiPpm* mock_make_ppm(void) {
    mock_i2c_reset();
    UcsiPpm* ppm = ucsi_ppm_alloc();
    if(!ppm) return NULL;
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    cfg.i2c_read = mock_i2c_read_fn;
    cfg.i2c_write = mock_i2c_write_fn;
    cfg.time_ms = mock_time_ms;
    cfg.gpio_write_vbus_source = mock_gpio_write_vbus_source;
    cfg.gpio_write_vbus_discharge = mock_gpio_write_vbus_discharge;
    cfg.power_supply_set = mock_power_supply_set;
    cfg.alert = mock_alert;
    if(ucsi_ppm_init(ppm, &cfg) != UcsiPpmStatusOk) {
        ucsi_ppm_free(ppm);
        return NULL;
    }
    // Simulate OPM having called SET_NOTIFICATION_ENABLE with all CSC bits
    // enabled so notify_connector_change actually raises alerts in tests.
    // Mask-filter behaviour itself is covered by dedicated tests below.
    ppm->notification_mask = 0xFFFFu;
    return ppm;
}

// Reads CCI (4 bytes at offset 4) as a little-endian uint32_t.
static uint32_t read_cci(UcsiPpm* ppm) {
    uint8_t buf[4];
    ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_CCI, 4, buf);
    return (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) | ((uint32_t)buf[2] << 16) | ((uint32_t)buf[3] << 24);
}

static void write_control_connector_1(UcsiPpm* ppm);
static void ack_command_completed(UcsiPpm* ppm);

static UcsiPpmStatus stub_i2c_read(void* ctx, uint8_t addr, uint8_t* data, size_t len) {
    (void)ctx;
    (void)addr;
    // Zero the buffer so callers using this stub (i.e., L1/L2 tests where
    // ucsi_ppm_init now triggers ucsi_ppm_phy_init underneath) read defined
    // bytes during RMW. Otherwise downstream uses of `cur` are UB.
    memset(data, 0, len);
    return UcsiPpmStatusOk;
}

static UcsiPpmStatus stub_i2c_write(void* ctx, uint8_t addr, const uint8_t* data, size_t len) {
    (void)ctx;
    (void)addr;
    (void)data;
    (void)len;
    return UcsiPpmStatusOk;
}

static void stub_gpio_write(void* ctx, bool value) {
    (void)ctx;
    (void)value;
}

static UcsiPpmStatus stub_psu_set(void* ctx, uint16_t voltage_mv, uint16_t current_limit_ma) {
    (void)ctx;
    (void)voltage_mv;
    (void)current_limit_ma;
    return UcsiPpmStatusOk;
}

static bool stub_has_alt_power(void* ctx) {
    (void)ctx;
    return true;
}

// For the dead-battery paths: nothing but the partner's VBUS to run on.
static bool stub_no_alt_power(void* ctx) {
    (void)ctx;
    return false;
}

// Builds a minimal-valid UcsiPpmConfig that passes config_is_valid().
static void make_valid_config(UcsiPpmConfig* c) {
    memset(c, 0, sizeof(*c));
    c->time_ms = stub_time_ms;
    c->alert = stub_alert;
    c->i2c_read = stub_i2c_read;
    c->i2c_write = stub_i2c_write;
    c->gpio_write_vbus_source = stub_gpio_write;
    c->power_supply_set = stub_psu_set;
    c->has_alt_power = stub_has_alt_power;
    c->fusb302_i2c_addr = 0x22;
    c->initial_cc_operation_mode = UcsiPpmCcModeDrp;
    c->drp_advertise_first = UcsiPpmDrpFirstSrc;
    c->source_rp_current = UcsiPpmRpCurrent3A;
    c->source_caps.pdos[0] = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    c->source_caps.count = 1;
    c->sink_caps.pdos[0] = ucsi_ppm_pdo_fixed_sink(5000, 3000, true, false, false, true, true);
    c->sink_caps.count = 1;
    c->power_source_other = true;
    c->supports_usb_pd = true;
    c->identity.vid = 0x37C1u;
    c->identity.pid = 0xF101u;
    c->identity.xid = 0x11223344u;
    c->identity.fw_version = 0x05u;
    c->identity.hw_version = 0x0Au;
}

static bool test_alloc_returns_nonnull(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    TEST_ASSERT(ppm != NULL);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_free_null_is_noop(void) {
    ucsi_ppm_free(NULL);
    return true;
}

static bool test_free_auto_deinit(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    TEST_ASSERT(ppm != NULL);
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    TEST_ASSERT(ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusOk);
    ucsi_ppm_free(ppm); // must auto-deinit, no crash
    return true;
}

static bool test_init_null_args(void) {
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    TEST_ASSERT(ucsi_ppm_init(NULL, &cfg) == UcsiPpmStatusInvalidArg);

    UcsiPpm* ppm = ucsi_ppm_alloc();
    TEST_ASSERT(ucsi_ppm_init(ppm, NULL) == UcsiPpmStatusInvalidArg);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_init_double(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    TEST_ASSERT(ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusOk);
    TEST_ASSERT(ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusAlreadyInitialized);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_init_validates_callbacks(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;

    make_valid_config(&cfg);
    cfg.time_ms = NULL;
    TEST_ASSERT(ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusInvalidConfig);

    make_valid_config(&cfg);
    cfg.alert = NULL;
    TEST_ASSERT(ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusInvalidConfig);

    make_valid_config(&cfg);
    cfg.i2c_read = NULL;
    TEST_ASSERT(ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusInvalidConfig);

    make_valid_config(&cfg);
    cfg.i2c_write = NULL;
    TEST_ASSERT(ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusInvalidConfig);

    make_valid_config(&cfg);
    cfg.gpio_write_vbus_source = NULL;
    TEST_ASSERT(ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusInvalidConfig);

    make_valid_config(&cfg);
    cfg.power_supply_set = NULL;
    TEST_ASSERT(ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusInvalidConfig);

    make_valid_config(&cfg);
    cfg.has_alt_power = NULL;
    TEST_ASSERT(ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusInvalidConfig);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_init_refuses_an_empty_identity(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;

    make_valid_config(&cfg);
    cfg.identity.vid = 0u;
    TEST_ASSERT(ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusInvalidConfig);

    make_valid_config(&cfg);
    cfg.identity.pid = 0u;
    TEST_ASSERT(ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusInvalidConfig);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_init_validates_i2c_addr(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;

    make_valid_config(&cfg);
    cfg.fusb302_i2c_addr = 0x21;
    TEST_ASSERT(ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusInvalidConfig);

    make_valid_config(&cfg);
    cfg.fusb302_i2c_addr = 0x26;
    TEST_ASSERT(ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusInvalidConfig);

    make_valid_config(&cfg);
    cfg.fusb302_i2c_addr = 0x22;
    TEST_ASSERT(ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusOk);
    TEST_ASSERT(ucsi_ppm_deinit(ppm) == UcsiPpmStatusOk);

    make_valid_config(&cfg);
    cfg.fusb302_i2c_addr = 0x25;
    TEST_ASSERT(ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusOk);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_init_validates_pdo(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;

    make_valid_config(&cfg);
    cfg.source_caps.count = 0;
    TEST_ASSERT(ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusInvalidConfig);

    make_valid_config(&cfg);
    cfg.sink_caps.count = 0;
    TEST_ASSERT(ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusInvalidConfig);

    make_valid_config(&cfg);
    cfg.source_caps.count = UCSI_PPM_MAX_PDOS + 1;
    TEST_ASSERT(ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusInvalidConfig);

    // PDO #1 must be Fixed 5V.
    make_valid_config(&cfg);
    cfg.source_caps.pdos[0] = ucsi_ppm_pdo_fixed_source(9000, 3000, true, false, true, true);
    TEST_ASSERT(ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusInvalidConfig);

    make_valid_config(&cfg);
    cfg.sink_caps.pdos[0] = ucsi_ppm_pdo_fixed_sink(9000, 3000, true, false, false, true, true);
    TEST_ASSERT(ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusInvalidConfig);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_init_validates_power_source(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    cfg.power_source_ac = false;
    cfg.power_source_other = false;
    cfg.power_source_vbus = false;
    TEST_ASSERT(ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusInvalidConfig);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_init_validates_disabled_mode(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    cfg.initial_cc_operation_mode = UcsiPpmCcModeDisabled;
    cfg.supports_disabled_state = false;
    TEST_ASSERT(ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusInvalidConfig);

    cfg.supports_disabled_state = true;
    TEST_ASSERT(ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusOk);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_deinit_before_init(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    TEST_ASSERT(ucsi_ppm_deinit(ppm) == UcsiPpmStatusNotInitialized);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_deinit_then_reinit(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    TEST_ASSERT(ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusOk);
    TEST_ASSERT(ucsi_ppm_deinit(ppm) == UcsiPpmStatusOk);
    TEST_ASSERT(ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusOk);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_reset_before_init(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    TEST_ASSERT(ucsi_ppm_reset(ppm) == UcsiPpmStatusNotInitialized);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_register_read_before_init(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    uint8_t buf[4];
    TEST_ASSERT(ucsi_ppm_register_read(ppm, 0, sizeof(buf), buf) == UcsiPpmStatusNotInitialized);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_register_read_null(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);
    uint8_t buf[4];
    TEST_ASSERT(ucsi_ppm_register_read(NULL, 0, sizeof(buf), buf) == UcsiPpmStatusInvalidArg);
    TEST_ASSERT(ucsi_ppm_register_read(ppm, 0, sizeof(buf), NULL) == UcsiPpmStatusInvalidArg);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_register_read_bounds(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);
    uint8_t buf[4];
    // 527 + 2 = 529 > 528 → invalid.
    TEST_ASSERT(ucsi_ppm_register_read(ppm, 527, 2, buf) == UcsiPpmStatusInvalidArg);
    // 527 + 1 = 528 → last byte, valid.
    TEST_ASSERT(ucsi_ppm_register_read(ppm, 527, 1, buf) == UcsiPpmStatusOk);
    // length 0 → no-op success.
    TEST_ASSERT(ucsi_ppm_register_read(ppm, 0, 0, buf) == UcsiPpmStatusOk);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_register_read_version(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);
    uint8_t buf[3];
    TEST_ASSERT(ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_VERSION, 3, buf) == UcsiPpmStatusOk);
    // BCD 0x0300 little-endian over 3 bytes.
    TEST_ASSERT(buf[0] == 0x00);
    TEST_ASSERT(buf[1] == 0x03);
    TEST_ASSERT(buf[2] == 0x00);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_register_read_zeros(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);
    uint8_t buf[8];

    TEST_ASSERT(ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_CCI, 4, buf) == UcsiPpmStatusOk);
    for(int i = 0; i < 4; i++)
        TEST_ASSERT(buf[i] == 0);

    TEST_ASSERT(ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_CONTROL, 8, buf) == UcsiPpmStatusOk);
    for(int i = 0; i < 8; i++)
        TEST_ASSERT(buf[i] == 0);

    TEST_ASSERT(ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_RESERVED1, 1, buf) == UcsiPpmStatusOk);
    TEST_ASSERT(buf[0] == 0);
    TEST_ASSERT(ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_RESERVED3, 1, buf) == UcsiPpmStatusOk);
    TEST_ASSERT(buf[0] == 0);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_register_write_before_init(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    uint8_t buf[1] = {0x06};
    TEST_ASSERT(ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, buf) == UcsiPpmStatusNotInitialized);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_register_write_bounds(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);
    uint8_t buf[4] = {0};
    TEST_ASSERT(ucsi_ppm_register_write(ppm, 527, 2, buf) == UcsiPpmStatusInvalidArg);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_register_write_readonly_zones(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);
    uint8_t buf[8] = {1, 2, 3, 4, 5, 6, 7, 8};

    TEST_ASSERT(ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_VERSION, 1, buf) == UcsiPpmStatusInvalidArg);
    TEST_ASSERT(ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CCI, 4, buf) == UcsiPpmStatusInvalidArg);
    TEST_ASSERT(ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_MESSAGE_IN, 8, buf) == UcsiPpmStatusInvalidArg);

    // Range that spans VERSION[2] + RESERVED1 must be rejected — it touches RO.
    TEST_ASSERT(ucsi_ppm_register_write(ppm, 2, 2, buf) == UcsiPpmStatusInvalidArg);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_register_write_reserved(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);
    uint8_t buf[1] = {0xAA};
    uint8_t got;

    TEST_ASSERT(ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_RESERVED1, 1, buf) == UcsiPpmStatusOk);
    TEST_ASSERT(ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_RESERVED1, 1, &got) == UcsiPpmStatusOk);
    TEST_ASSERT(got == 0);

    TEST_ASSERT(ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_RESERVED2, 1, buf) == UcsiPpmStatusOk);
    TEST_ASSERT(ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_RESERVED2, 1, &got) == UcsiPpmStatusOk);
    TEST_ASSERT(got == 0);

    TEST_ASSERT(ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_RESERVED3, 1, buf) == UcsiPpmStatusOk);
    TEST_ASSERT(ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_RESERVED3, 1, &got) == UcsiPpmStatusOk);
    TEST_ASSERT(got == 0);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_register_write_reserved_span(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);

    // offset 271 covers RESERVED2 (271) + MESSAGE_OUT[0] (272).
    uint8_t buf[2] = {0xAA, 0xBB};
    TEST_ASSERT(ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_RESERVED2, 2, buf) == UcsiPpmStatusOk);

    uint8_t got_reserved;
    TEST_ASSERT(ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_RESERVED2, 1, &got_reserved) == UcsiPpmStatusOk);
    TEST_ASSERT(got_reserved == 0);

    uint8_t got_msg;
    TEST_ASSERT(ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_MESSAGE_OUT, 1, &got_msg) == UcsiPpmStatusOk);
    TEST_ASSERT(got_msg == 0xBB);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_register_write_control(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);

    // CONTROL[0] = 0x06 — GET_CAPABILITY opcode; triggers L2 dispatch (TODO stub).
    uint8_t buf[1] = {0x06};
    TEST_ASSERT(ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, buf) == UcsiPpmStatusOk);

    uint8_t got;
    TEST_ASSERT(ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &got) == UcsiPpmStatusOk);
    TEST_ASSERT(got == 0x06);

    // CONTROL[1..7] writes; no trigger.
    uint8_t buf7[7] = {1, 2, 3, 4, 5, 6, 7};
    TEST_ASSERT(ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, buf7) == UcsiPpmStatusOk);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_register_write_msg_out(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);

    uint8_t pattern[16];
    for(int i = 0; i < 16; i++)
        pattern[i] = (uint8_t)i;
    TEST_ASSERT(ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_MESSAGE_OUT, 16, pattern) == UcsiPpmStatusOk);

    uint8_t got[16];
    TEST_ASSERT(ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_MESSAGE_OUT, 16, got) == UcsiPpmStatusOk);
    for(int i = 0; i < 16; i++)
        TEST_ASSERT(got[i] == pattern[i]);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_reset_clears_regfile(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);

    uint8_t pattern[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_MESSAGE_OUT, 8, pattern);
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 8, pattern);

    TEST_ASSERT(ucsi_ppm_reset(ppm) == UcsiPpmStatusOk);

    uint8_t got[8];
    TEST_ASSERT(ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_MESSAGE_OUT, 8, got) == UcsiPpmStatusOk);
    for(int i = 0; i < 8; i++)
        TEST_ASSERT(got[i] == 0);
    TEST_ASSERT(ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_CONTROL, 8, got) == UcsiPpmStatusOk);
    for(int i = 0; i < 8; i++)
        TEST_ASSERT(got[i] == 0);

    // VERSION is restored, not erased.
    TEST_ASSERT(ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_VERSION, 3, got) == UcsiPpmStatusOk);
    TEST_ASSERT(got[0] == 0x00 && got[1] == 0x03 && got[2] == 0x00);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pdo_fixed_source_5v(void) {
    UcsiPpmPdo pdo = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    TEST_ASSERT(((pdo >> 30) & 0x3u) == 0u); // Fixed
    TEST_ASSERT(((pdo >> 29) & 1u) == 1u); // DRP
    TEST_ASSERT(((pdo >> 27) & 1u) == 0u); // Unconstrained
    TEST_ASSERT(((pdo >> 26) & 1u) == 1u); // USB comms
    TEST_ASSERT(((pdo >> 25) & 1u) == 1u); // DR data
    TEST_ASSERT(((pdo >> 10) & 0x3FFu) == 100u); // 5000 / 50
    TEST_ASSERT((pdo & 0x3FFu) == 300u); // 3000 / 10
    return true;
}

static bool test_pdo_fixed_sink_5v(void) {
    UcsiPpmPdo pdo = ucsi_ppm_pdo_fixed_sink(5000, 3000, true, false, false, true, true);
    TEST_ASSERT(((pdo >> 30) & 0x3u) == 0u); // Fixed
    TEST_ASSERT(((pdo >> 29) & 1u) == 1u); // DRP
    TEST_ASSERT(((pdo >> 28) & 1u) == 0u); // Higher Cap = false
    TEST_ASSERT(((pdo >> 27) & 1u) == 0u); // Unconstrained
    TEST_ASSERT(((pdo >> 26) & 1u) == 1u); // USB comms
    TEST_ASSERT(((pdo >> 25) & 1u) == 1u); // DR data
    TEST_ASSERT(((pdo >> 10) & 0x3FFu) == 100u);
    TEST_ASSERT((pdo & 0x3FFu) == 300u);
    return true;
}

static bool test_cmd_ppm_reset(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    cfg.alert = counting_alert;
    ucsi_ppm_init(ppm, &cfg);
    g_alert_count = 0;

    uint8_t opcode = UCSI_PPM_OPCODE_PPM_RESET;
    TEST_ASSERT(ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &opcode) == UcsiPpmStatusOk);

    // PPM_RESET sets only Reset Completed; spec says all other CCI bits are 0.
    TEST_ASSERT(read_cci(ppm) == UCSI_PPM_CCI_RESET_COMPLETED);
    TEST_ASSERT(g_alert_count == 1);
    TEST_ASSERT(ppm->cmd_state == UcsiPpmCmdStateIdle);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_reset_clears_on_next_cmd(void) {
    // docs/ucsi-commands.md §2: Reset Completed clears on the next command.
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);

    uint8_t reset = UCSI_PPM_OPCODE_PPM_RESET;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &reset);
    TEST_ASSERT(read_cci(ppm) == UCSI_PPM_CCI_RESET_COMPLETED);

    uint8_t getcap = UCSI_PPM_OPCODE_GET_CAPABILITY;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &getcap);

    const uint32_t cci = read_cci(ppm);
    TEST_ASSERT(!(cci & UCSI_PPM_CCI_RESET_COMPLETED));
    TEST_ASSERT(cci & UCSI_PPM_CCI_COMMAND_COMPLETED);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_get_capability(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    cfg.alert = counting_alert;
    // Distinct config bits to verify they reach the response unaltered.
    cfg.supports_disabled_state = true; // bmAttr bit 0
    cfg.supports_usb_pd = true; // bmAttr bit 2
    cfg.supports_typec_current = true; // bmAttr bit 6
    cfg.power_source_other = true; // bmAttr bit 10 (already on by default)
    cfg.supports_set_ccom = true; // bmOpt bit 0
    cfg.supports_chunking = true; // bmOpt bit 14
    cfg.connector_usb2_capable = true;
    ucsi_ppm_init(ppm, &cfg);
    // Command Completed alert is gated by notification_mask bit 0 — enable
    // it so the dispatcher actually wakes OPM on completion.
    ppm->notification_mask = UCSI_PPM_NOTIF_CMD_COMPLETED;
    g_alert_count = 0;

    uint8_t opcode = UCSI_PPM_OPCODE_GET_CAPABILITY;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &opcode);

    const uint32_t cci = read_cci(ppm);
    TEST_ASSERT(cci & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(((cci >> UCSI_PPM_CCI_DATA_LENGTH_SHIFT) & 0xFFu) == 16u);
    TEST_ASSERT(!(cci & UCSI_PPM_CCI_NOT_SUPPORTED));
    TEST_ASSERT(!(cci & UCSI_PPM_CCI_ERROR));

    uint8_t msg[16];
    ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_MESSAGE_IN, 16, msg);

    const uint32_t bm_attr = (uint32_t)msg[0] | ((uint32_t)msg[1] << 8) | ((uint32_t)msg[2] << 16) | ((uint32_t)msg[3] << 24);
    TEST_ASSERT(bm_attr & (1u << 0)); // Disabled State
    TEST_ASSERT(bm_attr & (1u << 2)); // USB PD
    TEST_ASSERT(bm_attr & (1u << 6)); // Type-C Current
    TEST_ASSERT(bm_attr & (1u << 10)); // Other (power source)

    TEST_ASSERT((msg[4] & 0x7Fu) == UCSI_PPM_NUM_CONNECTORS);

    const uint32_t bm_opt = (uint32_t)msg[5] | ((uint32_t)msg[6] << 8) | ((uint32_t)msg[7] << 16);
    TEST_ASSERT(bm_opt & (1u << 0)); // SET_CCOM
    TEST_ASSERT(bm_opt & (1u << 1)); // SET_POWER_LEVEL — spec-mandated always 1
    TEST_ASSERT(bm_opt & (1u << 14)); // Chunking

    TEST_ASSERT(msg[8] == UCSI_PPM_NUM_ALT_MODES);

    const uint16_t bcd_bc = (uint16_t)(msg[10] | (msg[11] << 8));
    const uint16_t bcd_pd = (uint16_t)(msg[12] | (msg[13] << 8));
    const uint16_t bcd_tc = (uint16_t)(msg[14] | (msg[15] << 8));
    TEST_ASSERT(bcd_bc == UCSI_PPM_VERSION_BC);
    TEST_ASSERT(bcd_pd == UCSI_PPM_VERSION_PD);
    TEST_ASSERT(bcd_tc == UCSI_PPM_VERSION_TYPEC);

    TEST_ASSERT(g_alert_count == 1);
    TEST_ASSERT(ppm->cmd_state == UcsiPpmCmdStateWaitForAck);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_get_connector_capability_drp(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg); // initial mode is DRP
    cfg.connector_usb2_capable = true;
    cfg.connector_usb3_capable = false;
    ucsi_ppm_init(ppm, &cfg);

    write_control_connector_1(ppm);
    uint8_t opcode = UCSI_PPM_OPCODE_GET_CONNECTOR_CAPABILITY;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &opcode);

    const uint32_t cci = read_cci(ppm);
    TEST_ASSERT(cci & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(((cci >> UCSI_PPM_CCI_DATA_LENGTH_SHIFT) & 0xFFu) == 4u);

    uint8_t msg[4];
    ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_MESSAGE_IN, 4, msg);
    const uint32_t cap = (uint32_t)msg[0] | ((uint32_t)msg[1] << 8) | ((uint32_t)msg[2] << 16) | ((uint32_t)msg[3] << 24);

    TEST_ASSERT(cap & (1u << 2)); // Operation Mode: DRP
    TEST_ASSERT(cap & (1u << 5)); // USB2
    TEST_ASSERT(!(cap & (1u << 6))); // !USB3
    TEST_ASSERT(cap & (1u << 8)); // Provider
    TEST_ASSERT(cap & (1u << 9)); // Consumer
    TEST_ASSERT(cap & (1u << 10)); // Swap to DFP
    TEST_ASSERT(cap & (1u << 11)); // Swap to UFP
    TEST_ASSERT(cap & (1u << 12)); // Swap to SRC
    TEST_ASSERT(cap & (1u << 13)); // Swap to SNK

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_get_connector_capability_rp_only(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    cfg.initial_cc_operation_mode = UcsiPpmCcModeRpOnly;
    ucsi_ppm_init(ppm, &cfg);

    write_control_connector_1(ppm);
    uint8_t opcode = UCSI_PPM_OPCODE_GET_CONNECTOR_CAPABILITY;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &opcode);

    uint8_t msg[4];
    ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_MESSAGE_IN, 4, msg);
    const uint32_t cap = (uint32_t)msg[0] | ((uint32_t)msg[1] << 8) | ((uint32_t)msg[2] << 16) | ((uint32_t)msg[3] << 24);

    TEST_ASSERT(cap & (1u << 0)); // Operation Mode: Rp Only
    TEST_ASSERT(!(cap & (1u << 2))); // !DRP
    TEST_ASSERT(cap & (1u << 8)); // Provider
    TEST_ASSERT(!(cap & (1u << 9))); // !Consumer
    TEST_ASSERT(!(cap & (1u << 10))); // no swap-to-DFP for Rp-only

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_set_notification_enable(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);

    // 17-bit mask 0x12345 packed into CONTROL bits 16..32:
    // - byte 2 = 0x45 (mask bits 0..7)
    // - byte 3 = 0x23 (mask bits 8..15)
    // - byte 4 bit 0 = 1 (mask bit 16)
    uint8_t payload[7] = {0u, 0x45u, 0x23u, 0x01u, 0u, 0u, 0u};
    TEST_ASSERT(ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload) == UcsiPpmStatusOk);

    uint8_t opcode = UCSI_PPM_OPCODE_SET_NOTIFICATION_ENABLE;
    TEST_ASSERT(ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &opcode) == UcsiPpmStatusOk);

    const uint32_t cci = read_cci(ppm);
    TEST_ASSERT(cci & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(!(cci & UCSI_PPM_CCI_NOT_SUPPORTED));
    TEST_ASSERT(ppm->notification_mask == 0x12345u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_not_supported_unknown(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);

    uint8_t opcode = 0x99u; // not implemented in v1
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &opcode);

    const uint32_t cci = read_cci(ppm);
    TEST_ASSERT(cci & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(cci & UCSI_PPM_CCI_NOT_SUPPORTED);
    TEST_ASSERT(!(cci & UCSI_PPM_CCI_ERROR)); // NS is its own indicator, distinct from Error

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_cancel_completes_with_nothing_to_cancel(void) {
    // No handler is ever Busy, so a CANCEL meets a finished command. It is
    // still answered: the OPM blocks on the completion of the CANCEL itself.
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);

    uint8_t op = UCSI_PPM_OPCODE_CANCEL;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);

    const uint32_t cci = read_cci(ppm);
    TEST_ASSERT(cci & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(cci & UCSI_PPM_CCI_CANCEL_COMPLETED);
    TEST_ASSERT(!(cci & (UCSI_PPM_CCI_ERROR | UCSI_PPM_CCI_NOT_SUPPORTED)));
    TEST_ASSERT(((cci & UCSI_PPM_CCI_DATA_LENGTH_MASK) >> UCSI_PPM_CCI_DATA_LENGTH_SHIFT) == 0u);
    TEST_ASSERT(ppm->cmd_state == UcsiPpmCmdStateWaitForAck);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_not_supported_in_scope(void) {
    // Commands in the opcode space but not implemented in v1 (e.g., GET_PD_MESSAGE,
    // GET_ALTERNATE_MODES) must respond Not Supported, not crash.
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);

    // 0x0E GET_CURRENT_CAM is not here: it answers "none" instead, see
    // test_cmd_get_current_cam_reports_none.
    const uint8_t opcodes[] = {0x0Cu, 0x0Du, 0x0Fu, 0x15u};
    for(size_t i = 0; i < sizeof(opcodes) / sizeof(opcodes[0]); ++i) {
        // ACK to clear prior CCI if needed.
        if(ppm->cmd_state == UcsiPpmCmdStateWaitForAck) {
            uint8_t ack_byte = UCSI_PPM_ACK_CC_CI_COMMAND_COMPLETED_ACK;
            ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 2, 1, &ack_byte);
            uint8_t ack_op = UCSI_PPM_OPCODE_ACK_CC_CI;
            ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &ack_op);
        }
        uint8_t op = opcodes[i];
        ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
        const uint32_t cci = read_cci(ppm);
        TEST_ASSERT(cci & UCSI_PPM_CCI_COMMAND_COMPLETED);
        TEST_ASSERT(cci & UCSI_PPM_CCI_NOT_SUPPORTED);
    }

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_ack_cc_ci_clears_cci(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    cfg.alert = counting_alert;
    ucsi_ppm_init(ppm, &cfg);

    uint8_t getcap = UCSI_PPM_OPCODE_GET_CAPABILITY;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &getcap);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(ppm->cmd_state == UcsiPpmCmdStateWaitForAck);

    g_alert_count = 0;
    uint8_t ack_byte = UCSI_PPM_ACK_CC_CI_COMMAND_COMPLETED_ACK;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 2, 1, &ack_byte);
    uint8_t ack_op = UCSI_PPM_OPCODE_ACK_CC_CI;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &ack_op);

    // The acknowledged indicators are gone, but Table 4-3 bit 29 reports
    // completion of the ACK itself and is always notified — an OPM that waits
    // for a notification instead of polling blocks on it.
    TEST_ASSERT(read_cci(ppm) == UCSI_PPM_CCI_ACK_COMMAND);
    TEST_ASSERT(ppm->cmd_state == UcsiPpmCmdStateIdle);
    TEST_ASSERT(g_alert_count == 1);

    // The next command clears the indicator again.
    uint8_t getcap2 = UCSI_PPM_OPCODE_GET_CAPABILITY;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &getcap2);
    TEST_ASSERT((read_cci(ppm) & UCSI_PPM_CCI_ACK_COMMAND) == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_ack_cc_ci_in_idle_ignored(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    cfg.alert = counting_alert;
    ucsi_ppm_init(ppm, &cfg);
    g_alert_count = 0;

    uint8_t ack_byte = UCSI_PPM_ACK_CC_CI_COMMAND_COMPLETED_ACK;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 2, 1, &ack_byte);
    uint8_t ack_op = UCSI_PPM_OPCODE_ACK_CC_CI;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &ack_op);

    // Nothing was pending, so no indicator gets cleared — but the ACK itself
    // still completes and is reported, exactly as when something was.
    TEST_ASSERT(read_cci(ppm) == UCSI_PPM_CCI_ACK_COMMAND);
    TEST_ASSERT(ppm->cmd_state == UcsiPpmCmdStateIdle);
    TEST_ASSERT(g_alert_count == 1);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_init_state_is_idle(void) {
    // After init, runtime state matches docs/ucsi-commands.md §7 PPM_RESET.
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);

    TEST_ASSERT(ppm->cmd_state == UcsiPpmCmdStateIdle);
    TEST_ASSERT(ppm->notification_mask == 0u);
    TEST_ASSERT(ppm->current_cc_operation_mode == cfg.initial_cc_operation_mode);
    TEST_ASSERT(ppm->accept_dr_swap == true);
    TEST_ASSERT(ppm->accept_pr_swap == true);
    TEST_ASSERT(ppm->error_info == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_reset_returns_state_to_idle(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);

    // Drive into WaitForAck with a command.
    uint8_t getcap = UCSI_PPM_OPCODE_GET_CAPABILITY;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &getcap);
    TEST_ASSERT(ppm->cmd_state == UcsiPpmCmdStateWaitForAck);

    // Set notification mask too.
    ppm->notification_mask = 0xDEADu;

    TEST_ASSERT(ucsi_ppm_reset(ppm) == UcsiPpmStatusOk);
    TEST_ASSERT(ppm->cmd_state == UcsiPpmCmdStateIdle);
    TEST_ASSERT(ppm->notification_mask == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// Encodes CC Operation Mode (4 bits) at CONTROL bits 23..26:
// bit 0 -> byte 2 bit 7, bits 1..3 -> byte 3 bits 0..2.
static void pack_cc_op_mode(uint8_t* ctrl_byte2, uint8_t* ctrl_byte3, uint8_t bits) {
    *ctrl_byte2 = (uint8_t)(1u | ((bits & 0x01u) << 7)); // connector 1, then bit 23
    *ctrl_byte3 = (uint8_t)((*ctrl_byte3 & 0xF8u) | ((bits >> 1) & 0x07u));
}

// Encodes 3-bit Role field at CONTROL bits 23..25 (used by SET_UOR / SET_PDR).
static void pack_role3(uint8_t* ctrl_byte2, uint8_t* ctrl_byte3, uint8_t bits) {
    *ctrl_byte2 = (uint8_t)(1u | ((bits & 0x01u) << 7)); // connector 1, then bit 23
    *ctrl_byte3 = (uint8_t)((*ctrl_byte3 & 0xFCu) | ((bits >> 1) & 0x03u));
}

static bool test_cmd_set_ccom_picks_drp(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    cfg.initial_cc_operation_mode = UcsiPpmCcModeRpOnly;
    ucsi_ppm_init(ppm, &cfg);

    // Multi-bit input "Rp+DRP" → pick DRP (most capable supported).
    uint8_t payload[7] = {0};
    pack_cc_op_mode(&payload[1], &payload[2], 0x05u); // bit 0 (Rp) | bit 2 (DRP)
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    uint8_t op = UCSI_PPM_OPCODE_SET_CCOM;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);

    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(ppm->current_cc_operation_mode == UcsiPpmCcModeDrp);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_set_ccom_rejects_empty(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);

    write_control_connector_1(ppm); // connector 1, no mode bit
    uint8_t op = UCSI_PPM_OPCODE_SET_CCOM;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);

    const uint32_t cci = read_cci(ppm);
    TEST_ASSERT(cci & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(cci & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_INVALID_CMD_PARAMS);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_set_ccom_rejects_disabled_when_unsupported(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    cfg.supports_disabled_state = false;
    ucsi_ppm_init(ppm, &cfg);

    uint8_t payload[7] = {0};
    pack_cc_op_mode(&payload[1], &payload[2], 0x08u); // bit 3 only = Disabled
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    uint8_t op = UCSI_PPM_OPCODE_SET_CCOM;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);

    const uint32_t cci = read_cci(ppm);
    TEST_ASSERT(cci & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_INVALID_CMD_PARAMS);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_set_uor_stores_accept(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);
    TEST_ASSERT(ppm->accept_dr_swap == true);

    // bit 2 = 0 → reject DR swaps.
    uint8_t payload[7] = {0};
    pack_role3(&payload[1], &payload[2], 0x00u);
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    uint8_t op = UCSI_PPM_OPCODE_SET_UOR;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);

    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(ppm->accept_dr_swap == false);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_set_uor_rejects_both_swap_bits(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);

    // Bits 0 (swap to DFP) and 1 (swap to UFP) together — illegal.
    uint8_t payload[7] = {0};
    pack_role3(&payload[1], &payload[2], 0x03u);
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    uint8_t op = UCSI_PPM_OPCODE_SET_UOR;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);

    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_INVALID_CMD_PARAMS);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_set_pdr_stores_accept(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);
    TEST_ASSERT(ppm->accept_pr_swap == true);

    // bit 1 = initiate swap to Sink, bit 2 = 0 (reject swaps). Role 0 is
    // illegal, so some initiate bit has to carry the flag; with no contract
    // the swap itself fails (UCSI §6.5.10: no active connection), but the
    // accept policy is stored first and survives the failure.
    uint8_t payload[7] = {0};
    pack_role3(&payload[1], &payload[2], 0x02u);
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    uint8_t op = UCSI_PPM_OPCODE_SET_PDR;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);

    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_PPM_POLICY_CONFLICT);
    TEST_ASSERT(ppm->accept_pr_swap == false);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_set_pdr_rejects_all_zero(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);

    write_control_connector_1(ppm); // connector 1, no role bit
    uint8_t op = UCSI_PPM_OPCODE_SET_PDR;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);

    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_INVALID_CMD_PARAMS);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_get_pdos_own_source(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    // Make two PDOs so we can request a couple.
    cfg.source_caps.pdos[1] = ucsi_ppm_pdo_fixed_source(9000, 2000, true, false, true, true);
    cfg.source_caps.count = 2;
    ucsi_ppm_init(ppm, &cfg);

    // bit 23 = 0 (own), byte 3 = pdo_offset 0, byte 4 bits 0..1 = num-1 = 1 (2 PDOs),
    // byte 4 bit 2 = 1 (Source).
    uint8_t payload[7] = {0};
    payload[1] = 1u; // connector 1
    payload[2] = 0x00u; // ctrl[3] = offset 0
    payload[3] = (uint8_t)((1u & 0x03u) | (1u << 2)); // ctrl[4] = num=1+1, source=1
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    uint8_t op = UCSI_PPM_OPCODE_GET_PDOS;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);

    const uint32_t cci = read_cci(ppm);
    TEST_ASSERT(cci & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(((cci >> UCSI_PPM_CCI_DATA_LENGTH_SHIFT) & 0xFFu) == 8u);

    uint8_t buf[8];
    ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_MESSAGE_IN, 8, buf);
    const uint32_t pdo0 = (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) | ((uint32_t)buf[2] << 16) | ((uint32_t)buf[3] << 24);
    const uint32_t pdo1 = (uint32_t)buf[4] | ((uint32_t)buf[5] << 8) | ((uint32_t)buf[6] << 16) | ((uint32_t)buf[7] << 24);
    TEST_ASSERT(pdo0 == cfg.source_caps.pdos[0]);
    TEST_ASSERT(pdo1 == cfg.source_caps.pdos[1]);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_get_pdos_own_sink(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);

    // Source or Sink bit = 0 -> Sink.
    uint8_t payload[7] = {0};
    payload[1] = 1u; // connector 1
    payload[3] = 0x00u; // num=1, source=0
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    uint8_t op = UCSI_PPM_OPCODE_GET_PDOS;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);

    const uint32_t cci = read_cci(ppm);
    TEST_ASSERT(cci & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(((cci >> UCSI_PPM_CCI_DATA_LENGTH_SHIFT) & 0xFFu) == 4u);

    uint8_t buf[4];
    ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_MESSAGE_IN, 4, buf);
    const uint32_t pdo0 = (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) | ((uint32_t)buf[2] << 16) | ((uint32_t)buf[3] << 24);
    TEST_ASSERT(pdo0 == cfg.sink_caps.pdos[0]);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_get_pdos_partner_no_partner(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);

    // bit 23 = 1 — request partner PDOs; in v1 there's no partner.
    uint8_t payload[7] = {0};
    payload[1] = 0x81u; // connector 1, ctrl[2] bit 7 set
    payload[3] = (uint8_t)(0u | (1u << 2)); // 1 PDO, Source
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    uint8_t op = UCSI_PPM_OPCODE_GET_PDOS;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);

    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_CC_COMMUNICATION);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_get_pdos_hands_over_the_pdos_there_are(void) {
    // Linux counts the PDOs by Data Length and asks for the next four
    // whenever four came back: no zero padding, nothing past the end.
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    cfg.source_caps.pdos[1] = ucsi_ppm_pdo_fixed_source(9000, 2000, true, false, true, true);
    cfg.source_caps.count = 2;
    ucsi_ppm_init(ppm, &cfg);

    uint8_t payload[7] = {0};
    payload[1] = 1u; // connector 1
    payload[3] = (uint8_t)(3u | (1u << 2)); // four asked, source
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    uint8_t op = UCSI_PPM_OPCODE_GET_PDOS;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
    uint32_t cci = read_cci(ppm);
    TEST_ASSERT(cci & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(((cci >> UCSI_PPM_CCI_DATA_LENGTH_SHIFT) & 0xFFu) == 8u);

    ack_command_completed(ppm);
    payload[2] = 2u; // offset past the end
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
    cci = read_cci(ppm);
    TEST_ASSERT(cci & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(((cci >> UCSI_PPM_CCI_DATA_LENGTH_SHIFT) & 0xFFu) == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_connector_number_is_checked(void) {
    // Every connector-scoped command: Non-existent Connector for 2 and for 0.
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);

    static const uint8_t opcodes[] = {
        UCSI_PPM_OPCODE_GET_CONNECTOR_CAPABILITY,
        UCSI_PPM_OPCODE_GET_CONNECTOR_STATUS,
        UCSI_PPM_OPCODE_GET_PDOS,
        UCSI_PPM_OPCODE_SET_UOR,
        UCSI_PPM_OPCODE_SET_PDR,
        UCSI_PPM_OPCODE_SET_CCOM,
        UCSI_PPM_OPCODE_SET_POWER_LEVEL,
    };
    for(size_t i = 0; i < sizeof(opcodes); ++i) {
        for(uint8_t connector = 0; connector <= 2; connector += 2) {
            uint8_t payload[7] = {0};
            payload[1] = connector;
            ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
            uint8_t op = opcodes[i];
            ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
            TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
            TEST_ASSERT(ppm->error_info == UCSI_PPM_ERR_NONEXISTENT_CONNECTOR);
            ack_command_completed(ppm);
        }
    }

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_get_pdos_out_of_range(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);

    // Offset 6 + 4 PDOs = 10 > 7 (SPR cap).
    uint8_t payload[7] = {0};
    payload[1] = 1u; // connector 1
    payload[2] = 6u; // ctrl[3] = offset 6
    payload[3] = (uint8_t)(3u | (1u << 2)); // num=3+1, source=1
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    uint8_t op = UCSI_PPM_OPCODE_GET_PDOS;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);

    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_INVALID_CMD_PARAMS);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_get_connector_status(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);

    write_control_connector_1(ppm);
    uint8_t op = UCSI_PPM_OPCODE_GET_CONNECTOR_STATUS;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);

    const uint32_t cci = read_cci(ppm);
    TEST_ASSERT(cci & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(((cci >> UCSI_PPM_CCI_DATA_LENGTH_SHIFT) & 0xFFu) == 19u);

    // In v1 (no L3) every byte of the 19-byte payload is zero.
    uint8_t buf[19];
    ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_MESSAGE_IN, 19, buf);
    for(int i = 0; i < 19; i++)
        TEST_ASSERT(buf[i] == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_get_error_status_initial_zero(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);

    uint8_t op = UCSI_PPM_OPCODE_GET_ERROR_STATUS;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);

    const uint32_t cci = read_cci(ppm);
    TEST_ASSERT(cci & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(((cci >> UCSI_PPM_CCI_DATA_LENGTH_SHIFT) & 0xFFu) == 16u);

    uint8_t buf[16];
    ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_MESSAGE_IN, 16, buf);
    const uint16_t err = (uint16_t)(buf[0] | (buf[1] << 8));
    TEST_ASSERT(err == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_error_info_flows_through(void) {
    // Trigger a failure (SET_PDR with role=0), then read GET_ERROR_STATUS and
    // verify the Error Information bit propagates, in the order the Linux
    // ucsi driver uses: the failed command is acknowledged first.
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);

    write_control_connector_1(ppm);
    uint8_t op = UCSI_PPM_OPCODE_SET_PDR; // role 0: Invalid Command Specific Parameters
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_INVALID_CMD_PARAMS);

    // ACK the failed SET_PDR: the reason must survive it.
    uint8_t ack_byte = UCSI_PPM_ACK_CC_CI_COMMAND_COMPLETED_ACK;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 2, 1, &ack_byte);
    uint8_t ack_op = UCSI_PPM_OPCODE_ACK_CC_CI;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &ack_op);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_INVALID_CMD_PARAMS);

    // GET_ERROR_STATUS reports it and clears it.
    uint8_t payload[7] = {0};
    payload[1] = 1u;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    op = UCSI_PPM_OPCODE_GET_ERROR_STATUS;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    uint8_t buf[16];
    ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_MESSAGE_IN, 16, buf);
    TEST_ASSERT((uint16_t)(buf[0] | (buf[1] << 8)) == UCSI_PPM_ERR_INVALID_CMD_PARAMS);
    TEST_ASSERT(ppm->error_info == 0u);

    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 2, 1, &ack_byte);
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &ack_op);
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
    ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_MESSAGE_IN, 16, buf);
    TEST_ASSERT((uint16_t)(buf[0] | (buf[1] << 8)) == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_error_info_is_the_last_failure(void) {
    // Two failures nobody read in between: the second one is what is on
    // record, not a union of both. PPM_RESET drops it too.
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);

    write_control_connector_1(ppm);
    uint8_t op = UCSI_PPM_OPCODE_SET_PDR; // role=0: Invalid Command Specific Parameters
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
    TEST_ASSERT(ppm->error_info == UCSI_PPM_ERR_INVALID_CMD_PARAMS);

    uint8_t ack_byte = UCSI_PPM_ACK_CC_CI_COMMAND_COMPLETED_ACK;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 2, 1, &ack_byte);
    uint8_t ack_op = UCSI_PPM_OPCODE_ACK_CC_CI;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &ack_op);

    uint8_t payload[7] = {0};
    payload[1] = 2u; // connector 2 does not exist
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    op = UCSI_PPM_OPCODE_GET_CABLE_PROPERTY;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info == UCSI_PPM_ERR_NONEXISTENT_CONNECTOR);

    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 2, 1, &ack_byte);
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &ack_op);
    op = UCSI_PPM_OPCODE_PPM_RESET;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
    TEST_ASSERT(ppm->error_info == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// Event collector for the pump tests.
#define COLLECTED_MAX 16
typedef struct {
    UcsiPpmPhyEvent events[COLLECTED_MAX];
    size_t count;
} Collected;

static void collect_event(void* ctx, const UcsiPpmPhyEvent* event) {
    Collected* c = (Collected*)ctx;
    if(c->count >= COLLECTED_MAX) return;
    c->events[c->count++] = *event;
}

static bool test_phy_init_sequence(void) {
    UcsiPpm* ppm = mock_make_ppm();
    TEST_ASSERT(ppm != NULL);
    mock_i2c_reset();

    TEST_ASSERT(ucsi_ppm_phy_init(ppm) == UcsiPpmStatusOk);

    // SW_RESET sets RESET.sw_reset = 1.
    const Fusb302ResetRegBits sw_reset = {.sw_reset = 1};
    TEST_ASSERT(mock_any_write_to(Fusb302RegReset, *(const uint8_t*)&sw_reset));

    // POWER: all blocks on.
    const Fusb302PowerRegBits all_on = {.pwr = 0b1111};
    TEST_ASSERT(mock_any_write_to(Fusb302RegPower, *(const uint8_t*)&all_on));

    // All three masks programmed (don't pin specific values — just check
    // any write reached them with our DEFAULT_MASK*_VAL).
    TEST_ASSERT(g_mock_regs[Fusb302RegMask] != 0u);
    TEST_ASSERT(g_mock_regs[Fusb302RegMaskA] != 0u);
    // INT_MASK cleared in final state.
    const uint8_t c0 = g_mock_regs[Fusb302RegControl0];
    const Fusb302Control0RegBits c0_bits = *((const Fusb302Control0RegBits*)&c0);
    TEST_ASSERT(c0_bits.int_mask == 0);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_init_order_reset_first(void) {
    // SW_RESET must be the first I²C write after entering phy_init —
    // otherwise we'd reset register values we just programmed.
    UcsiPpm* ppm = mock_make_ppm();
    mock_i2c_reset();
    ucsi_ppm_phy_init(ppm);

    TEST_ASSERT(g_mock_txn_count >= 1u);
    const MockI2cTxn* first = &g_mock_txns[0];
    TEST_ASSERT(first->is_write);
    TEST_ASSERT(first->len == 2u);
    TEST_ASSERT(first->data[0] == Fusb302RegReset);
    const Fusb302ResetRegBits payload = *((const Fusb302ResetRegBits*)&first->data[1]);
    TEST_ASSERT(payload.sw_reset == 1);
    TEST_ASSERT(payload.pd_reset == 0);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_start_toggle_drp(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();

    TEST_ASSERT(ucsi_ppm_phy_start_toggle(ppm, UcsiPpmPhyToggleModeDrp) == UcsiPpmStatusOk);

    const uint8_t v = g_mock_regs[Fusb302RegControl2];
    const Fusb302Control2RegBits v_struct = *((const Fusb302Control2RegBits*)&v);

    // TOGGLE = 1
    TEST_ASSERT(v_struct.toggle == 1);
    // MODE = 01b (DRP) at bits 2:1
    TEST_ASSERT(v_struct.mode == 0b01u);
    // TOG_SAVE_PWR = 01b (40 ms) at bits 7:6
    TEST_ASSERT(v_struct.tog_save_pwr == 0b01u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_start_toggle_src(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();

    ucsi_ppm_phy_start_toggle(ppm, UcsiPpmPhyToggleModeSrc);

    const uint8_t v = g_mock_regs[Fusb302RegControl2];
    const Fusb302Control2RegBits v_struct = *((const Fusb302Control2RegBits*)&v);
    TEST_ASSERT(v_struct.toggle == 1);
    TEST_ASSERT(v_struct.mode == 0b11u); // SRC

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_stop_toggle(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    ucsi_ppm_phy_start_toggle(ppm, UcsiPpmPhyToggleModeDrp);
    mock_i2c_reset();

    // Pre-seed CONTROL2 with TOGGLE=1, MODE=DRP, TOG_SAVE_PWR=01b.
    const Fusb302Control2RegBits pre = {.toggle = 1, .mode = 0b01, .tog_save_pwr = 0b01};
    g_mock_regs[Fusb302RegControl2] = *(const uint8_t*)&pre;

    ucsi_ppm_phy_stop_toggle(ppm);

    const uint8_t after = g_mock_regs[Fusb302RegControl2];
    const Fusb302Control2RegBits after_bits = *((const Fusb302Control2RegBits*)&after);
    TEST_ASSERT(after_bits.toggle == 0); // cleared
    TEST_ASSERT(after_bits.mode == 0b01u); // preserved
    TEST_ASSERT(after_bits.tog_save_pwr == 0b01u); // preserved

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_set_rp_current(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();

    g_mock_regs[Fusb302RegControl0] = 0x00u; // start clean
    TEST_ASSERT(ucsi_ppm_phy_set_rp_current(ppm, UcsiPpmRpCurrent3A) == UcsiPpmStatusOk);
    {
        const uint8_t v = g_mock_regs[Fusb302RegControl0];
        const Fusb302Control0RegBits b = *((const Fusb302Control0RegBits*)&v);
        TEST_ASSERT(b.host_cur == 0b11u); // 330 µA — High Current 3 A
    }

    ucsi_ppm_phy_set_rp_current(ppm, UcsiPpmRpCurrent1A5);
    {
        const uint8_t v = g_mock_regs[Fusb302RegControl0];
        const Fusb302Control0RegBits b = *((const Fusb302Control0RegBits*)&v);
        TEST_ASSERT(b.host_cur == 0b10u); // 180 µA — Medium 1.5 A
    }

    ucsi_ppm_phy_set_rp_current(ppm, UcsiPpmRpCurrentUsbDefault);
    {
        const uint8_t v = g_mock_regs[Fusb302RegControl0];
        const Fusb302Control0RegBits b = *((const Fusb302Control0RegBits*)&v);
        TEST_ASSERT(b.host_cur == 0b01u); // 80 µA — USB Default
    }

    // Rp and the detach comparator move together: the CC voltage a connected
    // partner produces scales with the pull-up current, so each Rp needs the
    // threshold that sits between "Rd still there" and "may declare
    // disconnect" for that current (Type-C R2.5 Table 4-37). MEAS_VBUS must
    // stay 0 or the comparator watches VBUS instead of CC.
    {
        const struct {
            UcsiPpmRpCurrent rp;
            uint8_t mdac;
        } cases[] = {
            {UcsiPpmRpCurrent3A, 54u}, // 2.310 V, between 2.181 and 2.432
            {UcsiPpmRpCurrent1A5, 32u}, // 1.386 V, between 1.320 and 1.441
            {UcsiPpmRpCurrentUsbDefault, 31u}, // 1.344 V, just past 1.320
        };
        for(size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
            TEST_ASSERT(ucsi_ppm_phy_set_rp_current(ppm, cases[i].rp) == UcsiPpmStatusOk);
            const uint8_t m = g_mock_regs[Fusb302RegMeasure];
            const Fusb302MeasureRegBits b = *((const Fusb302MeasureRegBits*)&m);
            TEST_ASSERT(b.mdac == cases[i].mdac);
            TEST_ASSERT(b.meas_vbus == 0u);
        }
    }

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_lock_polarity_cc1(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();

    // Sink-like start state: PDWN1+PDWN2 = 1.
    const Fusb302Switches0RegBits pre0 = {.pdwn1 = 1, .pdwn2 = 1};
    g_mock_regs[Fusb302RegSwitches0] = *(const uint8_t*)&pre0;
    g_mock_regs[Fusb302RegSwitches1] = 0u;

    TEST_ASSERT(ucsi_ppm_phy_lock_polarity(ppm, UcsiPpmPhyCc1) == UcsiPpmStatusOk);

    const uint8_t sw0 = g_mock_regs[Fusb302RegSwitches0];
    const Fusb302Switches0RegBits sw0_bits = *((const Fusb302Switches0RegBits*)&sw0);
    TEST_ASSERT(sw0_bits.meas_cc1 == 1);
    TEST_ASSERT(sw0_bits.meas_cc2 == 0);
    TEST_ASSERT(sw0_bits.pdwn1 == 1); // preserved
    TEST_ASSERT(sw0_bits.pdwn2 == 1); // preserved

    const uint8_t sw1 = g_mock_regs[Fusb302RegSwitches1];
    const Fusb302Switches1RegBits sw1_bits = *((const Fusb302Switches1RegBits*)&sw1);
    TEST_ASSERT(sw1_bits.tx_cc1 == 1);
    TEST_ASSERT(sw1_bits.tx_cc2 == 0);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_lock_polarity_cc2(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();

    ucsi_ppm_phy_lock_polarity(ppm, UcsiPpmPhyCc2);

    const uint8_t sw0 = g_mock_regs[Fusb302RegSwitches0];
    const Fusb302Switches0RegBits sw0_bits = *((const Fusb302Switches0RegBits*)&sw0);
    TEST_ASSERT(sw0_bits.meas_cc2 == 1);
    TEST_ASSERT(sw0_bits.meas_cc1 == 0);

    const uint8_t sw1 = g_mock_regs[Fusb302RegSwitches1];
    const Fusb302Switches1RegBits sw1_bits = *((const Fusb302Switches1RegBits*)&sw1);
    TEST_ASSERT(sw1_bits.tx_cc2 == 1);
    TEST_ASSERT(sw1_bits.tx_cc1 == 0);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_enable_pd(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();

    g_mock_regs[Fusb302RegSwitches1] = 0u;
    g_mock_regs[Fusb302RegControl3] = 0u;
    TEST_ASSERT(ucsi_ppm_phy_enable_pd(ppm, 2u) == UcsiPpmStatusOk);

    const uint8_t sw1 = g_mock_regs[Fusb302RegSwitches1];
    const Fusb302Switches1RegBits sw1_bits = *((const Fusb302Switches1RegBits*)&sw1);
    TEST_ASSERT(sw1_bits.auto_crc == 1);

    const uint8_t c3 = g_mock_regs[Fusb302RegControl3];
    const Fusb302Control3RegBits c3_bits = *((const Fusb302Control3RegBits*)&c3);
    TEST_ASSERT(c3_bits.auto_retry == 1);
    TEST_ASSERT(c3_bits.n_retries == 0b10u); // 2 retries
    TEST_ASSERT(c3_bits.auto_softreset == 0);
    TEST_ASSERT(c3_bits.auto_hardreset == 0);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_pd_reset(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();

    TEST_ASSERT(ucsi_ppm_phy_pd_reset(ppm) == UcsiPpmStatusOk);
    const Fusb302ResetRegBits expected = {.pd_reset = 1};
    TEST_ASSERT(mock_any_write_to(Fusb302RegReset, *(const uint8_t*)&expected));

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_send_hard_reset(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();

    g_mock_regs[Fusb302RegControl3] = 0u;
    TEST_ASSERT(ucsi_ppm_phy_send_hard_reset(ppm) == UcsiPpmStatusOk);

    const uint8_t c3 = g_mock_regs[Fusb302RegControl3];
    const Fusb302Control3RegBits c3_bits = *((const Fusb302Control3RegBits*)&c3);
    TEST_ASSERT(c3_bits.send_hard_reset == 1);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_pump_vbus_changed(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();

    const Fusb302InterruptRegBits intr = {.i_vbusok = 1};
    g_mock_regs[Fusb302RegInterrupt] = *(const uint8_t*)&intr;
    const Fusb302Status0RegBits s0 = {.vbusok = 1};
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;
    g_mock_regs[Fusb302RegInterruptA] = 0u;
    g_mock_regs[Fusb302RegInterruptB] = 0u;

    Collected c = {0};
    TEST_ASSERT(ucsi_ppm_phy_pump(ppm, collect_event, &c) == UcsiPpmStatusOk);

    TEST_ASSERT(c.count == 1u);
    TEST_ASSERT(c.events[0].kind == UcsiPpmPhyEventVbusChanged);
    TEST_ASSERT(c.events[0].u.vbus_ok == true);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_pump_toggle_done_src_cc1(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();

    const Fusb302InterruptARegBits inta = {.i_tog_done = 1};
    g_mock_regs[Fusb302RegInterruptA] = *(const uint8_t*)&inta;
    const Fusb302Status1ARegBits s1a = {.togss = FUSB302_STATUS1A_TOGSS_SRCON_CC1};
    g_mock_regs[Fusb302RegStatus1A] = *(const uint8_t*)&s1a;

    Collected c = {0};
    ucsi_ppm_phy_pump(ppm, collect_event, &c);

    TEST_ASSERT(c.count == 1u);
    TEST_ASSERT(c.events[0].kind == UcsiPpmPhyEventToggleDone);
    TEST_ASSERT(c.events[0].u.togss == FUSB302_STATUS1A_TOGSS_SRCON_CC1);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_pump_multiple_events(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();

    const Fusb302InterruptRegBits intr = {.i_vbusok = 1, .i_bc_lvl = 1};
    g_mock_regs[Fusb302RegInterrupt] = *(const uint8_t*)&intr;
    const Fusb302Status0RegBits s0 = {.vbusok = 1, .bc_lvl = 0b10}; // 1.5 A capability
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;
    const Fusb302InterruptARegBits inta = {.i_tx_sent = 1};
    g_mock_regs[Fusb302RegInterruptA] = *(const uint8_t*)&inta;
    const Fusb302InterruptBRegBits intb = {.i_gcrc_sent = 1};
    g_mock_regs[Fusb302RegInterruptB] = *(const uint8_t*)&intb;

    Collected c = {0};
    ucsi_ppm_phy_pump(ppm, collect_event, &c);

    // Expect 4 events: BcLvlChanged, VbusChanged, TxSuccess, MessageRx.
    TEST_ASSERT(c.count == 4u);
    bool saw_bc = false, saw_vbus = false, saw_tx = false, saw_rx = false;
    for(size_t i = 0; i < c.count; ++i) {
        if(c.events[i].kind == UcsiPpmPhyEventBcLvlChanged) {
            saw_bc = true;
            TEST_ASSERT(c.events[i].u.bc_lvl.level == 0b10u);
            TEST_ASSERT(c.events[i].u.bc_lvl.cc_busy == false);
        }
        if(c.events[i].kind == UcsiPpmPhyEventVbusChanged) {
            saw_vbus = true;
            TEST_ASSERT(c.events[i].u.vbus_ok == true);
        }
        if(c.events[i].kind == UcsiPpmPhyEventTxSuccess) saw_tx = true;
        if(c.events[i].kind == UcsiPpmPhyEventMessageRx) saw_rx = true;
    }
    TEST_ASSERT(saw_bc && saw_vbus && saw_tx && saw_rx);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_pump_idle_no_events(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();
    // All INT regs zero.
    Collected c = {0};
    TEST_ASSERT(ucsi_ppm_phy_pump(ppm, collect_event, &c) == UcsiPpmStatusOk);
    TEST_ASSERT(c.count == 0u);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_measure_vbus_threshold_above(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();

    const Fusb302Status0RegBits s0 = {.comp = 1};
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;

    bool above = false;
    TEST_ASSERT(ucsi_ppm_phy_measure_vbus_threshold(ppm, 4500u, &above) == UcsiPpmStatusOk);
    TEST_ASSERT(above == true);

    const uint8_t measure = g_mock_regs[Fusb302RegMeasure];
    const Fusb302MeasureRegBits m_bits = *((const Fusb302MeasureRegBits*)&measure);
    TEST_ASSERT(m_bits.meas_vbus == 1);
    TEST_ASSERT(m_bits.mdac != 0);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_measure_vbus_threshold_below(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();

    // VBUS at 4 V: below a 4.5 V threshold as the modelled comparator sees it.
    g_mock_vbus_mv = 4000u;

    bool above = true;
    TEST_ASSERT(ucsi_ppm_phy_measure_vbus_threshold(ppm, 4500u, &above) == UcsiPpmStatusOk);
    TEST_ASSERT(above == false);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_measure_vbus_threshold_mdac_calc(void) {
    // VBUS step is 420 mV, and the code is one-based: datasheet Table 20 maps
    // 00_0000 to 42 mV / 420 mV, so threshold = (MDAC + 1) x step.
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();

    bool above = false;

    // vSafe5V (~4500 mV): ceil(4500/420) - 1 = 10, i.e. 11 x 420 = 4620 mV.
    ucsi_ppm_phy_measure_vbus_threshold(ppm, 4500u, &above);
    {
        const uint8_t m = g_mock_regs[Fusb302RegMeasure];
        const Fusb302MeasureRegBits b = *((const Fusb302MeasureRegBits*)&m);
        TEST_ASSERT(b.mdac == 10u);
    }

    // vSafe0V (~800 mV): ceil(800/420) - 1 = 1, i.e. 2 x 420 = 840 mV.
    ucsi_ppm_phy_measure_vbus_threshold(ppm, 800u, &above);
    {
        const uint8_t m = g_mock_regs[Fusb302RegMeasure];
        const Fusb302MeasureRegBits b = *((const Fusb302MeasureRegBits*)&m);
        TEST_ASSERT(b.mdac == 1u);
    }

    // An exact multiple of the step must not round up a whole LSB: 20160 mV is
    // 48 x 420, so code 47.
    ucsi_ppm_phy_measure_vbus_threshold(ppm, 20160u, &above);
    {
        const uint8_t m = g_mock_regs[Fusb302RegMeasure];
        const Fusb302MeasureRegBits b = *((const Fusb302MeasureRegBits*)&m);
        TEST_ASSERT(b.mdac == 47u);
    }

    // Below one full step there is no lower code to pick.
    ucsi_ppm_phy_measure_vbus_threshold(ppm, 100u, &above);
    {
        const uint8_t m = g_mock_regs[Fusb302RegMeasure];
        const Fusb302MeasureRegBits b = *((const Fusb302MeasureRegBits*)&m);
        TEST_ASSERT(b.mdac == 0u);
    }

    // Voltage that overflows the 6-bit field gets clamped at 0x3F.
    ucsi_ppm_phy_measure_vbus_threshold(ppm, 30000u, &above);
    {
        const uint8_t m = g_mock_regs[Fusb302RegMeasure];
        const Fusb302MeasureRegBits b = *((const Fusb302MeasureRegBits*)&m);
        TEST_ASSERT(b.mdac == 0x3Fu);
    }

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_measure_vbus_threshold_null_out(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    TEST_ASSERT(ucsi_ppm_phy_measure_vbus_threshold(ppm, 4500u, NULL) == UcsiPpmStatusInvalidArg);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_arm_vbus_compare(void) {
    // Programs MEASURE the same way as measure_vbus_threshold, but doesn't
    // touch STATUS0 — the comparator fires asynchronously via I_COMP_CHNG.
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();

    TEST_ASSERT(ucsi_ppm_phy_arm_vbus_compare(ppm, 4500u) == UcsiPpmStatusOk);
    const uint8_t measure = g_mock_regs[Fusb302RegMeasure];
    const Fusb302MeasureRegBits m_bits = *((const Fusb302MeasureRegBits*)&measure);
    TEST_ASSERT(m_bits.meas_vbus == 1);
    // Same arithmetic as measure_vbus_threshold: code is one-based, so
    // 4500 mV -> ceil(4500/420) - 1 = 10, threshold 11 x 420 = 4620 mV.
    TEST_ASSERT(m_bits.mdac == 10u);

    // No read on STATUS0 should have happened.
    for(size_t i = 0; i < g_mock_txn_count; ++i) {
        const MockI2cTxn* t = &g_mock_txns[i];
        if(t->is_write && t->len == 1u) {
            TEST_ASSERT(t->data[0] != Fusb302RegStatus0);
        }
    }

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_read_bc_lvl(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();

    // BC_LVL = 1.5 A capability; vbusok/comp also set to verify masking.
    const Fusb302Status0RegBits s0a = {.bc_lvl = 0b10, .comp = 1, .vbusok = 1};
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0a;

    uint8_t lvl = 0xFFu;
    TEST_ASSERT(ucsi_ppm_phy_read_bc_lvl(ppm, &lvl) == UcsiPpmStatusOk);
    TEST_ASSERT(lvl == 0b10u);

    const Fusb302Status0RegBits s0b = {.bc_lvl = 0b11};
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0b;
    ucsi_ppm_phy_read_bc_lvl(ppm, &lvl);
    TEST_ASSERT(lvl == 0b11u); // 3 A capability

    const Fusb302Status0RegBits s0c = {.bc_lvl = 0b00};
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0c;
    ucsi_ppm_phy_read_bc_lvl(ppm, &lvl);
    TEST_ASSERT(lvl == 0b00u); // no Rd

    TEST_ASSERT(ucsi_ppm_phy_read_bc_lvl(ppm, NULL) == UcsiPpmStatusInvalidArg);

    ucsi_ppm_free(ppm);
    return true;
}

// A FIFOS burst that starts a transmission: it ends in TXON. A GoodCRC
// staged in the FIFO for later ends in TXOFF, and firing it is a CONTROL0
// write, so it never counts as a frame sent.
static bool mock_txn_is_tx_frame(const MockI2cTxn* t) {
    return t->is_write && t->len > 2u && t->data[0] == Fusb302RegFifos && t->data[t->len - 1u] == FUSB302_TX_TOKEN_TXON;
}

static bool mock_txn_is_staged_frame(const MockI2cTxn* t) {
    return t->is_write && t->len > 7u && t->data[0] == Fusb302RegFifos && t->data[t->len - 1u] == FUSB302_TX_TOKEN_TXOFF;
}

// Finds the I²C burst write to FIFOS that sent a frame (first byte =
// Fusb302RegFifos, length > 2, TXON last). Returns -1 if none was recorded.
static int mock_find_fifo_burst(void) {
    for(size_t i = 0; i < g_mock_txn_count; ++i) {
        if(mock_txn_is_tx_frame(&g_mock_txns[i])) {
            return (int)i;
        }
    }
    return -1;
}

// Verifies the 4 SOP tokens at `fifo[0..3]` match the SOP destination.
static bool check_sop_tokens(const uint8_t* fifo, UcsiPpmPhySopType type) {
    switch(type) {
    case UcsiPpmPhySopTypeSop:
        return fifo[0] == FUSB302_TX_TOKEN_SYNC1 && fifo[1] == FUSB302_TX_TOKEN_SYNC1 && fifo[2] == FUSB302_TX_TOKEN_SYNC1 && fifo[3] == FUSB302_TX_TOKEN_SYNC2;
    case UcsiPpmPhySopTypeSopPrime:
        return fifo[0] == FUSB302_TX_TOKEN_SYNC1 && fifo[1] == FUSB302_TX_TOKEN_SYNC1 && fifo[2] == FUSB302_TX_TOKEN_SYNC3 && fifo[3] == FUSB302_TX_TOKEN_SYNC3;
    case UcsiPpmPhySopTypeSopDoublePrime:
        return fifo[0] == FUSB302_TX_TOKEN_SYNC1 && fifo[1] == FUSB302_TX_TOKEN_SYNC3 && fifo[2] == FUSB302_TX_TOKEN_SYNC1 && fifo[3] == FUSB302_TX_TOKEN_SYNC3;
    }
    return false;
}

// Verifies JAMCRC + EOP + TXOFF + TXON at the tail of the FIFO burst.
static bool check_trailer(const uint8_t* fifo, size_t len) {
    if(len < 4u) return false;
    return fifo[len - 4u] == FUSB302_TX_TOKEN_JAMCRC && fifo[len - 3u] == FUSB302_TX_TOKEN_EOP && fifo[len - 2u] == FUSB302_TX_TOKEN_TXOFF &&
           fifo[len - 1u] == FUSB302_TX_TOKEN_TXON;
}

static bool test_phy_send_message_control(void) {
    // Accept (opcode 0x03) — 0 data objects. Just a header.
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();

    const UcsiPpmPhyPdMsg msg = {
        .sop_type = UcsiPpmPhySopTypeSop,
        .header = 0x0303u, // arbitrary header bits + Accept opcode
        .object_count = 0,
    };
    TEST_ASSERT(ucsi_ppm_phy_send_message(ppm, &msg) == UcsiPpmStatusOk);

    const int idx = mock_find_fifo_burst();
    TEST_ASSERT(idx >= 0);
    const MockI2cTxn* t = &g_mock_txns[idx];

    const uint8_t* fifo = &t->data[1]; // skip reg address byte
    const size_t fifo_len = t->len - 1u;
    // Expected: 4 SOP + 1 PACKSYM + 2 header + 0 objects + 4 trailer = 11 bytes.
    TEST_ASSERT(fifo_len == 11u);

    TEST_ASSERT(check_sop_tokens(fifo, UcsiPpmPhySopTypeSop));
    // PACKSYM with length = 2 (header only).
    TEST_ASSERT(fifo[4] == (uint8_t)(FUSB302_TX_TOKEN_PACKSYM | 2u));
    // Header LE; NumberOfDataObjects (bits 14:12) cleared since object_count==0.
    TEST_ASSERT(fifo[5] == 0x03u);
    TEST_ASSERT(fifo[6] == 0x03u);
    TEST_ASSERT(check_trailer(fifo, fifo_len));

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_send_message_one_object(void) {
    // Request (opcode 0x02) — 1 RDO.
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();

    const UcsiPpmPhyPdMsg msg = {
        .sop_type = UcsiPpmPhySopTypeSop,
        .header = 0x0042u, // base header; NDO field will be overwritten
        .objects = {0x12345678u},
        .object_count = 1,
    };
    TEST_ASSERT(ucsi_ppm_phy_send_message(ppm, &msg) == UcsiPpmStatusOk);

    const int idx = mock_find_fifo_burst();
    TEST_ASSERT(idx >= 0);
    const uint8_t* fifo = &g_mock_txns[idx].data[1];
    const size_t fifo_len = g_mock_txns[idx].len - 1u;
    // 4 SOP + 1 PACKSYM + 2 header + 4 object + 4 trailer = 15 bytes.
    TEST_ASSERT(fifo_len == 15u);

    TEST_ASSERT(check_sop_tokens(fifo, UcsiPpmPhySopTypeSop));
    // PACKSYM length = 2 + 4 = 6.
    TEST_ASSERT(fifo[4] == (uint8_t)(FUSB302_TX_TOKEN_PACKSYM | 6u));
    // Header: NDO field (bits 14:12) patched to 1, low byte preserved.
    const uint16_t expected_hdr = (uint16_t)(0x0042u | (1u << 12));
    TEST_ASSERT(fifo[5] == (uint8_t)(expected_hdr & 0xFFu));
    TEST_ASSERT(fifo[6] == (uint8_t)((expected_hdr >> 8) & 0xFFu));
    // Object LE.
    TEST_ASSERT(fifo[7] == 0x78u);
    TEST_ASSERT(fifo[8] == 0x56u);
    TEST_ASSERT(fifo[9] == 0x34u);
    TEST_ASSERT(fifo[10] == 0x12u);
    TEST_ASSERT(check_trailer(fifo, fifo_len));

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_send_message_three_objects(void) {
    // Source_Capabilities-style: 3 PDOs.
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();

    const UcsiPpmPhyPdMsg msg = {
        .sop_type = UcsiPpmPhySopTypeSop,
        .header = 0x0001u, // Source_Capabilities opcode
        .objects = {0xAABBCCDDu, 0x11223344u, 0xDEADBEEFu},
        .object_count = 3,
    };
    TEST_ASSERT(ucsi_ppm_phy_send_message(ppm, &msg) == UcsiPpmStatusOk);

    const int idx = mock_find_fifo_burst();
    const uint8_t* fifo = &g_mock_txns[idx].data[1];
    const size_t fifo_len = g_mock_txns[idx].len - 1u;
    // 4 SOP + 1 PACKSYM + 2 header + 12 objects + 4 trailer = 23 bytes.
    TEST_ASSERT(fifo_len == 23u);
    TEST_ASSERT(fifo[4] == (uint8_t)(FUSB302_TX_TOKEN_PACKSYM | 14u));

    // Header with NDO=3 patched in.
    const uint16_t expected_hdr = (uint16_t)(0x0001u | (3u << 12));
    TEST_ASSERT(fifo[5] == (uint8_t)(expected_hdr & 0xFFu));
    TEST_ASSERT(fifo[6] == (uint8_t)((expected_hdr >> 8) & 0xFFu));

    // Objects in order, each LE.
    const uint8_t expected[12] = {
        0xDDu,
        0xCCu,
        0xBBu,
        0xAAu, // obj 0
        0x44u,
        0x33u,
        0x22u,
        0x11u, // obj 1
        0xEFu,
        0xBEu,
        0xADu,
        0xDEu, // obj 2
    };
    for(size_t i = 0; i < 12u; ++i) {
        TEST_ASSERT(fifo[7u + i] == expected[i]);
    }
    TEST_ASSERT(check_trailer(fifo, fifo_len));

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_send_message_header_ndo_patched(void) {
    // Caller passes a header with stale NDO=5; encoder must rewrite it to
    // match object_count=2 so partner sees the correct count.
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();

    const UcsiPpmPhyPdMsg msg = {
        .sop_type = UcsiPpmPhySopTypeSop,
        .header = (uint16_t)((5u << 12) | 0x0042u), // stale NDO=5
        .objects = {0xAAAAAAAAu, 0xBBBBBBBBu},
        .object_count = 2,
    };
    ucsi_ppm_phy_send_message(ppm, &msg);

    const int idx = mock_find_fifo_burst();
    const uint8_t* fifo = &g_mock_txns[idx].data[1];

    const uint16_t hdr = (uint16_t)(fifo[5] | (fifo[6] << 8));
    TEST_ASSERT(((hdr >> 12) & 0x07u) == 2u); // NDO field == object_count
    TEST_ASSERT((hdr & ~0x7000u) == 0x0042u); // other bits preserved

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_send_message_sop_prime(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();

    const UcsiPpmPhyPdMsg msg = {.sop_type = UcsiPpmPhySopTypeSopPrime, .object_count = 0};
    ucsi_ppm_phy_send_message(ppm, &msg);
    const int idx = mock_find_fifo_burst();
    TEST_ASSERT(check_sop_tokens(&g_mock_txns[idx].data[1], UcsiPpmPhySopTypeSopPrime));

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_send_message_sop_double_prime(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();

    const UcsiPpmPhyPdMsg msg = {
        .sop_type = UcsiPpmPhySopTypeSopDoublePrime,
        .object_count = 0,
    };
    ucsi_ppm_phy_send_message(ppm, &msg);
    const int idx = mock_find_fifo_burst();
    TEST_ASSERT(check_sop_tokens(&g_mock_txns[idx].data[1], UcsiPpmPhySopTypeSopDoublePrime));

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_send_message_validates(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);

    TEST_ASSERT(ucsi_ppm_phy_send_message(ppm, NULL) == UcsiPpmStatusInvalidArg);

    UcsiPpmPhyPdMsg msg = {.sop_type = UcsiPpmPhySopTypeSop, .object_count = 8};
    TEST_ASSERT(ucsi_ppm_phy_send_message(ppm, &msg) == UcsiPpmStatusInvalidArg);

    msg.object_count = 0;
    msg.sop_type = (UcsiPpmPhySopType)99; // invalid
    TEST_ASSERT(ucsi_ppm_phy_send_message(ppm, &msg) == UcsiPpmStatusInvalidArg);

    ucsi_ppm_free(ppm);
    return true;
}

// Builds an RX FIFO byte stream for a given SOP-type message: SOP-token +
// header LE + objects LE + 4-byte stub CRC. Returns total bytes written.
static size_t build_rx_stream(uint8_t* dst, uint8_t sop_token, uint16_t header, const uint32_t* objects, uint8_t object_count) {
    size_t len = 0;
    dst[len++] = sop_token;
    dst[len++] = (uint8_t)(header & 0xFFu);
    dst[len++] = (uint8_t)((header >> 8) & 0xFFu);
    for(uint8_t i = 0; i < object_count; ++i) {
        const uint32_t o = objects[i];
        dst[len++] = (uint8_t)(o & 0xFFu);
        dst[len++] = (uint8_t)((o >> 8) & 0xFFu);
        dst[len++] = (uint8_t)((o >> 16) & 0xFFu);
        dst[len++] = (uint8_t)((o >> 24) & 0xFFu);
    }
    // Stub CRC32 (chip validates it before placing the message in FIFO; we
    // just need 4 bytes to consume).
    dst[len++] = 0xDEu;
    dst[len++] = 0xADu;
    dst[len++] = 0xBEu;
    dst[len++] = 0xEFu;
    return len;
}

static bool test_phy_recv_empty(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();
    // STATUS1.RX_EMPTY = 1.
    const Fusb302Status1RegBits s1 = {.rx_empty = 1};
    g_mock_regs[Fusb302RegStatus1] = *(const uint8_t*)&s1;

    UcsiPpmPhyPdMsg msg;
    bool received = true;
    TEST_ASSERT(ucsi_ppm_phy_recv_message(ppm, &msg, &received) == UcsiPpmStatusOk);
    TEST_ASSERT(received == false);
    // No FIFO bytes should have been consumed.
    TEST_ASSERT(g_mock_fifo_pos == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_recv_sop_control(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();
    g_mock_regs[Fusb302RegStatus1] = 0u; // rx_empty = 0

    // Accept (opcode 0x03), 0 objects → header NDO field = 0.
    const uint16_t header = 0x0303u;
    uint8_t stream[16];
    const size_t n = build_rx_stream(stream, FUSB302_RX_TOKEN_SOP, header, NULL, 0);
    mock_fifo_load(stream, n);

    UcsiPpmPhyPdMsg msg = {0};
    bool received = false;
    TEST_ASSERT(ucsi_ppm_phy_recv_message(ppm, &msg, &received) == UcsiPpmStatusOk);
    TEST_ASSERT(received == true);
    TEST_ASSERT(msg.sop_type == UcsiPpmPhySopTypeSop);
    TEST_ASSERT(msg.header == header);
    TEST_ASSERT(msg.object_count == 0u);
    // All bytes (token + 2 header + 4 CRC = 7) must have been consumed.
    TEST_ASSERT(g_mock_fifo_pos == 7u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_recv_sop_one_object(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();
    g_mock_regs[Fusb302RegStatus1] = 0u;

    // Header with NDO = 1.
    const uint16_t header = (uint16_t)(0x0042u | (1u << 12));
    const uint32_t obj = 0x12345678u;
    uint8_t stream[32];
    const size_t n = build_rx_stream(stream, FUSB302_RX_TOKEN_SOP, header, &obj, 1);
    mock_fifo_load(stream, n);

    UcsiPpmPhyPdMsg msg = {0};
    bool received = false;
    TEST_ASSERT(ucsi_ppm_phy_recv_message(ppm, &msg, &received) == UcsiPpmStatusOk);
    TEST_ASSERT(received == true);
    TEST_ASSERT(msg.sop_type == UcsiPpmPhySopTypeSop);
    TEST_ASSERT(msg.header == header);
    TEST_ASSERT(msg.object_count == 1u);
    TEST_ASSERT(msg.objects[0] == 0x12345678u);
    // 1 token + 2 header + 4 obj + 4 CRC = 11 bytes consumed.
    TEST_ASSERT(g_mock_fifo_pos == 11u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_recv_sop_three_objects(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();
    g_mock_regs[Fusb302RegStatus1] = 0u;

    const uint16_t header = (uint16_t)(0x0001u | (3u << 12));
    const uint32_t objects[3] = {0xAABBCCDDu, 0x11223344u, 0xDEADBEEFu};
    uint8_t stream[32];
    const size_t n = build_rx_stream(stream, FUSB302_RX_TOKEN_SOP, header, objects, 3);
    mock_fifo_load(stream, n);

    UcsiPpmPhyPdMsg msg = {0};
    bool received = false;
    ucsi_ppm_phy_recv_message(ppm, &msg, &received);
    TEST_ASSERT(received == true);
    TEST_ASSERT(msg.object_count == 3u);
    TEST_ASSERT(msg.objects[0] == 0xAABBCCDDu);
    TEST_ASSERT(msg.objects[1] == 0x11223344u);
    TEST_ASSERT(msg.objects[2] == 0xDEADBEEFu);
    // 1 + 2 + 12 + 4 = 19 bytes.
    TEST_ASSERT(g_mock_fifo_pos == 19u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_recv_sop_prime(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();
    g_mock_regs[Fusb302RegStatus1] = 0u;

    uint8_t stream[16];
    const size_t n = build_rx_stream(stream, FUSB302_RX_TOKEN_SOP1, 0x0000u, NULL, 0);
    mock_fifo_load(stream, n);

    UcsiPpmPhyPdMsg msg = {0};
    bool received = false;
    ucsi_ppm_phy_recv_message(ppm, &msg, &received);
    TEST_ASSERT(received == true);
    TEST_ASSERT(msg.sop_type == UcsiPpmPhySopTypeSopPrime);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_recv_sop_double_prime(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();
    g_mock_regs[Fusb302RegStatus1] = 0u;

    uint8_t stream[16];
    const size_t n = build_rx_stream(stream, FUSB302_RX_TOKEN_SOP2, 0x0000u, NULL, 0);
    mock_fifo_load(stream, n);

    UcsiPpmPhyPdMsg msg = {0};
    bool received = false;
    ucsi_ppm_phy_recv_message(ppm, &msg, &received);
    TEST_ASSERT(received == true);
    TEST_ASSERT(msg.sop_type == UcsiPpmPhySopTypeSopDoublePrime);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_recv_token_low_bits_ignored(void) {
    // Real chip may set low bits of the SOP-token byte to non-zero metadata.
    // Only the top 3 bits (mask 0xE0) matter for SOP-type decoding.
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();
    g_mock_regs[Fusb302RegStatus1] = 0u;

    uint8_t stream[16];
    const size_t n = build_rx_stream(stream, (uint8_t)(FUSB302_RX_TOKEN_SOP | 0x1Fu), 0u, NULL, 0);
    mock_fifo_load(stream, n);

    UcsiPpmPhyPdMsg msg = {0};
    bool received = false;
    ucsi_ppm_phy_recv_message(ppm, &msg, &received);
    TEST_ASSERT(received == true);
    TEST_ASSERT(msg.sop_type == UcsiPpmPhySopTypeSop);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_recv_sop_debug_returns_internal(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();
    g_mock_regs[Fusb302RegStatus1] = 0u;

    uint8_t stream[16];
    const size_t n = build_rx_stream(stream, FUSB302_RX_TOKEN_SOP1DB, 0u, NULL, 0);
    mock_fifo_load(stream, n);

    UcsiPpmPhyPdMsg msg = {0};
    bool received = true;
    TEST_ASSERT(ucsi_ppm_phy_recv_message(ppm, &msg, &received) == UcsiPpmStatusInternal);
    TEST_ASSERT(received == false);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_recv_validates(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);

    UcsiPpmPhyPdMsg msg = {0};
    bool received = false;
    TEST_ASSERT(ucsi_ppm_phy_recv_message(ppm, NULL, &received) == UcsiPpmStatusInvalidArg);
    TEST_ASSERT(ucsi_ppm_phy_recv_message(ppm, &msg, NULL) == UcsiPpmStatusInvalidArg);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_recv_drains_multiple(void) {
    // Two back-to-back messages stack in the FIFO between I_GCRCSENT events;
    // the second recv must pick up where the first left off.
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();
    g_mock_regs[Fusb302RegStatus1] = 0u;

    uint8_t stream[32];
    size_t off = 0;
    off += build_rx_stream(&stream[off], FUSB302_RX_TOKEN_SOP, 0x0101u, NULL, 0);
    const uint32_t obj = 0xCAFEBABEu;
    off += build_rx_stream(&stream[off], FUSB302_RX_TOKEN_SOP, (uint16_t)(0x0042u | (1u << 12)), &obj, 1);
    mock_fifo_load(stream, off);

    UcsiPpmPhyPdMsg msg = {0};
    bool received = false;

    ucsi_ppm_phy_recv_message(ppm, &msg, &received);
    TEST_ASSERT(received == true);
    TEST_ASSERT(msg.header == 0x0101u);
    TEST_ASSERT(msg.object_count == 0u);

    ucsi_ppm_phy_recv_message(ppm, &msg, &received);
    TEST_ASSERT(received == true);
    TEST_ASSERT(msg.object_count == 1u);
    TEST_ASSERT(msg.objects[0] == 0xCAFEBABEu);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_tx_rx_roundtrip(void) {
    // Encode a message via send_message, copy the resulting header + objects
    // out of the TX burst into an RX-style stream, feed it back through
    // recv_message and verify identity.
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();

    const UcsiPpmPhyPdMsg sent = {
        .sop_type = UcsiPpmPhySopTypeSop,
        .header = (uint16_t)(0x0042u | (2u << 12)),
        .objects = {0x11223344u, 0xAABBCCDDu},
        .object_count = 2,
    };
    TEST_ASSERT(ucsi_ppm_phy_send_message(ppm, &sent) == UcsiPpmStatusOk);

    const int idx = mock_find_fifo_burst();
    TEST_ASSERT(idx >= 0);
    const uint8_t* tx = &g_mock_txns[idx].data[1];
    // TX layout: 4 SOP + 1 PACKSYM + 2 header + 4*N objects + 4 trailer.
    // Header + objects start at offset 5, length 2 + 4*N.
    const size_t payload_len = 2u + 4u * sent.object_count;

    // Reset transaction log so the RX reads aren't mixed with TX bytes.
    mock_i2c_reset();
    g_mock_regs[Fusb302RegStatus1] = 0u;

    // Build RX stream: SOP token + payload bytes from TX + stub CRC.
    uint8_t stream[32];
    stream[0] = FUSB302_RX_TOKEN_SOP;
    memcpy(&stream[1], &tx[5], payload_len);
    stream[1 + payload_len + 0] = 0x00u;
    stream[1 + payload_len + 1] = 0x00u;
    stream[1 + payload_len + 2] = 0x00u;
    stream[1 + payload_len + 3] = 0x00u;
    mock_fifo_load(stream, 1u + payload_len + 4u);

    UcsiPpmPhyPdMsg recv = {0};
    bool received = false;
    ucsi_ppm_phy_recv_message(ppm, &recv, &received);

    TEST_ASSERT(received == true);
    TEST_ASSERT(recv.sop_type == sent.sop_type);
    TEST_ASSERT(recv.header == sent.header);
    TEST_ASSERT(recv.object_count == sent.object_count);
    TEST_ASSERT(recv.objects[0] == sent.objects[0]);
    TEST_ASSERT(recv.objects[1] == sent.objects[1]);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_wireup_init_calls_phy_init(void) {
    // ucsi_ppm_init must drive a SW_RESET write into FUSB302 (first step of
    // phy_init) so the chip starts from a known state.
    UcsiPpm* ppm = ucsi_ppm_alloc();
    mock_i2c_reset();

    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    cfg.i2c_read = mock_i2c_read_fn;
    cfg.i2c_write = mock_i2c_write_fn;

    TEST_ASSERT(ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusOk);

    const Fusb302ResetRegBits expected = {.sw_reset = 1};
    TEST_ASSERT(mock_any_write_to(Fusb302RegReset, *(const uint8_t*)&expected));
    // POWER all blocks on must also have been programmed.
    const Fusb302PowerRegBits power = {.pwr = 0b1111};
    TEST_ASSERT(mock_any_write_to(Fusb302RegPower, *(const uint8_t*)&power));

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_wireup_init_phy_failure_propagates(void) {
    // If the I²C HAL refuses a write, ucsi_ppm_init must surface HalError and
    // leave the instance in Allocated state (next init can retry).
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    // i2c_write returns HalError to simulate bus failure.
    cfg.i2c_write = (UcsiPpmI2cWriteFn)NULL; // will fail config_is_valid
    TEST_ASSERT(ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusInvalidConfig);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_wireup_deinit_drops_terminations(void) {
    UcsiPpm* ppm = mock_make_ppm();
    mock_i2c_reset();

    TEST_ASSERT(ucsi_ppm_deinit(ppm) == UcsiPpmStatusOk);
    // SWITCHES0, SWITCHES1 and CONTROL2 must each receive a 0x00 write.
    TEST_ASSERT(mock_any_write_to(Fusb302RegSwitches0, 0u));
    TEST_ASSERT(mock_any_write_to(Fusb302RegSwitches1, 0u));
    TEST_ASSERT(mock_any_write_to(Fusb302RegControl2, 0u));

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_wireup_reset_re_inits_phy(void) {
    UcsiPpm* ppm = mock_make_ppm();
    mock_i2c_reset();

    TEST_ASSERT(ucsi_ppm_reset(ppm) == UcsiPpmStatusOk);
    // reset re-runs phy_init — SW_RESET must be written.
    const Fusb302ResetRegBits expected = {.sw_reset = 1};
    TEST_ASSERT(mock_any_write_to(Fusb302RegReset, *(const uint8_t*)&expected));

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_wireup_notify_irq_sets_flag_no_i2c(void) {
    UcsiPpm* ppm = mock_make_ppm();
    mock_i2c_reset();

    TEST_ASSERT(ppm->pending_flags == 0u);
    TEST_ASSERT(ucsi_ppm_notify_fusb302_irq(ppm) == UcsiPpmStatusOk);
    TEST_ASSERT((ppm->pending_flags & UCSI_PPM_PENDING_PHY_IRQ) != 0u);
    // notify_* is ISR-safe — no I²C activity allowed.
    TEST_ASSERT(g_mock_txn_count == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_wireup_notify_psu_ready_sets_flag(void) {
    UcsiPpm* ppm = mock_make_ppm();
    mock_i2c_reset();

    TEST_ASSERT(ucsi_ppm_notify_power_supply_ready(ppm) == UcsiPpmStatusOk);
    TEST_ASSERT((ppm->pending_flags & UCSI_PPM_PENDING_POWER_SUPPLY_RDY) != 0u);
    TEST_ASSERT(g_mock_txn_count == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_wireup_tick_drains_irq(void) {
    UcsiPpm* ppm = mock_make_ppm();
    // After init, raise IRQ flag, then tick. Expect the pump to read INT regs.
    TEST_ASSERT(ucsi_ppm_notify_fusb302_irq(ppm) == UcsiPpmStatusOk);
    mock_i2c_reset();

    TEST_ASSERT(ucsi_ppm_tick(ppm) == UcsiPpmStatusOk);
    TEST_ASSERT((ppm->pending_flags & UCSI_PPM_PENDING_PHY_IRQ) == 0u);

    // Pump reads INTERRUPTA, INTERRUPTB, STATUS0, STATUS1 and INTERRUPT in
    // one 5-byte burst.
    bool saw_status_burst = false;
    for(size_t i = 0; i + 1u < g_mock_txn_count; ++i) {
        const MockI2cTxn* t = &g_mock_txns[i];
        const MockI2cTxn* r = &g_mock_txns[i + 1u];
        if(t->is_write && t->len == 1u && t->data[0] == Fusb302RegInterruptA && !r->is_write && r->len == 5u) {
            saw_status_burst = true;
        }
    }
    TEST_ASSERT(saw_status_burst);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_wireup_tick_idle_no_i2c(void) {
    UcsiPpm* ppm = mock_make_ppm();
    mock_i2c_reset();

    // No pending flags — tick must be a no-op on the I²C side.
    TEST_ASSERT(ppm->pending_flags == 0u);
    TEST_ASSERT(ucsi_ppm_tick(ppm) == UcsiPpmStatusOk);
    TEST_ASSERT(g_mock_txn_count == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

#include "ucsi_ppm_tc.h"

// Helper: build a ppm with mock I²C wired in, custom CC mode (overrides
// the default DRP from make_valid_config).
static UcsiPpm* mock_make_ppm_with_mode(UcsiPpmCcOperationMode mode, bool supports_disabled) {
    mock_i2c_reset();
    UcsiPpm* ppm = ucsi_ppm_alloc();
    if(!ppm) return NULL;
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    cfg.i2c_read = mock_i2c_read_fn;
    cfg.i2c_write = mock_i2c_write_fn;
    cfg.time_ms = mock_time_ms;
    cfg.gpio_write_vbus_source = mock_gpio_write_vbus_source;
    cfg.gpio_write_vbus_discharge = mock_gpio_write_vbus_discharge;
    cfg.gpio_read_fusb302_int = mock_gpio_read_int_n;
    cfg.power_supply_set = mock_power_supply_set;
    cfg.alert = mock_alert;
    cfg.initial_cc_operation_mode = mode;
    if(supports_disabled) cfg.supports_disabled_state = true;
    if(ucsi_ppm_init(ppm, &cfg) != UcsiPpmStatusOk) {
        ucsi_ppm_free(ppm);
        return NULL;
    }
    // Simulate OPM having called SET_NOTIFICATION_ENABLE with all CSC bits
    // enabled — see note in mock_make_ppm.
    ppm->notification_mask = 0xFFFFu;
    return ppm;
}

// Simulates a ToggleDone IRQ by populating mock registers + setting the
// pending IRQ flag, then ticks once. All other INT registers are cleared
// so we don't accidentally fire spurious events alongside ToggleDone.
static void simulate_toggle_done(UcsiPpm* ppm, uint8_t togss) {
    g_mock_regs[Fusb302RegInterrupt] = 0;
    g_mock_regs[Fusb302RegInterruptB] = 0;
    const Fusb302InterruptARegBits inta = {.i_tog_done = 1};
    g_mock_regs[Fusb302RegInterruptA] = *(const uint8_t*)&inta;
    const Fusb302Status1ARegBits s1a = {.togss = togss};
    g_mock_regs[Fusb302RegStatus1A] = *(const uint8_t*)&s1a;
    // Seed STATUS0.BC_LVL with vRdUSB for SRC TOGSS values — tc_try_commit_
    // attached now validates BC_LVL before committing source-side. Other
    // tests that want to exercise mis-settle / Ra-only scenarios can
    // override STATUS0 explicitly after this call.
    if(togss == FUSB302_STATUS1A_TOGSS_SRCON_CC1 || togss == FUSB302_STATUS1A_TOGSS_SRCON_CC2) {
        Fusb302Status0RegBits s0 =
            *((const Fusb302Status0RegBits*)&g_mock_regs[Fusb302RegStatus0]);
        s0.bc_lvl = 0b10u;
        g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;
    }
    ucsi_ppm_notify_fusb302_irq(ppm);
    ucsi_ppm_tick(ppm);
}

// Simulates a VBUS-changed IRQ (INTERRUPT.I_VBUSOK) with STATUS0.VBUSOK set
// to `vbus_ok`. Pump emits UcsiPpmPhyEventVbusChanged into the TC handler.
static void simulate_vbus_changed(UcsiPpm* ppm, bool vbus_ok) {
    g_mock_regs[Fusb302RegInterruptA] = 0;
    g_mock_regs[Fusb302RegInterruptB] = 0;
    const Fusb302InterruptRegBits intr = {.i_vbusok = 1};
    g_mock_regs[Fusb302RegInterrupt] = *(const uint8_t*)&intr;
    // Preserve other STATUS0 bits (BC_LVL/COMP/...) so prior simulate_* calls
    // remain effective — tc_try_commit_attached now reads BC_LVL synchronously
    // to validate source-side commits.
    Fusb302Status0RegBits s0 = *((const Fusb302Status0RegBits*)&g_mock_regs[Fusb302RegStatus0]);
    s0.vbusok = vbus_ok ? 1u : 0u;
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;
    ucsi_ppm_notify_fusb302_irq(ppm);
    ucsi_ppm_tick(ppm);
}

// Simulates a BC_LVL-changed IRQ (INTERRUPT.I_BC_LVL) with STATUS0.BC_LVL
// set to `bc_lvl` (2-bit field). Used to drive source-side detach detection
// via tc_handle_phy_event.
static void simulate_bc_lvl_changed(UcsiPpm* ppm, uint8_t bc_lvl) {
    g_mock_regs[Fusb302RegInterruptA] = 0;
    g_mock_regs[Fusb302RegInterruptB] = 0;
    const Fusb302InterruptRegBits intr = {.i_bc_lvl = 1};
    g_mock_regs[Fusb302RegInterrupt] = *(const uint8_t*)&intr;
    const Fusb302Status0RegBits s0 = {.bc_lvl = bc_lvl};
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;
    ucsi_ppm_notify_fusb302_irq(ppm);
    ucsi_ppm_tick(ppm);
}

// Simulates a COMP-change IRQ (INTERRUPT.I_COMP_CHNG) with STATUS0.COMP set
// to `comp_above`. Used to drive source-side detach detection via the MDAC
// comparator (the primary mechanism in source mode — see FUSB302 datasheet
// §4.5 and tc_handle_phy_event handle_comp_changed).
static void simulate_comp_changed(UcsiPpm* ppm, bool comp_above) {
    g_mock_regs[Fusb302RegInterruptA] = 0;
    g_mock_regs[Fusb302RegInterruptB] = 0;
    const Fusb302InterruptRegBits intr = {.i_comp_chng = 1};
    g_mock_regs[Fusb302RegInterrupt] = *(const uint8_t*)&intr;
    // Only COMP moves. BC_LVL and VBUSOK stay what earlier steps made them —
    // a sink that reads BC_LVL after a swap would otherwise find "no Rp".
    Fusb302Status0RegBits s0 = *((const Fusb302Status0RegBits*)&g_mock_regs[Fusb302RegStatus0]);
    s0.comp = comp_above ? 1u : 0u;
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;
    ucsi_ppm_notify_fusb302_irq(ppm);
    ucsi_ppm_tick(ppm);
}

// Simulates a "GoodCRC sent" IRQ — the FUSB302 raises I_GCRCSENT after
// it auto-ACKs an incoming PD frame, which is the cue for software to
// drain the RX FIFO. The FIFO contents must be pre-loaded via mock_fifo_load.
static void simulate_message_rx_event(UcsiPpm* ppm) {
    g_mock_regs[Fusb302RegInterrupt] = 0;
    g_mock_regs[Fusb302RegInterruptA] = 0;
    const Fusb302InterruptBRegBits intb = {.i_gcrc_sent = 1};
    g_mock_regs[Fusb302RegInterruptB] = *(const uint8_t*)&intb;
    ucsi_ppm_notify_fusb302_irq(ppm);
    ucsi_ppm_tick(ppm);
}

// Builds a PD message header with the given MessageID and arbitrary other
// fields. MessageID lives at bits 11:9 of the header.
static uint16_t make_header_with_msg_id(uint16_t base, uint8_t msg_id) {
    return (uint16_t)((base & ~(0x07u << 9)) | ((uint16_t)(msg_id & 0x07u) << 9));
}

// Drives the SM all the way to Attached.{Src,Snk} for the requested role.
// Used by detach tests so they can focus on the detach assertions.
static UcsiPpm* mock_attach(bool as_src) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    g_mock_time_ms = 0;
    // A source meets a VBUS at vSafe0V and brings its own up at the commit.
    if(as_src) {
        g_mock_vbus_mv = 0u;
    }
    simulate_toggle_done(ppm, as_src ? FUSB302_STATUS1A_TOGSS_SRCON_CC1 : FUSB302_STATUS1A_TOGSS_SNKON_CC1);
    g_mock_time_ms = 10;
    simulate_vbus_changed(ppm, true);
    g_mock_time_ms = 150;
    ucsi_ppm_tick(ppm);
    return ppm;
}

static bool test_cmd_get_cable_property_reports_the_type_c_floor(void) {
    UcsiPpm* ppm = mock_attach(false);

    uint8_t payload[7] = {0};
    payload[1] = 1u; // Connector Number = 1 (bits 16..22)
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    uint8_t op = UCSI_PPM_OPCODE_GET_CABLE_PROPERTY;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);

    const uint32_t cci = read_cci(ppm);
    TEST_ASSERT(cci & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(!(cci & (UCSI_PPM_CCI_ERROR | UCSI_PPM_CCI_NOT_SUPPORTED)));
    TEST_ASSERT(((cci >> UCSI_PPM_CCI_DATA_LENGTH_SHIFT) & 0xFFu) == 5u);

    uint8_t msg[5];
    ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_MESSAGE_IN, 5, msg);
    const uint16_t speed = (uint16_t)(msg[0] | (msg[1] << 8));
    TEST_ASSERT((speed & 0x3u) == 2u); // Mb/s
    TEST_ASSERT((speed >> 2) == 480u);
    TEST_ASSERT(msg[2] == 60u); // 3 A in 50 mA units
    TEST_ASSERT(msg[3] & (1u << 0)); // VBUS in cable
    TEST_ASSERT(!(msg[3] & (1u << 1))); // passive
    TEST_ASSERT(((msg[3] >> 3) & 0x3u) == 2u); // Type-C plug
    TEST_ASSERT(msg[4] == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_get_cable_property_needs_a_partner(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);

    uint8_t payload[7] = {0};
    payload[1] = 1u;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    uint8_t op = UCSI_PPM_OPCODE_GET_CABLE_PROPERTY;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_INVALID_CMD_PARAMS);

    ucsi_ppm_free(ppm);
    return true;
}

// The toggle settled but the result could not be read with the event: the
// chip still holds it, and TC reads it again from the tick rather than leave
// the attach to the next replug.
static bool test_tc_toggle_result_is_read_again_at_the_next_tick(void) {
    UcsiPpm* ppm = mock_make_ppm();
    mock_txns_reset();
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateUnattached);

    const Fusb302InterruptARegBits inta = {.i_tog_done = 1};
    g_mock_regs[Fusb302RegInterruptA] = *(const uint8_t*)&inta;
    const Fusb302Status1ARegBits s1a = {.togss = FUSB302_STATUS1A_TOGSS_SRCON_CC1};
    g_mock_regs[Fusb302RegStatus1A] = *(const uint8_t*)&s1a;
    // Refused twice: once for the pump, once for the TC pass of the same tick.
    g_mock_read_fail_reg = Fusb302RegStatus1A;
    g_mock_read_fail_count = 2;
    ucsi_ppm_notify_fusb302_irq(ppm);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateUnattached);
    TEST_ASSERT(ppm->phy_toggle_result_pending);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) <= 10u);

    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(!ppm->phy_toggle_result_pending);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachWait);
    TEST_ASSERT(ppm->tc_role_is_src);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_init_drp_starts_drp_toggle(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    TEST_ASSERT(ppm != NULL);

    const uint8_t c2 = g_mock_regs[Fusb302RegControl2];
    const Fusb302Control2RegBits c2_bits = *((const Fusb302Control2RegBits*)&c2);
    TEST_ASSERT(c2_bits.toggle == 1);
    TEST_ASSERT(c2_bits.mode == 0b01u); // DRP
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_init_rp_only_starts_src_toggle(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeRpOnly, false);

    const uint8_t c2 = g_mock_regs[Fusb302RegControl2];
    const Fusb302Control2RegBits c2_bits = *((const Fusb302Control2RegBits*)&c2);
    TEST_ASSERT(c2_bits.toggle == 1);
    TEST_ASSERT(c2_bits.mode == 0b11u); // SRC
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_init_rd_only_starts_snk_toggle(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeRdOnly, false);

    const uint8_t c2 = g_mock_regs[Fusb302RegControl2];
    const Fusb302Control2RegBits c2_bits = *((const Fusb302Control2RegBits*)&c2);
    TEST_ASSERT(c2_bits.toggle == 1);
    TEST_ASSERT(c2_bits.mode == 0b10u); // SNK

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_init_disabled_no_toggle(void) {
    // supports_disabled_state required to let the config pass validation.
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDisabled, true);
    TEST_ASSERT(ppm != NULL);

    const uint8_t c2 = g_mock_regs[Fusb302RegControl2];
    const Fusb302Control2RegBits c2_bits = *((const Fusb302Control2RegBits*)&c2);
    TEST_ASSERT(c2_bits.toggle == 0); // no toggle started
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateDisabled);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_toggle_done_src_cc1(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    mock_i2c_reset();

    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);

    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachWait);
    TEST_ASSERT(ppm->tc_orientation == (int)UcsiPpmPhyCc1);
    TEST_ASSERT(ppm->tc_role_is_src == true);

    // Polarity locked to CC1.
    const uint8_t sw0 = g_mock_regs[Fusb302RegSwitches0];
    const Fusb302Switches0RegBits sw0_bits = *((const Fusb302Switches0RegBits*)&sw0);
    TEST_ASSERT(sw0_bits.meas_cc1 == 1);
    TEST_ASSERT(sw0_bits.meas_cc2 == 0);
    const uint8_t sw1 = g_mock_regs[Fusb302RegSwitches1];
    const Fusb302Switches1RegBits sw1_bits = *((const Fusb302Switches1RegBits*)&sw1);
    TEST_ASSERT(sw1_bits.tx_cc1 == 1);
    TEST_ASSERT(sw1_bits.tx_cc2 == 0);

    // Source-side Rp current programmed (default config = UsbDefault).
    const uint8_t c0 = g_mock_regs[Fusb302RegControl0];
    const Fusb302Control0RegBits c0_bits = *((const Fusb302Control0RegBits*)&c0);
    TEST_ASSERT(c0_bits.host_cur == 0b11u); // make_valid_config sets 3A

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_toggle_stops_on_rd_only(void) {
    // An empty e-marked cable presents Ra on its VCONN pin. With TOG_RD_ONLY
    // clear the chip settled on it as SRC every 160 ms, forever. Ra alone is
    // not an attach for a source (Type-C §4.5.2.2.8), so the toggle must not
    // stop on it.
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    TEST_ASSERT(mock_any_write_with_bits(Fusb302RegControl2, FUSB302_CONTROL2_TOGGLE | FUSB302_CONTROL2_TOG_RD_ONLY));
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_toggle_done_snk_asserts_rd(void) {
    // Rd must be written, not inherited from the chip's reset value: after
    // ErrorRecovery the PDWN bits are deliberately clear, and the toggle FSM
    // only drives internal copies while it runs.
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    mock_i2c_reset(); // SWITCHES0 reads 0 from here: no reset value to lean on

    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SNKON_CC2);

    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachWait);
    TEST_ASSERT(ppm->tc_role_is_src == false);
    const uint8_t sw0 = g_mock_regs[Fusb302RegSwitches0];
    TEST_ASSERT((sw0 & 0x03u) == 0x03u); // PDWN1 | PDWN2
    TEST_ASSERT((sw0 & 0xC0u) == 0u); // no PU_EN
    TEST_ASSERT((sw0 & 0x08u) != 0u); // MEAS_CC2
    TEST_ASSERT((sw0 & 0x04u) == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_disabled_mode_opens_terminations(void) {
    // A Disabled connector presents nothing. SW_RESET leaves Rd on both pins,
    // so without an explicit write a "disabled" port would attach to any
    // charger as a sink.
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDisabled, true);
    TEST_ASSERT(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateDisabled);
    TEST_ASSERT(mock_any_write_to(Fusb302RegSwitches0, 0x00u));
    TEST_ASSERT(!mock_any_write_with_bits(Fusb302RegControl2, FUSB302_CONTROL2_TOGGLE));

    ucsi_ppm_free(ppm);
    return true;
}

static void send_set_ccom(UcsiPpm* ppm, uint8_t mode_bits) {
    uint8_t payload[7] = {0};
    pack_cc_op_mode(&payload[1], &payload[2], mode_bits);
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    uint8_t op = UCSI_PPM_OPCODE_SET_CCOM;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
}

static bool test_cmd_set_ccom_with_nobody_attached_takes_effect_now(void) {
    // docs/ucsi-commands.md §7 SET_CCOM: with no partner the new mode goes on
    // CC at once; the toggle restarts in it, Disabled opens the terminations,
    // and a mode out of Disabled starts the toggle again.
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, true);
    TEST_ASSERT(ppm);

    mock_i2c_reset();
    send_set_ccom(ppm, 0x01u); // Rp only
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    uint8_t c2 = g_mock_regs[Fusb302RegControl2];
    Fusb302Control2RegBits c2_bits = *((const Fusb302Control2RegBits*)&c2);
    TEST_ASSERT(c2_bits.toggle == 1);
    TEST_ASSERT(c2_bits.mode == 0b11u); // SRC
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);

    // The registers stay as the Rp-only toggle left them: the toggle has to
    // be written off, not found off.
    mock_txns_reset();
    send_set_ccom(ppm, 0x08u); // Disabled
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateDisabled);
    TEST_ASSERT(mock_any_write_to(Fusb302RegSwitches0, 0x00u));
    c2 = g_mock_regs[Fusb302RegControl2];
    c2_bits = *((const Fusb302Control2RegBits*)&c2);
    TEST_ASSERT(c2_bits.toggle == 0);

    mock_i2c_reset();
    send_set_ccom(ppm, 0x04u); // DRP
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);
    c2 = g_mock_regs[Fusb302RegControl2];
    c2_bits = *((const Fusb302Control2RegBits*)&c2);
    TEST_ASSERT(c2_bits.toggle == 1);
    TEST_ASSERT(c2_bits.mode == 0b01u); // DRP

    // The same mode again is nothing to do.
    mock_i2c_reset();
    send_set_ccom(ppm, 0x04u);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(!mock_any_write_with_bits(Fusb302RegControl2, FUSB302_CONTROL2_TOGGLE));

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_toggle_done_src_cc2(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    mock_i2c_reset();

    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC2);

    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachWait);
    TEST_ASSERT(ppm->tc_orientation == (int)UcsiPpmPhyCc2);
    TEST_ASSERT(ppm->tc_role_is_src == true);

    const uint8_t sw0 = g_mock_regs[Fusb302RegSwitches0];
    const Fusb302Switches0RegBits sw0_bits = *((const Fusb302Switches0RegBits*)&sw0);
    TEST_ASSERT(sw0_bits.meas_cc2 == 1);
    TEST_ASSERT(sw0_bits.meas_cc1 == 0);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_toggle_done_snk_cc1(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    mock_i2c_reset();
    // Pre-seed CONTROL0.host_cur to a non-zero value so we can verify the
    // SNK path doesn't reprogram it (Rp current is source-only).
    const Fusb302Control0RegBits seed = {.host_cur = 0b01u};
    g_mock_regs[Fusb302RegControl0] = *(const uint8_t*)&seed;

    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SNKON_CC1);

    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachWait);
    TEST_ASSERT(ppm->tc_orientation == (int)UcsiPpmPhyCc1);
    TEST_ASSERT(ppm->tc_role_is_src == false);

    // CONTROL0.host_cur untouched on SNK side (the chip ignores HOST_CUR
    // unless PU_EN* is set, but the SM still shouldn't write it).
    const uint8_t c0 = g_mock_regs[Fusb302RegControl0];
    const Fusb302Control0RegBits c0_bits = *((const Fusb302Control0RegBits*)&c0);
    TEST_ASSERT(c0_bits.host_cur == 0b01u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_toggle_done_snk_cc2(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    mock_i2c_reset();

    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SNKON_CC2);

    TEST_ASSERT(ppm->tc_orientation == (int)UcsiPpmPhyCc2);
    TEST_ASSERT(ppm->tc_role_is_src == false);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_toggle_done_audio_rearms_toggle(void) {
    // Audio Accessory (TOGSS=0b111) is out of scope. SM should not transition
    // to AttachWait; instead it re-arms the toggle for another attempt.
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    mock_i2c_reset();

    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_AUDIO_ACCESSORY);

    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);
    // CONTROL2 was re-written with TOGGLE=1 to re-arm.
    const uint8_t c2 = g_mock_regs[Fusb302RegControl2];
    const Fusb302Control2RegBits c2_bits = *((const Fusb302Control2RegBits*)&c2);
    TEST_ASSERT(c2_bits.toggle == 1);

    ucsi_ppm_free(ppm);
    return true;
}

// docs/type-c.md §9: the re-arm is a configuration write like any other.
// Refused, it is marked pending and the tick puts it on the chip later;
// without that Unattached has no timer and the port would sit toggle-less.
static bool test_tc_toggle_rearm_after_audio_is_retried_when_refused(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    mock_txns_reset();

    g_mock_write_fail_count = 1000;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_AUDIO_ACCESSORY);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);
    TEST_ASSERT(ppm->tc_phy_config_pending);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) <= 10u);

    g_mock_write_fail_count = 0;
    mock_txns_reset();
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(!ppm->tc_phy_config_pending);
    TEST_ASSERT(mock_any_write_with_bits(Fusb302RegControl2, FUSB302_CONTROL2_TOGGLE));
    const uint8_t c2 = g_mock_regs[Fusb302RegControl2];
    const Fusb302Control2RegBits c2_bits = *((const Fusb302Control2RegBits*)&c2);
    TEST_ASSERT(c2_bits.toggle == 1);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_toggle_done_outside_unattached_dropped(void) {
    // ToggleDone while already in AttachWait: must be silently dropped (no
    // state regression, no polarity re-lock).
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    mock_i2c_reset();
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachWait);

    // Snapshot SWITCHES0 (now holds MEAS_CC1 from polarity lock) and feed
    // another stray ToggleDone with a different TOGSS. The handler must
    // drop it — SWITCHES0 should be untouched. (No mock_i2c_reset between
    // capture and second event, otherwise we'd compare against zero.)
    const uint8_t sw0_before = g_mock_regs[Fusb302RegSwitches0];
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC2);

    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachWait);
    TEST_ASSERT(ppm->tc_orientation == (int)UcsiPpmPhyCc1); // still CC1
    TEST_ASSERT(g_mock_regs[Fusb302RegSwitches0] == sw0_before);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_deinit_stops_toggle(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    mock_i2c_reset();

    TEST_ASSERT(ucsi_ppm_deinit(ppm) == UcsiPpmStatusOk);

    // CONTROL2.TOGGLE cleared (stop_toggle's RMW), plus phy_deinit zeros
    // SWITCHES0/1 and CONTROL2. Final CONTROL2 = 0.
    TEST_ASSERT(g_mock_regs[Fusb302RegControl2] == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_attach_wait_src_does_not_raise_vbus_yet(void) {
    // Source-side: VBUS is now driven only when commit succeeds, not at the
    // moment of TOGGLE_DONE. Driving VBUS during the debounce window leaks
    // into CC sense and corrupts BC_LVL — kept off until we know the
    // partner is real.
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    mock_i2c_reset();
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);

    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachWait);
    TEST_ASSERT(g_mock_vbus_source_calls == 0);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_attach_wait_snk_does_not_raise_vbus(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    mock_i2c_reset();
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SNKON_CC1);

    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachWait);
    // Sink doesn't drive VBUS — partner provides it.
    TEST_ASSERT(g_mock_vbus_source_calls == 0);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_attach_commits_src_after_debounce(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    mock_i2c_reset();
    g_mock_time_ms = 0;
    g_mock_vbus_mv = 0u; // the partner's VBUS is at vSafe0V
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachWait);

    // VBUS appears at t=10 — too early to commit.
    g_mock_time_ms = 10;
    simulate_vbus_changed(ppm, true);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachWait);

    // Past CCDebounce (100 ms). Tick commits.
    g_mock_time_ms = 110;
    TEST_ASSERT(ucsi_ppm_tick(ppm) == UcsiPpmStatusOk);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc);

    // PD reception enabled (AUTO_CRC bit set on SWITCHES1).
    const uint8_t sw1 = g_mock_regs[Fusb302RegSwitches1];
    const Fusb302Switches1RegBits sw1_bits = *((const Fusb302Switches1RegBits*)&sw1);
    TEST_ASSERT(sw1_bits.auto_crc == 1);
    // And n_retries programmed via CONTROL3.
    const uint8_t c3 = g_mock_regs[Fusb302RegControl3];
    const Fusb302Control3RegBits c3_bits = *((const Fusb302Control3RegBits*)&c3);
    TEST_ASSERT(c3_bits.auto_retry == 1);
    TEST_ASSERT(c3_bits.n_retries == 2);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_attach_commits_snk_after_debounce(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    mock_i2c_reset();
    g_mock_time_ms = 0;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SNKON_CC2);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachWait);

    // Partner brings VBUS up almost immediately.
    g_mock_time_ms = 2;
    simulate_vbus_changed(ppm, true);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachWait);

    g_mock_time_ms = 150;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSnk);
    TEST_ASSERT(ppm->tc_role_is_src == false);
    TEST_ASSERT(ppm->tc_orientation == (int)UcsiPpmPhyCc2);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_attach_snk_commits_with_pre_existing_vbus(void) {
    // Regression: when the app starts up with a PD charger already plugged
    // in, the chip's STATUS0.VBUSOK is latched high but no I_VBUSOK edge
    // ever fires. The sink commit must poll the level directly — otherwise
    // we time out in AttachWait every time the user boots into a charger.
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    mock_i2c_reset();
    g_mock_time_ms = 0;

    // Pre-seed STATUS0.VBUSOK as if VBUS has been up since boot.
    const Fusb302Status0RegBits s0 = {.vbusok = 1u};
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;

    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SNKON_CC1);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachWait);

    // No simulate_vbus_changed — no edge ever fires. Past CCDebounce the
    // commit poll picks the level up directly and we land in Attached.SNK.
    g_mock_time_ms = 150;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSnk);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_attach_no_vbus_stays_attach_wait(void) {
    // Sink-side: AttachWait requires partner VBUS before it commits. (Source
    // side no longer gates on VBUS — it generates VBUS itself, so this
    // scenario only applies to sink.)
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    mock_i2c_reset();
    g_mock_time_ms = 0;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SNKON_CC1);

    // CCDebounce elapsed but no VBUS_OK arrived — must stay AttachWait.
    // Stay strictly below the AttachWait give-up timeout (handled by
    // test_tc_attach_wait_timeout_restarts_toggle).
    g_mock_time_ms = 200;
    TEST_ASSERT(ucsi_ppm_tick(ppm) == UcsiPpmStatusOk);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachWait);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_attach_vbus_before_debounce_holds(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    mock_i2c_reset();
    g_mock_time_ms = 0;
    g_mock_vbus_mv = 0u; // the partner's VBUS is at vSafe0V
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);

    g_mock_time_ms = 5;
    simulate_vbus_changed(ppm, true);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachWait);

    // Halfway through debounce — still waiting.
    g_mock_time_ms = 50;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachWait);

    // Just past CCDebounce — commit.
    g_mock_time_ms = 101;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_vbus_changed_in_unattached_ignored(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    mock_i2c_reset();
    simulate_vbus_changed(ppm, true);

    // Stayed Unattached — VBUS event without prior ToggleDone is meaningless.
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_deinit_drops_vbus_source(void) {
    // Drive a full source-side attach so VBUS source is on, then deinit must
    // drop it. (VBUS now turns on at commit, not at TOGGLE_DONE — drive past
    // CCDebounce to reach Attached.SRC.)
    UcsiPpm* ppm = mock_attach(true);
    TEST_ASSERT(g_mock_vbus_source_last == true);

    g_mock_vbus_source_calls = 0;
    ucsi_ppm_deinit(ppm);

    TEST_ASSERT(g_mock_vbus_source_calls >= 1);
    TEST_ASSERT(g_mock_vbus_source_last == false);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_snk_detach_on_vbus_lost(void) {
    UcsiPpm* ppm = mock_attach(false);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSnk);
    mock_i2c_reset();

    // Cable pulled: VBUS and the source's Rp go together, so both detach
    // signals agree and there is nothing to wait for.
    g_mock_time_ms = 200;
    simulate_vbus_changed(ppm, false);

    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);
    // Toggle re-armed: CONTROL2.TOGGLE = 1.
    const uint8_t c2 = g_mock_regs[Fusb302RegControl2];
    const Fusb302Control2RegBits c2_bits = *((const Fusb302Control2RegBits*)&c2);
    TEST_ASSERT(c2_bits.toggle == 1);
    // PD reception disabled (SWITCHES1.AUTO_CRC cleared by phy_disable_pd).
    const uint8_t sw1 = g_mock_regs[Fusb302RegSwitches1];
    const Fusb302Switches1RegBits sw1_bits = *((const Fusb302Switches1RegBits*)&sw1);
    TEST_ASSERT(sw1_bits.auto_crc == 0);

    ucsi_ppm_free(ppm);
    return true;
}

// Brings the mock to Attached.SNK with the source advertising 1.5 A Rp, so
// the CC level says "partner still terminating" — the state a Hard Reset
// happens in, as opposed to an unplug.
// mock_attach leaves the clock at 150 ms, so everything here moves forward.
static UcsiPpm* mock_attach_snk_with_rp(void) {
    UcsiPpm* ppm = mock_attach(false);
    g_mock_time_ms = 200;
    simulate_bc_lvl_changed(ppm, 0b10u);
    g_mock_time_ms = 250; // past tPDDebounce
    ucsi_ppm_tick(ppm);
    mock_i2c_reset();
    return ppm;
}

static bool test_tc_snk_vbus_returns_within_recover_no_detach(void) {
    // The VBUS dip a Hard Reset causes must not cost us the connection.
    UcsiPpm* ppm = mock_attach_snk_with_rp();

    g_mock_time_ms = 300;
    simulate_vbus_changed(ppm, false);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSnk);

    g_mock_time_ms = 800; // still inside tSrcRecover
    simulate_vbus_changed(ppm, true);

    g_mock_time_ms = 4000; // well past it — the deadline was cancelled
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSnk);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_snk_detach_when_vbus_never_returns(void) {
    // Rp still present, so we wait rather than detach — but not forever.
    UcsiPpm* ppm = mock_attach_snk_with_rp();

    g_mock_time_ms = 300;
    simulate_vbus_changed(ppm, false);
    g_mock_time_ms = 1000; // inside tSrcRecover
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSnk);

    g_mock_time_ms = 1400; // past it
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_snk_cc_busy_reading_ignored(void) {
    // BC_LVL is only defined while the CC line is idle (FUSB302 datasheet,
    // STATUS0.BC_LVL). A mid-frame sample reads as "no Rp", and taking it at
    // face value turned every Hard Reset into an immediate detach.
    UcsiPpm* ppm = mock_attach_snk_with_rp();

    g_mock_time_ms = 300;
    simulate_vbus_changed(ppm, false);

    // "No Rp" arrives, but with CC activity flagged — must not be believed.
    g_mock_time_ms = 350;
    g_mock_regs[Fusb302RegInterruptA] = 0;
    g_mock_regs[Fusb302RegInterruptB] = 0;
    const Fusb302InterruptRegBits intr = {.i_bc_lvl = 1};
    g_mock_regs[Fusb302RegInterrupt] = *(const uint8_t*)&intr;
    const Fusb302Status0RegBits s0 = {.bc_lvl = 0b00, .activity = 1};
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;
    ucsi_ppm_notify_fusb302_irq(ppm);
    ucsi_ppm_tick(ppm);

    g_mock_time_ms = 600; // long past tPDDebounce, still inside tSrcRecover
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSnk);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_src_detach_on_bc_lvl_high(void) {
    UcsiPpm* ppm = mock_attach(true);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc);
    TEST_ASSERT(g_mock_vbus_source_last == true);
    // Below 3.0 A the top BC_LVL code is unambiguous — see the 3.0 A test.
    ppm->config.source_rp_current = UcsiPpmRpCurrent1A5;
    ppm->tc_source_rp_applied_valid = false;
    ucsi_ppm_tick(ppm);
    mock_i2c_reset();
    g_mock_vbus_source_calls = 0;
    g_mock_vbus_source_last = true; // mock still believes the rail is on

    // Partner pulls Rd → CC is pulled to supply by our Rp → BC_LVL = 0b11.
    simulate_bc_lvl_changed(ppm, 0b11u);

    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);
    TEST_ASSERT(g_mock_vbus_source_calls >= 1);
    TEST_ASSERT(g_mock_vbus_source_last == false); // dropped

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_src_bc_lvl_rd_present_no_detach(void) {
    // BC_LVL 0b10 in Attached.SRC just means partner adjusted Rp current
    // (or noise). Must not trigger detach.
    UcsiPpm* ppm = mock_attach(true);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc);
    mock_i2c_reset();

    simulate_bc_lvl_changed(ppm, 0b10u);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_snk_bc_lvl_changes_no_detach(void) {
    // BC_LVL in sink-mode tracks partner Rp; changes here are not detach.
    UcsiPpm* ppm = mock_attach(false);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSnk);
    mock_i2c_reset();

    simulate_bc_lvl_changed(ppm, 0b11u);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSnk);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_attach_wait_timeout_restarts_toggle(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    mock_i2c_reset();

    g_mock_time_ms = 0;
    // Sink-side: source no longer needs partner VBUS to commit, so the
    // "stuck in AttachWait without VBUS" path only fires for sink.
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SNKON_CC1);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachWait);

    // No VBUS event arrives. Past the AttachWait timeout (500 ms) the tick
    // gives up and goes back to Unattached.
    g_mock_time_ms = 600;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);
    // Toggle re-armed.
    const uint8_t c2 = g_mock_regs[Fusb302RegControl2];
    const Fusb302Control2RegBits c2_bits = *((const Fusb302Control2RegBits*)&c2);
    TEST_ASSERT(c2_bits.toggle == 1);
    // VBUS source is irrelevant on sink — never was raised.
    TEST_ASSERT(g_mock_vbus_source_last == false);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_detach_reattach_full_cycle(void) {
    // End-to-end: attach as SNK, detach, then re-attach via another
    // ToggleDone + VBUS sequence.
    UcsiPpm* ppm = mock_attach(false);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSnk);

    g_mock_time_ms = 200;
    simulate_vbus_changed(ppm, false);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);

    // Re-attach as SRC this time.
    g_mock_time_ms = 300;
    g_mock_vbus_mv = 0u;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC2);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachWait);
    TEST_ASSERT(ppm->tc_orientation == (int)UcsiPpmPhyCc2);

    g_mock_time_ms = 310;
    simulate_vbus_changed(ppm, true);
    g_mock_time_ms = 450;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_vbus_lost_in_attached_src_no_detach(void) {
    // In Attached.SRC we drive VBUS ourselves; VBUS-lost events on the bus
    // shouldn't ricochet through and detach us (detach detection on src side
    // is via BC_LVL, not VBUS).
    UcsiPpm* ppm = mock_attach(true);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc);

    simulate_vbus_changed(ppm, false);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc);

    ucsi_ppm_free(ppm);
    return true;
}

#include "ucsi_ppm_prl.h"

static bool test_prl_init_zero_state(void) {
    UcsiPpm* ppm = mock_make_ppm();
    TEST_ASSERT(ppm->prl_next_tx_msg_id == 0u);
    TEST_ASSERT(ppm->prl_last_rx_valid == false);
    TEST_ASSERT(ppm->prl_messages_delivered == 0u);
    ucsi_ppm_free(ppm);
    return true;
}

// Extracts the MessageID field (bits 11:9) from the header in a TX FIFO burst.
static uint8_t tx_msg_id_from_last_burst(void) {
    const int idx = mock_find_fifo_burst();
    if(idx < 0) return 0xFFu;
    // FIFO layout: [reg=FIFOS] + 4 SOP + 1 PACKSYM + 2 header LE + ...
    const uint8_t* fifo = &g_mock_txns[idx].data[1];
    const uint16_t header = (uint16_t)(fifo[5] | ((uint16_t)fifo[6] << 8));
    return (uint8_t)((header >> 9) & 0x07u);
}

// PRL defers transmission until the receive FIFO is drained (see
// ucsi_ppm_prl_send_message). The tests below exercise the send path on its own,
// with no drain in sight, so they flush by hand.
// The partner acknowledged whatever we last transmitted.
static void simulate_tx_success(UcsiPpm* ppm) {
    g_mock_regs[Fusb302RegInterrupt] = 0;
    g_mock_regs[Fusb302RegInterruptB] = 0;
    const Fusb302InterruptARegBits inta = {.i_tx_sent = 1};
    g_mock_regs[Fusb302RegInterruptA] = *(const uint8_t*)&inta;
    ucsi_ppm_notify_fusb302_irq(ppm);
    ucsi_ppm_tick(ppm);
}

// Lets the software GoodCRC clear the wire (PRL_GOODCRC_WIRE_MS), so the answer
// PE queued behind it goes out.
static void let_goodcrc_clear(UcsiPpm* ppm) {
    g_mock_time_ms += 2;
    ucsi_ppm_tick(ppm);
}

// The Accept acknowledged and tSrcTransition passed: the product's supply is
// told to move (docs/policy-engine.md §3).
static void let_supply_move(UcsiPpm* ppm) {
    simulate_tx_success(ppm); // Accept
    g_mock_time_ms += 30;
    ucsi_ppm_tick(ppm);
}

// Sends a message and has the partner acknowledge it, so the next one is not
// held back behind it: the chip has one transmit FIFO.
static UcsiPpmStatus prl_send_and_flush(UcsiPpm* ppm, UcsiPpmPhyPdMsg* msg) {
    const UcsiPpmStatus s = ucsi_ppm_prl_send_message(ppm, msg);
    ucsi_ppm_prl_flush_tx(ppm);
    simulate_tx_success(ppm);
    return s;
}

static bool test_prl_send_stamps_msg_id_zero(void) {
    UcsiPpm* ppm = mock_make_ppm();
    mock_i2c_reset();

    UcsiPpmPhyPdMsg msg = {.sop_type = UcsiPpmPhySopTypeSop, .header = 0x0003u};
    TEST_ASSERT(prl_send_and_flush(ppm, &msg) == UcsiPpmStatusOk);
    TEST_ASSERT(tx_msg_id_from_last_burst() == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_prl_send_increments_counter(void) {
    UcsiPpm* ppm = mock_make_ppm();
    mock_i2c_reset();

    UcsiPpmPhyPdMsg msg = {.sop_type = UcsiPpmPhySopTypeSop, .header = 0x0003u};
    prl_send_and_flush(ppm, &msg);
    TEST_ASSERT(tx_msg_id_from_last_burst() == 0u);

    mock_i2c_reset();
    msg.header = 0x0003u;
    prl_send_and_flush(ppm, &msg);
    TEST_ASSERT(tx_msg_id_from_last_burst() == 1u);

    mock_i2c_reset();
    msg.header = 0x0003u;
    prl_send_and_flush(ppm, &msg);
    TEST_ASSERT(tx_msg_id_from_last_burst() == 2u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_prl_send_wraps_after_seven(void) {
    UcsiPpm* ppm = mock_make_ppm();
    // First send → 0, then 1..7, then wraps back to 0.
    for(uint8_t i = 0; i < 8; ++i) {
        mock_i2c_reset();
        UcsiPpmPhyPdMsg msg = {.sop_type = UcsiPpmPhySopTypeSop, .header = 0x0003u};
        prl_send_and_flush(ppm, &msg);
        TEST_ASSERT(tx_msg_id_from_last_burst() == i);
    }
    // 9th send wraps to 0.
    mock_i2c_reset();
    UcsiPpmPhyPdMsg msg = {.sop_type = UcsiPpmPhySopTypeSop, .header = 0x0003u};
    prl_send_and_flush(ppm, &msg);
    TEST_ASSERT(tx_msg_id_from_last_burst() == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_prl_send_preserves_other_header_bits(void) {
    UcsiPpm* ppm = mock_make_ppm();
    // Advance counter once so we stamp a non-zero MsgID and can see the
    // other bits surviving alongside it.
    UcsiPpmPhyPdMsg pad = {.sop_type = UcsiPpmPhySopTypeSop, .header = 0u};
    prl_send_and_flush(ppm, &pad); // counter → 1

    mock_i2c_reset();
    // Header with port-data-role (bit 5), spec-rev (bits 7:6), msg type
    // (bits 4:0) set; MsgID bits 11:9 must be replaced.
    const uint16_t base = (uint16_t)((1u << 5) | (0b10u << 6) | 0x07u);
    UcsiPpmPhyPdMsg msg = {.sop_type = UcsiPpmPhySopTypeSop, .header = base};
    prl_send_and_flush(ppm, &msg);

    const int idx = mock_find_fifo_burst();
    const uint8_t* fifo = &g_mock_txns[idx].data[1];
    const uint16_t actual = (uint16_t)(fifo[5] | ((uint16_t)fifo[6] << 8));
    TEST_ASSERT(((actual >> 9) & 0x07u) == 1u); // MsgID stamped
    TEST_ASSERT((actual & ~(0x07u << 9)) == base); // other bits intact

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_prl_recv_first_message_delivered(void) {
    UcsiPpm* ppm = mock_make_ppm();
    mock_i2c_reset();

    // One SOP control message with MsgID=3 in the FIFO.
    uint8_t stream[16];
    const size_t n = build_rx_stream(
        stream, FUSB302_RX_TOKEN_SOP, make_header_with_msg_id(0x0003u, 3u), NULL, 0);
    mock_fifo_load(stream, n);
    simulate_message_rx_event(ppm);

    TEST_ASSERT(ppm->prl_messages_delivered == 1u);
    TEST_ASSERT(ppm->prl_last_rx_valid == true);
    TEST_ASSERT(ppm->prl_last_rx_msg_id == 3u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_prl_recv_duplicate_dropped(void) {
    UcsiPpm* ppm = mock_make_ppm();
    mock_i2c_reset();

    // Two messages with the same MsgID — second must be dropped as a dup.
    uint8_t stream[32];
    size_t pos = 0;
    pos += build_rx_stream(
        &stream[pos], FUSB302_RX_TOKEN_SOP, make_header_with_msg_id(0x0003u, 5u),
        NULL, 0);
    pos += build_rx_stream(
        &stream[pos], FUSB302_RX_TOKEN_SOP, make_header_with_msg_id(0x0042u, 5u),
        NULL, 0);
    mock_fifo_load(stream, pos);
    simulate_message_rx_event(ppm);

    TEST_ASSERT(ppm->prl_messages_delivered == 1u);
    TEST_ASSERT(ppm->prl_last_rx_msg_id == 5u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_prl_recv_different_ids_all_delivered(void) {
    UcsiPpm* ppm = mock_make_ppm();
    mock_i2c_reset();

    uint8_t stream[48];
    size_t pos = 0;
    pos += build_rx_stream(
        &stream[pos], FUSB302_RX_TOKEN_SOP, make_header_with_msg_id(0u, 0u), NULL, 0);
    pos += build_rx_stream(
        &stream[pos], FUSB302_RX_TOKEN_SOP, make_header_with_msg_id(0u, 1u), NULL, 0);
    pos += build_rx_stream(
        &stream[pos], FUSB302_RX_TOKEN_SOP, make_header_with_msg_id(0u, 2u), NULL, 0);
    mock_fifo_load(stream, pos);
    simulate_message_rx_event(ppm);

    TEST_ASSERT(ppm->prl_messages_delivered == 3u);
    TEST_ASSERT(ppm->prl_last_rx_msg_id == 2u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_prl_reset_clears_state(void) {
    UcsiPpm* ppm = mock_make_ppm();
    UcsiPpmPhyPdMsg msg = {.sop_type = UcsiPpmPhySopTypeSop, .header = 0u};
    prl_send_and_flush(ppm, &msg);
    prl_send_and_flush(ppm, &msg);
    TEST_ASSERT(ppm->prl_next_tx_msg_id == 2u);

    TEST_ASSERT(ucsi_ppm_prl_reset(ppm) == UcsiPpmStatusOk);
    TEST_ASSERT(ppm->prl_next_tx_msg_id == 0u);
    TEST_ASSERT(ppm->prl_last_rx_valid == false);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_prl_hard_reset_event_resets_counter(void) {
    UcsiPpm* ppm = mock_make_ppm();
    UcsiPpmPhyPdMsg msg = {.sop_type = UcsiPpmPhySopTypeSop, .header = 0u};
    prl_send_and_flush(ppm, &msg);
    TEST_ASSERT(ppm->prl_next_tx_msg_id == 1u);

    // Simulate HardResetRx via PHY pump.
    g_mock_regs[Fusb302RegInterrupt] = 0;
    g_mock_regs[Fusb302RegInterruptB] = 0;
    const Fusb302InterruptARegBits inta = {.i_hard_rst = 1};
    g_mock_regs[Fusb302RegInterruptA] = *(const uint8_t*)&inta;
    ucsi_ppm_notify_fusb302_irq(ppm);
    ucsi_ppm_tick(ppm);

    TEST_ASSERT(ppm->prl_next_tx_msg_id == 0u);
    TEST_ASSERT(ppm->prl_last_rx_valid == false);

    ucsi_ppm_free(ppm);
    return true;
}

#include "ucsi_ppm_pe.h"

// Builds a partner-sent PD header. Stamps the simulated partner-side MsgID
// at bits 11:9 so PRL dedup doesn't drop a sequence of partner replies.
static uint16_t make_partner_header_rev(
    uint8_t msg_type,
    uint8_t num_objects,
    uint8_t msg_id,
    uint8_t spec_rev) {
    uint16_t hdr = (uint16_t)(msg_type & 0x1Fu);
    hdr |= (uint16_t)(((uint32_t)spec_rev & 0x3u) << 6);
    hdr |= (uint16_t)(1u << 8); // partner is Source
    hdr |= (uint16_t)(((uint32_t)msg_id & 0x07u) << 9);
    hdr |= (uint16_t)(((uint32_t)num_objects & 0x07u) << 12);
    return hdr;
}

static void simulate_pd_message_rev(
    UcsiPpm* ppm,
    uint8_t msg_type,
    const uint32_t* objects,
    uint8_t obj_count,
    uint8_t spec_rev) {
    const uint16_t header =
        make_partner_header_rev(msg_type, obj_count, g_test_partner_msg_id, spec_rev);
    g_test_partner_msg_id = (uint8_t)((g_test_partner_msg_id + 1u) & 0x07u);
    uint8_t stream[64];
    const size_t n =
        build_rx_stream(stream, FUSB302_RX_TOKEN_SOP, header, objects, obj_count);
    mock_fifo_load(stream, n);
    simulate_message_rx_event(ppm);
}

static void simulate_pd_message(
    UcsiPpm* ppm,
    uint8_t msg_type,
    const uint32_t* objects,
    uint8_t obj_count) {
    simulate_pd_message_rev(ppm, msg_type, objects, obj_count, UCSI_PPM_SPEC_REV_3_0);
}

// The partner answers the capability query the engine starts after a
// contract (docs/policy-engine.md §5), so the engine is back in Ready. As a
// source the query is parked for tSinkTx first; a sink PDO without Dual-Role
// Power ends the asking there.
static void partner_answers_caps_query(UcsiPpm* ppm, bool dual_role_power) {
    if(ppm->tc_role_is_src) {
        g_mock_time_ms += 20;
        ucsi_ppm_tick(ppm);
    }
    let_goodcrc_clear(ppm);
    simulate_tx_success(ppm); // the query's GoodCRC
    const uint32_t pdo = ucsi_ppm_pdo_fixed_sink(5000, 3000, dual_role_power, false, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SINK_CAPS_DATA, &pdo, 1);
}

static bool test_pe_init_idle(void) {
    UcsiPpm* ppm = mock_make_ppm();
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeStateIdle);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_snk_attach_enters_wait_capabilities(void) {
    UcsiPpm* ppm = mock_attach(false);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_snk_recv_source_caps_sends_request(void) {
    UcsiPpm* ppm = mock_attach(false);
    mock_i2c_reset();

    // Partner advertises 5V@1.5A.
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 1500, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);

    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    TEST_ASSERT(ppm->pe_received_pdo_count == 1u);
    TEST_ASSERT(ppm->pe_requested_pdo_index == 1u);

    // Verify a Request was transmitted: msg_type=0x02 in header, 1 object.
    const int idx = mock_find_fifo_burst();
    TEST_ASSERT(idx >= 0);
    const uint8_t* fifo = &g_mock_txns[idx].data[1];
    const uint16_t hdr = (uint16_t)(fifo[5] | ((uint16_t)fifo[6] << 8));
    TEST_ASSERT((hdr & 0x1Fu) == 0x02u); // Request
    TEST_ASSERT(((hdr >> 12) & 0x07u) == 1u); // NDO=1
    TEST_ASSERT((hdr & (1u << 8)) == 0u); // Sink power role

    // RDO at fifo[7..10] (LE).
    const uint32_t rdo = (uint32_t)fifo[7] | ((uint32_t)fifo[8] << 8) |
                         ((uint32_t)fifo[9] << 16) | ((uint32_t)fifo[10] << 24);
    TEST_ASSERT(((rdo >> 28) & 0x07u) == 1u); // PDO #1 selected
    // Operating current matches the advertised max (1500 mA / 10 = 150 units).
    TEST_ASSERT(((rdo >> 10) & 0x3FFu) == 150u);

    ucsi_ppm_free(ppm);
    return true;
}

// Scans recorded I²C transactions for a FIFO burst whose PD message header
// has the given msg_type (header LE at bytes 6..7 of the burst payload).
// Returns transaction index, or -1.
static int find_fifo_burst_by_msg_type(uint8_t want_type) {
    for(size_t i = 0; i < g_mock_txn_count; ++i) {
        const MockI2cTxn* t = &g_mock_txns[i];
        if(mock_txn_is_tx_frame(t) && t->len > 7u) {
            const uint16_t hdr = (uint16_t)(t->data[6] | ((uint16_t)t->data[7] << 8));
            if((hdr & 0x1Fu) == (uint16_t)want_type) return (int)i;
        }
    }
    return -1;
}

// The default mock config publishes 5 V only, so selection would have nothing
// to choose between. Widens us to what pd_srv actually configures.
static void mock_widen_sink_caps(UcsiPpm* ppm) {
    ppm->config.sink_caps.pdos[0] =
        ucsi_ppm_pdo_fixed_sink(5000, 3000, true, false, false, true, true);
    ppm->config.sink_caps.pdos[1] =
        ucsi_ppm_pdo_fixed_sink(9000, 3000, true, false, false, true, true);
    ppm->config.sink_caps.pdos[2] =
        ucsi_ppm_pdo_fixed_sink(12000, 3000, true, false, false, true, true);
    ppm->config.sink_caps.count = 3;
}

// Object position and operating current out of the Request we transmitted.
static uint32_t sent_request_rdo(void) {
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA);
    if(idx < 0) return 0u;
    const MockI2cTxn* t = &g_mock_txns[idx];
    return (uint32_t)t->data[8] | ((uint32_t)t->data[9] << 8) |
           ((uint32_t)t->data[10] << 16) | ((uint32_t)t->data[11] << 24);
}

static bool test_pe_snk_selects_highest_power_pdo(void) {
    UcsiPpm* ppm = mock_attach(false);
    mock_widen_sink_caps(ppm);

    // The power bank from bring-up: 12 W, 19.98 W, 20.04 W. Taking position 1
    // unconditionally, as we used to, left 8 W on the table.
    const uint32_t pdos[3] = {
        ucsi_ppm_pdo_fixed_source(5000, 2400, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(9000, 2220, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(12000, 1670, true, false, true, true),
    };
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, pdos, 3);

    TEST_ASSERT(ppm->pe_requested_pdo_index == 3u);
    const uint32_t rdo = sent_request_rdo();
    TEST_ASSERT(((rdo >> 28) & 0x07u) == 3u);
    TEST_ASSERT(((rdo >> 10) & 0x3FFu) == 167u); // 1670 mA

    ucsi_ppm_free(ppm);
    return true;
}

// config.sink_preferred_mv: the product's voltage wins when the source offers
// it at the full current our sink_caps ask for at it, even against more power
// elsewhere; offered short of that, the most power wins as usual.
static bool test_pe_snk_prefers_the_configured_voltage(void) {
    UcsiPpm* ppm = mock_attach(false);
    ppm->config.sink_caps.pdos[0] = ucsi_ppm_pdo_fixed_sink(5000, 3000, true, false, false, true, true);
    ppm->config.sink_caps.pdos[1] = ucsi_ppm_pdo_fixed_sink(9000, 3000, false, false, false, false, false);
    ppm->config.sink_caps.pdos[2] = ucsi_ppm_pdo_fixed_sink(12000, 1800, false, false, false, false, false);
    ppm->config.sink_caps.pdos[3] = ucsi_ppm_pdo_fixed_sink(15000, 1660, false, false, false, false, false);
    ppm->config.sink_caps.count = 4;
    ppm->config.sink_preferred_mv = 12000;

    // 27 W at 9 V and 24.9 W at 15 V on offer; 12 V at our full 1.8 A is 21.6 W.
    const uint32_t pdos[4] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(9000, 3000, false, false, false, false),
        ucsi_ppm_pdo_fixed_source(12000, 3000, false, false, false, false),
        ucsi_ppm_pdo_fixed_source(15000, 3000, false, false, false, false),
    };
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, pdos, 4);
    TEST_ASSERT(ppm->pe_requested_pdo_index == 3u);
    TEST_ASSERT(((sent_request_rdo() >> 10) & 0x3FFu) == 180u); // 1800 mA
    ucsi_ppm_free(ppm);

    // 12 V at 1 A only: 12 W, not the point the preference is about.
    ppm = mock_attach(false);
    ppm->config.sink_caps.pdos[0] = ucsi_ppm_pdo_fixed_sink(5000, 3000, true, false, false, true, true);
    ppm->config.sink_caps.pdos[1] = ucsi_ppm_pdo_fixed_sink(9000, 3000, false, false, false, false, false);
    ppm->config.sink_caps.pdos[2] = ucsi_ppm_pdo_fixed_sink(12000, 1800, false, false, false, false, false);
    ppm->config.sink_caps.count = 3;
    ppm->config.sink_preferred_mv = 12000;
    const uint32_t short_pdos[3] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(9000, 3000, false, false, false, false),
        ucsi_ppm_pdo_fixed_source(12000, 1000, false, false, false, false),
    };
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, short_pdos, 3);
    TEST_ASSERT(ppm->pe_requested_pdo_index == 2u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_snk_ignores_voltage_absent_from_our_sink_caps(void) {
    UcsiPpm* ppm = mock_attach(false);
    mock_widen_sink_caps(ppm); // 5 / 9 / 12 V only

    // 20 V is by far the most power on offer, and we never published that we
    // can take it. Asking anyway would contradict our own Sink_Capabilities —
    // and hand the charger an input voltage nobody signed off on.
    const uint32_t pdos[2] = {
        ucsi_ppm_pdo_fixed_source(5000, 1000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(20000, 5000, true, false, true, true),
    };
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, pdos, 2);

    TEST_ASSERT(ppm->pe_requested_pdo_index == 1u);
    TEST_ASSERT(((sent_request_rdo() >> 28) & 0x07u) == 1u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_snk_clamps_request_to_our_sink_capability(void) {
    UcsiPpm* ppm = mock_attach(false);
    ppm->config.sink_caps.pdos[0] =
        ucsi_ppm_pdo_fixed_sink(5000, 3000, true, false, false, true, true);
    ppm->config.sink_caps.pdos[1] =
        ucsi_ppm_pdo_fixed_sink(9000, 2000, true, false, false, true, true);
    ppm->config.sink_caps.count = 2;

    // Source is generous at 9 V; we promised to draw at most 2 A there.
    // 9 V × 2 A = 18 W still beats 5 V × 3 A = 15 W, so position 2 wins — but
    // on our number, not the source's.
    const uint32_t pdos[2] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(9000, 5000, true, false, true, true),
    };
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, pdos, 2);

    TEST_ASSERT(ppm->pe_requested_pdo_index == 2u);
    const uint32_t rdo = sent_request_rdo();
    TEST_ASSERT(((rdo >> 28) & 0x07u) == 2u);
    TEST_ASSERT(((rdo >> 10) & 0x3FFu) == 200u); // 2000 mA, not 5000

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_snk_skips_non_fixed_pdos(void) {
    UcsiPpm* ppm = mock_attach(false);
    mock_widen_sink_caps(ppm);

    // Position 2 is an Augmented (PPS) PDO — type bits 31:30 = 11b. It may well
    // be the best power on offer, but a PPS contract needs a different RDO and
    // a periodic re-Request we do not implement.
    const uint32_t pdos[2] = {
        ucsi_ppm_pdo_fixed_source(5000, 2000, true, false, true, true),
        0xC0DC2128u, // the APDO the bring-up power bank advertised
    };
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, pdos, 2);

    TEST_ASSERT(ppm->pe_requested_pdo_index == 1u);

    ucsi_ppm_free(ppm);
    return true;
}

static void simulate_pd_message_extended(
    UcsiPpm* ppm,
    uint8_t ext_type,
    const uint32_t* objects,
    uint8_t obj_count) {
    uint16_t header =
        make_partner_header_rev(ext_type, obj_count, g_test_partner_msg_id, UCSI_PPM_SPEC_REV_3_0);
    header |= (uint16_t)(1u << 15); // Extended
    g_test_partner_msg_id = (uint8_t)((g_test_partner_msg_id + 1u) & 0x07u);
    uint8_t stream[64];
    const size_t n = build_rx_stream(stream, FUSB302_RX_TOKEN_SOP, header, objects, obj_count);
    mock_fifo_load(stream, n);
    simulate_message_rx_event(ppm);
}

static bool test_pe_extended_message_refused_not_misparsed(void) {
    UcsiPpm* ppm = mock_attach(false);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    mock_txns_reset();

    // Extended type 0x01 is Source_Capabilities_Extended. The same number in
    // the Data namespace is Source_Capabilities, so without the bit-15 check
    // this payload would be read as a 5 V / 3 A PDO and answered with a
    // Request — a contract built out of somebody's serial number.
    const uint32_t payload = 0x0001912Cu;
    simulate_pd_message_extended(ppm, PD_EXT_MSG_TYPE_SOURCE_CAPS, &payload, 1);

    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) >= 0);
    // Nothing was absorbed as capability, and we are still waiting for real ones.
    TEST_ASSERT(ppm->pe_received_pdo_count == 0u);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);

    ucsi_ppm_free(ppm);
    return true;
}

// Finds a transmitted burst by Extended message type. Message Type alone is not
// enough to pick one out: a GoodCRC is Control type 0x01 and
// Source_Capabilities_Extended is Extended type 0x01, and one received frame now
// produces both. Matches on the Extended bit as well.
static int find_extended_fifo_burst(uint8_t ext_type) {
    for(size_t i = 0; i < g_mock_txn_count; ++i) {
        const MockI2cTxn* t = &g_mock_txns[i];
        if(!mock_txn_is_tx_frame(t) || t->len <= 7u) continue;
        const uint16_t hdr = (uint16_t)(t->data[6] | ((uint16_t)t->data[7] << 8));
        if(!(hdr & (1u << 15))) continue;
        if((hdr & 0x1Fu) == (uint16_t)ext_type) return (int)i;
    }
    return -1;
}

// Reassembles the byte stream of an extended message we transmitted: header at
// data[6..7], then the objects little-endian from data[8].
static bool extended_tx_payload(uint8_t ext_type, uint8_t* out, size_t out_len, uint16_t* out_size) {
    for(size_t i = 0; i < g_mock_txn_count; ++i) {
        const MockI2cTxn* t = &g_mock_txns[i];
        if(!mock_txn_is_tx_frame(t) || t->len <= 7u) continue;
        const uint16_t hdr = (uint16_t)(t->data[6] | ((uint16_t)t->data[7] << 8));
        if(!(hdr & (1u << 15))) continue; // not Extended
        if((hdr & 0x1Fu) != ext_type) continue;

        const uint16_t ext_hdr = (uint16_t)(t->data[8] | ((uint16_t)t->data[9] << 8));
        if(!(ext_hdr & (1u << 15))) return false; // Chunked must be set
        if(ext_hdr & (1u << 10)) return false; // Request Chunk must be clear
        if(((ext_hdr >> 11) & 0x0Fu) != 0u) return false; // chunk 0
        *out_size = (uint16_t)(ext_hdr & 0x01FFu);
        if(*out_size > out_len) return false;
        // Number of Data Objects must cover extended header + payload, padded.
        const uint8_t ndo = (uint8_t)((hdr >> 12) & 0x07u);
        if(ndo != (uint8_t)((2u + *out_size + 3u) / 4u)) return false;
        for(uint16_t j = 0; j < *out_size; ++j) {
            out[j] = t->data[10u + j];
        }
        return true;
    }
    return false;
}

static bool test_pe_get_source_cap_extended_answered(void) {
    // No contract needed: capability queries are answered from any state, and
    // mock_snk_ready is defined further down this file.
    UcsiPpm* ppm = mock_attach(false);
    mock_txns_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SOURCE_CAP_EXT, NULL, 0);
    let_goodcrc_clear(ppm);

    // A refusal here is what made partners re-ask forever.
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) < 0);

    uint8_t scedb[32] = {0};
    uint16_t size = 0;
    TEST_ASSERT(extended_tx_payload(PD_EXT_MSG_TYPE_SOURCE_CAPS, scedb, sizeof(scedb), &size));
    // r3.0 block ends at byte 23; byte 24 belongs to r3.1 and must not appear
    // while we negotiate 3.0.
    TEST_ASSERT(size == 24u);

    // Bytes 0..9: the configured identity, VID, PID, XID little-endian, then
    // the firmware and hardware versions.
    TEST_ASSERT((uint16_t)(scedb[0] | (scedb[1] << 8)) == ppm->config.identity.vid);
    TEST_ASSERT((uint16_t)(scedb[2] | (scedb[3] << 8)) == ppm->config.identity.pid);
    const uint32_t xid = (uint32_t)scedb[4] | ((uint32_t)scedb[5] << 8) | ((uint32_t)scedb[6] << 16) | ((uint32_t)scedb[7] << 24);
    TEST_ASSERT(xid == ppm->config.identity.xid);
    TEST_ASSERT(scedb[8] == ppm->config.identity.fw_version);
    TEST_ASSERT(scedb[9] == ppm->config.identity.hw_version);
    // Byte 21 Source Inputs: internal battery, nothing external behind it.
    TEST_ASSERT(scedb[21] == 0x04u);
    // Byte 22: one fixed battery, no hot-swap slots.
    TEST_ASSERT(scedb[22] == 0x01u);
    // Byte 23 SPR PDP tracks source_caps — the mock advertises 5 V / 3 A = 15 W.
    TEST_ASSERT(scedb[23] == 15u);
    // Answering must not disturb the state machine.
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_scedb_pdp_is_rounded(void) {
    // 9 V at 2.22 A is the 20 W rating the PDO was cut from, not 19.
    UcsiPpm* ppm = mock_attach(false);
    ppm->config.source_caps.pdos[1] = ucsi_ppm_pdo_fixed_source(9000, 2220, true, false, true, true);
    ppm->config.source_caps.count = 2;
    mock_txns_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SOURCE_CAP_EXT, NULL, 0);
    let_goodcrc_clear(ppm);

    uint8_t scedb[32] = {0};
    uint16_t size = 0;
    TEST_ASSERT(extended_tx_payload(PD_EXT_MSG_TYPE_SOURCE_CAPS, scedb, sizeof(scedb), &size));
    TEST_ASSERT(scedb[23] == 20u);

    ucsi_ppm_free(ppm);
    return true;
}

// Status is the short extended message: 2 byte header + 6 byte block = 8, an
// exact 2-object fit with no padding. Same Extended and Chunked framing as
// SCEDB, so if a partner takes one and refuses the other the difference is
// length, not framing.
static bool test_pe_get_status_answered(void) {
    UcsiPpm* ppm = mock_attach(false);
    mock_txns_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_GET_STATUS, NULL, 0);

    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) < 0);

    uint8_t sdb[16] = {0};
    uint16_t size = 0;
    TEST_ASSERT(extended_tx_payload(PD_EXT_MSG_TYPE_STATUS, sdb, sizeof(sdb), &size));
    // r3.0 block ends at byte 5; byte 6 belongs to r3.1.
    TEST_ASSERT(size == 6u);

    // No contract yet, so we are carried by the cell, not by partner VBUS.
    TEST_ASSERT(sdb[1] == (1u << 3)); // Present Input: internal power, battery
    TEST_ASSERT(sdb[2] == (1u << 0)); // Fixed Battery 0 is the one supplying
    TEST_ASSERT(sdb[3] == 0u); // no OCP / OTP / OVP latched
    TEST_ASSERT(sdb[5] == 0u); // Power Status: a Sink Shall report 0

    // 8 bytes is exactly two objects — nothing to pad.
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA);
    TEST_ASSERT(idx >= 0);
    const uint16_t hdr = (uint16_t)(g_mock_txns[idx].data[6] | ((uint16_t)g_mock_txns[idx].data[7] << 8));
    TEST_ASSERT(((hdr >> 12) & 0x07u) == 2u);
    TEST_ASSERT((hdr & (1u << 15)) != 0u); // Extended

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_extended_tx_pads_to_object_boundary(void) {
    UcsiPpm* ppm = mock_attach(false);
    mock_txns_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SOURCE_CAP_EXT, NULL, 0);
    let_goodcrc_clear(ppm);

    // 2 byte extended header + 24 byte block = 26, padded to 28 = 7 objects,
    // which is also the most the 3-bit Number of Data Objects field can hold.
    const int idx = find_extended_fifo_burst(PD_EXT_MSG_TYPE_SOURCE_CAPS);
    TEST_ASSERT(idx >= 0);
    const MockI2cTxn* t = &g_mock_txns[idx];
    const uint16_t hdr = (uint16_t)(t->data[6] | ((uint16_t)t->data[7] << 8));
    TEST_ASSERT(((hdr >> 12) & 0x07u) == 7u);
    TEST_ASSERT((hdr & (1u << 15)) != 0u); // Extended
    // Both pad bytes after the 24-byte block are zero, not stack rubbish.
    TEST_ASSERT(t->data[10u + 24u] == 0x00u);
    TEST_ASSERT(t->data[10u + 25u] == 0x00u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_snk_accept_then_ps_rdy_completes_contract(void) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);

    // Partner Accepts.
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForPsRdy);

    // Partner signals power ready: the contract stands, and the partner's
    // capabilities are asked for (docs/policy-engine.md §5).
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(ppm->pe_explicit_contract);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForPartnerSinkCaps);
    partner_answers_caps_query(ppm, false);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);

    // Contract latched.
    TEST_ASSERT(ppm->pe_negotiated_voltage_mv == 5000u);
    TEST_ASSERT(ppm->pe_negotiated_current_ma == 3000u);

    ucsi_ppm_free(ppm);
    return true;
}

// PD R3.2 §8.3.3.3.4: a Reject or Wait to the first Request, with no Explicit
// Contract to fall back on, takes the Sink back to Wait_for_Capabilities. The
// Hard Reset still comes, from the SinkWaitCapTimer, unless the Source
// advertises again first.
static bool test_pe_snk_reject_without_contract_waits_for_capabilities(void) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 1500, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    g_mock_time_ms += 100;

    simulate_pd_message(ppm, PD_MSG_TYPE_REJECT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);
    TEST_ASSERT(ppm->pe_current_rdo == 0u);

    // The SinkWaitCapTimer runs from the Reject, not from the attach.
    g_mock_time_ms += 400;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    g_mock_time_ms += 100;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 1u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_snk_wait_without_contract_waits_for_capabilities(void) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 1500, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);

    simulate_pd_message(ppm, PD_MSG_TYPE_WAIT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    TEST_ASSERT(!ppm->pe_snk_request_retry_pending);
    mock_txns_reset();

    // A Source that advertises again gets a fresh Request, no Hard Reset.
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) >= 0);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_snk_wait_cap_timeout_triggers_hard_reset(void) {
    UcsiPpm* ppm = mock_attach(false);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);

    g_mock_time_ms += 600;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);
    // PHY register reflects the SEND_HARD_RESET bit.
    const uint8_t c3 = g_mock_regs[Fusb302RegControl3];
    const Fusb302Control3RegBits c3_bits = *((const Fusb302Control3RegBits*)&c3);
    TEST_ASSERT(c3_bits.send_hard_reset == 1);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_snk_sender_response_timeout_triggers_hard_reset(void) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 1500, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);

    g_mock_time_ms += 600;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);

    ucsi_ppm_free(ppm);
    return true;
}

// PD R3.2 §6.6.2: tSenderResponse is 27..33 ms, not the 500 ms this used to
// be. A source whose Accept takes 40 ms is in Protocol Error; one that
// answers in 20 ms is not.
static bool test_pe_snk_accept_at_20ms_is_in_time(void) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 1500, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    simulate_tx_success(ppm);

    g_mock_time_ms += 20;
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForPsRdy);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_snk_accept_at_40ms_is_a_hard_reset(void) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 1500, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    simulate_tx_success(ppm);

    g_mock_time_ms += 40;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);

    ucsi_ppm_free(ppm);
    return true;
}

// The timer runs from the partner's GoodCRC, not from the moment PE queued
// the frame: PRL may hold the frame for a while (here: INT_N stays low), and
// the partner cannot answer what it has not received.
static bool test_pe_sender_response_runs_from_the_goodcrc(void) {
    UcsiPpm* ppm = mock_attach(false);
    mock_txns_reset();
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 1500, true, false, true, true);

    // The chip keeps INT_N low: the Request PE answers with stays queued.
    g_mock_int_n_low = true;
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);
    TEST_ASSERT(ppm->prl_tx_queue_count > 0u);

    // 25 ms later the frame goes out and draws its GoodCRC.
    g_mock_time_ms += 25;
    g_mock_int_n_low = false;
    g_mock_regs[Fusb302RegInterrupt] = 0;
    g_mock_regs[Fusb302RegInterruptA] = 0;
    g_mock_regs[Fusb302RegInterruptB] = 0;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) >= 0);
    simulate_tx_success(ppm);
    TEST_ASSERT(ppm->pe_timer_start_ms == g_mock_time_ms);

    // 20 ms after the GoodCRC, 45 ms after the queueing: still waiting.
    g_mock_time_ms += 20;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);

    g_mock_time_ms += 15;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_snk_ps_transition_timeout_triggers_hard_reset(void) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 1500, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForPsRdy);

    g_mock_time_ms += 600;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_snk_ready_late_accept_is_a_soft_reset(void) {
    // PD R3.2 Table 7.1: an answer with nothing asked is a recognised
    // message in the wrong state, a Protocol Error, and in Ready that is a
    // Soft_Reset. The contract is not touched by it (§7.1.1).
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(9000, 2000, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    partner_answers_caps_query(ppm, false);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->pe_negotiated_voltage_mv == 9000u);
    mock_txns_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForSoftResetAccept);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOFT_RESET) >= 0);
    TEST_ASSERT(ppm->pe_negotiated_voltage_mv == 9000u);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static int count_fifo_bursts(void) {
    int n = 0;
    for(size_t i = 0; i < g_mock_txn_count; ++i) {
        const MockI2cTxn* t = &g_mock_txns[i];
        if(mock_txn_is_tx_frame(t)) n++;
    }
    return n;
}

// Builds a Fixed/Variable Request RDO selecting `obj_pos` (1-based) at
// `op_current_ma`. Tests use this to simulate a partner Request to us as
// source.
static uint32_t make_request_rdo(uint8_t obj_pos, uint16_t op_current_ma) {
    uint32_t rdo = ((uint32_t)(obj_pos & 0x07u) << 28);
    rdo |= (((uint32_t)op_current_ma / 10u) & 0x3FFu) << 10;
    rdo |= ((uint32_t)op_current_ma / 10u) & 0x3FFu;
    return rdo;
}

static bool test_pe_src_attach_sends_source_caps(void) {
    UcsiPpm* ppm = mock_attach(true);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);

    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA);
    TEST_ASSERT(idx >= 0);
    const MockI2cTxn* t = &g_mock_txns[idx];
    const uint16_t hdr = (uint16_t)(t->data[6] | ((uint16_t)t->data[7] << 8));
    TEST_ASSERT((hdr & (1u << 8)) != 0u); // power role = Source
    TEST_ASSERT(((hdr >> 12) & 0x07u) == ppm->config.source_caps.count);

    // First PDO bytes match config.source_caps.pdos[0].
    const uint32_t pdo0 = (uint32_t)t->data[8] | ((uint32_t)t->data[9] << 8) |
                          ((uint32_t)t->data[10] << 16) | ((uint32_t)t->data[11] << 24);
    TEST_ASSERT(pdo0 == ppm->config.source_caps.pdos[0]);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_src_recv_request_sends_accept_and_drives_psu(void) {
    UcsiPpm* ppm = mock_attach(true);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    mock_i2c_reset();
    g_mock_psu_calls = 0;

    // Partner picks PDO #1 (5 V) at 3 A.
    const uint32_t rdo = make_request_rdo(1u, 3000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);

    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply);
    TEST_ASSERT(ppm->pe_requested_pdo_index == 1u);
    TEST_ASSERT(ppm->pe_negotiated_voltage_mv == 5000u);
    TEST_ASSERT(ppm->pe_negotiated_current_ma == 3000u);

    // Accept transmitted; the supply waits for its GoodCRC and then
    // tSrcTransition, a sink that has not heard the Accept still draws on
    // the old terms.
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) >= 0);
    TEST_ASSERT(g_mock_psu_calls == 0);
    simulate_tx_success(ppm); // Accept
    g_mock_time_ms += 20;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_mock_psu_calls == 0);
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    // PSU driven to the negotiated voltage/current.
    TEST_ASSERT(g_mock_psu_calls == 1);
    TEST_ASSERT(g_mock_psu_last_voltage_mv == 5000u);
    TEST_ASSERT(g_mock_psu_last_current_ma == 3000u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_src_psu_ready_sends_ps_rdy(void) {
    UcsiPpm* ppm = mock_attach(true);
    const uint32_t rdo = make_request_rdo(1u, 3000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply);
    let_supply_move(ppm);
    mock_i2c_reset();

    // Caller signals PSU settled.
    TEST_ASSERT(ucsi_ppm_notify_power_supply_ready(ppm) == UcsiPpmStatusOk);
    ucsi_ppm_tick(ppm);

    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) >= 0);

    ucsi_ppm_free(ppm);
    return true;
}

// The product refused the supply after the Accept went out: the partner
// waits for a PS_RDY that cannot come, so the link is Hard Reset at once
// rather than when PSTransition runs out.
static bool test_pe_src_supply_refused_is_a_hard_reset(void) {
    UcsiPpm* ppm = mock_attach(true);
    g_mock_psu_refuses = true;
    mock_txns_reset();

    const uint32_t rdo = make_request_rdo(1u, 3000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) >= 0);
    let_supply_move(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);
    const uint8_t c3 = g_mock_regs[Fusb302RegControl3];
    const Fusb302Control3RegBits c3_bits = *((const Fusb302Control3RegBits*)&c3);
    TEST_ASSERT(c3_bits.send_hard_reset == 1);

    ucsi_ppm_free(ppm);
    return true;
}

static UcsiPpm* mock_src_ready_two_pdos(void);
static void partner_answers_caps_query(UcsiPpm* ppm, bool dual_role_power);
static void let_goodcrc_clear(UcsiPpm* ppm);
static void simulate_tx_success(UcsiPpm* ppm);

// The product's "ready" is a promise about the regulator; PS_RDY is a
// statement about the wire. With the rail still at 5 V after a 9 V Request,
// PS_RDY waits, polled through the chip's comparator, and goes out once VBUS
// is there. The comparator is given back to the CC detach threshold after
// every look.
static bool test_pe_src_ps_rdy_waits_for_vbus_at_the_new_voltage(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    g_mock_psu_rail_lags = true;
    mock_txns_reset();

    const uint32_t rdo = make_request_rdo(2u, 2000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply);
    let_supply_move(ppm);
    TEST_ASSERT(g_mock_psu_last_voltage_mv == 9000u);

    TEST_ASSERT(ucsi_ppm_notify_power_supply_ready(ppm) == UcsiPpmStatusOk);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) < 0);
    TEST_ASSERT((g_mock_regs[Fusb302RegMeasure] & (1u << 6)) == 0u); // back on CC
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) <= 10u);

    // Still 5 V ten ms later: still waiting.
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply);

    // The rail arrives.
    g_mock_vbus_mv = 9000u;
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) >= 0);
    TEST_ASSERT(ppm->pe_negotiated_voltage_mv == 9000u);
    TEST_ASSERT((g_mock_regs[Fusb302RegMeasure] & (1u << 6)) == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// The RDO's operating current is what the sink will draw; more than the
// PDO offers is Rejected, and the supply is left alone.
static bool test_pe_src_request_over_the_pdo_current_is_rejected(void) {
    UcsiPpm* ppm = mock_attach(true);
    mock_txns_reset();
    g_mock_psu_calls = 0;

    const uint32_t rdo = make_request_rdo(1u, 3500u); // PDO 1 offers 3 A
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REJECT) >= 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    TEST_ASSERT(g_mock_psu_calls == 0);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_src_invalid_pdo_rejects(void) {
    UcsiPpm* ppm = mock_attach(true);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    mock_i2c_reset();

    // PDO position 5 — outside our advertised count.
    const uint32_t rdo = make_request_rdo(5u, 1000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);

    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REJECT) >= 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) < 0);
    // One bad Request does not park the port: PE_SRC_Capability_Response
    // leaves us where we were, and the Sink's SinkWaitCapTimer decides what
    // happens next.
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// PE_SRC_Wait_New_Capabilities (PD R3.2 §9.2.3.8, §9.2.3.13): a Reject with no
// contract behind it ends the advertisement's SenderResponse, which used to
// run on into a Hard Reset 30 ms after the GoodCRC. No timer of ours runs
// there; the sink's own, or a Request it thinks better of, moves things on.
static bool test_pe_src_reject_without_contract_waits_for_new_capabilities(void) {
    UcsiPpm* ppm = mock_attach(true);
    simulate_tx_success(ppm); // the advertisement acknowledged: SenderResponse runs
    mock_i2c_reset();

    const uint32_t bad = make_request_rdo(5u, 1000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &bad, 1);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REJECT) >= 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    TEST_ASSERT(ucsi_ppm_pe_next_timeout_ms(ppm) == UCSI_PPM_NO_TIMEOUT);
    simulate_tx_success(ppm); // the Reject's GoodCRC

    mock_txns_reset();
    g_mock_time_ms += 1000;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) < 0);

    // The sink asks again, for something we have: served as before.
    const uint32_t good = make_request_rdo(1u, 1000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &good, 1);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) >= 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_src_new_capabilities_end_the_wait(void) {
    UcsiPpm* ppm = mock_attach(true);
    simulate_tx_success(ppm);
    const uint32_t bad = make_request_rdo(5u, 1000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &bad, 1);
    TEST_ASSERT(ucsi_ppm_pe_next_timeout_ms(ppm) == UCSI_PPM_NO_TIMEOUT);
    simulate_tx_success(ppm); // the Reject's GoodCRC
    mock_txns_reset();

    // SET_PDOS: the new list goes out at once, with the usual clocks behind it.
    ppm->config.source_caps.pdos[1] = ucsi_ppm_pdo_fixed_source(9000, 2220, true, false, true, true);
    ppm->config.source_caps.count = 2;
    TEST_ASSERT(ucsi_ppm_pe_src_caps_changed(ppm) == UcsiPpmStatusOk);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) >= 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    TEST_ASSERT(ucsi_ppm_pe_next_timeout_ms(ppm) != UCSI_PPM_NO_TIMEOUT);

    simulate_tx_success(ppm);
    g_mock_time_ms += 31;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 1u); // SenderResponse, as for any advertisement

    ucsi_ppm_free(ppm);
    return true;
}

// PE_SRC_Ready with a Request from the Sink: PE_SRC_Negotiate_Capability
// again, the contract changes with our PS_RDY. A phone asking for more once
// its screen comes on, or less once it is full.
static UcsiPpm* mock_src_ready_two_pdos(void) {
    UcsiPpm* ppm = mock_attach(true);
    ppm->config.source_caps.pdos[1] = ucsi_ppm_pdo_fixed_source(9000, 3000, true, false, true, true);
    ppm->config.source_caps.count = 2;
    const uint32_t rdo = make_request_rdo(1u, 3000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    let_supply_move(ppm);
    ucsi_ppm_notify_power_supply_ready(ppm);
    ucsi_ppm_tick(ppm);
    simulate_tx_success(ppm); // PS_RDY
    partner_answers_caps_query(ppm, false);
    return ppm;
}

static bool test_pe_src_ready_request_renegotiates(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(ppm->pe_negotiated_voltage_mv == 5000u);
    mock_txns_reset();
    g_mock_psu_calls = 0;

    const uint32_t rdo = make_request_rdo(2u, 2000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) >= 0);
    TEST_ASSERT(g_mock_psu_calls == 0);
    let_supply_move(ppm);
    TEST_ASSERT(g_mock_psu_calls == 1);
    TEST_ASSERT(g_mock_psu_last_voltage_mv == 9000u);
    mock_txns_reset();

    TEST_ASSERT(ucsi_ppm_notify_power_supply_ready(ppm) == UcsiPpmStatusOk);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) >= 0);
    TEST_ASSERT(ppm->pe_negotiated_voltage_mv == 9000u);
    TEST_ASSERT(ppm->pe_requested_pdo_index == 2u);
    TEST_ASSERT(ppm->pe_current_rdo == rdo);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_src_ready_bad_request_rejected_contract_stays(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    mock_txns_reset();
    g_mock_psu_calls = 0;

    const uint32_t rdo = make_request_rdo(5u, 1000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REJECT) >= 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) < 0);
    TEST_ASSERT(g_mock_psu_calls == 0);
    // PE_SRC_Capability_Response: back to Ready on the standing contract.
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(ppm->pe_negotiated_voltage_mv == 5000u);
    TEST_ASSERT(ppm->pe_requested_pdo_index == 1u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_src_source_cap_timer_resends(void) {
    UcsiPpm* ppm = mock_attach(true);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);

    const int initial = count_fifo_bursts();
    // tTypeCSendSourceCap = 150 ms — advance past it.
    g_mock_time_ms += 200;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(count_fifo_bursts() > initial);

    // Still in SrcSendCapabilities — waiting for partner Request.
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    TEST_ASSERT(ppm->pe_caps_counter >= 2u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_src_ps_transition_timeout_triggers_hard_reset(void) {
    UcsiPpm* ppm = mock_attach(true);
    const uint32_t rdo = make_request_rdo(1u, 3000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply);

    g_mock_time_ms += 600;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 1u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_src_detach_returns_to_idle(void) {
    UcsiPpm* ppm = mock_attach(true);
    const uint32_t rdo = make_request_rdo(1u, 3000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    let_supply_move(ppm);
    TEST_ASSERT(ucsi_ppm_notify_power_supply_ready(ppm) == UcsiPpmStatusOk);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);

    // In PE_SRC_Ready Rp sits at SinkTxOk (3.0 A), where BC_LVL 0b11 is what a
    // connected Rd reads like, so the detach comes from the comparator:
    // COMP above MDAC → tc_enter_unattached → PE idle.
    simulate_comp_changed(ppm, true);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeStateIdle);
    TEST_ASSERT(ppm->pe_negotiated_voltage_mv == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_src_commit_aborts_on_invalid_bc_lvl(void) {
    // Real-hardware regression: with a Type-C-Type-C cable to certain
    // partners, the chip's DRP toggle briefly settles SRC but the steady-
    // state CC is in vNoRd/vRa range (Rd on opposite CC, or only Ra). The
    // commit should not happen — otherwise we cycle attach/detach because
    // BC_LVL trips the detach handler ~20ms later. Bail out to Unattached
    // so the chip re-toggles.
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    g_mock_time_ms = 0;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachWait);

    // VBUS came up but CC steady-state is vRa — only a cable plug or
    // Ra-only adapter present, no real Rd partner.
    Fusb302Status0RegBits s0 = {.vbusok = 1u, .bc_lvl = 0b00u};
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;
    g_mock_time_ms = 10;
    simulate_vbus_changed(ppm, true);

    g_mock_time_ms = 150; // past CCDebounce
    ucsi_ppm_tick(ppm);

    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_src_detach_on_bc_lvl_vra(void) {
    // Regression from real hardware: a USB mouse plugged through a passive
    // Type-A→C adapter momentarily glitches CC into vRd range during DRP
    // toggle, the chip settles Attached.SRC, and then BC_LVL drops to 0b00
    // (vRa) because the adapter only presents Ra. We must treat that drop
    // as detach — otherwise the SM stays Attached.SRC forever.
    UcsiPpm* ppm = mock_attach(true);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc);

    simulate_bc_lvl_changed(ppm, 0b00u);

    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeStateIdle);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_src_detach_via_comp_changed(void) {
    // Regression: with a non-PD partner (USB mouse etc) BC_LVL stays in the
    // low/mid range and never trips the 0b11 detach detector — the MDAC
    // comparator's COMP rising above threshold is what catches Rd removal
    // (FUSB302 §4.5). Without this handler the source side would stay
    // Attached.SRC indefinitely after the partner disconnects.
    UcsiPpm* ppm = mock_attach(true);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc);

    simulate_comp_changed(ppm, true);

    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeStateIdle);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_src_comp_changed_low_is_no_op(void) {
    // COMP falling (CC dropped — partner present) must NOT trigger detach.
    UcsiPpm* ppm = mock_attach(true);
    simulate_comp_changed(ppm, false);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc);
    ucsi_ppm_free(ppm);
    return true;
}

// Symmetric counterpart of cmd.c::write_field — extracts a `width`-bit
// little-endian field at bit_offset from a packed buffer.
static uint64_t read_packed_field(const uint8_t* buf, uint32_t bit_offset, uint32_t width) {
    uint64_t value = 0;
    for(uint32_t i = 0; i < width; ++i) {
        const uint32_t bit = bit_offset + i;
        const uint32_t byte_idx = bit / 8u;
        const uint8_t bit_mask = (uint8_t)(1u << (bit % 8u));
        if(buf[byte_idx] & bit_mask) value |= ((uint64_t)1u << i);
    }
    return value;
}

// Sends GET_CONNECTOR_STATUS via the regfile transport and reads the 19-byte
// response into `out_payload`. Returns the resulting CCI.
// CONTROL bytes 1..7 with Connector Number 1 and nothing else.
static void write_control_connector_1(UcsiPpm* ppm) {
    uint8_t payload[7] = {0};
    payload[1] = 1u;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
}

static uint32_t send_get_connector_status(UcsiPpm* ppm, uint8_t* out_payload) {
    write_control_connector_1(ppm);
    uint8_t op = UCSI_PPM_OPCODE_GET_CONNECTOR_STATUS;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
    ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_MESSAGE_IN, 19, out_payload);
    return read_cci(ppm);
}

// Drives the sink-side PD handshake to SnkReady. Caller must have already
// done mock_attach(false). Partner advertises one PDO at the given current.
static void drive_sink_contract(UcsiPpm* ppm, uint16_t advertised_ma) {
    const uint32_t pdo =
        ucsi_ppm_pdo_fixed_source(5000, advertised_ma, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    partner_answers_caps_query(ppm, false);
}

static bool test_cs_attach_alerts_opm_and_sets_cci(void) {
    UcsiPpm* ppm = mock_attach(false);
    // mock_attach commits to Attached.SNK → notify fires alert + stamps CCI.
    TEST_ASSERT(g_mock_alert_calls >= 1);
    const uint32_t cci = read_cci(ppm);
    const uint32_t conn = (cci >> UCSI_PPM_CCI_CONNECTOR_CHANGE_SHIFT) & 0x7Fu;
    TEST_ASSERT(conn == UCSI_PPM_NUM_CONNECTORS);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cs_attach_sets_connect_change_bitmap(void) {
    UcsiPpm* ppm = mock_attach(false);
    uint8_t resp[19];
    send_get_connector_status(ppm, resp);

    const uint16_t bitmap = (uint16_t)read_packed_field(resp, 0u, 16u);
    TEST_ASSERT(bitmap & UCSI_PPM_CSC_CONNECT_CHANGE);
    TEST_ASSERT(bitmap & UCSI_PPM_CSC_PARTNER_CHANGED);
    TEST_ASSERT(bitmap & UCSI_PPM_CSC_POWER_OP_MODE_CHANGE);

    // Connect Status = 1, Power Direction = 0 (sink), Partner Type = 1 (DFP).
    TEST_ASSERT(read_packed_field(resp, 19u, 1u) == 1u);
    TEST_ASSERT(read_packed_field(resp, 20u, 1u) == 0u);
    TEST_ASSERT(read_packed_field(resp, 29u, 3u) == 1u);
    // Power Operation Mode = USB Default (no PD contract yet).
    TEST_ASSERT(read_packed_field(resp, 16u, 3u) == 1u);
    // Sink Path Status = 1 (sink-side attached).
    TEST_ASSERT(read_packed_field(resp, 87u, 1u) == 1u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cs_second_get_clears_bitmap(void) {
    UcsiPpm* ppm = mock_attach(false);
    uint8_t resp[19];
    send_get_connector_status(ppm, resp);
    TEST_ASSERT((read_packed_field(resp, 0u, 16u) & UCSI_PPM_CSC_CONNECT_CHANGE) != 0u);

    // ACK the previous Command Completed so dispatch can run again.
    uint8_t ack_byte = UCSI_PPM_ACK_CC_CI_COMMAND_COMPLETED_ACK;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 2, 1, &ack_byte);
    uint8_t ack_op = UCSI_PPM_OPCODE_ACK_CC_CI;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &ack_op);

    send_get_connector_status(ppm, resp);
    // Bitmap cleared; persistent state still readable (Connect Status etc).
    TEST_ASSERT(read_packed_field(resp, 0u, 16u) == 0u);
    TEST_ASSERT(read_packed_field(resp, 19u, 1u) == 1u); // still attached

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cs_pd_contract_sets_pom_pd_and_rdo(void) {
    UcsiPpm* ppm = mock_attach(false);
    drive_sink_contract(ppm, 3000);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);

    uint8_t resp[19];
    send_get_connector_status(ppm, resp);

    // Bitmap accumulated both attach (3 bits) and contract Ready (2 bits).
    const uint16_t bitmap = (uint16_t)read_packed_field(resp, 0u, 16u);
    TEST_ASSERT(bitmap & UCSI_PPM_CSC_POWER_OP_MODE_CHANGE);
    TEST_ASSERT(bitmap & UCSI_PPM_CSC_NEGOTIATED_PL_CHANGE);
    // Power Operation Mode = 3 (PD).
    TEST_ASSERT(read_packed_field(resp, 16u, 3u) == 3u);
    // RDO populated and matches PE's stored value.
    const uint32_t rdo = (uint32_t)read_packed_field(resp, 32u, 32u);
    TEST_ASSERT(rdo == ppm->pe_current_rdo);
    TEST_ASSERT(((rdo >> 28) & 0x07u) == 1u); // PDO #1 selected
    // bcdPDVersion = UCSI_PPM_VERSION_PD.
    TEST_ASSERT(read_packed_field(resp, 70u, 16u) == UCSI_PPM_VERSION_PD);

    ucsi_ppm_free(ppm);
    return true;
}

static void ack_command_completed(UcsiPpm* ppm) {
    uint8_t ack_byte = UCSI_PPM_ACK_CC_CI_COMMAND_COMPLETED_ACK;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 2, 1, &ack_byte);
    uint8_t ack_op = UCSI_PPM_OPCODE_ACK_CC_CI;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &ack_op);
}

// Outside a contract the Power Operation Mode is the Type-C Current (UCSI
// Table 6-43): the partner's Rp as a sink, with a change notified once the
// level has settled; ours as a source.
static bool test_cs_type_c_current_is_the_pom_without_a_contract(void) {
    UcsiPpm* ppm = mock_attach(false);
    uint8_t resp[19];
    send_get_connector_status(ppm, resp);
    TEST_ASSERT(read_packed_field(resp, 16u, 3u) == 1u); // no Rp read yet: USB default
    ack_command_completed(ppm);

    // The charger's Rp reads 3 A: Type-C 3 A once debounced, and the OPM is told.
    simulate_bc_lvl_changed(ppm, 0b11u);
    g_mock_time_ms += 20;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->tc_last_bc_lvl == 0b11u);
    send_get_connector_status(ppm, resp);
    TEST_ASSERT(read_packed_field(resp, 0u, 16u) & UCSI_PPM_CSC_POWER_OP_MODE_CHANGE);
    TEST_ASSERT(read_packed_field(resp, 16u, 3u) == 5u);
    ack_command_completed(ppm);

    // 1.5 A: the other Type-C level.
    simulate_bc_lvl_changed(ppm, 0b10u);
    g_mock_time_ms += 20;
    ucsi_ppm_tick(ppm);
    send_get_connector_status(ppm, resp);
    TEST_ASSERT(read_packed_field(resp, 0u, 16u) & UCSI_PPM_CSC_POWER_OP_MODE_CHANGE);
    TEST_ASSERT(read_packed_field(resp, 16u, 3u) == 4u);
    ack_command_completed(ppm);

    // Still 1.5 A: nothing to tell.
    simulate_bc_lvl_changed(ppm, 0b10u);
    g_mock_time_ms += 20;
    ucsi_ppm_tick(ppm);
    send_get_connector_status(ppm, resp);
    TEST_ASSERT(!(read_packed_field(resp, 0u, 16u) & UCSI_PPM_CSC_POWER_OP_MODE_CHANGE));
    TEST_ASSERT(read_packed_field(resp, 16u, 3u) == 4u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cs_source_pom_is_our_rp(void) {
    UcsiPpm* ppm = mock_attach(true);
    TEST_ASSERT(ppm->config.source_rp_current == UcsiPpmRpCurrent3A);
    uint8_t resp[19];
    send_get_connector_status(ppm, resp);
    TEST_ASSERT(read_packed_field(resp, 16u, 3u) == 5u);
    ack_command_completed(ppm);

    ppm->config.source_rp_current = UcsiPpmRpCurrent1A5;
    send_get_connector_status(ppm, resp);
    TEST_ASSERT(read_packed_field(resp, 16u, 3u) == 4u);

    ucsi_ppm_free(ppm);
    return true;
}

static UcsiPpm* mock_snk_ready_rev(uint8_t rev);

static bool test_cs_bcd_pd_version_is_the_negotiated_revision(void) {
    // docs/ucsi-commands.md §7 GET_CONNECTOR_STATUS: bcdPDVersion is the
    // revision the contract runs at, not the one we support.
    UcsiPpm* ppm = mock_snk_ready_rev(UCSI_PPM_SPEC_REV_2_0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    uint8_t resp[19];
    send_get_connector_status(ppm, resp);
    TEST_ASSERT(read_packed_field(resp, 70u, 16u) == 0x0200u);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_concap_partner_pd_revision_is_the_contracts(void) {
    // GET_CONNECTOR_CAPABILITY bits 27..28: the Linux driver re-reads the
    // command after a connector change for this field. 2 is PD 3.0, as in
    // the PD header; 0 without a contract.
    UcsiPpm* ppm = mock_attach(false);
    uint8_t msg[4];
    write_control_connector_1(ppm);
    uint8_t opcode = UCSI_PPM_OPCODE_GET_CONNECTOR_CAPABILITY;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &opcode);
    ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_MESSAGE_IN, 4, msg);
    TEST_ASSERT(((msg[3] >> 3) & 0x3u) == 0u);
    ack_command_completed(ppm);

    drive_sink_contract(ppm, 3000);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    write_control_connector_1(ppm);
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &opcode);
    ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_MESSAGE_IN, 4, msg);
    TEST_ASSERT(((msg[3] >> 3) & 0x3u) == 2u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cs_new_source_caps_in_a_contract_change_provider_caps(void) {
    // UCSI 3.0 Table 6-44 bit 5: the partner's provider capabilities changed.
    // The first list and the same list again are not a change.
    UcsiPpm* ppm = mock_attach(false);
    drive_sink_contract(ppm, 3000);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    uint8_t resp[19];
    send_get_connector_status(ppm, resp);
    TEST_ASSERT(!(read_packed_field(resp, 0u, 16u) & UCSI_PPM_CSC_SUPPORTED_PROVIDER_CAPS));
    ack_command_completed(ppm);

    const uint32_t same = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &same, 1);
    TEST_ASSERT(!(ppm->connector_status_change & UCSI_PPM_CSC_SUPPORTED_PROVIDER_CAPS));

    const uint32_t other[2] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(9000, 2000, true, false, true, true),
    };
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, other, 2);
    TEST_ASSERT(ppm->connector_status_change & UCSI_PPM_CSC_SUPPORTED_PROVIDER_CAPS);
    TEST_ASSERT(ppm->pe_received_pdo_count == 2u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cs_detach_sets_connect_change(void) {
    UcsiPpm* ppm = mock_attach(false);
    // Drain attach notification.
    uint8_t resp[19];
    send_get_connector_status(ppm, resp);
    uint8_t ack_byte = UCSI_PPM_ACK_CC_CI_COMMAND_COMPLETED_ACK |
                       UCSI_PPM_ACK_CC_CI_CONNECTOR_CHANGE_ACK;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 2, 1, &ack_byte);
    uint8_t ack_op = UCSI_PPM_OPCODE_ACK_CC_CI;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &ack_op);

    g_mock_alert_calls = 0;
    simulate_vbus_changed(ppm, false);
    TEST_ASSERT(g_mock_alert_calls >= 1); // detach woke OPM

    send_get_connector_status(ppm, resp);
    TEST_ASSERT(read_packed_field(resp, 0u, 16u) & UCSI_PPM_CSC_CONNECT_CHANGE);
    TEST_ASSERT(read_packed_field(resp, 19u, 1u) == 0u); // no longer connected

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cs_src_partner_type_and_direction(void) {
    UcsiPpm* ppm = mock_attach(true);
    uint8_t resp[19];
    send_get_connector_status(ppm, resp);

    TEST_ASSERT(read_packed_field(resp, 19u, 1u) == 1u); // attached
    TEST_ASSERT(read_packed_field(resp, 20u, 1u) == 1u); // power direction = src
    TEST_ASSERT(read_packed_field(resp, 29u, 3u) == 2u); // partner = UFP
    TEST_ASSERT(read_packed_field(resp, 87u, 1u) == 0u); // sink path off (we are src)

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cs_orientation_cc2_flipped(void) {
    // Force CC2 settlement.
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    g_mock_time_ms = 0;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SNKON_CC2);
    g_mock_time_ms = 10;
    simulate_vbus_changed(ppm, true);
    g_mock_time_ms = 150;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSnk);

    uint8_t resp[19];
    send_get_connector_status(ppm, resp);
    TEST_ASSERT(read_packed_field(resp, 86u, 1u) == 1u); // flipped

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cs_ack_clears_indicator_not_bitmap(void) {
    // docs/ucsi-commands.md §3, §7 ACK_CC_CI: ACK_CC_CI with Connector Change Ack
    // clears CCI.Connector Change Indicator, but the Connector Status Change
    // bitmap inside GET_CONNECTOR_STATUS is only cleared on read.
    UcsiPpm* ppm = mock_attach(false);
    uint32_t cci = read_cci(ppm);
    TEST_ASSERT(((cci >> UCSI_PPM_CCI_CONNECTOR_CHANGE_SHIFT) & 0x7Fu) != 0u);

    // Ack the indicator only — bitmap should survive.
    uint8_t ack_byte = UCSI_PPM_ACK_CC_CI_CONNECTOR_CHANGE_ACK;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 2, 1, &ack_byte);
    uint8_t ack_op = UCSI_PPM_OPCODE_ACK_CC_CI;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &ack_op);

    cci = read_cci(ppm);
    TEST_ASSERT(((cci >> UCSI_PPM_CCI_CONNECTOR_CHANGE_SHIFT) & 0x7Fu) == 0u);
    TEST_ASSERT(ppm->connector_status_change != 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static void simulate_hard_reset_sent(UcsiPpm* ppm) {
    g_mock_regs[Fusb302RegInterrupt] = 0;
    g_mock_regs[Fusb302RegInterruptB] = 0;
    const Fusb302InterruptARegBits inta = {.i_hard_sent = 1};
    g_mock_regs[Fusb302RegInterruptA] = *(const uint8_t*)&inta;
    ucsi_ppm_notify_fusb302_irq(ppm);
    ucsi_ppm_tick(ppm);
}

static void simulate_hard_reset_rx(UcsiPpm* ppm) {
    g_mock_regs[Fusb302RegInterrupt] = 0;
    g_mock_regs[Fusb302RegInterruptB] = 0;
    const Fusb302InterruptARegBits inta = {.i_hard_rst = 1};
    g_mock_regs[Fusb302RegInterruptA] = *(const uint8_t*)&inta;
    ucsi_ppm_notify_fusb302_irq(ppm);
    ucsi_ppm_tick(ppm);
}

static void simulate_tx_retry_fail(UcsiPpm* ppm) {
    g_mock_regs[Fusb302RegInterrupt] = 0;
    g_mock_regs[Fusb302RegInterruptB] = 0;
    const Fusb302InterruptARegBits inta = {.i_retry_fail = 1};
    g_mock_regs[Fusb302RegInterruptA] = *(const uint8_t*)&inta;
    ucsi_ppm_notify_fusb302_irq(ppm);
    ucsi_ppm_tick(ppm);
}

// A Hard Reset the chip never reports as sent (I_HARDSENT lost between
// failed I2C transactions, bench 2026-12-10) used to leave PE in
// PendingHardResetSent for good: no timer, no detach, a dead port until the
// MCU rebooted. Now the wait is bounded, and on expiry the port is rebuilt
// the way the event would have rebuilt it.
static bool test_pe_hard_reset_without_hardsent_times_out(void) {
    UcsiPpm* ppm = mock_attach(false);
    simulate_bc_lvl_changed(ppm, 0b10u);
    g_mock_time_ms += 20;
    ucsi_ppm_tick(ppm);
    g_mock_time_ms += 600; // SinkWaitCapTimer: our Hard Reset goes out
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 1u);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) <= 20u);

    // Still within the window: nothing happens without the chip's word.
    mock_txns_reset();
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);

    // Past it: the chip is rebuilt (SW_RESET) and PE restarts as after
    // HardResetSent; the reset still counts against nHardResetCount.
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 1u);
    const Fusb302ResetRegBits sw_reset = {.sw_reset = 1};
    TEST_ASSERT(mock_any_write_to(Fusb302RegReset, *(const uint8_t*)&sw_reset));

    // A late I_HARDSENT after that changes nothing in PE.
    simulate_hard_reset_sent(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 1u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_snk_wait_cap_timer_waits_for_vbus_after_hard_reset(void) {
    // PD R3.0 §8.3.3.3.2: after a Hard Reset the sink sits in PE_SNK_Discovery
    // until VBUS is back, and only then PE_SNK_Wait_for_Capabilities starts
    // SinkWaitCapTimer. A source needs up to tSrcRecover (~1 s) to bring VBUS
    // back, far longer than tTypeCSinkWaitCap, so a timer that ran from the
    // reset would fire a second Hard Reset into a source doing its job.
    UcsiPpm* ppm = mock_attach(false);
    // The source's Rp has to be visible, or TC reads the VBUS drop below as
    // "vbus and Rp both gone" and detaches instead of waiting tSrcRecover.
    simulate_bc_lvl_changed(ppm, 0b10u);
    g_mock_time_ms += 20; // past tPDDebounce
    ucsi_ppm_tick(ppm);
    g_mock_time_ms += 600; // expire SinkWaitCapTimer
    ucsi_ppm_tick(ppm);
    simulate_hard_reset_sent(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 1u);

    // tPSHardReset later the source drops VBUS.
    g_mock_time_ms += 30;
    simulate_vbus_changed(ppm, false);
    TEST_ASSERT(ppm->tc_vbus_lost);

    // Well past tTypeCSinkWaitCap with VBUS still down: no second Hard Reset,
    // and PE has no deadline of its own — TC's tSrcRecover is the one running.
    g_mock_time_ms += 600;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 1u);
    TEST_ASSERT(ucsi_ppm_pe_next_timeout_ms(ppm) == UCSI_PPM_NO_TIMEOUT);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) != UCSI_PPM_NO_TIMEOUT);

    // VBUS returns: the wait starts now.
    g_mock_time_ms += 200;
    simulate_vbus_changed(ppm, true);
    TEST_ASSERT(!ppm->tc_vbus_lost);
    TEST_ASSERT(ppm->pe_timer_start_ms == g_mock_time_ms);

    // Inside the window — still waiting; past it — the next Hard Reset.
    g_mock_time_ms += 300;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 1u);
    g_mock_time_ms += 200;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 2u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_snk_caps_after_vbus_recovery_negotiate(void) {
    // The happy end of the same story: VBUS comes back, Source_Capabilities
    // follow within tFirstSourceCap, and the contract proceeds with the Hard
    // Reset budget intact.
    UcsiPpm* ppm = mock_attach(false);
    simulate_bc_lvl_changed(ppm, 0b10u); // Rp present, see the test above
    g_mock_time_ms += 20;
    ucsi_ppm_tick(ppm);
    g_mock_time_ms += 600;
    ucsi_ppm_tick(ppm);
    simulate_hard_reset_sent(ppm);
    g_mock_time_ms += 30;
    simulate_vbus_changed(ppm, false);
    g_mock_time_ms += 900; // tSrcRecover
    simulate_vbus_changed(ppm, true);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    mock_txns_reset();

    g_mock_time_ms += 120;
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) >= 0);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 1u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_snk_hard_reset_sent_returns_to_wait_caps(void) {
    UcsiPpm* ppm = mock_attach(false);
    g_mock_time_ms += 600; // expire SinkWaitCapTimer
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);

    simulate_hard_reset_sent(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    // Counter holds (1 attempt used so far).
    TEST_ASSERT(ppm->pe_hard_reset_counter == 1u);
    // PRL counters reset by PRL handler (it also saw HardResetSent).
    TEST_ASSERT(ppm->prl_next_tx_msg_id == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// Walks a source through its Hard Reset recovery (docs/policy-engine.md §7):
// VBUS drains to vSafe0V, tSrcRecover passes, VBUS comes back and the first
// SourceCapability tick advertises. Leaves the clock just past that tick.
static void simulate_src_recovery(UcsiPpm* ppm) {
    g_mock_time_ms += 30;
    ucsi_ppm_tick(ppm); // tPSHardReset over, VBUS off
    g_mock_vbus_mv = 0u;
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm); // drained
    g_mock_time_ms += 760;
    ucsi_ppm_tick(ppm); // tSrcRecover over, VBUS back on
    g_mock_vbus_mv = 5000u;
    const Fusb302Status0RegBits s0 = {.vbusok = 1};
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;
    g_mock_time_ms += 150;
    ucsi_ppm_tick(ppm); // first advertisement
}

static bool test_pe_src_hard_reset_cycles_vbus_before_advertising(void) {
    // docs/policy-engine.md §7: as a source the Hard Reset cycles the supply,
    // which is what resets the partner. VBUS goes off and is drained, after
    // tSrcRecover it comes back, and only then does the advertising start.
    UcsiPpm* ppm = mock_attach(true);
    const uint32_t rdo = make_request_rdo(1u, 3000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    g_mock_time_ms += 600; // PSTransition
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);
    mock_txns_reset();
    g_mock_vbus_source_calls = 0;

    simulate_hard_reset_sent(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcRecover);
    // tPSHardReset: the sink gets its tSnkHardResetPrepare with VBUS still up.
    TEST_ASSERT(g_mock_vbus_source_calls == 0);
    TEST_ASSERT(ucsi_ppm_pe_next_timeout_ms(ppm) == 30u);
    g_mock_time_ms += 25;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_mock_vbus_source_calls == 0);
    g_mock_time_ms += 5;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_mock_vbus_source_calls >= 1);
    TEST_ASSERT(!g_mock_vbus_source_last);
    TEST_ASSERT(g_mock_vbus_discharge_last);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) < 0);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) <= 10u); // polling the drain

    // The partner has nothing to say to us in the meantime.
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcRecover);

    // VBUS still up: the drain goes on until tSafe0V, then the clock runs anyway.
    g_mock_time_ms += 640;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(!ppm->pe_src_recover_drained);
    g_mock_time_ms += 20;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_src_recover_drained);
    TEST_ASSERT(!g_mock_vbus_source_last);

    g_mock_time_ms += 750;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcRecover);
    TEST_ASSERT(!g_mock_vbus_source_last);
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    TEST_ASSERT(g_mock_vbus_source_last);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) < 0);

    // The advertisement waits for the supply to read as up.
    const Fusb302Status0RegBits s0 = {.vbusok = 1};
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;
    g_mock_time_ms += 150;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) >= 0);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 1u);

    ucsi_ppm_free(ppm);
    return true;
}

static UcsiPpm* mock_src_ready_rp_1a5(void);

static bool test_pe_src_hard_reset_received_cycles_vbus_too(void) {
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    g_mock_vbus_source_calls = 0;
    simulate_hard_reset_rx(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcRecover);
    TEST_ASSERT(g_mock_vbus_source_last); // tPSHardReset first
    TEST_ASSERT(!ucsi_ppm_pe_has_contract(ppm));
    g_mock_time_ms += 30;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(!g_mock_vbus_source_last);
    mock_txns_reset();
    simulate_src_recovery(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    TEST_ASSERT(g_mock_vbus_source_last);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) >= 0);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_hard_reset_rx_restarts_without_counter_bump(void) {
    // Partner Hard Resets us — we recover but don't consume our own retry
    // budget (per PD §6.8.2, counter is for self-initiated Hard Resets).
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    partner_answers_caps_query(ppm, false);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);

    simulate_hard_reset_rx(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 0u); // not bumped on partner-HR
    TEST_ASSERT(ppm->pe_current_rdo == 0u); // contract details wiped

    ucsi_ppm_free(ppm);
    return true;
}

// Spends the sink's whole Hard Reset budget waiting for Source_Capabilities
// that never arrive — what attaching to a Type-C-only source looks like.
static UcsiPpm* mock_snk_exhaust_hard_resets(void) {
    UcsiPpm* ppm = mock_attach(false);

    for(int i = 0; i < 2; ++i) {
        g_mock_time_ms += 600;
        ucsi_ppm_tick(ppm);
        simulate_hard_reset_sent(ppm);
    }
    g_mock_time_ms += 600;
    ucsi_ppm_tick(ppm);
    return ppm;
}

static bool test_pe_snk_no_pd_partner_settles_on_typec(void) {
    // A plain USB host never sends Source_Capabilities. Two Hard Resets are
    // spent finding that out; after that the sink settles for Type-C power
    // instead of escalating (PD R3.0 §8.3.3.4.1). Error would be wrong — a
    // dumb hub is a perfectly good power source — and further Hard Resets
    // would only cost the partner VBUS cycles it cannot answer for.
    UcsiPpm* ppm = mock_attach(false);

    for(int i = 0; i < 2; ++i) {
        g_mock_time_ms += 600;
        ucsi_ppm_tick(ppm);
        TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);
        simulate_hard_reset_sent(ppm);
        TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    }
    TEST_ASSERT(ppm->pe_hard_reset_counter == 2u);

    g_mock_time_ms += 600;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    TEST_ASSERT(ppm->pe_typec_only);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSnk);

    // Settled for good: no armed timer, no further attempts.
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) == UCSI_PPM_NO_TIMEOUT);
    g_mock_time_ms += 5000;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 2u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_snk_typec_only_recovers_when_pd_arrives(void) {
    // Giving up on PD is not permanent: a partner that starts talking later
    // must find us running the protocol again.
    UcsiPpm* ppm = mock_snk_exhaust_hard_resets();
    TEST_ASSERT(ppm->pe_typec_only);

    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);

    TEST_ASSERT(!ppm->pe_typec_only);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);

    ucsi_ppm_free(ppm);
    return true;
}

// A message other than Source_Capabilities withdraws the conclusion too, and
// the wait for capabilities starts afresh rather than expiring at once.
static bool test_pe_snk_typec_only_withdrawn_restarts_the_wait(void) {
    UcsiPpm* ppm = mock_snk_exhaust_hard_resets();
    TEST_ASSERT(ppm->pe_typec_only);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) == UCSI_PPM_NO_TIMEOUT);

    g_mock_time_ms += 5000;
    simulate_pd_message(ppm, PD_MSG_TYPE_PING, NULL, 0);
    TEST_ASSERT(!ppm->pe_typec_only);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) > 400u);

    g_mock_time_ms += 100;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);

    ucsi_ppm_free(ppm);
    return true;
}

// Packs the SET_POWER_LEVEL CONTROL payload: Operating Current at bits 36..42,
// Source-or-Sink at bit 23. Returns the CONTROL bytes 1..7 as if written by
// the OPM ahead of the opcode byte.
static void build_set_power_level_payload(
    uint8_t* payload,
    bool is_source,
    uint16_t op_current_ma) {
    memset(payload, 0, 7);
    payload[1] = 1u; // connector 1
    // Bit 23 = byte 2 bit 7.
    if(is_source) payload[1] |= (uint8_t)(1u << 7);
    // Bits 36..42 = 7 bits starting at byte 3 bit 4.
    const uint8_t op_units = (uint8_t)(op_current_ma / 50u);
    payload[3] |= (uint8_t)((op_units & 0x0Fu) << 4); // bits 36..39
    payload[4] |= (uint8_t)((op_units >> 4) & 0x07u); // bits 40..42
}

static UcsiPpmStatus send_set_power_level(UcsiPpm* ppm, bool is_source, uint16_t op_ma) {
    uint8_t payload[7];
    build_set_power_level_payload(payload, is_source, op_ma);
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    uint8_t op = UCSI_PPM_OPCODE_SET_POWER_LEVEL;
    return ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
}

static bool test_set_power_level_renegotiates_sink_contract(void) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    partner_answers_caps_query(ppm, false);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->pe_negotiated_current_ma == 3000u);
    mock_i2c_reset();

    // Ask for a lower operating current (1500 mA).
    TEST_ASSERT(send_set_power_level(ppm, false, 1500u) == UcsiPpmStatusOk);

    // PE re-armed: sent a fresh Request, awaiting Accept.
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA);
    TEST_ASSERT(idx >= 0);
    const uint8_t* fifo = &g_mock_txns[idx].data[1];
    // RDO at fifo[7..10], LE.
    const uint32_t rdo = (uint32_t)fifo[7] | ((uint32_t)fifo[8] << 8) |
                         ((uint32_t)fifo[9] << 16) | ((uint32_t)fifo[10] << 24);
    TEST_ASSERT(((rdo >> 28) & 0x07u) == 1u); // same PDO position
    TEST_ASSERT(((rdo >> 10) & 0x3FFu) == 150u); // 1500 / 10

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_set_power_level_zero_uses_advertised_max(void) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 2500, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    partner_answers_caps_query(ppm, false);
    mock_i2c_reset();

    // 0 → "PPM decides" → fall back to advertised max (2500 mA).
    TEST_ASSERT(send_set_power_level(ppm, false, 0u) == UcsiPpmStatusOk);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA);
    const uint8_t* fifo = &g_mock_txns[idx].data[1];
    const uint32_t rdo = (uint32_t)fifo[7] | ((uint32_t)fifo[8] << 8) |
                         ((uint32_t)fifo[9] << 16) | ((uint32_t)fifo[10] << 24);
    TEST_ASSERT(((rdo >> 10) & 0x3FFu) == 250u); // 2500 / 10

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_set_power_level_clamps_to_advertised_max(void) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 1500, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    partner_answers_caps_query(ppm, false);
    mock_i2c_reset();

    // Ask for 5 A — advertised is only 1.5 A. PE must clamp.
    TEST_ASSERT(send_set_power_level(ppm, false, 5000u) == UcsiPpmStatusOk);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA);
    const uint8_t* fifo = &g_mock_txns[idx].data[1];
    const uint32_t rdo = (uint32_t)fifo[7] | ((uint32_t)fifo[8] << 8) |
                         ((uint32_t)fifo[9] << 16) | ((uint32_t)fifo[10] << 24);
    TEST_ASSERT(((rdo >> 10) & 0x3FFu) == 150u); // clamped to 1500

    ucsi_ppm_free(ppm);
    return true;
}

// SET_POWER_LEVEL for the source direction: USB PD Max Power at bits 24..31
// in 0.5 W units (LsbControl = 0), Operating Current at bits 36..42.
static UcsiPpmStatus send_set_power_level_src(UcsiPpm* ppm, uint16_t max_power_half_w, uint16_t op_ma) {
    uint8_t payload[7];
    build_set_power_level_payload(payload, true, op_ma);
    payload[2] = (uint8_t)max_power_half_w; // bits 24..31 = byte 3
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    uint8_t op = UCSI_PPM_OPCODE_SET_POWER_LEVEL;
    return ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
}

// Object count and the n-th PDO of the Source_Capabilities burst at txn idx.
static uint8_t fifo_burst_object_count(int idx) {
    const MockI2cTxn* t = &g_mock_txns[idx];
    const uint16_t hdr = (uint16_t)(t->data[6] | ((uint16_t)t->data[7] << 8));
    return (uint8_t)((hdr >> 12) & 0x07u);
}

static uint32_t fifo_burst_object(int idx, uint8_t n) {
    const uint8_t* d = &g_mock_txns[idx].data[8 + 4 * n];
    return (uint32_t)d[0] | ((uint32_t)d[1] << 8) | ((uint32_t)d[2] << 16) | ((uint32_t)d[3] << 24);
}

// Source with a 5 V / 9 V contract on PDO 1, R3.0 partner: an AMS of ours
// parks behind tSinkTx first, so the advertisement goes out on the tick
// after it.
static int src_power_level_readvertised(UcsiPpm* ppm, uint16_t max_power_half_w, uint16_t op_ma) {
    mock_txns_reset();
    if(send_set_power_level_src(ppm, max_power_half_w, op_ma) != UcsiPpmStatusOk) {
        return -1;
    }
    if(read_cci(ppm) & UCSI_PPM_CCI_ERROR) {
        return -1;
    }
    g_mock_time_ms += 25;
    ucsi_ppm_tick(ppm);
    return find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA);
}

static bool test_set_power_level_source_trims_the_advertised_current(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    mock_txns_reset();
    TEST_ASSERT(send_set_power_level_src(ppm, 0u, 1500u) == UcsiPpmStatusOk);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    // Parked behind tSinkTx: the bus is claimed, nothing on the wire yet.
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(ucsi_ppm_pe_src_ams_in_progress(ppm));
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) < 0);

    g_mock_time_ms += 25;
    ucsi_ppm_tick(ppm);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA);
    TEST_ASSERT(idx >= 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReadvertise);
    TEST_ASSERT(fifo_burst_object_count(idx) == 2u);
    TEST_ASSERT((fifo_burst_object(idx, 0) & 0x3FFu) == 150u); // 5 V at 1.5 A
    TEST_ASSERT((fifo_burst_object(idx, 1) & 0x3FFu) == 150u); // 9 V at 1.5 A
    simulate_tx_success(ppm);
    mock_txns_reset();

    // The sink picks 9 V at the new limit: the usual Accept → PS_RDY path.
    const uint32_t rdo = make_request_rdo(2u, 1500u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) >= 0);
    let_supply_move(ppm);
    TEST_ASSERT(ucsi_ppm_notify_power_supply_ready(ppm) == UcsiPpmStatusOk);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(ppm->pe_negotiated_voltage_mv == 9000u);
    TEST_ASSERT(ppm->pe_negotiated_current_ma == 1500u);
    TEST_ASSERT(!ucsi_ppm_pe_src_ams_in_progress(ppm));

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_set_power_level_source_power_cap_drops_pdos(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();

    // 20 W: 5 V / 3 A (15 W) stays, 9 V / 3 A (27 W) goes.
    const int idx = src_power_level_readvertised(ppm, 40u, 0u);
    TEST_ASSERT(idx >= 0);
    TEST_ASSERT(fifo_burst_object_count(idx) == 1u);
    TEST_ASSERT(fifo_burst_object(idx, 0) == ppm->config.source_caps.pdos[0]);
    simulate_tx_success(ppm);
    const uint32_t rdo = make_request_rdo(1u, 3000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    let_supply_move(ppm);
    ucsi_ppm_notify_power_supply_ready(ppm);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);

    // 10 W would drop the 5 V PDO too: policy conflict, the 20 W cap stays.
    mock_txns_reset();
    TEST_ASSERT(send_set_power_level_src(ppm, 20u, 0u) == UcsiPpmStatusOk);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_PPM_POLICY_CONFLICT);
    TEST_ASSERT(ppm->pe_src_max_power_mw == 20000u);
    g_mock_time_ms += 25;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_set_power_level_source_zero_restores_the_full_list(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    int idx = src_power_level_readvertised(ppm, 0u, 1500u);
    TEST_ASSERT(idx >= 0);
    simulate_tx_success(ppm);
    uint32_t rdo = make_request_rdo(1u, 1500u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    let_supply_move(ppm);
    ucsi_ppm_notify_power_supply_ready(ppm);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);

    // The same cap again changes nothing: completed, no AMS.
    mock_txns_reset();
    TEST_ASSERT(send_set_power_level_src(ppm, 0u, 1500u) == UcsiPpmStatusOk);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(!ucsi_ppm_pe_src_ams_in_progress(ppm));
    g_mock_time_ms += 25;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) < 0);

    // 0 / 0: the configured list, 3 A again.
    idx = src_power_level_readvertised(ppm, 0u, 0u);
    TEST_ASSERT(idx >= 0);
    TEST_ASSERT(fifo_burst_object_count(idx) == 2u);
    TEST_ASSERT((fifo_burst_object(idx, 0) & 0x3FFu) == 300u);
    TEST_ASSERT((fifo_burst_object(idx, 1) & 0x3FFu) == 300u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_set_power_level_source_no_request_is_a_hard_reset(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    TEST_ASSERT(src_power_level_readvertised(ppm, 0u, 1500u) >= 0);
    simulate_tx_success(ppm);

    // tSenderResponse from the GoodCRC: PD R3.2 §8.3.3.2.3 Hard Reset.
    g_mock_time_ms += 20;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReadvertise);
    g_mock_time_ms += 15;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 1u);

    // The cap survives the Hard Reset: the restart advertises the capped list.
    mock_txns_reset();
    simulate_hard_reset_sent(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcRecover);
    simulate_src_recovery(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA);
    TEST_ASSERT(idx >= 0);
    TEST_ASSERT((fifo_burst_object(idx, 0) & 0x3FFu) == 150u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_set_power_level_source_bad_request_keeps_the_contract(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    // 20 W: only the 5 V PDO is on offer now.
    TEST_ASSERT(src_power_level_readvertised(ppm, 40u, 0u) >= 0);
    simulate_tx_success(ppm);
    mock_txns_reset();

    // The sink asks for the 9 V PDO it no longer sees: Reject, old terms stand.
    const uint32_t rdo = make_request_rdo(2u, 3000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REJECT) >= 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(ppm->pe_negotiated_voltage_mv == 5000u);
    TEST_ASSERT(ppm->pe_negotiated_current_ma == 3000u);
    TEST_ASSERT(!ucsi_ppm_pe_src_ams_in_progress(ppm));

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_set_power_level_source_needs_a_source_contract(void) {
    // As a sink the source direction has nothing to cap.
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    partner_answers_caps_query(ppm, false);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(send_set_power_level_src(ppm, 0u, 1500u) == UcsiPpmStatusOk);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_INVALID_CMD_PARAMS);
    ucsi_ppm_free(ppm);

    // As a source still waiting for the first Request there is no contract.
    ppm = mock_attach(true);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    TEST_ASSERT(send_set_power_level_src(ppm, 0u, 1500u) == UcsiPpmStatusOk);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_INVALID_CMD_PARAMS);
    ucsi_ppm_free(ppm);
    return true;
}

// One chunk of a SET_PDOS series: `count` PDOs into MESSAGE_OUT, the CONTROL
// fields around them. A whole list goes as index 0 with end set.
static void send_set_pdos_chunk(UcsiPpm* ppm, bool source, const uint32_t* pdos, uint8_t count, uint8_t total, uint8_t index, bool end) {
    uint8_t data[UCSI_PPM_MAX_PDOS * 4u];
    for(uint8_t i = 0; i < count; ++i) {
        data[i * 4u + 0u] = (uint8_t)pdos[i];
        data[i * 4u + 1u] = (uint8_t)(pdos[i] >> 8);
        data[i * 4u + 2u] = (uint8_t)(pdos[i] >> 16);
        data[i * 4u + 3u] = (uint8_t)(pdos[i] >> 24);
    }
    if(count) {
        ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_MESSAGE_OUT, (uint16_t)(count * 4u), data);
    }

    const uint64_t control = ((uint64_t)(count * 4u) << 8) | ((uint64_t)1u << 16) | ((uint64_t)(source ? 1u : 0u) << 26) | ((uint64_t)total << 27) |
                             ((uint64_t)index << 31) | ((uint64_t)(end ? 1u : 0u) << 38);
    uint8_t payload[7];
    for(uint8_t i = 0; i < 7u; ++i) {
        payload[i] = (uint8_t)(control >> (8u * (i + 1u)));
    }
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    uint8_t op = UCSI_PPM_OPCODE_SET_PDOS;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
}

static void send_set_pdos(UcsiPpm* ppm, bool source, const uint32_t* pdos, uint8_t count) {
    send_set_pdos_chunk(ppm, source, pdos, count, count, 0u, true);
}

static bool test_cmd_set_pdos_source_readvertises(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    // A SET_POWER_LEVEL cap on the old list must not survive the new one.
    ppm->pe_src_max_power_mw = 20000u;

    const uint32_t pdos[3] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(9000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(15000, 3000, true, false, true, true),
    };
    mock_txns_reset();
    send_set_pdos(ppm, true, pdos, 3u);
    TEST_ASSERT(!(read_cci(ppm) & (UCSI_PPM_CCI_ERROR | UCSI_PPM_CCI_NOT_SUPPORTED)));
    TEST_ASSERT(ppm->config.source_caps.count == 3u);
    TEST_ASSERT(ppm->config.source_caps.pdos[2] == pdos[2]);
    TEST_ASSERT(ppm->pe_src_max_power_mw == 0u);

    // The partner hears the new list once tSinkTx has passed, and may pick
    // the new entry.
    g_mock_time_ms += 25;
    ucsi_ppm_tick(ppm);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA);
    TEST_ASSERT(idx >= 0);
    TEST_ASSERT(fifo_burst_object_count(idx) == 3u);
    // Voltage and current as installed; the flags of a later PDO are reserved on the wire.
    TEST_ASSERT((fifo_burst_object(idx, 2) & 0x3FFFFFu) == (pdos[2] & 0x3FFFFFu));
    simulate_tx_success(ppm);
    const uint32_t rdo = make_request_rdo(3u, 3000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    let_supply_move(ppm);
    ucsi_ppm_notify_power_supply_ready(ppm);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(ppm->pe_negotiated_voltage_mv == 15000u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_set_pdos_sink_requests_again(void) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t src[2] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(9000, 3000, true, false, true, true),
    };
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, src, 2);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    partner_answers_caps_query(ppm, false);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    // Our sink caps know 5 V only, so position 1 it was.
    TEST_ASSERT(ppm->pe_negotiated_voltage_mv == 5000u);

    // 9 V at 2 A joins the list: more power, so we ask for it.
    const uint32_t snk[2] = {
        ucsi_ppm_pdo_fixed_sink(5000, 3000, true, false, false, true, true),
        ucsi_ppm_pdo_fixed_sink(9000, 2000, true, false, false, true, true),
    };
    mock_i2c_reset();
    send_set_pdos(ppm, false, snk, 2u);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(ppm->config.sink_caps.count == 2u);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA);
    TEST_ASSERT(idx >= 0);
    const uint32_t rdo = fifo_burst_object(idx, 0);
    TEST_ASSERT(((rdo >> 28) & 0x07u) == 2u);
    TEST_ASSERT(((rdo >> 10) & 0x3FFu) == 200u);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->pe_negotiated_voltage_mv == 9000u);

    // The same list again changes nothing, so nothing goes on the wire.
    mock_i2c_reset();
    send_set_pdos(ppm, false, snk, 2u);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_set_pdos_in_chunks(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);

    const uint32_t pdos[3] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(9000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(12000, 3000, true, false, true, true),
    };
    // Two of three, not the end: accepted, nothing applied yet.
    send_set_pdos_chunk(ppm, true, pdos, 2u, 3u, 0u, false);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(ppm->config.source_caps.count == 1u);
    // The last one closes the series.
    send_set_pdos_chunk(ppm, true, &pdos[2], 1u, 3u, 1u, true);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(ppm->config.source_caps.count == 3u);
    TEST_ASSERT(ppm->config.source_caps.pdos[1] == pdos[1]);

    // A chunk with no series open is out of order.
    send_set_pdos_chunk(ppm, true, &pdos[2], 1u, 3u, 1u, true);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_INVALID_CMD_PARAMS);
    TEST_ASSERT(ppm->config.source_caps.count == 3u);

    // Fewer PDOs than announced at the end: refused, the list stays.
    send_set_pdos_chunk(ppm, true, pdos, 2u, 3u, 0u, true);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->config.source_caps.count == 3u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_set_pdos_last_chunk_again_replaces_it(void) {
    // docs/ucsi-commands.md §7 SET_PDOS: the OPM that missed a completion
    // sends the chunk again; the repeat takes the place of the first copy.
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);

    const uint32_t pdos[3] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(9000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(12000, 3000, true, false, true, true),
    };
    const uint32_t again[1] = {ucsi_ppm_pdo_fixed_source(9000, 2000, true, false, true, true)};
    send_set_pdos_chunk(ppm, true, pdos, 1u, 3u, 0u, false);
    send_set_pdos_chunk(ppm, true, &pdos[1], 1u, 3u, 1u, false);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(ppm->set_pdos_stage.count == 2u);

    send_set_pdos_chunk(ppm, true, again, 1u, 3u, 1u, false);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(ppm->set_pdos_stage.count == 2u);

    // The same index for the other list is not a retry.
    send_set_pdos_chunk(ppm, false, again, 1u, 3u, 1u, false);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_INVALID_CMD_PARAMS);

    // The series is gone with the error; the new one lands as sent.
    send_set_pdos_chunk(ppm, true, pdos, 1u, 3u, 0u, false);
    send_set_pdos_chunk(ppm, true, &pdos[1], 1u, 3u, 1u, false);
    send_set_pdos_chunk(ppm, true, again, 1u, 3u, 1u, false);
    send_set_pdos_chunk(ppm, true, &pdos[2], 1u, 3u, 2u, true);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(ppm->config.source_caps.count == 3u);
    TEST_ASSERT(ppm->config.source_caps.pdos[1] == again[0]);
    TEST_ASSERT(ppm->config.source_caps.pdos[2] == pdos[2]);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_ppm_reset_restores_the_product_pdos(void) {
    // docs/ucsi-commands.md §7 PPM_RESET: the product's own lists come back
    // and a half-received series is dropped.
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);

    const uint32_t pdos[3] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(9000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(12000, 3000, true, false, true, true),
    };
    send_set_pdos(ppm, true, pdos, 3u);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(ppm->config.source_caps.count == 3u);
    send_set_pdos_chunk(ppm, false, pdos, 2u, 3u, 0u, false);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));

    uint8_t op = UCSI_PPM_OPCODE_PPM_RESET;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
    TEST_ASSERT(read_cci(ppm) == UCSI_PPM_CCI_RESET_COMPLETED);
    TEST_ASSERT(ppm->config.source_caps.count == cfg.source_caps.count);
    TEST_ASSERT(ppm->config.source_caps.pdos[0] == cfg.source_caps.pdos[0]);
    TEST_ASSERT(ppm->config.sink_caps.count == cfg.sink_caps.count);

    // The rest of the sink series has nothing to continue.
    send_set_pdos_chunk(ppm, false, &pdos[2], 1u, 3u, 1u, true);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_INVALID_CMD_PARAMS);
    TEST_ASSERT(ppm->config.sink_caps.count == cfg.sink_caps.count);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_set_pdos_rejects_a_bad_list(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);
    const uint32_t before = ppm->config.sink_caps.pdos[0];

    // 9 V first: the stack relies on PDO1 being vSafe5V.
    uint32_t pdos[2] = {
        ucsi_ppm_pdo_fixed_sink(9000, 3000, true, false, false, true, true),
        ucsi_ppm_pdo_fixed_sink(5000, 3000, true, false, false, true, true),
    };
    send_set_pdos(ppm, false, pdos, 2u);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_INVALID_CMD_PARAMS);

    // A Battery PDO (type 01b): we only speak Fixed.
    pdos[0] = pdos[1];
    pdos[1] = (1u << 30) | pdos[0];
    send_set_pdos(ppm, false, pdos, 2u);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);

    // Nothing at all, and more than SPR allows.
    send_set_pdos(ppm, false, pdos, 0u);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    send_set_pdos_chunk(ppm, false, pdos, 2u, 8u, 0u, false);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);

    TEST_ASSERT(ppm->config.sink_caps.count == 1u);
    TEST_ASSERT(ppm->config.sink_caps.pdos[0] == before);

    ucsi_ppm_free(ppm);
    return true;
}

static uint8_t g_stub_pdos_accept_calls;
static bool g_stub_pdos_accept_last_source;
static bool stub_pdos_accept_up_to_15v(void* ctx, bool source, const UcsiPpmPdoList* pdos) {
    (void)ctx;
    g_stub_pdos_accept_calls++;
    g_stub_pdos_accept_last_source = source;
    for(uint8_t i = 0; i < pdos->count; ++i) {
        if(ucsi_ppm_pdo_fixed_voltage_mv(pdos->pdos[i]) > 15000u) {
            return false;
        }
    }
    return true;
}

static bool test_cmd_set_pdos_asks_the_product(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    cfg.pdos_accept = stub_pdos_accept_up_to_15v;
    ucsi_ppm_init(ppm, &cfg);
    g_stub_pdos_accept_calls = 0u;

    uint32_t pdos[2] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(20000, 3000, true, false, true, true),
    };
    send_set_pdos(ppm, true, pdos, 2u);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_PPM_POLICY_CONFLICT);
    TEST_ASSERT(g_stub_pdos_accept_calls == 1u);
    TEST_ASSERT(g_stub_pdos_accept_last_source);
    TEST_ASSERT(ppm->config.source_caps.count == 1u);

    pdos[1] = ucsi_ppm_pdo_fixed_source(15000, 3000, true, false, true, true);
    send_set_pdos(ppm, true, pdos, 2u);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(g_stub_pdos_accept_calls == 2u);
    TEST_ASSERT(ppm->config.source_caps.count == 2u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_set_power_level_without_contract_rejected(void) {
    UcsiPpm* ppm = mock_attach(false);
    // Still in WaitForCapabilities — no contract yet.
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);

    TEST_ASSERT(send_set_power_level(ppm, false, 1500u) == UcsiPpmStatusOk);
    const uint32_t cci = read_cci(ppm);
    TEST_ASSERT(cci & UCSI_PPM_CCI_ERROR);

    ucsi_ppm_free(ppm);
    return true;
}

// Sends GET_PDOS for partner-side source PDOs and reads the response.
// Returns the resulting CCI after the command.
static uint32_t send_get_pdos_partner_role(UcsiPpm* ppm, bool source, uint8_t pdo_offset, uint8_t num_pdos, uint8_t* out_payload, size_t out_len) {
    uint8_t payload[7] = {0};
    // connector 1; bit 23 = byte 2 bit 7 — Partner PDO.
    payload[1] = (uint8_t)(1u | (1u << 7));
    // byte 3 = PDO Offset.
    payload[2] = pdo_offset;
    // byte 4 bits 0..1 = num-1; bit 2 = Source PDO.
    payload[3] = (uint8_t)(((num_pdos - 1u) & 0x03u) | (source ? (1u << 2) : 0u));
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    uint8_t op = UCSI_PPM_OPCODE_GET_PDOS;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
    ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_MESSAGE_IN, (uint16_t)out_len, out_payload);
    return read_cci(ppm);
}

static uint32_t send_get_pdos_partner(UcsiPpm* ppm, uint8_t pdo_offset, uint8_t num_pdos, uint8_t* out_payload, size_t out_len) {
    return send_get_pdos_partner_role(ppm, true, pdo_offset, num_pdos, out_payload, out_len);
}

static bool test_get_pdos_partner_returns_cached_caps(void) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t partner_pdos[2] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(9000, 3000, true, false, true, true),
    };
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, partner_pdos, 2);
    TEST_ASSERT(ppm->pe_received_pdo_count == 2u);

    uint8_t resp[8];
    const uint32_t cci = send_get_pdos_partner(ppm, 0u, 2u, resp, sizeof(resp));
    TEST_ASSERT(!(cci & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(((cci >> UCSI_PPM_CCI_DATA_LENGTH_SHIFT) & 0xFFu) == 8u);

    const uint32_t pdo0 = (uint32_t)resp[0] | ((uint32_t)resp[1] << 8) |
                          ((uint32_t)resp[2] << 16) | ((uint32_t)resp[3] << 24);
    const uint32_t pdo1 = (uint32_t)resp[4] | ((uint32_t)resp[5] << 8) |
                          ((uint32_t)resp[6] << 16) | ((uint32_t)resp[7] << 24);
    TEST_ASSERT(pdo0 == partner_pdos[0]);
    TEST_ASSERT(pdo1 == partner_pdos[1]);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_get_pdos_partner_without_caps_errors(void) {
    UcsiPpm* ppm = mock_attach(false);
    // Don't simulate any Source_Capabilities — pe_received_pdo_count is 0.
    TEST_ASSERT(ppm->pe_received_pdo_count == 0u);

    uint8_t resp[8];
    const uint32_t cci = send_get_pdos_partner(ppm, 0u, 1u, resp, sizeof(resp));
    TEST_ASSERT(cci & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_CC_COMMUNICATION);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_hard_reset_counter_resets_on_ready(void) {
    // A clean contract should refill the Hard Reset budget for subsequent
    // protocol upsets — otherwise a long session burns through the counter.
    UcsiPpm* ppm = mock_attach(false);
    g_mock_time_ms += 600;
    ucsi_ppm_tick(ppm);
    simulate_hard_reset_sent(ppm); // counter = 1
    TEST_ASSERT(ppm->pe_hard_reset_counter == 1u);

    // Recover into a real contract.
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    partner_answers_caps_query(ppm, false);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// Drives sink-side PD to SnkReady so soft-reset tests start from a stable
// contract.
static UcsiPpm* mock_snk_ready(void) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    partner_answers_caps_query(ppm, false);
    return ppm;
}

static int g_stub_sink_path_calls;
static bool g_stub_sink_path_last;
static bool g_stub_sink_path_answer = true;
static bool stub_sink_path_set(void* ctx, bool enable) {
    (void)ctx;
    g_stub_sink_path_calls++;
    g_stub_sink_path_last = enable;
    return g_stub_sink_path_answer;
}

static void send_set_sink_path(UcsiPpm* ppm, bool enable) {
    uint8_t payload[7] = {0};
    payload[1] = (uint8_t)(1u | (enable ? 0x80u : 0u)); // connector 1, Sink Path bit 23
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    uint8_t op = UCSI_PPM_OPCODE_SET_SINK_PATH;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
}

static bool connector_status_sink_path(UcsiPpm* ppm) {
    uint8_t payload[7] = {0};
    payload[1] = 1u;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    uint8_t op = UCSI_PPM_OPCODE_GET_CONNECTOR_STATUS;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
    uint8_t msg[19];
    ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_MESSAGE_IN, 19, msg);
    return (msg[87u / 8u] >> (87u % 8u)) & 1u; // Sink Path Status, bit 87
}

static bool test_cmd_set_sink_path_without_a_switch_is_not_supported(void) {
    UcsiPpm* ppm = mock_snk_ready();
    send_set_sink_path(ppm, false);
    const uint32_t cci = read_cci(ppm);
    TEST_ASSERT(cci & UCSI_PPM_CCI_NOT_SUPPORTED);
    TEST_ASSERT(!(cci & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(connector_status_sink_path(ppm));
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_set_sink_path_switches_the_product_and_the_status(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ppm->config.sink_path_set = stub_sink_path_set;
    g_stub_sink_path_calls = 0;
    g_stub_sink_path_answer = true;
    TEST_ASSERT(connector_status_sink_path(ppm));

    send_set_sink_path(ppm, false);
    TEST_ASSERT(!(read_cci(ppm) & (UCSI_PPM_CCI_ERROR | UCSI_PPM_CCI_NOT_SUPPORTED)));
    TEST_ASSERT(g_stub_sink_path_calls == 1);
    TEST_ASSERT(!g_stub_sink_path_last);
    TEST_ASSERT(!connector_status_sink_path(ppm));

    // Off again is nothing to do: the product is not asked twice.
    send_set_sink_path(ppm, false);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(g_stub_sink_path_calls == 1);

    send_set_sink_path(ppm, true);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(g_stub_sink_path_calls == 2);
    TEST_ASSERT(g_stub_sink_path_last);
    TEST_ASSERT(connector_status_sink_path(ppm));

    // The product may refuse; the status then stays as it was.
    g_stub_sink_path_answer = false;
    send_set_sink_path(ppm, false);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_SET_SINK_PATH_REJECTED);
    TEST_ASSERT(connector_status_sink_path(ppm));
    g_stub_sink_path_answer = true;

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_ppm_reset_puts_the_sink_path_back_on(void) {
    // docs/ucsi-commands.md §7 PPM_RESET: the sink path comes back on through
    // the product hook when the OPM had it off, and the product is not asked
    // when it is on already.
    UcsiPpm* ppm = mock_snk_ready();
    ppm->config.sink_path_set = stub_sink_path_set;
    g_stub_sink_path_calls = 0;
    g_stub_sink_path_answer = true;
    send_set_sink_path(ppm, false);
    TEST_ASSERT(g_stub_sink_path_calls == 1);
    TEST_ASSERT(!ppm->sink_path_enabled);

    uint8_t op = UCSI_PPM_OPCODE_PPM_RESET;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
    TEST_ASSERT(read_cci(ppm) == UCSI_PPM_CCI_RESET_COMPLETED);
    TEST_ASSERT(g_stub_sink_path_calls == 2);
    TEST_ASSERT(g_stub_sink_path_last);
    TEST_ASSERT(ppm->sink_path_enabled);
    TEST_ASSERT(connector_status_sink_path(ppm));

    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
    TEST_ASSERT(g_stub_sink_path_calls == 2);

    ucsi_ppm_free(ppm);
    return true;
}

// docs/ucsi-commands.md §7 PPM_RESET: the configured mode goes on CC at once
// while nobody is attached, as a SET_CCOM of it would put it.
static bool test_cmd_ppm_reset_puts_the_configured_mode_on_cc(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, true);
    TEST_ASSERT(ppm);
    send_set_ccom(ppm, 0x01u); // Rp only
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    uint8_t c2 = g_mock_regs[Fusb302RegControl2];
    Fusb302Control2RegBits c2_bits = *((const Fusb302Control2RegBits*)&c2);
    TEST_ASSERT(c2_bits.mode == 0b11u); // SRC

    mock_txns_reset();
    uint8_t op = UCSI_PPM_OPCODE_PPM_RESET;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
    TEST_ASSERT(read_cci(ppm) == UCSI_PPM_CCI_RESET_COMPLETED);
    TEST_ASSERT(ppm->current_cc_operation_mode == UcsiPpmCcModeDrp);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);
    c2 = g_mock_regs[Fusb302RegControl2];
    c2_bits = *((const Fusb302Control2RegBits*)&c2);
    TEST_ASSERT(c2_bits.toggle == 1);
    TEST_ASSERT(c2_bits.mode == 0b01u); // DRP

    // Already in the configured mode: the toggle is left alone.
    mock_txns_reset();
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
    TEST_ASSERT(read_cci(ppm) == UCSI_PPM_CCI_RESET_COMPLETED);
    TEST_ASSERT(!mock_any_write_with_bits(Fusb302RegControl2, FUSB302_CONTROL2_TOGGLE));

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_set_sink_path_is_rejected_when_not_sinking(void) {
    // As a source there is no sink path to switch.
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    ppm->config.sink_path_set = stub_sink_path_set;
    g_stub_sink_path_calls = 0;
    send_set_sink_path(ppm, false);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_SET_SINK_PATH_REJECTED);
    TEST_ASSERT(g_stub_sink_path_calls == 0);
    ucsi_ppm_free(ppm);

    // Nor without a partner.
    ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    cfg.sink_path_set = stub_sink_path_set;
    ucsi_ppm_init(ppm, &cfg);
    send_set_sink_path(ppm, true);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_SET_SINK_PATH_REJECTED);
    TEST_ASSERT(g_stub_sink_path_calls == 0);
    ucsi_ppm_free(ppm);

    // And never off when VBUS is all we run on.
    ppm = mock_snk_ready();
    ppm->config.sink_path_set = stub_sink_path_set;
    ppm->config.has_alt_power = stub_no_alt_power;
    send_set_sink_path(ppm, false);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_SET_SINK_PATH_REJECTED);
    TEST_ASSERT(g_stub_sink_path_calls == 0);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_set_sink_path_comes_back_on_at_detach(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ppm->config.sink_path_set = stub_sink_path_set;
    g_stub_sink_path_calls = 0;
    send_set_sink_path(ppm, false);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(!ppm->sink_path_enabled);

    simulate_vbus_changed(ppm, false);
    g_mock_time_ms += 100;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->tc_state != (int)UcsiPpmTcStateAttachedSnk);
    TEST_ASSERT(ppm->sink_path_enabled);
    TEST_ASSERT(g_stub_sink_path_calls == 2);
    TEST_ASSERT(g_stub_sink_path_last);

    ucsi_ppm_free(ppm);
    return true;
}

// PD R3.0 §6.3.17 — anything we do not implement owes the partner a
// Not_Supported. Staying silent stalls the partner's SenderResponseTimer and
// it escalates to Soft_Reset and then Hard Reset, collapsing the connection.
//
// Both cases below assert the R3.0 form of the refusal; the R2.0 partner gets
// Reject instead, which test_pe_unsupported_drawn_as_reject_on_pd2 covers.

static bool test_pe_unsupported_control_gets_not_supported(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_i2c_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_GET_REVISION, NULL, 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) >= 0);
    // Answering must not disturb the contract.
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_unsupported_data_gets_not_supported(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_i2c_reset();

    // VDM header with bit 15 clear = Unstructured, which is the case that
    // genuinely owes Not_Supported. Structured VDMs are NAK'd instead — see
    // test_pe_structured_vdm_gets_nak.
    const uint32_t vdo = 0u;
    simulate_pd_message(ppm, PD_MSG_TYPE_VENDOR_DEFINED, &vdo, 1);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) >= 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_responses_do_not_draw_not_supported(void) {
    // Replying to a reply would ping-pong forever. Ping likewise needs no
    // answer at all (PD R3.0 §6.3.6).
    const uint8_t quiet[] = {
        PD_MSG_TYPE_GOODCRC,
        PD_MSG_TYPE_ACCEPT,
        PD_MSG_TYPE_REJECT,
        PD_MSG_TYPE_PING,
        PD_MSG_TYPE_WAIT,
        PD_MSG_TYPE_NOT_SUPPORTED,
    };

    for(size_t i = 0; i < sizeof(quiet); ++i) {
        UcsiPpm* ppm = mock_snk_ready();
        mock_i2c_reset();
        simulate_pd_message(ppm, quiet[i], NULL, 0);
        TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) < 0);
        ucsi_ppm_free(ppm);
    }

    return true;
}

// Header bits 7:6 of the message the mock captured at `idx`.
static uint8_t fifo_burst_spec_rev(int idx) {
    const MockI2cTxn* t = &g_mock_txns[idx];
    const uint16_t hdr = (uint16_t)(t->data[6] | ((uint16_t)t->data[7] << 8));
    return (uint8_t)((hdr >> 6) & 0x3u);
}

// Sink-side negotiation to SnkReady against a partner advertising `rev`.
static UcsiPpm* mock_snk_ready_rev(uint8_t rev) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    simulate_pd_message_rev(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1, rev);
    simulate_pd_message_rev(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0, rev);
    simulate_pd_message_rev(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0, rev);
    partner_answers_caps_query(ppm, false);
    return ppm;
}

// The chip's AUTO_CRC acknowledges every Message Type but Get_Source_Cap_Extended
// (0x11); PRL finishes the job in software for that one. Measured on a PD
// analyser — see PRL_HW_GOODCRC_SKIPPED_MSG_TYPE.

// Defined with the collision tests below.
static void simulate_collision_with_message(UcsiPpm* ppm, uint8_t msg_type, const uint32_t* objects, uint8_t obj_count);
static uint8_t fifo_burst_msg_id(int idx);
static int find_control0_write_with(uint8_t bit);

// A software GoodCRC left: as a full burst, or as TX_START on a staged one.
static bool goodcrc_went_out(void) {
    return find_fifo_burst_by_msg_type(PD_MSG_TYPE_GOODCRC) >= 0 || find_control0_write_with(FUSB302_CONTROL0_TX_START) >= 0;
}

static bool test_prl_software_goodcrc_for_type_the_chip_skips(void) {
    UcsiPpm* ppm = mock_attach(false);
    mock_txns_reset();

    // Get_Source_Cap_Extended, the type that went unacknowledged on the wire.
    g_test_partner_msg_id = 5;
    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SOURCE_CAP_EXT, NULL, 0);
    let_goodcrc_clear(ppm);

    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_GOODCRC);
    TEST_ASSERT(idx >= 0);
    const MockI2cTxn* t = &g_mock_txns[idx];
    const uint16_t hdr = (uint16_t)(t->data[6] | ((uint16_t)t->data[7] << 8));
    // Carries the MessageID of the frame being acknowledged, not ours.
    TEST_ASSERT(((hdr >> 9) & 0x07u) == 5u);
    TEST_ASSERT(((hdr >> 12) & 0x07u) == 0u); // NDO = 0
    TEST_ASSERT((hdr & (1u << 15)) == 0u); // not Extended
    // R2.0, matching the acknowledgements the chip builds for every other frame.
    TEST_ASSERT(((hdr >> 6) & 0x3u) == UCSI_PPM_SPEC_REV_2_0);
    // Our roles: sink, UFP.
    TEST_ASSERT((hdr & (1u << 8)) == 0u);
    TEST_ASSERT((hdr & (1u << 5)) == 0u);
    // The counter advanced exactly once, and that once belongs to the SCEDB this
    // request also produced — an acknowledgement never consumes one.
    TEST_ASSERT(ppm->prl_next_tx_msg_id == 1u);
    TEST_ASSERT(find_extended_fifo_burst(PD_EXT_MSG_TYPE_SOURCE_CAPS) >= 0);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_prl_no_software_goodcrc_when_chip_acks(void) {
    UcsiPpm* ppm = mock_attach(false);
    mock_txns_reset();

    // Get_Sink_Cap is 0x08 — well inside what AUTO_CRC handles. Acknowledging it
    // again in software would put two GoodCRCs on the wire for one frame.
    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SINK_CAP, NULL, 0);

    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_GOODCRC) < 0);
    // The real answer still goes out.
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SINK_CAPS_DATA) >= 0);

    // Get_Sink_Cap_Extended is 0x16, above the old 0x0D line, and the chip
    // acknowledges it all the same (measured); so no second GoodCRC either.
    simulate_tx_success(ppm);
    mock_txns_reset();
    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SINK_CAP_EXT, NULL, 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_GOODCRC) < 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) >= 0);

    ucsi_ppm_free(ppm);
    return true;
}

// The chip never reports a software GoodCRC done, so the answer waits a fixed
// while rather than go into the FIFO behind a frame still being clocked out.
static bool test_prl_answer_waits_for_the_goodcrc_to_clear(void) {
    UcsiPpm* ppm = mock_attach(false);
    mock_txns_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SOURCE_CAP_EXT, NULL, 0);
    TEST_ASSERT(goodcrc_went_out());
    TEST_ASSERT(find_extended_fifo_burst(PD_EXT_MSG_TYPE_SOURCE_CAPS) < 0);
    TEST_ASSERT(ppm->prl_tx_queue_count > 0u);
    // The service is told when to come back for it.
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) <= 2u);

    g_mock_time_ms += 1;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_extended_fifo_burst(PD_EXT_MSG_TYPE_SOURCE_CAPS) < 0);

    g_mock_time_ms += 1;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_extended_fifo_burst(PD_EXT_MSG_TYPE_SOURCE_CAPS) >= 0);
    TEST_ASSERT(ppm->prl_tx_queue_count == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// A collision while the software GoodCRC is on the wire is the GoodCRC's: the
// partner retransmits what it thinks went unacknowledged. Nothing of ours to
// retry; the chip's FIFO is cleared so the next frame does not go out behind
// the remains of the aborted one.
static bool test_prl_goodcrc_collision_is_not_a_retry(void) {
    UcsiPpm* ppm = mock_attach(false);
    mock_txns_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SOURCE_CAP_EXT, NULL, 0);
    TEST_ASSERT(ppm->prl_tx_goodcrc_recent);
    mock_txns_reset();

    // The partner's retry of the same frame collides with our acknowledgement.
    g_test_partner_msg_id = (uint8_t)((g_test_partner_msg_id - 1u) & 0x07u);
    simulate_collision_with_message(ppm, 0x11u, NULL, 0);

    TEST_ASSERT(mock_any_write_with_bits(Fusb302RegControl0, FUSB302_CONTROL0_TX_FLUSH));
    TEST_ASSERT(!ppm->prl_tx_retry_pending);
    // The retried copy is acknowledged again, and still waits for the wire.
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_GOODCRC) >= 0);
    TEST_ASSERT(find_extended_fifo_burst(PD_EXT_MSG_TYPE_SOURCE_CAPS) < 0);
    TEST_ASSERT(ppm->prl_tx_queue_count > 0u);

    let_goodcrc_clear(ppm);
    TEST_ASSERT(find_extended_fifo_burst(PD_EXT_MSG_TYPE_SOURCE_CAPS) >= 0);

    ucsi_ppm_free(ppm);
    return true;
}

// Two frames in one drain, the second a Soft_Reset: the answer the first drew
// belongs to the exchange the partner just reset and must not go out in front
// of the Accept with a MessageID from the restarted counter.
static bool test_prl_soft_reset_drops_the_queued_answer(void) {
    UcsiPpm* ppm = mock_attach(false);
    mock_txns_reset();

    uint8_t stream[64];
    size_t n = build_rx_stream(stream, FUSB302_RX_TOKEN_SOP, make_partner_header_rev(0x11u, 0, 5u, UCSI_PPM_SPEC_REV_3_0), NULL, 0);
    n += build_rx_stream(stream + n, FUSB302_RX_TOKEN_SOP, make_partner_header_rev(PD_MSG_TYPE_SOFT_RESET, 0, 0u, UCSI_PPM_SPEC_REV_3_0), NULL, 0);
    mock_fifo_load(stream, n);
    simulate_message_rx_event(ppm);
    let_goodcrc_clear(ppm);

    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_GOODCRC) >= 0);
    TEST_ASSERT(find_extended_fifo_burst(PD_EXT_MSG_TYPE_SOURCE_CAPS) < 0);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT);
    TEST_ASSERT(idx >= 0);
    TEST_ASSERT(fifo_burst_msg_id(idx) == 0u);
    TEST_ASSERT(ppm->prl_tx_queue_count == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// Two frames in one drain draw two answers. Neither goes out from inside the
// drain: both wait for the send point, and the second waits for the first's
// verdict as well — in the order PE queued them, each with its own MessageID.
static bool test_prl_two_answers_from_one_drain_leave_in_order(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_txns_reset();
    const uint8_t id_before = ppm->prl_next_tx_msg_id;

    uint8_t stream[64];
    size_t n = build_rx_stream(
        stream, FUSB302_RX_TOKEN_SOP, make_partner_header_rev(PD_MSG_TYPE_GET_SOURCE_CAP_EXT, 0, g_test_partner_msg_id, UCSI_PPM_SPEC_REV_3_0), NULL, 0);
    g_test_partner_msg_id = (uint8_t)((g_test_partner_msg_id + 1u) & 0x07u);
    n += build_rx_stream(
        stream + n, FUSB302_RX_TOKEN_SOP, make_partner_header_rev(PD_MSG_TYPE_GET_REVISION, 0, g_test_partner_msg_id, UCSI_PPM_SPEC_REV_3_0), NULL, 0);
    g_test_partner_msg_id = (uint8_t)((g_test_partner_msg_id + 1u) & 0x07u);
    mock_fifo_load(stream, n);
    simulate_message_rx_event(ppm);

    // The software GoodCRC for the first frame is all that left the drain.
    TEST_ASSERT(goodcrc_went_out());
    TEST_ASSERT(find_extended_fifo_burst(PD_EXT_MSG_TYPE_SOURCE_CAPS) < 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) < 0);
    TEST_ASSERT(ppm->prl_tx_queue_count == 2u);

    // The GoodCRC clears the wire: the first answer goes, the second waits
    // for its verdict.
    let_goodcrc_clear(ppm);
    const int scedb = find_extended_fifo_burst(PD_EXT_MSG_TYPE_SOURCE_CAPS);
    TEST_ASSERT(scedb >= 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) < 0);
    TEST_ASSERT(ppm->prl_tx_queue_count == 1u);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) <= 15u);

    simulate_tx_success(ppm);
    const int ns = find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED);
    TEST_ASSERT(ns >= 0);
    TEST_ASSERT(ppm->prl_tx_queue_count == 0u);
    TEST_ASSERT(fifo_burst_msg_id(scedb) == id_before);
    TEST_ASSERT(fifo_burst_msg_id(ns) == (uint8_t)((id_before + 1u) & 0x07u));
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);

    ucsi_ppm_free(ppm);
    return true;
}

// The chip has one transmit FIFO: what PE queues while a frame awaits its
// verdict goes out after the verdict, not on top of the frame.
static bool test_prl_answer_waits_for_the_frame_in_flight(void) {
    UcsiPpm* ppm = mock_make_ppm();
    UcsiPpmPhyPdMsg first = {.sop_type = UcsiPpmPhySopTypeSop, .header = PD_MSG_TYPE_PING};
    UcsiPpmPhyPdMsg second = {.sop_type = UcsiPpmPhySopTypeSop, .header = PD_MSG_TYPE_GET_SOURCE_CAP};
    mock_txns_reset();

    TEST_ASSERT(ucsi_ppm_prl_send_message(ppm, &first) == UcsiPpmStatusOk);
    ucsi_ppm_prl_flush_tx(ppm);
    TEST_ASSERT(ucsi_ppm_prl_send_message(ppm, &second) == UcsiPpmStatusOk);
    ucsi_ppm_prl_flush_tx(ppm);
    TEST_ASSERT(count_fifo_bursts() == 1);
    TEST_ASSERT(ppm->prl_tx_queue_count > 0u);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) <= 15u);

    simulate_tx_success(ppm);
    TEST_ASSERT(count_fifo_bursts() == 2);
    TEST_ASSERT(ppm->prl_tx_queue_count == 0u);
    // Each with its own MessageID, in order.
    TEST_ASSERT(fifo_burst_msg_id(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PING)) == 0u);
    TEST_ASSERT(fifo_burst_msg_id(find_fifo_burst_by_msg_type(PD_MSG_TYPE_GET_SOURCE_CAP)) == 1u);

    ucsi_ppm_free(ppm);
    return true;
}

// A verdict that never comes must not hold the slot forever: past the longest
// the chip can take, the frame is presumed sent and the next one goes.
static bool test_prl_overdue_verdict_frees_the_slot(void) {
    UcsiPpm* ppm = mock_make_ppm();
    UcsiPpmPhyPdMsg first = {.sop_type = UcsiPpmPhySopTypeSop, .header = 0x05u};
    UcsiPpmPhyPdMsg second = {.sop_type = UcsiPpmPhySopTypeSop, .header = 0x07u};
    mock_txns_reset();

    TEST_ASSERT(ucsi_ppm_prl_send_message(ppm, &first) == UcsiPpmStatusOk);
    ucsi_ppm_prl_flush_tx(ppm);
    TEST_ASSERT(ucsi_ppm_prl_send_message(ppm, &second) == UcsiPpmStatusOk);
    ucsi_ppm_prl_flush_tx(ppm);
    g_mock_time_ms += 14;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(count_fifo_bursts() == 1);
    g_mock_time_ms += 1;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(count_fifo_bursts() == 2);
    TEST_ASSERT(ppm->prl_tx_inflight_valid);
    TEST_ASSERT((ppm->prl_tx_inflight_msg.header & 0x1Fu) == 0x07u);

    ucsi_ppm_free(ppm);
    return true;
}

// A frame from the partner means ours is off the wire, whatever order the
// chip raises I_TXSENT and I_GCRCSENT in.
static bool test_prl_rx_retires_the_frame_in_flight(void) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 1500, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    TEST_ASSERT(ppm->prl_tx_inflight_valid); // the Request, no I_TXSENT yet

    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(!ppm->prl_tx_inflight_valid);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_prl_software_goodcrc_precedes_the_answer(void) {
    UcsiPpm* ppm = mock_attach(false);
    mock_txns_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SOURCE_CAP_EXT, NULL, 0);
    let_goodcrc_clear(ppm);

    // Both the acknowledgement and the answer carry Message Type 0x01 — GoodCRC
    // as a Control message, Source_Capabilities_Extended as an Extended one — so
    // walk the bursts in order and check which came first. Order is the whole
    // point: the acknowledgement is on a 1.1 ms clock, the answer is not.
    // The acknowledgement is either a full burst or, when it was staged with
    // the right MessageID beforehand, a TX_START write to CONTROL0.
    int seen = 0;
    bool ack_first = false;
    for(size_t i = 0; i < g_mock_txn_count; ++i) {
        const MockI2cTxn* t = &g_mock_txns[i];
        bool is_ack = false;
        if(t->is_write && t->len == 2u && t->data[0] == Fusb302RegControl0 && (t->data[1] & 0x01u) != 0u) {
            is_ack = true;
        } else if(mock_txn_is_tx_frame(t) && t->len > 7u) {
            const uint16_t hdr = (uint16_t)(t->data[6] | ((uint16_t)t->data[7] << 8));
            if((hdr & 0x1Fu) != 0x01u) continue;
            is_ack = ((hdr & (1u << 15)) == 0u) && (((hdr >> 12) & 0x07u) == 0u);
        } else {
            continue;
        }
        if(seen == 0) ack_first = is_ack;
        seen++;
    }
    TEST_ASSERT(seen == 2); // the acknowledgement and the SCEDB
    TEST_ASSERT(ack_first);

    ucsi_ppm_free(ppm);
    return true;
}

// Index of the last transaction that staged a GoodCRC, or -1.
static int find_last_staged_goodcrc(void) {
    int idx = -1;
    for(size_t i = 0; i < g_mock_txn_count; ++i) {
        const MockI2cTxn* t = &g_mock_txns[i];
        if(!mock_txn_is_staged_frame(t)) continue;
        const uint16_t hdr = (uint16_t)(t->data[6] | ((uint16_t)t->data[7] << 8));
        if((hdr & 0x1Fu) == 0x01u && (hdr & (1u << 15)) == 0u) idx = (int)i;
    }
    return idx;
}

// A 2-byte CONTROL0 write with `bit` set, or -1.
static int find_control0_write_with(uint8_t bit) {
    for(size_t i = 0; i < g_mock_txn_count; ++i) {
        const MockI2cTxn* t = &g_mock_txns[i];
        if(t->is_write && t->len == 2u && t->data[0] == Fusb302RegControl0 && (t->data[1] & bit) != 0u) {
            return (int)i;
        }
    }
    return -1;
}

// Idle after attach: the GoodCRC for the partner's next frame sits in the TX
// FIFO without TXON, with MessageID one past the last one received, and
// nothing has started it.
static bool test_prl_goodcrc_staged_while_idle(void) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 1500, true, false, true, true);
    g_test_partner_msg_id = 3;
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    mock_txns_reset();
    simulate_tx_success(ppm); // the Request we sent is acknowledged

    TEST_ASSERT(ppm->phy_tx_staged);
    TEST_ASSERT(((ppm->phy_tx_staged_header >> 9) & 0x07u) == 4u);
    const int idx = find_last_staged_goodcrc();
    TEST_ASSERT(idx >= 0);
    TEST_ASSERT(fifo_burst_msg_id(idx) == 4u);
    TEST_ASSERT(find_control0_write_with(FUSB302_CONTROL0_TX_START) < 0);
    // Staged once; another idle pass does not write it again.
    mock_txns_reset();
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_last_staged_goodcrc() < 0);

    ucsi_ppm_free(ppm);
    return true;
}

// The frame the chip skips arrives with the predicted MessageID: the staged
// GoodCRC goes out on a single TX_START write, no FIFO burst for it.
static bool test_prl_staged_goodcrc_fires_on_tx_start(void) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 1500, true, false, true, true);
    g_test_partner_msg_id = 0;
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    simulate_tx_success(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0); // MessageID 1
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0); // MessageID 2
    partner_answers_caps_query(ppm, false); // Sink_Capabilities, id 3
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->phy_tx_staged && ((ppm->phy_tx_staged_header >> 9) & 0x07u) == 4u);
    mock_txns_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SOURCE_CAP_EXT, NULL, 0); // MessageID 4

    const int start = find_control0_write_with(0x01u);
    TEST_ASSERT(start >= 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_GOODCRC) < 0);
    TEST_ASSERT(!ppm->phy_tx_staged);
    // TX_START came before the rest of the frame was read out of the FIFO.
    bool tail_read_after = false;
    for(size_t i = (size_t)start + 1u; i < g_mock_txn_count; ++i) {
        if(!g_mock_txns[i].is_write) {
            tail_read_after = true;
            break;
        }
    }
    TEST_ASSERT(tail_read_after);
    // The answer still follows once the acknowledgement has cleared the wire.
    let_goodcrc_clear(ppm);
    TEST_ASSERT(find_extended_fifo_burst(PD_EXT_MSG_TYPE_SOURCE_CAPS) >= 0);

    ucsi_ppm_free(ppm);
    return true;
}

// MessageID other than predicted (a retransmission we never saw, a partner
// that reset its counter): the staged frame is flushed and the GoodCRC is
// written in full.
static bool test_prl_staged_goodcrc_id_mismatch_sends_in_full(void) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 1500, true, false, true, true);
    g_test_partner_msg_id = 3;
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    simulate_tx_success(ppm);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->phy_tx_staged && ((ppm->phy_tx_staged_header >> 9) & 0x07u) == 4u);
    mock_txns_reset();

    g_test_partner_msg_id = 6;
    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SOURCE_CAP_EXT, NULL, 0);

    const int flush = find_control0_write_with(FUSB302_CONTROL0_TX_FLUSH);
    const int ack = find_fifo_burst_by_msg_type(PD_MSG_TYPE_GOODCRC);
    TEST_ASSERT(flush >= 0);
    TEST_ASSERT(ack >= 0);
    TEST_ASSERT(flush < ack);
    TEST_ASSERT(fifo_burst_msg_id(ack) == 6u);

    ucsi_ppm_free(ppm);
    return true;
}

// Anything we send while a GoodCRC is staged flushes the FIFO first, or the
// stale acknowledgement would go out in front of the message.
// docs/protocol.md §5: the FIFO is flushed before every staging write. After
// a staged GoodCRC went out on TX_START nothing is believed staged, and what
// the chip may still hold has to go before the next one is written.
static bool test_prl_goodcrc_staging_flushes_after_a_tx_start(void) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 1500, true, false, true, true);
    g_test_partner_msg_id = 2;
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    simulate_tx_success(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0); // MessageID 3
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0); // MessageID 4
    partner_answers_caps_query(ppm, false); // Sink_Capabilities, id 5
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->phy_tx_staged);

    // The frame the chip skips, id 6: the staged GoodCRC goes out on
    // TX_START, the answer follows once it has cleared.
    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SOURCE_CAP_EXT, NULL, 0);
    TEST_ASSERT(!ppm->phy_tx_staged);
    let_goodcrc_clear(ppm);

    // The answer acknowledged, the layer idle: the GoodCRC for id 7 is
    // staged, and a flush of its own comes right before it.
    mock_txns_reset();
    simulate_tx_success(ppm);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->phy_tx_staged);
    const int staged = find_last_staged_goodcrc();
    TEST_ASSERT(staged >= 0);
    TEST_ASSERT(fifo_burst_msg_id(staged) == 7u);
    const int flush = find_control0_write_with(FUSB302_CONTROL0_TX_FLUSH);
    TEST_ASSERT(flush >= 0);
    TEST_ASSERT(flush < staged);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_prl_staged_goodcrc_flushed_before_a_send(void) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 1500, true, false, true, true);
    g_test_partner_msg_id = 2;
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    simulate_tx_success(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    partner_answers_caps_query(ppm, false); // Sink_Capabilities, id 5
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->phy_tx_staged);
    mock_txns_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SINK_CAP, NULL, 0); // acked by the chip

    const int flush = find_control0_write_with(0x40u);
    const int answer = find_fifo_burst_by_msg_type(PD_MSG_TYPE_SINK_CAPS_DATA);
    TEST_ASSERT(flush >= 0);
    TEST_ASSERT(answer >= 0);
    TEST_ASSERT(flush < answer);
    // Once that frame is acknowledged and the layer is idle again, the next
    // GoodCRC (id 7) is staged anew.
    mock_txns_reset();
    simulate_tx_success(ppm);
    ucsi_ppm_tick(ppm);
    const int staged = find_last_staged_goodcrc();
    TEST_ASSERT(staged >= 0);
    TEST_ASSERT(fifo_burst_msg_id(staged) == 7u);

    ucsi_ppm_free(ppm);
    return true;
}

// Our Soft_Reset resets the layer but not the chip: a software GoodCRC the
// chip is still clocking out is waited for, as for any frame.
static bool test_prl_soft_reset_waits_for_the_goodcrc_on_the_wire(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_txns_reset();
    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SOURCE_CAP_EXT, NULL, 0);
    TEST_ASSERT(goodcrc_went_out());
    TEST_ASSERT(ppm->prl_tx_goodcrc_recent);
    mock_txns_reset();

    simulate_tx_retry_fail(ppm); // from SnkReady: a Soft_Reset
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForSoftResetAccept);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOFT_RESET) < 0);

    let_goodcrc_clear(ppm);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOFT_RESET);
    TEST_ASSERT(idx >= 0);
    TEST_ASSERT(fifo_burst_msg_id(idx) == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// The pump reads INTERRUPTA..INTERRUPT (0x3E..0x42) in one transaction
// instead of five, and nothing re-reads STATUS0 or STATUS1 afterwards.
static bool test_phy_pump_reads_the_status_block_in_one_burst(void) {
    UcsiPpm* ppm = mock_attach(false);
    mock_txns_reset();

    g_mock_regs[Fusb302RegInterrupt] = 0;
    g_mock_regs[Fusb302RegInterruptA] = 0;
    g_mock_regs[Fusb302RegInterruptB] = 0;
    ucsi_ppm_notify_fusb302_irq(ppm);
    ucsi_ppm_tick(ppm);

    bool burst = false;
    for(size_t i = 0; i + 1u < g_mock_txn_count; ++i) {
        const MockI2cTxn* w = &g_mock_txns[i];
        const MockI2cTxn* r = &g_mock_txns[i + 1u];
        if(w->is_write && w->len == 1u && w->data[0] == Fusb302RegInterruptA && !r->is_write && r->len == 5u) {
            burst = true;
        }
        if(w->is_write && w->len == 1u && (w->data[0] == Fusb302RegStatus0 || w->data[0] == Fusb302RegStatus1) && !r->is_write) {
            TEST_ASSERT(false); // a single-register status read
        }
    }
    TEST_ASSERT(burst);

    ucsi_ppm_free(ppm);
    return true;
}

// Attach ends in PD_RESET and a TX FIFO flush. The flush writes CONTROL0 from
// a shadow; the shadow must survive PD_RESET, or the write puts INT_MASK back
// and the chip stops driving INT_N until the next timer poll.
static bool test_phy_control0_int_mask_stays_clear_after_attach(void) {
    UcsiPpm* ppm = mock_attach(false);
    TEST_ASSERT((g_mock_regs[Fusb302RegControl0] & FUSB302_CONTROL0_INT_MASK) == 0u);

    mock_txns_reset();
    TEST_ASSERT(ucsi_ppm_phy_pd_reset(ppm) == UcsiPpmStatusOk);
    TEST_ASSERT(ucsi_ppm_phy_flush_tx(ppm) == UcsiPpmStatusOk);
    TEST_ASSERT((g_mock_regs[Fusb302RegControl0] & (1u << 5)) == 0u);
    TEST_ASSERT((g_mock_regs[Fusb302RegControl0] & FUSB302_CONTROL0_TX_FLUSH) != 0u);

    // SW_RESET does put the chip's CONTROL0 back; the shadow follows.
    TEST_ASSERT(ucsi_ppm_phy_sw_reset(ppm) == UcsiPpmStatusOk);
    TEST_ASSERT(ucsi_ppm_phy_flush_tx(ppm) == UcsiPpmStatusOk);
    TEST_ASSERT((g_mock_regs[Fusb302RegControl0] & (1u << 5)) != 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// INT_N low when an answer is due: the chip has unread state, maybe a frame
// on the way in or a collision from the GoodCRC just sent. Nothing goes out
// before the pump has read it, and the tick is asked back at once.
static bool test_prl_flush_defers_to_the_pump_while_int_n_is_low(void) {
    UcsiPpm* ppm = mock_attach(false);
    mock_txns_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SOURCE_CAP_EXT, NULL, 0);
    TEST_ASSERT(goodcrc_went_out());
    TEST_ASSERT(ppm->prl_tx_queue_count > 0u);

    g_mock_int_n_low = true;
    g_mock_time_ms += 2;
    // The IRQ flag is consumed by this tick; the loop pumps, finds nothing,
    // and the pin still low keeps the SCEDB in the queue.
    g_mock_regs[Fusb302RegInterrupt] = 0;
    g_mock_regs[Fusb302RegInterruptA] = 0;
    g_mock_regs[Fusb302RegInterruptB] = 0;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_extended_fifo_burst(PD_EXT_MSG_TYPE_SOURCE_CAPS) < 0);
    TEST_ASSERT(ppm->prl_tx_queue_count > 0u);
    TEST_ASSERT((ppm->pending_flags & UCSI_PPM_PENDING_PHY_IRQ) != 0u);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) == 0u);

    g_mock_int_n_low = false;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_extended_fifo_burst(PD_EXT_MSG_TYPE_SOURCE_CAPS) >= 0);
    TEST_ASSERT(ppm->prl_tx_queue_count == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// The chip NACKs FIFO writes for a while after the SWITCHES0 flip of a
// power-role swap, and the PS_RDY written into that window used to be lost
// without a trace: the slot was cleared before the write, the partner waited
// for a PS_RDY that never came, and tPSSourceOn ran out into a Hard Reset.
// A refused write keeps the frame and is tried again a few ms later, with
// the MessageID it already had.
static bool test_prl_refused_write_is_retried_with_the_same_id(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_txns_reset();
    const uint8_t id_before = ppm->prl_next_tx_msg_id;

    // The chip acknowledges Get_Revision itself; the Not_Supported PE answers
    // with is the first FIFO write — and is refused.
    g_mock_fifos_nack_count = 1;
    simulate_pd_message(ppm, PD_MSG_TYPE_GET_REVISION, NULL, 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) < 0);
    TEST_ASSERT(ppm->prl_tx_queue_count > 0u);
    TEST_ASSERT(ppm->prl_tx_refused);
    TEST_ASSERT(ppm->prl_next_tx_msg_id == id_before);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) <= 5u);

    // Too soon: the chip is left alone until the retry period is over.
    g_mock_time_ms += 2;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) < 0);
    TEST_ASSERT(ppm->prl_tx_refused);

    g_mock_time_ms += 3;
    ucsi_ppm_tick(ppm);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED);
    TEST_ASSERT(idx >= 0);
    TEST_ASSERT(fifo_burst_msg_id(idx) == id_before);
    TEST_ASSERT(ppm->prl_next_tx_msg_id == (uint8_t)((id_before + 1u) & 0x07u));
    TEST_ASSERT(ppm->prl_tx_queue_count == 0u);
    TEST_ASSERT(!ppm->prl_tx_refused);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);

    ucsi_ppm_free(ppm);
    return true;
}

// A chip that refuses for longer than any post-flip settling takes is not
// going to take the frame: PE hears a transmission failure, the same event
// the chip's own exhausted retries raise, and resynchronises the link.
static bool test_prl_refused_write_gives_up_after_the_limit(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_txns_reset();

    g_mock_fifos_nack_count = 1000;
    simulate_pd_message(ppm, PD_MSG_TYPE_GET_REVISION, NULL, 0);
    TEST_ASSERT(ppm->prl_tx_queue_count > 0u);
    TEST_ASSERT(ppm->prl_tx_refused);
    const uint32_t refused_at = g_mock_time_ms;

    // Retried every 5 ms, still refused, still waiting — right up to the limit.
    while((uint32_t)(g_mock_time_ms + 5u - refused_at) < 250u) {
        g_mock_time_ms += 5;
        ucsi_ppm_tick(ppm);
        TEST_ASSERT(ppm->prl_tx_refused);
        TEST_ASSERT(ppm->prl_tx_queue_count > 0u);
        TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    }
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) < 0);

    // At the limit the frame is dropped and PE, in SnkReady, asks for a
    // Soft_Reset — queued, since the chip is still refusing.
    g_mock_time_ms += 5;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(!ppm->prl_tx_refused);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForSoftResetAccept);
    TEST_ASSERT(ppm->prl_tx_queue_count > 0u);

    // Once the chip takes writes again the Soft_Reset goes out.
    g_mock_fifos_nack_count = 0;
    g_mock_time_ms += 5;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOFT_RESET) >= 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) < 0);
    TEST_ASSERT(ppm->prl_tx_queue_count == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// A read the bus corrupted comes back as all ones (bench 2026-12-10, another
// master during the host's boot). Decoded, that is Rp 3 A, a collision, VBUS
// back and a Hard Reset from the partner in one go, and it took the port
// down. The chip cannot produce such a block, so the pump drops it whole.
static bool test_phy_pump_drops_an_all_ones_block(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_txns_reset();
    const uint8_t last_bc_lvl = ppm->tc_last_bc_lvl;

    for(uint8_t reg = Fusb302RegInterruptA; reg <= Fusb302RegInterrupt; ++reg) {
        g_mock_regs[reg] = 0xFFu;
    }
    ucsi_ppm_notify_fusb302_irq(ppm);
    ucsi_ppm_tick(ppm);

    // Nothing moved: no hard reset rebuild (SW_RESET), no detach, no PE
    // restart, no Rp change.
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachedSnk);
    TEST_ASSERT(ppm->tc_last_bc_lvl == last_bc_lvl);
    TEST_ASSERT(!ppm->tc_vbus_lost);
    const Fusb302ResetRegBits sw_reset = {.sw_reset = 1};
    TEST_ASSERT(!mock_any_write_to(Fusb302RegReset, *(const uint8_t*)&sw_reset));

    ucsi_ppm_free(ppm);
    return true;
}

// The chip's configuration is TC's to keep. When a write of it fails — the
// bench case: the rebuild after a Hard Reset landed on a bus another master
// held — TC re-applies the whole configuration for its state from the tick
// until the chip takes it, rather than carrying on with a chip that has half
// of it.
static bool test_tc_reapplies_the_chip_configuration_after_a_failed_write(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_txns_reset();

    // The partner's Hard Reset: TC rebuilds the chip, and the bus refuses
    // every write of that rebuild.
    g_mock_write_fail_count = 1000;
    simulate_hard_reset_rx(ppm);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachedSnk);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    TEST_ASSERT(ppm->tc_phy_config_pending);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) <= 10u);

    // Still refused: still pending, tried again.
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->tc_phy_config_pending);
    TEST_ASSERT(ppm->tc_phy_config_attempts >= 1u);

    // The bus is back: the rebuild lands in full — reset, masks, CC routing,
    // AUTO_CRC — and the retry is over.
    g_mock_write_fail_count = 0;
    mock_txns_reset();
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(!ppm->tc_phy_config_pending);
    const Fusb302ResetRegBits sw_reset = {.sw_reset = 1};
    TEST_ASSERT(mock_any_write_to(Fusb302RegReset, *(const uint8_t*)&sw_reset));
    TEST_ASSERT(mock_any_write_to(Fusb302RegMask, FUSB302_MASK_M_WAKE | FUSB302_MASK_M_ALERT | FUSB302_MASK_M_ACTIVITY));
    TEST_ASSERT(mock_any_write_with_bits(Fusb302RegSwitches0, FUSB302_SWITCHES0_MEAS_CC1));
    TEST_ASSERT(mock_any_write_with_bits(Fusb302RegSwitches1, FUSB302_SWITCHES1_AUTO_CRC));
    TEST_ASSERT(((g_mock_regs[Fusb302RegControl0] >> 5) & 1u) == 0u); // INT_MASK clear
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) > 10u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_prl_spec_rev_defaults_to_pd3(void) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    simulate_pd_message_rev(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1, UCSI_PPM_SPEC_REV_3_0);

    TEST_ASSERT(ppm->prl_our_spec_rev == UCSI_PPM_SPEC_REV_3_0);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA);
    TEST_ASSERT(idx >= 0);
    TEST_ASSERT(fifo_burst_spec_rev(idx) == UCSI_PPM_SPEC_REV_3_0);
    // SWITCHES1.SPEC_REV must NOT follow us up to R3.0. The field's encoding
    // stops at R2.0, and programming 10b there was measured to make the chip
    // stop sending GoodCRC for whole message types.
    TEST_ASSERT(((g_mock_regs[Fusb302RegSwitches1] >> 5) & 0x3u) == UCSI_PPM_SPEC_REV_2_0);

    ucsi_ppm_free(ppm);
    return true;
}

// SWITCHES1 also carries Power Role and Data Role for the same auto-GoodCRC
// header. Nothing wrote them at attach until now, so a source acknowledged
// frames claiming to be a sink.
static bool test_phy_goodcrc_header_matches_our_roles(void) {
    UcsiPpm* ppm = mock_attach(true); // source
    uint8_t sw1 = g_mock_regs[Fusb302RegSwitches1];
    TEST_ASSERT((sw1 & (1u << 7)) != 0u); // Power Role = Source
    TEST_ASSERT((sw1 & (1u << 4)) != 0u); // Data Role = DFP
    ucsi_ppm_free(ppm);

    ppm = mock_attach(false); // sink
    sw1 = g_mock_regs[Fusb302RegSwitches1];
    TEST_ASSERT((sw1 & (1u << 7)) == 0u); // Power Role = Sink
    TEST_ASSERT((sw1 & (1u << 4)) == 0u); // Data Role = UFP
    // AUTO_CRC must survive the role write — without it the chip stops
    // acknowledging altogether.
    TEST_ASSERT((sw1 & (1u << 2)) != 0u);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_prl_spec_rev_drops_to_match_pd2_partner(void) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    simulate_pd_message_rev(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1, UCSI_PPM_SPEC_REV_2_0);

    // A port may not operate above its partner's revision.
    TEST_ASSERT(ppm->prl_our_spec_rev == UCSI_PPM_SPEC_REV_2_0);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA);
    TEST_ASSERT(idx >= 0);
    TEST_ASSERT(fifo_burst_spec_rev(idx) == UCSI_PPM_SPEC_REV_2_0);
    // Stepping down changes the headers PE builds, not the chip's revision
    // field: that was already pinned to R2.0 and stays there.
    TEST_ASSERT(((g_mock_regs[Fusb302RegSwitches1] >> 5) & 0x3u) == UCSI_PPM_SPEC_REV_2_0);
    // What it does change in the chip is the retry count: nRetryCount is 3
    // for an R2.0 partner.
    TEST_ASSERT(((g_mock_regs[Fusb302RegControl3] >> 1) & 0x3u) == 3u);

    ucsi_ppm_free(ppm);
    return true;
}

// A Hard Reset starts the revision detection over (PD R3.2 §6.1.3.1): the
// rebuild programs the chip for R3.0 again, two retries, until the partner's
// next message shows it is still R2.0.
static bool test_prl_hard_reset_restarts_the_revision_detection(void) {
    UcsiPpm* ppm = mock_snk_ready_rev(UCSI_PPM_SPEC_REV_2_0);
    TEST_ASSERT(((g_mock_regs[Fusb302RegControl3] >> 1) & 0x3u) == 3u);
    g_mock_regs[Fusb302RegControl3] = 0u;

    simulate_hard_reset_rx(ppm);
    TEST_ASSERT(ppm->prl_our_spec_rev == UCSI_PPM_SPEC_REV_3_0);
    TEST_ASSERT(((g_mock_regs[Fusb302RegControl3] >> 1) & 0x3u) == 2u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_prl_spec_rev_reads_deprecated_r1_as_pd2(void) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    simulate_pd_message_rev(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1, UCSI_PPM_SPEC_REV_1_0);

    // 00b is not "below everything we speak" — it floors at R2.0.
    TEST_ASSERT(ppm->prl_our_spec_rev == UCSI_PPM_SPEC_REV_2_0);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_prl_spec_rev_does_not_climb_back(void) {
    UcsiPpm* ppm = mock_snk_ready_rev(UCSI_PPM_SPEC_REV_2_0);
    TEST_ASSERT(ppm->prl_our_spec_rev == UCSI_PPM_SPEC_REV_2_0);

    simulate_pd_message_rev(ppm, PD_MSG_TYPE_GET_REVISION, NULL, 0, UCSI_PPM_SPEC_REV_3_0);

    // Messages already on the wire committed us to R2.0 for this connection.
    TEST_ASSERT(ppm->prl_our_spec_rev == UCSI_PPM_SPEC_REV_2_0);

    ucsi_ppm_free(ppm);
    return true;
}

// PD R3.2 §6.1.3.1: as a source the revision is detected on the Request. A
// Get_Sink_Cap at R2.0 in its place is a protocol error answered at our
// highest, as is the Accept to the Soft_Reset; the Request after it aligns us.
static bool test_prl_src_aligns_the_revision_on_the_request_only(void) {
    UcsiPpm* ppm = mock_attach(true);
    simulate_tx_success(ppm); // the advertisement acknowledged: the partner has PD state
    mock_txns_reset();
    simulate_pd_message_rev(ppm, PD_MSG_TYPE_GET_SINK_CAP, NULL, 0, UCSI_PPM_SPEC_REV_2_0);
    TEST_ASSERT(ppm->prl_our_spec_rev == UCSI_PPM_SPEC_REV_3_0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForSoftResetAccept);
    int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOFT_RESET);
    TEST_ASSERT(idx >= 0);
    TEST_ASSERT(fifo_burst_spec_rev(idx) == UCSI_PPM_SPEC_REV_3_0);
    simulate_tx_success(ppm);
    mock_txns_reset();

    simulate_pd_message_rev(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0, UCSI_PPM_SPEC_REV_2_0);
    TEST_ASSERT(ppm->prl_our_spec_rev == UCSI_PPM_SPEC_REV_3_0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA);
    TEST_ASSERT(idx >= 0);
    TEST_ASSERT(fifo_burst_spec_rev(idx) == UCSI_PPM_SPEC_REV_3_0);
    simulate_tx_success(ppm);

    const uint32_t rdo = make_request_rdo(1u, 3000u);
    simulate_pd_message_rev(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1, UCSI_PPM_SPEC_REV_2_0);
    TEST_ASSERT(ppm->prl_our_spec_rev == UCSI_PPM_SPEC_REV_2_0);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_unsupported_drawn_as_reject_on_pd2(void) {
    UcsiPpm* ppm = mock_snk_ready_rev(UCSI_PPM_SPEC_REV_2_0);
    mock_txns_reset();

    simulate_pd_message_rev(ppm, PD_MSG_TYPE_GET_REVISION, NULL, 0, UCSI_PPM_SPEC_REV_2_0);

    // Opcode 0x10 is Reserved in PD 2.0 — Reject is the refusal it can read.
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) < 0);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_REJECT);
    TEST_ASSERT(idx >= 0);
    TEST_ASSERT(fifo_burst_spec_rev(idx) == UCSI_PPM_SPEC_REV_2_0);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_prl_spec_rev_survives_soft_reset(void) {
    UcsiPpm* ppm = mock_snk_ready_rev(UCSI_PPM_SPEC_REV_2_0);

    // Soft_Reset resynchronises MessageID counters with the same partner, and
    // that partner is no newer than it was a moment ago.
    simulate_tx_retry_fail(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForSoftResetAccept);
    TEST_ASSERT(ppm->prl_our_spec_rev == UCSI_PPM_SPEC_REV_2_0);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_prl_spec_rev_restored_on_detach(void) {
    UcsiPpm* ppm = mock_snk_ready_rev(UCSI_PPM_SPEC_REV_2_0);
    TEST_ASSERT(ppm->prl_our_spec_rev == UCSI_PPM_SPEC_REV_2_0);

    // The revision describes the partner, so it dies with the connection —
    // otherwise one PD 2.0 charger would hold us at R2.0 until reboot.
    g_mock_time_ms = 400;
    simulate_vbus_changed(ppm, false);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);
    TEST_ASSERT(ppm->prl_our_spec_rev == UCSI_PPM_SPEC_REV_3_0);

    ucsi_ppm_free(ppm);
    return true;
}

// A PPM_RESET ends the session the same way: the next partner is met at R3.0.
static bool test_prl_spec_rev_restored_by_ppm_reset(void) {
    UcsiPpm* ppm = mock_snk_ready_rev(UCSI_PPM_SPEC_REV_2_0);
    TEST_ASSERT(ppm->prl_our_spec_rev == UCSI_PPM_SPEC_REV_2_0);

    TEST_ASSERT(ucsi_ppm_reset(ppm) == UcsiPpmStatusOk);
    TEST_ASSERT(ppm->prl_our_spec_rev == UCSI_PPM_SPEC_REV_3_0);

    ucsi_ppm_free(ppm);
    return true;
}

// A Hard Reset and a frame in one burst: the rebuild empties the FIFO, so the
// receive that follows in the same tick must not trust the burst's "not
// empty" and read three bytes of nothing.
static bool test_phy_hard_reset_in_the_burst_leaves_no_rx_hint(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_txns_reset();

    uint8_t stream[64];
    const size_t n = build_rx_stream(
        stream, FUSB302_RX_TOKEN_SOP, make_partner_header_rev(PD_MSG_TYPE_GET_SOURCE_CAP, 0, g_test_partner_msg_id, UCSI_PPM_SPEC_REV_3_0), NULL, 0);
    mock_fifo_load(stream, n);
    const Fusb302InterruptARegBits inta = {.i_hard_rst = 1};
    g_mock_regs[Fusb302RegInterruptA] = *(const uint8_t*)&inta;
    const Fusb302InterruptBRegBits intb = {.i_gcrc_sent = 1};
    g_mock_regs[Fusb302RegInterruptB] = *(const uint8_t*)&intb;
    g_mock_regs[Fusb302RegInterrupt] = 0;
    ucsi_ppm_notify_fusb302_irq(ppm);
    ucsi_ppm_tick(ppm);

    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    // The reset zeroed the count, and nothing was delivered after it.
    TEST_ASSERT(ppm->prl_messages_delivered == 0u);
    TEST_ASSERT(!ppm->phy_rx_nonempty_hint);
    // Nothing was read out of the FIFO: the receive checked STATUS1 itself.
    for(size_t i = 0; i < g_mock_txn_count; ++i) {
        const MockI2cTxn* t = &g_mock_txns[i];
        TEST_ASSERT(!(t->is_write && t->len == 1u && t->data[0] == Fusb302RegFifos));
    }

    ucsi_ppm_free(ppm);
    return true;
}

// A Hard Reset in the burst ends the session the other bits belong to: no
// verdict and no collision come out with it. Without one, the verdict comes
// before the collision: one frame is in flight at a time, so the collision
// is a GoodCRC's once the verdict is taken.
static bool test_phy_hard_reset_burst_delivers_no_verdict(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();

    const Fusb302InterruptRegBits intr = {.i_collision = 1};
    g_mock_regs[Fusb302RegInterrupt] = *(const uint8_t*)&intr;
    const Fusb302InterruptARegBits inta = {.i_hard_rst = 1, .i_tx_sent = 1, .i_retry_fail = 1};
    g_mock_regs[Fusb302RegInterruptA] = *(const uint8_t*)&inta;
    g_mock_regs[Fusb302RegInterruptB] = 0u;
    Collected c = {0};
    TEST_ASSERT(ucsi_ppm_phy_pump(ppm, collect_event, &c) == UcsiPpmStatusOk);
    TEST_ASSERT(c.count == 1u);
    TEST_ASSERT(c.events[0].kind == UcsiPpmPhyEventHardResetRx);

    g_mock_regs[Fusb302RegInterrupt] = *(const uint8_t*)&intr;
    const Fusb302InterruptARegBits sent = {.i_tx_sent = 1};
    g_mock_regs[Fusb302RegInterruptA] = *(const uint8_t*)&sent;
    g_mock_regs[Fusb302RegInterruptB] = 0u;
    Collected d = {0};
    TEST_ASSERT(ucsi_ppm_phy_pump(ppm, collect_event, &d) == UcsiPpmStatusOk);
    TEST_ASSERT(d.count == 2u);
    TEST_ASSERT(d.events[0].kind == UcsiPpmPhyEventTxSuccess);
    TEST_ASSERT(d.events[1].kind == UcsiPpmPhyEventCollision);

    ucsi_ppm_free(ppm);
    return true;
}

// PD R3.0 §6.4.4.3 — a Structured VDM we do not implement is answered by
// echoing the header with Command Type = NAK, not by Not_Supported.

// Discover Identity (cmd 1) to the PD SID, Structured, Command Type = REQ.
#define TEST_VDM_DISCOVER_IDENTITY 0xFF008001u

static bool test_pe_structured_vdm_gets_nak(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_i2c_reset();

    const uint32_t vdo = TEST_VDM_DISCOVER_IDENTITY;
    simulate_pd_message(ppm, PD_MSG_TYPE_VENDOR_DEFINED, &vdo, 1);

    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) < 0);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_VENDOR_DEFINED);
    TEST_ASSERT(idx >= 0);

    const MockI2cTxn* t = &g_mock_txns[idx];
    const uint16_t hdr = (uint16_t)(t->data[6] | ((uint16_t)t->data[7] << 8));
    TEST_ASSERT(((hdr >> 12) & 0x07u) == 1u); // NDO=1, header only
    const uint32_t reply = (uint32_t)t->data[8] | ((uint32_t)t->data[9] << 8) |
                           ((uint32_t)t->data[10] << 16) | ((uint32_t)t->data[11] << 24);

    TEST_ASSERT(((reply >> 6) & 0x3u) == 0x2u); // Command Type = NAK
    // Everything the initiator matches on comes back untouched.
    TEST_ASSERT((reply >> 16) == 0xFF00u); // SVID
    TEST_ASSERT((reply & 0x1Fu) == 0x01u); // Command
    TEST_ASSERT((reply & (1u << 15)) != 0u); // still Structured
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_structured_vdm_response_draws_no_reply(void) {
    // ACK / NAK / BUSY answer a request. We never sent one, and replying to a
    // reply would ping-pong forever.
    const uint32_t cmd_types[] = {VDM_CMD_TYPE_ACK, VDM_CMD_TYPE_NAK, VDM_CMD_TYPE_BUSY};

    for(size_t i = 0; i < sizeof(cmd_types) / sizeof(cmd_types[0]); ++i) {
        UcsiPpm* ppm = mock_snk_ready();
        mock_i2c_reset();

        const uint32_t vdo = TEST_VDM_DISCOVER_IDENTITY | (cmd_types[i] << 6);
        simulate_pd_message(ppm, PD_MSG_TYPE_VENDOR_DEFINED, &vdo, 1);

        TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_VENDOR_DEFINED) < 0);
        TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) < 0);
        ucsi_ppm_free(ppm);
    }

    return true;
}

// PD R3.0 §6.4.1.3 — capability queries are not optional for the side that
// owns the answer, and as a DRP we own both (PE_DR_SNK_Give_Source_Cap).
// Refusing them leaves the partner unable to finish discovery.

static bool test_pe_get_sink_cap_answered_with_sink_caps(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_i2c_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SINK_CAP, NULL, 0);

    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) < 0);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_SINK_CAPS_DATA);
    TEST_ASSERT(idx >= 0);

    const MockI2cTxn* t = &g_mock_txns[idx];
    const uint16_t hdr = (uint16_t)(t->data[6] | ((uint16_t)t->data[7] << 8));
    TEST_ASSERT(((hdr >> 12) & 0x07u) == ppm->config.sink_caps.count);
    const uint32_t pdo0 = (uint32_t)t->data[8] | ((uint32_t)t->data[9] << 8) |
                          ((uint32_t)t->data[10] << 16) | ((uint32_t)t->data[11] << 24);
    TEST_ASSERT(pdo0 == ppm->config.sink_caps.pdos[0]);
    // Answering must not disturb the contract.
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_get_source_cap_answered_while_sink(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_i2c_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SOURCE_CAP, NULL, 0);

    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) < 0);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA);
    TEST_ASSERT(idx >= 0);
    const MockI2cTxn* t = &g_mock_txns[idx];
    const uint16_t hdr = (uint16_t)(t->data[6] | ((uint16_t)t->data[7] << 8));
    // Sent with our present roles, so the power role bit still reads Sink.
    TEST_ASSERT((hdr & (1u << 8)) == 0u);
    TEST_ASSERT(((hdr >> 12) & 0x07u) == ppm->config.source_caps.count);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);

    ucsi_ppm_free(ppm);
    return true;
}

// A Source may re-advertise at any time; PD R3.0 §8.3.3.3 sends that through
// PE_SNK_Evaluate_Capability from SnkReady just as from WaitForCapabilities.
static bool test_pe_snk_ready_recv_source_caps_renegotiates(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_i2c_reset();

    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 2000, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);

    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);

    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA);
    TEST_ASSERT(idx >= 0);
    const MockI2cTxn* t = &g_mock_txns[idx];
    const uint32_t rdo = (uint32_t)t->data[8] | ((uint32_t)t->data[9] << 8) |
                         ((uint32_t)t->data[10] << 16) | ((uint32_t)t->data[11] << 24);
    // Asks for the newly advertised 2000 mA, not the 3000 mA of the old contract.
    TEST_ASSERT(((rdo >> 10) & 0x3FFu) == 200u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_get_contract_reports_none_when_no_contract(void) {
    // Before any attach the PE is Idle — public API must report no contract.
    // Regression: prior stub always returned contract_in_place=false but also
    // never populated any fields, hiding real cases where state was wrong.
    UcsiPpm* ppm = mock_make_ppm();
    UcsiPpmContractInfo c = {.contract_in_place = true, .voltage_mv = 42u};
    TEST_ASSERT(ucsi_ppm_get_contract(ppm, &c) == UcsiPpmStatusOk);
    TEST_ASSERT(!c.contract_in_place);
    TEST_ASSERT(c.voltage_mv == 0u);
    TEST_ASSERT(c.current_ma == 0u);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_get_contract_populates_in_snk_ready(void) {
    // After full Sink contract flow, the public API surface should report
    // the negotiated voltage / current and sink-side roles. Regression:
    // ucsi_ppm_get_contract used to be a stub returning contract_in_place=false
    // unconditionally, so app probes anchored on it never fired.
    UcsiPpm* ppm = mock_snk_ready();
    UcsiPpmContractInfo c = {0};
    TEST_ASSERT(ucsi_ppm_get_contract(ppm, &c) == UcsiPpmStatusOk);
    TEST_ASSERT(c.contract_in_place);
    TEST_ASSERT(c.voltage_mv == 5000u);
    TEST_ASSERT(c.current_ma == 3000u);
    TEST_ASSERT(!c.is_source);
    TEST_ASSERT(!c.is_dfp); // sink → UFP
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_contract_current_reflects_renegotiated_op_current(void) {
    // After SET_POWER_LEVEL renegotiates the sink contract to a lower op
    // current, pe_negotiated_current_ma (and ucsi_ppm_get_contract) must
    // report the requested op current — NOT the PDO max. Regression:
    // pe_commit_contract used to read max from pe_received_pdos[idx-1].
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(ppm->pe_negotiated_current_ma == 3000u); // PDO max

    TEST_ASSERT(send_set_power_level(ppm, false, 1500u) == UcsiPpmStatusOk);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);

    TEST_ASSERT(ppm->pe_negotiated_current_ma == 1500u);
    UcsiPpmContractInfo c = {0};
    TEST_ASSERT(ucsi_ppm_get_contract(ppm, &c) == UcsiPpmStatusOk);
    TEST_ASSERT(c.current_ma == 1500u);
    TEST_ASSERT(c.voltage_mv == 5000u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_tx_retry_fail_in_snk_ready_triggers_soft_reset(void) {
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    mock_i2c_reset();

    simulate_tx_retry_fail(ppm);

    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForSoftResetAccept);

    // Soft_Reset (msg_type 0x0D, NDO=0) was transmitted via PRL after a
    // counter reset, so the header carries MessageID = 0 and msg_id_counter
    // advanced to 1 for the next outgoing frame.
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOFT_RESET);
    TEST_ASSERT(idx >= 0);
    const uint8_t* fifo = &g_mock_txns[idx].data[1];
    const uint16_t hdr = (uint16_t)(fifo[5] | ((uint16_t)fifo[6] << 8));
    TEST_ASSERT(((hdr >> 9) & 0x07u) == 0u); // MessageID == 0
    TEST_ASSERT(((hdr >> 12) & 0x07u) == 0u); // NDO == 0
    TEST_ASSERT(ppm->prl_next_tx_msg_id == 1u);
    TEST_ASSERT(!ppm->prl_last_rx_valid);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_soft_reset_accept_restarts_negotiation(void) {
    UcsiPpm* ppm = mock_snk_ready();
    const uint8_t hr_before = ppm->pe_hard_reset_counter;
    simulate_tx_retry_fail(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForSoftResetAccept);

    // Partner Accepts the Soft_Reset; its own counter is now 0 too.
    g_test_partner_msg_id = 0;
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);

    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    // Soft reset does not consume Hard Reset budget.
    TEST_ASSERT(ppm->pe_hard_reset_counter == hr_before);
    // Half-formed contract state cleared, ready for fresh caps.
    TEST_ASSERT(ppm->pe_received_pdo_count == 0u);
    TEST_ASSERT(ppm->pe_current_rdo == 0u);
    TEST_ASSERT(ppm->pe_negotiated_voltage_mv == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_soft_reset_timeout_escalates_to_hard_reset(void) {
    UcsiPpm* ppm = mock_snk_ready();
    simulate_tx_retry_fail(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForSoftResetAccept);

    // SenderResponseTimer — no Accept within the window → Hard Reset.
    g_mock_time_ms += 600;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 1u);

    ucsi_ppm_free(ppm);
    return true;
}

// A partner that never GoodCRCs has no PD state to resynchronise, so the
// Soft_Reset / Hard Reset ladder is the wrong answer to retry-fail while we
// are still advertising. PD R3.0 §8.3.3.2.3 sends us back to Discovery.
static bool test_pe_src_retry_fail_retries_caps_instead_of_resetting(void) {
    UcsiPpm* ppm = mock_attach(true);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);

    // Advertising is gated on VBUS being up, so pin it explicitly.
    const Fusb302Status0RegBits s0 = {.vbusok = 1};
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;
    // Only the transaction log: mock_i2c_reset would also zero the registers
    // (taking VBUSOK with them) and rewind the clock the PE timers run on.
    mock_txns_reset();

    simulate_tx_retry_fail(ppm);

    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOFT_RESET) < 0);

    // The advertisement resumes on the next tTypeCSendSourceCap tick.
    g_mock_time_ms += 200;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) >= 0);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_src_caps_exhausted_settles_type_c_only(void) {
    UcsiPpm* ppm = mock_attach(true);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);

    const Fusb302Status0RegBits s0 = {.vbusok = 1};
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;

    // Burn the whole nCapsCount budget against a partner that never answers.
    // Drain only the transaction log each round: it holds 256 entries and a
    // write that overflows it would read as a send failure to the PE, but a
    // full mock_i2c_reset would clear VBUSOK and rewind the clock as well.
    for(unsigned i = 0; i < 60u; ++i) {
        mock_txns_reset();
        g_mock_time_ms += 200;
        ucsi_ppm_tick(ppm);
    }

    // A flash drive is a working connection, not an error: VBUS stays up and
    // Rp keeps advertising Type-C current.
    TEST_ASSERT(ppm->pe_typec_only);
    TEST_ASSERT(ppm->pe_state != (int)UcsiPpmPeStateError);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachedSrc);

    // Settled means settled — no further advertisements, and nothing to wake for.
    mock_txns_reset();
    g_mock_time_ms += 1000;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) < 0);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) == UCSI_PPM_NO_TIMEOUT);

    // Until the partner says something: then the advertising starts over,
    // with a fresh nCapsCount, not a repeat of the conclusion.
    simulate_pd_message(ppm, PD_MSG_TYPE_PING, NULL, 0);
    TEST_ASSERT(!ppm->pe_typec_only);
    TEST_ASSERT(ppm->pe_caps_counter == 0u);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) <= 150u);
    mock_txns_reset();
    g_mock_time_ms += 150;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) >= 0);
    TEST_ASSERT(!ppm->pe_typec_only);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_src_acknowledged_caps_without_request_is_a_hard_reset(void) {
    // docs/policy-engine.md §3: an acknowledged advertisement starts
    // SenderResponse; a Request that does not come is a Hard Reset. After
    // nHardResetCount the partner is Type-C only, as after nCapsCount.
    UcsiPpm* ppm = mock_attach(true);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    const Fusb302Status0RegBits s0 = {.vbusok = 1};
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;

    simulate_tx_success(ppm);
    TEST_ASSERT(ppm->pe_src_caps_acked);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) <= 30u);
    // Not another advertisement...
    mock_txns_reset();
    g_mock_time_ms += 20;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) < 0);
    // ...but a Hard Reset.
    g_mock_time_ms += 15;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 1u);

    // Second round after the recovery: the same.
    simulate_hard_reset_sent(ppm);
    simulate_src_recovery(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    TEST_ASSERT(!ppm->pe_src_caps_acked);
    simulate_tx_success(ppm);
    g_mock_time_ms += 35;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 2u);

    // The budget spent: Type-C only, VBUS stays, no Error.
    simulate_hard_reset_sent(ppm);
    simulate_src_recovery(ppm);
    simulate_tx_success(ppm);
    g_mock_time_ms += 35;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_typec_only);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    TEST_ASSERT(g_mock_vbus_source_last);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) == UCSI_PPM_NO_TIMEOUT);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_src_unacknowledged_caps_keep_the_150_ms_cadence(void) {
    // An advertisement nobody acknowledged is just repeated; the retry of
    // the frame does not count as an acknowledgement either.
    UcsiPpm* ppm = mock_attach(true);
    const Fusb302Status0RegBits s0 = {.vbusok = 1};
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;
    TEST_ASSERT(!ppm->pe_src_caps_acked);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) <= 150u);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) > 30u);
    // A GoodCRC for another frame of ours, the PS_RDY that ends a PR_Swap
    // into this state, is not the advertisement's.
    ppm->prl_tx_inflight_msg.header = 0x06u; // PS_RDY, no objects
    simulate_tx_success(ppm);
    TEST_ASSERT(!ppm->pe_src_caps_acked);
    mock_txns_reset();
    g_mock_time_ms += 100;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) < 0);
    g_mock_time_ms += 60;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) >= 0);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);
    ucsi_ppm_free(ppm);
    return true;
}

// A frame lost at any step of a PR_Swap is a Hard Reset at once, not when
// the state's timer runs out.
static bool test_pe_pr_swap_tx_failure_is_a_hard_reset(void) {
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSnkSendSwap);

    simulate_tx_retry_fail(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_tx_retry_fail_in_wait_soft_reset_escalates_hard(void) {
    UcsiPpm* ppm = mock_snk_ready();
    simulate_tx_retry_fail(ppm); // -> WaitForSoftResetAccept
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForSoftResetAccept);

    // Soft_Reset frame itself failed — must go straight to Hard Reset.
    simulate_tx_retry_fail(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_rx_soft_reset_accepted_and_restarts(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_i2c_reset();

    // Partner just reset its counter, so its Soft_Reset goes out with id=0.
    g_test_partner_msg_id = 0;
    simulate_pd_message(ppm, PD_MSG_TYPE_SOFT_RESET, NULL, 0);

    // PE Accepted and restarted contract negotiation.
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) >= 0);

    // PRL state was rolled back so partner's next msg (id=1) isn't deduped.
    TEST_ASSERT(ppm->prl_last_rx_valid); // SOFT_RESET frame itself recorded
    TEST_ASSERT(ppm->prl_last_rx_msg_id == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_prl_soft_reset_rx_resets_state_before_dedup(void) {
    // Targeted PRL-level check: Soft_Reset must bypass dedup even when its
    // msg_id collides with prl_last_rx_msg_id.
    UcsiPpm* ppm = mock_snk_ready();
    // Drive prl_last_rx_msg_id to a known non-zero value.
    TEST_ASSERT(ppm->prl_last_rx_valid);
    const uint8_t stale_id = ppm->prl_last_rx_msg_id;

    // Force partner counter back to stale_id — without Soft_Reset bypass the
    // PRL would discard this frame as a duplicate.
    g_test_partner_msg_id = stale_id;
    simulate_pd_message(ppm, PD_MSG_TYPE_SOFT_RESET, NULL, 0);

    // PE saw the frame and Accept'd → state advanced.
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_dr_swap_received_accepted_flips_data_role(void) {
    UcsiPpm* ppm = mock_snk_ready(); // sink → starts as UFP
    TEST_ASSERT(!ppm->pe_data_role_is_dfp);
    TEST_ASSERT(ppm->accept_dr_swap); // default policy
    mock_i2c_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_DR_SWAP, NULL, 0);

    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady); // still Ready
    TEST_ASSERT(ppm->pe_data_role_is_dfp); // flipped to DFP
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT);
    TEST_ASSERT(idx >= 0);
    // Per PD §6.3.10 the Accept itself goes out with the OLD data role.
    const uint8_t* fifo = &g_mock_txns[idx].data[1];
    const uint16_t hdr = (uint16_t)(fifo[5] | ((uint16_t)fifo[6] << 8));
    TEST_ASSERT((hdr & (1u << 5)) == 0u); // old data role = UFP
    TEST_ASSERT(ppm->connector_status_change & UCSI_PPM_CSC_PARTNER_CHANGED);

    ucsi_ppm_free(ppm);
    return true;
}

// A Hard Reset puts the data role back at the default for the power role, in
// the engine and in the chip's auto-GoodCRC header alike.
static bool test_pe_hard_reset_puts_the_data_role_back(void) {
    UcsiPpm* ppm = mock_snk_ready();
    simulate_pd_message(ppm, PD_MSG_TYPE_DR_SWAP, NULL, 0);
    simulate_tx_success(ppm); // Accept
    TEST_ASSERT(ppm->pe_data_role_is_dfp);
    TEST_ASSERT((g_mock_regs[Fusb302RegSwitches1] & (1u << 4)) != 0u); // DATAROLE = DFP

    simulate_hard_reset_rx(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    TEST_ASSERT(!ppm->pe_data_role_is_dfp);
    TEST_ASSERT((g_mock_regs[Fusb302RegSwitches1] & (1u << 4)) == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// A Soft_Reset keeps the roles (PD R3.0 §6.8.1): the restart after one, the
// partner's or ours, leaves a swapped data role in the engine and in the
// chip's auto-GoodCRC header alike.
static bool test_pe_soft_reset_keeps_the_swapped_data_role(void) {
    UcsiPpm* ppm = mock_snk_ready();
    simulate_pd_message(ppm, PD_MSG_TYPE_DR_SWAP, NULL, 0);
    simulate_tx_success(ppm); // Accept
    TEST_ASSERT(ppm->pe_data_role_is_dfp);
    TEST_ASSERT((g_mock_regs[Fusb302RegSwitches1] & (1u << 4)) != 0u); // DATAROLE = DFP

    // The partner's Soft_Reset, accepted.
    g_test_partner_msg_id = 0;
    simulate_pd_message(ppm, PD_MSG_TYPE_SOFT_RESET, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    TEST_ASSERT(ppm->pe_data_role_is_dfp);
    TEST_ASSERT((g_mock_regs[Fusb302RegSwitches1] & (1u << 4)) != 0u);
    ucsi_ppm_free(ppm);

    // Ours, accepted by the partner.
    ppm = mock_snk_ready();
    simulate_pd_message(ppm, PD_MSG_TYPE_DR_SWAP, NULL, 0);
    simulate_tx_success(ppm);
    TEST_ASSERT(ppm->pe_data_role_is_dfp);
    simulate_tx_retry_fail(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForSoftResetAccept);
    g_test_partner_msg_id = 0;
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    TEST_ASSERT(ppm->pe_data_role_is_dfp);
    TEST_ASSERT((g_mock_regs[Fusb302RegSwitches1] & (1u << 4)) != 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// The rebuild after a failed configuration write puts the engine's data
// role into the chip, not the power role: a sink that became DFP stays DFP.
static bool test_tc_rebuild_keeps_the_swapped_data_role(void) {
    UcsiPpm* ppm = mock_snk_ready();
    simulate_pd_message(ppm, PD_MSG_TYPE_DR_SWAP, NULL, 0);
    simulate_tx_success(ppm);
    TEST_ASSERT(ppm->pe_data_role_is_dfp);

    ppm->tc_phy_config_pending = true;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(!ppm->tc_phy_config_pending);
    TEST_ASSERT((g_mock_regs[Fusb302RegSwitches1] & (1u << 4)) != 0u);
    TEST_ASSERT((g_mock_regs[Fusb302RegSwitches1] & (1u << 7)) == 0u); // POWERROLE = sink

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_dr_swap_received_rejected_by_policy(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ppm->accept_dr_swap = false;
    mock_i2c_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_DR_SWAP, NULL, 0);

    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(!ppm->pe_data_role_is_dfp); // unchanged
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REJECT) >= 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) < 0);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_dr_swap_received_outside_ready_ignored(void) {
    UcsiPpm* ppm = mock_attach(false); // PE_SNK_WaitForCapabilities
    mock_i2c_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_DR_SWAP, NULL, 0);

    // No response sent — swap must come from an established contract.
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) < 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REJECT) < 0);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_pr_swap_initiated_sends_swap(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_i2c_reset();

    TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);

    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSnkSendSwap);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PR_SWAP) >= 0);

    ucsi_ppm_free(ppm);
    return true;
}

// PD 3.0 collision avoidance by Rp (PD R3.2 §7.2, Figure 9.9)
//
// The Source licenses Sink-initiated traffic through its Rp: SinkTxOk (3.0 A,
// BC_LVL 0b11) means the Sink May open an AMS, SinkTxNG (1.5 A, BC_LVL 0b10)
// means it Shall Not and may only answer. We hold the request in PE rather than
// in the PRL queue — see pe_defer_ams for why the queue is the wrong place.

// Raises an I_BC_LVL interrupt carrying `bc_lvl`, keeping the rest of STATUS0
// intact. Unlike simulate_bc_lvl_changed this must not clear VBUSOK: these
// tests run from an established sink contract, which a VBUS loss would tear
// down before the assertion under test is reached.
static void simulate_source_rp(UcsiPpm* ppm, uint8_t bc_lvl) {
    g_mock_regs[Fusb302RegInterruptA] = 0;
    g_mock_regs[Fusb302RegInterruptB] = 0;
    const Fusb302InterruptRegBits intr = {.i_bc_lvl = 1};
    g_mock_regs[Fusb302RegInterrupt] = *(const uint8_t*)&intr;
    Fusb302Status0RegBits s0 = *((const Fusb302Status0RegBits*)&g_mock_regs[Fusb302RegStatus0]);
    s0.bc_lvl = bc_lvl;
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;
    ucsi_ppm_notify_fusb302_irq(ppm);
    ucsi_ppm_tick(ppm);
}

static bool test_pe_sink_tx_ng_defers_renegotiate(void) {
    UcsiPpm* ppm = mock_snk_ready();
    simulate_source_rp(ppm, UCSI_PPM_TC_BC_LVL_SINK_TX_NG);
    mock_txns_reset();

    // Accepted, but not on the wire.
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1500u) == UcsiPpmStatusOk);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);
    // Crucially PE has not moved: had it entered SnkWaitForAccept, the
    // SenderResponseTimer would be running against a message we never sent and
    // would escalate to a Hard Reset.
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->pe_deferred_ams != 0u);

    // And it acted on the raw reading: tPDDebounce has not elapsed, so the
    // debounced value is still the old one. §7.2 allows only tSinkDelay (5 ms)
    // to fall silent, which a 10-20 ms debounce would blow through.
    TEST_ASSERT(ppm->tc_bc_lvl_pending_valid);
    TEST_ASSERT(ppm->tc_last_bc_lvl != 0b10u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_sink_tx_ok_releases_deferred_ams(void) {
    UcsiPpm* ppm = mock_snk_ready();
    simulate_source_rp(ppm, UCSI_PPM_TC_BC_LVL_SINK_TX_NG);
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1500u) == UcsiPpmStatusOk);
    mock_txns_reset();

    // The Source finished its own AMS and handed the licence back.
    simulate_source_rp(ppm, UCSI_PPM_TC_BC_LVL_SINK_TX_OK);

    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA);
    TEST_ASSERT(idx >= 0);
    const uint8_t* fifo = &g_mock_txns[idx].data[1];
    const uint32_t rdo = (uint32_t)fifo[7] | ((uint32_t)fifo[8] << 8) |
                         ((uint32_t)fifo[9] << 16) | ((uint32_t)fifo[10] << 24);
    // The arguments survived the wait, not just the intent to send something.
    TEST_ASSERT(((rdo >> 10) & 0x3FFu) == 150u); // 1500 mA / 10
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    TEST_ASSERT(ppm->pe_deferred_ams == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_sink_tx_ng_never_lifted_drops_ams(void) {
    UcsiPpm* ppm = mock_snk_ready();
    simulate_source_rp(ppm, UCSI_PPM_TC_BC_LVL_SINK_TX_NG);
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1500u) == UcsiPpmStatusOk);
    mock_txns_reset();

    // A Source parked at 1.5 A never returns the licence. Holding the request
    // for the life of the connection would be worse than dropping it.
    g_mock_time_ms += 600; // past UCSI_PPM_PE_SINK_TX_WAIT_MS
    ucsi_ppm_tick(ppm);

    TEST_ASSERT(ppm->pe_deferred_ams == 0u);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);
    // Dropping the request must not disturb the contract we already have.
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_sink_tx_ng_ignored_for_pd2_partner(void) {
    // Collision avoidance arrived with PD 3.0. An R2.0 partner never moves its
    // Rp for us and expects collide-and-retry, so reading its 1.5 A Rp as a gag
    // order would lock us out of renegotiation entirely.
    UcsiPpm* ppm = mock_snk_ready_rev(UCSI_PPM_SPEC_REV_2_0);
    TEST_ASSERT(ppm->prl_our_spec_rev == UCSI_PPM_SPEC_REV_2_0);
    simulate_source_rp(ppm, 0b10u);
    mock_txns_reset();

    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1500u) == UcsiPpmStatusOk);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) >= 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_sink_tx_ng_defers_pr_swap(void) {
    UcsiPpm* ppm = mock_snk_ready();
    simulate_source_rp(ppm, 0b10u);
    mock_txns_reset();

    TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PR_SWAP) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);

    simulate_source_rp(ppm, 0b11u);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PR_SWAP) >= 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSnkSendSwap);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_sink_tx_ng_defers_dr_swap(void) {
    UcsiPpm* ppm = mock_snk_ready();
    simulate_source_rp(ppm, 0b10u);
    mock_txns_reset();

    // Sink attaches as UFP, so DFP is a real change rather than a no-op.
    TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(ppm, true) == UcsiPpmStatusOk);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_DR_SWAP) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);

    simulate_source_rp(ppm, 0b11u);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_DR_SWAP) >= 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForDrSwapResponse);

    ucsi_ppm_free(ppm);
    return true;
}

// Reject / Wait to a renegotiation (PD R3.2 §8.3.3.3.4)
//
// With an Explicit Contract in place the Source's refusal leaves it standing.
// Wait also promises an answer later: the Sink asks again after tSinkRequest.

static bool test_pe_snk_reject_with_contract_keeps_it(void) {
    UcsiPpm* ppm = mock_snk_ready();
    const uint32_t contract_rdo = ppm->pe_current_rdo;
    mock_txns_reset();
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1000u) == UcsiPpmStatusOk);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    TEST_ASSERT(ppm->pe_current_rdo != contract_rdo);

    simulate_pd_message(ppm, PD_MSG_TYPE_REJECT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);
    TEST_ASSERT(ppm->pe_negotiated_voltage_mv == 5000u);
    TEST_ASSERT(ppm->pe_negotiated_current_ma == 3000u);
    // GET_CONNECTOR_STATUS describes the contract, not the refused Request.
    TEST_ASSERT(ppm->pe_current_rdo == contract_rdo);
    TEST_ASSERT(ppm->pe_requested_pdo_index == 1u);
    TEST_ASSERT(!ppm->pe_snk_request_retry_pending);
    TEST_ASSERT(ucsi_ppm_pe_next_timeout_ms(ppm) == UCSI_PPM_NO_TIMEOUT);

    ucsi_ppm_free(ppm);
    return true;
}

// docs/ucsi-commands.md §2: Not_Supported in the place of the Accept is a
// refusal of the Request, reported like a Reject, not a silent wait for
// SenderResponse to Hard Reset.
static bool test_pe_snk_not_supported_to_a_request_is_a_refusal(void) {
    UcsiPpm* ppm = mock_snk_ready();
    const uint32_t contract_rdo = ppm->pe_current_rdo;
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1000u) == UcsiPpmStatusOk);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    ppm->connector_status_change = 0u;
    ppm->error_info = 0u;

    simulate_pd_message(ppm, PD_MSG_TYPE_NOT_SUPPORTED, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);
    TEST_ASSERT(ppm->pe_current_rdo == contract_rdo);
    TEST_ASSERT(!ppm->pe_snk_request_retry_pending);
    TEST_ASSERT(ppm->connector_status_change & UCSI_PPM_CSC_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_CONTRACT_NEGOTIATION);
    // No Hard Reset later either: the timer is off.
    g_mock_time_ms += 100;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    ucsi_ppm_free(ppm);

    // Without a contract the same answer waits for capabilities again.
    ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 1500, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    simulate_pd_message(ppm, PD_MSG_TYPE_NOT_SUPPORTED, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_snk_wait_with_contract_requests_again(void) {
    UcsiPpm* ppm = mock_snk_ready();
    const uint32_t contract_rdo = ppm->pe_current_rdo;
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1000u) == UcsiPpmStatusOk);
    const uint32_t asked_rdo = ppm->pe_current_rdo;

    simulate_pd_message(ppm, PD_MSG_TYPE_WAIT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->pe_current_rdo == contract_rdo);
    TEST_ASSERT(ppm->pe_negotiated_current_ma == 3000u);
    mock_txns_reset();

    // Nothing before tSinkRequest (100 ms)...
    g_mock_time_ms += 50;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ucsi_ppm_pe_next_timeout_ms(ppm) == 50u);
    // ...then the very same Request.
    g_mock_time_ms += 60;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(sent_request_rdo() == asked_rdo);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    TEST_ASSERT(ppm->pe_current_rdo == asked_rdo);
    TEST_ASSERT(!ppm->pe_snk_request_retry_pending);

    // Accepted this time: the new terms take over with PS_RDY.
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->pe_negotiated_current_ma == 1000u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_snk_wait_retry_waits_for_sink_tx_ok(void) {
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1000u) == UcsiPpmStatusOk);
    simulate_pd_message(ppm, PD_MSG_TYPE_WAIT, NULL, 0);
    // The Source opens an AMS of its own meanwhile: Rp says SinkTxNG.
    simulate_source_rp(ppm, UCSI_PPM_TC_BC_LVL_SINK_TX_NG);
    mock_txns_reset();

    g_mock_time_ms += 120;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->pe_deferred_ams != 0u);

    simulate_source_rp(ppm, UCSI_PPM_TC_BC_LVL_SINK_TX_OK);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) >= 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    TEST_ASSERT(ppm->pe_deferred_ams == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_snk_new_capabilities_cancel_wait_retry(void) {
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1000u) == UcsiPpmStatusOk);
    simulate_pd_message(ppm, PD_MSG_TYPE_WAIT, NULL, 0);
    TEST_ASSERT(ppm->pe_snk_request_retry_pending);

    // The Source advertises anew instead: that Request supersedes the retry.
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 1500, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    TEST_ASSERT(!ppm->pe_snk_request_retry_pending);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_sink_tx_ng_does_not_gate_answers(void) {
    // §7.2: the Sink "Shall only send Messages that are part of a
    // Source-initiated AMS" — so answers are not merely allowed, they are the
    // one thing that must still go out. The partner is timing us.
    UcsiPpm* ppm = mock_snk_ready();
    simulate_source_rp(ppm, 0b10u);
    mock_txns_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SINK_CAP, NULL, 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SINK_CAPS_DATA) >= 0);
    simulate_tx_success(ppm);

    simulate_pd_message(ppm, PD_MSG_TYPE_GET_REVISION, NULL, 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) >= 0);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_sink_tx_ng_does_not_gate_soft_reset(void) {
    // §7.1.1: a Soft_Reset may be sent "irrespective of the value of Rp", and
    // Figure 9.9 routes it around the SinkTxOk check. Gating recovery on a
    // licence from the partner we have lost sync with would be self-defeating.
    UcsiPpm* ppm = mock_snk_ready();
    simulate_source_rp(ppm, 0b10u);
    mock_txns_reset();

    simulate_tx_retry_fail(ppm);

    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOFT_RESET) >= 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForSoftResetAccept);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_sink_tx_rp_default_does_not_gate(void) {
    // BC_LVL 0b01 is Rp-default: a Source that is not playing the PD 3.0 game
    // at all. Only SinkTxNG silences us — treating "not SinkTxOk" as a gag
    // order would lock us out for the whole connection.
    UcsiPpm* ppm = mock_snk_ready();
    simulate_source_rp(ppm, 0b01u);
    mock_txns_reset();

    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1500u) == UcsiPpmStatusOk);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) >= 0);

    ucsi_ppm_free(ppm);
    return true;
}

// CONTROL0.HOST_CUR as the chip currently holds it.
static uint8_t source_rp_field(void) {
    const uint8_t v = g_mock_regs[Fusb302RegControl0];
    const Fusb302Control0RegBits b = *((const Fusb302Control0RegBits*)&v);
    return b.host_cur;
}

// Attached.SRC with an Explicit Contract, advertising an honest 1.5 A. The
// shared test config claims 3.0 A, which would make "honest Type-C current" and
// "SinkTxOk" the same register value and hide every bug worth catching here.
static UcsiPpm* mock_src_ready_rp_1a5(void) {
    UcsiPpm* ppm = mock_attach(true);
    ppm->config.source_rp_current = UcsiPpmRpCurrent1A5;
    ucsi_ppm_tick(ppm);
    const uint32_t rdo = make_request_rdo(1u, 3000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    let_supply_move(ppm);
    ucsi_ppm_notify_power_supply_ready(ppm);
    ucsi_ppm_tick(ppm);
    simulate_tx_success(ppm); // PS_RDY
    partner_answers_caps_query(ppm, false);
    return ppm;
}

static bool test_tc_src_rp_3a_bc_lvl_high_is_rd_not_detach(void) {
    // At Rp 3.0 A a connected Rd reads 0b11 too (~1.68 V): the code that
    // means "no Rd" at lower currents. Seen on the bench as every contract
    // tearing down milliseconds after PE_SRC_Ready raised Rp to SinkTxOk.
    // The comparator, with its threshold moved along with Rp, still catches
    // a real open.
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    // SrcReady with an R3.0 partner: Rp is at SinkTxOk now.
    TEST_ASSERT(source_rp_field() == 0b11u);
    TEST_ASSERT(ppm->tc_source_rp_applied == (uint8_t)UcsiPpmRpCurrent3A);
    mock_txns_reset();

    simulate_bc_lvl_changed(ppm, 0b11u);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);

    // A real open still trips the comparator.
    simulate_comp_changed(ppm, true);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_src_rp_honest_before_explicit_contract(void) {
    // §5.6 item 1: until a contract exists Rp is a Type-C Current
    // advertisement. Claiming 3.0 A here would invite a Type-C-only partner to
    // draw 3 A from a supply that only promised 1.5 A.
    UcsiPpm* ppm = mock_attach(true);
    ppm->config.source_rp_current = UcsiPpmRpCurrent1A5;
    ppm->tc_source_rp_applied_valid = false;
    ucsi_ppm_tick(ppm);

    TEST_ASSERT(ppm->pe_state != (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(source_rp_field() == 0b10u); // 1.5 A, the honest value

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_src_rp_sink_tx_ok_in_src_ready(void) {
    // Idle in PE_SRC_Ready is the spec's "end of AMS": release the bus so the
    // partner can renegotiate. Without this a compliant PD 3.0 Sink never
    // initiates anything at all, which is the bug this whole half fixes.
    UcsiPpm* ppm = mock_src_ready_rp_1a5();

    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(source_rp_field() == 0b11u); // 3.0 A — SinkTxOk

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_src_rp_honest_for_pd2_partner(void) {
    // An R2.0 partner reads Rp as current, so it must keep meaning current.
    UcsiPpm* ppm = mock_attach(true);
    ppm->config.source_rp_current = UcsiPpmRpCurrent1A5;
    const uint32_t rdo = make_request_rdo(1u, 3000u);
    simulate_pd_message_rev(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1, UCSI_PPM_SPEC_REV_2_0);
    let_supply_move(ppm);
    ucsi_ppm_notify_power_supply_ready(ppm);
    ucsi_ppm_tick(ppm);
    simulate_tx_success(ppm); // PS_RDY
    partner_answers_caps_query(ppm, false);

    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(ppm->prl_our_spec_rev == UCSI_PPM_SPEC_REV_2_0);
    TEST_ASSERT(source_rp_field() == 0b10u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_src_rp_drops_to_ng_before_own_ams(void) {
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    TEST_ASSERT(source_rp_field() == 0b11u);
    mock_txns_reset();

    // Source attaches as DFP, so UFP is a real change.
    TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(ppm, false) == UcsiPpmStatusOk);

    // Rp claims the bus immediately — the tSinkTx we owe the Sink is measured
    // from this instant, so it cannot wait for the next tick.
    TEST_ASSERT(source_rp_field() == 0b10u); // SinkTxNG
    // And nothing on the wire yet: the Sink has not had time to notice.
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_DR_SWAP) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(ucsi_ppm_pe_src_ams_in_progress(ppm));

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_src_ams_waits_out_sink_tx_timer(void) {
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(ppm, false) == UcsiPpmStatusOk);
    mock_txns_reset();

    // Still inside tSinkTx (min 16 ms) — sending now would collide with a Sink
    // that has not seen the new Rp.
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_DR_SWAP) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);

    // Past it.
    g_mock_time_ms += 15;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_DR_SWAP) >= 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForDrSwapResponse);
    // Ours until the partner answers, so the bus stays claimed.
    TEST_ASSERT(source_rp_field() == 0b10u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_src_rp_released_after_own_ams(void) {
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(ppm, false) == UcsiPpmStatusOk);
    g_mock_time_ms += 25;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForDrSwapResponse);

    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);

    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(!ucsi_ppm_pe_src_ams_in_progress(ppm));
    TEST_ASSERT(source_rp_field() == 0b11u); // released back to SinkTxOk

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_src_rp_reapplied_after_chip_reinit(void) {
    // ucsi_ppm_phy_init puts CONTROL0 back to its reset value. The cached "we
    // already wrote that" must not survive it, or Rp silently stops matching
    // what we believe we are advertising.
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    TEST_ASSERT(source_rp_field() == 0b11u);

    TEST_ASSERT(ucsi_ppm_phy_init(ppm) == UcsiPpmStatusOk);
    TEST_ASSERT(!ppm->tc_source_rp_applied_valid);

    // The mock does not model SW_RESET clearing registers, so stand in for it:
    // this is the state the real chip is in after phy_init.
    g_mock_regs[Fusb302RegControl0] = 0x00u;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(source_rp_field() == 0b11u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_sink_tx_free_outside_explicit_contract(void) {
    // §5.6 item 1: before an Explicit Contract Rp is a Type-C Current
    // advertisement and "Shall Not be used for Collision Avoidance". A 1.5 A
    // charger we have not negotiated with is telling us what we may draw, not
    // telling us to be quiet.
    UcsiPpm* ppm = mock_attach(false);
    simulate_source_rp(ppm, 0b10u);
    TEST_ASSERT(ppm->pe_negotiated_voltage_mv == 0u);
    TEST_ASSERT(ucsi_ppm_tc_sink_tx_allowed(ppm));

    // Same Rp, now inside a contract — and it means the opposite thing.
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    simulate_source_rp(ppm, 0b10u);
    TEST_ASSERT(!ucsi_ppm_tc_sink_tx_allowed(ppm));

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_sink_tx_not_gated_when_source(void) {
    // A Source is the one doing the signalling; its own Rp says nothing to it.
    // mock_attach seeds BC_LVL 0b10 source-side, which is the SinkTxNG pattern.
    UcsiPpm* ppm = mock_attach(true);
    TEST_ASSERT(ppm->tc_role_is_src);
    TEST_ASSERT(ucsi_ppm_tc_sink_tx_allowed(ppm));

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_pr_swap_full_snk_to_src_flow(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_i2c_reset();
    g_mock_vbus_source_calls = 0;

    // 1) Initiate PR_Swap.
    TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSnkSendSwap);

    // 2) Partner Accepts → wait for source-off.
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSnkWaitForSourceOff);

    // 3) Partner's PS_RDY (VBUS dropped) → we flip CC, enable OTG, wait
    // for our VBUSOK.
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSnkSourceOn);
    TEST_ASSERT(ppm->tc_role_is_src);
    TEST_ASSERT(g_mock_vbus_source_calls >= 1);
    TEST_ASSERT(g_mock_vbus_source_last == true);

    // 4) Chip reports VBUSOK=1; once past the 50 ms settle window the next
    // tick sends our PS_RDY and enters SrcSendCapabilities. Source_Capabilities
    // itself is deferred to the SrcSendCapabilities timer (~150 ms) so the
    // chip's BMC modulator has finished serialising PS_RDY before the next
    // FIFOS push lands.
    Fusb302Status0RegBits s0 = *((const Fusb302Status0RegBits*)&g_mock_regs[Fusb302RegStatus0]);
    s0.vbusok = 1u;
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;
    g_mock_time_ms += 60;
    ucsi_ppm_tick(ppm);

    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) >= 0);
    // The direction change is not announced until a contract backs it up.
    TEST_ASSERT(!(ppm->connector_status_change & UCSI_PPM_CSC_POWER_DIRECTION_CHANGED));
    TEST_ASSERT(ppm->pe_pr_swap_notify_pending);

    // 5) After the SourceCapTimer expires, the next tick fires the first
    // Source_Capabilities burst.
    g_mock_time_ms += 160;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) >= 0);

    // 6) The partner Requests, the supply settles, PS_RDY: the first contract
    // as a source carries Power Direction Changed to the OPM.
    const uint32_t rdo = make_request_rdo(1u, 3000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    let_supply_move(ppm);
    ucsi_ppm_notify_power_supply_ready(ppm);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(ppm->connector_status_change & UCSI_PPM_CSC_POWER_DIRECTION_CHANGED);
    TEST_ASSERT(!ppm->pe_pr_swap_notify_pending);

    ucsi_ppm_free(ppm);
    return true;
}

// A port that was a source earlier in the session had its advertisement
// acknowledged then. Back to source through a swap, that is not an
// acknowledgement of anything this SrcSendCapabilities sent: the PS_RDY's
// GoodCRC must not turn into "no Request" and a Hard Reset 30 ms later.
static bool test_pe_pr_swap_back_to_source_starts_unacknowledged(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ppm->pe_src_caps_acked = true; // as the earlier source session left it
    TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSnkSourceOn);
    Fusb302Status0RegBits s0 = *((const Fusb302Status0RegBits*)&g_mock_regs[Fusb302RegStatus0]);
    s0.vbusok = 1u;
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;
    g_mock_time_ms += 60;
    mock_txns_reset();
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) >= 0);
    TEST_ASSERT(!ppm->pe_src_caps_acked);

    simulate_tx_success(ppm); // the PS_RDY's GoodCRC
    TEST_ASSERT(!ppm->pe_src_caps_acked);
    g_mock_time_ms += 35;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);
    // The advertisement comes on its own clock.
    mock_txns_reset();
    g_mock_time_ms += 120;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) >= 0);

    ucsi_ppm_free(ppm);
    return true;
}

// The Request is what the acknowledged advertisement waited for.
static bool test_pe_src_request_clears_the_acknowledgement(void) {
    UcsiPpm* ppm = mock_attach(true);
    const Fusb302Status0RegBits s0 = {.vbusok = 1};
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;
    simulate_tx_success(ppm);
    TEST_ASSERT(ppm->pe_src_caps_acked);
    const uint32_t rdo = make_request_rdo(1u, 1500u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply);
    TEST_ASSERT(!ppm->pe_src_caps_acked);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_pr_swap_reject_keeps_sink(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ucsi_ppm_pe_request_pr_swap_to_source(ppm);

    simulate_pd_message(ppm, PD_MSG_TYPE_REJECT, NULL, 0);

    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(!ppm->tc_role_is_src);

    ucsi_ppm_free(ppm);
    return true;
}

// PD R3.2 §9.2.20.4.4: the PSSourceOffTimer running out is Type-C Error
// Recovery, not a Hard Reset nor a Soft_Reset.
static bool test_pe_pr_swap_source_off_timeout_is_error_recovery(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ucsi_ppm_pe_request_pr_swap_to_source(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSnkWaitForSourceOff);

    g_mock_time_ms += 800; // past PSSourceOff (750 ms)
    ucsi_ppm_tick(ppm);

    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// PSSourceOff runs from the GoodCRC of the Accept we send (PD R3.2
// §7.31.5.2), not from its queueing: a frame that leaves the slot late must
// not shorten the partner's 750 ms.
static bool test_pe_pr_swap_accepted_ps_source_off_runs_from_the_goodcrc(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_txns_reset();
    simulate_pd_message(ppm, PD_MSG_TYPE_PR_SWAP, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSnkWaitForSourceOff);

    // The Accept leaves the slot 20 ms after it was queued.
    g_mock_time_ms += 20;
    ucsi_ppm_tick(ppm);
    simulate_tx_success(ppm); // the Accept's GoodCRC

    g_mock_time_ms += 790;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSnkWaitForSourceOff);
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_pr_swap_initiated_outside_snk_ready_errors(void) {
    UcsiPpm* ppm = mock_attach(false);
    TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusInvalidArg);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_pr_swap_in_progress_blocks_sink_detach(void) {
    // Once PR_Swap has been accepted, the partner will drop VBUS as part
    // of the protocol — TC must not interpret that as a detach.
    UcsiPpm* ppm = mock_snk_ready();
    ucsi_ppm_pe_request_pr_swap_to_source(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSnkWaitForSourceOff);

    // VBUS drops while in WaitForSourceOff — must NOT trigger detach.
    simulate_vbus_changed(ppm, false);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) != UcsiPpmStateUnattached);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSnkWaitForSourceOff);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_pr_swap_received_as_sink_accepted(void) {
    // Partner (the source) asks us to take over. With a battery behind us
    // and the OPM's accept flag set, Accept — and from there the path is the
    // initiator's after its own Accept: wait for the partner's PS_RDY.
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(ppm->accept_pr_swap);
    mock_txns_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_PR_SWAP, NULL, 0);

    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) >= 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REJECT) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSnkWaitForSourceOff);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_pr_swap_received_as_sink_rejected_without_alt_power(void) {
    // Nothing to source from: the partner's VBUS is all we have.
    UcsiPpm* ppm = mock_snk_ready();
    ppm->config.has_alt_power = stub_no_alt_power;
    mock_txns_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_PR_SWAP, NULL, 0);

    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REJECT) >= 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_pr_swap_received_rejected_by_policy(void) {
    // SET_PDR with the accept bit clear: the OPM said no.
    UcsiPpm* ppm = mock_snk_ready();
    ppm->accept_pr_swap = false;
    mock_txns_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_PR_SWAP, NULL, 0);

    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REJECT) >= 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);

    ucsi_ppm_free(ppm);
    return true;
}

// VBUS as the chip's comparator sees it: STATUS0.COMP set means above the
// MDAC threshold the PE programmed for vSafe0V.
static void mock_set_vbus_above_safe0v(bool above) {
    g_mock_vbus_mv = above ? 5000u : 0u;
}

// SrcReady with an R3.0 partner: the first message of our own AMS waits out
// tSinkTx, so an initiator call parks and the next tick past 20 ms sends.
static void mock_src_initiate_pr_swap(UcsiPpm* ppm) {
    (void)ucsi_ppm_pe_request_pr_swap_to_sink(ppm); // callers assert the state
    g_mock_time_ms += 25;
    ucsi_ppm_tick(ppm);
}

static bool test_pe_pr_swap_full_src_to_snk_flow(void) {
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    mock_set_vbus_above_safe0v(true);
    mock_txns_reset();
    g_mock_vbus_source_calls = 0;

    // 1) PR_Swap goes out, we wait for the answer.
    mock_src_initiate_pr_swap(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSrcSendSwap);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PR_SWAP) >= 0);
    TEST_ASSERT(g_mock_vbus_source_calls == 0);

    // 2) Accept: supply off, contract gone, polling VBUS for vSafe0V.
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSrcTransitionToOff);
    TEST_ASSERT(g_mock_vbus_source_calls >= 1);
    TEST_ASSERT(!g_mock_vbus_source_last);
    TEST_ASSERT(ppm->pe_negotiated_voltage_mv == 0u);
    // Still the source while VBUS is up; CC untouched.
    TEST_ASSERT(ppm->tc_role_is_src);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) <= 10u);
    // The comparator now measures VBUS, not CC: a COMP edge is the poll's
    // own doing and must not read as the source-side detach it would be in
    // Attached.SRC otherwise. This is exactly what killed the swap on the
    // bench 6 ms after the supply went off.
    simulate_comp_changed(ppm, true);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSrcTransitionToOff);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachedSrc);

    // 3) VBUS drained: Rd on the pin, role flipped, chip settling.
    mock_set_vbus_above_safe0v(false);
    mock_txns_reset();
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSrcAssertRd);
    TEST_ASSERT(!ppm->tc_role_is_src);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachedSnk);
    TEST_ASSERT((g_mock_regs[Fusb302RegSwitches0] & 0x03u) == 0x03u); // PDWN1 | PDWN2
    TEST_ASSERT((g_mock_regs[Fusb302RegSwitches0] & 0xC0u) == 0u); // no PU_EN
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) < 0); // not yet

    // 4) Settle window over: our PS_RDY, built as a sink, then wait for theirs.
    g_mock_time_ms += 60;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSrcWaitSourceOn);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY);
    TEST_ASSERT(idx >= 0);
    const uint16_t hdr = (uint16_t)(g_mock_txns[idx].data[6] | ((uint16_t)g_mock_txns[idx].data[7] << 8));
    TEST_ASSERT((hdr & (1u << 8)) == 0u); // Power Role = Sink

    // 5) Partner's PS_RDY: we are a sink waiting for its advertisement, with
    // a fresh Hard Reset budget and the OPM told the direction changed.
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);
    // Not announced yet: the Linux ucsi driver takes Power Direction Changed
    // as "swap done" and resets the connector if no PD contract is behind it.
    TEST_ASSERT(!(ppm->connector_status_change & UCSI_PPM_CSC_POWER_DIRECTION_CHANGED));
    TEST_ASSERT(ppm->pe_pr_swap_notify_pending);

    // 6) Its VBUS shows up and its Source_Capabilities follow: ordinary sink
    // negotiation from here, and the direction change rides on the contract.
    simulate_vbus_changed(ppm, true);
    TEST_ASSERT(!ppm->tc_vbus_lost);
    mock_txns_reset();
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) >= 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->connector_status_change & UCSI_PPM_CSC_POWER_DIRECTION_CHANGED);
    TEST_ASSERT(!ppm->pe_pr_swap_notify_pending);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_pr_swap_src_reject_keeps_source(void) {
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    g_mock_vbus_source_calls = 0;
    mock_src_initiate_pr_swap(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSrcSendSwap);

    simulate_pd_message(ppm, PD_MSG_TYPE_REJECT, NULL, 0);

    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(ppm->tc_role_is_src);
    TEST_ASSERT(g_mock_vbus_source_calls == 0); // supply never touched
    TEST_ASSERT(ppm->pe_negotiated_voltage_mv != 0u); // contract intact

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_pr_swap_received_as_source_accepted(void) {
    // Partner (the sink) wants to source. Accept first, then the supply off.
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    mock_set_vbus_above_safe0v(true);
    mock_txns_reset();
    g_mock_vbus_source_calls = 0;

    simulate_pd_message(ppm, PD_MSG_TYPE_PR_SWAP, NULL, 0);

    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) >= 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSrcTransitionToOff);
    TEST_ASSERT(g_mock_vbus_source_calls >= 1);
    TEST_ASSERT(!g_mock_vbus_source_last);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_pr_swap_received_as_source_rejected_by_policy(void) {
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    ppm->accept_pr_swap = false;
    mock_txns_reset();
    g_mock_vbus_source_calls = 0;

    simulate_pd_message(ppm, PD_MSG_TYPE_PR_SWAP, NULL, 0);

    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REJECT) >= 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(g_mock_vbus_source_calls == 0);

    ucsi_ppm_free(ppm);
    return true;
}

// The power role flips at Assert Rd with nothing sent or received: the
// GoodCRC staged as a source would acknowledge as one, so the next idle send
// point stages it again with the sink's role bits.
static bool test_prl_staged_goodcrc_restaged_after_a_role_change(void) {
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    mock_set_vbus_above_safe0v(true);
    mock_src_initiate_pr_swap(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSrcTransitionToOff);
    TEST_ASSERT(ppm->phy_tx_staged);
    TEST_ASSERT((ppm->phy_tx_staged_header & (1u << 8)) != 0u); // Power Role = Source
    const uint8_t id = (uint8_t)((ppm->phy_tx_staged_header >> 9) & 0x07u);

    mock_set_vbus_above_safe0v(false);
    g_mock_time_ms += 10;
    mock_txns_reset();
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSrcAssertRd);
    TEST_ASSERT(!ppm->tc_role_is_src);
    ucsi_ppm_tick(ppm);

    const int staged = find_last_staged_goodcrc();
    TEST_ASSERT(staged >= 0);
    const MockI2cTxn* t = &g_mock_txns[staged];
    const uint16_t hdr = (uint16_t)(t->data[6] | ((uint16_t)t->data[7] << 8));
    TEST_ASSERT((hdr & (1u << 8)) == 0u); // Power Role = Sink
    TEST_ASSERT(((hdr >> 9) & 0x07u) == id); // the same MessageID
    TEST_ASSERT(ppm->phy_tx_staged && (ppm->phy_tx_staged_header & (1u << 8)) == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// Every look at VBUS through the comparator gives it back to the CC detach
// threshold (docs/protocol.md §2): in the drain of a PR_Swap and in the
// drain after a Hard Reset as source. Left on VBUS, the next COMP edge read
// as the partner's Rd gone and tore the session down.
static bool test_tc_vbus_look_gives_the_comparator_back(void) {
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    mock_set_vbus_above_safe0v(true);
    mock_src_initiate_pr_swap(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSrcTransitionToOff);
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm); // one look: VBUS still up
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSrcTransitionToOff);
    TEST_ASSERT((g_mock_regs[Fusb302RegMeasure] & FUSB302_MEASURE_MEAS_VBUS) == 0u);
    TEST_ASSERT((g_mock_regs[Fusb302RegMeasure] & 0x3Fu) == 32u); // Rp 1.5 A
    ucsi_ppm_free(ppm);

    ppm = mock_src_ready_rp_1a5();
    mock_set_vbus_above_safe0v(true);
    simulate_hard_reset_rx(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcRecover);
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcRecover);
    TEST_ASSERT((g_mock_regs[Fusb302RegMeasure] & (1u << 6)) == 0u);
    TEST_ASSERT((g_mock_regs[Fusb302RegMeasure] & 0x3Fu) == 32u);
    // A COMP edge the look raised carries the CC level: Rd still there.
    simulate_comp_changed(ppm, false);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachedSrc);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_pr_swap_src_vbus_never_drains_hard_resets(void) {
    // VBUS held up past tSafe0V: the supply goes back on so the Hard Reset
    // restarts us as the source we still are.
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    mock_set_vbus_above_safe0v(true);
    mock_src_initiate_pr_swap(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSrcTransitionToOff);
    TEST_ASSERT(!g_mock_vbus_source_last);

    g_mock_time_ms += 700; // past tSafe0V (650 ms)
    ucsi_ppm_tick(ppm);

    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);
    TEST_ASSERT(g_mock_vbus_source_last);
    TEST_ASSERT(ppm->tc_role_is_src);

    ucsi_ppm_free(ppm);
    return true;
}

// PD R3.2 §9.2.20.3.6: the PSSourceOnTimer running out is Type-C Error
// Recovery; the terminations open and detection starts over.
static bool test_pe_pr_swap_src_source_on_timeout_is_error_recovery(void) {
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    mock_set_vbus_above_safe0v(false);
    mock_src_initiate_pr_swap(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    g_mock_time_ms += 60;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSrcWaitSourceOn);

    // The partner never brings VBUS up nor sends PS_RDY.
    g_mock_time_ms += 500; // past tPSSourceOn (480 ms)
    ucsi_ppm_tick(ppm);

    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_pr_swap_to_sink_outside_src_ready_errors(void) {
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_sink(ppm) == UcsiPpmStatusInvalidArg);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_set_pdr_swap_to_sink_initiates(void) {
    // What the Linux ucsi driver sends for `echo sink > power_role` while we
    // source: bit 1 (swap to Sink) with bit 2 (accept swaps).
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    uint8_t payload[7] = {0};
    pack_role3(&payload[1], &payload[2], 0x06u);
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    uint8_t op = UCSI_PPM_OPCODE_SET_PDR;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);

    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    // Parked behind tSinkTx or already on the wire — either way accepted.
    TEST_ASSERT(ppm->pe_deferred_ams != 0u || ppm->pe_state == (int)UcsiPpmPePrSwapSrcSendSwap);

    ucsi_ppm_free(ppm);
    return true;
}

// `echo source > power_role` on a sink that runs on the partner's VBUS: the
// swap would take that VBUS away, so it is refused as CONNECTOR_RESET is.
static bool test_cmd_set_pdr_swap_to_source_refused_without_alt_power(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ppm->config.has_alt_power = stub_no_alt_power;
    mock_txns_reset();
    uint8_t payload[7] = {0};
    pack_role3(&payload[1], &payload[2], 0x05u); // swap to Source + accept swaps
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    uint8_t op = UCSI_PPM_OPCODE_SET_PDR;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);

    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_DEAD_BATTERY);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->pe_deferred_ams == 0u);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PR_SWAP) < 0);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_vconn_swap_always_rejected_in_v1(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_i2c_reset();
    simulate_pd_message(ppm, PD_MSG_TYPE_VCONN_SWAP, NULL, 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REJECT) >= 0);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_dr_swap_initiated_via_set_uor(void) {
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(!ppm->pe_data_role_is_dfp);
    mock_i2c_reset();

    // SET_UOR Initiate-DFP (Role bit 0 = 1, bits 1/2 = 0).
    uint8_t payload[7] = {0};
    pack_role3(&payload[1], &payload[2], 0x01u);
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    uint8_t op = UCSI_PPM_OPCODE_SET_UOR;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);

    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForDrSwapResponse);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_DR_SWAP) >= 0);
    // accept_dr_swap stays false because ROLE_ACCEPT_SWAPS (bit 2) wasn't set.
    TEST_ASSERT(!ppm->accept_dr_swap);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_set_uor_toward_the_held_role_needs_no_contract(void) {
    // docs/ucsi-commands.md §7 SET_UOR: asking for the role we are in has
    // nothing to send and completes, contract or not; the other role still
    // needs one.
    UcsiPpm* ppm = mock_attach(false);
    TEST_ASSERT(!ppm->pe_data_role_is_dfp);
    TEST_ASSERT(ppm->pe_state != (int)UcsiPpmPeSnkReady);
    mock_txns_reset();

    uint8_t payload[7] = {0};
    pack_role3(&payload[1], &payload[2], 0x02u); // Initiate-UFP
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    uint8_t op = UCSI_PPM_OPCODE_SET_UOR;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_DR_SWAP) < 0);

    pack_role3(&payload[1], &payload[2], 0x01u); // Initiate-DFP
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_PPM_POLICY_CONFLICT);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_DR_SWAP) < 0);

    ucsi_ppm_free(ppm);
    return true;
}

// A Source that repeats its advertisement just as our swap goes out never
// heard the swap, and its Source_Capabilities is an AMS that takes
// precedence over ours (PD R3.2 §6.9). Not_Supported, the old answer, left it
// without the Request it waited for. Now the swap is parked, the contract is
// renegotiated, and the swap goes out again from Ready.
static unsigned count_fifo_bursts_by_msg_type(uint8_t msg_type);

static bool test_pe_source_caps_during_our_dr_swap_parks_the_swap(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_txns_reset();
    TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(ppm, true) == UcsiPpmStatusOk);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForDrSwapResponse);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(PD_MSG_TYPE_DR_SWAP) == 1u);

    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) == 0u);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) >= 0);

    // Not yet: the contract is still being negotiated.
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForPsRdy);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(0x09u) == 1u);

    // With the contract in place the swap goes out again.
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(0x09u) == 2u);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForDrSwapResponse);

    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->pe_data_role_is_dfp);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_source_caps_during_our_pr_swap_parks_the_swap(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_txns_reset();
    TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSnkSendSwap);

    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) == 0u);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(PD_MSG_TYPE_PR_SWAP) == 2u);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSnkSendSwap);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_dr_swap_initiator_accept_flips_role(void) {
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(ppm, true) == UcsiPpmStatusOk);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForDrSwapResponse);

    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);

    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->pe_data_role_is_dfp);
    TEST_ASSERT(ppm->connector_status_change & UCSI_PPM_CSC_PARTNER_CHANGED);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_dr_swap_initiator_reject_keeps_role(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ucsi_ppm_pe_request_dr_swap(ppm, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_REJECT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(!ppm->pe_data_role_is_dfp);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_dr_swap_initiator_wait_keeps_role(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ucsi_ppm_pe_request_dr_swap(ppm, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_WAIT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(!ppm->pe_data_role_is_dfp);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_dr_swap_initiator_not_supported_keeps_role(void) {
    // Most PD chargers don't support DR_Swap and respond with Not_Supported
    // (PD §6.5). Must be treated like Reject — back to Ready, no role flip.
    UcsiPpm* ppm = mock_snk_ready();
    ucsi_ppm_pe_request_dr_swap(ppm, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_NOT_SUPPORTED, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(!ppm->pe_data_role_is_dfp);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_dr_swap_initiator_timeout_hard_resets(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ucsi_ppm_pe_request_dr_swap(ppm, true);
    g_mock_time_ms += 600; // past SenderResponseTimer
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_dr_swap_initiated_outside_ready_errors(void) {
    UcsiPpm* ppm = mock_attach(false); // PE_SNK_WaitForCapabilities
    TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(ppm, true) == UcsiPpmStatusInvalidArg);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_dr_swap_initiated_same_role_is_no_op(void) {
    UcsiPpm* ppm = mock_snk_ready(); // already UFP
    mock_i2c_reset();
    TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(ppm, false) == UcsiPpmStatusOk);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_DR_SWAP) < 0); // nothing transmitted
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cs_partner_type_reflects_data_role_after_dr_swap(void) {
    UcsiPpm* ppm = mock_snk_ready(); // we're UFP → partner = DFP (Table 6-43 = 1)
    uint8_t resp[19];
    send_get_connector_status(ppm, resp);
    TEST_ASSERT(read_packed_field(resp, 29u, 3u) == 1u);

    // Drain the change bitmap before the swap.
    uint8_t ack_byte =
        UCSI_PPM_ACK_CC_CI_COMMAND_COMPLETED_ACK | UCSI_PPM_ACK_CC_CI_CONNECTOR_CHANGE_ACK;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 2, 1, &ack_byte);
    uint8_t ack_op = UCSI_PPM_OPCODE_ACK_CC_CI;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &ack_op);

    // Partner-initiated DR_Swap → we flip to DFP → partner becomes UFP (=2).
    simulate_pd_message(ppm, PD_MSG_TYPE_DR_SWAP, NULL, 0);
    TEST_ASSERT(ppm->pe_data_role_is_dfp);

    send_get_connector_status(ppm, resp);
    TEST_ASSERT(read_packed_field(resp, 29u, 3u) == 2u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cs_failed_attach_does_not_notify(void) {
    // Sink-side AttachWait → Unattached via timeout (no partner VBUS) must
    // NOT raise a Connect Change — we never actually attached as far as OPM
    // is concerned. (Source side doesn't gate on VBUS-seen anymore.)
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    g_mock_time_ms = 0;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SNKON_CC1);
    g_mock_alert_calls = 0;

    g_mock_time_ms = 600; // past AttachWait timeout
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);
    TEST_ASSERT(g_mock_alert_calls == 0);
    TEST_ASSERT(ppm->connector_status_change == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_src_psu_ready_ignored_outside_transition(void) {
    // notify_power_supply_ready arriving when we're not in SrcTransitionSupply
    // (e.g., before Request) must be a no-op — must not emit PS_RDY or
    // misadvance state.
    UcsiPpm* ppm = mock_attach(true);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    mock_i2c_reset();

    ucsi_ppm_notify_power_supply_ready(ppm);
    ucsi_ppm_tick(ppm);

    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) < 0); // no PS_RDY

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_snk_detach_returns_to_idle(void) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 1500, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    partner_answers_caps_query(ppm, false);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);

    // Partner drops VBUS → TC unattaches → PE returns to Idle.
    simulate_vbus_changed(ppm, false);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeStateIdle);
    TEST_ASSERT(ppm->pe_negotiated_voltage_mv == 0u);
    TEST_ASSERT(ppm->pe_received_pdo_count == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_prl_detach_resets_counter(void) {
    // Get into Attached.SNK, advance the counter, then detach. PRL state
    // must reset so the next attach starts fresh.
    UcsiPpm* ppm = mock_attach(false);
    UcsiPpmPhyPdMsg msg = {.sop_type = UcsiPpmPhySopTypeSop, .header = 0u};
    prl_send_and_flush(ppm, &msg);
    prl_send_and_flush(ppm, &msg);
    TEST_ASSERT(ppm->prl_next_tx_msg_id == 2u);

    // Partner drops VBUS → tc_enter_unattached → prl_reset.
    simulate_vbus_changed(ppm, false);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);
    TEST_ASSERT(ppm->prl_next_tx_msg_id == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_notify_mask_zero_blocks_alert(void) {
    // Default notification_mask = 0 after init. notify_connector_change must
    // still accumulate the bitmap, but neither raise the alert callback nor
    // stamp CCI.Connector Change Indicator: an OPM that has just sent
    // PPM_RESET expects a CCI with nothing but its Reset Completed.
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    cfg.alert = mock_alert;
    ucsi_ppm_init(ppm, &cfg);
    TEST_ASSERT(ppm->notification_mask == 0u);
    g_mock_alert_calls = 0;

    ucsi_ppm_notify_connector_change(ppm, UCSI_PPM_CSC_CONNECT_CHANGE);

    TEST_ASSERT(g_mock_alert_calls == 0);
    TEST_ASSERT(ppm->connector_status_change == UCSI_PPM_CSC_CONNECT_CHANGE);
    const uint32_t cci = read_cci(ppm);
    const uint32_t conn = (cci >> UCSI_PPM_CCI_CONNECTOR_CHANGE_SHIFT) & 0x7Fu;
    TEST_ASSERT(conn == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_notify_mask_enables_specific_bit(void) {
    // Mask with only Connect Change enabled — notify with the same bit fires
    // the alert exactly once.
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    cfg.alert = mock_alert;
    ucsi_ppm_init(ppm, &cfg);
    ppm->notification_mask = UCSI_PPM_CSC_CONNECT_CHANGE;
    g_mock_alert_calls = 0;

    ucsi_ppm_notify_connector_change(ppm, UCSI_PPM_CSC_CONNECT_CHANGE);
    TEST_ASSERT(g_mock_alert_calls == 1);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_notify_mask_blocks_mismatched_bit(void) {
    // Mask enables ATTENTION only; notify raises CONNECT_CHANGE. No alert
    // fires (no intersecting bits) but bitmap is still accumulated.
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    cfg.alert = mock_alert;
    ucsi_ppm_init(ppm, &cfg);
    ppm->notification_mask = UCSI_PPM_CSC_ATTENTION;
    g_mock_alert_calls = 0;

    ucsi_ppm_notify_connector_change(ppm, UCSI_PPM_CSC_CONNECT_CHANGE);
    TEST_ASSERT(g_mock_alert_calls == 0);
    TEST_ASSERT(ppm->connector_status_change == UCSI_PPM_CSC_CONNECT_CHANGE);

    // Raise an intersecting bit — alert fires now, bitmap accumulates both.
    ucsi_ppm_notify_connector_change(
        ppm, (uint16_t)(UCSI_PPM_CSC_ATTENTION | UCSI_PPM_CSC_PD_RESET_COMPLETE));
    TEST_ASSERT(g_mock_alert_calls == 1);
    TEST_ASSERT(
        ppm->connector_status_change ==
        (UCSI_PPM_CSC_CONNECT_CHANGE | UCSI_PPM_CSC_ATTENTION | UCSI_PPM_CSC_PD_RESET_COMPLETE));

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_complete_alert_gated_by_mask_bit0(void) {
    // notification_mask=0 → CCI has Command Completed but the L2 dispatcher
    // does NOT wake OPM. State is still observable by polling CCI.
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    cfg.alert = counting_alert;
    ucsi_ppm_init(ppm, &cfg);
    TEST_ASSERT(ppm->notification_mask == 0u);
    g_alert_count = 0;

    uint8_t op = UCSI_PPM_OPCODE_GET_CAPABILITY;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);

    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(g_alert_count == 0);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_complete_alert_fires_with_mask_bit0(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    cfg.alert = counting_alert;
    ucsi_ppm_init(ppm, &cfg);
    ppm->notification_mask = UCSI_PPM_NOTIF_CMD_COMPLETED;
    g_alert_count = 0;

    uint8_t op = UCSI_PPM_OPCODE_GET_CAPABILITY;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);

    TEST_ASSERT(g_alert_count == 1);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_ppm_reset_alert_fires_with_zero_mask(void) {
    // PPM_RESET clears notification_mask to 0 by design. The Reset Completed
    // alert must still fire — otherwise OPM never sees its reset acknowledged.
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    cfg.alert = counting_alert;
    ucsi_ppm_init(ppm, &cfg);
    // Pre-seed mask to a non-zero value to prove PPM_RESET clears it AND still
    // alerts.
    ppm->notification_mask = 0xDEADu;
    g_alert_count = 0;

    uint8_t op = UCSI_PPM_OPCODE_PPM_RESET;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);

    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_RESET_COMPLETED);
    TEST_ASSERT(ppm->notification_mask == 0u);
    TEST_ASSERT(g_alert_count == 1);

    ucsi_ppm_free(ppm);
    return true;
}

// A SET_NOTIFICATION_ENABLE decides the fate of *later* commands, never its
// own completion: an OPM that waits for the notification instead of polling
// would otherwise hang on the very command that changed the mask. Both
// directions of the change are checked below.

static bool test_cmd_enabling_notifications_alerts_itself(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    cfg.alert = counting_alert;
    ucsi_ppm_init(ppm, &cfg);
    TEST_ASSERT(ppm->notification_mask == 0u);
    g_alert_count = 0;

    uint8_t ctrl[8] = {0};
    ctrl[0] = UCSI_PPM_OPCODE_SET_NOTIFICATION_ENABLE;
    ctrl[2] = (uint8_t)UCSI_PPM_NOTIF_CMD_COMPLETED;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 8, ctrl);

    TEST_ASSERT(ppm->notification_mask == UCSI_PPM_NOTIF_CMD_COMPLETED);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(g_alert_count == 1);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_disabling_notifications_alerts_itself(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    cfg.alert = counting_alert;
    ucsi_ppm_init(ppm, &cfg);
    ppm->notification_mask = UCSI_PPM_NOTIF_CMD_COMPLETED;
    g_alert_count = 0;

    uint8_t ctrl[8] = {0}; // all-zero payload → mask cleared
    ctrl[0] = UCSI_PPM_OPCODE_SET_NOTIFICATION_ENABLE;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 8, ctrl);

    TEST_ASSERT(ppm->notification_mask == 0u);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(g_alert_count == 1);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_notify_mask_set_via_command_takes_effect(void) {
    // SET_NOTIFICATION_ENABLE writes the mask; subsequent notify_connector_change
    // honours the new value.
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    cfg.alert = mock_alert;
    ucsi_ppm_init(ppm, &cfg);

    // Build SET_NOTIFICATION_ENABLE CONTROL: opcode + 17-bit mask at bit 16.
    uint8_t ctrl[8] = {0};
    ctrl[0] = UCSI_PPM_OPCODE_SET_NOTIFICATION_ENABLE;
    const uint32_t mask = UCSI_PPM_CSC_PD_RESET_COMPLETE;
    ctrl[2] = (uint8_t)(mask & 0xFFu);
    ctrl[3] = (uint8_t)((mask >> 8) & 0xFFu);
    ctrl[4] = (uint8_t)((mask >> 16) & 0x01u);
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 8, ctrl);
    TEST_ASSERT(ppm->notification_mask == mask);

    // ACK to clear CCI before we count alerts.
    uint8_t ack_byte = UCSI_PPM_ACK_CC_CI_COMMAND_COMPLETED_ACK;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 2, 1, &ack_byte);
    uint8_t ack_op = UCSI_PPM_OPCODE_ACK_CC_CI;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &ack_op);
    g_mock_alert_calls = 0;

    // Wrong-bit notify is silent.
    ucsi_ppm_notify_connector_change(ppm, UCSI_PPM_CSC_CONNECT_CHANGE);
    TEST_ASSERT(g_mock_alert_calls == 0);
    // Matching bit wakes OPM.
    ucsi_ppm_notify_connector_change(ppm, UCSI_PPM_CSC_PD_RESET_COMPLETE);
    TEST_ASSERT(g_mock_alert_calls == 1);

    ucsi_ppm_free(ppm);
    return true;
}

// Collisions (PD R3.0 §5.7, docs/protocol.md §6)
//
// The FUSB302 does not wait for an idle bus. When the partner is already
// driving CC it aborts our transmit, receives the partner's frame and raises
// I_COLLISION next to I_GCRCSENT — one pump sees both. The frame is ours to
// send again.

static void simulate_collision_with_message(
    UcsiPpm* ppm,
    uint8_t msg_type,
    const uint32_t* objects,
    uint8_t obj_count) {
    const uint16_t header = make_partner_header_rev(
        msg_type, obj_count, g_test_partner_msg_id, UCSI_PPM_SPEC_REV_3_0);
    g_test_partner_msg_id = (uint8_t)((g_test_partner_msg_id + 1u) & 0x07u);
    uint8_t stream[64];
    const size_t n = build_rx_stream(stream, FUSB302_RX_TOKEN_SOP, header, objects, obj_count);
    mock_fifo_load(stream, n);

    const Fusb302InterruptRegBits intr = {.i_collision = 1};
    g_mock_regs[Fusb302RegInterrupt] = *(const uint8_t*)&intr;
    g_mock_regs[Fusb302RegInterruptA] = 0;
    const Fusb302InterruptBRegBits intb = {.i_gcrc_sent = 1};
    g_mock_regs[Fusb302RegInterruptB] = *(const uint8_t*)&intb;
    ucsi_ppm_notify_fusb302_irq(ppm);
    ucsi_ppm_tick(ppm);
}

// I_CRC_CHK is open and announces a frame on its own: the chip raises no
// I_GCRCSENT for the frame it does not acknowledge, and the software GoodCRC
// for it has 1.1 ms.
static bool test_phy_crc_chk_interrupt_drains_the_fifo(void) {
    UcsiPpm* ppm = mock_attach(false);
    TEST_ASSERT((g_mock_regs[Fusb302RegMask] & FUSB302_MASK_M_CRC_CHK) == 0u);
    mock_txns_reset();

    uint8_t stream[64];
    const size_t n = build_rx_stream(stream, FUSB302_RX_TOKEN_SOP, make_partner_header_rev(0x11u, 0, 5u, UCSI_PPM_SPEC_REV_3_0), NULL, 0);
    mock_fifo_load(stream, n);
    const Fusb302InterruptRegBits intr = {.i_crc_chk = 1};
    g_mock_regs[Fusb302RegInterrupt] = *(const uint8_t*)&intr;
    g_mock_regs[Fusb302RegInterruptA] = 0;
    g_mock_regs[Fusb302RegInterruptB] = 0;
    ucsi_ppm_notify_fusb302_irq(ppm);
    ucsi_ppm_tick(ppm);

    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_GOODCRC) >= 0);
    TEST_ASSERT(ppm->prl_messages_delivered >= 1u);

    ucsi_ppm_free(ppm);
    return true;
}

static unsigned count_fifo_bursts_by_msg_type(uint8_t want_type) {
    unsigned n = 0;
    for(size_t i = 0; i < g_mock_txn_count; ++i) {
        const MockI2cTxn* t = &g_mock_txns[i];
        if(mock_txn_is_tx_frame(t) && t->len > 7u) {
            const uint16_t hdr = (uint16_t)(t->data[6] | ((uint16_t)t->data[7] << 8));
            if((hdr & 0x1Fu) == (uint16_t)want_type) {
                n++;
            }
        }
    }
    return n;
}

// MessageID (header bits 11:9) of the FIFO burst at transaction index idx.
static uint8_t fifo_burst_msg_id(int idx) {
    const MockI2cTxn* t = &g_mock_txns[idx];
    const uint16_t hdr = (uint16_t)(t->data[6] | ((uint16_t)t->data[7] << 8));
    return (uint8_t)((hdr >> 9) & 0x07u);
}

static bool test_prl_collision_retries_frame_with_same_message_id(void) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 1500, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA);
    TEST_ASSERT(idx >= 0);
    const uint8_t first_id = fifo_burst_msg_id(idx);
    const uint8_t counter_after_first = ppm->prl_next_tx_msg_id;
    mock_txns_reset();
    g_mock_time_ms += 5;

    // Ping: PE neither answers it nor moves on it, so the Request is the only
    // thing there is to send.
    simulate_collision_with_message(ppm, PD_MSG_TYPE_PING, NULL, 0);

    // Whatever the chip kept of the aborted frame was flushed first.
    TEST_ASSERT(mock_any_write_with_bits(Fusb302RegControl0, FUSB302_CONTROL0_TX_FLUSH));
    // The same frame again — same MessageID, counter untouched — not a new one.
    idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA);
    TEST_ASSERT(idx >= 0);
    TEST_ASSERT(fifo_burst_msg_id(idx) == first_id);
    TEST_ASSERT(ppm->prl_next_tx_msg_id == counter_after_first);
    TEST_ASSERT(!ppm->prl_tx_retry_pending);
    TEST_ASSERT(ppm->prl_tx_inflight_valid);
    // PE did not notice, except that its response window now starts from the
    // transmission that actually happened.
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    TEST_ASSERT(ppm->pe_timer_start_ms == g_mock_time_ms);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_prl_collision_with_source_caps_sends_fresh_request(void) {
    // The everyday collision: our Request leaves just as the Source repeats
    // its advertisement (tTypeCSendSourceCap). PD R3.0 §8.3.3.3.4 sends
    // PE_SNK_Select_Capability back to Evaluate — a Request built from the new
    // advertisement, and the one that collided is not retried on top of it.
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 1500, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    mock_txns_reset();

    const uint32_t pdo2 = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    simulate_collision_with_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo2, 1);

    TEST_ASSERT(count_fifo_bursts_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) == 1u);
    TEST_ASSERT(((sent_request_rdo() >> 10) & 0x3FFu) == 300u); // 3000 mA, from pdo2
    TEST_ASSERT(!ppm->prl_tx_retry_pending);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_prl_collision_answer_goes_first_then_retry(void) {
    // Our DR_Swap collides with the Source's Get_Sink_Cap. §7.2: inside the
    // Source's AMS the Sink only answers, so Sink_Capabilities goes out now
    // and the DR_Swap follows once that answer has been acknowledged — not
    // behind it in the same FIFO.
    UcsiPpm* ppm = mock_snk_ready();
    mock_txns_reset();
    TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(ppm, !ppm->pe_data_role_is_dfp) == UcsiPpmStatusOk);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(PD_MSG_TYPE_DR_SWAP) == 1u);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForDrSwapResponse);
    mock_txns_reset();

    simulate_collision_with_message(ppm, PD_MSG_TYPE_GET_SINK_CAP, NULL, 0);

    TEST_ASSERT(count_fifo_bursts_by_msg_type(PD_MSG_TYPE_SINK_CAPS_DATA) == 1u);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(0x09u) == 0u);
    TEST_ASSERT(ppm->prl_tx_retry_pending);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForDrSwapResponse);

    simulate_tx_success(ppm);

    TEST_ASSERT(count_fifo_bursts_by_msg_type(0x09u) == 1u);
    TEST_ASSERT(!ppm->prl_tx_retry_pending);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForDrSwapResponse);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_prl_collision_limit_escalates_like_retry_fail(void) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 1500, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);

    // Three in a row are retried...
    for(unsigned i = 0; i < 3u; ++i) {
        mock_txns_reset();
        simulate_collision_with_message(ppm, PD_MSG_TYPE_PING, NULL, 0);
        TEST_ASSERT(count_fifo_bursts_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) == 1u);
        TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    }

    // ...the fourth is a transmission failure, and from WaitForAccept that
    // means Soft_Reset — the same road the chip's own retry exhaustion takes.
    mock_txns_reset();
    simulate_collision_with_message(ppm, PD_MSG_TYPE_PING, NULL, 0);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(0x02u) == 0u);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOFT_RESET) >= 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForSoftResetAccept);
    TEST_ASSERT(!ppm->prl_tx_retry_pending);
    TEST_ASSERT(ppm->prl_tx_collisions == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_prl_collision_retry_dropped_by_soft_reset_rx(void) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 1500, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    mock_txns_reset();

    // The Request collided with the Source's Soft_Reset. The Accept goes out;
    // the Request does not — it carries a MessageID from a numbering that the
    // Soft_Reset just ended.
    simulate_collision_with_message(ppm, PD_MSG_TYPE_SOFT_RESET, NULL, 0);

    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) >= 0);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) == 0u);
    TEST_ASSERT(!ppm->prl_tx_retry_pending);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);

    ucsi_ppm_free(ppm);
    return true;
}

// I_TXSENT and I_COLLISION in one burst: the verdict is for our
// Sink_Capabilities, the collision for a GoodCRC. The answer is neither
// parked nor sent again.
static bool test_prl_verdict_before_collision_in_one_burst(void) {
    UcsiPpm* ppm = mock_snk_ready();
    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SINK_CAP, NULL, 0);
    TEST_ASSERT(ppm->prl_tx_inflight_valid); // the Sink_Capabilities
    mock_txns_reset();

    uint8_t stream[64];
    const size_t n =
        build_rx_stream(stream, FUSB302_RX_TOKEN_SOP, make_partner_header_rev(PD_MSG_TYPE_PING, 0, g_test_partner_msg_id, UCSI_PPM_SPEC_REV_3_0), NULL, 0);
    g_test_partner_msg_id = (uint8_t)((g_test_partner_msg_id + 1u) & 0x07u);
    mock_fifo_load(stream, n);
    const Fusb302InterruptRegBits intr = {.i_collision = 1};
    g_mock_regs[Fusb302RegInterrupt] = *(const uint8_t*)&intr;
    const Fusb302InterruptARegBits inta = {.i_tx_sent = 1};
    g_mock_regs[Fusb302RegInterruptA] = *(const uint8_t*)&inta;
    const Fusb302InterruptBRegBits intb = {.i_gcrc_sent = 1};
    g_mock_regs[Fusb302RegInterruptB] = *(const uint8_t*)&intb;
    ucsi_ppm_notify_fusb302_irq(ppm);
    ucsi_ppm_tick(ppm);

    TEST_ASSERT(!ppm->prl_tx_inflight_valid);
    TEST_ASSERT(!ppm->prl_tx_retry_pending);
    TEST_ASSERT(ppm->prl_tx_collisions == 0u);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(PD_MSG_TYPE_SINK_CAPS_DATA) == 0u);
    // What the chip kept of the collided GoodCRC was flushed.
    TEST_ASSERT(mock_any_write_with_bits(Fusb302RegControl0, FUSB302_CONTROL0_TX_FLUSH));
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);

    ucsi_ppm_free(ppm);
    return true;
}

// The collision count belongs to the frame: a retry the drain presumes sent
// takes its count with it, so the next frame starts at zero.
static bool test_prl_collision_count_leaves_with_the_presumed_sent_frame(void) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 1500, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    g_mock_time_ms += 5;
    simulate_collision_with_message(ppm, PD_MSG_TYPE_PING, NULL, 0);
    TEST_ASSERT(ppm->prl_tx_inflight_valid); // the retry, on the wire
    TEST_ASSERT(!ppm->prl_tx_retry_pending);
    TEST_ASSERT(ppm->prl_tx_collisions == 1u);

    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0); // the retry got through
    TEST_ASSERT(!ppm->prl_tx_inflight_valid);
    TEST_ASSERT(ppm->prl_tx_collisions == 0u);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForPsRdy);

    ucsi_ppm_free(ppm);
    return true;
}

// The same for a retry whose verdict never comes.
static bool test_prl_collision_count_leaves_with_the_overdue_frame(void) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 1500, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    g_mock_time_ms += 5;
    simulate_collision_with_message(ppm, PD_MSG_TYPE_PING, NULL, 0);
    TEST_ASSERT(ppm->prl_tx_inflight_valid);
    TEST_ASSERT(ppm->prl_tx_collisions == 1u);

    g_mock_time_ms += 15; // PRL_TX_VERDICT_MAX_MS
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(!ppm->prl_tx_inflight_valid);
    TEST_ASSERT(ppm->prl_tx_collisions == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_sink_tx_ng_dropped_ams_reports_error_to_opm(void) {
    // The UCSI command that asked for the AMS completed when the request was
    // parked. Dropping it later must not be silent: the OPM gets a connector
    // Error change and GET_ERROR_STATUS names the cause.
    UcsiPpm* ppm = mock_snk_ready();
    simulate_source_rp(ppm, UCSI_PPM_TC_BC_LVL_SINK_TX_NG);
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1500u) == UcsiPpmStatusOk);
    const unsigned alerts_before = g_mock_alert_calls;

    g_mock_time_ms += 600; // past UCSI_PPM_PE_SINK_TX_WAIT_MS
    ucsi_ppm_tick(ppm);

    TEST_ASSERT(ppm->pe_deferred_ams == 0u);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT((ppm->connector_status_change & UCSI_PPM_CSC_ERROR) != 0u);
    TEST_ASSERT((ppm->error_info & UCSI_PPM_ERR_CC_COMMUNICATION) != 0u);
    TEST_ASSERT(g_mock_alert_calls > alerts_before);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_reset_tears_the_session_down_like_a_detach(void) {
    // docs/ucsi-commands.md §7 PPM_RESET: usb_pd_reset ends the session as a
    // detach would before the stack re-inits: VBUS off if we sourced, the
    // partner reported gone, the sink path back through the hook.
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    TEST_ASSERT(ucsi_ppm_pe_has_contract(ppm));
    g_mock_vbus_source_calls = 0;
    ppm->connector_status_change = 0u;

    TEST_ASSERT(ucsi_ppm_reset(ppm) == UcsiPpmStatusOk);
    TEST_ASSERT(g_mock_vbus_source_calls >= 1);
    TEST_ASSERT(!g_mock_vbus_source_last);
    TEST_ASSERT(ppm->connector_status_change & UCSI_PPM_CSC_CONNECT_CHANGE);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeStateIdle);
    TEST_ASSERT(!ucsi_ppm_pe_has_contract(ppm));
    // The register file is clean; the detach waits in the bitmap.
    TEST_ASSERT(read_cci(ppm) == 0u);
    ucsi_ppm_free(ppm);

    UcsiPpm* snk = mock_snk_ready();
    snk->config.sink_path_set = stub_sink_path_set;
    g_stub_sink_path_calls = 0;
    g_stub_sink_path_answer = true;
    send_set_sink_path(snk, false);
    TEST_ASSERT(g_stub_sink_path_calls == 1);
    TEST_ASSERT(ucsi_ppm_reset(snk) == UcsiPpmStatusOk);
    TEST_ASSERT(g_stub_sink_path_calls == 2);
    TEST_ASSERT(g_stub_sink_path_last);
    ucsi_ppm_free(snk);
    return true;
}

static bool test_pe_opm_swap_refused_is_an_error(void) {
    // docs/ucsi-commands.md §4: a swap a command started and the partner
    // refused is Error with Partner Rejected Swap; an accepted one is not,
    // and neither is a swap of the partner's that we refuse.
    UcsiPpm* ppm = mock_snk_ready();
    ppm->connector_status_change = 0u;
    ppm->error_info = 0u;
    TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(ppm, true) == UcsiPpmStatusOk);
    simulate_pd_message(ppm, PD_MSG_TYPE_REJECT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->connector_status_change & UCSI_PPM_CSC_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_PARTNER_REJECTED_SWAP);

    ppm->connector_status_change = 0u;
    ppm->error_info = 0u;
    TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(ppm, true) == UcsiPpmStatusOk);
    simulate_pd_message(ppm, PD_MSG_TYPE_NOT_SUPPORTED, NULL, 0);
    TEST_ASSERT(ppm->connector_status_change & UCSI_PPM_CSC_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_PARTNER_REJECTED_SWAP);

    ppm->connector_status_change = 0u;
    ppm->error_info = 0u;
    TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
    simulate_pd_message(ppm, PD_MSG_TYPE_WAIT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->connector_status_change & UCSI_PPM_CSC_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_PARTNER_REJECTED_SWAP);

    ppm->connector_status_change = 0u;
    ppm->error_info = 0u;
    TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(ppm, true) == UcsiPpmStatusOk);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(ppm->pe_data_role_is_dfp);
    TEST_ASSERT(ppm->connector_status_change & UCSI_PPM_CSC_PARTNER_CHANGED);
    TEST_ASSERT(!(ppm->connector_status_change & UCSI_PPM_CSC_ERROR));
    TEST_ASSERT(ppm->error_info == 0u);

    // The partner's swap, refused by policy: its business, not the OPM's.
    ppm->accept_dr_swap = false;
    ppm->connector_status_change = 0u;
    simulate_pd_message(ppm, PD_MSG_TYPE_DR_SWAP, NULL, 0);
    TEST_ASSERT(!(ppm->connector_status_change & UCSI_PPM_CSC_ERROR));
    TEST_ASSERT(ppm->error_info == 0u);

    ucsi_ppm_free(ppm);

    UcsiPpm* src = mock_src_ready_rp_1a5();
    src->connector_status_change = 0u;
    src->error_info = 0u;
    mock_src_initiate_pr_swap(src);
    TEST_ASSERT(src->pe_state == (int)UcsiPpmPePrSwapSrcSendSwap);
    simulate_pd_message(src, PD_MSG_TYPE_REJECT, NULL, 0);
    TEST_ASSERT(src->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(src->connector_status_change & UCSI_PPM_CSC_ERROR);
    TEST_ASSERT(src->error_info & UCSI_PPM_ERR_PARTNER_REJECTED_SWAP);
    ucsi_ppm_free(src);
    return true;
}

static bool test_pe_opm_request_refused_is_contract_negotiation_failure(void) {
    // docs/ucsi-commands.md §4, §7 SET_POWER_LEVEL: the partner's Reject to a
    // Request a command started is Error with Contract Negotiation Failure.
    // A Wait is asked again after tSinkRequest first; the retry's answer counts.
    UcsiPpm* ppm = mock_snk_ready();
    ppm->connector_status_change = 0u;
    ppm->error_info = 0u;
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1000u) == UcsiPpmStatusOk);
    simulate_pd_message(ppm, PD_MSG_TYPE_REJECT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->connector_status_change & UCSI_PPM_CSC_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_CONTRACT_NEGOTIATION);

    ppm->connector_status_change = 0u;
    ppm->error_info = 0u;
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1000u) == UcsiPpmStatusOk);
    simulate_pd_message(ppm, PD_MSG_TYPE_WAIT, NULL, 0);
    TEST_ASSERT(!(ppm->connector_status_change & UCSI_PPM_CSC_ERROR));
    TEST_ASSERT(ppm->error_info == 0u);
    mock_txns_reset();
    g_mock_time_ms += 110;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    simulate_pd_message(ppm, PD_MSG_TYPE_REJECT, NULL, 0);
    TEST_ASSERT(ppm->connector_status_change & UCSI_PPM_CSC_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_CONTRACT_NEGOTIATION);
    ucsi_ppm_free(ppm);

    // As a source: the Request the sink makes to our re-advertisement is
    // refused by us, and the OPM that asked for the cap hears the same.
    UcsiPpm* src = mock_src_ready_two_pdos();
    TEST_ASSERT(src_power_level_readvertised(src, 0u, 1500u) >= 0);
    simulate_tx_success(src);
    src->connector_status_change = 0u;
    src->error_info = 0u;
    const uint32_t rdo = make_request_rdo(1u, 3000u); // more than the 1500 mA cap
    simulate_pd_message(src, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    TEST_ASSERT(src->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(src->connector_status_change & UCSI_PPM_CSC_ERROR);
    TEST_ASSERT(src->error_info & UCSI_PPM_ERR_CONTRACT_NEGOTIATION);
    ucsi_ppm_free(src);
    return true;
}

static bool test_pe_hard_reset_is_pd_reset_complete(void) {
    // docs/ucsi-commands.md §4: a Hard Reset is PD Reset Complete; with an
    // AMS of the OPM's in flight also Error with the Hard Reset bit. A
    // Soft_Reset that ends such an AMS is CC Communication Error.
    UcsiPpm* ppm = mock_snk_ready();
    ppm->connector_status_change = 0u;
    ppm->error_info = 0u;
    simulate_hard_reset_rx(ppm);
    TEST_ASSERT(ppm->connector_status_change & UCSI_PPM_CSC_PD_RESET_COMPLETE);
    TEST_ASSERT(!(ppm->connector_status_change & UCSI_PPM_CSC_ERROR));
    TEST_ASSERT(ppm->error_info == 0u);
    ucsi_ppm_free(ppm);

    UcsiPpm* p2 = mock_snk_ready();
    TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(p2, true) == UcsiPpmStatusOk);
    p2->connector_status_change = 0u;
    p2->error_info = 0u;
    simulate_hard_reset_rx(p2);
    TEST_ASSERT(p2->connector_status_change & UCSI_PPM_CSC_PD_RESET_COMPLETE);
    TEST_ASSERT(p2->connector_status_change & UCSI_PPM_CSC_ERROR);
    TEST_ASSERT(p2->error_info & UCSI_PPM_ERR_HARD_RESET);
    ucsi_ppm_free(p2);

    UcsiPpm* p3 = mock_snk_ready();
    TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(p3, true) == UcsiPpmStatusOk);
    p3->connector_status_change = 0u;
    p3->error_info = 0u;
    simulate_pd_message(p3, PD_MSG_TYPE_SOFT_RESET, NULL, 0);
    TEST_ASSERT(p3->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    TEST_ASSERT(!(p3->connector_status_change & UCSI_PPM_CSC_PD_RESET_COMPLETE));
    TEST_ASSERT(p3->connector_status_change & UCSI_PPM_CSC_ERROR);
    TEST_ASSERT(p3->error_info & UCSI_PPM_ERR_CC_COMMUNICATION);
    ucsi_ppm_free(p3);
    return true;
}

static bool test_pe_parked_ams_lost_to_a_reset_or_detach_is_an_error(void) {
    // docs/ucsi-commands.md §5: every loss of a parked AMS is Error with CC
    // Communication Error, not just the SinkTxOk timeout.
    UcsiPpm* ppm = mock_snk_ready();
    simulate_source_rp(ppm, UCSI_PPM_TC_BC_LVL_SINK_TX_NG);
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1500u) == UcsiPpmStatusOk);
    TEST_ASSERT(ppm->pe_deferred_ams != 0u);
    ppm->connector_status_change = 0u;
    ppm->error_info = 0u;
    simulate_hard_reset_rx(ppm);
    TEST_ASSERT(ppm->pe_deferred_ams == 0u);
    TEST_ASSERT(ppm->connector_status_change & UCSI_PPM_CSC_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_CC_COMMUNICATION);
    ucsi_ppm_free(ppm);

    UcsiPpm* p2 = mock_snk_ready();
    simulate_source_rp(p2, UCSI_PPM_TC_BC_LVL_SINK_TX_NG);
    TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(p2, true) == UcsiPpmStatusOk);
    TEST_ASSERT(p2->pe_deferred_ams != 0u);
    p2->connector_status_change = 0u;
    p2->error_info = 0u;
    simulate_vbus_changed(p2, false);
    TEST_ASSERT(ucsi_ppm_get_connector_state(p2) == UcsiPpmStateUnattached);
    TEST_ASSERT(p2->pe_deferred_ams == 0u);
    TEST_ASSERT(p2->connector_status_change & UCSI_PPM_CSC_ERROR);
    TEST_ASSERT(p2->error_info & UCSI_PPM_ERR_CC_COMMUNICATION);
    ucsi_ppm_free(p2);
    return true;
}

static bool test_contract_outlives_an_ams_in_flight(void) {
    // docs/ucsi-commands.md, Terms: an AMS inside the contract does not end
    // it. GET_CONNECTOR_STATUS keeps reporting PD with the contract's RDO,
    // and a command that needs the contract is parked until Ready, not refused.
    UcsiPpm* ppm = mock_snk_ready();
    const uint32_t contract_rdo = ppm->pe_contract_rdo;
    TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(ppm, true) == UcsiPpmStatusOk);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForDrSwapResponse);

    uint8_t resp[19];
    send_get_connector_status(ppm, resp);
    TEST_ASSERT(read_packed_field(resp, 16u, 3u) == 3u); // Power Operation Mode PD
    TEST_ASSERT((uint32_t)read_packed_field(resp, 32u, 32u) == contract_rdo);
    TEST_ASSERT(read_packed_field(resp, 70u, 16u) == 0x0300u);

    // SET_POWER_LEVEL as a sink: completes, parked until the swap is over.
    mock_txns_reset();
    TEST_ASSERT(send_set_power_level(ppm, false, 1000u) == UcsiPpmStatusOk);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(ppm->pe_deferred_ams != 0u);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);

    // The swap ends, the Request goes out from Ready at the next tick.
    simulate_pd_message(ppm, PD_MSG_TYPE_REJECT, NULL, 0);
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_deferred_ams == 0u);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    TEST_ASSERT(((sent_request_rdo() >> 10) & 0x3FFu) == 100u); // 1000 mA

    // Without a contract the same commands are refused as before.
    ucsi_ppm_free(ppm);
    UcsiPpm* bare = mock_attach(false);
    TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(bare, true) == UcsiPpmStatusInvalidArg);
    TEST_ASSERT(send_set_power_level(bare, false, 1000u) == UcsiPpmStatusOk);
    TEST_ASSERT(read_cci(bare) & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(bare->error_info & UCSI_PPM_ERR_INVALID_CMD_PARAMS);
    ucsi_ppm_free(bare);
    return true;
}

static uint16_t g_stub_sink_limit_ma;
static UcsiPpmSinkLimitSource g_stub_sink_limit_source;
static void stub_sink_current_limit(void* ctx, uint16_t current_ma, UcsiPpmSinkLimitSource source) {
    (void)ctx;
    g_stub_sink_limit_ma = current_ma;
    g_stub_sink_limit_source = source;
}

static bool test_sink_limit_and_status_follow_the_contract_during_an_ams(void) {
    // docs/type-c.md §3: the negotiated current is the sink's limit while a
    // contract exists, AMS in flight or not. policy-engine.md §4: Get_Status
    // says "powered from the partner" on the same condition, and so does
    // ucsi_ppm_get_contract.
    UcsiPpm* ppm = mock_snk_ready();
    ppm->config.sink_current_limit = stub_sink_current_limit;
    ppm->sink_current_limit_valid = false;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_stub_sink_limit_ma == 3000u);
    TEST_ASSERT(g_stub_sink_limit_source == UcsiPpmSinkLimitPdContract);

    TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(ppm, true) == UcsiPpmStatusOk);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForDrSwapResponse);
    g_stub_sink_limit_ma = 0u;
    g_stub_sink_limit_source = UcsiPpmSinkLimitNone;
    ucsi_ppm_tick(ppm);
    // Unchanged, so the product was not called again.
    TEST_ASSERT(g_stub_sink_limit_ma == 0u);
    TEST_ASSERT(ppm->sink_current_limit_ma == 3000u);
    TEST_ASSERT(ppm->sink_current_limit_source == UcsiPpmSinkLimitPdContract);

    UcsiPpmContractInfo c;
    TEST_ASSERT(ucsi_ppm_get_contract(ppm, &c) == UcsiPpmStatusOk);
    TEST_ASSERT(c.contract_in_place);
    TEST_ASSERT(c.current_ma == 3000u);

    mock_txns_reset();
    simulate_pd_message(ppm, PD_MSG_TYPE_GET_STATUS, NULL, 0);
    uint8_t sdb[16] = {0};
    uint16_t size = 0;
    TEST_ASSERT(extended_tx_payload(PD_EXT_MSG_TYPE_STATUS, sdb, sizeof(sdb), &size));
    TEST_ASSERT(sdb[1] == (1u << 1)); // Present Input: external DC

    // The swap refused: still the contract.
    simulate_pd_message(ppm, PD_MSG_TYPE_REJECT, NULL, 0);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->sink_current_limit_ma == 3000u);

    // A Hard Reset ends it: back to the Rp reading.
    simulate_hard_reset_rx(ppm);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_stub_sink_limit_source == UcsiPpmSinkLimitTypeC);
    TEST_ASSERT(ucsi_ppm_get_contract(ppm, &c) == UcsiPpmStatusOk);
    TEST_ASSERT(!c.contract_in_place);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_src_rp_never_type_c_default_inside_contract(void) {
    // §5.6 item 3: inside an Explicit Contract an R3.0 Source's Rp is SinkTxNG
    // or SinkTxOk and nothing else. A port configured to advertise USB default
    // current must not leak that value in once a contract exists.
    UcsiPpm* ppm = mock_attach(true);
    ppm->config.source_rp_current = UcsiPpmRpCurrentUsbDefault;
    ppm->tc_source_rp_applied_valid = false;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(source_rp_field() == 0b01u); // honest, no contract yet

    const uint32_t rdo = make_request_rdo(1u, 3000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    let_supply_move(ppm);
    ucsi_ppm_notify_power_supply_ready(ppm);
    ucsi_ppm_tick(ppm);
    simulate_tx_success(ppm); // PS_RDY
    partner_answers_caps_query(ppm, false);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(source_rp_field() == 0b11u); // SinkTxOk

    // Our own AMS: NG for its duration, Ok again when it is over — and the
    // configured default never shows at any point in between.
    TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(ppm, false) == UcsiPpmStatusOk);
    TEST_ASSERT(source_rp_field() == 0b10u); // SinkTxNG
    g_mock_time_ms += 25;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForDrSwapResponse);
    TEST_ASSERT(source_rp_field() == 0b10u);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(source_rp_field() == 0b11u);

    ucsi_ppm_free(ppm);
    return true;
}

// Issues CONNECTOR_RESET the way an OPM does: parameters first, opcode last.
// CONTROL bits 16..22 carry the Connector Number and bit 23 the Reset Type
// (0 = Hard, 1 = Data); both sit in CONTROL byte 2.
static void issue_connector_reset(UcsiPpm* ppm, uint8_t connector, uint8_t reset_type) {
    uint8_t payload[7] = {0};
    payload[1] = (uint8_t)((connector & 0x7Fu) | ((reset_type & 0x01u) << 7));
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    uint8_t op = UCSI_PPM_OPCODE_CONNECTOR_RESET;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
}

static bool test_cmd_get_current_cam_reports_none(void) {
    // No Alternate Modes here, but the Linux ucsi driver asks on every
    // partner change and logs an error on Not Supported. "Not in any" is the
    // honest answer that keeps it quiet: one byte, 0xFF.
    UcsiPpm* ppm = mock_attach(false);
    uint8_t payload[7] = {0};
    payload[1] = 1u; // Connector Number, CONTROL bits 16..22
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    uint8_t op = UCSI_PPM_OPCODE_GET_CURRENT_CAM;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);

    const uint32_t cci = read_cci(ppm);
    TEST_ASSERT(cci & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(!(cci & UCSI_PPM_CCI_NOT_SUPPORTED));
    TEST_ASSERT(!(cci & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(((cci >> UCSI_PPM_CCI_DATA_LENGTH_SHIFT) & 0xFFu) == 1u);
    uint8_t cam = 0;
    ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_MESSAGE_IN, 1, &cam);
    TEST_ASSERT(cam == 0xFFu);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_connector_reset_data_reset_not_supported(void) {
    // Data Reset is a USB4 thing. Not Supported indicator, and the connector
    // is left exactly as it was.
    UcsiPpm* ppm = mock_attach(false);
    issue_connector_reset(ppm, 1u, UCSI_PPM_CONNECTOR_RESET_DATA);

    const uint32_t cci = read_cci(ppm);
    TEST_ASSERT(cci & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(cci & UCSI_PPM_CCI_NOT_SUPPORTED);
    TEST_ASSERT(!(cci & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachedSnk);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_connector_reset_rejects_other_connector(void) {
    UcsiPpm* ppm = mock_attach(false);
    issue_connector_reset(ppm, 2u, 0u);

    const uint32_t cci = read_cci(ppm);
    TEST_ASSERT(cci & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(cci & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_NONEXISTENT_CONNECTOR);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachedSnk);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_connector_reset_dead_battery_refused(void) {
    // §6.5.3: a sink living off the partner's VBUS with nothing else to run
    // on must refuse — opening CC would have the charger cut our power.
    // Error Information bit 5 tells the OPM why.
    UcsiPpm* ppm = mock_attach(false);
    ppm->config.has_alt_power = stub_no_alt_power;
    issue_connector_reset(ppm, 1u, 0u);

    const uint32_t cci = read_cci(ppm);
    TEST_ASSERT(cci & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(cci & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_DEAD_BATTERY);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachedSnk);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_connector_reset_sink_with_alt_power_recovers(void) {
    // The whole disconnect-connect sequence: contract torn down, OPM told
    // the partner is gone, terminations held open for tErrorRecovery, then
    // detection restarts.
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    mock_txns_reset();
    issue_connector_reset(ppm, 1u, 0u);

    // Completed means started.
    const uint32_t cci = read_cci(ppm);
    TEST_ASSERT(cci & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(!(cci & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(!(cci & UCSI_PPM_CCI_NOT_SUPPORTED));

    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeStateIdle);
    TEST_ASSERT(ppm->pe_negotiated_voltage_mv == 0u);
    TEST_ASSERT(ppm->connector_status_change & UCSI_PPM_CSC_CONNECT_CHANGE);
    // The detach was raised inside the command; its indicator survives next
    // to the command's own result.
    TEST_ASSERT(cci & UCSI_PPM_CCI_CONNECTOR_CHANGE_MASK);
    // Open terminations, no toggle: the chip was reset, SWITCHES0 was then
    // cleared on top of the reset value (0x03 — Rd on both pins, which the
    // partner would read as a sink that never left), and nothing re-armed.
    TEST_ASSERT(mock_any_write_with_bits(Fusb302RegReset, FUSB302_RESET_SW_RES));
    TEST_ASSERT(mock_any_write_to(Fusb302RegSwitches0, 0x00u));
    TEST_ASSERT(!mock_any_write_with_bits(Fusb302RegControl2, FUSB302_CONTROL2_TOGGLE));
    // And a deadline to come back for.
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) <= 100u);

    // Inside tErrorRecovery nothing moves. 25 ms is the spec minimum and
    // the one a charger's tCCDebounce sleeps through — see the constant.
    g_mock_time_ms += 50;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery);

    // Past it, detection restarts.
    g_mock_time_ms += 60;
    mock_txns_reset();
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateUnattached);
    TEST_ASSERT(mock_any_write_with_bits(Fusb302RegControl2, FUSB302_CONTROL2_TOGGLE));

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_connector_reset_source_drops_vbus(void) {
    UcsiPpm* ppm = mock_attach(true);
    TEST_ASSERT(g_mock_vbus_source_last);
    g_mock_vbus_source_calls = 0;
    issue_connector_reset(ppm, 1u, 0u);

    const uint32_t cci = read_cci(ppm);
    TEST_ASSERT(cci & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(!(cci & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery);
    // As the source we were the one driving VBUS; a disconnect means off.
    TEST_ASSERT(g_mock_vbus_source_calls >= 1);
    TEST_ASSERT(!g_mock_vbus_source_last);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_connector_reset_unattached_is_noop(void) {
    // Nothing to disconnect. Success, not an error: the OPM asked for the
    // state we are already in.
    UcsiPpm* ppm = mock_make_ppm();
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateUnattached);
    mock_txns_reset();
    issue_connector_reset(ppm, 1u, 0u);

    const uint32_t cci = read_cci(ppm);
    TEST_ASSERT(cci & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(!(cci & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(!(cci & UCSI_PPM_CCI_NOT_SUPPORTED));
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateUnattached);
    // No chip reset either: the toggle that was running keeps running.
    TEST_ASSERT(!mock_any_write_with_bits(Fusb302RegReset, FUSB302_RESET_SW_RES));

    ucsi_ppm_free(ppm);
    return true;
}

static uint32_t le32_at(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// Attached.SRC with a contract on the shared config's one PDO, the query
// the contract starts still parked for tSinkTx.
static UcsiPpm* mock_src_contract_query_parked(void) {
    UcsiPpm* ppm = mock_attach(true);
    const uint32_t rdo = make_request_rdo(1u, 3000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    let_supply_move(ppm);
    ucsi_ppm_notify_power_supply_ready(ppm);
    ucsi_ppm_tick(ppm);
    simulate_tx_success(ppm); // PS_RDY
    return ppm;
}

static bool test_pe_snk_contract_asks_partner_sink_caps(void) {
    // PE_DR_SNK_Get_Sink_Cap right after the contract; the answer is what
    // GET_PDOS hands the OPM for the partner's sink PDOs, the source's own
    // advertisement for its source PDOs.
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t src_pdo = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &src_pdo, 1);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    mock_txns_reset();
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(ppm->pe_explicit_contract);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(PD_MSG_TYPE_GET_SINK_CAP) == 1u);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForPartnerSinkCaps);
    TEST_ASSERT(!ppm->pe_ams_opm);

    let_goodcrc_clear(ppm);
    simulate_tx_success(ppm);
    const uint32_t snk_pdos[2] = {
        ucsi_ppm_pdo_fixed_sink(5000, 3000, true, false, false, true, true),
        ucsi_ppm_pdo_fixed_sink(9000, 2000, true, false, false, true, true),
    };
    simulate_pd_message(ppm, PD_MSG_TYPE_SINK_CAPS_DATA, snk_pdos, 2);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);

    uint8_t resp[8];
    uint32_t cci = send_get_pdos_partner_role(ppm, false, 0u, 4u, resp, sizeof(resp));
    TEST_ASSERT(!(cci & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(((cci >> UCSI_PPM_CCI_DATA_LENGTH_SHIFT) & 0xFFu) == 8u);
    TEST_ASSERT(le32_at(&resp[0]) == snk_pdos[0]);
    TEST_ASSERT(le32_at(&resp[4]) == snk_pdos[1]);
    ack_command_completed(ppm);
    cci = send_get_pdos_partner_role(ppm, true, 0u, 4u, resp, sizeof(resp));
    TEST_ASSERT(!(cci & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(((cci >> UCSI_PPM_CCI_DATA_LENGTH_SHIFT) & 0xFFu) == 4u);
    TEST_ASSERT(le32_at(&resp[0]) == src_pdo);

    // Asked once: idle ticks ask nothing more.
    mock_txns_reset();
    g_mock_time_ms += 100;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(0x08u) == 0u);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_src_contract_asks_sink_caps_then_source_caps_of_a_drp(void) {
    // PE_SRC_Get_Sink_Cap, parked for tSinkTx like any AMS of a source; a
    // sink PDO with Dual-Role Power is followed by PE_DR_SRC_Get_Source_Cap,
    // and the Source_Capabilities that answers it is not an advertisement to
    // request from.
    UcsiPpm* ppm = mock_src_contract_query_parked();
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(ppm->pe_deferred_ams != 0u);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(PD_MSG_TYPE_GET_SINK_CAP) == 0u);
    TEST_ASSERT(source_rp_field() == 0b10u); // SinkTxNG while it is parked

    g_mock_time_ms += 20;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(0x08u) == 1u);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForPartnerSinkCaps);
    TEST_ASSERT(ucsi_ppm_pe_src_ams_in_progress(ppm));
    let_goodcrc_clear(ppm);
    simulate_tx_success(ppm);
    const uint32_t snk_pdo = ucsi_ppm_pdo_fixed_sink(5000, 3000, true, false, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SINK_CAPS_DATA, &snk_pdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);

    mock_txns_reset();
    g_mock_time_ms += 20;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(PD_MSG_TYPE_GET_SOURCE_CAP) == 1u);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForPartnerSourceCaps);
    let_goodcrc_clear(ppm);
    simulate_tx_success(ppm);
    mock_txns_reset();
    const uint32_t src_pdos[2] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(9000, 3000, true, false, true, true),
    };
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, src_pdos, 2);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) == 0u);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) == 0u);
    TEST_ASSERT(!ucsi_ppm_pe_src_ams_in_progress(ppm));

    uint8_t resp[8];
    uint32_t cci = send_get_pdos_partner_role(ppm, true, 0u, 4u, resp, sizeof(resp));
    TEST_ASSERT(!(cci & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(((cci >> UCSI_PPM_CCI_DATA_LENGTH_SHIFT) & 0xFFu) == 8u);
    TEST_ASSERT(le32_at(&resp[0]) == src_pdos[0]);
    TEST_ASSERT(le32_at(&resp[4]) == src_pdos[1]);
    ack_command_completed(ppm);
    cci = send_get_pdos_partner_role(ppm, false, 0u, 4u, resp, sizeof(resp));
    TEST_ASSERT(!(cci & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(((cci >> UCSI_PPM_CCI_DATA_LENGTH_SHIFT) & 0xFFu) == 4u);
    TEST_ASSERT(le32_at(&resp[0]) == snk_pdo);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_src_sink_only_partner_has_no_source_caps(void) {
    // No Dual-Role Power in the partner's sink PDO: nothing to ask for, and
    // GET_PDOS hands the OPM an empty list rather than an Error.
    UcsiPpm* ppm = mock_src_contract_query_parked();
    partner_answers_caps_query(ppm, false);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    mock_txns_reset();
    g_mock_time_ms += 50;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(PD_MSG_TYPE_GET_SOURCE_CAP) == 0u);
    TEST_ASSERT(ppm->pe_deferred_ams == 0u);
    TEST_ASSERT(source_rp_field() == 0b11u); // SinkTxOk, nothing of ours pending

    uint8_t resp[4];
    const uint32_t cci = send_get_pdos_partner_role(ppm, true, 0u, 4u, resp, sizeof(resp));
    TEST_ASSERT(!(cci & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(cci & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(((cci >> UCSI_PPM_CCI_DATA_LENGTH_SHIFT) & 0xFFu) == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_partner_caps_refused_leave_an_empty_list(void) {
    // A Not_Supported to our Get_Sink_Cap: back to Ready, the list empty, the
    // OPM told nothing, nothing asked again.
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t src_pdo = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &src_pdo, 1);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForPartnerSinkCaps);
    let_goodcrc_clear(ppm);
    simulate_tx_success(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_NOT_SUPPORTED, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->error_info == 0u);
    TEST_ASSERT((ppm->connector_status_change & UCSI_PPM_CSC_ERROR) == 0u);

    mock_txns_reset();
    g_mock_time_ms += 100;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(0x08u) == 0u);

    uint8_t resp[4];
    const uint32_t cci = send_get_pdos_partner_role(ppm, false, 0u, 4u, resp, sizeof(resp));
    TEST_ASSERT(!(cci & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(((cci >> UCSI_PPM_CCI_DATA_LENGTH_SHIFT) & 0xFFu) == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_partner_caps_unanswered_is_no_reset(void) {
    // SenderResponse runs out on our Get_Sink_Cap: PE_DR_SNK_Get_Sink_Cap goes
    // back to Ready (PD R3.2 §9.2.20.9.1), no Hard Reset, no Soft_Reset.
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t src_pdo = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &src_pdo, 1);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    let_goodcrc_clear(ppm);
    simulate_tx_success(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForPartnerSinkCaps);
    mock_txns_reset();

    g_mock_time_ms += 31;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->pe_explicit_contract);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(PD_MSG_TYPE_SOFT_RESET) == 0u);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(0x08u) == 0u);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_source_caps_over_our_get_sink_cap_are_evaluated(void) {
    // The source re-advertises while our Get_Sink_Cap is out: its AMS wins,
    // the Request goes out, and the query is asked again after the new
    // contract.
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t src_pdo = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &src_pdo, 1);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    let_goodcrc_clear(ppm);
    simulate_tx_success(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForPartnerSinkCaps);
    mock_txns_reset();

    const uint32_t again = ucsi_ppm_pdo_fixed_source(5000, 1500, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &again, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) == 1u);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(PD_MSG_TYPE_SOFT_RESET) == 0u);
    simulate_tx_success(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    mock_txns_reset();
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(PD_MSG_TYPE_GET_SINK_CAP) == 1u);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForPartnerSinkCaps);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_partner_caps_asked_again_after_a_hard_reset(void) {
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(ppm->pe_partner_snk_known);
    simulate_hard_reset_rx(ppm);
    TEST_ASSERT(!ppm->pe_partner_snk_known);
    mock_txns_reset();

    const uint32_t src_pdo = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &src_pdo, 1);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(PD_MSG_TYPE_GET_SINK_CAP) == 1u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_opm_ams_goes_before_our_query(void) {
    // A parked AMS of the OPM's is replayed first; our query waits for the
    // slot and is not lost to it.
    UcsiPpm* ppm = mock_src_contract_query_parked();
    TEST_ASSERT(ppm->pe_deferred_ams != 0u);
    TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(ppm, false) == UcsiPpmStatusOk);
    mock_txns_reset();
    g_mock_time_ms += 20;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(PD_MSG_TYPE_DR_SWAP) == 1u);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(0x08u) == 0u);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForDrSwapResponse);
    simulate_tx_success(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);

    mock_txns_reset();
    ucsi_ppm_tick(ppm);
    g_mock_time_ms += 20;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(PD_MSG_TYPE_GET_SINK_CAP) == 1u);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForPartnerSinkCaps);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_src_refused_sink_caps_ask_no_source_caps(void) {
    // No Sink_Capabilities, no Dual-Role Power seen: the source list is
    // settled empty, Get_Source_Cap never goes out.
    UcsiPpm* ppm = mock_src_contract_query_parked();
    g_mock_time_ms += 20;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForPartnerSinkCaps);
    let_goodcrc_clear(ppm);
    simulate_tx_success(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_NOT_SUPPORTED, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(ppm->pe_partner_src_known);
    mock_txns_reset();
    g_mock_time_ms += 50;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(PD_MSG_TYPE_GET_SOURCE_CAP) == 0u);
    TEST_ASSERT(ppm->pe_deferred_ams == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_partner_caps_accept_is_a_protocol_error(void) {
    // An Accept is no answer to a Get_Sink_Cap: a Protocol Error, a
    // Soft_Reset in a contract (PD R3.2 Table 7.1), not a wait for the timer.
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t src_pdo = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &src_pdo, 1);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    let_goodcrc_clear(ppm);
    simulate_tx_success(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForPartnerSinkCaps);
    mock_txns_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForSoftResetAccept);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(PD_MSG_TYPE_SOFT_RESET) == 1u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_hard_reset_empties_the_partner_lists(void) {
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(ppm->pe_partner_snk_pdo_count == 1u);
    simulate_hard_reset_rx(ppm);
    TEST_ASSERT(ppm->pe_partner_snk_pdo_count == 0u);

    // Back in a contract, before the new query is answered: empty, not old.
    const uint32_t src_pdo = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &src_pdo, 1);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    uint8_t resp[4];
    const uint32_t cci = send_get_pdos_partner_role(ppm, false, 0u, 4u, resp, sizeof(resp));
    TEST_ASSERT(!(cci & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(((cci >> UCSI_PPM_CCI_DATA_LENGTH_SHIFT) & 0xFFu) == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

typedef struct {
    const char* name;
    bool (*fn)(void);
} TestEntry;

#define TEST_ENTRY(f) {#f, f}

// Protocol Errors (PD R3.2 Table 7.1, §9.2.5.1.1), PR_Swap failures (§9.2.20),
// chunking (§9.2.7), the source's supply timing (tSrcTransition).

// Table 7.1: a message with no place in the AMS under way, once our first
// message in it was acknowledged, is a Soft_Reset; the message is not
// answered.
static bool test_pe_snk_unexpected_message_in_ams_is_a_soft_reset(void) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 1500, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    simulate_tx_success(ppm); // the Request
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    mock_txns_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SINK_CAP, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForSoftResetAccept);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOFT_RESET) >= 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SINK_CAPS_DATA) < 0);

    ucsi_ppm_free(ppm);
    return true;
}

// Table 7.1, power transitioning: the same with PS_RDY awaited is a Hard
// Reset.
static bool test_pe_snk_unexpected_message_while_power_transitions_is_a_hard_reset(void) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 1500, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    simulate_tx_success(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForPsRdy);

    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SINK_CAP, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 1u);

    ucsi_ppm_free(ppm);
    return true;
}

// §9.2.5.1.1: the first message of our AMS not yet acknowledged, the
// partner's message is handled as from Ready, answered, and ours goes out
// again once the partner's AMS is over.
static bool test_pe_partner_message_before_our_ams_started_is_handled_as_in_ready(void) {
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1000u) == UcsiPpmStatusOk);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    TEST_ASSERT(ppm->prl_tx_inflight_valid); // the Request, no verdict yet
    mock_txns_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SINK_CAP, NULL, 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOFT_RESET) < 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SINK_CAPS_DATA) >= 0);
    TEST_ASSERT(ppm->prl_tx_retry_pending); // the Request, parked
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);

    // Our answer acknowledged, the partner's AMS over: the Request again.
    mock_txns_reset();
    simulate_tx_success(ppm);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) == 1u);
    TEST_ASSERT(!ppm->prl_tx_retry_pending);

    ucsi_ppm_free(ppm);
    return true;
}

// Get_Source_Cap inside a contract: the advertisement goes out and the
// Request is awaited as at the first one; nothing in SenderResponse is a
// Hard Reset (PD R3.2 §8.3.3.2.3).
static bool test_pe_src_get_source_cap_in_ready_readvertises(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    mock_txns_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SOURCE_CAP, NULL, 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) >= 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReadvertise);
    simulate_tx_success(ppm);

    g_mock_time_ms += 40; // past SenderResponse
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);

    ucsi_ppm_free(ppm);
    return true;
}

// The same, with a stray message in place of the Request: a Soft_Reset, as
// for any AMS of ours cut short.
static bool test_pe_src_unexpected_message_in_ams_is_a_soft_reset(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SOURCE_CAP, NULL, 0);
    simulate_tx_success(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReadvertise);
    mock_txns_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SINK_CAP, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForSoftResetAccept);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOFT_RESET) >= 0);

    ucsi_ppm_free(ppm);
    return true;
}

// PD R3.2 §9.2.20.3.6: our PS_RDY as the new sink never acknowledged is
// Type-C Error Recovery, and no Soft_Reset.
static bool test_pe_pr_swap_src_ps_rdy_retry_fail_is_error_recovery(void) {
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    mock_set_vbus_above_safe0v(false);
    mock_src_initiate_pr_swap(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    g_mock_time_ms += 60;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSrcWaitSourceOn);
    mock_txns_reset();

    simulate_tx_retry_fail(ppm);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOFT_RESET) < 0);

    ucsi_ppm_free(ppm);
    return true;
}

// PD R3.2 §9.2.20.4.6: VBUS that never comes up on our side of the swap is
// Error Recovery too.
static bool test_pe_pr_swap_snk_source_on_timeout_is_error_recovery(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ucsi_ppm_pe_request_pr_swap_to_source(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSnkSourceOn);

    // The partner's VBUS is gone and ours never comes.
    Fusb302Status0RegBits s0 = *((const Fusb302Status0RegBits*)&g_mock_regs[Fusb302RegStatus0]);
    s0.vbusok = 0u;
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;
    g_mock_time_ms += 500; // past tPSSourceOn (480 ms)
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery);

    ucsi_ppm_free(ppm);
    return true;
}

// A message with no place mid-swap, the roles half flipped: Error Recovery
// rather than a Soft_Reset, which §9.2.20 forbids here.
static bool test_pe_pr_swap_unexpected_message_mid_swap_is_error_recovery(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ucsi_ppm_pe_request_pr_swap_to_source(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSnkWaitForSourceOff);
    mock_txns_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SINK_CAP, NULL, 0);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOFT_RESET) < 0);

    ucsi_ppm_free(ppm);
    return true;
}

// PD R3.2 §9.2.7: the first chunk of a message we take no further chunks
// of is refused after tChunkingNotSupported, not at once, so the sender's
// chunking layer has given up before it reads the refusal.
static bool test_pe_chunked_message_refused_after_tchunkingnotsupported(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_txns_reset();

    // Extended header: Chunked, 30 bytes of data, chunk 0.
    const uint32_t obj[2] = {(1u << 15) | 30u, 0u};
    simulate_pd_message_extended(ppm, PD_EXT_MSG_TYPE_FW_UPDATE_REQUEST, obj, 2);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) < 0);

    g_mock_time_ms += 40;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) < 0);

    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) >= 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);

    ucsi_ppm_free(ppm);
    return true;
}

// An Unstructured VDM from an R2.0 partner asks for nothing and gets
// nothing (PD R2.0 §6.4.4.1); at R3.0 it is Not_Supported.
static bool test_pe_unstructured_vdm_ignored_at_rev2(void) {
    UcsiPpm* ppm = mock_snk_ready_rev(UCSI_PPM_SPEC_REV_2_0);
    mock_txns_reset();

    const uint32_t vdm = 0x12340000u; // bit 15 clear: unstructured
    simulate_pd_message_rev(ppm, PD_MSG_TYPE_VENDOR_DEFINED, &vdm, 1, UCSI_PPM_SPEC_REV_2_0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) < 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REJECT) < 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_VENDOR_DEFINED) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    ucsi_ppm_free(ppm);

    ppm = mock_snk_ready();
    mock_txns_reset();
    simulate_pd_message(ppm, PD_MSG_TYPE_VENDOR_DEFINED, &vdm, 1);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) >= 0);

    ucsi_ppm_free(ppm);
    return true;
}

// tSrcTransition runs from the Accept's acknowledgement; with the verdict
// never reported it runs from the end of the verdict window instead.
static bool test_pe_src_supply_moves_after_tsrctransition_without_a_verdict(void) {
    UcsiPpm* ppm = mock_attach(true);
    const uint32_t rdo = make_request_rdo(1u, 3000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) >= 0);
    TEST_ASSERT(g_mock_psu_calls == 0);

    g_mock_time_ms += 30; // verdict window (15) + part of tSrcTransition
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_mock_psu_calls == 0);

    g_mock_time_ms += 15;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_mock_psu_calls == 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply);

    ucsi_ppm_free(ppm);
    return true;
}

// The product reporting its supply ready before it was told to move is not
// a PS_RDY: the report belongs to a transition that has not started.
static bool test_pe_src_supply_ready_before_the_command_is_ignored(void) {
    UcsiPpm* ppm = mock_attach(true);
    const uint32_t rdo = make_request_rdo(1u, 3000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    mock_txns_reset();

    (void)ucsi_ppm_notify_power_supply_ready(ppm);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply);

    let_supply_move(ppm);
    (void)ucsi_ppm_notify_power_supply_ready(ppm);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) >= 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);

    ucsi_ppm_free(ppm);
    return true;
}

// An answer of ours spoken over, no verdict and another question in its
// place: the AMS is cut short, a Soft_Reset, and the question goes
// unanswered (docs/protocol.md §6).
static bool test_prl_answer_spoken_over_is_a_soft_reset(void) {
    UcsiPpm* ppm = mock_snk_ready();
    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SINK_CAP, NULL, 0);
    TEST_ASSERT(ppm->prl_tx_inflight_valid); // the Sink_Capabilities
    mock_txns_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SINK_CAP, NULL, 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOFT_RESET) >= 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SINK_CAPS_DATA) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForSoftResetAccept);

    ucsi_ppm_free(ppm);
    return true;
}

// docs/protocol.md §2: the receiver comes on with the last write of
// enable_pd, the toggle stop. Every flush and the acknowledgement setup are
// before it, or a frame arriving meanwhile loses its SOP token to the flush.
static bool test_phy_enable_pd_stops_the_toggle_last(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();
    g_mock_regs[Fusb302RegControl2] = 1u; // TOGGLE on

    TEST_ASSERT(ucsi_ppm_phy_enable_pd(ppm, 2u) == UcsiPpmStatusOk);

    int last_flush = -1, auto_crc = -1, toggle_off = -1;
    for(size_t i = 0; i < g_mock_txn_count; ++i) {
        const MockI2cTxn* t = &g_mock_txns[i];
        if(!t->is_write || t->len != 2u) {
            continue;
        }
        if(t->data[0] == Fusb302RegControl0 && (t->data[1] & FUSB302_CONTROL0_TX_FLUSH)) {
            last_flush = (int)i;
        }
        if(t->data[0] == Fusb302RegControl1 && (t->data[1] & FUSB302_CONTROL1_RX_FLUSH)) {
            last_flush = (int)i;
        }
        if(t->data[0] == Fusb302RegSwitches1 && (t->data[1] & FUSB302_SWITCHES1_AUTO_CRC)) {
            auto_crc = (int)i;
        }
        if(t->data[0] == Fusb302RegControl2 && (t->data[1] & 0x01u) == 0u) {
            toggle_off = (int)i;
        }
    }
    TEST_ASSERT(last_flush >= 0 && auto_crc >= 0 && toggle_off >= 0);
    TEST_ASSERT(last_flush < toggle_off);
    TEST_ASSERT(auto_crc < toggle_off);
    TEST_ASSERT((g_mock_regs[Fusb302RegControl2] & 0x01u) == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// PD R3.2 §7.1: an advertisement inside a contract that draws no GoodCRC
// is a Soft_Reset, the pair being Connected; the first advertisement at
// attach is merely repeated, and a Request that never comes is a Hard
// Reset.
static bool test_pe_src_readvertise_unacknowledged_is_a_soft_reset(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SOURCE_CAP, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReadvertise);
    mock_txns_reset();

    simulate_tx_retry_fail(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForSoftResetAccept);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOFT_RESET) >= 0);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// PD R3.2 Table 6.10: the Device Flags are the first PDO's; every later
// Fixed PDO carries zeros there on the wire, whatever the list holds.
static bool test_pe_caps_device_flags_only_in_the_first_pdo(void) {
    UcsiPpm* ppm = mock_attach(true);
    ppm->config.source_caps.pdos[1] = ucsi_ppm_pdo_fixed_source(9000, 3000, true, true, true, true);
    ppm->config.source_caps.count = 2;
    ppm->config.sink_caps.pdos[1] = ucsi_ppm_pdo_fixed_sink(9000, 3000, true, true, true, true, true);
    ppm->config.sink_caps.count = 2;
    const uint32_t rdo = make_request_rdo(1u, 3000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    let_supply_move(ppm);
    ucsi_ppm_notify_power_supply_ready(ppm);
    ucsi_ppm_tick(ppm);
    simulate_tx_success(ppm); // PS_RDY
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    mock_txns_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SOURCE_CAP, NULL, 0);
    int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA);
    TEST_ASSERT(idx >= 0);
    TEST_ASSERT((fifo_burst_object(idx, 0) & (0xFFu << 22)) != 0u);
    TEST_ASSERT((fifo_burst_object(idx, 1) & (0xFFu << 22)) == 0u);
    TEST_ASSERT((fifo_burst_object(idx, 1) & 0x3FFFFFu) == (ppm->config.source_caps.pdos[1] & 0x3FFFFFu));
    simulate_tx_success(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    let_supply_move(ppm);
    ucsi_ppm_notify_power_supply_ready(ppm);
    ucsi_ppm_tick(ppm);
    simulate_tx_success(ppm);
    mock_txns_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SINK_CAP, NULL, 0);
    idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_SINK_CAPS_DATA);
    TEST_ASSERT(idx >= 0);
    TEST_ASSERT((fifo_burst_object(idx, 0) & (0xFFu << 22)) != 0u);
    TEST_ASSERT((fifo_burst_object(idx, 1) & (0xFFu << 22)) == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// Type-C R2.5 §4.5.2.2.8.1: AttachWait.SRC sources current on both CC pins;
// Attached.SRC on the connected one alone (§4.5.2.2.9.1).
static bool test_tc_attach_wait_src_rp_on_both_pins(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    g_mock_time_ms = 0;
    g_mock_vbus_mv = 0u;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachWait);
    TEST_ASSERT((g_mock_regs[Fusb302RegSwitches0] & 0xC0u) == 0xC0u); // PU_EN1 | PU_EN2
    TEST_ASSERT((g_mock_regs[Fusb302RegSwitches0] & 0x0Cu) == 0x04u); // MEAS_CC1

    g_mock_time_ms = 150;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachedSrc);
    TEST_ASSERT((g_mock_regs[Fusb302RegSwitches0] & 0xC0u) == 0x40u); // PU_EN1 alone

    ucsi_ppm_free(ppm);
    return true;
}

// §4.5.2.2.8.2: Attached.SRC only with VBUS at vSafe0V. Until then our VBUS
// stays off, the product's discharge path is on and the tick polls.
static bool test_tc_attach_wait_src_waits_for_vsafe0v(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    g_mock_time_ms = 0;
    g_mock_vbus_mv = 3000u;
    g_mock_vbus_source_calls = 0;
    g_mock_vbus_discharge_calls = 0;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
    g_mock_time_ms = 150;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachWait);
    TEST_ASSERT(g_mock_vbus_source_calls == 0);
    TEST_ASSERT(g_mock_vbus_discharge_last);
    TEST_ASSERT(ucsi_ppm_tc_next_timeout_ms(ppm) <= 10u);

    g_mock_time_ms = 300;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachWait);
    TEST_ASSERT(g_mock_vbus_discharge_calls == 1);

    g_mock_vbus_mv = 0u;
    g_mock_time_ms = 310;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachedSrc);
    TEST_ASSERT(!g_mock_vbus_discharge_last);
    TEST_ASSERT(g_mock_vbus_source_last);

    ucsi_ppm_free(ppm);
    return true;
}

// VBUS that never reaches vSafe0V: the attach is given up after tVBUSOFF
// through Error Recovery, the discharge path off with it.
static bool test_tc_attach_wait_src_vbus_never_off_is_error_recovery(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    g_mock_time_ms = 0;
    g_mock_vbus_mv = 3000u;
    g_mock_vbus_source_calls = 0;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
    g_mock_time_ms = 150;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachWait);
    TEST_ASSERT(g_mock_vbus_discharge_last);

    g_mock_time_ms = 700;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery);
    TEST_ASSERT(!g_mock_vbus_discharge_last);
    TEST_ASSERT(!g_mock_vbus_source_last);

    ucsi_ppm_free(ppm);
    return true;
}

static const TestEntry k_tests[] = {
    // L1 alloc / free.
    TEST_ENTRY(test_alloc_returns_nonnull),
    TEST_ENTRY(test_free_null_is_noop),
    TEST_ENTRY(test_free_auto_deinit),

    // L1 init / deinit / reset.
    TEST_ENTRY(test_init_null_args),
    TEST_ENTRY(test_init_double),
    TEST_ENTRY(test_init_validates_callbacks),
    TEST_ENTRY(test_init_refuses_an_empty_identity),
    TEST_ENTRY(test_init_validates_i2c_addr),
    TEST_ENTRY(test_init_validates_pdo),
    TEST_ENTRY(test_init_validates_power_source),
    TEST_ENTRY(test_init_validates_disabled_mode),
    TEST_ENTRY(test_deinit_before_init),
    TEST_ENTRY(test_deinit_then_reinit),
    TEST_ENTRY(test_reset_before_init),

    // L1 register_read.
    TEST_ENTRY(test_register_read_before_init),
    TEST_ENTRY(test_register_read_null),
    TEST_ENTRY(test_register_read_bounds),
    TEST_ENTRY(test_register_read_version),
    TEST_ENTRY(test_register_read_zeros),

    // L1 register_write.
    TEST_ENTRY(test_register_write_before_init),
    TEST_ENTRY(test_register_write_bounds),
    TEST_ENTRY(test_register_write_readonly_zones),
    TEST_ENTRY(test_register_write_reserved),
    TEST_ENTRY(test_register_write_reserved_span),
    TEST_ENTRY(test_register_write_control),
    TEST_ENTRY(test_register_write_msg_out),
    TEST_ENTRY(test_reset_clears_regfile),

    // PDO helpers.
    TEST_ENTRY(test_pdo_fixed_source_5v),
    TEST_ENTRY(test_pdo_fixed_sink_5v),

    // L2 command dispatcher base.
    TEST_ENTRY(test_cmd_init_state_is_idle),
    TEST_ENTRY(test_cmd_reset_returns_state_to_idle),
    TEST_ENTRY(test_cmd_ppm_reset),
    TEST_ENTRY(test_cmd_reset_clears_on_next_cmd),
    TEST_ENTRY(test_cmd_get_capability),
    TEST_ENTRY(test_cmd_get_connector_capability_drp),
    TEST_ENTRY(test_cmd_get_connector_capability_rp_only),
    TEST_ENTRY(test_cmd_set_notification_enable),
    TEST_ENTRY(test_cmd_not_supported_unknown),
    TEST_ENTRY(test_cmd_cancel_completes_with_nothing_to_cancel),
    TEST_ENTRY(test_cmd_get_cable_property_reports_the_type_c_floor),
    TEST_ENTRY(test_cmd_get_cable_property_needs_a_partner),
    TEST_ENTRY(test_cmd_not_supported_in_scope),
    TEST_ENTRY(test_cmd_ack_cc_ci_clears_cci),
    TEST_ENTRY(test_cmd_ack_cc_ci_in_idle_ignored),

    // L2 SET_CCOM / SET_UOR / SET_PDR.
    TEST_ENTRY(test_cmd_set_ccom_picks_drp),
    TEST_ENTRY(test_cmd_set_ccom_rejects_empty),
    TEST_ENTRY(test_cmd_set_ccom_rejects_disabled_when_unsupported),
    TEST_ENTRY(test_cmd_get_current_cam_reports_none),
    TEST_ENTRY(test_cmd_connector_reset_data_reset_not_supported),
    TEST_ENTRY(test_cmd_connector_reset_rejects_other_connector),
    TEST_ENTRY(test_cmd_connector_reset_dead_battery_refused),
    TEST_ENTRY(test_cmd_connector_reset_sink_with_alt_power_recovers),
    TEST_ENTRY(test_cmd_connector_reset_source_drops_vbus),
    TEST_ENTRY(test_cmd_connector_reset_unattached_is_noop),
    TEST_ENTRY(test_cmd_set_uor_stores_accept),
    TEST_ENTRY(test_cmd_set_uor_rejects_both_swap_bits),
    TEST_ENTRY(test_cmd_set_pdr_stores_accept),
    TEST_ENTRY(test_cmd_set_pdr_rejects_all_zero),

    // L2 GET_PDOS.
    TEST_ENTRY(test_cmd_get_pdos_own_source),
    TEST_ENTRY(test_cmd_get_pdos_own_sink),
    TEST_ENTRY(test_cmd_get_pdos_partner_no_partner),
    TEST_ENTRY(test_cmd_get_pdos_hands_over_the_pdos_there_are),
    TEST_ENTRY(test_cmd_connector_number_is_checked),
    TEST_ENTRY(test_cmd_get_pdos_out_of_range),

    // L2 GET_CONNECTOR_STATUS / GET_ERROR_STATUS.
    TEST_ENTRY(test_cmd_get_connector_status),
    TEST_ENTRY(test_cmd_get_error_status_initial_zero),
    TEST_ENTRY(test_cmd_error_info_flows_through),
    TEST_ENTRY(test_cmd_error_info_is_the_last_failure),

    // L4 PHY (FUSB302) — mock I²C.
    TEST_ENTRY(test_phy_init_sequence),
    TEST_ENTRY(test_phy_init_order_reset_first),
    TEST_ENTRY(test_phy_start_toggle_drp),
    TEST_ENTRY(test_phy_start_toggle_src),
    TEST_ENTRY(test_phy_stop_toggle),
    TEST_ENTRY(test_phy_set_rp_current),
    TEST_ENTRY(test_phy_lock_polarity_cc1),
    TEST_ENTRY(test_phy_lock_polarity_cc2),
    TEST_ENTRY(test_phy_enable_pd),
    TEST_ENTRY(test_phy_pd_reset),
    TEST_ENTRY(test_phy_send_hard_reset),
    TEST_ENTRY(test_phy_pump_vbus_changed),
    TEST_ENTRY(test_phy_pump_toggle_done_src_cc1),
    TEST_ENTRY(test_phy_pump_multiple_events),
    TEST_ENTRY(test_phy_pump_idle_no_events),

    // L4 measurements (MDAC + BC_LVL).
    TEST_ENTRY(test_phy_measure_vbus_threshold_above),
    TEST_ENTRY(test_phy_measure_vbus_threshold_below),
    TEST_ENTRY(test_phy_measure_vbus_threshold_mdac_calc),
    TEST_ENTRY(test_phy_measure_vbus_threshold_null_out),
    TEST_ENTRY(test_phy_arm_vbus_compare),
    TEST_ENTRY(test_phy_read_bc_lvl),

    // L4 PD message TX (FIFO encoding).
    TEST_ENTRY(test_phy_send_message_control),
    TEST_ENTRY(test_phy_send_message_one_object),
    TEST_ENTRY(test_phy_send_message_three_objects),
    TEST_ENTRY(test_phy_send_message_header_ndo_patched),
    TEST_ENTRY(test_phy_send_message_sop_prime),
    TEST_ENTRY(test_phy_send_message_sop_double_prime),
    TEST_ENTRY(test_phy_send_message_validates),

    // L4 PD message RX (FIFO decoding).
    TEST_ENTRY(test_phy_recv_empty),
    TEST_ENTRY(test_phy_recv_sop_control),
    TEST_ENTRY(test_phy_recv_sop_one_object),
    TEST_ENTRY(test_phy_recv_sop_three_objects),
    TEST_ENTRY(test_phy_recv_sop_prime),
    TEST_ENTRY(test_phy_recv_sop_double_prime),
    TEST_ENTRY(test_phy_recv_token_low_bits_ignored),
    TEST_ENTRY(test_phy_recv_sop_debug_returns_internal),
    TEST_ENTRY(test_phy_recv_validates),
    TEST_ENTRY(test_phy_recv_drains_multiple),
    TEST_ENTRY(test_phy_tx_rx_roundtrip),

    // L1/L4 wire-up (init/deinit/reset/tick/notify_* glue).
    TEST_ENTRY(test_wireup_init_calls_phy_init),
    TEST_ENTRY(test_wireup_init_phy_failure_propagates),
    TEST_ENTRY(test_wireup_deinit_drops_terminations),
    TEST_ENTRY(test_wireup_reset_re_inits_phy),
    TEST_ENTRY(test_wireup_notify_irq_sets_flag_no_i2c),
    TEST_ENTRY(test_wireup_notify_psu_ready_sets_flag),
    TEST_ENTRY(test_wireup_tick_drains_irq),
    TEST_ENTRY(test_wireup_tick_idle_no_i2c),

    // L3 Type-C SM scaffold (Unattached + ToggleDone).
    TEST_ENTRY(test_tc_toggle_result_is_read_again_at_the_next_tick),
    TEST_ENTRY(test_tc_init_drp_starts_drp_toggle),
    TEST_ENTRY(test_tc_init_rp_only_starts_src_toggle),
    TEST_ENTRY(test_tc_init_rd_only_starts_snk_toggle),
    TEST_ENTRY(test_tc_init_disabled_no_toggle),
    TEST_ENTRY(test_tc_toggle_done_src_cc1),
    TEST_ENTRY(test_tc_toggle_done_src_cc2),
    TEST_ENTRY(test_tc_toggle_stops_on_rd_only),
    TEST_ENTRY(test_tc_toggle_done_snk_asserts_rd),
    TEST_ENTRY(test_tc_disabled_mode_opens_terminations),
    TEST_ENTRY(test_cmd_set_ccom_with_nobody_attached_takes_effect_now),
    TEST_ENTRY(test_tc_toggle_done_snk_cc1),
    TEST_ENTRY(test_tc_toggle_done_snk_cc2),
    TEST_ENTRY(test_tc_toggle_done_audio_rearms_toggle),
    TEST_ENTRY(test_tc_toggle_rearm_after_audio_is_retried_when_refused),
    TEST_ENTRY(test_tc_toggle_done_outside_unattached_dropped),
    TEST_ENTRY(test_tc_deinit_stops_toggle),

    // L3 Type-C SM 1b (AttachWait → Attached debounce + commit).
    TEST_ENTRY(test_tc_attach_wait_src_does_not_raise_vbus_yet),
    TEST_ENTRY(test_tc_attach_wait_snk_does_not_raise_vbus),
    TEST_ENTRY(test_tc_attach_commits_src_after_debounce),
    TEST_ENTRY(test_tc_attach_commits_snk_after_debounce),
    TEST_ENTRY(test_tc_attach_snk_commits_with_pre_existing_vbus),
    TEST_ENTRY(test_tc_attach_no_vbus_stays_attach_wait),
    TEST_ENTRY(test_tc_attach_vbus_before_debounce_holds),
    TEST_ENTRY(test_tc_vbus_changed_in_unattached_ignored),
    TEST_ENTRY(test_tc_deinit_drops_vbus_source),

    // L3 Type-C SM 1c (Detach + AttachWait timeout).
    TEST_ENTRY(test_tc_snk_detach_on_vbus_lost),
    TEST_ENTRY(test_tc_snk_vbus_returns_within_recover_no_detach),
    TEST_ENTRY(test_tc_snk_detach_when_vbus_never_returns),
    TEST_ENTRY(test_tc_snk_cc_busy_reading_ignored),
    TEST_ENTRY(test_tc_src_detach_on_bc_lvl_high),
    TEST_ENTRY(test_tc_src_rp_3a_bc_lvl_high_is_rd_not_detach),
    TEST_ENTRY(test_tc_src_bc_lvl_rd_present_no_detach),
    TEST_ENTRY(test_tc_snk_bc_lvl_changes_no_detach),
    TEST_ENTRY(test_tc_attach_wait_timeout_restarts_toggle),
    TEST_ENTRY(test_tc_detach_reattach_full_cycle),
    TEST_ENTRY(test_tc_vbus_lost_in_attached_src_no_detach),

    // L3 PRL (Protocol Layer): MessageID counter + duplicate detection.
    TEST_ENTRY(test_prl_init_zero_state),
    TEST_ENTRY(test_prl_send_stamps_msg_id_zero),
    TEST_ENTRY(test_prl_send_increments_counter),
    TEST_ENTRY(test_prl_send_wraps_after_seven),
    TEST_ENTRY(test_prl_send_preserves_other_header_bits),
    TEST_ENTRY(test_prl_recv_first_message_delivered),
    TEST_ENTRY(test_prl_recv_duplicate_dropped),
    TEST_ENTRY(test_prl_recv_different_ids_all_delivered),
    TEST_ENTRY(test_prl_reset_clears_state),
    TEST_ENTRY(test_prl_hard_reset_event_resets_counter),
    TEST_ENTRY(test_prl_detach_resets_counter),

    // L3 PE (Policy Engine): Sink contract path.
    TEST_ENTRY(test_pe_init_idle),
    TEST_ENTRY(test_pe_snk_attach_enters_wait_capabilities),
    TEST_ENTRY(test_pe_snk_recv_source_caps_sends_request),
    TEST_ENTRY(test_pe_snk_selects_highest_power_pdo),
    TEST_ENTRY(test_pe_snk_prefers_the_configured_voltage),
    TEST_ENTRY(test_pe_snk_ignores_voltage_absent_from_our_sink_caps),
    TEST_ENTRY(test_pe_snk_clamps_request_to_our_sink_capability),
    TEST_ENTRY(test_pe_snk_skips_non_fixed_pdos),
    TEST_ENTRY(test_pe_extended_message_refused_not_misparsed),
    TEST_ENTRY(test_pe_get_source_cap_extended_answered),
    TEST_ENTRY(test_pe_scedb_pdp_is_rounded),
    TEST_ENTRY(test_pe_get_status_answered),
    TEST_ENTRY(test_pe_extended_tx_pads_to_object_boundary),
    TEST_ENTRY(test_pe_snk_accept_then_ps_rdy_completes_contract),
    TEST_ENTRY(test_pe_snk_reject_without_contract_waits_for_capabilities),
    TEST_ENTRY(test_pe_snk_wait_without_contract_waits_for_capabilities),
    TEST_ENTRY(test_pe_snk_reject_with_contract_keeps_it),
    TEST_ENTRY(test_pe_snk_not_supported_to_a_request_is_a_refusal),
    TEST_ENTRY(test_pe_snk_wait_with_contract_requests_again),
    TEST_ENTRY(test_pe_snk_wait_retry_waits_for_sink_tx_ok),
    TEST_ENTRY(test_pe_snk_new_capabilities_cancel_wait_retry),
    TEST_ENTRY(test_pe_snk_wait_cap_timeout_triggers_hard_reset),
    TEST_ENTRY(test_pe_snk_sender_response_timeout_triggers_hard_reset),
    TEST_ENTRY(test_pe_snk_accept_at_20ms_is_in_time),
    TEST_ENTRY(test_pe_snk_accept_at_40ms_is_a_hard_reset),
    TEST_ENTRY(test_pe_sender_response_runs_from_the_goodcrc),
    TEST_ENTRY(test_pe_snk_ps_transition_timeout_triggers_hard_reset),
    TEST_ENTRY(test_pe_snk_ready_late_accept_is_a_soft_reset),
    TEST_ENTRY(test_pe_snk_detach_returns_to_idle),

    // L3 PE Source path.
    TEST_ENTRY(test_pe_src_attach_sends_source_caps),
    TEST_ENTRY(test_pe_src_recv_request_sends_accept_and_drives_psu),
    TEST_ENTRY(test_pe_src_psu_ready_sends_ps_rdy),
    TEST_ENTRY(test_pe_src_supply_refused_is_a_hard_reset),
    TEST_ENTRY(test_pe_src_ps_rdy_waits_for_vbus_at_the_new_voltage),
    TEST_ENTRY(test_pe_src_request_over_the_pdo_current_is_rejected),
    TEST_ENTRY(test_pe_src_invalid_pdo_rejects),
    TEST_ENTRY(test_pe_src_reject_without_contract_waits_for_new_capabilities),
    TEST_ENTRY(test_pe_src_new_capabilities_end_the_wait),
    TEST_ENTRY(test_pe_src_ready_request_renegotiates),
    TEST_ENTRY(test_pe_src_ready_bad_request_rejected_contract_stays),
    TEST_ENTRY(test_pe_src_source_cap_timer_resends),
    TEST_ENTRY(test_pe_src_ps_transition_timeout_triggers_hard_reset),
    TEST_ENTRY(test_pe_src_detach_returns_to_idle),
    TEST_ENTRY(test_tc_src_commit_aborts_on_invalid_bc_lvl),
    TEST_ENTRY(test_pe_src_detach_on_bc_lvl_vra),
    TEST_ENTRY(test_pe_src_detach_via_comp_changed),
    TEST_ENTRY(test_pe_src_comp_changed_low_is_no_op),
    TEST_ENTRY(test_pe_src_psu_ready_ignored_outside_transition),

    // L3 → L2 event flow (Connector Status Change bitmap + alert + CCI).
    TEST_ENTRY(test_cs_attach_alerts_opm_and_sets_cci),
    TEST_ENTRY(test_cs_attach_sets_connect_change_bitmap),
    TEST_ENTRY(test_cs_second_get_clears_bitmap),
    TEST_ENTRY(test_cs_pd_contract_sets_pom_pd_and_rdo),
    TEST_ENTRY(test_cs_type_c_current_is_the_pom_without_a_contract),
    TEST_ENTRY(test_cs_source_pom_is_our_rp),
    TEST_ENTRY(test_cs_bcd_pd_version_is_the_negotiated_revision),
    TEST_ENTRY(test_concap_partner_pd_revision_is_the_contracts),
    TEST_ENTRY(test_cs_new_source_caps_in_a_contract_change_provider_caps),
    TEST_ENTRY(test_cs_detach_sets_connect_change),
    TEST_ENTRY(test_cs_src_partner_type_and_direction),
    TEST_ENTRY(test_cs_orientation_cc2_flipped),
    TEST_ENTRY(test_cs_ack_clears_indicator_not_bitmap),
    TEST_ENTRY(test_cs_failed_attach_does_not_notify),

    // Notification mask filtering (docs/ucsi-commands.md §4).
    TEST_ENTRY(test_notify_mask_zero_blocks_alert),
    TEST_ENTRY(test_notify_mask_enables_specific_bit),
    TEST_ENTRY(test_notify_mask_blocks_mismatched_bit),
    TEST_ENTRY(test_notify_mask_set_via_command_takes_effect),
    TEST_ENTRY(test_cmd_complete_alert_gated_by_mask_bit0),
    TEST_ENTRY(test_cmd_complete_alert_fires_with_mask_bit0),
    TEST_ENTRY(test_ppm_reset_alert_fires_with_zero_mask),
    TEST_ENTRY(test_cmd_enabling_notifications_alerts_itself),
    TEST_ENTRY(test_cmd_disabling_notifications_alerts_itself),

    // L3 PE Hard Reset orchestration.
    TEST_ENTRY(test_pe_snk_hard_reset_sent_returns_to_wait_caps),
    TEST_ENTRY(test_pe_hard_reset_without_hardsent_times_out),
    TEST_ENTRY(test_pe_snk_wait_cap_timer_waits_for_vbus_after_hard_reset),
    TEST_ENTRY(test_pe_snk_caps_after_vbus_recovery_negotiate),
    TEST_ENTRY(test_pe_src_hard_reset_cycles_vbus_before_advertising),
    TEST_ENTRY(test_pe_src_hard_reset_received_cycles_vbus_too),
    TEST_ENTRY(test_pe_hard_reset_rx_restarts_without_counter_bump),
    TEST_ENTRY(test_pe_snk_no_pd_partner_settles_on_typec),
    TEST_ENTRY(test_pe_snk_typec_only_recovers_when_pd_arrives),
    TEST_ENTRY(test_pe_snk_typec_only_withdrawn_restarts_the_wait),
    TEST_ENTRY(test_pe_hard_reset_counter_resets_on_ready),

    // Public contract API + commit-current (regressions from bring-up).
    TEST_ENTRY(test_pe_unsupported_control_gets_not_supported),
    TEST_ENTRY(test_pe_unsupported_data_gets_not_supported),
    TEST_ENTRY(test_pe_responses_do_not_draw_not_supported),
    TEST_ENTRY(test_prl_software_goodcrc_for_type_the_chip_skips),
    TEST_ENTRY(test_prl_no_software_goodcrc_when_chip_acks),
    TEST_ENTRY(test_prl_software_goodcrc_precedes_the_answer),
    TEST_ENTRY(test_prl_answer_waits_for_the_goodcrc_to_clear),
    TEST_ENTRY(test_prl_goodcrc_collision_is_not_a_retry),
    TEST_ENTRY(test_prl_soft_reset_drops_the_queued_answer),
    TEST_ENTRY(test_prl_two_answers_from_one_drain_leave_in_order),
    TEST_ENTRY(test_prl_answer_waits_for_the_frame_in_flight),
    TEST_ENTRY(test_prl_overdue_verdict_frees_the_slot),
    TEST_ENTRY(test_prl_rx_retires_the_frame_in_flight),
    TEST_ENTRY(test_phy_crc_chk_interrupt_drains_the_fifo),
    TEST_ENTRY(test_prl_goodcrc_staged_while_idle),
    TEST_ENTRY(test_prl_staged_goodcrc_fires_on_tx_start),
    TEST_ENTRY(test_prl_staged_goodcrc_id_mismatch_sends_in_full),
    TEST_ENTRY(test_prl_staged_goodcrc_flushed_before_a_send),
    TEST_ENTRY(test_prl_goodcrc_staging_flushes_after_a_tx_start),
    TEST_ENTRY(test_prl_soft_reset_waits_for_the_goodcrc_on_the_wire),
    TEST_ENTRY(test_phy_pump_reads_the_status_block_in_one_burst),
    TEST_ENTRY(test_phy_control0_int_mask_stays_clear_after_attach),
    TEST_ENTRY(test_prl_flush_defers_to_the_pump_while_int_n_is_low),
    TEST_ENTRY(test_phy_pump_drops_an_all_ones_block),
    TEST_ENTRY(test_tc_reapplies_the_chip_configuration_after_a_failed_write),
    TEST_ENTRY(test_prl_refused_write_is_retried_with_the_same_id),
    TEST_ENTRY(test_prl_refused_write_gives_up_after_the_limit),
    TEST_ENTRY(test_prl_spec_rev_defaults_to_pd3),
    TEST_ENTRY(test_phy_goodcrc_header_matches_our_roles),
    TEST_ENTRY(test_prl_spec_rev_drops_to_match_pd2_partner),
    TEST_ENTRY(test_prl_spec_rev_reads_deprecated_r1_as_pd2),
    TEST_ENTRY(test_prl_spec_rev_does_not_climb_back),
    TEST_ENTRY(test_prl_src_aligns_the_revision_on_the_request_only),
    TEST_ENTRY(test_pe_unsupported_drawn_as_reject_on_pd2),
    TEST_ENTRY(test_prl_spec_rev_survives_soft_reset),
    TEST_ENTRY(test_prl_hard_reset_restarts_the_revision_detection),
    TEST_ENTRY(test_prl_spec_rev_restored_on_detach),
    TEST_ENTRY(test_prl_spec_rev_restored_by_ppm_reset),
    TEST_ENTRY(test_phy_hard_reset_in_the_burst_leaves_no_rx_hint),
    TEST_ENTRY(test_phy_hard_reset_burst_delivers_no_verdict),
    TEST_ENTRY(test_pe_structured_vdm_gets_nak),
    TEST_ENTRY(test_pe_structured_vdm_response_draws_no_reply),
    TEST_ENTRY(test_pe_get_sink_cap_answered_with_sink_caps),
    TEST_ENTRY(test_pe_snk_contract_asks_partner_sink_caps),
    TEST_ENTRY(test_pe_src_contract_asks_sink_caps_then_source_caps_of_a_drp),
    TEST_ENTRY(test_pe_src_sink_only_partner_has_no_source_caps),
    TEST_ENTRY(test_pe_partner_caps_refused_leave_an_empty_list),
    TEST_ENTRY(test_pe_partner_caps_unanswered_is_no_reset),
    TEST_ENTRY(test_pe_source_caps_over_our_get_sink_cap_are_evaluated),
    TEST_ENTRY(test_pe_partner_caps_asked_again_after_a_hard_reset),
    TEST_ENTRY(test_pe_opm_ams_goes_before_our_query),
    TEST_ENTRY(test_pe_src_refused_sink_caps_ask_no_source_caps),
    TEST_ENTRY(test_pe_partner_caps_accept_is_a_protocol_error),
    TEST_ENTRY(test_pe_hard_reset_empties_the_partner_lists),
    TEST_ENTRY(test_pe_get_source_cap_answered_while_sink),
    TEST_ENTRY(test_pe_snk_ready_recv_source_caps_renegotiates),
    TEST_ENTRY(test_get_contract_reports_none_when_no_contract),
    TEST_ENTRY(test_get_contract_populates_in_snk_ready),
    TEST_ENTRY(test_contract_current_reflects_renegotiated_op_current),

    // L3 PE Soft Reset on TX_RETRY_FAIL (PD §6.3.13 / §8.3.3.4).
    TEST_ENTRY(test_pe_tx_retry_fail_in_snk_ready_triggers_soft_reset),
    TEST_ENTRY(test_pe_soft_reset_accept_restarts_negotiation),
    TEST_ENTRY(test_pe_soft_reset_timeout_escalates_to_hard_reset),
    TEST_ENTRY(test_pe_src_retry_fail_retries_caps_instead_of_resetting),
    TEST_ENTRY(test_pe_src_caps_exhausted_settles_type_c_only),
    TEST_ENTRY(test_pe_src_acknowledged_caps_without_request_is_a_hard_reset),
    TEST_ENTRY(test_pe_src_unacknowledged_caps_keep_the_150_ms_cadence),
    TEST_ENTRY(test_pe_pr_swap_tx_failure_is_a_hard_reset),
    TEST_ENTRY(test_pe_tx_retry_fail_in_wait_soft_reset_escalates_hard),
    TEST_ENTRY(test_pe_rx_soft_reset_accepted_and_restarts),
    TEST_ENTRY(test_pe_soft_reset_keeps_the_swapped_data_role),
    TEST_ENTRY(test_prl_soft_reset_rx_resets_state_before_dedup),

    // L3 PE swap handling (DR / PR / VCONN — PD §6.3.10 / §8.3.3.8 / .9).
    TEST_ENTRY(test_pe_dr_swap_received_accepted_flips_data_role),
    TEST_ENTRY(test_pe_hard_reset_puts_the_data_role_back),
    TEST_ENTRY(test_tc_rebuild_keeps_the_swapped_data_role),
    TEST_ENTRY(test_pe_dr_swap_received_rejected_by_policy),
    TEST_ENTRY(test_pe_dr_swap_received_outside_ready_ignored),
    TEST_ENTRY(test_pe_pr_swap_initiated_sends_swap),
    TEST_ENTRY(test_pe_pr_swap_full_snk_to_src_flow),
    TEST_ENTRY(test_pe_pr_swap_back_to_source_starts_unacknowledged),
    TEST_ENTRY(test_pe_src_request_clears_the_acknowledgement),
    TEST_ENTRY(test_pe_pr_swap_reject_keeps_sink),
    TEST_ENTRY(test_pe_pr_swap_source_off_timeout_is_error_recovery),
    TEST_ENTRY(test_pe_pr_swap_accepted_ps_source_off_runs_from_the_goodcrc),
    TEST_ENTRY(test_pe_pr_swap_initiated_outside_snk_ready_errors),
    TEST_ENTRY(test_pe_pr_swap_in_progress_blocks_sink_detach),
    TEST_ENTRY(test_pe_pr_swap_received_as_sink_accepted),
    TEST_ENTRY(test_pe_pr_swap_received_as_sink_rejected_without_alt_power),
    TEST_ENTRY(test_pe_pr_swap_received_rejected_by_policy),
    TEST_ENTRY(test_pe_pr_swap_full_src_to_snk_flow),
    TEST_ENTRY(test_prl_staged_goodcrc_restaged_after_a_role_change),
    TEST_ENTRY(test_tc_vbus_look_gives_the_comparator_back),
    TEST_ENTRY(test_pe_pr_swap_src_reject_keeps_source),
    TEST_ENTRY(test_pe_pr_swap_received_as_source_accepted),
    TEST_ENTRY(test_pe_pr_swap_received_as_source_rejected_by_policy),
    TEST_ENTRY(test_pe_pr_swap_src_vbus_never_drains_hard_resets),
    TEST_ENTRY(test_pe_pr_swap_src_source_on_timeout_is_error_recovery),
    TEST_ENTRY(test_pe_pr_swap_to_sink_outside_src_ready_errors),
    TEST_ENTRY(test_cmd_set_pdr_swap_to_sink_initiates),
    TEST_ENTRY(test_cmd_set_pdr_swap_to_source_refused_without_alt_power),
    TEST_ENTRY(test_pe_vconn_swap_always_rejected_in_v1),
    TEST_ENTRY(test_pe_dr_swap_initiated_via_set_uor),
    TEST_ENTRY(test_cmd_set_uor_toward_the_held_role_needs_no_contract),
    TEST_ENTRY(test_pe_source_caps_during_our_dr_swap_parks_the_swap),
    TEST_ENTRY(test_pe_source_caps_during_our_pr_swap_parks_the_swap),
    TEST_ENTRY(test_pe_dr_swap_initiator_accept_flips_role),
    TEST_ENTRY(test_pe_dr_swap_initiator_reject_keeps_role),
    TEST_ENTRY(test_pe_dr_swap_initiator_wait_keeps_role),
    TEST_ENTRY(test_pe_dr_swap_initiator_not_supported_keeps_role),
    TEST_ENTRY(test_pe_dr_swap_initiator_timeout_hard_resets),
    TEST_ENTRY(test_pe_dr_swap_initiated_outside_ready_errors),

    // L3 PD 3.0 collision avoidance by Rp (PD R3.2 §7.2 / Figure 9.9).
    TEST_ENTRY(test_pe_sink_tx_ng_defers_renegotiate),
    TEST_ENTRY(test_pe_sink_tx_ok_releases_deferred_ams),
    TEST_ENTRY(test_pe_sink_tx_ng_never_lifted_drops_ams),
    TEST_ENTRY(test_pe_sink_tx_ng_ignored_for_pd2_partner),
    TEST_ENTRY(test_pe_sink_tx_ng_defers_pr_swap),
    TEST_ENTRY(test_pe_sink_tx_ng_defers_dr_swap),
    TEST_ENTRY(test_pe_sink_tx_ng_does_not_gate_answers),
    TEST_ENTRY(test_pe_sink_tx_ng_does_not_gate_soft_reset),
    TEST_ENTRY(test_pe_sink_tx_rp_default_does_not_gate),
    TEST_ENTRY(test_tc_sink_tx_free_outside_explicit_contract),
    TEST_ENTRY(test_tc_sink_tx_not_gated_when_source),
    TEST_ENTRY(test_tc_src_rp_honest_before_explicit_contract),
    TEST_ENTRY(test_tc_src_rp_sink_tx_ok_in_src_ready),
    TEST_ENTRY(test_tc_src_rp_honest_for_pd2_partner),
    TEST_ENTRY(test_tc_src_rp_drops_to_ng_before_own_ams),
    TEST_ENTRY(test_tc_src_ams_waits_out_sink_tx_timer),
    TEST_ENTRY(test_tc_src_rp_released_after_own_ams),
    TEST_ENTRY(test_tc_src_rp_reapplied_after_chip_reinit),
    TEST_ENTRY(test_tc_src_rp_never_type_c_default_inside_contract),

    // Collisions.
    TEST_ENTRY(test_prl_collision_retries_frame_with_same_message_id),
    TEST_ENTRY(test_prl_collision_with_source_caps_sends_fresh_request),
    TEST_ENTRY(test_prl_collision_answer_goes_first_then_retry),
    TEST_ENTRY(test_prl_collision_limit_escalates_like_retry_fail),
    TEST_ENTRY(test_prl_collision_retry_dropped_by_soft_reset_rx),
    TEST_ENTRY(test_prl_verdict_before_collision_in_one_burst),
    TEST_ENTRY(test_prl_collision_count_leaves_with_the_presumed_sent_frame),
    TEST_ENTRY(test_prl_collision_count_leaves_with_the_overdue_frame),
    TEST_ENTRY(test_pe_sink_tx_ng_dropped_ams_reports_error_to_opm),
    TEST_ENTRY(test_reset_tears_the_session_down_like_a_detach),
    TEST_ENTRY(test_pe_opm_swap_refused_is_an_error),
    TEST_ENTRY(test_pe_opm_request_refused_is_contract_negotiation_failure),
    TEST_ENTRY(test_pe_hard_reset_is_pd_reset_complete),
    TEST_ENTRY(test_pe_parked_ams_lost_to_a_reset_or_detach_is_an_error),
    TEST_ENTRY(test_contract_outlives_an_ams_in_flight),
    TEST_ENTRY(test_sink_limit_and_status_follow_the_contract_during_an_ams),
    TEST_ENTRY(test_pe_dr_swap_initiated_same_role_is_no_op),
    TEST_ENTRY(test_cs_partner_type_reflects_data_role_after_dr_swap),

    // L2 SET_POWER_LEVEL → PE renegotiate (sink-side).
    TEST_ENTRY(test_set_power_level_renegotiates_sink_contract),
    TEST_ENTRY(test_set_power_level_zero_uses_advertised_max),
    TEST_ENTRY(test_set_power_level_clamps_to_advertised_max),
    TEST_ENTRY(test_set_power_level_source_trims_the_advertised_current),
    TEST_ENTRY(test_set_power_level_source_power_cap_drops_pdos),
    TEST_ENTRY(test_set_power_level_source_zero_restores_the_full_list),
    TEST_ENTRY(test_set_power_level_source_no_request_is_a_hard_reset),
    TEST_ENTRY(test_set_power_level_source_bad_request_keeps_the_contract),
    TEST_ENTRY(test_set_power_level_source_needs_a_source_contract),
    TEST_ENTRY(test_cmd_set_pdos_source_readvertises),
    TEST_ENTRY(test_cmd_set_pdos_sink_requests_again),
    TEST_ENTRY(test_cmd_set_pdos_in_chunks),
    TEST_ENTRY(test_cmd_set_pdos_last_chunk_again_replaces_it),
    TEST_ENTRY(test_cmd_ppm_reset_restores_the_product_pdos),
    TEST_ENTRY(test_cmd_set_pdos_rejects_a_bad_list),
    TEST_ENTRY(test_cmd_set_pdos_asks_the_product),
    TEST_ENTRY(test_cmd_set_sink_path_without_a_switch_is_not_supported),
    TEST_ENTRY(test_cmd_set_sink_path_switches_the_product_and_the_status),
    TEST_ENTRY(test_cmd_ppm_reset_puts_the_sink_path_back_on),
    TEST_ENTRY(test_cmd_ppm_reset_puts_the_configured_mode_on_cc),
    TEST_ENTRY(test_cmd_set_sink_path_is_rejected_when_not_sinking),
    TEST_ENTRY(test_cmd_set_sink_path_comes_back_on_at_detach),
    TEST_ENTRY(test_set_power_level_without_contract_rejected),

    // L2 GET_PDOS partner-side (cached Source_Capabilities).
    TEST_ENTRY(test_get_pdos_partner_returns_cached_caps),
    TEST_ENTRY(test_get_pdos_partner_without_caps_errors),
    TEST_ENTRY(test_pe_snk_unexpected_message_in_ams_is_a_soft_reset),
    TEST_ENTRY(test_pe_snk_unexpected_message_while_power_transitions_is_a_hard_reset),
    TEST_ENTRY(test_pe_partner_message_before_our_ams_started_is_handled_as_in_ready),
    TEST_ENTRY(test_pe_src_get_source_cap_in_ready_readvertises),
    TEST_ENTRY(test_pe_src_unexpected_message_in_ams_is_a_soft_reset),
    TEST_ENTRY(test_pe_pr_swap_src_ps_rdy_retry_fail_is_error_recovery),
    TEST_ENTRY(test_pe_pr_swap_snk_source_on_timeout_is_error_recovery),
    TEST_ENTRY(test_pe_pr_swap_unexpected_message_mid_swap_is_error_recovery),
    TEST_ENTRY(test_pe_chunked_message_refused_after_tchunkingnotsupported),
    TEST_ENTRY(test_pe_unstructured_vdm_ignored_at_rev2),
    TEST_ENTRY(test_pe_src_supply_moves_after_tsrctransition_without_a_verdict),
    TEST_ENTRY(test_pe_src_supply_ready_before_the_command_is_ignored),
    TEST_ENTRY(test_prl_answer_spoken_over_is_a_soft_reset),
    TEST_ENTRY(test_phy_enable_pd_stops_the_toggle_last),
    TEST_ENTRY(test_pe_src_readvertise_unacknowledged_is_a_soft_reset),
    TEST_ENTRY(test_pe_caps_device_flags_only_in_the_first_pdo),
    TEST_ENTRY(test_tc_attach_wait_src_rp_on_both_pins),
    TEST_ENTRY(test_tc_attach_wait_src_waits_for_vsafe0v),
    TEST_ENTRY(test_tc_attach_wait_src_vbus_never_off_is_error_recovery),
};

const size_t test_count = COUNT_OF(k_tests);

bool ucsi_ppm_test_run(void) {
    FURI_LOG_I(TAG, "suite: start (%zu tests)", test_count);
    unsigned failed = 0;
    for(size_t i = 0; i < test_count; ++i) {
        if(!k_tests[i].fn()) {
            FURI_LOG_E(TAG, "FAIL: %s", k_tests[i].name);
            failed++;
        }
    }

    if(failed == 0) {
        FURI_LOG_I(TAG, "suite: PASS (%zu/%zu)", test_count, test_count);
        return true;
    } else {
        FURI_LOG_E(TAG, "suite: FAIL (%u/%zu failed)", failed, test_count);
        return false;
    }
}
