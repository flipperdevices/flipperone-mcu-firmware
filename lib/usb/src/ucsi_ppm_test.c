#include "ucsi_ppm_test.h"

#include "ucsi_ppm.h"
#include "ucsi_ppm_i.h"
#include "ucsi_ppm_phy.h"
#include "ucsi_ppm_pwr.h"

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

// The first unsafe thing a mock saw the port do, at the moment it did it;
// the runner fails the test on it.
static const char* g_mock_violation = NULL;

static void mock_violation(bool ok, const char* what) {
    if(!ok && !g_mock_violation) {
        g_mock_violation = what;
    }
}

static uint32_t stub_time_ms(void* ctx) {
    (void)ctx;
    return 0;
}

static void stub_alert(void* ctx) {
    (void)ctx;
}

static int g_alert_count = 0;
static void counting_alert(void* ctx) {
    (void)ctx;
    g_alert_count++;
}

static void make_valid_config(UcsiPpmConfig* c);

// Mock FUSB302. A read takes its register address from the write before it.

#define MOCK_I2C_MAX_TXNS 256

typedef struct {
    bool is_write;
    uint8_t addr;
    uint8_t data[64]; // fits the longest write, a FIFOS burst with a full PD message
    size_t len;
} MockI2cTxn;

static MockI2cTxn g_mock_txns[MOCK_I2C_MAX_TXNS];
static size_t g_mock_txn_count;
static uint8_t g_mock_regs[256];

// ucsi_ppm_pe.c keeps its own: the verdict window and tSrcTransition.
#define TEST_PE_TX_VERDICT_MS     15u
#define TEST_PE_SRC_TRANSITION_MS 27u

static uint32_t g_mock_time_ms = 0;

// A measurement holds the comparator (ucsi_ppm_cmp.c).
static bool mock_cmp_running(const UcsiPpm* ppm) {
    return ppm->cmp_running;
}

// The CC watch is owed its read at a settle's end.
static bool mock_cmp_settling(const UcsiPpm* ppm) {
    return ppm->cmp_watch && ppm->cmp_watch_read_owed;
}

static bool mock_cmp_busy(const UcsiPpm* ppm) {
    return mock_cmp_running(ppm) || mock_cmp_settling(ppm);
}

// The comparator settles between a measurement's steps (ucsi_ppm_cmp.c): a
// tick that starts one is followed, a settle apart, by the ticks that finish
// it and the settle after it, as the worker's timer would run them. A settle
// after an Rp write alone leaves the clock where the test put it.
static UcsiPpmStatus mock_tick_through_looks(UcsiPpm* ppm) {
    UcsiPpmStatus s = ucsi_ppm_tick(ppm);
    // Through one look and the settle after it; a look asked for after that
    // is the next tick's.
    bool looked = false;
    bool finished = false;
    for(unsigned i = 0u; i < 8u && s == UcsiPpmStatusOk; i++) {
        if(mock_cmp_running(ppm)) {
            if(finished) {
                break;
            }
            looked = true;
        } else if(looked) {
            finished = true;
            if(!mock_cmp_settling(ppm)) {
                break;
            }
        } else if(ppm->cmp_waiting_mask == 0u || ucsi_ppm_cmp_next_timeout_ms(ppm) > 2u) {
            // Nothing asked for, or a wait longer than a settle: the test's.
            break;
        }
        g_mock_time_ms += 2u;
        s = ucsi_ppm_tick(ppm);
    }
    return s;
}
#define ucsi_ppm_tick(ppm) mock_tick_through_looks(ppm)
// Added to the clock after every read: the system tick changing between two
// reads of one function.
static uint32_t g_mock_time_step_ms = 0;
static uint32_t mock_time_ms(void* ctx) {
    (void)ctx;
    const uint32_t now = g_mock_time_ms;
    g_mock_time_ms += g_mock_time_step_ms;
    return now;
}

static int g_mock_vbus_source_calls = 0;
// Every switch-on that took, however briefly.
static unsigned g_mock_vbus_source_ons = 0;
static bool g_mock_vbus_source_last = false;
static uint32_t g_mock_vbus_source_at_ms = 0;
// VBUS as the comparator sees it with MEASURE.MEAS_VBUS set.
static uint16_t g_mock_vbus_mv;
#define MOCK_VBUSOK_MV 4000u
static bool g_mock_vbus_source_refuses = false;
static unsigned g_mock_vbus_source_off_fails = 0;
// The switch closes but VBUS stays where it was: a shorted or dead OTG rail.
static bool g_mock_vbus_source_dead = false;
// The voltage our supply was last told to make.
static uint16_t g_mock_rail_target_mv = 0;
static bool g_mock_vbus_discharge_last = false;
static bool mock_gpio_write_vbus_source(void* ctx, bool value) {
    (void)ctx;
    mock_violation(!value || !g_mock_vbus_discharge_last, "supply on with the discharge on");
    g_mock_vbus_source_calls++;
    g_mock_vbus_source_at_ms = g_mock_time_ms;
    if(value && g_mock_vbus_source_refuses) {
        return false;
    }
    if(!value && g_mock_vbus_source_off_fails > 0u) {
        g_mock_vbus_source_off_fails--;
        return false;
    }
    g_mock_vbus_source_last = value;
    if(value) {
        g_mock_vbus_source_ons++;
        g_mock_rail_target_mv = 5000u;
        if(!g_mock_vbus_source_dead) {
            g_mock_vbus_mv = 5000u;
        }
    }
    return true;
}

static int g_mock_vbus_discharge_calls = 0;
// A light sink leaking onto the open VBUS, mV: our discharge divides it down.
static uint16_t g_mock_vbus_leak_mv = 0u;
// Offs the discharge switch ignores: it stays on.
static unsigned g_mock_discharge_off_refusals = 0;
// Ons it ignores, and offs that take but are reported refused.
static unsigned g_mock_discharge_on_refusals = 0;
static unsigned g_mock_discharge_off_lies = 0;
// How long an off blocks its caller, and what happens to the port, once,
// while the next one does.
static uint32_t g_mock_discharge_off_ms = 0;
typedef enum {
    MockDischargeOffNothing = 0,
    MockDischargeOffVbusUp, // someone else's 5 V
    MockDischargeOffCcOpen,
    MockDischargeOffCcBusy,
    MockDischargeOffReadFails,
} MockDischargeOffThen;
static MockDischargeOffThen g_mock_discharge_off_then = MockDischargeOffNothing;
static void mock_during_discharge_off(void);
static bool mock_sweep_discharge_off_fails(void);
static bool mock_gpio_write_vbus_discharge(void* ctx, bool value) {
    (void)ctx;
    g_mock_vbus_discharge_calls++;
    if(value && g_mock_discharge_on_refusals > 0u) {
        g_mock_discharge_on_refusals--;
        return false;
    }
    if(!value && g_mock_discharge_off_refusals > 0u) {
        g_mock_discharge_off_refusals--;
        return false;
    }
    if(!value && mock_sweep_discharge_off_fails()) {
        return false;
    }
    g_mock_vbus_discharge_last = value;
    if(g_mock_vbus_leak_mv != 0u && !g_mock_vbus_source_last) {
        // 6 kOhm against the leak's 11 kOhm: 1.7 V open is 0.6 V.
        g_mock_vbus_mv = value ? (uint16_t)(g_mock_vbus_leak_mv * 6u / 17u) : g_mock_vbus_leak_mv;
    }
    if(!value) {
        mock_during_discharge_off();
        if(g_mock_discharge_off_lies > 0u) {
            g_mock_discharge_off_lies--;
            return false;
        }
    }
    return true;
}

static int g_mock_psu_calls = 0;
static uint32_t g_mock_psu_at_ms = 0;
static uint16_t g_mock_psu_last_voltage_mv = 0;
static uint16_t g_mock_psu_last_current_ma = 0;
static bool g_mock_psu_rail_lags = false;
// The rail reaches a new setting this long after it: 0 at once.
static uint32_t g_mock_psu_rail_delay_ms = 0;
static bool g_mock_rail_moving = false;
static uint32_t g_mock_rail_set_at_ms = 0;
static bool g_mock_psu_refuses = false;
static UcsiPpmStatus
    mock_power_supply_set(void* ctx, uint16_t voltage_mv, uint16_t current_limit_ma) {
    (void)ctx;
    g_mock_psu_calls++;
    g_mock_psu_at_ms = g_mock_time_ms;
    g_mock_psu_last_voltage_mv = voltage_mv;
    g_mock_psu_last_current_ma = current_limit_ma;
    if(g_mock_psu_refuses) return UcsiPpmStatusHalError;
    g_mock_rail_target_mv = voltage_mv;
    if(g_mock_psu_rail_delay_ms != 0u) {
        g_mock_rail_moving = true;
        g_mock_rail_set_at_ms = g_mock_time_ms;
    } else if(!g_mock_psu_rail_lags) {
        g_mock_vbus_mv = voltage_mv;
    }
    return UcsiPpmStatusOk;
}

static void mock_rail_follow(void) {
    if(g_mock_rail_moving && (uint32_t)(g_mock_time_ms - g_mock_rail_set_at_ms) >= g_mock_psu_rail_delay_ms) {
        g_mock_rail_moving = false;
        g_mock_vbus_mv = g_mock_rail_target_mv;
    }
}

static int g_mock_alert_calls = 0;
static void mock_alert(void* ctx) {
    (void)ctx;
    g_mock_alert_calls++;
}

// FIFOS does not auto-increment: every byte read dequeues one.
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

// The partner's MessageID, advanced per simulated frame so the PRL does not
// drop replies as retries.
static uint8_t g_test_partner_msg_id = 0;

// Tests pull INT_N low to stand for interrupt bits the pump has not read yet.
static bool g_mock_int_n_low = false;
// FIFOS writes still to NACK: the chip does that for a while after the
// power-role flip.
static unsigned g_mock_fifos_nack_count = 0;
static unsigned g_mock_write_fail_count = 0;
// Writes to this register still to fail, whatever the others do.
static uint8_t g_mock_write_fail_reg = 0xFFu;
static unsigned g_mock_write_fail_reg_count = 0;
// mock_slow_cc_write: a MEASURE write back to CC this much slower, and
// HOST_CUR writes for 3 A refused.
static uint32_t g_slow_cc_write_ms = 0u;
static bool g_refuse_host_cur_3a = false;
// The comparator's settle (docs/protocol.md §8): for this many ms after a
// MEASURE write, STATUS0.COMP still answers for the MEASURE before it. 0:
// at once.
static uint32_t g_mock_comp_settle_ms = 0;
static uint32_t g_mock_measure_at_ms = 0;
static uint8_t g_mock_measure_before = 0;
static uint8_t g_mock_read_fail_reg = 0xFFu;
static unsigned g_mock_read_fail_count = 0;
static uint32_t g_mock_read_fail_ms = 0; // what each of them takes
static unsigned g_mock_read_fail_skip = 0; // that succeed first
static size_t g_mock_read_fail_after = 0; // bytes read before the failure
// Reads of this register whose address phase the chip NACKs: nothing is read.
static uint8_t g_mock_addr_nack_reg = 0xFFu;
static unsigned g_mock_addr_nack_count = 0;
static uint32_t g_mock_addr_nack_ms = 0; // how long each one takes

// The fault sweep (test_fault_sweep): every transaction counts and one of
// them fails; the interrupt registers clear on read and hold INT_N low, as
// on the chip, so an event whose read failed is still there for the next.
static bool g_sweep_on = false;
static unsigned g_sweep_txns = 0;
// 1-based; 0 fails none.
static unsigned g_sweep_fail_at = 0;
static unsigned g_sweep_fifo_writes = 0;

static bool sweep_txn_fails(void) {
    if(!g_sweep_on) {
        return false;
    }
    g_sweep_txns++;
    return g_sweep_txns == g_sweep_fail_at;
}

// Discharge offs count too: the one at g_sweep_discharge_fail_at is
// ignored by the switch.
static unsigned g_sweep_discharge_offs = 0;
static unsigned g_sweep_discharge_fail_at = 0;

static bool mock_sweep_discharge_off_fails(void) {
    if(!g_sweep_on) {
        return false;
    }
    g_sweep_discharge_offs++;
    return g_sweep_discharge_offs == g_sweep_discharge_fail_at;
}

static bool sweep_int_latched(void) {
    return g_sweep_on && (g_mock_regs[Fusb302RegInterrupt] | g_mock_regs[Fusb302RegInterruptA] | g_mock_regs[Fusb302RegInterruptB]) != 0u;
}

// The log holds the last write only: what a read takes its address from.
static void sweep_txns_wrap(void) {
    if(g_sweep_on && g_mock_txn_count >= MOCK_I2C_MAX_TXNS) {
        g_mock_txns[0] = g_mock_txns[g_mock_txn_count - 1u];
        g_mock_txn_count = 1u;
    }
}

// What the partner lets us draw as a sink, kept from the frames on the wire
// rather than from the port: the contract's terms, and from the Accept of
// our Request to PS_RDY the transition's (PD R3.2 §7.2.3: iSnkStdby before a
// rise in voltage, the lower of the old and the new current otherwise). Our
// own sink list, as SET_PDOS last set it, caps both at its voltages.
#define MOCK_SNK_STANDBY_MA 500u

typedef struct {
    uint16_t mv; // 0: no terms
    uint16_t ma;
} MockSnkTerms;

static MockSnkTerms g_mock_snk_terms;
static bool g_mock_snk_moving;
static MockSnkTerms g_mock_snk_moving_to;
static uint16_t g_mock_snk_moving_ma;
static uint32_t g_mock_partner_pdos[UCSI_PPM_MAX_PDOS];
static uint8_t g_mock_partner_pdo_count;
static uint32_t g_mock_own_snk_pdos[UCSI_PPM_MAX_PDOS];
static uint8_t g_mock_own_snk_pdo_count;
// The header of the frame we last sent, 0 before any, and its first object.
static uint16_t g_mock_sent_hdr;
static uint32_t g_mock_sent_obj;

static void mock_snk_terms_reset(void) {
    memset(&g_mock_snk_terms, 0, sizeof(g_mock_snk_terms));
    g_mock_snk_moving = false;
}

static uint16_t mock_min_ma(uint16_t a, uint16_t b) {
    return a < b ? a : b;
}

static uint16_t mock_own_snk_cap_ma(uint16_t mv) {
    for(uint8_t i = 0; i < g_mock_own_snk_pdo_count; i++) {
        if(ucsi_ppm_pdo_fixed_voltage_mv(g_mock_own_snk_pdos[i]) == mv) {
            return ucsi_ppm_pdo_fixed_current_ma(g_mock_own_snk_pdos[i]);
        }
    }
    return UINT16_MAX;
}

// UINT16_MAX while nothing PD said bounds the draw.
static uint16_t mock_snk_budget_ma(void) {
    if(g_mock_snk_moving) {
        const uint16_t from_mv = g_mock_snk_terms.mv != 0u ? g_mock_snk_terms.mv : 5000u;
        return mock_min_ma(g_mock_snk_moving_ma, mock_min_ma(mock_own_snk_cap_ma(from_mv), mock_own_snk_cap_ma(g_mock_snk_moving_to.mv)));
    }
    if(g_mock_snk_terms.mv != 0u) {
        return mock_min_ma(g_mock_snk_terms.ma, mock_own_snk_cap_ma(g_mock_snk_terms.mv));
    }
    return UINT16_MAX;
}

static bool mock_sent_is(uint8_t type, bool data) {
    const uint8_t ndo = (uint8_t)((g_mock_sent_hdr >> 12) & 0x07u);
    return g_mock_sent_hdr != 0u && (g_mock_sent_hdr & 0x1Fu) == type && (ndo != 0u) == data;
}

static void mock_snk_on_partner_msg(bool we_source, uint8_t type, const uint32_t* objects, uint8_t count) {
    if(we_source) {
        return;
    }
    if(count != 0u && type == PD_MSG_TYPE_SOURCE_CAPS_DATA) {
        g_mock_partner_pdo_count = count <= UCSI_PPM_MAX_PDOS ? count : UCSI_PPM_MAX_PDOS;
        memcpy(g_mock_partner_pdos, objects, g_mock_partner_pdo_count * sizeof(uint32_t));
        return;
    }
    if(count != 0u) {
        return;
    }
    if(type == PD_MSG_TYPE_ACCEPT && mock_sent_is(PD_MSG_TYPE_REQUEST_DATA, true)) {
        const uint8_t pos = (uint8_t)((g_mock_sent_obj >> 28) & 0x07u);
        if(pos == 0u || pos > g_mock_partner_pdo_count) {
            return;
        }
        const MockSnkTerms to = {
            .mv = ucsi_ppm_pdo_fixed_voltage_mv(g_mock_partner_pdos[pos - 1u]),
            .ma = (uint16_t)(((g_mock_sent_obj >> 10) & 0x3FFu) * 10u),
        };
        const uint16_t from_mv = g_mock_snk_terms.mv != 0u ? g_mock_snk_terms.mv : 5000u;
        const uint16_t from_ma = g_mock_snk_terms.mv != 0u ? g_mock_snk_terms.ma : UINT16_MAX;
        g_mock_snk_moving_ma = to.mv > from_mv ? mock_min_ma(MOCK_SNK_STANDBY_MA, to.ma) : mock_min_ma(from_ma, to.ma);
        g_mock_snk_moving_to = to;
        g_mock_snk_moving = true;
        return;
    }
    if(type == PD_MSG_TYPE_PS_RDY && g_mock_snk_moving) {
        g_mock_snk_terms = g_mock_snk_moving_to;
        g_mock_snk_moving = false;
    }
}

static bool mock_mv_within(uint16_t mv, uint16_t target_mv) {
    const uint32_t tolerance_mv = (uint32_t)target_mv * 5u / 100u;
    return (uint32_t)mv + tolerance_mv >= target_mv && (uint32_t)mv <= (uint32_t)target_mv + tolerance_mv;
}

// A frame we sent: PS_RDY says the supply is where the transition put it.
static void mock_on_sent_frame(const uint8_t* fifos, size_t len) {
    if(len < 8u) {
        return;
    }
    g_mock_sent_hdr = (uint16_t)(fifos[6] | ((uint16_t)fifos[7] << 8));
    g_mock_sent_obj = len >= 12u ? (uint32_t)fifos[8] | ((uint32_t)fifos[9] << 8) | ((uint32_t)fifos[10] << 16) | ((uint32_t)fifos[11] << 24) : 0u;
    if(!mock_sent_is(PD_MSG_TYPE_PS_RDY, false)) {
        return;
    }
    mock_rail_follow();
    if(g_mock_sent_hdr & (1u << 8)) {
        mock_violation(g_mock_vbus_source_last && mock_mv_within(g_mock_vbus_mv, g_mock_rail_target_mv), "PS_RDY as source with VBUS off the supply's target");
    } else {
        mock_violation(!g_mock_vbus_source_last, "PS_RDY as sink with our supply on");
    }
}

static bool mock_gpio_read_int_n(void* ctx) {
    (void)ctx;
    return !g_mock_int_n_low && !sweep_int_latched();
}

// Once a PPM exists, use this and not mock_i2c_reset(): that one rewinds
// g_mock_time_ms, so an armed PE timer fires into a Hard Reset, and wipes the
// register file, VBUSOK included.
static void mock_txns_reset(void) {
    g_mock_txn_count = 0;
}

// The product's VBUS reading (config.vbus_read_mv): the rail, unless a test
// has it fail or lag. A lagging one converts VBUS once a round of
// `g_mock_adc_round_ms` and answers that conversion until the next.
static unsigned g_mock_adc_fails;
static uint32_t g_mock_adc_round_ms;
static uint16_t g_mock_adc_mv;
static uint32_t g_mock_adc_at_ms;
static bool mock_vbus_read_mv(void* ctx, uint16_t* mv) {
    (void)ctx;
    if(g_mock_adc_fails > 0u) {
        g_mock_adc_fails--;
        return false;
    }
    if(g_mock_adc_round_ms == 0u) {
        *mv = g_mock_vbus_mv;
        return true;
    }
    const uint32_t since = g_mock_time_ms - g_mock_adc_at_ms;
    if(since >= g_mock_adc_round_ms) {
        g_mock_adc_mv = g_mock_vbus_mv;
        g_mock_adc_at_ms += since - since % g_mock_adc_round_ms;
    }
    *mv = g_mock_adc_mv;
    return true;
}

// The reading lags by up to `round_ms`, answering `held_mv` until then.
static void mock_adc_lag(UcsiPpm* ppm, uint32_t round_ms, uint16_t held_mv) {
    ppm->config.vbus_read_mv = mock_vbus_read_mv;
    ppm->config.vbus_read_age_ms = (uint16_t)round_ms;
    g_mock_adc_round_ms = round_ms;
    g_mock_adc_mv = held_mv;
    g_mock_adc_at_ms = g_mock_time_ms;
}

static void mock_i2c_reset(void) {
    g_mock_adc_fails = 0u;
    g_mock_adc_round_ms = 0u;
    g_mock_vbus_leak_mv = 0u;
    mock_txns_reset();
    memset(g_mock_regs, 0, sizeof(g_mock_regs));
    g_mock_fifo_len = 0;
    g_mock_fifo_pos = 0;
    g_mock_time_ms = 0;
    g_mock_time_step_ms = 0;
    g_mock_vbus_source_refuses = false;
    g_mock_vbus_source_dead = false;
    g_mock_vbus_source_off_fails = 0;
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
    g_mock_write_fail_reg = 0xFFu;
    g_mock_write_fail_reg_count = 0;
    g_slow_cc_write_ms = 0u;
    g_refuse_host_cur_3a = false;
    g_mock_vbus_source_ons = 0;
    g_mock_comp_settle_ms = 0;
    g_mock_measure_at_ms = 0;
    g_mock_measure_before = 0;
    g_mock_read_fail_reg = 0xFFu;
    g_mock_read_fail_count = 0;
    g_mock_read_fail_ms = 0;
    g_mock_read_fail_skip = 0;
    g_mock_read_fail_after = 0;
    g_mock_addr_nack_reg = 0xFFu;
    g_mock_addr_nack_count = 0;
    g_mock_addr_nack_ms = 0;
    g_mock_vbus_mv = 5000;
    g_mock_psu_rail_lags = false;
    g_mock_psu_rail_delay_ms = 0;
    g_mock_rail_moving = false;
    g_mock_psu_refuses = false;
    g_mock_rail_target_mv = 0;
    g_mock_discharge_off_refusals = 0;
    g_mock_discharge_on_refusals = 0;
    g_mock_discharge_off_lies = 0;
    g_mock_discharge_off_ms = 0;
    g_mock_discharge_off_then = MockDischargeOffNothing;
    g_mock_vbus_discharge_last = false;
    mock_snk_terms_reset();
    g_mock_partner_pdo_count = 0;
    g_mock_own_snk_pdo_count = 0;
    g_mock_sent_hdr = 0;
    g_mock_sent_obj = 0;
}

static void mock_during_discharge_off(void) {
    g_mock_time_ms += g_mock_discharge_off_ms;
    const MockDischargeOffThen then = g_mock_discharge_off_then;
    g_mock_discharge_off_then = MockDischargeOffNothing;
    switch(then) {
    case MockDischargeOffVbusUp:
        g_mock_vbus_leak_mv = 0u;
        g_mock_vbus_mv = 5000u;
        g_mock_regs[Fusb302RegInterrupt] = 0x80u; // I_VBUSOK
        g_mock_int_n_low = true;
        break;
    case MockDischargeOffCcOpen:
        g_mock_regs[Fusb302RegStatus0] = 0x23u; // COMP, BC_LVL 0b11
        break;
    case MockDischargeOffCcBusy:
        g_mock_regs[Fusb302RegStatus0] = 0x43u; // ACTIVITY
        break;
    case MockDischargeOffReadFails:
        g_mock_read_fail_reg = Fusb302RegStatus0;
        g_mock_read_fail_count = 1;
        break;
    case MockDischargeOffNothing:
    default:
        break;
    }
}

static UcsiPpmStatus mock_i2c_write_fn(void* ctx, uint8_t addr, const uint8_t* data, size_t len) {
    (void)ctx;
    sweep_txns_wrap();
    if(g_mock_txn_count >= MOCK_I2C_MAX_TXNS) return UcsiPpmStatusInternal;
    if(sweep_txn_fails()) {
        return UcsiPpmStatusHalError;
    }
    // A one-byte write is the register address of a read.
    if(len == 1u && data[0] == g_mock_addr_nack_reg && g_mock_addr_nack_count > 0u) {
        g_mock_addr_nack_count--;
        g_mock_time_ms += g_mock_addr_nack_ms;
        return UcsiPpmStatusHalError;
    }
    if(len >= 2u && g_mock_write_fail_count > 0u) {
        g_mock_write_fail_count--;
        return UcsiPpmStatusHalError;
    }
    if(len >= 2u && data[0] == g_mock_write_fail_reg && g_mock_write_fail_reg_count > 0u) {
        g_mock_write_fail_reg_count--;
        return UcsiPpmStatusHalError;
    }
    if(len >= 2u && data[0] == Fusb302RegFifos && g_mock_fifos_nack_count > 0u) {
        g_mock_fifos_nack_count--;
        return UcsiPpmStatusHalError;
    }
    if(len >= 2u && data[0] == Fusb302RegFifos) {
        g_sweep_fifo_writes++;
        if(data[len - 1u] == FUSB302_TX_TOKEN_TXON) {
            mock_on_sent_frame(data, len);
        }
    }
    MockI2cTxn* t = &g_mock_txns[g_mock_txn_count++];
    t->is_write = true;
    t->addr = addr;
    t->len = (len > sizeof(t->data)) ? sizeof(t->data) : len;
    memcpy(t->data, data, t->len);
    // A two-byte write is a register store.
    if(len == 2u) {
        if(data[0] == Fusb302RegMeasure) {
            // Within a settle the comparator still answers for the first
            // setting before it, however many writes came since.
            if((uint32_t)(g_mock_time_ms - g_mock_measure_at_ms) >= g_mock_comp_settle_ms) {
                g_mock_measure_before = g_mock_regs[Fusb302RegMeasure];
            }
            g_mock_measure_at_ms = g_mock_time_ms;
        }
        g_mock_regs[data[0]] = data[1];
        // SW_RES, PD_RESET and RX_FLUSH empty the receive FIFO, as on the chip.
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
    mock_rail_follow();
    if(reg == g_mock_read_fail_reg && g_mock_read_fail_count > 0u && g_mock_read_fail_skip > 0u) {
        g_mock_read_fail_skip--;
    } else if(reg == g_mock_read_fail_reg && g_mock_read_fail_count > 0u) {
        g_mock_read_fail_count--;
        g_mock_time_ms += g_mock_read_fail_ms;
        // What the driver took before it failed is gone from the chip.
        if(reg == Fusb302RegFifos) {
            g_mock_fifo_pos += g_mock_read_fail_after;
        } else if(reg == Fusb302RegInterruptA && g_mock_read_fail_after != 0u) {
            g_mock_regs[Fusb302RegInterruptA] = 0u;
            g_mock_regs[Fusb302RegInterruptB] = 0u;
            g_mock_regs[Fusb302RegInterrupt] = 0u;
            g_mock_int_n_low = false;
        }
        return UcsiPpmStatusHalError;
    }
    if(sweep_txn_fails()) {
        return UcsiPpmStatusHalError;
    }
    if(reg == Fusb302RegFifos) {
        for(size_t i = 0; i < len; ++i) {
            data[i] = (g_mock_fifo_pos < g_mock_fifo_len) ? g_mock_fifo[g_mock_fifo_pos++] : 0u;
        }
    } else {
        for(size_t i = 0; i < len; ++i) {
            const uint8_t cur_reg = (uint8_t)((reg + (uint8_t)i) & 0xFFu);
            uint8_t value = g_mock_regs[cur_reg];
            // STATUS1.RX_EMPTY (bit 5) follows the FIFO queue.
            if(cur_reg == Fusb302RegStatus1) {
                if(g_mock_fifo_pos >= g_mock_fifo_len) {
                    value |= (uint8_t)(1u << 5);
                } else {
                    value &= (uint8_t)~(1u << 5);
                }
            }
            // STATUS0.COMP (bit 5) with the comparator on VBUS: 420 mV per MDAC
            // step (datasheet vMDACstepVBUS). On CC it stays what the test wrote.
            // Unsettled, it answers for the MEASURE before the last write.
            const uint8_t measure = (uint32_t)(g_mock_time_ms - g_mock_measure_at_ms) < g_mock_comp_settle_ms ? g_mock_measure_before : g_mock_regs[Fusb302RegMeasure];
            if(cur_reg == Fusb302RegStatus0 && (measure & (1u << 6))) {
                const uint32_t threshold_mv = ((uint32_t)(measure & 0x3Fu) + 1u) * 420u;
                if(g_mock_vbus_mv > threshold_mv) {
                    value |= (uint8_t)(1u << 5);
                } else {
                    value &= (uint8_t)~(1u << 5);
                }
            }
            // STATUS0.VBUSOK follows the rail (datasheet vVBUSthr, 4 V); an
            // interrupt for it is the test's to raise.
            if(cur_reg == Fusb302RegStatus0) {
                if(g_mock_vbus_mv >= MOCK_VBUSOK_MV) {
                    value |= 0x80u;
                } else {
                    value &= (uint8_t)~0x80u;
                }
            }
            data[i] = value;
            if(g_sweep_on && (cur_reg == Fusb302RegInterrupt || cur_reg == Fusb302RegInterruptA || cur_reg == Fusb302RegInterruptB)) {
                g_mock_regs[cur_reg] = 0u;
            }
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

static bool mock_any_write_to(uint8_t reg, uint8_t value) {
    for(size_t i = 0; i < g_mock_txn_count; ++i) {
        const MockI2cTxn* t = &g_mock_txns[i];
        if(t->is_write && t->len == 2u && t->data[0] == reg && t->data[1] == value) {
            return true;
        }
    }
    return false;
}

// For self-clearing command bits, where the full value depends on what the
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
    // As if the OPM enabled every notification. The mask filter has tests of
    // its own.
    ppm->notification_mask = 0xFFFFu;
    return ppm;
}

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
    // The phy init's read-modify-writes need defined bytes.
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

static bool stub_vbus_source(void* ctx, bool value) {
    (void)ctx;
    (void)value;
    return true;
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

static bool stub_no_alt_power(void* ctx) {
    (void)ctx;
    return false;
}

static void make_valid_config(UcsiPpmConfig* c) {
    memset(c, 0, sizeof(*c));
    c->time_ms = stub_time_ms;
    c->alert = stub_alert;
    c->i2c_read = stub_i2c_read;
    c->i2c_write = stub_i2c_write;
    c->gpio_write_vbus_source = stub_vbus_source;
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
    ucsi_ppm_free(ppm);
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

// Init holds a PDO list to what SET_PDOS does: every PDO a Fixed supply
// with a current.
static bool test_init_refuses_pdo_lists_set_pdos_refuses(void) {
    for(unsigned k = 0u; k < 3u; k++) {
        UcsiPpm* ppm = ucsi_ppm_alloc();
        UcsiPpmConfig cfg;
        make_valid_config(&cfg);
        cfg.source_current_step_ma = 40u;
        if(k == 0u) {
            cfg.source_caps.pdos[0] &= ~0x3FFu;
        } else if(k == 1u) {
            cfg.sink_caps.pdos[0] &= ~0x3FFu;
        } else {
            cfg.source_caps.pdos[1] = ucsi_ppm_pdo_fixed_source(9000, 2000, false, false, false, false) | (2u << 30);
            cfg.source_caps.count = 2u;
        }
        TEST_ASSERT(ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusInvalidConfig);
        ucsi_ppm_free(ppm);
    }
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
    TEST_ASSERT(ucsi_ppm_register_read(ppm, UCSI_PPM_REGFILE_SIZE - 1u, 2, buf) == UcsiPpmStatusInvalidArg);
    TEST_ASSERT(ucsi_ppm_register_read(ppm, UCSI_PPM_REGFILE_SIZE - 1u, 1, buf) == UcsiPpmStatusOk);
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
    // UCSI 3.0 in BCD, little-endian.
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
    TEST_ASSERT(ucsi_ppm_register_write(ppm, UCSI_PPM_REGFILE_SIZE - 1u, 2, buf) == UcsiPpmStatusInvalidArg);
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

    // Spans VERSION[2] and RESERVED1: one read-only byte refuses the whole write.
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

    // Spans RESERVED2 and MESSAGE_OUT[0]: the reserved byte is dropped, the rest lands.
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

    // 0x06 is GET_CAPABILITY: a write at CONTROL[0] dispatches it.
    uint8_t buf[1] = {0x06};
    TEST_ASSERT(ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, buf) == UcsiPpmStatusOk);

    uint8_t got;
    TEST_ASSERT(ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &got) == UcsiPpmStatusOk);
    TEST_ASSERT(got == 0x06);

    // Writes past CONTROL[0] do not dispatch.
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
    TEST_ASSERT(((pdo >> 10) & 0x3FFu) == 100u); // 50 mV units
    TEST_ASSERT((pdo & 0x3FFu) == 300u); // 10 mA units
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

    // UCSI 3.0 Table 4-3: with Reset Completed set, no other CCI bit may be.
    TEST_ASSERT(read_cci(ppm) == UCSI_PPM_CCI_RESET_COMPLETED);
    TEST_ASSERT(g_alert_count == 1);
    TEST_ASSERT(ppm->cmd_state == UcsiPpmCmdStateIdle);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_reset_clears_on_next_cmd(void) {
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
    cfg.supports_disabled_state = true;
    cfg.supports_usb_pd = true;
    cfg.supports_typec_current = true;
    cfg.power_source_other = true;
    cfg.supports_set_ccom = true;
    cfg.supports_pdo_details = true;
    cfg.connector_usb2_capable = true;
    ucsi_ppm_init(ppm, &cfg);
    // Without it the Command Completed alert is masked.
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
    TEST_ASSERT(bm_opt & (1u << 1)); // SET_POWER_LEVEL, always set (UCSI 3.0 Table 6-88)
    TEST_ASSERT(bm_opt & (1u << 4)); // PDO Details
    TEST_ASSERT(!(bm_opt & (1u << 14))); // Chunking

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

    // The 17-bit mask 0x12345 at CONTROL bits 16..32.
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

    uint8_t opcode = 0x99u; // past UCSI_PPM_OPCODE_MAX
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &opcode);

    const uint32_t cci = read_cci(ppm);
    TEST_ASSERT(cci & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(cci & UCSI_PPM_CCI_NOT_SUPPORTED);
    TEST_ASSERT(!(cci & UCSI_PPM_CCI_ERROR)); // Not Supported is not an Error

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
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);

    // GET_ALTERNATE_MODES, GET_CAM_SUPPORTED, SET_NEW_CAM, GET_PD_MESSAGE.
    // GET_CURRENT_CAM (0x0E) answers "none" instead:
    // test_cmd_get_current_cam_reports_none.
    const uint8_t opcodes[] = {0x0Cu, 0x0Du, 0x0Fu, 0x15u};
    for(size_t i = 0; i < sizeof(opcodes) / sizeof(opcodes[0]); ++i) {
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

    // The acknowledged indicators are gone, but Acknowledge Command (UCSI 3.0
    // Table 4-3 bit 29) is set and always notified: the Linux ucsi driver
    // blocks on it after every ACK.
    TEST_ASSERT(read_cci(ppm) == UCSI_PPM_CCI_ACK_COMMAND);
    TEST_ASSERT(ppm->cmd_state == UcsiPpmCmdStateIdle);
    TEST_ASSERT(g_alert_count == 1);

    uint8_t getcap2 = UCSI_PPM_OPCODE_GET_CAPABILITY;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &getcap2);
    TEST_ASSERT((read_cci(ppm) & UCSI_PPM_CCI_ACK_COMMAND) == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_ack_cc_ci_in_idle_completes(void) {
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

    // Nothing was pending, yet the ACK still completes and is notified.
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

    uint8_t getcap = UCSI_PPM_OPCODE_GET_CAPABILITY;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &getcap);
    TEST_ASSERT(ppm->cmd_state == UcsiPpmCmdStateWaitForAck);

    ppm->notification_mask = 0xDEADu;

    TEST_ASSERT(ucsi_ppm_reset(ppm) == UcsiPpmStatusOk);
    TEST_ASSERT(ppm->cmd_state == UcsiPpmCmdStateIdle);
    TEST_ASSERT(ppm->notification_mask == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// CC Operation Mode, 4 bits at CONTROL bits 23..26.
static void pack_cc_op_mode(uint8_t* ctrl_byte2, uint8_t* ctrl_byte3, uint8_t bits) {
    *ctrl_byte2 = (uint8_t)(1u | ((bits & 0x01u) << 7)); // connector 1, then bit 23
    *ctrl_byte3 = (uint8_t)((*ctrl_byte3 & 0xF8u) | ((bits >> 1) & 0x07u));
}

// The 3-bit role field of SET_UOR and SET_PDR at CONTROL bits 23..25.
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

    // Of several modes the most capable wins (docs/ucsi-commands.md §7 SET_CCOM).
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

    // Accept Swaps (bit 2) clear.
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

    // Both Initiate bits.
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

    // Initiate Sink with Accept Swaps clear: an all-zero role is invalid, so
    // an Initiate bit has to carry the flag. Without a contract the swap fails
    // (UCSI 3.0 §6.5.10), but Accept Swaps is stored first and survives.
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
    cfg.source_caps.pdos[1] = ucsi_ppm_pdo_fixed_source(9000, 2000, true, false, true, true);
    cfg.source_caps.count = 2;
    ucsi_ppm_init(ppm, &cfg);

    uint8_t payload[7] = {0};
    payload[1] = 1u; // connector 1
    payload[2] = 0x00u; // PDO offset
    payload[3] = (uint8_t)((1u & 0x03u) | (1u << 2)); // the field is the count minus one: two PDOs, source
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

    uint8_t payload[7] = {0};
    payload[1] = 1u; // connector 1
    payload[3] = 0x00u; // one PDO, sink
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

    // Partner PDOs with nothing attached (docs/ucsi-commands.md §3).
    uint8_t payload[7] = {0};
    payload[1] = 0x81u; // connector 1, Partner PDO bit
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
    // The Linux ucsi driver counts the PDOs by Data Length and asks for the
    // next four whenever four came back: no zero padding, nothing past the end.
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

    // Offset plus count past SPR_MAX_PDO_COUNT.
    uint8_t payload[7] = {0};
    payload[1] = 1u; // connector 1
    payload[2] = 6u; // PDO offset
    payload[3] = (uint8_t)(3u | (1u << 2)); // four PDOs, source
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

    // Nothing attached: every field is 0.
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
    // Error Information survives the ACK of the failed command: the Linux
    // ucsi driver acknowledges first and sends GET_ERROR_STATUS after
    // (docs/ucsi-commands.md §3).
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);

    write_control_connector_1(ppm);
    uint8_t op = UCSI_PPM_OPCODE_SET_PDR; // role 0: Invalid Command Specific Parameters
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_INVALID_CMD_PARAMS);

    uint8_t ack_byte = UCSI_PPM_ACK_CC_CI_COMMAND_COMPLETED_ACK;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 2, 1, &ack_byte);
    uint8_t ack_op = UCSI_PPM_OPCODE_ACK_CC_CI;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &ack_op);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_INVALID_CMD_PARAMS);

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

    const Fusb302ResetRegBits sw_reset = {.sw_reset = 1};
    TEST_ASSERT(mock_any_write_to(Fusb302RegReset, *(const uint8_t*)&sw_reset));

    const Fusb302PowerRegBits all_on = {.pwr = 0b1111};
    TEST_ASSERT(mock_any_write_to(Fusb302RegPower, *(const uint8_t*)&all_on));

    // The mask values themselves are not pinned.
    TEST_ASSERT(g_mock_regs[Fusb302RegMask] != 0u);
    TEST_ASSERT(g_mock_regs[Fusb302RegMaskA] != 0u);
    const uint8_t c0 = g_mock_regs[Fusb302RegControl0];
    const Fusb302Control0RegBits c0_bits = *((const Fusb302Control0RegBits*)&c0);
    TEST_ASSERT(c0_bits.int_mask == 0);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_init_order_reset_first(void) {
    // SW_RESET comes first, or it wipes the registers programmed before it.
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

    TEST_ASSERT(v_struct.toggle == 1);
    TEST_ASSERT(v_struct.mode == 0b01u); // DRP
    TEST_ASSERT(v_struct.tog_save_pwr == 0b01u); // 40 ms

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

    const Fusb302Control2RegBits pre = {.toggle = 1, .mode = 0b01, .tog_save_pwr = 0b01};
    g_mock_regs[Fusb302RegControl2] = *(const uint8_t*)&pre;

    ucsi_ppm_phy_stop_toggle(ppm);

    const uint8_t after = g_mock_regs[Fusb302RegControl2];
    const Fusb302Control2RegBits after_bits = *((const Fusb302Control2RegBits*)&after);
    TEST_ASSERT(after_bits.toggle == 0);
    TEST_ASSERT(after_bits.mode == 0b01u);
    TEST_ASSERT(after_bits.tog_save_pwr == 0b01u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_set_rp_current(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();

    g_mock_regs[Fusb302RegControl0] = 0x00u;
    TEST_ASSERT(ucsi_ppm_phy_set_host_cur(ppm, UcsiPpmRpCurrent3A) == UcsiPpmStatusOk);
    {
        const uint8_t v = g_mock_regs[Fusb302RegControl0];
        const Fusb302Control0RegBits b = *((const Fusb302Control0RegBits*)&v);
        TEST_ASSERT(b.host_cur == 0b11u); // 330 µA, 3 A
    }

    ucsi_ppm_phy_set_host_cur(ppm, UcsiPpmRpCurrent1A5);
    {
        const uint8_t v = g_mock_regs[Fusb302RegControl0];
        const Fusb302Control0RegBits b = *((const Fusb302Control0RegBits*)&v);
        TEST_ASSERT(b.host_cur == 0b10u); // 180 µA, 1.5 A
    }

    ucsi_ppm_phy_set_host_cur(ppm, UcsiPpmRpCurrentUsbDefault);
    {
        const uint8_t v = g_mock_regs[Fusb302RegControl0];
        const Fusb302Control0RegBits b = *((const Fusb302Control0RegBits*)&v);
        TEST_ASSERT(b.host_cur == 0b01u); // 80 µA, USB Default
    }

    // The detach comparator moves with Rp: each Rp gets its own threshold inside
    // the window of Type-C R2.5 Table 4-37 (docs/protocol.md §2). MEAS_VBUS must
    // stay 0 or the comparator watches VBUS instead of CC.
    {
        const struct {
            UcsiPpmRpCurrent rp;
            uint8_t mdac;
        } cases[] = {
            {UcsiPpmRpCurrent3A, 54u},
            {UcsiPpmRpCurrent1A5, 32u},
            {UcsiPpmRpCurrentUsbDefault, 31u},
        };
        for(size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
            TEST_ASSERT(ucsi_ppm_phy_set_cc_threshold(ppm, cases[i].rp) == UcsiPpmStatusOk);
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

    // Sink pull-downs on, to see them survive.
    const Fusb302Switches0RegBits pre0 = {.pdwn1 = 1, .pdwn2 = 1};
    g_mock_regs[Fusb302RegSwitches0] = *(const uint8_t*)&pre0;
    g_mock_regs[Fusb302RegSwitches1] = 0u;

    TEST_ASSERT(ucsi_ppm_phy_lock_polarity(ppm, UcsiPpmPhyCc1) == UcsiPpmStatusOk);

    const uint8_t sw0 = g_mock_regs[Fusb302RegSwitches0];
    const Fusb302Switches0RegBits sw0_bits = *((const Fusb302Switches0RegBits*)&sw0);
    TEST_ASSERT(sw0_bits.meas_cc1 == 1);
    TEST_ASSERT(sw0_bits.meas_cc2 == 0);
    TEST_ASSERT(sw0_bits.pdwn1 == 1);
    TEST_ASSERT(sw0_bits.pdwn2 == 1);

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
    TEST_ASSERT(c3_bits.n_retries == 0b10u);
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
    const Fusb302Status0RegBits s0 = {.vbusok = 1, .bc_lvl = 0b10};
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;
    const Fusb302InterruptARegBits inta = {.i_tx_sent = 1};
    g_mock_regs[Fusb302RegInterruptA] = *(const uint8_t*)&inta;
    const Fusb302InterruptBRegBits intb = {.i_gcrc_sent = 1};
    g_mock_regs[Fusb302RegInterruptB] = *(const uint8_t*)&intb;

    Collected c = {0};
    ucsi_ppm_phy_pump(ppm, collect_event, &c);

    // I_GCRCSENT means a frame arrived and was acknowledged: MessageRx.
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
    TEST_ASSERT(ucsi_ppm_phy_arm_vbus_compare(ppm, 4500u) == UcsiPpmStatusOk);
    TEST_ASSERT(ucsi_ppm_phy_read_comp(ppm, &above) == UcsiPpmStatusOk);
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

    g_mock_vbus_mv = 4000u;

    bool above = true;
    TEST_ASSERT(ucsi_ppm_phy_arm_vbus_compare(ppm, 4500u) == UcsiPpmStatusOk);
    TEST_ASSERT(ucsi_ppm_phy_read_comp(ppm, &above) == UcsiPpmStatusOk);
    TEST_ASSERT(above == false);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_measure_vbus_threshold_mdac_calc(void) {
    // 420 mV per step, the code one-based: datasheet Table 20 maps 00_0000 to
    // 420 mV. The lowest threshold not below the voltage asked for is picked.
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();

    // vSafe5V.
    TEST_ASSERT(ucsi_ppm_phy_arm_vbus_compare(ppm, 4500u) == UcsiPpmStatusOk);
    {
        const uint8_t m = g_mock_regs[Fusb302RegMeasure];
        const Fusb302MeasureRegBits b = *((const Fusb302MeasureRegBits*)&m);
        TEST_ASSERT(b.mdac == 10u);
    }

    // vSafe0V.
    TEST_ASSERT(ucsi_ppm_phy_arm_vbus_compare(ppm, 800u) == UcsiPpmStatusOk);
    {
        const uint8_t m = g_mock_regs[Fusb302RegMeasure];
        const Fusb302MeasureRegBits b = *((const Fusb302MeasureRegBits*)&m);
        TEST_ASSERT(b.mdac == 1u);
    }

    // An exact multiple of the step must not round up a whole step.
    TEST_ASSERT(ucsi_ppm_phy_arm_vbus_compare(ppm, 20160u) == UcsiPpmStatusOk);
    {
        const uint8_t m = g_mock_regs[Fusb302RegMeasure];
        const Fusb302MeasureRegBits b = *((const Fusb302MeasureRegBits*)&m);
        TEST_ASSERT(b.mdac == 47u);
    }

    // Below one full step there is no lower code to pick.
    TEST_ASSERT(ucsi_ppm_phy_arm_vbus_compare(ppm, 100u) == UcsiPpmStatusOk);
    {
        const uint8_t m = g_mock_regs[Fusb302RegMeasure];
        const Fusb302MeasureRegBits b = *((const Fusb302MeasureRegBits*)&m);
        TEST_ASSERT(b.mdac == 0u);
    }

    // Past the 6-bit field: clamped.
    TEST_ASSERT(ucsi_ppm_phy_arm_vbus_compare(ppm, 30000u) == UcsiPpmStatusOk);
    {
        const uint8_t m = g_mock_regs[Fusb302RegMeasure];
        const Fusb302MeasureRegBits b = *((const Fusb302MeasureRegBits*)&m);
        TEST_ASSERT(b.mdac == 0x3Fu);
    }

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_read_comp_null_out(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    TEST_ASSERT(ucsi_ppm_phy_read_comp(ppm, NULL) == UcsiPpmStatusInvalidArg);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_arm_vbus_compare(void) {
    // Programs MEASURE and never reads STATUS0: COMP is read a settle later
    // (ucsi_ppm_cmp.c).
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();

    TEST_ASSERT(ucsi_ppm_phy_arm_vbus_compare(ppm, 4500u) == UcsiPpmStatusOk);
    const uint8_t measure = g_mock_regs[Fusb302RegMeasure];
    const Fusb302MeasureRegBits m_bits = *((const Fusb302MeasureRegBits*)&measure);
    TEST_ASSERT(m_bits.meas_vbus == 1);
    TEST_ASSERT(m_bits.mdac == 10u);

    for(size_t i = 0; i < g_mock_txn_count; ++i) {
        const MockI2cTxn* t = &g_mock_txns[i];
        if(t->is_write && t->len == 1u) {
            TEST_ASSERT(t->data[0] != Fusb302RegStatus0);
        }
    }

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_read_cc_sample(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();

    UcsiPpmPhyCcSample cc;
    const Fusb302Status0RegBits s0a = {.bc_lvl = 0b10, .comp = 1, .vbusok = 1};
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0a;
    TEST_ASSERT(ucsi_ppm_phy_read_cc_sample(ppm, &cc) == UcsiPpmStatusOk);
    TEST_ASSERT(cc.bc_lvl == 0b10u && cc.comp_above && cc.vbus_ok && !cc.busy);

    const Fusb302Status0RegBits s0b = {.bc_lvl = 0b11, .activity = 1};
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0b;
    TEST_ASSERT(ucsi_ppm_phy_read_cc_sample(ppm, &cc) == UcsiPpmStatusOk);
    TEST_ASSERT(cc.bc_lvl == 0b11u && cc.busy);

    ucsi_ppm_free(ppm);
    return true;
}

// A frame in the TX FIFO: four SOP tokens, PACKSYM, the payload (header and
// objects), then JAM_CRC, EOP, TXOFF, TXON.
#define TEST_TX_PAYLOAD_LEN(objects) (2u + 4u * (objects))
#define TEST_TX_FRAME_LEN(objects)   (4u + 1u + TEST_TX_PAYLOAD_LEN(objects) + 4u)

// A FIFOS burst that starts a transmission: it ends in TXON. A GoodCRC
// staged in the FIFO for later ends in TXOFF, and firing it is a CONTROL0
// write, so it never counts as a frame sent.
static bool mock_txn_is_tx_frame(const MockI2cTxn* t) {
    return t->is_write && t->len > 2u && t->data[0] == Fusb302RegFifos && t->data[t->len - 1u] == FUSB302_TX_TOKEN_TXON;
}

static bool mock_txn_is_staged_frame(const MockI2cTxn* t) {
    return t->is_write && t->len > 7u && t->data[0] == Fusb302RegFifos && t->data[t->len - 1u] == FUSB302_TX_TOKEN_TXOFF;
}

// The first frame sent, or -1.
static int mock_find_fifo_burst(void) {
    for(size_t i = 0; i < g_mock_txn_count; ++i) {
        if(mock_txn_is_tx_frame(&g_mock_txns[i])) {
            return (int)i;
        }
    }
    return -1;
}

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

static bool check_trailer(const uint8_t* fifo, size_t len) {
    if(len < 4u) return false;
    return fifo[len - 4u] == FUSB302_TX_TOKEN_JAMCRC && fifo[len - 3u] == FUSB302_TX_TOKEN_EOP && fifo[len - 2u] == FUSB302_TX_TOKEN_TXOFF &&
           fifo[len - 1u] == FUSB302_TX_TOKEN_TXON;
}

static bool test_phy_send_message_control(void) {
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
    TEST_ASSERT(fifo_len == TEST_TX_FRAME_LEN(0u));

    TEST_ASSERT(check_sop_tokens(fifo, UcsiPpmPhySopTypeSop));
    // PACKSYM carries the byte count: the header only.
    TEST_ASSERT(fifo[4] == (uint8_t)(FUSB302_TX_TOKEN_PACKSYM | TEST_TX_PAYLOAD_LEN(0u)));
    TEST_ASSERT(fifo[5] == 0x03u);
    TEST_ASSERT(fifo[6] == 0x03u);
    TEST_ASSERT(check_trailer(fifo, fifo_len));

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_send_message_one_object(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();

    const UcsiPpmPhyPdMsg msg = {
        .sop_type = UcsiPpmPhySopTypeSop,
        .header = 0x0042u, // the NDO field is overwritten
        .objects = {0x12345678u},
        .object_count = 1,
    };
    TEST_ASSERT(ucsi_ppm_phy_send_message(ppm, &msg) == UcsiPpmStatusOk);

    const int idx = mock_find_fifo_burst();
    TEST_ASSERT(idx >= 0);
    const uint8_t* fifo = &g_mock_txns[idx].data[1];
    const size_t fifo_len = g_mock_txns[idx].len - 1u;
    TEST_ASSERT(fifo_len == TEST_TX_FRAME_LEN(1u));

    TEST_ASSERT(check_sop_tokens(fifo, UcsiPpmPhySopTypeSop));
    TEST_ASSERT(fifo[4] == (uint8_t)(FUSB302_TX_TOKEN_PACKSYM | TEST_TX_PAYLOAD_LEN(1u)));
    const uint16_t expected_hdr = (uint16_t)(0x0042u | (1u << 12));
    TEST_ASSERT(fifo[5] == (uint8_t)(expected_hdr & 0xFFu));
    TEST_ASSERT(fifo[6] == (uint8_t)((expected_hdr >> 8) & 0xFFu));
    TEST_ASSERT(fifo[7] == 0x78u);
    TEST_ASSERT(fifo[8] == 0x56u);
    TEST_ASSERT(fifo[9] == 0x34u);
    TEST_ASSERT(fifo[10] == 0x12u);
    TEST_ASSERT(check_trailer(fifo, fifo_len));

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_send_message_three_objects(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();

    const UcsiPpmPhyPdMsg msg = {
        .sop_type = UcsiPpmPhySopTypeSop,
        .header = 0x0001u, // Source_Capabilities
        .objects = {0xAABBCCDDu, 0x11223344u, 0xDEADBEEFu},
        .object_count = 3,
    };
    TEST_ASSERT(ucsi_ppm_phy_send_message(ppm, &msg) == UcsiPpmStatusOk);

    const int idx = mock_find_fifo_burst();
    const uint8_t* fifo = &g_mock_txns[idx].data[1];
    const size_t fifo_len = g_mock_txns[idx].len - 1u;
    TEST_ASSERT(fifo_len == TEST_TX_FRAME_LEN(3u));
    TEST_ASSERT(fifo[4] == (uint8_t)(FUSB302_TX_TOKEN_PACKSYM | TEST_TX_PAYLOAD_LEN(3u)));

    const uint16_t expected_hdr = (uint16_t)(0x0001u | (3u << 12));
    TEST_ASSERT(fifo[5] == (uint8_t)(expected_hdr & 0xFFu));
    TEST_ASSERT(fifo[6] == (uint8_t)((expected_hdr >> 8) & 0xFFu));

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
    TEST_ASSERT(((hdr >> 12) & 0x07u) == 2u); // NDO
    TEST_ASSERT((hdr & ~0x7000u) == 0x0042u);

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
    msg.sop_type = (UcsiPpmPhySopType)99;
    TEST_ASSERT(ucsi_ppm_phy_send_message(ppm, &msg) == UcsiPpmStatusInvalidArg);

    ucsi_ppm_free(ppm);
    return true;
}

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
    // The chip checks the CRC before the FIFO; the reader only skips it.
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
    const Fusb302Status1RegBits s1 = {.rx_empty = 1};
    g_mock_regs[Fusb302RegStatus1] = *(const uint8_t*)&s1;

    UcsiPpmPhyPdMsg msg;
    bool received = true;
    TEST_ASSERT(ucsi_ppm_phy_recv_message(ppm, &msg, &received) == UcsiPpmStatusOk);
    TEST_ASSERT(received == false);
    TEST_ASSERT(g_mock_fifo_pos == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_recv_sop_control(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();
    g_mock_regs[Fusb302RegStatus1] = 0u;

    // Accept, no data objects.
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
    // Token, header and CRC all consumed.
    TEST_ASSERT(g_mock_fifo_pos == n);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_phy_recv_sop_one_object(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ucsi_ppm_phy_init(ppm);
    mock_i2c_reset();
    g_mock_regs[Fusb302RegStatus1] = 0u;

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
    TEST_ASSERT(g_mock_fifo_pos == n);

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
    TEST_ASSERT(g_mock_fifo_pos == n);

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
    // Only the top 3 bits of the token byte name the SOP type.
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
    // Two messages can stack in the FIFO between I_GCRCSENT events.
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
    // Header and objects follow the four SOP tokens and PACKSYM.
    const size_t payload_len = 2u + 4u * sent.object_count;

    mock_i2c_reset();
    g_mock_regs[Fusb302RegStatus1] = 0u;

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
    UcsiPpm* ppm = ucsi_ppm_alloc();
    mock_i2c_reset();

    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    cfg.i2c_read = mock_i2c_read_fn;
    cfg.i2c_write = mock_i2c_write_fn;

    TEST_ASSERT(ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusOk);

    const Fusb302ResetRegBits expected = {.sw_reset = 1};
    TEST_ASSERT(mock_any_write_to(Fusb302RegReset, *(const uint8_t*)&expected));
    const Fusb302PowerRegBits power = {.pwr = 0b1111};
    TEST_ASSERT(mock_any_write_to(Fusb302RegPower, *(const uint8_t*)&power));

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_wireup_init_refuses_a_config_without_i2c_write(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    cfg.i2c_write = (UcsiPpmI2cWriteFn)NULL;
    TEST_ASSERT(ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusInvalidConfig);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_wireup_deinit_drops_terminations(void) {
    UcsiPpm* ppm = mock_make_ppm();
    mock_i2c_reset();

    TEST_ASSERT(ucsi_ppm_deinit(ppm) == UcsiPpmStatusOk);
    // Terminations open, AUTO_CRC off, toggle stopped.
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
    // notify_* may run in an ISR: no I2C.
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

    TEST_ASSERT(ppm->pending_flags == 0u);
    TEST_ASSERT(ucsi_ppm_tick(ppm) == UcsiPpmStatusOk);
    TEST_ASSERT(g_mock_txn_count == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

#include "ucsi_ppm_tc.h"

// mock_make_ppm with another CC operation mode, and the INT_N read wired in.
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
    // As in mock_make_ppm.
    ppm->notification_mask = 0xFFFFu;
    return ppm;
}

static void simulate_toggle_done(UcsiPpm* ppm, uint8_t togss) {
    g_mock_regs[Fusb302RegInterrupt] = 0;
    g_mock_regs[Fusb302RegInterruptB] = 0;
    const Fusb302InterruptARegBits inta = {.i_tog_done = 1};
    g_mock_regs[Fusb302RegInterruptA] = *(const uint8_t*)&inta;
    const Fusb302Status1ARegBits s1a = {.togss = togss};
    g_mock_regs[Fusb302RegStatus1A] = *(const uint8_t*)&s1a;
    // A source TOGSS gets BC_LVL 0b10, an Rd tc_try_commit_attached accepts.
    // Tests of a bad settle overwrite STATUS0 after this call.
    if(togss == FUSB302_STATUS1A_TOGSS_SRCON_CC1 || togss == FUSB302_STATUS1A_TOGSS_SRCON_CC2) {
        Fusb302Status0RegBits s0 =
            *((const Fusb302Status0RegBits*)&g_mock_regs[Fusb302RegStatus0]);
        s0.bc_lvl = 0b10u;
        g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;
    }
    ucsi_ppm_notify_fusb302_irq(ppm);
    ucsi_ppm_tick(ppm);
}

// A VBUS-OK interrupt alone, the rail where it was: a glitch.
static void simulate_vbus_ok_irq_only(UcsiPpm* ppm) {
    g_mock_regs[Fusb302RegInterruptA] = 0;
    g_mock_regs[Fusb302RegInterruptB] = 0;
    const Fusb302InterruptRegBits intr = {.i_vbusok = 1};
    g_mock_regs[Fusb302RegInterrupt] = *(const uint8_t*)&intr;
    ucsi_ppm_notify_fusb302_irq(ppm);
    ucsi_ppm_tick(ppm);
}

// The rail crosses VBUS-OK's threshold and the interrupt says so.
static void simulate_vbus_changed(UcsiPpm* ppm, bool vbus_ok) {
    if(!vbus_ok) {
        mock_snk_terms_reset();
    }
    if(vbus_ok != (g_mock_vbus_mv >= MOCK_VBUSOK_MV)) {
        g_mock_vbus_mv = vbus_ok ? 5000u : 0u;
    }
    g_mock_regs[Fusb302RegInterruptA] = 0;
    g_mock_regs[Fusb302RegInterruptB] = 0;
    const Fusb302InterruptRegBits intr = {.i_vbusok = 1};
    g_mock_regs[Fusb302RegInterrupt] = *(const uint8_t*)&intr;
    // The other STATUS0 bits stay: tc_try_commit_attached reads BC_LVL.
    Fusb302Status0RegBits s0 = *((const Fusb302Status0RegBits*)&g_mock_regs[Fusb302RegStatus0]);
    s0.vbusok = vbus_ok ? 1u : 0u;
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;
    ucsi_ppm_notify_fusb302_irq(ppm);
    ucsi_ppm_tick(ppm);
}

// STATUS0 is left holding only `bc_lvl`: VBUSOK and COMP are cleared.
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

// The comparator is the source's detach detector (handle_comp_changed).
static void simulate_comp_changed(UcsiPpm* ppm, bool comp_above) {
    g_mock_regs[Fusb302RegInterruptA] = 0;
    g_mock_regs[Fusb302RegInterruptB] = 0;
    const Fusb302InterruptRegBits intr = {.i_comp_chng = 1};
    g_mock_regs[Fusb302RegInterrupt] = *(const uint8_t*)&intr;
    // Only COMP moves: a sink that reads BC_LVL after a swap would otherwise
    // find no Rp.
    Fusb302Status0RegBits s0 = *((const Fusb302Status0RegBits*)&g_mock_regs[Fusb302RegStatus0]);
    s0.comp = comp_above ? 1u : 0u;
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;
    ucsi_ppm_notify_fusb302_irq(ppm);
    ucsi_ppm_tick(ppm);
    // An edge while the comparator settles from an Rp write is decided by
    // the read at the settle's end, which the worker's timer brings.
    for(unsigned i = 0u; i < 4u && mock_cmp_busy(ppm); i++) {
        g_mock_time_ms += 2u;
        ucsi_ppm_tick(ppm);
    }
}

// Load the frame with mock_fifo_load first.
static void simulate_message_rx_event(UcsiPpm* ppm) {
    g_mock_regs[Fusb302RegInterrupt] = 0;
    g_mock_regs[Fusb302RegInterruptA] = 0;
    const Fusb302InterruptBRegBits intb = {.i_gcrc_sent = 1};
    g_mock_regs[Fusb302RegInterruptB] = *(const uint8_t*)&intb;
    ucsi_ppm_notify_fusb302_irq(ppm);
    ucsi_ppm_tick(ppm);
}

// MessageID is header bits 11:9.
static uint16_t make_header_with_msg_id(uint16_t base, uint8_t msg_id) {
    return (uint16_t)((base & ~(0x07u << 9)) | ((uint16_t)(msg_id & 0x07u) << 9));
}

static UcsiPpm* mock_attach(bool as_src) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    g_mock_time_ms = 0;
    // A source meets a VBUS at vSafe0V and brings its own up at the commit.
    if(as_src) {
        g_mock_vbus_mv = 0u;
    }
    simulate_toggle_done(ppm, as_src ? FUSB302_STATUS1A_TOGSS_SRCON_CC1 : FUSB302_STATUS1A_TOGSS_SNKON_CC1);
    g_mock_time_ms = 10;
    if(!as_src) {
        simulate_vbus_changed(ppm, true);
    }
    g_mock_time_ms = 150;
    ucsi_ppm_tick(ppm);
    return ppm;
}

static bool test_cmd_get_cable_property_reports_the_type_c_floor(void) {
    UcsiPpm* ppm = mock_attach(false);

    uint8_t payload[7] = {0};
    payload[1] = 1u; // connector 1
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
    TEST_ASSERT(c2_bits.toggle == 0);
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

    const uint8_t sw0 = g_mock_regs[Fusb302RegSwitches0];
    const Fusb302Switches0RegBits sw0_bits = *((const Fusb302Switches0RegBits*)&sw0);
    TEST_ASSERT(sw0_bits.meas_cc1 == 1);
    TEST_ASSERT(sw0_bits.meas_cc2 == 0);
    const uint8_t sw1 = g_mock_regs[Fusb302RegSwitches1];
    const Fusb302Switches1RegBits sw1_bits = *((const Fusb302Switches1RegBits*)&sw1);
    TEST_ASSERT(sw1_bits.tx_cc1 == 1);
    TEST_ASSERT(sw1_bits.tx_cc2 == 0);

    const uint8_t c0 = g_mock_regs[Fusb302RegControl0];
    const Fusb302Control0RegBits c0_bits = *((const Fusb302Control0RegBits*)&c0);
    TEST_ASSERT(c0_bits.host_cur == 0b11u); // make_valid_config sets 3A

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_toggle_stops_on_rd_only(void) {
    // An empty e-marked cable presents Ra on one pin. Ra alone is not an
    // attach for a source (Type-C R2.5 §4.5.2.2.7.2), yet with TOG_RD_ONLY
    // clear the chip settles on it as SRC over and over.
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
    // CC at once.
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
    // Rp current is source-only: the sink path must leave it alone.
    const Fusb302Control0RegBits seed = {.host_cur = 0b01u};
    g_mock_regs[Fusb302RegControl0] = *(const uint8_t*)&seed;

    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SNKON_CC1);

    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachWait);
    TEST_ASSERT(ppm->tc_orientation == (int)UcsiPpmPhyCc1);
    TEST_ASSERT(ppm->tc_role_is_src == false);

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
    // Audio Accessory is not supported.
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    mock_i2c_reset();

    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_AUDIO_ACCESSORY);

    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);
    const uint8_t c2 = g_mock_regs[Fusb302RegControl2];
    const Fusb302Control2RegBits c2_bits = *((const Fusb302Control2RegBits*)&c2);
    TEST_ASSERT(c2_bits.toggle == 1);

    ucsi_ppm_free(ppm);
    return true;
}

// docs/type-c.md §10: the re-arm is a configuration write like any other.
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
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    mock_i2c_reset();
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachWait);

    const uint8_t sw0_before = g_mock_regs[Fusb302RegSwitches0];
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC2);

    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachWait);
    TEST_ASSERT(ppm->tc_orientation == (int)UcsiPpmPhyCc1);
    TEST_ASSERT(g_mock_regs[Fusb302RegSwitches0] == sw0_before);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_deinit_stops_toggle(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    mock_i2c_reset();

    TEST_ASSERT(ucsi_ppm_deinit(ppm) == UcsiPpmStatusOk);

    TEST_ASSERT(g_mock_regs[Fusb302RegControl2] == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_attach_wait_src_does_not_raise_vbus_yet(void) {
    // VBUS goes on at the commit, not at TOGGLE_DONE: driven during the
    // debounce it leaks into CC sense and corrupts BC_LVL.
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

    // Too early to commit.
    g_mock_time_ms = 10;
    TEST_ASSERT(ucsi_ppm_tick(ppm) == UcsiPpmStatusOk);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachWait);

    // Past UCSI_PPM_TC_CC_DEBOUNCE_MS.
    g_mock_time_ms = 110;
    TEST_ASSERT(ucsi_ppm_tick(ppm) == UcsiPpmStatusOk);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc);

    const uint8_t sw1 = g_mock_regs[Fusb302RegSwitches1];
    const Fusb302Switches1RegBits sw1_bits = *((const Fusb302Switches1RegBits*)&sw1);
    TEST_ASSERT(sw1_bits.auto_crc == 1);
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
    // A charger plugged in before boot leaves STATUS0.VBUSOK high with no
    // I_VBUSOK edge: the sink commit has to read the level, or AttachWait
    // times out on every boot into a charger.
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    mock_i2c_reset();
    g_mock_time_ms = 0;

    const Fusb302Status0RegBits s0 = {.vbusok = 1u};
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;

    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SNKON_CC1);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachWait);

    g_mock_time_ms = 150;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSnk);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_attach_no_vbus_stays_attach_wait(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    mock_i2c_reset();
    g_mock_time_ms = 0;
    g_mock_vbus_mv = 0u;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SNKON_CC1);

    // Past the debounce, short of UCSI_PPM_TC_ATTACH_WAIT_TIMEOUT_MS
    // (test_tc_attach_wait_timeout_restarts_toggle).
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
    simulate_vbus_ok_irq_only(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachWait);

    g_mock_time_ms = 50;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachWait);

    // Just past UCSI_PPM_TC_CC_DEBOUNCE_MS.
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

    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_deinit_drops_vbus_source(void) {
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
    const uint8_t c2 = g_mock_regs[Fusb302RegControl2];
    const Fusb302Control2RegBits c2_bits = *((const Fusb302Control2RegBits*)&c2);
    TEST_ASSERT(c2_bits.toggle == 1);
    const uint8_t sw1 = g_mock_regs[Fusb302RegSwitches1];
    const Fusb302Switches1RegBits sw1_bits = *((const Fusb302Switches1RegBits*)&sw1);
    TEST_ASSERT(sw1_bits.auto_crc == 0);

    ucsi_ppm_free(ppm);
    return true;
}

// AttachedSnk with the source's Rp at 1.5 A, so CC says the partner is still
// there: the state a Hard Reset happens in, unlike an unplug. mock_attach
// leaves the clock at 150 ms; everything here moves forward from it.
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

    g_mock_time_ms = 800; // still inside the wait
    simulate_vbus_changed(ppm, true);

    g_mock_time_ms = 4000; // well past it: the deadline was cancelled
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSnk);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_snk_detach_when_vbus_never_returns(void) {
    // Rp still present: wait for VBUS, but not forever.
    UcsiPpm* ppm = mock_attach_snk_with_rp();

    g_mock_time_ms = 300;
    simulate_vbus_changed(ppm, false);
    // A source that uses all of tSafe0V, tSrcRecover and tSrcTurnOn is
    // still inside the wait.
    g_mock_time_ms = 300 + 650 + 1000 + 275 - 1;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSnk);

    g_mock_time_ms += 1;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_snk_cc_busy_reading_ignored(void) {
    // BC_LVL is only defined while the CC line is idle (FUSB302 datasheet,
    // STATUS0.BC_LVL). A mid-frame sample reads as "no Rp"; taken at face value,
    // it makes every Hard Reset an immediate detach.
    UcsiPpm* ppm = mock_attach_snk_with_rp();

    g_mock_time_ms = 300;
    simulate_vbus_changed(ppm, false);

    g_mock_time_ms = 350;
    g_mock_regs[Fusb302RegInterruptA] = 0;
    g_mock_regs[Fusb302RegInterruptB] = 0;
    const Fusb302InterruptRegBits intr = {.i_bc_lvl = 1};
    g_mock_regs[Fusb302RegInterrupt] = *(const uint8_t*)&intr;
    const Fusb302Status0RegBits s0 = {.bc_lvl = 0b00, .activity = 1};
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;
    ucsi_ppm_notify_fusb302_irq(ppm);
    ucsi_ppm_tick(ppm);

    g_mock_time_ms = 600; // long past tPDDebounce, still inside the wait
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSnk);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_src_detach_on_bc_lvl_high(void) {
    UcsiPpm* ppm = mock_attach(true);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc);
    TEST_ASSERT(g_mock_vbus_source_last == true);
    // Below 3.0 A the top BC_LVL code is unambiguous; see the 3.0 A test.
    ppm->config.source_rp_current = UcsiPpmRpCurrent1A5;
    ppm->cmp_host_cur_valid = false;
    ucsi_ppm_tick(ppm);
    mock_i2c_reset();
    g_mock_vbus_source_calls = 0;
    g_mock_vbus_source_last = true; // mock still believes the rail is on

    // Rd gone: our Rp pulls CC up to BC_LVL 0b11.
    simulate_bc_lvl_changed(ppm, 0b11u);

    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);
    TEST_ASSERT(g_mock_vbus_source_calls >= 1);
    TEST_ASSERT(g_mock_vbus_source_last == false);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_src_bc_lvl_rd_present_no_detach(void) {
    UcsiPpm* ppm = mock_attach(true);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc);
    mock_i2c_reset();

    simulate_bc_lvl_changed(ppm, 0b10u);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_snk_bc_lvl_changes_no_detach(void) {
    // As a sink, BC_LVL follows the partner's Rp.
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
    // Only a sink waits for the partner's VBUS in AttachWait.
    g_mock_vbus_mv = 0u;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SNKON_CC1);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachWait);

    // Past UCSI_PPM_TC_ATTACH_WAIT_TIMEOUT_MS.
    g_mock_time_ms = 600;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);
    const uint8_t c2 = g_mock_regs[Fusb302RegControl2];
    const Fusb302Control2RegBits c2_bits = *((const Fusb302Control2RegBits*)&c2);
    TEST_ASSERT(c2_bits.toggle == 1);
    TEST_ASSERT(g_mock_vbus_source_last == false);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_detach_reattach_full_cycle(void) {
    UcsiPpm* ppm = mock_attach(false);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSnk);

    g_mock_time_ms = 200;
    simulate_vbus_changed(ppm, false);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);

    g_mock_time_ms = 300;
    g_mock_vbus_mv = 0u;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC2);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachWait);
    TEST_ASSERT(ppm->tc_orientation == (int)UcsiPpmPhyCc2);

    g_mock_time_ms = 450;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc);

    ucsi_ppm_free(ppm);
    return true;
}

static int find_fifo_burst_by_msg_type(uint8_t msg_type);

static bool test_tc_vbus_lost_in_attached_src_no_detach(void) {
    // A source drives VBUS itself and detects detach on CC, so VBUSOK going
    // low is no detach: here on a supply never yet seen up.
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    g_mock_time_ms = 0;
    g_mock_vbus_mv = 0u;
    g_mock_vbus_source_dead = true;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
    g_mock_time_ms = 150;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) < 0);

    simulate_vbus_changed(ppm, false);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc);

    g_mock_vbus_source_dead = false;
    ucsi_ppm_free(ppm);
    return true;
}

// The policy engine's own look at VBUS before Source_Capabilities is a
// sighting as the interrupt's is: with the rise's interrupt lost, a fall
// after the capabilities went out is still our supply lost (type-c.md).
static bool test_tc_vbus_lost_after_caps_is_error_recovery(void) {
    for(unsigned irq = 0u; irq < 2u; irq++) {
        UcsiPpm* ppm = mock_attach(true);
        TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc);
        TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) >= 0);
        if(irq) {
            simulate_vbus_changed(ppm, true);
        }
        simulate_vbus_changed(ppm, false);
        TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery);
        TEST_ASSERT(!g_mock_vbus_source_last);
        ucsi_ppm_free(ppm);
    }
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

static uint8_t tx_msg_id_from_last_burst(void) {
    const int idx = mock_find_fifo_burst();
    if(idx < 0) return 0xFFu;
    // The header follows the four SOP tokens and PACKSYM.
    const uint8_t* fifo = &g_mock_txns[idx].data[1];
    const uint16_t header = (uint16_t)(fifo[5] | ((uint16_t)fifo[6] << 8));
    return (uint8_t)((header >> 9) & 0x07u);
}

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
    simulate_tx_success(ppm);
    g_mock_time_ms += 30;
    ucsi_ppm_tick(ppm);
}

// PRL only queues until a send point after the RX drain
// (ucsi_ppm_prl_send_message); with no drain here, this flushes by hand. The
// partner's acknowledgement keeps the next message from waiting behind this
// one: the chip has one transmit FIFO.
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
    for(uint8_t i = 0; i < 8; ++i) {
        mock_i2c_reset();
        UcsiPpmPhyPdMsg msg = {.sop_type = UcsiPpmPhySopTypeSop, .header = 0x0003u};
        prl_send_and_flush(ppm, &msg);
        TEST_ASSERT(tx_msg_id_from_last_burst() == i);
    }
    mock_i2c_reset();
    UcsiPpmPhyPdMsg msg = {.sop_type = UcsiPpmPhySopTypeSop, .header = 0x0003u};
    prl_send_and_flush(ppm, &msg);
    TEST_ASSERT(tx_msg_id_from_last_burst() == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_prl_send_preserves_other_header_bits(void) {
    UcsiPpm* ppm = mock_make_ppm();
    // A non-zero MessageID, so the other bits are seen to survive it.
    UcsiPpmPhyPdMsg pad = {.sop_type = UcsiPpmPhySopTypeSop, .header = 0u};
    prl_send_and_flush(ppm, &pad); // counter → 1

    mock_i2c_reset();
    // Port Data Role (bit 5), Specification Revision (7:6), Message Type (4:0).
    const uint16_t base = (uint16_t)((1u << 5) | (0b10u << 6) | 0x07u);
    UcsiPpmPhyPdMsg msg = {.sop_type = UcsiPpmPhySopTypeSop, .header = base};
    prl_send_and_flush(ppm, &msg);

    const int idx = mock_find_fifo_burst();
    const uint8_t* fifo = &g_mock_txns[idx].data[1];
    const uint16_t actual = (uint16_t)(fifo[5] | ((uint16_t)fifo[6] << 8));
    TEST_ASSERT(((actual >> 9) & 0x07u) == 1u);
    TEST_ASSERT((actual & ~(0x07u << 9)) == base);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_prl_recv_first_message_delivered(void) {
    UcsiPpm* ppm = mock_make_ppm();
    mock_i2c_reset();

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

    // The same MessageID twice: the second is a retransmission.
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

// Callers advance msg_id so the PRL does not drop a run of partner messages as
// retries.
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
    mock_snk_on_partner_msg(ppm->tc_role_is_src, msg_type, objects, obj_count);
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

    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 1500, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);

    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    TEST_ASSERT(ppm->pe_received_pdo_count == 1u);
    TEST_ASSERT(ppm->pe_requested_pdo_index == 1u);

    const int idx = mock_find_fifo_burst();
    TEST_ASSERT(idx >= 0);
    const uint8_t* fifo = &g_mock_txns[idx].data[1];
    const uint16_t hdr = (uint16_t)(fifo[5] | ((uint16_t)fifo[6] << 8));
    TEST_ASSERT((hdr & 0x1Fu) == 0x02u); // Request
    TEST_ASSERT(((hdr >> 12) & 0x07u) == 1u); // NDO=1
    TEST_ASSERT((hdr & (1u << 8)) == 0u); // Sink power role

    const uint32_t rdo = (uint32_t)fifo[7] | ((uint32_t)fifo[8] << 8) |
                         ((uint32_t)fifo[9] << 16) | ((uint32_t)fifo[10] << 24);
    TEST_ASSERT(((rdo >> 28) & 0x07u) == 1u); // PDO #1 selected
    // Operating current in 10 mA units: the advertised 1500 mA.
    TEST_ASSERT(((rdo >> 10) & 0x3FFu) == 150u);

    ucsi_ppm_free(ppm);
    return true;
}

// Index of the first transmitted frame with this Message Type, or -1.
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

// The default mock config publishes 5 V only: nothing to choose between.
static void mock_widen_sink_caps(UcsiPpm* ppm) {
    ppm->config.sink_caps.pdos[0] =
        ucsi_ppm_pdo_fixed_sink(5000, 3000, true, false, false, true, true);
    ppm->config.sink_caps.pdos[1] =
        ucsi_ppm_pdo_fixed_sink(9000, 3000, true, false, false, true, true);
    ppm->config.sink_caps.pdos[2] =
        ucsi_ppm_pdo_fixed_sink(12000, 3000, true, false, false, true, true);
    ppm->config.sink_caps.count = 3;
}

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

    // A real power bank's list: position 3 beats position 2 by a hair.
    const uint32_t pdos[3] = {
        ucsi_ppm_pdo_fixed_source(5000, 2400, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(9000, 2220, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(12000, 1670, true, false, true, true),
    };
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, pdos, 3);

    TEST_ASSERT(ppm->pe_requested_pdo_index == 3u);
    const uint32_t rdo = sent_request_rdo();
    TEST_ASSERT(((rdo >> 28) & 0x07u) == 3u);
    TEST_ASSERT(((rdo >> 10) & 0x3FFu) == 167u);

    ucsi_ppm_free(ppm);
    return true;
}

// docs/policy-engine.md §2.
static bool test_pe_snk_prefers_the_configured_voltage(void) {
    UcsiPpm* ppm = mock_attach(false);
    ppm->config.sink_caps.pdos[0] = ucsi_ppm_pdo_fixed_sink(5000, 3000, true, false, false, true, true);
    ppm->config.sink_caps.pdos[1] = ucsi_ppm_pdo_fixed_sink(9000, 3000, false, false, false, false, false);
    ppm->config.sink_caps.pdos[2] = ucsi_ppm_pdo_fixed_sink(12000, 1800, false, false, false, false, false);
    ppm->config.sink_caps.pdos[3] = ucsi_ppm_pdo_fixed_sink(15000, 1660, false, false, false, false, false);
    ppm->config.sink_caps.count = 4;
    ppm->config.sink_preferred_mv = 12000;

    // 9 V and 15 V at our currents give more power than 12 V at 1.8 A.
    const uint32_t pdos[4] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(9000, 3000, false, false, false, false),
        ucsi_ppm_pdo_fixed_source(12000, 3000, false, false, false, false),
        ucsi_ppm_pdo_fixed_source(15000, 3000, false, false, false, false),
    };
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, pdos, 4);
    TEST_ASSERT(ppm->pe_requested_pdo_index == 3u);
    TEST_ASSERT(((sent_request_rdo() >> 10) & 0x3FFu) == 180u);
    ucsi_ppm_free(ppm);

    // 12 V offered short of our 1.8 A: the most power wins.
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
    mock_widen_sink_caps(ppm);

    // Asking for a voltage our Sink_Capabilities do not list would contradict
    // them and feed the charger an input nobody signed off on.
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

    // 9 V at our 2 A still beats 5 V at 3 A: position 2 wins, at our current.
    const uint32_t pdos[2] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(9000, 5000, true, false, true, true),
    };
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, pdos, 2);

    TEST_ASSERT(ppm->pe_requested_pdo_index == 2u);
    const uint32_t rdo = sent_request_rdo();
    TEST_ASSERT(((rdo >> 28) & 0x07u) == 2u);
    TEST_ASSERT(((rdo >> 10) & 0x3FFu) == 200u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_snk_skips_non_fixed_pdos(void) {
    UcsiPpm* ppm = mock_attach(false);
    mock_widen_sink_caps(ppm);

    // Position 2 is a PPS APDO: it needs a different RDO and a periodic
    // re-Request we do not implement.
    const uint32_t pdos[2] = {
        ucsi_ppm_pdo_fixed_source(5000, 2000, true, false, true, true),
        0xC0DC2128u, // a real power bank's APDO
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

    // Extended 0x01 is Source_Capabilities_Extended, Data 0x01 is
    // Source_Capabilities: without the Extended bit check this payload would
    // parse as a 5 V / 3 A PDO and get a Request.
    const uint32_t payload = 0x0001912Cu;
    simulate_pd_message_extended(ppm, PD_EXT_MSG_TYPE_SOURCE_CAPS, &payload, 1);

    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) >= 0);
    TEST_ASSERT(ppm->pe_received_pdo_count == 0u);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);

    ucsi_ppm_free(ppm);
    return true;
}

// Matches the Extended bit too: GoodCRC is Control 0x01,
// Source_Capabilities_Extended is Extended 0x01, and one received frame
// produces both.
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

// The data block of the extended message we transmitted; false when it is not
// a single unrequested chunk.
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
        // Number of Data Objects covers extended header + payload, padded.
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
    // No contract needed: capability queries are answered in any state.
    UcsiPpm* ppm = mock_attach(false);
    mock_txns_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SOURCE_CAP_EXT, NULL, 0);
    let_goodcrc_clear(ppm);

    // Refused, partners re-ask forever.
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) < 0);

    uint8_t scedb[32] = {0};
    uint16_t size = 0;
    TEST_ASSERT(extended_tx_payload(PD_EXT_MSG_TYPE_SOURCE_CAPS, scedb, sizeof(scedb), &size));
    // The r3.0 block ends at byte 23; byte 24 belongs to r3.1.
    TEST_ASSERT(size == 24u);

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
    // Byte 23 SPR PDP follows source_caps: the mock's 5 V / 3 A.
    TEST_ASSERT(scedb[23] == 15u);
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

// Status has SCEDB's framing: a partner that takes one and refuses the other
// objects to the length.
static bool test_pe_get_status_answered(void) {
    UcsiPpm* ppm = mock_attach(false);
    mock_txns_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_GET_STATUS, NULL, 0);

    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) < 0);

    uint8_t sdb[16] = {0};
    uint16_t size = 0;
    TEST_ASSERT(extended_tx_payload(PD_EXT_MSG_TYPE_STATUS, sdb, sizeof(sdb), &size));
    // The r3.0 block ends at byte 5; byte 6 belongs to r3.1.
    TEST_ASSERT(size == 6u);

    // No contract yet, so we are carried by the cell, not by partner VBUS.
    TEST_ASSERT(sdb[1] == (1u << 3)); // Present Input: internal power, battery
    TEST_ASSERT(sdb[2] == (1u << 0)); // Fixed Battery 0 is the one supplying
    TEST_ASSERT(sdb[3] == 0u); // no OCP / OTP / OVP latched
    TEST_ASSERT(sdb[5] == 0u); // Power Status: a Sink Shall report 0

    // Extended Status is type 0x02, the number of Request among Data messages.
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

    // The SCEDB pads to 7 objects, the most Number of Data Objects can hold.
    const int idx = find_extended_fifo_burst(PD_EXT_MSG_TYPE_SOURCE_CAPS);
    TEST_ASSERT(idx >= 0);
    const MockI2cTxn* t = &g_mock_txns[idx];
    const uint16_t hdr = (uint16_t)(t->data[6] | ((uint16_t)t->data[7] << 8));
    TEST_ASSERT(((hdr >> 12) & 0x07u) == 7u);
    TEST_ASSERT((hdr & (1u << 15)) != 0u); // Extended
    // The pad bytes are zero, not stack rubbish.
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

    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForPsRdy);

    // The partner's capabilities are asked for before Ready
    // (docs/policy-engine.md §5).
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(ppm->pe_contract.in_place);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForPartnerSinkCaps);
    partner_answers_caps_query(ppm, false);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);

    TEST_ASSERT(ppm->pe_contract.voltage_mv == 5000u);
    TEST_ASSERT(ppm->pe_contract.current_ma == 3000u);

    ucsi_ppm_free(ppm);
    return true;
}

// PD R3.2 §9.2.4.5. The Hard Reset still comes, from the SinkWaitCapTimer,
// unless the Source advertises again first.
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

// tSenderResponse (PD R3.2 §7.31.2) is 30 ms here.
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

// PRL may hold a queued frame (here INT_N stays low), and the partner cannot
// answer what it has not received.
static bool test_pe_sender_response_runs_from_the_goodcrc(void) {
    UcsiPpm* ppm = mock_attach(false);
    mock_txns_reset();
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 1500, true, false, true, true);

    g_mock_int_n_low = true;
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);
    TEST_ASSERT(ppm->prl_tx_queue_count > 0u);

    g_mock_time_ms += 25;
    g_mock_int_n_low = false;
    g_mock_regs[Fusb302RegInterrupt] = 0;
    g_mock_regs[Fusb302RegInterruptA] = 0;
    g_mock_regs[Fusb302RegInterruptB] = 0;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) >= 0);
    simulate_tx_success(ppm);
    TEST_ASSERT(ppm->pe_timer_start_ms == g_mock_time_ms);

    // Past tSenderResponse from the queueing, within it from the GoodCRC.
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
    // PD R3.2 Table 7.1: an answer with nothing asked is a Protocol Error,
    // in Ready a Soft_Reset. The contract is not touched by it (§7.1.1).
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdos[2] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(9000, 2000, true, false, true, true),
    };
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, pdos, 2);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    partner_answers_caps_query(ppm, false);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    const uint16_t contract_mv = ppm->pe_contract.voltage_mv;
    TEST_ASSERT(contract_mv != 0u);
    mock_txns_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForSoftResetAccept);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOFT_RESET) >= 0);
    TEST_ASSERT(ppm->pe_contract.voltage_mv == contract_mv);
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

// A Fixed/Variable RDO; obj_pos is 1-based.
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

    const uint32_t rdo = make_request_rdo(1u, 3000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);

    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply);
    TEST_ASSERT(ppm->pe_requested_pdo_index == 1u);
    TEST_ASSERT(ppm->pe_src_pending_voltage_mv == 5000u);
    TEST_ASSERT(ppm->pe_src_pending_current_ma == 3000u);

    // The supply moves only after the Accept's GoodCRC and tSrcTransition: a
    // sink that has not heard the Accept still draws on the old terms.
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) >= 0);
    TEST_ASSERT(g_mock_psu_calls == 0);
    simulate_tx_success(ppm); // Accept
    g_mock_time_ms += 20;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_mock_psu_calls == 0);
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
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
    mock_txns_reset();

    TEST_ASSERT(ucsi_ppm_notify_power_supply_ready(ppm) == UcsiPpmStatusOk);
    ucsi_ppm_tick(ppm);
    // Queued is not delivered: the contract waits for the GoodCRC.
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply);

    simulate_tx_success(ppm); // PS_RDY
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) >= 0);

    ucsi_ppm_free(ppm);
    return true;
}

// The Accept is out and the partner waits for a PS_RDY that cannot come: Hard
// Reset at once, not when PSTransition runs out.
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

// The supply reported ready and VBUS already in the new voltage's window: PS_RDY
// still waits the settle time from the return of power_supply_set, whatever
// the clock reads, and the deadline says when to look.
static bool pe_src_ps_rdy_waits_the_settle_time(uint32_t start_ms) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    ppm->config.source_supply_settle_ms = 50u;
    g_mock_time_ms = start_ms;
    mock_txns_reset();
    const uint32_t rdo = make_request_rdo(2u, 2000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    let_supply_move(ppm);
    TEST_ASSERT(g_mock_psu_last_voltage_mv == 9000u && g_mock_vbus_mv == 9000u);
    TEST_ASSERT(ucsi_ppm_notify_power_supply_ready(ppm) == UcsiPpmStatusOk);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) < 0);
    const uint32_t next = ucsi_ppm_next_timeout_ms(ppm);
    TEST_ASSERT(next > 0u && next <= 50u);
    g_mock_time_ms = g_mock_psu_at_ms + 49u;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) < 0);
    g_mock_time_ms++;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) >= 0);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_src_ps_rdy_waits_the_settle_time(void) {
    return pe_src_ps_rdy_waits_the_settle_time(1000u);
}

static bool test_pe_src_ps_rdy_waits_the_settle_time_across_the_clock_wrap(void) {
    return pe_src_ps_rdy_waits_the_settle_time(0xFFFFFFE0u);
}

// A transition cut short by Soft_Reset, then a new one: a ready report that
// lands right after the new power_supply_set, as one meant for the old
// transition would, does not shorten the new settle time.
static bool test_pe_src_settle_counts_from_this_transitions_supply_set(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    ppm->config.source_supply_settle_ms = 50u;
    g_mock_psu_rail_lags = true;
    uint32_t rdo = make_request_rdo(2u, 1000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    let_supply_move(ppm);
    const uint32_t first_set_ms = g_mock_psu_at_ms;
    simulate_pd_message(ppm, PD_MSG_TYPE_SOFT_RESET, NULL, 0);
    simulate_tx_success(ppm);
    simulate_tx_success(ppm);
    g_mock_time_ms += 18u;
    ucsi_ppm_tick(ppm);
    rdo = make_request_rdo(1u, 1000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    let_supply_move(ppm);
    TEST_ASSERT(g_mock_psu_at_ms != first_set_ms);
    TEST_ASSERT(g_mock_psu_last_voltage_mv == 5000u);
    g_mock_vbus_mv = 5000u;
    mock_txns_reset();
    TEST_ASSERT(ucsi_ppm_notify_power_supply_ready(ppm) == UcsiPpmStatusOk);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) < 0);
    g_mock_time_ms = g_mock_psu_at_ms + 49u;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) < 0);
    g_mock_time_ms++;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) >= 0);

    ucsi_ppm_free(ppm);
    return true;
}

// The product's "ready" is a promise about the regulator, PS_RDY a statement
// about the wire: VBUS is polled through the chip's comparator, which goes
// back to the CC detach threshold after every look.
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

    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply);

    g_mock_vbus_mv = 9000u;
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    simulate_tx_success(ppm); // PS_RDY
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) >= 0);
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 9000u);
    TEST_ASSERT((g_mock_regs[Fusb302RegMeasure] & (1u << 6)) == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// The comparator answers for its last setting until it settles: each
// threshold of the window is read a settle after it was set, so a stale
// answer neither stalls PS_RDY nor lets it through.
static bool test_pe_src_ps_rdy_reads_the_comparator_settled(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    g_mock_comp_settle_ms = 1u;
    mock_txns_reset();

    const uint32_t rdo = make_request_rdo(2u, 2000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    let_supply_move(ppm);
    TEST_ASSERT(g_mock_vbus_mv == 9000u);
    TEST_ASSERT(ucsi_ppm_notify_power_supply_ready(ppm) == UcsiPpmStatusOk);
    ucsi_ppm_tick(ppm);
    simulate_tx_success(ppm); // PS_RDY
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) >= 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 9000u);

    ucsi_ppm_free(ppm);
    return true;
}

// Half way through the window's look, MEASURE on VBUS: the supply at 9 V, the
// partner still there.
static UcsiPpm* mock_src_mid_look(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    const uint32_t rdo = make_request_rdo(2u, 2000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    let_supply_move(ppm);
    ucsi_ppm_notify_power_supply_ready(ppm);
    (ucsi_ppm_tick)(ppm); // the bare tick: the look starts and stops there
    return ppm;
}

static void mock_comp_edge(UcsiPpm* ppm) {
    g_mock_regs[Fusb302RegInterruptA] = 0;
    g_mock_regs[Fusb302RegInterruptB] = 0;
    const Fusb302InterruptRegBits intr = {.i_comp_chng = 1};
    g_mock_regs[Fusb302RegInterrupt] = *(const uint8_t*)&intr;
    ucsi_ppm_notify_fusb302_irq(ppm);
    (ucsi_ppm_tick)(ppm);
}

// COMP on VBUS rises with VBUS above the threshold: no detach, though COMP
// above on CC would be one.
static bool test_tc_comp_edge_during_a_look_is_not_a_detach(void) {
    UcsiPpm* ppm = mock_src_mid_look();
    TEST_ASSERT(mock_cmp_running(ppm));
    TEST_ASSERT((g_mock_regs[Fusb302RegMeasure] & (1u << 6)) != 0u);
    mock_comp_edge(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc);

    ucsi_ppm_tick(ppm);
    simulate_tx_success(ppm); // PS_RDY
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc);

    ucsi_ppm_free(ppm);
    return true;
}

// The partner leaves while the comparator is on VBUS: its COMP edge says
// nothing, the read at the settle after the CC threshold is back catches it.
static bool test_tc_detach_during_a_look_is_caught_after_it(void) {
    UcsiPpm* ppm = mock_src_mid_look();
    TEST_ASSERT(mock_cmp_running(ppm));
    Fusb302Status0RegBits s0 = *((const Fusb302Status0RegBits*)&g_mock_regs[Fusb302RegStatus0]);
    s0.comp = 1u; // CC open, as the comparator will read it on CC
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;
    mock_comp_edge(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc);

    for(unsigned i = 0u; i < 8u && mock_cmp_busy(ppm); i++) {
        g_mock_time_ms += 2u;
        (ucsi_ppm_tick)(ppm);
    }
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) != UcsiPpmStateAttachedSrc);

    ucsi_ppm_free(ppm);
    return true;
}

// An Rp change PE asks for during a look waits for its end: the threshold on
// the comparator is the look's until then.
static bool test_tc_rp_change_waits_for_the_look(void) {
    UcsiPpm* ppm = mock_src_mid_look();
    TEST_ASSERT(mock_cmp_running(ppm));
    const uint8_t measure = g_mock_regs[Fusb302RegMeasure];
    TEST_ASSERT((measure & (1u << 6)) != 0u);
    ppm->cmp_host_cur_valid = false; // as if a change were owed
    ucsi_ppm_tc_update_source_rp(ppm);
    TEST_ASSERT(g_mock_regs[Fusb302RegMeasure] == measure);

    ucsi_ppm_free(ppm);
    return true;
}

// A look's outcome is for the requesters of the pass it came in: the next
// pass asks the bus again.
static bool test_tc_look_outcome_does_not_outlive_its_pass(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    g_mock_time_ms += 20u; // past any settle and gap
    (ucsi_ppm_tick)(ppm);
    const UcsiPpmCmpRequest req = {.mv = {840u}, .count = 1u};
    UcsiPpmCmpOutcome out = {0};
    TEST_ASSERT(ucsi_ppm_cmp_measure(ppm, UcsiPpmCmpOwnerPeSafe0v, &req, &out) == UcsiPpmCmpPending);
    g_mock_time_ms += 2u;
    ucsi_ppm_tc_tick(ppm);
    ucsi_ppm_cmp_pass_end(ppm);
    TEST_ASSERT(ucsi_ppm_cmp_measure(ppm, UcsiPpmCmpOwnerPeSafe0v, &req, &out) == UcsiPpmCmpPending);
    g_mock_time_ms += 20u;
    ucsi_ppm_tc_tick(ppm);
    TEST_ASSERT(ucsi_ppm_cmp_measure(ppm, UcsiPpmCmpOwnerPeSafe0v, &req, &out) == UcsiPpmCmpPending);
    g_mock_time_ms += 2u;
    ucsi_ppm_tc_tick(ppm);
    TEST_ASSERT(ucsi_ppm_cmp_measure(ppm, UcsiPpmCmpOwnerPeSafe0v, &req, &out) == UcsiPpmCmpDone);
    TEST_ASSERT(out.above[0]);
    // Taken once: the next ask starts another.
    TEST_ASSERT(ucsi_ppm_cmp_measure(ppm, UcsiPpmCmpOwnerPeSafe0v, &req, &out) == UcsiPpmCmpPending);

    ucsi_ppm_free(ppm);
    return true;
}

// VBUS from elsewhere comes up while AttachWait.SRC looks for vSafe0V: our
// supply stays off.
static bool test_tc_src_attach_vbus_up_during_the_look_gets_no_supply(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    g_mock_time_ms = 0;
    g_mock_vbus_mv = 0u;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
    g_mock_time_ms = 150;
    (ucsi_ppm_tick)(ppm); // CC checked, the look at vSafe0V armed
    TEST_ASSERT(mock_cmp_running(ppm));
    g_mock_vbus_mv = 5000u;
    g_mock_time_ms++;
    simulate_vbus_changed(ppm, true);
    for(unsigned i = 0u; i < 20u; i++) {
        g_mock_time_ms++;
        (ucsi_ppm_tick)(ppm);
    }
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachWait);
    TEST_ASSERT(!g_mock_vbus_source_last);
    TEST_ASSERT(g_mock_vbus_discharge_last);

    ucsi_ppm_free(ppm);
    return true;
}

// A worker that comes back late still attaches: the look's outcome is acted
// on in the pass it comes in, whenever that is.
static bool test_tc_src_attach_with_a_slow_worker(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    g_mock_time_ms = 0;
    g_mock_vbus_mv = 0u;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
    g_mock_time_ms = 150;
    (ucsi_ppm_tick)(ppm);
    for(unsigned i = 0u; i < 10u && ppm->tc_state == (int)UcsiPpmTcStateAttachWait; i++) {
        g_mock_time_ms += 8u;
        (ucsi_ppm_tick)(ppm);
    }
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachedSrc);
    TEST_ASSERT(g_mock_vbus_source_last);

    ucsi_ppm_free(ppm);
    return true;
}

// The partner leaves at any moment before our supply would go on, VBUS from
// elsewhere still draining: the supply never goes on, not even briefly.
static bool test_tc_src_attach_cc_open_before_the_supply_gets_none(void) {
    for(uint32_t open_at = 151u; open_at <= 175u; open_at++) {
        UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
        g_mock_time_ms = 0;
        g_mock_vbus_mv = 1500u;
        simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
        g_mock_time_ms = 150;
        (ucsi_ppm_tick)(ppm);
        while(g_mock_time_ms < open_at) {
            g_mock_time_ms++;
            (ucsi_ppm_tick)(ppm);
        }
        // CC open: COMP above the threshold on CC, BC_LVL at the top code.
        g_mock_regs[Fusb302RegStatus0] = (uint8_t)((g_mock_regs[Fusb302RegStatus0] & ~0x23u) | 0x23u);
        g_mock_regs[Fusb302RegInterruptA] = 0;
        g_mock_regs[Fusb302RegInterruptB] = 0;
        const Fusb302InterruptRegBits intr = {.i_comp_chng = 1, .i_bc_lvl = 1};
        g_mock_regs[Fusb302RegInterrupt] = *(const uint8_t*)&intr;
        ucsi_ppm_notify_fusb302_irq(ppm);
        g_mock_vbus_mv = 0u;
        for(unsigned i = 0u; i < 40u; i++) {
            g_mock_time_ms++;
            (ucsi_ppm_tick)(ppm);
        }
        TEST_ASSERT(g_mock_vbus_source_ons == 0u);
        TEST_ASSERT(ppm->tc_state != (int)UcsiPpmTcStateAttachedSrc);
        ucsi_ppm_free(ppm);
    }
    return true;
}

// A write around the look at vSafe0V is refused once: at either register
// from the start, or the one that puts the comparator back on CC after it.
// The port attaches all the same, our own VBUS not taken for an open CC.
static bool test_tc_src_attach_with_the_cc_restore_refused_stays(void) {
    const uint8_t regs[3] = {Fusb302RegControl0, Fusb302RegMeasure, Fusb302RegMeasure};
    for(unsigned r = 0u; r < 3u; r++) {
        UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
        g_mock_time_ms = 0;
        g_mock_vbus_mv = 0u;
        simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
        g_mock_time_ms = 150;
        (ucsi_ppm_tick)(ppm);
        const bool at_restore = r == 2u;
        g_mock_write_fail_reg = regs[r];
        g_mock_write_fail_reg_count = at_restore ? 0u : 1u;
        bool vbus_seen = false;
        bool armed = false;
        for(unsigned i = 0u; i < 60u; i++) {
            if(at_restore && !armed && ppm->cmp_running && ppm->cmp_owner == (uint8_t)UcsiPpmCmpOwnerSourceOn) {
                // The next MEASURE write is the one back to CC.
                armed = true;
                g_mock_write_fail_reg_count = 1u;
            }
            g_mock_time_ms++;
            (ucsi_ppm_tick)(ppm);
            if(g_mock_vbus_source_last && !vbus_seen) {
                vbus_seen = true;
                simulate_vbus_changed(ppm, true);
            }
        }
        TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachedSrc);
        TEST_ASSERT(g_mock_vbus_source_last);
        TEST_ASSERT((g_mock_regs[Fusb302RegMeasure] & (1u << 6)) == 0u); // back on CC
        TEST_ASSERT(!at_restore || (armed && g_mock_write_fail_reg_count == 0u));
        g_mock_write_fail_reg = 0xFFu;
        ucsi_ppm_free(ppm);
    }
    return true;
}

// The partner leaves during a look and the read of CC after it fails: it is
// read again, and with no read at all the port gives up on the partner.
static bool test_tc_detach_read_that_fails_is_read_again(void) {
    for(unsigned fails = 1u; fails <= 100u; fails += 99u) {
        UcsiPpm* ppm = mock_src_mid_look();
        Fusb302Status0RegBits s0 = *((const Fusb302Status0RegBits*)&g_mock_regs[Fusb302RegStatus0]);
        s0.comp = 1u; // CC open, as the comparator will read it on CC
        g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;
        mock_comp_edge(ppm);
        for(unsigned i = 0u; i < 8u && mock_cmp_running(ppm); i++) {
            g_mock_time_ms += 2u;
            (ucsi_ppm_tick)(ppm);
        }
        TEST_ASSERT(!mock_cmp_running(ppm));
        TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc);
        g_mock_read_fail_reg = Fusb302RegStatus0;
        g_mock_read_fail_count = fails;
        for(unsigned i = 0u; i < 20u && ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc; i++) {
            g_mock_time_ms += 2u;
            (ucsi_ppm_tick)(ppm);
        }
        TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) != UcsiPpmStateAttachedSrc);
        TEST_ASSERT(!g_mock_vbus_source_last);
        if(fails > 1u) {
            TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateErrorRecovery);
        }
        g_mock_read_fail_reg = 0xFFu;
        g_mock_read_fail_count = 0u;
        ucsi_ppm_free(ppm);
    }
    return true;
}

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

static UcsiPpm* mock_snk_ready(void);

// The RDO is read whole: a position past 7 does not alias the one its low
// bits name, and a Maximum Current over the PDO needs Capability Mismatch.
static bool test_pe_src_request_fields_are_checked_whole(void) {
    const uint32_t bad[2] = {
        (1u << 31) | make_request_rdo(1u, 1000u),
        ((uint32_t)1u << 28) | (100u << 10) | 400u, // 1 A, max 4 A, no mismatch
    };
    for(unsigned i = 0; i < 2u; i++) {
        UcsiPpm* ppm = mock_attach(true);
        mock_txns_reset();
        simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &bad[i], 1);
        TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REJECT) >= 0);
        TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) < 0);
        ucsi_ppm_free(ppm);
    }

    // The same wish flagged as a mismatch is a valid Request.
    UcsiPpm* ppm = mock_attach(true);
    mock_txns_reset();
    const uint32_t wish = ((uint32_t)1u << 28) | (1u << 26) | (100u << 10) | 400u;
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &wish, 1);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) >= 0);
    ucsi_ppm_free(ppm);
    return true;
}

// Source_Capabilities without vSafe5V Fixed first are not taken: no Request
// for a voltage the product cannot take, before a contract or inside one.
static bool test_pe_snk_source_caps_without_vsafe5v_are_hard_reset(void) {
    const uint32_t pdo24 = ucsi_ppm_pdo_fixed_source(24000, 3000, true, false, true, true);

    UcsiPpm* ppm = mock_attach(false);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    mock_txns_reset();
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo24, 1);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);
    TEST_ASSERT(ppm->pe_received_pdo_count == 0u);
    ucsi_ppm_free(ppm);

    ppm = mock_snk_ready();
    mock_txns_reset();
    const uint32_t pdos[2] = {pdo24, ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true)};
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, pdos, 2);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_src_invalid_pdo_rejects(void) {
    UcsiPpm* ppm = mock_attach(true);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    mock_i2c_reset();

    // Position 5 is beyond our advertised count.
    const uint32_t rdo = make_request_rdo(5u, 1000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);

    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REJECT) >= 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) < 0);
    // PE_SRC_Capability_Response leaves us where we were; the Sink's
    // SinkWaitCapTimer decides what happens next.
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// PE_SRC_Wait_New_Capabilities (PD R3.2 §9.2.3.8, §9.2.3.13): no timer of ours
// runs there; the sink's own, or a better Request, moves things on.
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

    // What SET_PDOS does.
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

// Source in Ready on a 5 V contract with 9 V also on offer.
static UcsiPpm* mock_src_ready_two_pdos(void) {
    UcsiPpm* ppm = mock_attach(true);
    ppm->config.source_caps.pdos[1] = ucsi_ppm_pdo_fixed_source(9000, 3000, true, false, true, true);
    ppm->config.source_caps.count = 2;
    // As if the advertisement at attach had carried both.
    ppm->pe_src_caps_sent = ppm->config.source_caps;
    const uint32_t rdo = make_request_rdo(1u, 3000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    let_supply_move(ppm);
    ucsi_ppm_notify_power_supply_ready(ppm);
    ucsi_ppm_tick(ppm);
    simulate_tx_success(ppm); // PS_RDY
    partner_answers_caps_query(ppm, false);
    return ppm;
}

static void simulate_hard_reset_sent(UcsiPpm* ppm);

// The contract a product reads is the one on the wire: the new terms count
// from PS_RDY, not from the Accept.
static bool test_contract_keeps_the_old_terms_until_ps_rdy(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    const uint32_t rdo = make_request_rdo(2u, 2000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply);

    UcsiPpmContractInfo contract;
    TEST_ASSERT(ucsi_ppm_get_contract(ppm, &contract) == UcsiPpmStatusOk);
    TEST_ASSERT(contract.contract_in_place);
    TEST_ASSERT(contract.voltage_mv == 5000u);
    TEST_ASSERT(contract.current_ma == 3000u);

    let_supply_move(ppm);
    TEST_ASSERT(ucsi_ppm_get_contract(ppm, &contract) == UcsiPpmStatusOk);
    TEST_ASSERT(contract.voltage_mv == 5000u);
    ucsi_ppm_notify_power_supply_ready(ppm);
    ucsi_ppm_tick(ppm);
    simulate_tx_success(ppm); // PS_RDY
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(ucsi_ppm_get_contract(ppm, &contract) == UcsiPpmStatusOk);
    TEST_ASSERT(contract.voltage_mv == 9000u);
    TEST_ASSERT(contract.current_ma == 3000u);

    ucsi_ppm_free(ppm);
    return true;
}

// A source whose supply did not start has no VBUS to offer: Error Recovery,
// not Attached.SRC.
static bool test_tc_src_supply_that_does_not_start_is_error_recovery(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    g_mock_time_ms = 0;
    g_mock_vbus_mv = 0u;
    g_mock_vbus_source_refuses = true;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
    g_mock_time_ms = 150;
    ucsi_ppm_tick(ppm);

    TEST_ASSERT(g_mock_vbus_source_calls >= 1);
    TEST_ASSERT(!g_mock_vbus_source_last);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateErrorRecovery);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) < 0);

    ucsi_ppm_free(ppm);
    return true;
}

// The same when the supply does not come back after a Hard Reset.
static bool test_pe_src_supply_that_does_not_restart_is_error_recovery(void) {
    UcsiPpm* ppm = mock_attach(true);
    const uint32_t rdo = make_request_rdo(1u, 3000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    g_mock_time_ms += 600; // PSTransition
    ucsi_ppm_tick(ppm);
    simulate_hard_reset_sent(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcRecover);

    g_mock_vbus_source_refuses = true;
    g_mock_vbus_mv = 0u;
    for(unsigned i = 0; i < 200u && ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc; i++) {
        g_mock_time_ms += 10;
        ucsi_ppm_tick(ppm);
    }
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateErrorRecovery);
    TEST_ASSERT(!g_mock_vbus_source_last);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_src_ready_request_renegotiates(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 5000u);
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
    simulate_tx_success(ppm); // PS_RDY
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) >= 0);
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 9000u);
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
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 5000u);
    TEST_ASSERT(ppm->pe_requested_pdo_index == 1u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_src_source_cap_timer_resends(void) {
    UcsiPpm* ppm = mock_attach(true);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);

    const int initial = count_fifo_bursts();
    // Past tTypeCSendSourceCap.
    g_mock_time_ms += 200;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(count_fifo_bursts() > initial);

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
    simulate_tx_success(ppm); // PS_RDY
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);

    // In PE_SRC_Ready Rp sits at SinkTxOk (3.0 A), where a connected Rd reads
    // BC_LVL 0b11, so the detach comes from COMP rising above the MDAC.
    simulate_comp_changed(ppm, true);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeStateIdle);
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_src_commit_aborts_on_invalid_bc_lvl(void) {
    // Seen on hardware: the DRP toggle settles SRC while the steady CC reads
    // vRa or vNoRd (Rd on the other CC, or only Ra). Committing would cycle
    // attach and detach: BC_LVL trips the detach about 20 ms later.
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    g_mock_time_ms = 0;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachWait);

    // vRa: a cable plug or an Ra-only adapter, no Rd partner.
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
    // Seen on hardware: a USB mouse on a passive Type-A to C adapter glitches
    // CC into vRd during the toggle, the chip settles Attached.SRC, then
    // BC_LVL drops to vRa as the adapter only has Ra. Without treating that
    // as a detach the port stays Attached.SRC forever.
    UcsiPpm* ppm = mock_attach(true);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc);

    simulate_bc_lvl_changed(ppm, 0b00u);

    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeStateIdle);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_src_detach_via_comp_changed(void) {
    // With a non-PD partner BC_LVL stays low and never trips the 0b11 detach
    // check: COMP rising above the MDAC threshold is what catches Rd removal
    // (I_COMP_CHNG). Without it the port stays Attached.SRC after unplug.
    UcsiPpm* ppm = mock_attach(true);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc);

    simulate_comp_changed(ppm, true);

    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeStateIdle);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_src_comp_changed_low_is_no_op(void) {
    // COMP falling means CC dropped: the partner is still there.
    UcsiPpm* ppm = mock_attach(true);
    simulate_comp_changed(ppm, false);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc);
    ucsi_ppm_free(ppm);
    return true;
}

// The reverse of write_field in ucsi_ppm_cmd.c.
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

static void write_control_connector_1(UcsiPpm* ppm) {
    uint8_t payload[7] = {0};
    payload[1] = 1u;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
}

// out_payload takes 19 bytes; returns the CCI.
static uint32_t send_get_connector_status(UcsiPpm* ppm, uint8_t* out_payload) {
    write_control_connector_1(ppm);
    uint8_t op = UCSI_PPM_OPCODE_GET_CONNECTOR_STATUS;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
    ucsi_ppm_register_read(ppm, UCSI_PPM_OFFSET_MESSAGE_IN, 19, out_payload);
    return read_cci(ppm);
}

// After mock_attach(false): a contract on one 5 V PDO at advertised_ma.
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

    const uint16_t bitmap = (uint16_t)read_packed_field(resp, 0u, 16u);
    TEST_ASSERT(bitmap & UCSI_PPM_CSC_POWER_OP_MODE_CHANGE);
    TEST_ASSERT(bitmap & UCSI_PPM_CSC_NEGOTIATED_PL_CHANGE);
    // Power Operation Mode = 3 (PD).
    TEST_ASSERT(read_packed_field(resp, 16u, 3u) == 3u);
    const uint32_t rdo = (uint32_t)read_packed_field(resp, 32u, 32u);
    TEST_ASSERT(rdo == ppm->pe_current_rdo);
    TEST_ASSERT(((rdo >> 28) & 0x07u) == 1u); // PDO #1 selected
    // bcdPDVersion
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
// 3.0 Table 6-43): as a sink the partner's Rp, notified once it has settled.
static bool test_cs_type_c_current_is_the_pom_without_a_contract(void) {
    UcsiPpm* ppm = mock_attach(false);
    uint8_t resp[19];
    send_get_connector_status(ppm, resp);
    TEST_ASSERT(read_packed_field(resp, 16u, 3u) == 1u); // no Rp read yet: USB default
    ack_command_completed(ppm);

    // Rp 3 A, debounced: POM 5, Type-C 3 A.
    simulate_bc_lvl_changed(ppm, 0b11u);
    g_mock_time_ms += 20;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->tc_last_bc_lvl == 0b11u);
    send_get_connector_status(ppm, resp);
    TEST_ASSERT(read_packed_field(resp, 0u, 16u) & UCSI_PPM_CSC_POWER_OP_MODE_CHANGE);
    TEST_ASSERT(read_packed_field(resp, 16u, 3u) == 5u);
    ack_command_completed(ppm);

    // Rp 1.5 A: POM 4.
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
    TEST_ASSERT(g_mock_alert_calls >= 1);

    send_get_connector_status(ppm, resp);
    TEST_ASSERT(read_packed_field(resp, 0u, 16u) & UCSI_PPM_CSC_CONNECT_CHANGE);
    TEST_ASSERT(read_packed_field(resp, 19u, 1u) == 0u); // Connect Status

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

static void send_connector_change_ack(UcsiPpm* ppm) {
    uint8_t ack_byte = UCSI_PPM_ACK_CC_CI_CONNECTOR_CHANGE_ACK;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 2, 1, &ack_byte);
    uint8_t ack_op = UCSI_PPM_OPCODE_ACK_CC_CI;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &ack_op);
}

static bool cci_connector_change(UcsiPpm* ppm) {
    return ((read_cci(ppm) >> UCSI_PPM_CCI_CONNECTOR_CHANGE_SHIFT) & 0x7Fu) != 0u;
}

static bool test_cs_ack_keeps_the_indicator_for_unread_changes(void) {
    // docs/ucsi-commands.md §2, §4: only reading GET_CONNECTOR_STATUS clears
    // the Connector Status Change bitmap, and an acknowledge that leaves
    // changes unread is answered with the indicator again.
    UcsiPpm* ppm = mock_attach(false);
    TEST_ASSERT(cci_connector_change(ppm));

    send_connector_change_ack(ppm);
    TEST_ASSERT(ppm->connector_status_change != 0u);
    TEST_ASSERT(cci_connector_change(ppm));

    uint8_t payload[19];
    send_get_connector_status(ppm, payload);
    TEST_ASSERT(ppm->connector_status_change == 0u);
    // A change between the read and the acknowledge: the Linux driver is
    // still busy with the first and drops this interrupt.
    ucsi_ppm_notify_connector_change(ppm, UCSI_PPM_CSC_ERROR);
    send_connector_change_ack(ppm);
    TEST_ASSERT(cci_connector_change(ppm));

    send_get_connector_status(ppm, payload);
    send_connector_change_ack(ppm);
    TEST_ASSERT(!cci_connector_change(ppm));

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

// I_HARDSENT can be lost between failed I2C transactions (seen on the bench):
// unbounded, the wait in PendingHardResetSent is a dead port until reboot.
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

    mock_txns_reset();
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);

    // The reset still counts against nHardResetCount.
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
    // PD R3.2 §9.2.4.2: SinkWaitCapTimer starts when VBUS is back. A source
    // may take tSrcRecover, longer than tTypeCSinkWaitCap, so a timer run from
    // the reset would fire a second Hard Reset into a source doing its job.
    UcsiPpm* ppm = mock_attach(false);
    // The source's Rp has to be visible, or TC reads the VBUS drop below as
    // "vbus and Rp both gone" and detaches instead of waiting for VBUS.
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

    // PE has no deadline of its own here: TC's wait for VBUS is the one running.
    g_mock_time_ms += 600;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 1u);
    TEST_ASSERT(ucsi_ppm_pe_next_timeout_ms(ppm) == UCSI_PPM_NO_TIMEOUT);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) != UCSI_PPM_NO_TIMEOUT);

    g_mock_time_ms += 200;
    simulate_vbus_changed(ppm, true);
    TEST_ASSERT(!ppm->tc_vbus_lost);
    TEST_ASSERT(ppm->pe_timer_start_ms == g_mock_time_ms);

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
    TEST_ASSERT(ppm->pe_hard_reset_counter == 1u);
    // PRL saw HardResetSent too.
    TEST_ASSERT(ppm->prl_next_tx_msg_id == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// A source's Hard Reset recovery (docs/policy-engine.md §7), up to its first
// advertisement.
static void simulate_src_recovery(UcsiPpm* ppm) {
    // The looks at VBUS add their reads: a test that cycles several times
    // would fill the log.
    mock_txns_reset();
    g_mock_time_ms += 30;
    ucsi_ppm_tick(ppm); // tPSHardReset over, VBUS off
    g_mock_vbus_mv = 0u;
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm); // drained
    g_mock_time_ms += 760;
    ucsi_ppm_tick(ppm); // tSrcRecover over: the checks before the supply
    for(unsigned i = 0u; i < 20u && !g_mock_vbus_source_last; i++) {
        g_mock_time_ms += 1;
        ucsi_ppm_tick(ppm);
    }
    g_mock_time_ms += 150;
    ucsi_ppm_tick(ppm); // first advertisement
}

static void mock_set_vbus_above_safe0v(bool above);

static bool test_pe_src_hard_reset_cycles_vbus_before_advertising(void) {
    // docs/policy-engine.md §7: cycling the supply is what resets the partner.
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

    // VBUS still up: the drain goes on, tSrcRecover counting from its end.
    g_mock_time_ms += 640;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(!ppm->pe_src_recover_drained);
    mock_set_vbus_above_safe0v(false);
    // The next look a gap after the last, past tSafe0V: one under way is
    // still waited for.
    g_mock_time_ms += 8;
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
    // The partner's Hard Reset does not spend our nHardResetCount: the
    // HardResetCounter counts the ones we send (PD R3.2 §7.32.5).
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
    TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);
    TEST_ASSERT(ppm->pe_current_rdo == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// Spends the sink's whole Hard Reset budget waiting for Source_Capabilities
// that never come, as on a Type-C-only source.
static UcsiPpm* mock_snk_exhaust_hard_resets(void) {
    UcsiPpm* ppm = mock_attach(false);

    for(int i = 0; i < 3; ++i) {
        g_mock_time_ms += 600;
        ucsi_ppm_tick(ppm);
        simulate_hard_reset_sent(ppm);
    }
    g_mock_time_ms += 600;
    ucsi_ppm_tick(ppm);
    return ppm;
}

static bool test_pe_snk_no_pd_partner_settles_on_typec(void) {
    // A plain USB host never sends Source_Capabilities. With the Hard Resets
    // spent the sink settles for Type-C power (PD R3.2 §9.2.4.8: the Source is
    // non-responsive): a dumb hub is a good power source, and more Hard Resets
    // only cost it VBUS cycles.
    UcsiPpm* ppm = mock_attach(false);

    for(int i = 0; i < 3; ++i) {
        g_mock_time_ms += 600;
        ucsi_ppm_tick(ppm);
        TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);
        simulate_hard_reset_sent(ppm);
        TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    }
    TEST_ASSERT(ppm->pe_hard_reset_counter == 3u);

    g_mock_time_ms += 600;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    TEST_ASSERT(ppm->pe_typec_only);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSnk);

    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) == UCSI_PPM_NO_TIMEOUT);
    g_mock_time_ms += 5000;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 3u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_snk_typec_only_recovers_when_pd_arrives(void) {
    UcsiPpm* ppm = mock_snk_exhaust_hard_resets();
    TEST_ASSERT(ppm->pe_typec_only);

    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);

    TEST_ASSERT(!ppm->pe_typec_only);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);

    ucsi_ppm_free(ppm);
    return true;
}

// Any message withdraws the conclusion, and the wait for capabilities starts
// afresh instead of expiring at once.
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

// SET_POWER_LEVEL CONTROL bytes 1..7: Source/Sink at bit 23, Operating Current
// in 50 mA units at bits 36..42.
static void build_set_power_level_payload(
    uint8_t* payload,
    bool is_source,
    uint16_t op_current_ma) {
    memset(payload, 0, 7);
    payload[1] = 1u; // connector 1
    if(is_source) payload[1] |= (uint8_t)(1u << 7);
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
    TEST_ASSERT(ppm->pe_contract.current_ma == 3000u);
    mock_i2c_reset();

    TEST_ASSERT(send_set_power_level(ppm, false, 1500u) == UcsiPpmStatusOk);

    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA);
    TEST_ASSERT(idx >= 0);
    const uint8_t* fifo = &g_mock_txns[idx].data[1];
    const uint32_t rdo = (uint32_t)fifo[7] | ((uint32_t)fifo[8] << 8) |
                         ((uint32_t)fifo[9] << 16) | ((uint32_t)fifo[10] << 24);
    TEST_ASSERT(((rdo >> 28) & 0x07u) == 1u);
    TEST_ASSERT(((rdo >> 10) & 0x3FFu) == 150u);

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

    TEST_ASSERT(send_set_power_level(ppm, false, 0u) == UcsiPpmStatusOk);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA);
    const uint8_t* fifo = &g_mock_txns[idx].data[1];
    const uint32_t rdo = (uint32_t)fifo[7] | ((uint32_t)fifo[8] << 8) |
                         ((uint32_t)fifo[9] << 16) | ((uint32_t)fifo[10] << 24);
    TEST_ASSERT(((rdo >> 10) & 0x3FFu) == 250u);

    ucsi_ppm_free(ppm);
    return true;
}

static uint32_t fifo_burst_object(int idx, uint8_t n);

// The source's offer is bounded by our own Sink_Capabilities: 0 asks for the
// most we may draw, not the most the source has.
static bool test_set_power_level_stays_within_our_sink_caps(void) {
    UcsiPpm* ppm = mock_attach(false);
    ppm->config.sink_caps.pdos[1] = ucsi_ppm_pdo_fixed_sink(20000, 1250, true, false, false, true, true);
    ppm->config.sink_caps.count = 2;
    const uint32_t pdos[2] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(20000, 5000, true, false, true, true),
    };
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, pdos, 2);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    partner_answers_caps_query(ppm, false);
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 20000u);
    TEST_ASSERT(ppm->pe_contract.current_ma == 1250u);

    const uint16_t asked_ma[2] = {0u, 3000u};
    for(unsigned i = 0; i < 2u; i++) {
        mock_i2c_reset();
        TEST_ASSERT(send_set_power_level(ppm, false, asked_ma[i]) == UcsiPpmStatusOk);
        const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA);
        TEST_ASSERT(idx >= 0);
        TEST_ASSERT(((fifo_burst_object(idx, 0) >> 28) & 0x07u) == 2u);
        TEST_ASSERT(((fifo_burst_object(idx, 0) >> 10) & 0x3FFu) == 125u);
        simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
        simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
        TEST_ASSERT(ppm->pe_contract.current_ma == 1250u);
    }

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

    TEST_ASSERT(send_set_power_level(ppm, false, 5000u) == UcsiPpmStatusOk);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA);
    const uint8_t* fifo = &g_mock_txns[idx].data[1];
    const uint32_t rdo = (uint32_t)fifo[7] | ((uint32_t)fifo[8] << 8) |
                         ((uint32_t)fifo[9] << 16) | ((uint32_t)fifo[10] << 24);
    TEST_ASSERT(((rdo >> 10) & 0x3FFu) == 150u);

    ucsi_ppm_free(ppm);
    return true;
}

// USB PD Max Power at bits 24..31 in 0.5 W units (LsbControl = 0).
static UcsiPpmStatus send_set_power_level_src(UcsiPpm* ppm, uint16_t max_power_half_w, uint16_t op_ma) {
    uint8_t payload[7];
    build_set_power_level_payload(payload, true, op_ma);
    payload[2] = (uint8_t)max_power_half_w; // bits 24..31 = byte 3
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    uint8_t op = UCSI_PPM_OPCODE_SET_POWER_LEVEL;
    return ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
}

static uint8_t fifo_burst_object_count(int idx) {
    const MockI2cTxn* t = &g_mock_txns[idx];
    const uint16_t hdr = (uint16_t)(t->data[6] | ((uint16_t)t->data[7] << 8));
    return (uint8_t)((hdr >> 12) & 0x07u);
}

static uint32_t fifo_burst_object(int idx, uint8_t n) {
    const uint8_t* d = &g_mock_txns[idx].data[8 + 4 * n];
    return (uint32_t)d[0] | ((uint32_t)d[1] << 8) | ((uint32_t)d[2] << 16) | ((uint32_t)d[3] << 24);
}

// The re-advertisement's txn index, or -1 on a refusal. With an R3.0 partner
// the AMS parks for tSinkTx first, so it goes out on the tick after.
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
    TEST_ASSERT((fifo_burst_object(idx, 0) & 0x3FFu) == 150u);
    TEST_ASSERT((fifo_burst_object(idx, 1) & 0x3FFu) == 150u);
    simulate_tx_success(ppm);
    mock_txns_reset();

    const uint32_t rdo = make_request_rdo(2u, 1500u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) >= 0);
    let_supply_move(ppm);
    TEST_ASSERT(ucsi_ppm_notify_power_supply_ready(ppm) == UcsiPpmStatusOk);
    ucsi_ppm_tick(ppm);
    simulate_tx_success(ppm); // PS_RDY
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 9000u);
    TEST_ASSERT(ppm->pe_contract.current_ma == 1500u);
    TEST_ASSERT(!ucsi_ppm_pe_src_ams_in_progress(ppm));

    ucsi_ppm_free(ppm);
    return true;
}

static void send_set_pdos(UcsiPpm* ppm, bool source, const uint32_t* pdos, uint8_t count);

// SET_PDOS after the partner has heard the first list but before the
// contract: the contract is on the old list, and the new one goes out from
// Ready.
static bool test_pe_src_set_pdos_before_the_contract_readvertises_from_ready(void) {
    UcsiPpm* ppm = mock_attach(true);
    const Fusb302Status0RegBits s0 = {.vbusok = 1};
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;
    mock_txns_reset();
    g_mock_time_ms += 150;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) >= 0);
    simulate_tx_success(ppm); // the partner holds the first list

    const uint32_t list[2] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(9000, 3000, true, false, true, true),
    };
    send_set_pdos(ppm, true, list, 2u);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));

    const uint32_t rdo = make_request_rdo(1u, 1000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    let_supply_move(ppm);
    ucsi_ppm_notify_power_supply_ready(ppm);
    ucsi_ppm_tick(ppm);
    simulate_tx_success(ppm); // PS_RDY
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);

    mock_txns_reset();
    g_mock_time_ms += 25; // tSinkTx
    ucsi_ppm_tick(ppm);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA);
    TEST_ASSERT(idx >= 0);
    TEST_ASSERT(fifo_burst_object_count(idx) == 2u);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReadvertise);

    ucsi_ppm_free(ppm);
    return true;
}

// PPM_RESET takes SET_POWER_LEVEL's cut with the rest of the host policy, and
// the partner that contracted under the cut hears the full list.
static bool test_cmd_ppm_reset_lifts_the_power_level_cut(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    ppm->product_source_caps = ppm->config.source_caps;
    TEST_ASSERT(src_power_level_readvertised(ppm, 0u, 1500u) >= 0);
    simulate_tx_success(ppm);
    const uint32_t rdo = make_request_rdo(1u, 1500u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    let_supply_move(ppm);
    ucsi_ppm_notify_power_supply_ready(ppm);
    ucsi_ppm_tick(ppm);
    simulate_tx_success(ppm); // PS_RDY
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);

    mock_txns_reset();
    uint8_t op = UCSI_PPM_OPCODE_PPM_RESET;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
    TEST_ASSERT(read_cci(ppm) == UCSI_PPM_CCI_RESET_COMPLETED);
    g_mock_time_ms += 25; // tSinkTx
    ucsi_ppm_tick(ppm);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA);
    TEST_ASSERT(idx >= 0);
    TEST_ASSERT((fifo_burst_object(idx, 0) & 0x3FFu) == 300u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_set_power_level_source_power_cap_drops_pdos(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();

    // 20 W cap: 5 V / 3 A stays, 9 V / 3 A goes.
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
    simulate_tx_success(ppm); // PS_RDY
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
    simulate_tx_success(ppm); // PS_RDY
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);

    // The same cap again changes nothing: completed, no AMS.
    mock_txns_reset();
    TEST_ASSERT(send_set_power_level_src(ppm, 0u, 1500u) == UcsiPpmStatusOk);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(!ucsi_ppm_pe_src_ams_in_progress(ppm));
    g_mock_time_ms += 25;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) < 0);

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

    // No Request within tSenderResponse of the GoodCRC: Hard Reset (PD R3.2
    // §9.2.3.3).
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
    // 20 W cap: only the 5 V PDO is on offer.
    TEST_ASSERT(src_power_level_readvertised(ppm, 40u, 0u) >= 0);
    simulate_tx_success(ppm);
    mock_txns_reset();

    // The sink asks for the 9 V PDO the capped list dropped.
    const uint32_t rdo = make_request_rdo(2u, 3000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REJECT) >= 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 5000u);
    TEST_ASSERT(ppm->pe_contract.current_ma == 3000u);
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
    if(!source && count <= UCSI_PPM_MAX_PDOS && !(read_cci(ppm) & UCSI_PPM_CCI_ERROR)) {
        memcpy(g_mock_own_snk_pdos, pdos, count * sizeof(uint32_t));
        g_mock_own_snk_pdo_count = count;
    }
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

    g_mock_time_ms += 25;
    ucsi_ppm_tick(ppm);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA);
    TEST_ASSERT(idx >= 0);
    TEST_ASSERT(fifo_burst_object_count(idx) == 3u);
    // The flags of a later PDO are reserved on the wire.
    TEST_ASSERT((fifo_burst_object(idx, 2) & 0x3FFFFFu) == (pdos[2] & 0x3FFFFFu));
    simulate_tx_success(ppm);
    const uint32_t rdo = make_request_rdo(3u, 3000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    let_supply_move(ppm);
    ucsi_ppm_notify_power_supply_ready(ppm);
    ucsi_ppm_tick(ppm);
    simulate_tx_success(ppm); // PS_RDY
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 15000u);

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
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 5000u);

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
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 9000u);

    mock_i2c_reset();
    send_set_pdos(ppm, false, snk, 2u);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);

    ucsi_ppm_free(ppm);
    return true;
}

// The partner's Request names a position of the list it holds. SET_PDOS has
// replaced ours, but the new advertisement still waits out tSinkTx.
static bool test_pe_src_request_is_judged_by_the_list_the_partner_holds(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    const uint32_t pdos[2] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(15000, 3000, true, false, true, true),
    };
    mock_txns_reset();
    send_set_pdos(ppm, true, pdos, 2u);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) < 0);

    uint32_t rdo = make_request_rdo(2u, 2000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) >= 0);
    let_supply_move(ppm);
    TEST_ASSERT(g_mock_psu_last_voltage_mv == 9000u);
    ucsi_ppm_notify_power_supply_ready(ppm);
    ucsi_ppm_tick(ppm);
    simulate_tx_success(ppm); // PS_RDY
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 9000u);

    // The new list still goes out, and the Request it draws is judged by it.
    mock_txns_reset();
    g_mock_time_ms += 25;
    ucsi_ppm_tick(ppm);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA);
    TEST_ASSERT(idx >= 0);
    TEST_ASSERT((fifo_burst_object(idx, 1) & 0x3FFFFFu) == (pdos[1] & 0x3FFFFFu));
    simulate_tx_success(ppm);
    rdo = make_request_rdo(2u, 2000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    let_supply_move(ppm);
    TEST_ASSERT(g_mock_psu_last_voltage_mv == 15000u);

    ucsi_ppm_free(ppm);
    return true;
}

// Source in Ready on 5 V of a 5 V / 9 V list, with SET_PDOS just having put
// 15 V in the second place.
static UcsiPpm* mock_src_ready_with_a_new_list(const uint32_t** pdos_out) {
    static uint32_t list[2];
    list[0] = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    list[1] = ucsi_ppm_pdo_fixed_source(15000, 3000, true, false, true, true);
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    mock_txns_reset();
    send_set_pdos(ppm, true, list, 2u);
    *pdos_out = list;
    return ppm;
}

// A verdict is about the frame it names. The advertisement the chip refuses
// is taken back at the Request for the old list, and no verdict but the
// Accept's own starts tSrcTransition.
static bool test_pe_src_supply_waits_for_the_accept_behind_a_refused_advertisement(void) {
    const uint32_t* pdos;
    UcsiPpm* ppm = mock_src_ready_with_a_new_list(&pdos);
    g_mock_fifos_nack_count = 100;
    g_mock_time_ms += 25; // tSinkTx
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReadvertise);
    TEST_ASSERT(ppm->prl_tx_refused);
    g_mock_psu_calls = 0;

    const uint32_t rdo = make_request_rdo(2u, 2000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply);
    // Only the Accept is left to send; the advertisement waits for Ready.
    TEST_ASSERT(ppm->prl_tx_queue_count == 1u);
    TEST_ASSERT(ppm->pe_deferred_ams != 0u);

    simulate_tx_success(ppm); // of nothing the Accept is in
    for(unsigned i = 0; i < 8u; i++) {
        g_mock_time_ms += 5;
        ucsi_ppm_tick(ppm);
    }
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) < 0);
    TEST_ASSERT(g_mock_psu_calls == 0);

    g_mock_fifos_nack_count = 0;
    g_mock_time_ms += 5;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) >= 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) < 0);
    let_supply_move(ppm);
    TEST_ASSERT(g_mock_psu_calls == 1);
    TEST_ASSERT(g_mock_psu_last_voltage_mv == 9000u);

    ucsi_ppm_free(ppm);
    return true;
}

// tSinkTx counts from the Rp write that put SinkTxNG on the pin: a write
// that failed warned nobody (PD R3.2 §7.31.13.1).
static bool test_pe_src_sink_tx_counts_from_the_rp_write(void) {
    static uint32_t list[2];
    list[0] = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    list[1] = ucsi_ppm_pdo_fixed_source(15000, 3000, true, false, true, true);
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    mock_txns_reset();
    g_mock_write_fail_count = 1;
    send_set_pdos(ppm, true, list, 2u);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(!ppm->cmp_host_cur_valid);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) <= 5u);

    g_mock_time_ms += 25;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->cmp_host_cur == (uint8_t)UcsiPpmRpCurrent1A5);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) < 0);

    g_mock_time_ms += 20;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReadvertise);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) >= 0);

    ucsi_ppm_free(ppm);
    return true;
}

static void simulate_collision_with_message(UcsiPpm* ppm, uint8_t msg_type, const uint32_t* objects, uint8_t obj_count);

// An advertisement that collided with a Request for the old list is not
// retried into the transition that Request starts: it goes out from Ready.
static bool test_pe_src_collided_advertisement_waits_for_ready(void) {
    const uint32_t* pdos;
    UcsiPpm* ppm = mock_src_ready_with_a_new_list(&pdos);
    g_mock_time_ms += 25; // tSinkTx
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReadvertise);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) >= 0);
    mock_txns_reset();

    uint32_t rdo = make_request_rdo(2u, 2000u);
    simulate_collision_with_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply);
    TEST_ASSERT(!ppm->prl_tx_retry_pending);
    let_goodcrc_clear(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) >= 0);
    let_supply_move(ppm);
    TEST_ASSERT(g_mock_psu_last_voltage_mv == 9000u);
    ucsi_ppm_notify_power_supply_ready(ppm);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) < 0);
    simulate_tx_success(ppm); // PS_RDY
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);

    g_mock_time_ms += 25; // tSinkTx
    ucsi_ppm_tick(ppm);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA);
    TEST_ASSERT(idx >= 0);
    TEST_ASSERT((fifo_burst_object(idx, 1) & 0x3FFFFFu) == (pdos[1] & 0x3FFFFFu));
    simulate_tx_success(ppm);
    rdo = make_request_rdo(2u, 2000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    let_supply_move(ppm);
    TEST_ASSERT(g_mock_psu_last_voltage_mv == 15000u);

    ucsi_ppm_free(ppm);
    return true;
}

// The contract is what the partner was told: a PS_RDY the chip has not taken
// changes nothing, and one with no verdict counts from its write.
static bool test_contract_waits_for_ps_rdy_to_be_delivered(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    const uint32_t rdo = make_request_rdo(2u, 2000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    let_supply_move(ppm);
    mock_txns_reset();
    g_mock_fifos_nack_count = 100;
    ucsi_ppm_notify_power_supply_ready(ppm);
    for(unsigned i = 0; i < 5u; i++) {
        g_mock_time_ms += 5;
        ucsi_ppm_tick(ppm);
    }
    UcsiPpmContractInfo contract;
    TEST_ASSERT(ppm->prl_tx_refused);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply);
    TEST_ASSERT(ucsi_ppm_get_contract(ppm, &contract) == UcsiPpmStatusOk);
    TEST_ASSERT(contract.voltage_mv == 5000u);
    TEST_ASSERT(ucsi_ppm_pe_next_timeout_ms(ppm) != 0u);

    g_mock_fifos_nack_count = 0;
    g_mock_time_ms += 5;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) >= 0);
    // Written on a window read for it, in a pass before this one.
    const uint32_t left = TEST_PE_TX_VERDICT_MS - (g_mock_time_ms - ppm->prl_tx_inflight_at_ms);
    TEST_ASSERT(ucsi_ppm_pe_next_timeout_ms(ppm) == left);
    g_mock_time_ms += left - 1u;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply);
    g_mock_time_ms += 1;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(ucsi_ppm_get_contract(ppm, &contract) == UcsiPpmStatusOk);
    TEST_ASSERT(contract.voltage_mv == 9000u);

    ucsi_ppm_free(ppm);
    return true;
}

static UcsiPpm* mock_snk_ready(void);

// The same when the partner speaks before any tick has noticed the window
// was over: its message is not one spoken over our PS_RDY.
static bool test_contract_in_place_when_the_partner_speaks_past_the_ps_rdy_window(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    const uint32_t rdo = make_request_rdo(2u, 2000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    let_supply_move(ppm);
    ucsi_ppm_notify_power_supply_ready(ppm);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) >= 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply);
    mock_txns_reset();

    g_mock_time_ms += TEST_PE_TX_VERDICT_MS + 1u;
    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SINK_CAP, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);
    UcsiPpmContractInfo contract;
    TEST_ASSERT(ucsi_ppm_get_contract(ppm, &contract) == UcsiPpmStatusOk);
    TEST_ASSERT(contract.voltage_mv == 9000u);
    let_goodcrc_clear(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SINK_CAPS_DATA) >= 0);

    ucsi_ppm_free(ppm);
    return true;
}

// A PDO with no current is no PDO: as a sink one it would leave the first
// Request nothing of ours to be bounded by.
static bool test_cmd_set_pdos_refuses_a_pdo_without_current(void) {
    UcsiPpm* ppm = mock_snk_ready();
    const UcsiPpmPdoList before = ppm->config.sink_caps;
    const uint32_t snk = ucsi_ppm_pdo_fixed_sink(5000, 0, true, false, false, true, true);
    send_set_pdos(ppm, false, &snk, 1u);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_INVALID_CMD_PARAMS);
    TEST_ASSERT(ppm->config.sink_caps.count == before.count);
    TEST_ASSERT(ppm->config.sink_caps.pdos[0] == before.pdos[0]);

    ucsi_ppm_free(ppm);
    return true;
}

// vSafe5V is requested even when our list holds nothing the source offers,
// but with the current of our own 5 V PDO, not the source's.
static bool test_pe_snk_fallback_request_stays_within_our_sink_caps(void) {
    UcsiPpm* ppm = mock_attach(false);
    ppm->config.sink_caps.pdos[0] = ucsi_ppm_pdo_fixed_sink(5000, 0, true, false, false, true, true);
    mock_txns_reset();
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 5000, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    let_goodcrc_clear(ppm);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA);
    TEST_ASSERT(idx >= 0);
    TEST_ASSERT(((fifo_burst_object(idx, 0) >> 28) & 0x07u) == 1u);
    TEST_ASSERT(((fifo_burst_object(idx, 0) >> 10) & 0x3FFu) == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// The same for a SET_POWER_LEVEL cap not yet advertised.
static bool test_pe_src_request_ignores_a_power_level_cap_not_yet_advertised(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    mock_txns_reset();
    TEST_ASSERT(send_set_power_level_src(ppm, 0u, 1500u) == UcsiPpmStatusOk);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) < 0);

    const uint32_t rdo = make_request_rdo(1u, 3000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) >= 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REJECT) < 0);
    let_supply_move(ppm);
    TEST_ASSERT(g_mock_psu_last_current_ma == 3000u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool stub_pdos_accept_from_120ma(void* ctx, bool source, const UcsiPpmPdoList* pdos) {
    (void)ctx;
    (void)source;
    for(uint8_t i = 0; i < pdos->count; ++i) {
        if(ucsi_ppm_pdo_fixed_current_ma(pdos->pdos[i]) < 120u) {
            return false;
        }
    }
    return true;
}

// A cap can cut a PDO to a current the supply cannot regulate at: the
// product judges the list the cap leaves as it judges one from SET_PDOS.
static bool test_set_power_level_source_asks_the_product(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    ppm->config.pdos_accept = stub_pdos_accept_from_120ma;
    mock_txns_reset();

    (void)send_set_power_level_src(ppm, 0u, 100u);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_PPM_POLICY_CONFLICT);
    TEST_ASSERT(ppm->pe_src_max_current_ma == 0u);
    g_mock_time_ms += 25;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) < 0);

    TEST_ASSERT(send_set_power_level_src(ppm, 0u, 1500u) == UcsiPpmStatusOk);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));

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

    // The error dropped the series.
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
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);

    TEST_ASSERT(send_set_power_level(ppm, false, 1500u) == UcsiPpmStatusOk);
    const uint32_t cci = read_cci(ppm);
    TEST_ASSERT(cci & UCSI_PPM_CCI_ERROR);

    ucsi_ppm_free(ppm);
    return true;
}

// Returns the CCI.
static uint32_t send_get_pdos_partner_role(UcsiPpm* ppm, bool source, uint8_t pdo_offset, uint8_t num_pdos, uint8_t* out_payload, size_t out_len) {
    uint8_t payload[7] = {0};
    // Connector 1; bit 23 (CONTROL byte 2 bit 7) is Partner PDO.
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
    TEST_ASSERT(ppm->pe_received_pdo_count == 0u);

    uint8_t resp[8];
    const uint32_t cci = send_get_pdos_partner(ppm, 0u, 1u, resp, sizeof(resp));
    TEST_ASSERT(cci & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_CC_COMMUNICATION);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_hard_reset_counter_resets_on_ready(void) {
    // A contract refills the Hard Reset budget, or a long session burns
    // through it.
    UcsiPpm* ppm = mock_attach(false);
    g_mock_time_ms += 600;
    ucsi_ppm_tick(ppm);
    simulate_hard_reset_sent(ppm);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 1u);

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

static UcsiPpm* mock_snk_ready(void) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    partner_answers_caps_query(ppm, false);
    return ppm;
}

// A product whose charger holds no input limit under 100 mA: a sink PDO or
// a SET_POWER_LEVEL current under it is a Policy Conflict with nothing
// changed and nothing sent, at init an invalid config; 100 mA passes. A
// source that offers less is asked for its offer with Capability Mismatch
// and our minimum as the maximum current.
static bool test_snk_currents_under_the_products_minimum_are_refused(void) {
    UcsiPpm* raw = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    cfg.sink_min_current_ma = 100u;
    cfg.sink_caps.pdos[0] = ucsi_ppm_pdo_fixed_sink(5000, 90, true, false, false, true, true);
    TEST_ASSERT(ucsi_ppm_init(raw, &cfg) == UcsiPpmStatusInvalidConfig);
    cfg.sink_caps.pdos[0] = ucsi_ppm_pdo_fixed_sink(5000, 100, true, false, false, true, true);
    TEST_ASSERT(ucsi_ppm_init(raw, &cfg) == UcsiPpmStatusOk);
    ucsi_ppm_free(raw);

    static const uint16_t pdo_ma[] = {10u, 90u, 100u, 110u};
    for(unsigned k = 0u; k < COUNT_OF(pdo_ma); k++) {
        UcsiPpm* ppm = mock_snk_ready();
        ppm->config.sink_min_current_ma = 100u;
        const UcsiPpmPdoList before = ppm->config.sink_caps;
        mock_txns_reset();
        const uint32_t cap = ucsi_ppm_pdo_fixed_sink(5000, pdo_ma[k], true, false, false, true, true);
        send_set_pdos(ppm, false, &cap, 1);
        ucsi_ppm_tick(ppm);
        const bool refused = (read_cci(ppm) & UCSI_PPM_CCI_ERROR) != 0u;
        TEST_ASSERT(refused == (pdo_ma[k] < 100u));
        if(refused) {
            TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_PPM_POLICY_CONFLICT);
            TEST_ASSERT(memcmp(&before, &ppm->config.sink_caps, sizeof(before)) == 0);
            TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);
        }
        ucsi_ppm_free(ppm);
    }
    // The minimum is the sink's: a source PDO under it is no conflict.
    UcsiPpm* src = mock_snk_ready();
    src->config.sink_min_current_ma = 100u;
    const uint32_t offer = ucsi_ppm_pdo_fixed_source(5000, 50, true, false, true, true);
    send_set_pdos(src, true, &offer, 1);
    ucsi_ppm_tick(src);
    TEST_ASSERT(!(read_cci(src) & UCSI_PPM_CCI_ERROR));
    ucsi_ppm_free(src);

    static const uint16_t level_ma[] = {50u, 100u};
    for(unsigned k = 0u; k < COUNT_OF(level_ma); k++) {
        UcsiPpm* ppm = mock_snk_ready();
        ppm->config.sink_min_current_ma = 100u;
        mock_txns_reset();
        send_set_power_level(ppm, false, level_ma[k]);
        ucsi_ppm_tick(ppm);
        const bool refused = (read_cci(ppm) & UCSI_PPM_CCI_ERROR) != 0u;
        TEST_ASSERT(refused == (level_ma[k] < 100u));
        if(refused) {
            TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_PPM_POLICY_CONFLICT);
            TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);
            TEST_ASSERT(ppm->pe_contract.current_ma == 3000u);
        } else {
            TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) >= 0);
            TEST_ASSERT(((ppm->pe_current_rdo >> 10) & 0x3FFu) * 10u == 100u);
        }
        ucsi_ppm_free(ppm);
    }

    UcsiPpm* ppm = mock_attach(false);
    ppm->config.sink_min_current_ma = 100u;
    mock_txns_reset();
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 50, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) >= 0);
    const uint32_t rdo = ppm->pe_current_rdo;
    TEST_ASSERT(((rdo >> 10) & 0x3FFu) * 10u == 50u);
    TEST_ASSERT((rdo & 0x3FFu) * 10u == 100u);
    TEST_ASSERT(rdo & (1u << 26));
    ucsi_ppm_free(ppm);
    return true;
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

// A source contract made on a list of the OPM's: the product's list coming
// back is advertised, or the partner would Request by position from a list
// it never saw.
static bool test_cmd_ppm_reset_readvertises_a_restored_source_list(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    uint8_t op = UCSI_PPM_OPCODE_PPM_RESET;

    // The mock put its second PDO straight into the config.
    ppm->product_source_caps = ppm->config.source_caps;

    // The product's list still in place: nothing to say.
    mock_txns_reset();
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
    g_mock_time_ms += 30; // past tSinkTx, were anything parked
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) < 0);

    // As after a SET_PDOS the partner was told of.
    ppm->config.source_caps.pdos[1] = ucsi_ppm_pdo_fixed_source(7000, 2000, false, false, false, false);
    ppm->pe_src_caps_seen = ppm->config.source_caps;
    mock_txns_reset();
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
    TEST_ASSERT(read_cci(ppm) == UCSI_PPM_CCI_RESET_COMPLETED);
    TEST_ASSERT(ppm->config.source_caps.pdos[1] == ppm->product_source_caps.pdos[1]);
    g_mock_time_ms += 30;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) >= 0);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_ppm_reset_puts_the_sink_path_back_on(void) {
    // docs/ucsi-commands.md §7 PPM_RESET; the product is not asked when the
    // path is on already.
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
// while nobody is attached.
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

// PD R3.2 §6.3.16, docs/policy-engine.md §4: a message we do not implement
// owes the partner Not_Supported, Reject at R2.0.

static bool test_pe_unsupported_control_gets_not_supported(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_i2c_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_GET_REVISION, NULL, 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) >= 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_unsupported_data_gets_not_supported(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_i2c_reset();

    // VDM header bit 15 clear is Unstructured, the case that owes
    // Not_Supported. Structured VDMs get NAK (test_pe_structured_vdm_gets_nak).
    const uint32_t vdo = 0u;
    simulate_pd_message(ppm, PD_MSG_TYPE_VENDOR_DEFINED, &vdo, 1);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) >= 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_responses_do_not_draw_not_supported(void) {
    // Replying to a reply would ping-pong forever. Ping needs no answer
    // either (PD R3.2 §6.3.5).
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

static uint8_t fifo_burst_spec_rev(int idx) {
    const MockI2cTxn* t = &g_mock_txns[idx];
    const uint16_t hdr = (uint16_t)(t->data[6] | ((uint16_t)t->data[7] << 8));
    return (uint8_t)((hdr >> 6) & 0x3u);
}

static UcsiPpm* mock_snk_ready_rev(uint8_t rev) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    simulate_pd_message_rev(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1, rev);
    simulate_pd_message_rev(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0, rev);
    simulate_pd_message_rev(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0, rev);
    partner_answers_caps_query(ppm, false);
    return ppm;
}

// The chip's AUTO_CRC acknowledges every Message Type but
// Get_Source_Cap_Extended (0x11), measured on a PD analyser; PRL sends that
// GoodCRC itself (PRL_HW_GOODCRC_SKIPPED_MSG_TYPE).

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
    // The one MessageID step belongs to the SCEDB this request produced: an
    // acknowledgement never consumes one.
    TEST_ASSERT(ppm->prl_next_tx_msg_id == 1u);
    TEST_ASSERT(find_extended_fifo_burst(PD_EXT_MSG_TYPE_SOURCE_CAPS) >= 0);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_prl_no_software_goodcrc_when_chip_acks(void) {
    UcsiPpm* ppm = mock_attach(false);
    mock_txns_reset();

    // AUTO_CRC acknowledges Get_Sink_Cap; a software GoodCRC on top would put
    // two on the wire for one frame.
    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SINK_CAP, NULL, 0);

    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_GOODCRC) < 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SINK_CAPS_DATA) >= 0);

    // The chip acknowledges Get_Sink_Cap_Extended (0x16) too, measured, so no
    // second GoodCRC either.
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

// A collision while the software GoodCRC is on the wire is the GoodCRC's:
// nothing of ours to retry. The chip's FIFO is cleared so the next frame does
// not go out behind the remains of the aborted one.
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
    // The retried copy is acknowledged again.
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
// drain, and the second waits for the first's verdict as well.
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

    TEST_ASSERT(goodcrc_went_out());
    TEST_ASSERT(find_extended_fifo_burst(PD_EXT_MSG_TYPE_SOURCE_CAPS) < 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) < 0);
    TEST_ASSERT(ppm->prl_tx_queue_count == 2u);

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

    // GoodCRC (Control) and Source_Capabilities_Extended (Extended) are both
    // type 0x01. The acknowledgement is on a 1.1 ms clock, the answer is not.
    // A staged acknowledgement shows as a TX_START write to CONTROL0, not a
    // burst.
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
    let_goodcrc_clear(ppm);
    TEST_ASSERT(find_extended_fifo_burst(PD_EXT_MSG_TYPE_SOURCE_CAPS) >= 0);

    ucsi_ppm_free(ppm);
    return true;
}

// A MessageID other than predicted: a retransmission we never saw, or a
// partner that reset its counter.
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

    // The frame the chip skips, id 6.
    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SOURCE_CAP_EXT, NULL, 0);
    TEST_ASSERT(!ppm->phy_tx_staged);
    let_goodcrc_clear(ppm);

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

// Anything we send while a GoodCRC is staged flushes the FIFO first, or the
// stale acknowledgement would go out in front of the message.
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

// INTERRUPTA..INTERRUPT (0x3E..0x42) in one transaction, and no single read of
// STATUS0 or STATUS1 after it.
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
// before the pump has read it.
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
// power-role swap (docs/protocol.md §5). A dropped PS_RDY would leave the
// partner to run out tPSSourceOn into a Hard Reset.
static bool test_prl_refused_write_is_retried_with_the_same_id(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_txns_reset();
    const uint8_t id_before = ppm->prl_next_tx_msg_id;

    // The chip acknowledges Get_Revision itself, so the Not_Supported answer
    // is the first FIFO write, and it is refused.
    g_mock_fifos_nack_count = 1;
    simulate_pd_message(ppm, PD_MSG_TYPE_GET_REVISION, NULL, 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) < 0);
    TEST_ASSERT(ppm->prl_tx_queue_count > 0u);
    TEST_ASSERT(ppm->prl_tx_refused);
    TEST_ASSERT(ppm->prl_next_tx_msg_id == id_before);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) <= 5u);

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
// going to take the frame: PE hears a transmission failure, as after the
// chip's own exhausted retries.
static bool test_prl_refused_write_gives_up_after_the_limit(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_txns_reset();

    g_mock_fifos_nack_count = 1000;
    simulate_pd_message(ppm, PD_MSG_TYPE_GET_REVISION, NULL, 0);
    TEST_ASSERT(ppm->prl_tx_queue_count > 0u);
    TEST_ASSERT(ppm->prl_tx_refused);
    const uint32_t refused_at = g_mock_time_ms;

    while((uint32_t)(g_mock_time_ms + 5u - refused_at) < 250u) {
        g_mock_time_ms += 5;
        ucsi_ppm_tick(ppm);
        TEST_ASSERT(ppm->prl_tx_refused);
        TEST_ASSERT(ppm->prl_tx_queue_count > 0u);
        TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    }
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) < 0);

    // The Soft_Reset is queued while the chip still refuses.
    g_mock_time_ms += 5;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(!ppm->prl_tx_refused);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForSoftResetAccept);
    TEST_ASSERT(ppm->prl_tx_queue_count > 0u);

    g_mock_fifos_nack_count = 0;
    g_mock_time_ms += 5;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOFT_RESET) >= 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED) < 0);
    TEST_ASSERT(ppm->prl_tx_queue_count == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// SenderResponse runs from the GoodCRC to our frame. A frame the chip still
// refuses has not started the exchange, so its AMS does not time out under it
// (docs/protocol.md §5).
static bool test_pe_refused_dr_swap_does_not_time_out_unwritten(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_txns_reset();
    g_mock_fifos_nack_count = 1000;
    TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(ppm, true) == UcsiPpmStatusOk);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForDrSwapResponse);

    for(unsigned i = 0; i < 12u; i++) {
        mock_txns_reset();
        g_mock_time_ms += 5;
        ucsi_ppm_tick(ppm);
        TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForDrSwapResponse);
    }

    g_mock_fifos_nack_count = 0;
    g_mock_time_ms += 5;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_DR_SWAP) >= 0);
    simulate_tx_success(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(ppm->pe_data_role_is_dfp);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);

    ucsi_ppm_free(ppm);
    return true;
}

// A Hard Reset takes the frames of the exchange it ends with it: none of them
// may reach the partner after the signalling.
static bool test_pe_hard_reset_drops_unsent_frames(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_txns_reset();
    g_mock_fifos_nack_count = 1000;
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1000u) == UcsiPpmStatusOk);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);

    for(unsigned i = 0; i < 300u && ppm->pe_state != (int)UcsiPpmPePendingHardResetSent; i++) {
        mock_txns_reset();
        g_mock_time_ms += 5;
        ucsi_ppm_tick(ppm);
    }
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);
    TEST_ASSERT(ppm->prl_tx_queue_count == 0u);
    TEST_ASSERT(!ppm->prl_tx_refused);

    g_mock_fifos_nack_count = 0;
    mock_txns_reset();
    g_mock_time_ms += 5;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(mock_find_fifo_burst() < 0);

    ucsi_ppm_free(ppm);
    return true;
}

// The data role flips once our Accept is through (PD R3.2 §6.3.9). An Accept
// the chip never sends leaves the roles as they were.
static bool test_pe_dr_swap_accept_never_sent_keeps_the_role(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_txns_reset();
    g_mock_fifos_nack_count = 1000;
    simulate_pd_message(ppm, PD_MSG_TYPE_DR_SWAP, NULL, 0);
    TEST_ASSERT(!ppm->pe_data_role_is_dfp);

    for(unsigned i = 0; i < 300u && ppm->pe_state == (int)UcsiPpmPeSnkReady; i++) {
        mock_txns_reset();
        g_mock_time_ms += 5;
        ucsi_ppm_tick(ppm);
        TEST_ASSERT(!ppm->pe_data_role_is_dfp);
    }
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForSoftResetAccept);

    g_mock_fifos_nack_count = 0;
    mock_txns_reset();
    g_mock_time_ms += 5;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(!ppm->pe_data_role_is_dfp);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOFT_RESET);
    TEST_ASSERT(idx >= 0);
    const uint8_t* fifo = &g_mock_txns[idx].data[1];
    const uint16_t hdr = (uint16_t)(fifo[5] | ((uint16_t)fifo[6] << 8));
    TEST_ASSERT((hdr & (1u << 5)) == 0u); // Port Data Role = UFP

    ucsi_ppm_free(ppm);
    return true;
}

static unsigned count_fifo_bursts_by_msg_type(uint8_t want_type);

// Our DR_Swap Accept refused by the chip, then the partner's PR_Swap before
// it went: the Accept is dropped, the roles stay, and the PR_Swap alone is
// answered.
static bool test_pe_unsent_dr_swap_accept_goes_with_a_pr_swap(void) {
    UcsiPpm* ppm = mock_snk_ready();
    g_mock_fifos_nack_count = 1;
    simulate_pd_message(ppm, PD_MSG_TYPE_DR_SWAP, NULL, 0);
    TEST_ASSERT(ppm->pe_dr_swap_accept_pending);
    mock_txns_reset();
    simulate_pd_message(ppm, PD_MSG_TYPE_PR_SWAP, NULL, 0);
    TEST_ASSERT(!ppm->pe_dr_swap_accept_pending);
    TEST_ASSERT(ucsi_ppm_pe_pr_swap_in_progress(ppm));
    for(unsigned i = 0; i < 4u; i++) {
        g_mock_time_ms += 5;
        ucsi_ppm_tick(ppm);
    }
    TEST_ASSERT(count_fifo_bursts_by_msg_type(PD_MSG_TYPE_ACCEPT) == 1u);
    TEST_ASSERT(ppm->prl_tx_queue_count == 0u);
    TEST_ASSERT(!ppm->pe_data_role_is_dfp);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT);
    const uint8_t* fifo = &g_mock_txns[idx].data[1];
    const uint16_t hdr = (uint16_t)(fifo[5] | ((uint16_t)fifo[6] << 8));
    TEST_ASSERT((hdr & (1u << 5)) == 0u); // Port Data Role = UFP

    ucsi_ppm_free(ppm);
    return true;
}

static bool fifo_burst_dfp(int idx) {
    const uint8_t* fifo = &g_mock_txns[idx].data[1];
    const uint16_t hdr = (uint16_t)(fifo[5] | ((uint16_t)fifo[6] << 8));
    return (hdr & (1u << 5)) != 0u;
}

// Our DR_Swap Accept written, its GoodCRC lost, and the partner's next
// message comes `after_ms` later with no tick in between: past the verdict
// window the swap is done, and the answer goes out in the new role.
static bool pe_written_dr_swap_accept_ends_before_the_next_message(uint32_t after_ms) {
    UcsiPpm* ppm = mock_snk_ready();
    simulate_pd_message(ppm, PD_MSG_TYPE_DR_SWAP, NULL, 0);
    TEST_ASSERT(ppm->pe_dr_swap_accept_pending && ppm->pe_dr_swap_accept_written);
    g_mock_time_ms += after_ms;
    mock_txns_reset();
    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SINK_CAP, NULL, 0);
    TEST_ASSERT(ppm->pe_data_role_is_dfp);
    TEST_ASSERT(!ppm->pe_dr_swap_accept_pending);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_SINK_CAPS_DATA);
    TEST_ASSERT(idx >= 0);
    TEST_ASSERT(fifo_burst_dfp(idx));

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_written_dr_swap_accept_ends_at_15_ms(void) {
    return pe_written_dr_swap_accept_ends_before_the_next_message(15u);
}

static bool test_pe_written_dr_swap_accept_ends_at_18_ms(void) {
    return pe_written_dr_swap_accept_ends_before_the_next_message(18u);
}

// Two DR_Swaps, the first Accept's GoodCRC lost: two swaps, back to UFP.
static bool test_pe_two_dr_swaps_after_a_lost_goodcrc_end_where_they_began(void) {
    UcsiPpm* ppm = mock_snk_ready();
    simulate_pd_message(ppm, PD_MSG_TYPE_DR_SWAP, NULL, 0);
    g_mock_time_ms += 18;
    mock_txns_reset();
    simulate_pd_message(ppm, PD_MSG_TYPE_DR_SWAP, NULL, 0);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT);
    TEST_ASSERT(idx >= 0);
    TEST_ASSERT(fifo_burst_dfp(idx));
    simulate_tx_success(ppm);
    TEST_ASSERT(!ppm->pe_dr_swap_accept_pending);
    TEST_ASSERT(!ppm->pe_data_role_is_dfp);

    ucsi_ppm_free(ppm);
    return true;
}

// The same with a second DR_Swap: one Accept goes, and the role flips once.
static bool test_pe_unsent_dr_swap_accept_goes_with_a_second_dr_swap(void) {
    UcsiPpm* ppm = mock_snk_ready();
    g_mock_fifos_nack_count = 1;
    simulate_pd_message(ppm, PD_MSG_TYPE_DR_SWAP, NULL, 0);
    mock_txns_reset();
    simulate_pd_message(ppm, PD_MSG_TYPE_DR_SWAP, NULL, 0);
    TEST_ASSERT(ppm->pe_dr_swap_accept_pending);
    simulate_tx_success(ppm);
    for(unsigned i = 0; i < 4u; i++) {
        g_mock_time_ms += 5;
        ucsi_ppm_tick(ppm);
    }
    TEST_ASSERT(count_fifo_bursts_by_msg_type(PD_MSG_TYPE_ACCEPT) == 1u);
    TEST_ASSERT(!ppm->pe_dr_swap_accept_pending);
    TEST_ASSERT(ppm->pe_data_role_is_dfp);

    ucsi_ppm_free(ppm);
    return true;
}

// A read the bus corrupted comes back as all ones (seen on the bench, another
// master during the host's boot). Decoded, that is Rp 3 A, a collision, VBUS
// back and a partner's Hard Reset at once. The chip cannot produce such a
// block: none of it is acted on, and the port starts over.
static bool test_tick_starts_over_on_an_all_ones_block(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_txns_reset();

    for(uint8_t reg = Fusb302RegInterruptA; reg <= Fusb302RegInterrupt; ++reg) {
        g_mock_regs[reg] = 0xFFu;
    }
    ucsi_ppm_notify_fusb302_irq(ppm);
    ucsi_ppm_tick(ppm);

    // Not a session rebuilt after a Hard Reset, but the port started over.
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery);

    ucsi_ppm_free(ppm);
    return true;
}

// Seen on the bench: the rebuild after a Hard Reset landed on a bus another
// master held. TC re-applies the whole configuration for its state from the
// tick until the chip takes it, not to run a chip that has half of it.
// A chip that stays silent is retried fast a few times, then once a second.
static bool test_tc_chip_configuration_retry_backs_off(void) {
    UcsiPpm* ppm = mock_snk_ready();
    g_mock_write_fail_count = 100000;
    simulate_hard_reset_rx(ppm);
    TEST_ASSERT(ppm->tc_phy_config_pending);
    for(unsigned i = 0; i < 3u * UCSI_PPM_TC_PHY_CONFIG_FAST_RETRIES; ++i) {
        mock_txns_reset();
        g_mock_time_ms += 10;
        ucsi_ppm_tick(ppm);
    }
    TEST_ASSERT(ppm->tc_phy_config_pending);
    TEST_ASSERT(ppm->tc_phy_config_attempts == UCSI_PPM_TC_PHY_CONFIG_FAST_RETRIES);
    TEST_ASSERT(ucsi_ppm_tc_next_timeout_ms(ppm) > 10u);
    g_mock_write_fail_count = 0;

    ucsi_ppm_free(ppm);
    return true;
}

// The policy engine in Error holds no contract: nothing there would notice
// the partner ending it.
static bool test_pe_error_drops_the_contract(void) {
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(ucsi_ppm_pe_has_contract(ppm));
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1500u) == UcsiPpmStatusOk);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    ppm->connector_status_change = 0u;

    // SenderResponse runs out and the Hard Reset cannot be written.
    g_mock_write_fail_count = 100000;
    g_mock_time_ms += 60;
    ucsi_ppm_tick(ppm);
    g_mock_write_fail_count = 0;
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeStateError);
    TEST_ASSERT(!ucsi_ppm_pe_has_contract(ppm));
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 0u);
    TEST_ASSERT(ppm->connector_status_change & UCSI_PPM_CSC_NEGOTIATED_PL_CHANGE);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_prl_reset_forgets_a_deferred_give_up(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ppm->prl_tx_give_up_pending = true;
    ucsi_ppm_prl_soft_reset(ppm);
    TEST_ASSERT(!ppm->prl_tx_give_up_pending);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_reapplies_the_chip_configuration_after_a_failed_write(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_txns_reset();

    g_mock_write_fail_count = 1000;
    simulate_hard_reset_rx(ppm);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachedSnk);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    TEST_ASSERT(ppm->tc_phy_config_pending);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) <= 10u);

    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->tc_phy_config_pending);
    TEST_ASSERT(ppm->tc_phy_config_attempts >= 1u);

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
    // SWITCHES1.SPEC_REV must not follow us up to R3.0: the field's encoding
    // stops at R2.0, and 10b there was measured to make the chip stop sending
    // GoodCRC for whole message types.
    TEST_ASSERT(((g_mock_regs[Fusb302RegSwitches1] >> 5) & 0x3u) == UCSI_PPM_SPEC_REV_2_0);

    ucsi_ppm_free(ppm);
    return true;
}

// SWITCHES1 also carries Power Role and Data Role for the auto-GoodCRC header:
// left unwritten at attach, a source acknowledges frames as a sink.
static bool test_phy_goodcrc_header_matches_our_roles(void) {
    UcsiPpm* ppm = mock_attach(true);
    uint8_t sw1 = g_mock_regs[Fusb302RegSwitches1];
    TEST_ASSERT((sw1 & (1u << 7)) != 0u); // Power Role = Source
    TEST_ASSERT((sw1 & (1u << 4)) != 0u); // Data Role = DFP
    ucsi_ppm_free(ppm);

    ppm = mock_attach(false);
    sw1 = g_mock_regs[Fusb302RegSwitches1];
    TEST_ASSERT((sw1 & (1u << 7)) == 0u); // Power Role = Sink
    TEST_ASSERT((sw1 & (1u << 4)) == 0u); // Data Role = UFP
    // AUTO_CRC must survive the role write, or the chip stops acknowledging
    // altogether.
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
    // field.
    TEST_ASSERT(((g_mock_regs[Fusb302RegSwitches1] >> 5) & 0x3u) == UCSI_PPM_SPEC_REV_2_0);
    // In the chip it changes the retry count: nRetryCount is 3 for an R2.0
    // partner.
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

    // 00b is not "below everything we speak": it floors at R2.0.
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

    // Get_Revision (0x18) is Reserved in PD 2.0: Reject is the refusal it can
    // read.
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

    // The revision describes the partner, so it dies with the connection, or
    // one PD 2.0 charger would hold us at R2.0 until reboot.
    g_mock_time_ms = 400;
    simulate_vbus_changed(ppm, false);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);
    TEST_ASSERT(ppm->prl_our_spec_rev == UCSI_PPM_SPEC_REV_3_0);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_prl_spec_rev_restored_by_library_reset(void) {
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

// PD R3.2 §6.4.12.2: a Structured VDM we do not implement is answered by
// echoing the header with Command Type NAK, not by Not_Supported.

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

// PD R3.2 §7.17, §7.18: capability queries are not optional, and as a DRP we
// answer both (PE_DR_SNK_Give_Source_Cap). Refusing them leaves the partner
// unable to finish discovery.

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

// A Source may re-advertise at any time; PD R3.2 §9.2.4 sends that through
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
    // The advertised 2 A, not the old contract's 3 A.
    TEST_ASSERT(((rdo >> 10) & 0x3FFu) == 200u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_get_contract_reports_none_when_no_contract(void) {
    // The fields are zeroed, not left as the caller had them.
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
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(ppm->pe_contract.current_ma == 3000u); // PDO max

    TEST_ASSERT(send_set_power_level(ppm, false, 1500u) == UcsiPpmStatusOk);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);

    TEST_ASSERT(ppm->pe_contract.current_ma == 1500u);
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

    // The counters are reset before the Soft_Reset goes out, so it carries
    // MessageID 0.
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

    // The partner's MessageID counter restarts at 0 too.
    g_test_partner_msg_id = 0;
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);

    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    // A Soft_Reset does not spend the Hard Reset budget.
    TEST_ASSERT(ppm->pe_hard_reset_counter == hr_before);
    TEST_ASSERT(ppm->pe_received_pdo_count == 0u);
    TEST_ASSERT(ppm->pe_current_rdo == 0u);
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_soft_reset_timeout_escalates_to_hard_reset(void) {
    UcsiPpm* ppm = mock_snk_ready();
    simulate_tx_retry_fail(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForSoftResetAccept);

    g_mock_time_ms += 600;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 1u);

    ucsi_ppm_free(ppm);
    return true;
}

// A partner that never GoodCRCs has no PD state to resynchronise: retry-fail
// while advertising goes back to Discovery (PD R3.2 §9.2.3.3), not up the
// Soft_Reset / Hard Reset ladder.
static bool test_pe_src_retry_fail_retries_caps_instead_of_resetting(void) {
    UcsiPpm* ppm = mock_attach(true);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);

    // Advertising waits for VBUS.
    const Fusb302Status0RegBits s0 = {.vbusok = 1};
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;
    // Only the transaction log: mock_i2c_reset would also zero the registers
    // (taking VBUSOK with them) and rewind the clock the PE timers run on.
    mock_txns_reset();

    simulate_tx_retry_fail(ppm);

    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOFT_RESET) < 0);

    // Past tTypeCSendSourceCap.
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

    // Past nCapsCount against a partner that never answers. Only the
    // transaction log is drained: a write past MOCK_I2C_MAX_TXNS reads as a
    // send failure, and mock_i2c_reset would clear VBUSOK and rewind the clock.
    for(unsigned i = 0; i < 60u; ++i) {
        mock_txns_reset();
        g_mock_time_ms += 200;
        ucsi_ppm_tick(ppm);
    }

    // A Type-C-only partner (a flash drive) is a working connection, not an
    // error.
    TEST_ASSERT(ppm->pe_typec_only);
    TEST_ASSERT(ppm->pe_state != (int)UcsiPpmPeStateError);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachedSrc);

    mock_txns_reset();
    g_mock_time_ms += 1000;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) < 0);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) == UCSI_PPM_NO_TIMEOUT);

    // Any message from the partner starts the advertising over with a fresh
    // nCapsCount.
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

// A new source list for a partner that turns out Type-C only: stored, nothing
// left waiting for an AMS that cannot start, and the next advertisement
// carries it.
static bool test_pe_src_set_pdos_for_a_type_c_only_partner(void) {
    UcsiPpm* ppm = mock_attach(true);
    const Fusb302Status0RegBits s0 = {.vbusok = 1};
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;
    for(unsigned i = 0; i < 3u; ++i) {
        mock_txns_reset();
        g_mock_time_ms += 200;
        ucsi_ppm_tick(ppm);
    }
    const uint32_t list[2] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(9000, 1500, true, false, true, true),
    };
    // Parked behind the advertisement the partner may hold.
    send_set_pdos(ppm, true, list, 2u);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    for(unsigned i = 0; i < 60u; ++i) {
        mock_txns_reset();
        g_mock_time_ms += 200;
        ucsi_ppm_tick(ppm);
    }
    TEST_ASSERT(ppm->pe_typec_only);
    TEST_ASSERT(ppm->pe_deferred_ams == 0u);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) == UCSI_PPM_NO_TIMEOUT);

    // And one set after the conclusion.
    send_set_pdos(ppm, true, list, 1u);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(ppm->pe_deferred_ams == 0u);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) == UCSI_PPM_NO_TIMEOUT);

    simulate_pd_message(ppm, PD_MSG_TYPE_PING, NULL, 0);
    mock_txns_reset();
    g_mock_time_ms += 150;
    ucsi_ppm_tick(ppm);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA);
    TEST_ASSERT(idx >= 0);
    const uint8_t* fifo = &g_mock_txns[idx].data[1];
    const uint16_t hdr = (uint16_t)(fifo[5] | ((uint16_t)fifo[6] << 8));
    TEST_ASSERT(((hdr >> 12) & 0x7u) == 1u);

    ucsi_ppm_free(ppm);
    return true;
}

// A partner that Hard Resets speaks PD: the source that settled for Type-C
// only advertises again.
static bool test_pe_src_partner_hard_reset_ends_type_c_only(void) {
    UcsiPpm* ppm = mock_attach(true);
    for(unsigned i = 0; i < 60u; ++i) {
        mock_txns_reset();
        g_mock_time_ms += 200;
        ucsi_ppm_tick(ppm);
    }
    TEST_ASSERT(ppm->pe_typec_only);

    mock_txns_reset();
    simulate_hard_reset_rx(ppm);
    simulate_src_recovery(ppm);
    TEST_ASSERT(!ppm->pe_typec_only);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) >= 0);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_src_acknowledged_caps_without_request_is_a_hard_reset(void) {
    // docs/policy-engine.md §3: an acknowledged advertisement starts
    // SenderResponse. With the Hard Resets spent the partner is Type-C only,
    // as after nCapsCount.
    UcsiPpm* ppm = mock_attach(true);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);

    simulate_tx_success(ppm);
    TEST_ASSERT(ppm->pe_src_caps_acked);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) <= 30u);
    mock_txns_reset();
    g_mock_time_ms += 20;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) < 0);
    g_mock_time_ms += 15;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 1u);

    simulate_hard_reset_sent(ppm);
    simulate_src_recovery(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    TEST_ASSERT(!ppm->pe_src_caps_acked);
    simulate_tx_success(ppm);
    g_mock_time_ms += 35;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 2u);

    simulate_hard_reset_sent(ppm);
    simulate_src_recovery(ppm);
    simulate_tx_success(ppm);
    g_mock_time_ms += 35;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 3u);

    simulate_hard_reset_sent(ppm);
    simulate_src_recovery(ppm);
    simulate_tx_success(ppm);
    g_mock_time_ms += 35;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_typec_only);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    TEST_ASSERT(g_mock_vbus_source_last);
    // Only the Power Path's look for VBUS after the supply went on is left.
    g_mock_time_ms += 275;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pwr_vbus_up);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) == UCSI_PPM_NO_TIMEOUT);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_src_unacknowledged_caps_keep_the_150_ms_cadence(void) {
    // A GoodCRC to another frame of ours does not acknowledge the advertisement.
    UcsiPpm* ppm = mock_attach(true);
    const Fusb302Status0RegBits s0 = {.vbusok = 1};
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;
    TEST_ASSERT(!ppm->pe_src_caps_acked);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) <= 150u);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) > 30u);
    // The PS_RDY that ends a PR_Swap into this state.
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
    simulate_tx_retry_fail(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForSoftResetAccept);

    simulate_tx_retry_fail(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_rx_soft_reset_accepted_and_restarts(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_i2c_reset();

    // The partner resets its counter first, so its Soft_Reset carries ID 0.
    g_test_partner_msg_id = 0;
    simulate_pd_message(ppm, PD_MSG_TYPE_SOFT_RESET, NULL, 0);

    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) >= 0);

    // Duplicate detection restarts from the Soft_Reset, so the partner's
    // next message (ID 1) is not dropped.
    TEST_ASSERT(ppm->prl_last_rx_valid);
    TEST_ASSERT(ppm->prl_last_rx_msg_id == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_prl_soft_reset_rx_resets_state_before_dedup(void) {
    // A Soft_Reset bypasses duplicate detection even when its MessageID
    // equals the last one received.
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(ppm->prl_last_rx_valid);
    const uint8_t stale_id = ppm->prl_last_rx_msg_id;

    g_test_partner_msg_id = stale_id;
    simulate_pd_message(ppm, PD_MSG_TYPE_SOFT_RESET, NULL, 0);

    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_dr_swap_received_accepted_flips_data_role(void) {
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(!ppm->pe_data_role_is_dfp);
    TEST_ASSERT(ppm->accept_dr_swap); // default policy
    mock_i2c_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_DR_SWAP, NULL, 0);

    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(!ppm->pe_data_role_is_dfp);
    simulate_tx_success(ppm); // GoodCRC to the Accept
    TEST_ASSERT(ppm->pe_data_role_is_dfp);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT);
    TEST_ASSERT(idx >= 0);
    // The role changes only once the Accept is sent (PD R3.2 §9.2.20.2), so
    // the Accept carries the old one.
    const uint8_t* fifo = &g_mock_txns[idx].data[1];
    const uint16_t hdr = (uint16_t)(fifo[5] | ((uint16_t)fifo[6] << 8));
    TEST_ASSERT((hdr & (1u << 5)) == 0u); // Port Data Role = UFP
    TEST_ASSERT(ppm->connector_status_change & UCSI_PPM_CSC_PARTNER_CHANGED);

    ucsi_ppm_free(ppm);
    return true;
}

static void send_set_uor_initiate(UcsiPpm* ppm, bool to_dfp) {
    uint8_t payload[7] = {0};
    pack_role3(&payload[1], &payload[2], to_dfp ? 0x01u : 0x02u);
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    uint8_t op = UCSI_PPM_OPCODE_SET_UOR;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
}

// SET_UOR for DFP while our Accept to the partner's DR_Swap is on its way:
// the swap waits for it, and once it makes us DFP none of ours is needed.
static bool test_pe_set_uor_waits_for_our_dr_swap_accept(void) {
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(!ppm->pe_data_role_is_dfp);
    mock_i2c_reset();
    simulate_pd_message(ppm, PD_MSG_TYPE_DR_SWAP, NULL, 0);
    TEST_ASSERT(ppm->pe_dr_swap_accept_pending);

    send_set_uor_initiate(ppm, true);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_DR_SWAP) < 0);

    simulate_tx_success(ppm); // the Accept
    TEST_ASSERT(ppm->pe_data_role_is_dfp);
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_DR_SWAP) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->pe_data_role_is_dfp);
    TEST_ASSERT(ppm->pe_deferred_ams == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// In the engine and in the chip's auto-GoodCRC header alike.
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

// docs/policy-engine.md §7, in the engine and in the chip's auto-GoodCRC
// header alike.
static bool test_pe_soft_reset_keeps_the_swapped_data_role(void) {
    UcsiPpm* ppm = mock_snk_ready();
    simulate_pd_message(ppm, PD_MSG_TYPE_DR_SWAP, NULL, 0);
    simulate_tx_success(ppm); // Accept
    TEST_ASSERT(ppm->pe_data_role_is_dfp);
    TEST_ASSERT((g_mock_regs[Fusb302RegSwitches1] & (1u << 4)) != 0u); // DATAROLE = DFP

    g_test_partner_msg_id = 0;
    simulate_pd_message(ppm, PD_MSG_TYPE_SOFT_RESET, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    TEST_ASSERT(ppm->pe_data_role_is_dfp);
    TEST_ASSERT((g_mock_regs[Fusb302RegSwitches1] & (1u << 4)) != 0u);
    ucsi_ppm_free(ppm);

    // Our Soft_Reset, accepted by the partner.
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

// The rebuild after a failed configuration write takes the data role from the
// engine, not from the power role.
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
    TEST_ASSERT(!ppm->pe_data_role_is_dfp);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REJECT) >= 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) < 0);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_dr_swap_received_outside_ready_ignored(void) {
    UcsiPpm* ppm = mock_attach(false); // PE_SNK_WaitForCapabilities
    mock_i2c_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_DR_SWAP, NULL, 0);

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

// Collision avoidance by Rp (PD R3.2 §7.2, docs/policy-engine.md §6):
// SinkTxOk is BC_LVL 0b11, SinkTxNG 0b10.

// Unlike simulate_bc_lvl_changed it leaves VBUSOK alone: a VBUS loss would
// tear down the sink contract these tests start from.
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

    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1500u) == UcsiPpmStatusOk);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);
    // Still Ready: in SnkWaitForAccept SenderResponse would run against a
    // message never sent and end in a Hard Reset.
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->pe_deferred_ams != 0u);

    // Gated on the raw reading, before tPDDebounce: §7.2 gives the Sink only
    // tSinkDelay (5 ms) to fall silent.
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

    simulate_source_rp(ppm, UCSI_PPM_TC_BC_LVL_SINK_TX_OK);

    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA);
    TEST_ASSERT(idx >= 0);
    const uint8_t* fifo = &g_mock_txns[idx].data[1];
    const uint32_t rdo = (uint32_t)fifo[7] | ((uint32_t)fifo[8] << 8) |
                         ((uint32_t)fifo[9] << 16) | ((uint32_t)fifo[10] << 24);
    // The parked request keeps its arguments.
    TEST_ASSERT(((rdo >> 10) & 0x3FFu) == 150u); // 10 mA units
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

    g_mock_time_ms += 600; // past UCSI_PPM_PE_SINK_TX_WAIT_MS
    ucsi_ppm_tick(ppm);

    TEST_ASSERT(ppm->pe_deferred_ams == 0u);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_sink_tx_ng_ignored_for_pd2_partner(void) {
    // Collision avoidance arrived with PD 3.0: an R2.0 partner's 1.5 A Rp is
    // a current, and reading it as SinkTxNG would lock us out of
    // renegotiation.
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

// SET_PDR checked the battery when it parked the swap; by the time the source
// lets us speak the partner's VBUS may be all we have.
static bool test_pe_parked_pr_swap_to_source_rechecks_alt_power(void) {
    UcsiPpm* ppm = mock_snk_ready();
    simulate_source_rp(ppm, UCSI_PPM_TC_BC_LVL_SINK_TX_NG);
    TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
    TEST_ASSERT(ppm->pe_deferred_ams != 0u);
    mock_txns_reset();
    ppm->error_info = 0u;

    ppm->config.has_alt_power = stub_no_alt_power;
    simulate_source_rp(ppm, UCSI_PPM_TC_BC_LVL_SINK_TX_OK);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PR_SWAP) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->pe_deferred_ams == 0u);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_DEAD_BATTERY);

    ucsi_ppm_free(ppm);
    return true;
}

static void send_role_cmd(UcsiPpm* ppm, uint8_t opcode, uint8_t role) {
    uint8_t payload[7] = {0};
    pack_role3(&payload[1], &payload[2], role);
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &opcode);
}

// A later SET_UOR replaces a parked one, also when it asks for the role we
// hold and so sends nothing.
static bool test_cmd_set_uor_supersedes_a_parked_swap(void) {
    UcsiPpm* ppm = mock_snk_ready();
    simulate_source_rp(ppm, 0b10u); // SinkTxNG
    mock_txns_reset();
    send_role_cmd(ppm, UCSI_PPM_OPCODE_SET_UOR, 0x05u); // DFP, accept swaps
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    send_role_cmd(ppm, UCSI_PPM_OPCODE_SET_UOR, 0x06u); // UFP, accept swaps
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));

    simulate_source_rp(ppm, 0b11u); // SinkTxOk
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_DR_SWAP) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(!(ppm->connector_status_change & UCSI_PPM_CSC_ERROR));

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_set_pdr_supersedes_a_parked_swap(void) {
    UcsiPpm* ppm = mock_snk_ready();
    simulate_source_rp(ppm, 0b10u); // SinkTxNG
    mock_txns_reset();
    send_role_cmd(ppm, UCSI_PPM_OPCODE_SET_PDR, 0x05u); // source, accept swaps
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    send_role_cmd(ppm, UCSI_PPM_OPCODE_SET_PDR, 0x06u); // sink, accept swaps
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));

    simulate_source_rp(ppm, 0b11u); // SinkTxOk
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PR_SWAP) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);

    ucsi_ppm_free(ppm);
    return true;
}

// The swap a reset host asked for goes with it.
static bool test_cmd_ppm_reset_drops_a_parked_swap(void) {
    UcsiPpm* ppm = mock_snk_ready();
    simulate_source_rp(ppm, 0b10u); // SinkTxNG
    mock_txns_reset();
    send_role_cmd(ppm, UCSI_PPM_OPCODE_SET_UOR, 0x05u); // DFP, accept swaps
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    uint8_t op = UCSI_PPM_OPCODE_PPM_RESET;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
    TEST_ASSERT(read_cci(ppm) == UCSI_PPM_CCI_RESET_COMPLETED);

    simulate_source_rp(ppm, 0b11u); // SinkTxOk
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_DR_SWAP) < 0);
    TEST_ASSERT(!(ppm->connector_status_change & UCSI_PPM_CSC_ERROR));

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_sink_tx_ng_defers_dr_swap(void) {
    UcsiPpm* ppm = mock_snk_ready();
    simulate_source_rp(ppm, 0b10u);
    mock_txns_reset();

    // A sink attaches as UFP, so DFP is a real change.
    TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(ppm, true) == UcsiPpmStatusOk);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_DR_SWAP) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);

    simulate_source_rp(ppm, 0b11u);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_DR_SWAP) >= 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForDrSwapResponse);

    ucsi_ppm_free(ppm);
    return true;
}

// Reject or Wait to a renegotiation leaves the Explicit Contract standing
// (PD R3.2 §9.2.4.5); after Wait the Sink asks again after tSinkRequest.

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
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 5000u);
    TEST_ASSERT(ppm->pe_contract.current_ma == 3000u);
    // GET_CONNECTOR_STATUS describes the contract, not the refused Request.
    TEST_ASSERT(ppm->pe_current_rdo == contract_rdo);
    TEST_ASSERT(ppm->pe_requested_pdo_index == 1u);
    TEST_ASSERT(!ppm->pe_snk_request_retry_pending);
    TEST_ASSERT(ucsi_ppm_pe_next_timeout_ms(ppm) == UCSI_PPM_NO_TIMEOUT);

    ucsi_ppm_free(ppm);
    return true;
}

// docs/ucsi-commands.md §2: Not_Supported in the place of the Accept is
// reported like a Reject, not left for SenderResponse to Hard Reset.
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

// A retry parked for SinkTxOk names a position of the list in force when it
// was asked; a new advertisement answered meanwhile overtakes it.
static bool test_pe_snk_parked_retry_does_not_outlive_its_list(void) {
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1000u) == UcsiPpmStatusOk);
    simulate_pd_message(ppm, PD_MSG_TYPE_WAIT, NULL, 0);
    simulate_source_rp(ppm, UCSI_PPM_TC_BC_LVL_SINK_TX_NG);
    g_mock_time_ms += 110; // tSinkRequest: the retry is due and gets parked
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->pe_snk_request_retry_pending);

    const uint32_t caps = ucsi_ppm_pdo_fixed_source(5000, 3000, false, false, false, false);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &caps, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    TEST_ASSERT(!ppm->pe_snk_request_retry_pending);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_contract_reports_a_voltage_in_transition(void) {
    UcsiPpm* ppm = mock_snk_ready();
    UcsiPpmContractInfo info;
    TEST_ASSERT(ucsi_ppm_get_contract(ppm, &info) == UcsiPpmStatusOk);
    TEST_ASSERT(info.contract_in_place && !info.voltage_in_transition);

    // Accept to a Request at the contract's own voltage moves nothing.
    ppm->pe_state = (int)UcsiPpmPeSnkWaitForPsRdy;
    ucsi_ppm_get_contract(ppm, &info);
    TEST_ASSERT(!info.voltage_in_transition);

    const uint8_t other = (uint8_t)(ppm->pe_received_pdo_count + 1u);
    ppm->pe_received_pdos[other - 1u] = ucsi_ppm_pdo_fixed_source((uint16_t)(ppm->pe_contract.voltage_mv + 4000u), 1000, false, false, false, false);
    ppm->pe_received_pdo_count = other;
    ppm->pe_requested_pdo_index = other;
    ucsi_ppm_get_contract(ppm, &info);
    TEST_ASSERT(info.voltage_in_transition);

    ucsi_ppm_free(ppm);
    return true;
}

// The indicator a command wiped before the OPM looked comes back with the
// command's completion, until GET_CONNECTOR_STATUS reads the change.
static bool test_cmd_completion_carries_an_unread_connector_change(void) {
    UcsiPpm* ppm = mock_attach(false);
    TEST_ASSERT(ppm->connector_status_change != 0u);

    uint8_t op = UCSI_PPM_OPCODE_GET_CAPABILITY;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(cci_connector_change(ppm));

    uint8_t payload[19];
    send_get_connector_status(ppm, payload);
    TEST_ASSERT(!cci_connector_change(ppm));

    // A change the mask keeps quiet stays out of CCI.
    ppm->notification_mask = UCSI_PPM_NOTIF_CMD_COMPLETED;
    ucsi_ppm_notify_connector_change(ppm, UCSI_PPM_CSC_ERROR);
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
    TEST_ASSERT(!cci_connector_change(ppm));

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
    TEST_ASSERT(ppm->pe_contract.current_ma == 3000u);
    mock_txns_reset();

    // Inside tSinkRequest.
    g_mock_time_ms += 50;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ucsi_ppm_pe_next_timeout_ms(ppm) == 50u);
    g_mock_time_ms += 60;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(sent_request_rdo() == asked_rdo);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    TEST_ASSERT(ppm->pe_current_rdo == asked_rdo);
    TEST_ASSERT(!ppm->pe_snk_request_retry_pending);

    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->pe_contract.current_ma == 1000u);

    ucsi_ppm_free(ppm);
    return true;
}

static void mock_ppm_reset(UcsiPpm* ppm) {
    uint8_t op = UCSI_PPM_OPCODE_PPM_RESET;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
}

// SET_POWER_LEVEL got a Wait; the OPM is reset before tSinkRequest is over:
// its Request does not go again.
static bool test_ppm_reset_drops_the_opm_request_waiting_out_a_wait(void) {
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(send_set_power_level(ppm, false, 1000u) == UcsiPpmStatusOk);
    ack_command_completed(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_WAIT, NULL, 0);
    TEST_ASSERT(ppm->pe_snk_request_retry_pending);
    mock_ppm_reset(ppm);
    TEST_ASSERT(read_cci(ppm) == UCSI_PPM_CCI_RESET_COMPLETED);
    mock_txns_reset();
    g_mock_time_ms += 120;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->pe_contract.current_ma == 3000u);

    ucsi_ppm_free(ppm);
    return true;
}

// The same with tSinkRequest over and the Request parked for SinkTxOk.
static bool test_ppm_reset_drops_the_opm_request_parked_after_a_wait(void) {
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(send_set_power_level(ppm, false, 1000u) == UcsiPpmStatusOk);
    ack_command_completed(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_WAIT, NULL, 0);
    simulate_source_rp(ppm, UCSI_PPM_TC_BC_LVL_SINK_TX_NG);
    g_mock_time_ms += 120;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_snk_request_retry_pending);
    mock_ppm_reset(ppm);
    TEST_ASSERT(ppm->pe_deferred_ams == 0u);
    mock_txns_reset();
    simulate_source_rp(ppm, UCSI_PPM_TC_BC_LVL_SINK_TX_OK);
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);

    ucsi_ppm_free(ppm);
    return true;
}

// The OPM is reset while its Request is still unanswered, and the Wait comes
// after: the Request is not sent again.
static bool test_ppm_reset_before_the_wait_drops_the_opm_request(void) {
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(send_set_power_level(ppm, false, 1000u) == UcsiPpmStatusOk);
    ack_command_completed(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    mock_ppm_reset(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_WAIT, NULL, 0);
    TEST_ASSERT(!ppm->pe_snk_request_retry_pending);
    mock_txns_reset();
    g_mock_time_ms += 120;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->pe_contract.current_ma == 3000u);
    TEST_ASSERT(!cci_connector_change(ppm));

    ucsi_ppm_free(ppm);
    return true;
}

// The same Request accepted after the reset: the contract it asked for
// stands, and the new OPM hears of the change as of any other.
static bool test_ppm_reset_before_the_accept_keeps_the_opm_request(void) {
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(send_set_power_level(ppm, false, 1000u) == UcsiPpmStatusOk);
    ack_command_completed(ppm);
    mock_ppm_reset(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->pe_contract.current_ma == 1000u);

    ucsi_ppm_free(ppm);
    return true;
}

// A Request the engine made on its own, after new Source_Capabilities, goes
// again after its Wait whatever the OPM does.
static bool test_ppm_reset_keeps_the_engine_request_waiting_out_a_wait(void) {
    UcsiPpm* ppm = mock_snk_ready();
    const uint32_t pdos[2] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(9000, 3000, true, false, true, true),
    };
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, pdos, 2);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    const uint32_t asked_rdo = ppm->pe_current_rdo;
    simulate_pd_message(ppm, PD_MSG_TYPE_WAIT, NULL, 0);
    TEST_ASSERT(ppm->pe_snk_request_retry_pending);
    mock_ppm_reset(ppm);
    mock_txns_reset();
    g_mock_time_ms += 120;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(sent_request_rdo() == asked_rdo);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_snk_wait_retry_waits_for_sink_tx_ok(void) {
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1000u) == UcsiPpmStatusOk);
    simulate_pd_message(ppm, PD_MSG_TYPE_WAIT, NULL, 0);
    simulate_source_rp(ppm, UCSI_PPM_TC_BC_LVL_SINK_TX_NG);
    mock_txns_reset();

    g_mock_time_ms += 120;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->pe_snk_request_retry_pending);

    simulate_source_rp(ppm, UCSI_PPM_TC_BC_LVL_SINK_TX_OK);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) >= 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    TEST_ASSERT(ppm->pe_deferred_ams == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// A Request the chip has not taken is not left in the queue for a later one
// to follow: the source would answer the first, and the contract be made on
// the RDO of the second.
static bool test_pe_snk_one_request_is_out_at_a_time(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ppm->config.sink_caps.pdos[1] = ucsi_ppm_pdo_fixed_sink(12000, 1800, true, false, false, true, true);
    ppm->config.sink_caps.count = 2;
    mock_txns_reset();
    g_mock_fifos_nack_count = 100;
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1000u) == UcsiPpmStatusOk);
    g_mock_time_ms += 5;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->prl_tx_refused);
    TEST_ASSERT(ppm->prl_tx_queue_count == 1u);

    const uint32_t pdos[2] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(12000, 3000, true, false, true, true),
    };
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, pdos, 2);
    TEST_ASSERT(ppm->prl_tx_queue_count == 1u);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);

    g_mock_fifos_nack_count = 0;
    g_mock_time_ms += 5;
    ucsi_ppm_tick(ppm);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA);
    TEST_ASSERT(idx >= 0);
    TEST_ASSERT(fifo_burst_object(idx, 0) == ppm->pe_current_rdo);
    TEST_ASSERT(((fifo_burst_object(idx, 0) >> 28) & 0x07u) == 2u);
    TEST_ASSERT(ppm->prl_tx_queue_count == 0u);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 12000u);
    TEST_ASSERT(ppm->pe_contract.current_ma == 1800u);

    ucsi_ppm_free(ppm);
    return true;
}

// The partner of a PR_Swap to source has put Rd on by its PS_RDY: CC
// reads the Rd level for our Rp once that goes on.
static void mock_pr_swap_partner_rd(const UcsiPpm* ppm) {
    static const uint8_t rd_level[] = {0x01u, 0x02u, 0x03u};
    const uint8_t rp = (uint8_t)ppm->config.source_rp_current;
    g_mock_regs[Fusb302RegStatus0] = (uint8_t)((g_mock_regs[Fusb302RegStatus0] & ~0x03u) | (rp < 3u ? rd_level[rp] : 0x01u));
}

// A PR_Swap to source past VBUS read at vSafe0V: our Rp goes on and CC is
// read again on it a settle later, then the supply.
static void mock_pr_swap_until_supply(UcsiPpm* ppm) {
    for(unsigned i = 0u; i < 20u && ppm->pe_state == (int)UcsiPpmPePrSwapSnkWaitForSourceOff; i++) {
        g_mock_time_ms += 1u;
        ucsi_ppm_tick(ppm);
    }
}

// The partner's PS_RDY says its VBUS is off; our supply goes on only once
// the comparator says so too.
static bool test_pe_pr_swap_snk_waits_for_vbus_off_before_sourcing(void) {
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    g_mock_vbus_mv = 9000u;
    g_mock_vbus_source_calls = 0;

    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSnkWaitForSourceOff);
    TEST_ASSERT(g_mock_vbus_source_calls == 0);
    TEST_ASSERT(!ppm->tc_role_is_src);
    TEST_ASSERT(ucsi_ppm_pe_next_timeout_ms(ppm) <= 10u);
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_mock_vbus_source_calls == 0);

    g_mock_vbus_mv = 0u;
    mock_pr_swap_partner_rd(ppm);
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    mock_pr_swap_until_supply(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSnkSourceOn);
    TEST_ASSERT(g_mock_vbus_source_calls == 1);
    TEST_ASSERT(g_mock_vbus_source_last);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_pr_swap_snk_vbus_that_stays_up_is_error_recovery(void) {
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    g_mock_vbus_mv = 9000u;
    g_mock_vbus_source_calls = 0;
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);

    for(unsigned i = 0; i < 16u; i++) {
        g_mock_time_ms += 10;
        ucsi_ppm_tick(ppm);
    }
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateErrorRecovery);
    TEST_ASSERT(!g_mock_vbus_source_last);

    ucsi_ppm_free(ppm);
    return true;
}

// VBUS that came and went inside the debounce is no source: the commit goes
// by the status, not by the edge it once saw.
static bool test_tc_snk_vbus_blip_in_attach_wait_is_no_attach(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    g_mock_time_ms = 0;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SNKON_CC1);
    g_mock_time_ms = 10;
    simulate_vbus_changed(ppm, true);
    g_mock_time_ms = 30;
    simulate_vbus_changed(ppm, false);
    g_mock_time_ms = 150;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) != UcsiPpmStateAttachedSnk);
    g_mock_time_ms = 400;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) != UcsiPpmStateAttachedSnk);

    ucsi_ppm_free(ppm);
    return true;
}

// The source's Rp at SinkTxOk, past tPDDebounce.
static void mock_snk_rp_settled(UcsiPpm* ppm) {
    simulate_source_rp(ppm, UCSI_PPM_TC_BC_LVL_SINK_TX_OK);
    g_mock_time_ms += 20;
    ucsi_ppm_tick(ppm);
}

// Before the partner's Accept nothing has agreed to VBUS going off: a cable
// pulled then is a detach.
static bool test_tc_snk_detach_with_a_pr_swap_unanswered(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_snk_rp_settled(ppm);
    TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSnkSendSwap);

    simulate_vbus_changed(ppm, false);
    TEST_ASSERT(ppm->tc_vbus_lost);
    simulate_source_rp(ppm, 0b00u); // no Rp
    g_mock_time_ms += 20; // tPDDebounce
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);

    ucsi_ppm_free(ppm);
    return true;
}

// A fall of VBUS the swap had coming is looked at again when the swap ends
// without the partner's VBUS back: its edge will not come twice.
static bool test_tc_snk_vbus_gone_is_noticed_after_a_failed_pr_swap(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_snk_rp_settled(ppm);
    TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_vbus_changed(ppm, false);
    TEST_ASSERT(!ppm->tc_vbus_lost);

    simulate_hard_reset_rx(ppm);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSnk);
    TEST_ASSERT(ppm->tc_vbus_lost);

    ucsi_ppm_free(ppm);
    return true;
}

// A Request the partner repeats, our GoodCRC lost, is dropped as the
// duplicate it is, not taken for a message spoken over our Accept.
static bool test_prl_repeated_request_over_our_accept_is_a_duplicate(void) {
    UcsiPpm* ppm = mock_attach(true);
    const uint32_t rdo = make_request_rdo(1u, 3000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply);
    TEST_ASSERT(ppm->prl_tx_inflight_valid);

    g_test_partner_msg_id = (uint8_t)((g_test_partner_msg_id + 7u) & 0x07u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);
    let_supply_move(ppm);
    TEST_ASSERT(g_mock_psu_calls == 1);

    ucsi_ppm_free(ppm);
    return true;
}

// A Request waiting out a Wait was cut to the sink list of its time: a list
// that asks for less since takes it back.
static bool test_pe_snk_wait_retry_does_not_outlive_its_sink_caps(void) {
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1000u) == UcsiPpmStatusOk);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(ppm->pe_contract.current_ma == 1000u);
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 3000u) == UcsiPpmStatusOk);
    simulate_pd_message(ppm, PD_MSG_TYPE_WAIT, NULL, 0);
    TEST_ASSERT(ppm->pe_snk_request_retry_pending);

    const uint32_t snk = ucsi_ppm_pdo_fixed_sink(5000, 1000, true, false, false, true, true);
    send_set_pdos(ppm, false, &snk, 1u);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    mock_txns_reset();
    g_mock_time_ms += 120;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->pe_contract.current_ma == 1000u);

    ucsi_ppm_free(ppm);
    return true;
}

// A list cut while our Request is out binds whatever the partner answers:
// after a Wait the retry does not go, the contract stays, and the OPM that
// asked for more hears it did not get it.
static bool test_pe_snk_caps_cut_before_a_wait_drop_the_retry(void) {
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1000u) == UcsiPpmStatusOk);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(ppm->pe_contract.current_ma == 1000u);
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 3000u) == UcsiPpmStatusOk);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);

    const uint32_t snk = ucsi_ppm_pdo_fixed_sink(5000, 1000, true, false, false, true, true);
    send_set_pdos(ppm, false, &snk, 1u);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    ppm->connector_status_change = 0u;
    ppm->error_info = 0u;
    simulate_pd_message(ppm, PD_MSG_TYPE_WAIT, NULL, 0);
    mock_txns_reset();
    g_mock_time_ms += 120;
    ucsi_ppm_tick(ppm);
    g_mock_time_ms += 120;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->pe_contract.current_ma == 1000u);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_CONTRACT_NEGOTIATION);

    ucsi_ppm_free(ppm);
    return true;
}

// The same list cut, answered with Accept: the contract the partner grants
// on the old list is asked down to the new one once it is in place.
static bool test_pe_snk_caps_cut_before_an_accept_ask_again(void) {
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1000u) == UcsiPpmStatusOk);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 3000u) == UcsiPpmStatusOk);

    const uint32_t snk = ucsi_ppm_pdo_fixed_sink(5000, 1000, true, false, false, true, true);
    send_set_pdos(ppm, false, &snk, 1u);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(ppm->pe_contract.current_ma == 3000u);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    TEST_ASSERT(((ppm->pe_current_rdo >> 10) & 0x3FFu) == 100u);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(ppm->pe_contract.current_ma == 1000u);

    ucsi_ppm_free(ppm);
    return true;
}

// A list set again while our Request is out selects the same Request: the
// partner's Wait to it still holds the retry back for tSinkRequest.
static bool test_pe_snk_same_caps_set_again_keep_the_wait(void) {
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1000u) == UcsiPpmStatusOk);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 3000u) == UcsiPpmStatusOk);
    const uint32_t asked_rdo = ppm->pe_current_rdo;

    const uint32_t snk = ucsi_ppm_pdo_fixed_sink(5000, 3000, true, false, false, true, true);
    send_set_pdos(ppm, false, &snk, 1u);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    mock_txns_reset();
    simulate_pd_message(ppm, PD_MSG_TYPE_WAIT, NULL, 0);
    ucsi_ppm_tick(ppm);
    g_mock_time_ms += 50;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);
    g_mock_time_ms += 60;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) >= 0);
    TEST_ASSERT(ppm->pe_current_rdo == asked_rdo);

    ucsi_ppm_free(ppm);
    return true;
}

// SET_POWER_LEVEL for what the partner said Wait to does not go round
// tSinkRequest either.
static bool test_set_power_level_again_keeps_the_wait(void) {
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1000u) == UcsiPpmStatusOk);
    simulate_pd_message(ppm, PD_MSG_TYPE_WAIT, NULL, 0);
    mock_txns_reset();
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1000u) == UcsiPpmStatusOk);
    ucsi_ppm_tick(ppm);
    g_mock_time_ms += 50;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    g_mock_time_ms += 60;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) >= 0);

    // Another current is another Request: it goes at once.
    simulate_pd_message(ppm, PD_MSG_TYPE_WAIT, NULL, 0);
    mock_txns_reset();
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 2000u) == UcsiPpmStatusOk);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) >= 0);

    ucsi_ppm_free(ppm);
    return true;
}

// A swap of ours the chip has not taken gives way to the source's new
// capabilities whole: left queued it would go out after the Request and its
// Accept be read as the Request's.
static bool test_pe_snk_unsent_swap_gives_way_to_new_source_caps(void) {
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    for(unsigned swap = 0; swap < 2u; swap++) {
        UcsiPpm* ppm = mock_snk_ready();
        mock_snk_rp_settled(ppm);
        mock_txns_reset();
        g_mock_fifos_nack_count = 100;
        if(swap == 0u) {
            TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
        } else {
            TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(ppm, true) == UcsiPpmStatusOk);
        }
        g_mock_time_ms += 5;
        ucsi_ppm_tick(ppm);
        TEST_ASSERT(ppm->prl_tx_queue_count == 1u);

        simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
        TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
        TEST_ASSERT(ppm->prl_tx_queue_count == 1u);
        g_mock_fifos_nack_count = 0;
        g_mock_time_ms += 5;
        ucsi_ppm_tick(ppm);
        TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) >= 0);
        TEST_ASSERT(find_fifo_burst_by_msg_type(swap == 0u ? PD_MSG_TYPE_PR_SWAP : PD_MSG_TYPE_DR_SWAP) < 0);
        ucsi_ppm_free(ppm);
    }
    return true;
}

// The fall looked at after the swap survives a failed VBUSOK read: read
// again a poll period later, not forgotten.
static bool test_tc_snk_vbus_gone_after_a_failed_pr_swap_survives_a_failed_read(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_snk_rp_settled(ppm);
    TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_vbus_changed(ppm, false);
    TEST_ASSERT(!ppm->tc_vbus_lost);

    g_mock_read_fail_reg = Fusb302RegStatus0;
    g_mock_read_fail_count = 1;
    simulate_hard_reset_rx(ppm);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_mock_read_fail_count == 0u);
    TEST_ASSERT(ppm->tc_vbus_fall_unheeded);
    TEST_ASSERT(ucsi_ppm_tc_next_timeout_ms(ppm) > 0u);
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSnk);
    TEST_ASSERT(ppm->tc_vbus_lost);

    ucsi_ppm_free(ppm);
    return true;
}

// The roles in SWITCHES1 sign the chip's GoodCRCs: a write that failed at the
// DR_Swap is retried until they are there.
static bool test_tc_header_roles_retried_after_a_failed_write(void) {
    UcsiPpm* ppm = mock_snk_ready();
    simulate_pd_message(ppm, PD_MSG_TYPE_DR_SWAP, NULL, 0);
    // The write at the commit and the retry of the same tick.
    g_mock_read_fail_reg = Fusb302RegSwitches1;
    g_mock_read_fail_count = 2;
    simulate_tx_success(ppm); // GoodCRC to the Accept
    TEST_ASSERT(ppm->pe_data_role_is_dfp);
    TEST_ASSERT((g_mock_regs[Fusb302RegSwitches1] & (1u << 4)) == 0u);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) <= 10u);

    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT((g_mock_regs[Fusb302RegSwitches1] & (1u << 4)) != 0u); // DATAROLE = DFP

    ucsi_ppm_free(ppm);
    return true;
}

// Our PS_RDY as the new source goes out only with the chip signing GoodCRCs
// as a source; without that the swap ends in Error Recovery.
static bool test_pe_pr_swap_roles_not_in_the_chip_is_error_recovery(void) {
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    g_mock_vbus_mv = 0u;
    mock_pr_swap_partner_rd(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    mock_pr_swap_until_supply(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSnkSourceOn);
    Fusb302Status0RegBits s0 = *((const Fusb302Status0RegBits*)&g_mock_regs[Fusb302RegStatus0]);
    s0.vbusok = 1u;
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;
    mock_txns_reset();

    g_mock_read_fail_reg = Fusb302RegSwitches1;
    g_mock_read_fail_count = 1000;
    for(unsigned i = 0; i < 20u && ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc; i++) {
        g_mock_time_ms += 5;
        ucsi_ppm_tick(ppm);
    }
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateErrorRecovery);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) < 0);

    ucsi_ppm_free(ppm);
    return true;
}

// The verdict PE hears names the frame it is about: a PS_RDY the chip never
// took is not the frame written before it.
static bool test_pe_pr_swap_ps_rdy_the_chip_never_took_is_error_recovery(void) {
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    g_mock_vbus_mv = 0u;
    mock_pr_swap_partner_rd(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    mock_pr_swap_until_supply(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSnkSourceOn);
    Fusb302Status0RegBits s0 = *((const Fusb302Status0RegBits*)&g_mock_regs[Fusb302RegStatus0]);
    s0.vbusok = 1u;
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;
    mock_txns_reset();

    g_mock_fifos_nack_count = 1000;
    for(unsigned i = 0; i < 80u && ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc; i++) {
        g_mock_time_ms += 5;
        ucsi_ppm_tick(ppm);
    }
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateErrorRecovery);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) < 0);

    ucsi_ppm_free(ppm);
    return true;
}

// The contract's position may name another voltage after new
// Source_Capabilities whose Request was refused: SET_POWER_LEVEL changes the
// current, never the voltage.
static bool test_set_power_level_refuses_a_position_that_changed_voltage(void) {
    UcsiPpm* ppm = mock_attach(false);
    ppm->config.sink_caps.pdos[1] = ucsi_ppm_pdo_fixed_sink(9000, 3000, true, false, false, true, true);
    ppm->config.sink_caps.pdos[2] = ucsi_ppm_pdo_fixed_sink(12000, 3000, true, false, false, true, true);
    ppm->config.sink_caps.count = 3;
    uint32_t pdos[2] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(9000, 3000, true, false, true, true),
    };
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, pdos, 2);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    partner_answers_caps_query(ppm, false);
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 9000u);

    pdos[1] = ucsi_ppm_pdo_fixed_source(12000, 3000, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, pdos, 2);
    simulate_pd_message(ppm, PD_MSG_TYPE_REJECT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 9000u);
    mock_txns_reset();
    ppm->error_info = 0u;

    (void)send_set_power_level(ppm, false, 1000u);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_PPM_POLICY_CONFLICT);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 9000u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_snk_new_capabilities_cancel_wait_retry(void) {
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1000u) == UcsiPpmStatusOk);
    simulate_pd_message(ppm, PD_MSG_TYPE_WAIT, NULL, 0);
    TEST_ASSERT(ppm->pe_snk_request_retry_pending);

    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 1500, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    TEST_ASSERT(!ppm->pe_snk_request_retry_pending);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_sink_tx_ng_does_not_gate_answers(void) {
    // PD R3.2 §7.2: under SinkTxNG the Sink "Shall only send Messages that
    // are part of a Source-initiated AMS", so answers still go out.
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
    // PD R3.2 §7.1.1: a Soft_Reset may be sent "irrespective of the value of
    // Rp", and Figure 9.9 routes it around the SinkTxOk check.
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
    // BC_LVL 0b01 is Rp default, never a collision avoidance signal. Only
    // SinkTxNG gates; reading "not SinkTxOk" as SinkTxNG would lock us out
    // for the whole connection.
    UcsiPpm* ppm = mock_snk_ready();
    simulate_source_rp(ppm, 0b01u);
    mock_txns_reset();

    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1500u) == UcsiPpmStatusOk);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) >= 0);

    ucsi_ppm_free(ppm);
    return true;
}

static uint8_t source_rp_field(void) {
    const uint8_t v = g_mock_regs[Fusb302RegControl0];
    const Fusb302Control0RegBits b = *((const Fusb302Control0RegBits*)&v);
    return b.host_cur;
}

// Source at 1.5 A: the shared test config's 3.0 A is the same register value
// as SinkTxOk and would hide a wrong Rp.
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
    // At Rp 3.0 A a connected Rd reads BC_LVL 0b11, which is "no Rd" at lower
    // currents. The comparator, its threshold moved with Rp, catches a real open.
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    TEST_ASSERT(source_rp_field() == 0b11u);
    TEST_ASSERT(ppm->cmp_host_cur == (uint8_t)UcsiPpmRpCurrent3A);
    mock_txns_reset();

    simulate_bc_lvl_changed(ppm, 0b11u);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);

    simulate_comp_changed(ppm, true);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_src_rp_honest_before_explicit_contract(void) {
    // PD R3.2 §5.2.2 item 1: until a contract exists Rp is a Type-C Current
    // advertisement, and 3.0 A would invite a Type-C-only partner to draw it.
    UcsiPpm* ppm = mock_attach(true);
    ppm->config.source_rp_current = UcsiPpmRpCurrent1A5;
    ppm->cmp_host_cur_valid = false;
    ucsi_ppm_tick(ppm);

    TEST_ASSERT(ppm->pe_state != (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(source_rp_field() == 0b10u); // 1.5 A

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_src_rp_sink_tx_ok_in_src_ready(void) {
    // Idle in PE_SRC_Ready releases the bus: without SinkTxOk a PD 3.0 Sink
    // never initiates anything.
    UcsiPpm* ppm = mock_src_ready_rp_1a5();

    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(source_rp_field() == 0b11u); // 3.0 A: SinkTxOk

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

    // Rp claims the bus at once: the tSinkTx owed to the Sink runs from this
    // instant, not from the next tick.
    TEST_ASSERT(source_rp_field() == 0b10u); // SinkTxNG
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

    // Inside tSinkTx the Sink may not have seen the new Rp yet.
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_DR_SWAP) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);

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
    TEST_ASSERT(source_rp_field() == 0b11u); // SinkTxOk

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_src_rp_reapplied_after_chip_reinit(void) {
    // ucsi_ppm_phy_init puts CONTROL0 back to its reset value: the cached
    // applied Rp must not survive it, or Rp stops matching what we advertise.
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    TEST_ASSERT(source_rp_field() == 0b11u);

    TEST_ASSERT(ucsi_ppm_phy_init(ppm) == UcsiPpmStatusOk);
    TEST_ASSERT(!ppm->cmp_host_cur_valid);

    // The mock does not model SW_RESET clearing registers.
    g_mock_regs[Fusb302RegControl0] = 0x00u;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(source_rp_field() == 0b11u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_sink_tx_free_outside_explicit_contract(void) {
    // PD R3.2 §5.2.2 item 1: before an Explicit Contract Rp is a Type-C
    // Current and "Shall Not be used for Collision Avoidance".
    UcsiPpm* ppm = mock_attach(false);
    simulate_source_rp(ppm, 0b10u);
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 0u);
    TEST_ASSERT(ucsi_ppm_tc_sink_tx_allowed(ppm));

    // The same Rp inside a contract is SinkTxNG.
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

    TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSnkSendSwap);

    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSnkWaitForSourceOff);

    g_mock_vbus_mv = 0u; // the partner's supply is off
    mock_pr_swap_partner_rd(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    mock_pr_swap_until_supply(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSnkSourceOn);
    TEST_ASSERT(ppm->tc_role_is_src);
    TEST_ASSERT(g_mock_vbus_source_calls >= 1);
    TEST_ASSERT(g_mock_vbus_source_last == true);

    // Past the 50 ms settle our PS_RDY goes out; Source_Capabilities wait for
    // the 150 ms cadence, not back to back with it.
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

    g_mock_time_ms += 160;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) >= 0);

    const uint32_t rdo = make_request_rdo(1u, 3000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    let_supply_move(ppm);
    ucsi_ppm_notify_power_supply_ready(ppm);
    ucsi_ppm_tick(ppm);
    simulate_tx_success(ppm); // PS_RDY
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(ppm->connector_status_change & UCSI_PPM_CSC_POWER_DIRECTION_CHANGED);
    TEST_ASSERT(!ppm->pe_pr_swap_notify_pending);

    ucsi_ppm_free(ppm);
    return true;
}

// A pe_src_caps_acked left set by an earlier source session would turn the
// PS_RDY's GoodCRC into "no Request" and a Hard Reset.
static bool test_pe_pr_swap_back_to_source_starts_unacknowledged(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ppm->pe_src_caps_acked = true; // as the earlier source session left it
    TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    g_mock_vbus_mv = 0u; // the partner's supply is off
    mock_pr_swap_partner_rd(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    mock_pr_swap_until_supply(ppm);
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

    g_mock_time_ms += 800; // tPSSourceOff, 800 ms here (docs/policy-engine.md §8)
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
    // Once PR_Swap is accepted the partner drops VBUS: not a detach.
    UcsiPpm* ppm = mock_snk_ready();
    ucsi_ppm_pe_request_pr_swap_to_source(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSnkWaitForSourceOff);

    simulate_vbus_changed(ppm, false);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) != UcsiPpmStateUnattached);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSnkWaitForSourceOff);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_pr_swap_received_as_sink_accepted(void) {
    // After the Accept the path is the initiator's: wait for the partner's PS_RDY.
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

// The mock derives STATUS0.COMP from VBUS while the comparator is on VBUS.
static void mock_set_vbus_above_safe0v(bool above) {
    g_mock_vbus_mv = above ? 5000u : 0u;
}

// The first message of a source's own AMS waits out tSinkTx: the call parks
// and a tick past it sends.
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

    mock_src_initiate_pr_swap(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSrcSendSwap);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PR_SWAP) >= 0);
    TEST_ASSERT(g_mock_vbus_source_calls == 0);

    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSrcTransitionToOff);
    // The supply stays on for tSrcTransition after the Accept.
    TEST_ASSERT(g_mock_vbus_source_calls == 0);
    g_mock_time_ms += 30;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_mock_vbus_source_calls >= 1);
    TEST_ASSERT(!g_mock_vbus_source_last);
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 0u);
    // Still the source while VBUS is up; CC untouched.
    TEST_ASSERT(ppm->tc_role_is_src);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) <= 10u);
    // The comparator measures VBUS here: a COMP edge is the poll's own, not a
    // source-side detach.
    simulate_comp_changed(ppm, true);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSrcTransitionToOff);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachedSrc);

    mock_set_vbus_above_safe0v(false);
    mock_txns_reset();
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSrcAssertRd);
    TEST_ASSERT(!ppm->tc_role_is_src);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachedSnk);
    TEST_ASSERT((g_mock_regs[Fusb302RegSwitches0] & 0x03u) == 0x03u); // PDWN1 | PDWN2
    TEST_ASSERT((g_mock_regs[Fusb302RegSwitches0] & 0xC0u) == 0u); // no PU_EN
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) < 0);

    g_mock_time_ms += 60; // past the 50 ms settle
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSrcWaitSourceOn);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY);
    TEST_ASSERT(idx >= 0);
    const uint16_t hdr = (uint16_t)(g_mock_txns[idx].data[6] | ((uint16_t)g_mock_txns[idx].data[7] << 8));
    TEST_ASSERT((hdr & (1u << 8)) == 0u); // Power Role = Sink

    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);
    // Not announced yet: the Linux ucsi driver takes Power Direction Changed
    // as "swap done" and resets the connector if no PD contract is behind it.
    TEST_ASSERT(!(ppm->connector_status_change & UCSI_PPM_CSC_POWER_DIRECTION_CHANGED));
    TEST_ASSERT(ppm->pe_pr_swap_notify_pending);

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
    TEST_ASSERT(g_mock_vbus_source_calls == 0);
    TEST_ASSERT(ppm->pe_contract.voltage_mv != 0u); // contract intact

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_pr_swap_received_as_source_accepted(void) {
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    mock_set_vbus_above_safe0v(true);
    mock_txns_reset();
    g_mock_vbus_source_calls = 0;

    simulate_pd_message(ppm, PD_MSG_TYPE_PR_SWAP, NULL, 0);

    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) >= 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSrcTransitionToOff);
    // A partner that has not heard the Accept would take the loss of VBUS
    // for a detach: the supply goes off tSrcTransition after its GoodCRC.
    TEST_ASSERT(g_mock_vbus_source_calls == 0);
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_mock_vbus_source_calls == 0);
    let_supply_move(ppm);
    TEST_ASSERT(g_mock_vbus_source_calls >= 1);
    TEST_ASSERT(!g_mock_vbus_source_last);

    ucsi_ppm_free(ppm);
    return true;
}

// The verdict window opens with the write of the Accept, not with its
// queueing: the chip may refuse the write for longer than the window.
static bool test_pe_pr_swap_supply_stays_on_while_the_accept_is_unwritten(void) {
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    mock_set_vbus_above_safe0v(true);
    mock_txns_reset();
    g_mock_vbus_source_calls = 0;
    g_mock_fifos_nack_count = 100;

    simulate_pd_message(ppm, PD_MSG_TYPE_PR_SWAP, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSrcTransitionToOff);
    for(unsigned i = 0; i < 9u; i++) {
        g_mock_time_ms += 5;
        ucsi_ppm_tick(ppm);
    }
    TEST_ASSERT(ppm->prl_tx_refused);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSrcTransitionToOff);
    TEST_ASSERT(g_mock_vbus_source_calls == 0);

    g_mock_fifos_nack_count = 0;
    g_mock_time_ms += 5;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) >= 0);
    TEST_ASSERT(ucsi_ppm_pe_next_timeout_ms(ppm) == TEST_PE_TX_VERDICT_MS + TEST_PE_SRC_TRANSITION_MS);
    g_mock_time_ms += TEST_PE_TX_VERDICT_MS + TEST_PE_SRC_TRANSITION_MS - 1u;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_mock_vbus_source_calls == 0);
    g_mock_time_ms += 1;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_mock_vbus_source_calls >= 1);
    TEST_ASSERT(!g_mock_vbus_source_last);

    ucsi_ppm_free(ppm);
    return true;
}

// A parked retry of the Accept is not on the wire either.
static bool test_pe_pr_swap_supply_stays_on_while_the_accept_awaits_a_retry(void) {
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    mock_set_vbus_above_safe0v(true);
    mock_txns_reset();
    g_mock_vbus_source_calls = 0;

    simulate_pd_message(ppm, PD_MSG_TYPE_PR_SWAP, NULL, 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) >= 0);
    ppm->prl_tx_retry_msg = ppm->prl_tx_inflight_msg;
    ppm->prl_tx_retry_pending = true;
    ppm->prl_tx_inflight_valid = false;
    TEST_ASSERT(ucsi_ppm_pe_next_timeout_ms(ppm) == UCSI_PPM_NO_TIMEOUT);
    g_mock_int_n_low = true; // the send point stays shut
    g_mock_time_ms += TEST_PE_TX_VERDICT_MS + TEST_PE_SRC_TRANSITION_MS;
    ucsi_ppm_pe_tick(ppm);
    TEST_ASSERT(ppm->prl_tx_retry_pending);
    TEST_ASSERT(g_mock_vbus_source_calls == 0);

    ucsi_ppm_free(ppm);
    return true;
}

// The clock moving between two reads of one tick never shortens
// tSrcTransition, wherever in the wait the tick lands.
static bool test_pe_pr_swap_supply_off_survives_a_clock_step_inside_the_tick(void) {
    const uint32_t wait_ms = TEST_PE_TX_VERDICT_MS + TEST_PE_SRC_TRANSITION_MS;
    for(uint32_t at = 0u; at < wait_ms; at++) {
        UcsiPpm* ppm = mock_src_ready_rp_1a5();
        mock_set_vbus_above_safe0v(true);
        g_mock_vbus_source_calls = 0;
        simulate_pd_message(ppm, PD_MSG_TYPE_PR_SWAP, NULL, 0);
        const uint32_t written_at = ppm->prl_tx_inflight_at_ms;

        g_mock_time_ms += at;
        g_mock_time_step_ms = 1;
        ucsi_ppm_pe_tick(ppm);
        g_mock_time_step_ms = 0;
        if(g_mock_vbus_source_calls > 0) {
            TEST_ASSERT((uint32_t)(g_mock_vbus_source_at_ms - written_at) >= wait_ms);
        }
        ucsi_ppm_free(ppm);
    }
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
    g_mock_time_ms += 30; // tSrcTransition, then the supply goes off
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

// docs/protocol.md §2: left on VBUS after a look, the comparator's next edge
// reads as the partner's Rd gone. Checked in the drain of a PR_Swap and of a
// Hard Reset as source.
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

static bool test_pe_pr_swap_src_vbus_never_drains_is_error_recovery(void) {
    // VBUS held up past tSafe0V: our supply does not go back on a VBUS
    // nobody has seen at vSafe0V.
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    mock_set_vbus_above_safe0v(true);
    mock_src_initiate_pr_swap(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSrcTransitionToOff);
    g_mock_time_ms += 30;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(!g_mock_vbus_source_last);

    g_mock_time_ms += 700; // past tSafe0V (650 ms)
    ucsi_ppm_tick(ppm);

    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateErrorRecovery);
    TEST_ASSERT(!g_mock_vbus_source_last);
    TEST_ASSERT(!g_mock_vbus_discharge_last);

    ucsi_ppm_free(ppm);
    return true;
}

// The same in the supply cycle of a Hard Reset, a comparator that cannot be
// read counting as VBUS up.
static bool test_pe_src_hard_reset_vbus_never_drains_is_error_recovery(void) {
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    mock_set_vbus_above_safe0v(true);
    simulate_hard_reset_rx(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcRecover);
    g_mock_time_ms += 30;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(!g_mock_vbus_source_last);
    g_mock_time_ms += 640;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcRecover);
    g_mock_time_ms += 20;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateErrorRecovery);
    TEST_ASSERT(!g_mock_vbus_source_last);
    TEST_ASSERT(!g_mock_vbus_discharge_last);

    ucsi_ppm_free(ppm);
    return true;
}

// A source whose policy engine gives up has VBUS at a contract's voltage and
// no contract: Error Recovery takes the supply off.
static bool test_pe_src_error_is_error_recovery(void) {
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    TEST_ASSERT(g_mock_vbus_source_last);
    ppm->pe_hard_reset_counter = 10u;
    TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(ppm, false) == UcsiPpmStatusOk);
    g_mock_time_ms += 25;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForDrSwapResponse);
    g_mock_time_ms += 50;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) == 0u || ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateErrorRecovery);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateErrorRecovery);
    TEST_ASSERT(!g_mock_vbus_source_last);

    ucsi_ppm_free(ppm);
    return true;
}

// A supply the product did not take off holds the port in Error Recovery,
// asked off again, and tErrorRecovery runs from when it went.
// Power Path (docs/type-c.md §9).

// Source at 9 V on a contract, the 5 V + 9 V list advertised.
static UcsiPpm* mock_src_ready_at_9v(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    const uint32_t rdo = make_request_rdo(2u, 2000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    let_supply_move(ppm);
    ucsi_ppm_notify_power_supply_ready(ppm);
    ucsi_ppm_tick(ppm);
    simulate_tx_success(ppm); // PS_RDY
    return ppm;
}

// A Soft_Reset from the sink: Accepted, the advertisement goes out again with
// the supply still at the contract's voltage.
static void simulate_src_soft_reset_rx(UcsiPpm* ppm) {
    g_test_partner_msg_id = 0;
    simulate_pd_message(ppm, PD_MSG_TYPE_SOFT_RESET, NULL, 0);
    simulate_tx_success(ppm); // the Accept
}

static bool test_pwr_src_rejected_at_9v_without_contract_is_a_hard_reset(void) {
    UcsiPpm* ppm = mock_src_ready_at_9v();
    TEST_ASSERT(g_mock_psu_last_voltage_mv == 9000u);
    simulate_src_soft_reset_rx(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    simulate_tx_success(ppm); // the advertisement

    const uint32_t bad = make_request_rdo(5u, 1000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &bad, 1);
    simulate_tx_success(ppm); // the Reject
    TEST_ASSERT(!ppm->pe_src_wait_new_caps);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);

    ucsi_ppm_free(ppm);
    return true;
}

// Where a window reading's time goes when the test does not use it.
static uint32_t g_test_read_at_ms;

static bool test_pwr_src_unanswered_at_9v_is_a_hard_reset(void) {
    UcsiPpm* ppm = mock_src_ready_at_9v();
    simulate_src_soft_reset_rx(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    // nCapsCount advertisements without a GoodCRC.
    ppm->pe_src_caps_acked = false;
    ppm->pe_caps_counter = 50u; // nCapsCount
    g_mock_time_ms += 200;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(!ppm->pe_typec_only);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);

    ucsi_ppm_free(ppm);
    return true;
}

// ucsi_ppm_pwr_vbus_at to the end of a look of its own, through the TC tick
// alone: the rest of the core would move on meanwhile.
static bool mock_pwr_vbus_at(UcsiPpm* ppm, uint16_t mv) {
    ucsi_ppm_cmp_pass_end(ppm); // past the last look's outcome
    bool at = ucsi_ppm_pwr_vbus_at(ppm, mv, &g_test_read_at_ms);
    for(unsigned i = 0u; i < 16u && ucsi_ppm_cmp_waiting(ppm, UcsiPpmCmpOwnerWindow); i++) {
        g_mock_time_ms += 2u;
        ucsi_ppm_tc_tick(ppm);
        at = ucsi_ppm_pwr_vbus_at(ppm, mv, &g_test_read_at_ms);
    }
    return at;
}

// The window's two reads far apart, the worker late between them: VBUS at
// the target for the first and off it for the second is no PS_RDY, nor is
// a pair that old at all.
static bool test_pwr_vbus_window_pair_too_far_apart_is_no_ps_rdy(void) {
    UcsiPpm* ppm = mock_src_mid_look();
    mock_txns_reset();
    g_mock_vbus_mv = 9000u;
    g_mock_time_ms += 2u;
    (ucsi_ppm_tick)(ppm); // the lower edge read at 9 V
    g_mock_vbus_mv = 5000u;
    g_mock_time_ms += 40u;
    (ucsi_ppm_tick)(ppm); // the upper edge, 40 ms later
    TEST_ASSERT(!ppm->pe_src_ps_rdy_sent);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) < 0);

    ucsi_ppm_free(ppm);
    return true;
}

// The window's upper edge is read last: VBUS that overshoots after the lower
// edge was read is no PS_RDY.
static bool test_pwr_vbus_window_upper_edge_is_read_last(void) {
    UcsiPpm* ppm = mock_attach(true);
    for(unsigned rise = 0u; rise <= 1u; rise++) {
        g_mock_time_ms += 20u; // past any settle and gap
        ucsi_ppm_tc_tick(ppm);
        ucsi_ppm_cmp_pass_end(ppm);
        g_mock_vbus_mv = 9000u;
        TEST_ASSERT(!ucsi_ppm_pwr_vbus_at(ppm, 9000u, &g_test_read_at_ms));
        g_mock_time_ms += 2u;
        ucsi_ppm_tc_tick(ppm); // the lower edge read at 9 V
        TEST_ASSERT(mock_cmp_running(ppm) && ppm->cmp_next == 1u);
        if(rise) {
            g_mock_vbus_mv = 12000u;
        }
        g_mock_time_ms += 2u;
        ucsi_ppm_tc_tick(ppm); // the upper edge
        TEST_ASSERT(!mock_cmp_running(ppm));
        TEST_ASSERT(ucsi_ppm_pwr_vbus_at(ppm, 9000u, &g_test_read_at_ms) == !rise);
    }

    ucsi_ppm_free(ppm);
    return true;
}

// The comparator's steps never widen the window: every voltage a supply at
// the target may give passes, and nothing more than a step outside it.
static bool test_pwr_vbus_window_follows_the_tolerance(void) {
    UcsiPpm* ppm = mock_attach(true);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachedSrc);
    for(uint32_t target = 5000u; target <= 20000u; target += 100u) {
        const uint32_t lo = target * 95u / 100u;
        const uint32_t hi = target * 105u / 100u;
        for(uint32_t v = 0u; v <= target * 2u; v += 20u) {
            mock_txns_reset();
            g_mock_vbus_mv = v;
            const bool at = mock_pwr_vbus_at(ppm, (uint16_t)target);
            if(v >= lo && v <= hi) {
                TEST_ASSERT(at);
            }
            if(at) {
                TEST_ASSERT(v + 420u > lo && v <= hi + 420u);
            }
        }
    }
    ucsi_ppm_free(ppm);
    return true;
}

// Two voltages called distinguishable are: no VBUS a supply at the one may
// give passes for the other, either way.
static bool test_pwr_distinguishable_voltages_are_told_apart(void) {
    UcsiPpm* ppm = mock_attach(true);
    TEST_ASSERT(!ucsi_ppm_pwr_voltages_distinguishable(9000u, 8500u));
    TEST_ASSERT(ucsi_ppm_pwr_voltages_distinguishable(9000u, 7500u));
    TEST_ASSERT(ucsi_ppm_pwr_voltages_distinguishable(5000u, 9000u));
    for(uint32_t from = 5000u; from <= 9000u; from += 250u) {
        for(uint32_t to = 5000u; to <= 9000u; to += 250u) {
            if(from == to || !ucsi_ppm_pwr_voltages_distinguishable((uint16_t)from, (uint16_t)to)) {
                continue;
            }
            for(uint32_t v = from * 95u / 100u; v <= from * 105u / 100u; v += 20u) {
                mock_txns_reset();
                g_mock_vbus_mv = v;
                TEST_ASSERT(!ucsi_ppm_pwr_vbus_at(ppm, (uint16_t)to, &g_test_read_at_ms));
            }
        }
    }
    ucsi_ppm_free(ppm);
    return true;
}

// 9 V down to 7.5 V with the rail stuck at 8.7 V: inside 7.5 V's old window
// of a volt rounded up a step, outside the new one. No PS_RDY until VBUS is
// there.
static bool test_pwr_src_ps_rdy_waits_for_the_bus_to_leave_the_old_voltage(void) {
    UcsiPpm* ppm = mock_src_ready_at_9v();
    const uint32_t list[2] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(7500, 2200, true, false, true, true),
    };
    send_set_pdos(ppm, true, list, 2u);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    g_mock_time_ms += 25; // tSinkTx
    ucsi_ppm_tick(ppm);
    simulate_tx_success(ppm); // the advertisement
    g_mock_psu_rail_lags = true;
    g_mock_vbus_mv = 8700u;
    const uint32_t rdo = make_request_rdo(2u, 2200u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply);
    let_supply_move(ppm);
    TEST_ASSERT(g_mock_psu_last_voltage_mv == 7500u);
    ucsi_ppm_notify_power_supply_ready(ppm);
    mock_txns_reset();
    for(unsigned i = 0; i < 5u; i++) {
        g_mock_time_ms += 10;
        ucsi_ppm_tick(ppm);
    }
    TEST_ASSERT(!ppm->pe_src_ps_rdy_sent);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) < 0);

    g_mock_vbus_mv = 7500u;
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) >= 0);
    simulate_tx_success(ppm);
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 7500u);

    ucsi_ppm_free(ppm);
    return true;
}

// vSafe0V is 800 mV, and the comparator step under it 420 mV: our supply
// waits for VBUS below that, not below the 840 mV step above.
static bool test_pwr_supply_waits_for_vbus_under_vsafe0v(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    g_mock_time_ms = 0;
    g_mock_vbus_mv = 820u;
    g_mock_vbus_source_calls = 0;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
    g_mock_time_ms += 150;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->tc_state != (int)UcsiPpmTcStateAttachedSrc);
    TEST_ASSERT(!g_mock_vbus_source_last);

    g_mock_vbus_mv = 400u;
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachedSrc);
    TEST_ASSERT(g_mock_vbus_source_last);

    ucsi_ppm_free(ppm);
    return true;
}

// Our list replaced under a 9 V contract by one with 8.5 V: the comparator
// cannot tell 8.5 V from the 9 V still on the bus, so that Request is
// refused and the 9 V contract stands.
static bool test_pwr_src_request_too_close_to_the_bus_is_rejected(void) {
    UcsiPpm* ppm = mock_src_ready_at_9v();
    const uint32_t list[2] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(8500, 2200, true, false, true, true),
    };
    send_set_pdos(ppm, true, list, 2u);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    g_mock_time_ms += 25; // tSinkTx
    ucsi_ppm_tick(ppm);
    simulate_tx_success(ppm); // the advertisement
    mock_txns_reset();
    g_mock_psu_calls = 0;

    const uint32_t rdo = make_request_rdo(2u, 2200u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REJECT) >= 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) < 0);
    simulate_tx_success(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 9000u);
    TEST_ASSERT(g_mock_psu_calls == 0);

    // 5 V is far enough from 9 V to be confirmed.
    const uint32_t low = make_request_rdo(1u, 3000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &low, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply);

    ucsi_ppm_free(ppm);
    return true;
}

// A source port through our Hard Reset up to the end of the drain, the
// discharge switch ignoring that many offs from there.
static UcsiPpm* mock_src_hard_reset_drained(unsigned off_refusals) {
    UcsiPpm* ppm = mock_attach(true);
    const uint32_t rdo = make_request_rdo(1u, 3000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    g_mock_time_ms += 600; // PSTransition
    ucsi_ppm_tick(ppm);
    simulate_hard_reset_sent(ppm);
    g_mock_time_ms += 30; // tPSHardReset
    ucsi_ppm_tick(ppm);
    g_mock_discharge_off_refusals = off_refusals;
    mock_set_vbus_above_safe0v(false);
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    return ppm;
}

// The discharge stays on through tSrcRecover and goes off as our supply
// goes on. An off the product refuses is asked again, and the supply waits
// for it, inside tSrcRecover's maximum.
static bool test_pwr_discharge_off_refused_is_asked_again(void) {
    UcsiPpm* ppm = mock_src_hard_reset_drained(3u);
    TEST_ASSERT(ppm->pe_src_recover_drained);
    TEST_ASSERT(g_mock_vbus_discharge_last);
    g_mock_time_ms += 760; // tSrcRecover
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_mock_vbus_discharge_last);
    for(unsigned i = 0; i < 100u && !g_mock_vbus_source_last; i++) {
        TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) <= 10u);
        g_mock_time_ms += 2;
        ucsi_ppm_tick(ppm);
    }
    TEST_ASSERT(g_mock_discharge_off_refusals == 0u);
    TEST_ASSERT(!g_mock_vbus_discharge_last);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    TEST_ASSERT(g_mock_vbus_source_last);

    ucsi_ppm_free(ppm);
    return true;
}

// One that never takes keeps our supply off: Error Recovery, the off still
// asked, and the supply goes on only once it took.
static bool test_pwr_discharge_stuck_on_keeps_the_supply_off(void) {
    UcsiPpm* ppm = mock_src_hard_reset_drained(100000u);
    TEST_ASSERT(ppm->pe_src_recover_drained);
    g_mock_time_ms += 760; // tSrcRecover
    ucsi_ppm_tick(ppm);
    for(unsigned i = 0; i < 200u && ucsi_ppm_get_connector_state(ppm) != UcsiPpmStateErrorRecovery; i++) {
        g_mock_time_ms += 2;
        ucsi_ppm_tick(ppm);
    }
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateErrorRecovery);
    TEST_ASSERT(!g_mock_vbus_source_last);
    TEST_ASSERT(g_mock_vbus_discharge_last);

    const int calls = g_mock_vbus_discharge_calls;
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_mock_vbus_discharge_calls > calls);

    g_mock_discharge_off_refusals = 0u;
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(!g_mock_vbus_discharge_last);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pwr_src_commit_needs_the_comparator_to_see_rd(void) {
    // At Rp 3 A BC_LVL 0b11 is both an Rd and an open CC: the commit asks
    // the comparator before VBUS goes on.
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    g_mock_time_ms = 0;
    g_mock_vbus_mv = 0u;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
    const Fusb302Status0RegBits s0 = {.bc_lvl = 0b11u, .comp = 1};
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;
    g_mock_vbus_source_calls = 0;
    g_mock_time_ms = 150;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) != UcsiPpmStateAttachedSrc);
    TEST_ASSERT(!g_mock_vbus_source_last);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_set_pdos_refuses_source_voltages_too_close(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    ucsi_ppm_init(ppm, &cfg);
    const uint8_t count = ppm->config.source_caps.count;

    // A sink cannot tell 5.5 V from 5 V within the tolerances.
    const uint32_t pdos[2] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(5500, 3000, false, false, false, false),
    };
    send_set_pdos(ppm, true, pdos, 2u);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(ppm->error_info & UCSI_PPM_ERR_INVALID_CMD_PARAMS);
    TEST_ASSERT(ppm->config.source_caps.count == count);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pwr_soft_reset_during_pr_swap_is_error_recovery(void) {
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    mock_set_vbus_above_safe0v(true);
    mock_src_initiate_pr_swap(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    g_mock_time_ms += 30;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(!g_mock_vbus_source_last);
    TEST_ASSERT(g_mock_vbus_discharge_last);

    // Our VBUS is already off: a Soft_Reset cannot bring the swap back.
    g_test_partner_msg_id = 0;
    simulate_pd_message(ppm, PD_MSG_TYPE_SOFT_RESET, NULL, 0);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateErrorRecovery);
    TEST_ASSERT(!g_mock_vbus_source_last);
    TEST_ASSERT(!g_mock_vbus_discharge_last);

    ucsi_ppm_free(ppm);
    return true;
}

// HOST_CUR writes failing every pass while PR_Swap waits for vSafe0V: the
// retries leave the comparator to the look, and tSafe0V ends the wait.
static bool test_pwr_pr_swap_vbus_wait_ends_with_writes_failing(void) {
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    mock_set_vbus_above_safe0v(true);
    mock_src_initiate_pr_swap(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    g_mock_time_ms += 30;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSrcTransitionToOff);
    g_mock_write_fail_count = 100000u;
    const uint32_t start = g_mock_time_ms;
    while(ppm->pe_state == (int)UcsiPpmPePrSwapSrcTransitionToOff && g_mock_time_ms - start < 1000u) {
        g_mock_time_ms++;
        (ucsi_ppm_tick)(ppm);
    }
    TEST_ASSERT(ppm->pe_state != (int)UcsiPpmPePrSwapSrcTransitionToOff);
    TEST_ASSERT(g_mock_time_ms - start <= 650u + UCSI_PPM_CMP_GRACE_MS);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateErrorRecovery);
    g_mock_write_fail_count = 0u;

    ucsi_ppm_free(ppm);
    return true;
}

// The same in the supply cycle of a Hard Reset.
static bool test_pwr_hard_reset_vbus_wait_ends_with_writes_failing(void) {
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    mock_set_vbus_above_safe0v(true);
    simulate_hard_reset_rx(ppm);
    g_mock_time_ms += 30;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcRecover);
    TEST_ASSERT(ppm->pe_src_recover_vbus_off);
    g_mock_write_fail_count = 100000u;
    const uint32_t start = g_mock_time_ms;
    while(ppm->pe_state == (int)UcsiPpmPeSrcRecover && g_mock_time_ms - start < 1000u) {
        g_mock_time_ms++;
        (ucsi_ppm_tick)(ppm);
    }
    TEST_ASSERT(ppm->pe_state != (int)UcsiPpmPeSrcRecover);
    TEST_ASSERT(g_mock_time_ms - start <= 650u + UCSI_PPM_CMP_GRACE_MS);
    TEST_ASSERT(!g_mock_vbus_source_last);
    g_mock_write_fail_count = 0u;

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pwr_our_vbus_lost_is_error_recovery(void) {
    UcsiPpm* ppm = mock_attach(true);
    g_mock_time_ms += 300;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pwr_vbus_up);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc);

    // The Rd is still there, our supply is on, VBUS is gone: an overload.
    g_mock_vbus_mv = 0u;
    simulate_vbus_changed(ppm, false);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateErrorRecovery);
    TEST_ASSERT(!g_mock_vbus_source_last);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pwr_vbus_not_up_in_time_is_error_recovery(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    g_mock_vbus_source_dead = true;
    g_mock_time_ms = 0;
    g_mock_vbus_mv = 0u;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
    g_mock_time_ms = 150;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc);
    TEST_ASSERT(g_mock_vbus_source_last);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) <= 275u);

    g_mock_time_ms += 270;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSrc);
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateErrorRecovery);
    TEST_ASSERT(!g_mock_vbus_source_last);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pwr_vbus_back_before_our_supply_is_error_recovery(void) {
    UcsiPpm* ppm = mock_attach(true);
    const uint32_t rdo = make_request_rdo(1u, 3000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    g_mock_time_ms += 600; // PSTransition
    ucsi_ppm_tick(ppm);
    simulate_hard_reset_sent(ppm);
    g_mock_time_ms += 30;
    ucsi_ppm_tick(ppm); // VBUS off
    mock_set_vbus_above_safe0v(false);
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm); // drained
    TEST_ASSERT(ppm->pe_src_recover_drained);

    // Someone else's VBUS while we wait out tSrcRecover.
    mock_set_vbus_above_safe0v(true);
    g_mock_vbus_source_calls = 0;
    g_mock_time_ms += 760;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateErrorRecovery);
    TEST_ASSERT(!g_mock_vbus_source_last);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_supply_that_stays_on_holds_error_recovery(void) {
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    g_mock_vbus_source_off_fails = 3;
    ucsi_ppm_tc_connector_reset(ppm);
    TEST_ASSERT(g_mock_vbus_source_last);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) <= 10u);
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    g_mock_time_ms += 100;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_mock_vbus_source_last);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateErrorRecovery);
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(!g_mock_vbus_source_last);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateErrorRecovery);
    g_mock_time_ms += 90;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateErrorRecovery);
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);

    // A detach does not start detection over a supply still on either.
    ucsi_ppm_free(ppm);
    ppm = mock_src_ready_rp_1a5();
    g_mock_vbus_source_off_fails = 1;
    simulate_comp_changed(ppm, true);
    TEST_ASSERT(g_mock_vbus_source_last);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateErrorRecovery);
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(!g_mock_vbus_source_last);

    // Nor does a PPM reset, from Attached or from an Error Recovery already
    // waiting for the supply to go.
    for(unsigned from_recovery = 0; from_recovery < 2u; from_recovery++) {
        ucsi_ppm_free(ppm);
        ppm = mock_src_ready_rp_1a5();
        // The reset's own teardown asks the owed off once more.
        g_mock_vbus_source_off_fails = from_recovery ? 3u : 2u;
        if(from_recovery) {
            ucsi_ppm_tc_connector_reset(ppm);
            TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateErrorRecovery);
        }
        TEST_ASSERT(ucsi_ppm_reset(ppm) == UcsiPpmStatusOk);
        TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateErrorRecovery);
        TEST_ASSERT(ppm->pwr_off_pending);
        g_mock_time_ms += 120;
        ucsi_ppm_tick(ppm);
        TEST_ASSERT(g_mock_vbus_source_last);
        TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateErrorRecovery);
        g_mock_time_ms += 10;
        ucsi_ppm_tick(ppm);
        TEST_ASSERT(!g_mock_vbus_source_last);
        TEST_ASSERT(!ppm->pwr_off_pending);
        TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateErrorRecovery);
        g_mock_time_ms += 100;
        ucsi_ppm_tick(ppm);
        TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);
    }

    ucsi_ppm_free(ppm);
    return true;
}

// A PR_Swap whose termination write the chip refused must not end with our
// supply on behind Rd, or our PS_RDY sent from behind Rp.
static bool test_pe_pr_swap_snk_rp_not_asserted_is_error_recovery(void) {
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    g_mock_vbus_mv = 0u;
    g_mock_vbus_source_calls = 0;
    g_mock_read_fail_reg = Fusb302RegSwitches0;
    g_mock_read_fail_count = 1;
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(g_mock_read_fail_count == 0u);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateErrorRecovery);
    TEST_ASSERT(!g_mock_vbus_source_last);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_pr_swap_src_rd_not_asserted_is_error_recovery(void) {
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    mock_set_vbus_above_safe0v(false);
    mock_src_initiate_pr_swap(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    mock_txns_reset();
    g_mock_read_fail_reg = Fusb302RegSwitches0;
    g_mock_read_fail_count = 1;
    g_mock_time_ms += 30;
    ucsi_ppm_tick(ppm);
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_mock_read_fail_count == 0u);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateErrorRecovery);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) < 0);

    ucsi_ppm_free(ppm);
    return true;
}

// PD R3.2 §9.2.20.3.6: the PSSourceOnTimer running out is Type-C Error
// Recovery.
static bool test_pe_pr_swap_src_source_on_timeout_is_error_recovery(void) {
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    mock_set_vbus_above_safe0v(false);
    mock_src_initiate_pr_swap(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    g_mock_time_ms += 30; // tSrcTransition: supply off, VBUS already low
    ucsi_ppm_tick(ppm);
    g_mock_time_ms += 60; // the settle after Rd
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSrcWaitSourceOn);

    g_mock_time_ms += 500; // past tPSSourceOn (480 ms)
    ucsi_ppm_tick(ppm);

    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// Already the sink: done with nothing sent, as SET_UOR to the role we hold.
static bool test_pe_pr_swap_to_sink_as_a_sink_is_a_no_op(void) {
    UcsiPpm* ppm = mock_snk_ready();
    mock_txns_reset();
    TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_sink(ppm) == UcsiPpmStatusOk);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PR_SWAP) < 0);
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
    // Parked behind tSinkTx or already on the wire: either way accepted.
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

    // Initiate DFP, Accept Swaps clear.
    uint8_t payload[7] = {0};
    pack_role3(&payload[1], &payload[2], 0x01u);
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    uint8_t op = UCSI_PPM_OPCODE_SET_UOR;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);

    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForDrSwapResponse);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_DR_SWAP) >= 0);
    // The default accept policy was cleared with the Accept Swaps bit.
    TEST_ASSERT(!ppm->accept_dr_swap);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_set_uor_toward_the_held_role_needs_no_contract(void) {
    // docs/ucsi-commands.md §7 SET_UOR: the role we are in has nothing to send
    // and completes without a contract; the other role needs one.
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

// docs/policy-engine.md §6: the Source's repeated advertisement wins over our
// swap, which is parked and sent again from Ready.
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

    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForPsRdy);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(0x09u) == 1u);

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
    // Chargers without DR_Swap answer Not_Supported (PD R3.2 §6.3.16): taken
    // as a Reject.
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
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_DR_SWAP) < 0);
    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cs_partner_type_reflects_data_role_after_dr_swap(void) {
    UcsiPpm* ppm = mock_snk_ready(); // UFP: Connector Partner Type DFP (UCSI 3.0 Table 6-43)
    uint8_t resp[19];
    send_get_connector_status(ppm, resp);
    TEST_ASSERT(read_packed_field(resp, 29u, 3u) == 1u);

    // Drain the change bitmap before the swap.
    uint8_t ack_byte =
        UCSI_PPM_ACK_CC_CI_COMMAND_COMPLETED_ACK | UCSI_PPM_ACK_CC_CI_CONNECTOR_CHANGE_ACK;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 2, 1, &ack_byte);
    uint8_t ack_op = UCSI_PPM_OPCODE_ACK_CC_CI;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &ack_op);

    // We become DFP, the partner UFP (2).
    simulate_pd_message(ppm, PD_MSG_TYPE_DR_SWAP, NULL, 0);
    simulate_tx_success(ppm); // GoodCRC to the Accept
    TEST_ASSERT(ppm->pe_data_role_is_dfp);

    send_get_connector_status(ppm, resp);
    TEST_ASSERT(read_packed_field(resp, 29u, 3u) == 2u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cs_failed_attach_does_not_notify(void) {
    // An AttachWait.SNK that times out without VBUS was never an attach to
    // the OPM: no Connect Change.
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    g_mock_time_ms = 0;
    g_mock_vbus_mv = 0u;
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
    UcsiPpm* ppm = mock_attach(true);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    mock_i2c_reset();

    ucsi_ppm_notify_power_supply_ready(ppm);
    ucsi_ppm_tick(ppm);

    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) < 0);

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

    simulate_vbus_changed(ppm, false);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeStateIdle);
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 0u);
    TEST_ASSERT(ppm->pe_received_pdo_count == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_prl_detach_resets_counter(void) {
    UcsiPpm* ppm = mock_attach(false);
    UcsiPpmPhyPdMsg msg = {.sop_type = UcsiPpmPhySopTypeSop, .header = 0u};
    prl_send_and_flush(ppm, &msg);
    prl_send_and_flush(ppm, &msg);
    TEST_ASSERT(ppm->prl_next_tx_msg_id == 2u);

    simulate_vbus_changed(ppm, false);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);
    TEST_ASSERT(ppm->prl_next_tx_msg_id == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_notify_mask_zero_blocks_alert(void) {
    // With notification_mask 0, its value after init, a change is recorded
    // but neither alerts nor sets the CCI Connector Change Indicator: an OPM
    // that has just sent PPM_RESET expects a CCI with only Reset Completed.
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
    // Command Completed is still set in CCI: the OPM can poll.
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
    // PPM_RESET clears notification_mask, yet its Reset Completed alerts:
    // otherwise the OPM never sees its reset acknowledged.
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    cfg.alert = counting_alert;
    ucsi_ppm_init(ppm, &cfg);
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

// SET_NOTIFICATION_ENABLE governs later commands, never its own completion:
// an OPM waiting for the notification would hang on the command that changed
// the mask.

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

    uint8_t ctrl[8] = {0}; // all-zero mask
    ctrl[0] = UCSI_PPM_OPCODE_SET_NOTIFICATION_ENABLE;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 8, ctrl);

    TEST_ASSERT(ppm->notification_mask == 0u);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(g_alert_count == 1);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_notify_mask_set_via_command_takes_effect(void) {
    UcsiPpm* ppm = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    cfg.alert = mock_alert;
    ucsi_ppm_init(ppm, &cfg);

    // The 17-bit mask starts at bit 16 of CONTROL.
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

    ucsi_ppm_notify_connector_change(ppm, UCSI_PPM_CSC_CONNECT_CHANGE);
    TEST_ASSERT(g_mock_alert_calls == 0);
    ucsi_ppm_notify_connector_change(ppm, UCSI_PPM_CSC_PD_RESET_COMPLETE);
    TEST_ASSERT(g_mock_alert_calls == 1);

    ucsi_ppm_free(ppm);
    return true;
}

// Collisions (docs/protocol.md §6): with the partner already driving CC the
// FUSB302 aborts our transmit, receives the partner's frame and raises
// I_COLLISION next to I_GCRCSENT, both seen by one pump. The retry is ours.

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

// I_COLLISION alone: the chip found the bus busy, and no frame of the
// partner's is in the FIFO yet.
static void simulate_collision_alone(UcsiPpm* ppm) {
    const Fusb302InterruptRegBits intr = {.i_collision = 1};
    g_mock_regs[Fusb302RegInterrupt] = *(const uint8_t*)&intr;
    g_mock_regs[Fusb302RegInterruptA] = 0;
    g_mock_regs[Fusb302RegInterruptB] = 0;
    ucsi_ppm_notify_fusb302_irq(ppm);
    ucsi_ppm_tick(ppm);
}

// Our DR_Swap Accept collides with the partner's next message: it never went
// out, so that message drops it with its retry, and the roles stay.
static bool test_pe_dr_swap_accept_collided_with_a_message_is_dropped(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ppm->accept_dr_swap = true;
    simulate_pd_message(ppm, PD_MSG_TYPE_DR_SWAP, NULL, 0);
    TEST_ASSERT(ppm->pe_dr_swap_accept_pending && ppm->pe_dr_swap_accept_written);
    simulate_collision_with_message(ppm, PD_MSG_TYPE_GET_SINK_CAP, NULL, 0);
    TEST_ASSERT(!ppm->pe_dr_swap_accept_pending);
    TEST_ASSERT(!(ppm->prl_tx_retry_pending && (ppm->prl_tx_retry_msg.header & 0x1Fu) == PD_MSG_TYPE_ACCEPT));
    mock_txns_reset();
    for(int i = 0; i < 4; i++) {
        g_mock_time_ms += 8;
        simulate_tx_success(ppm);
    }
    TEST_ASSERT(!ppm->pe_data_role_is_dfp);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) < 0);

    ucsi_ppm_free(ppm);
    return true;
}

// Collided alone, the Accept is retried, and its verdict window runs from the
// retry's write, not the first try's: a retry the chip refuses past the
// window has not gone out.
static bool test_pe_dr_swap_accept_retried_after_a_collision_ends_from_the_retry(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ppm->accept_dr_swap = true;
    simulate_pd_message(ppm, PD_MSG_TYPE_DR_SWAP, NULL, 0);
    g_mock_fifos_nack_count = 100;
    simulate_collision_alone(ppm);
    TEST_ASSERT(ppm->prl_tx_retry_pending);
    for(int i = 0; i < 4; i++) {
        g_mock_time_ms += 5;
        ucsi_ppm_tick(ppm);
    }
    TEST_ASSERT(!ppm->pe_data_role_is_dfp);
    TEST_ASSERT(ppm->pe_dr_swap_accept_pending);
    g_mock_fifos_nack_count = 0;
    mock_txns_reset();
    g_mock_time_ms += 5;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) >= 0);
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(!ppm->pe_data_role_is_dfp);
    g_mock_time_ms += 6;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_data_role_is_dfp);
    TEST_ASSERT(!ppm->pe_dr_swap_accept_pending);

    ucsi_ppm_free(ppm);
    return true;
}

// Our Accept to a 9 V Request collides, and the worker serves the collision
// `age_ms` after the write, at or past the verdict window too: the Accept is
// retried, and the supply waits for tSrcTransition from the retry.
static bool pe_src_accept_collision_served_late(uint32_t age_ms) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    const uint32_t rdo = make_request_rdo(2u, 1000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    const uint32_t written_ms = ppm->prl_tx_inflight_at_ms;
    g_mock_time_ms = written_ms + age_ms;
    mock_txns_reset();
    simulate_collision_alone(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) >= 0);
    g_mock_time_ms = written_ms + age_ms + 40u;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(!ppm->pe_src_supply_commanded);
    TEST_ASSERT(g_mock_vbus_mv == 5000u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_src_accept_collision_served_late(void) {
    const uint32_t ages_ms[] = {14u, 15u, 16u, 30u};
    for(unsigned i = 0; i < COUNT_OF(ages_ms); i++) {
        TEST_ASSERT(pe_src_accept_collision_served_late(ages_ms[i]));
    }
    return true;
}

// The same with every retry refused by the chip: no Accept goes out, so the
// supply stays.
static bool test_pe_src_accept_collision_served_late_and_retry_refused(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    const uint32_t rdo = make_request_rdo(2u, 1000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    g_mock_time_ms = ppm->prl_tx_inflight_at_ms + 15u;
    g_mock_fifos_nack_count = 100;
    simulate_collision_alone(ppm);
    for(int i = 0; i < 10; i++) {
        g_mock_time_ms += 5u;
        ucsi_ppm_tick(ppm);
    }
    TEST_ASSERT(!ppm->pe_src_supply_commanded);
    TEST_ASSERT(g_mock_vbus_mv == 5000u);

    ucsi_ppm_free(ppm);
    return true;
}

// Our DR_Swap Accept collides with the partner's message, the collision served
// at or past the verdict window: the message drops the Accept, and is answered
// in the old role.
static bool test_pe_dr_swap_accept_collision_served_late_keeps_the_roles(void) {
    for(uint32_t age_ms = 15u; age_ms <= 16u; age_ms++) {
        UcsiPpm* ppm = mock_snk_ready();
        ppm->accept_dr_swap = true;
        simulate_pd_message(ppm, PD_MSG_TYPE_DR_SWAP, NULL, 0);
        g_mock_time_ms = ppm->pe_dr_swap_accept_written_ms + age_ms;
        mock_txns_reset();
        simulate_collision_with_message(ppm, PD_MSG_TYPE_GET_SINK_CAP, NULL, 0);
        TEST_ASSERT(!ppm->pe_data_role_is_dfp);
        TEST_ASSERT(!ppm->pe_dr_swap_accept_pending);
        const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_SINK_CAPS_DATA);
        TEST_ASSERT(idx >= 0 && !fifo_burst_dfp(idx));
        ucsi_ppm_free(ppm);
    }
    return true;
}

// Collided alone and served late: the Accept is retried, and the role waits
// for the retry's verdict.
static bool test_pe_dr_swap_accept_collision_alone_served_late_is_retried(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ppm->accept_dr_swap = true;
    simulate_pd_message(ppm, PD_MSG_TYPE_DR_SWAP, NULL, 0);
    g_mock_time_ms = ppm->pe_dr_swap_accept_written_ms + 15u;
    mock_txns_reset();
    simulate_collision_alone(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) >= 0);
    TEST_ASSERT(!ppm->pe_data_role_is_dfp);
    TEST_ASSERT(ppm->pe_dr_swap_accept_pending);
    simulate_tx_success(ppm);
    TEST_ASSERT(ppm->pe_data_role_is_dfp);

    ucsi_ppm_free(ppm);
    return true;
}

// Our Sink_Capabilities collides with the partner's DR_Swap and holds the one
// retry slot; our Accept to it collides too and is given up on. That is a
// transmit failure: the swap ends with the roles as they were, and a
// Soft_Reset resynchronises, instead of a wait for an Accept nobody sends.
static bool test_pe_dr_swap_accept_given_up_on_a_full_retry_slot_soft_resets(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ppm->accept_dr_swap = true;
    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SINK_CAP, NULL, 0);
    simulate_collision_with_message(ppm, PD_MSG_TYPE_DR_SWAP, NULL, 0);
    TEST_ASSERT(ppm->prl_tx_retry_pending);
    TEST_ASSERT((ppm->prl_tx_retry_msg.header & 0x1Fu) == PD_MSG_TYPE_SINK_CAPS_DATA);
    mock_txns_reset();
    simulate_collision_alone(ppm);
    TEST_ASSERT(!ppm->pe_dr_swap_accept_pending);
    TEST_ASSERT(!ppm->pe_data_role_is_dfp);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForSoftResetAccept);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOFT_RESET) >= 0);

    ucsi_ppm_free(ppm);
    return true;
}

// As a source: our Sink_Capabilities collides with a 9 V Request and holds the
// retry slot; our Accept to the Request collides too and is given up on. The
// Sink_Capabilities retry then goes out and is acknowledged, but that is not
// our Accept: the supply stays at 5 V, no PS_RDY, and a Soft_Reset follows.
static bool test_pe_src_accept_given_up_on_a_full_retry_slot_keeps_the_supply(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    ppm->config.source_supply_settle_ms = 50u;
    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SINK_CAP, NULL, 0);
    const uint32_t rdo = make_request_rdo(2u, 1000u);
    simulate_collision_with_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    TEST_ASSERT(ppm->prl_tx_retry_pending);
    mock_txns_reset();
    simulate_collision_alone(ppm);
    simulate_tx_success(ppm);
    for(int i = 0; i < 20; i++) {
        g_mock_time_ms += 5u;
        ucsi_ppm_tick(ppm);
    }
    ucsi_ppm_notify_power_supply_ready(ppm);
    g_mock_time_ms += 50u;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_mock_vbus_mv == 5000u);
    TEST_ASSERT(g_mock_psu_last_voltage_mv != 9000u);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) < 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOFT_RESET) >= 0);

    ucsi_ppm_free(ppm);
    return true;
}

// Our extended answer to Get_Source_Cap_Extended is written and awaits its
// verdict when the partner repeats the request; our software GoodCRC for the
// repeat is the last thing the chip was given, so the collision that follows,
// served soon or late, is the GoodCRC's: the answer is not sent again.
static bool test_prl_collision_after_a_goodcrc_for_a_repeat_is_the_goodcrcs(void) {
    for(uint32_t age_ms = 3u; age_ms <= 18u; age_ms += 15u) {
        UcsiPpm* ppm = mock_snk_ready();
        simulate_pd_message(ppm, PD_MSG_TYPE_GET_SOURCE_CAP_EXT, NULL, 0);
        g_mock_time_ms += 2u;
        ucsi_ppm_tick(ppm);
        TEST_ASSERT(ppm->prl_tx_inflight_valid);
        g_test_partner_msg_id = (uint8_t)((g_test_partner_msg_id - 1u) & 0x07u);
        simulate_pd_message(ppm, PD_MSG_TYPE_GET_SOURCE_CAP_EXT, NULL, 0);
        g_mock_time_ms += age_ms;
        mock_txns_reset();
        simulate_collision_alone(ppm);
        TEST_ASSERT(find_extended_fifo_burst(PD_EXT_MSG_TYPE_SOURCE_CAPS) < 0);
        TEST_ASSERT(!ppm->prl_tx_retry_pending);
        ucsi_ppm_free(ppm);
    }
    return true;
}

// Every retry collides: the chip gives up, and the roles stay.
static bool test_pe_dr_swap_accept_out_of_collision_retries_keeps_the_roles(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ppm->accept_dr_swap = true;
    simulate_pd_message(ppm, PD_MSG_TYPE_DR_SWAP, NULL, 0);
    for(int i = 0; i < 5 && ppm->pe_dr_swap_accept_pending; i++) {
        simulate_collision_alone(ppm);
        g_mock_time_ms += 1;
        ucsi_ppm_tick(ppm);
    }
    TEST_ASSERT(!ppm->pe_dr_swap_accept_pending);
    g_mock_time_ms += 20;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(!ppm->pe_data_role_is_dfp);

    ucsi_ppm_free(ppm);
    return true;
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
    idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA);
    TEST_ASSERT(idx >= 0);
    TEST_ASSERT(fifo_burst_msg_id(idx) == first_id);
    TEST_ASSERT(ppm->prl_next_tx_msg_id == counter_after_first);
    TEST_ASSERT(!ppm->prl_tx_retry_pending);
    TEST_ASSERT(ppm->prl_tx_inflight_valid);
    // PE's response window starts from the transmission that happened.
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    TEST_ASSERT(ppm->pe_timer_start_ms == g_mock_time_ms);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_prl_collision_with_source_caps_sends_fresh_request(void) {
    // docs/protocol.md §6: the new advertisement gets a fresh Request and the
    // collided one is not retried.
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
    // Our DR_Swap collides with the Source's Get_Sink_Cap. Inside the
    // Source's AMS the Sink only answers (PD R3.2 §7.2): Sink_Capabilities
    // goes out now and the DR_Swap once that answer is acknowledged.
    UcsiPpm* ppm = mock_snk_ready();
    mock_txns_reset();
    TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(ppm, !ppm->pe_data_role_is_dfp) == UcsiPpmStatusOk);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(PD_MSG_TYPE_DR_SWAP) == 1u);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForDrSwapResponse);
    mock_txns_reset();

    simulate_collision_with_message(ppm, PD_MSG_TYPE_GET_SINK_CAP, NULL, 0);

    TEST_ASSERT(count_fifo_bursts_by_msg_type(PD_MSG_TYPE_SINK_CAPS_DATA) == 1u);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(0x09u) == 0u);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForDrSwapResponse);

    simulate_tx_success(ppm);

    TEST_ASSERT(count_fifo_bursts_by_msg_type(0x09u) == 1u);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForDrSwapResponse);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_prl_collision_limit_escalates_like_retry_fail(void) {
    UcsiPpm* ppm = mock_attach(false);
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 1500, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);

    for(unsigned i = 0; i < 3u; ++i) {
        mock_txns_reset();
        simulate_collision_with_message(ppm, PD_MSG_TYPE_PING, NULL, 0);
        TEST_ASSERT(count_fifo_bursts_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) == 1u);
        TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    }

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

    // The Request is not retried: its MessageID is from the numbering the
    // Soft_Reset ended.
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
    // docs/ucsi-commands.md §5: the command completed when the AMS was parked,
    // so dropping it later is reported.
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
    // detach would before the stack re-inits.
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

    // One slot: a request that loses it to a later one is reported too.
    UcsiPpm* p4 = mock_snk_ready();
    simulate_source_rp(p4, UCSI_PPM_TC_BC_LVL_SINK_TX_NG);
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(p4, 1500u) == UcsiPpmStatusOk);
    p4->connector_status_change = 0u;
    p4->error_info = 0u;
    TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(p4, true) == UcsiPpmStatusOk);
    TEST_ASSERT(p4->pe_deferred_ams != 0u);
    TEST_ASSERT(p4->connector_status_change & UCSI_PPM_CSC_ERROR);
    TEST_ASSERT(p4->error_info & UCSI_PPM_ERR_CC_COMMUNICATION);
    ucsi_ppm_free(p4);

    // Error never returns to Ready: nothing is parked there.
    UcsiPpm* p3 = mock_snk_ready();
    p3->pe_state = (int)UcsiPpmPeStateError;
    TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(p3, true) == UcsiPpmStatusInvalidArg);
    TEST_ASSERT(p3->pe_deferred_ams == 0u);
    ucsi_ppm_free(p3);
    return true;
}

static bool test_contract_outlives_an_ams_in_flight(void) {
    // docs/ucsi-commands.md, Terms: an AMS inside the contract does not end
    // it. GET_CONNECTOR_STATUS keeps reporting PD with the contract's RDO,
    // and a command that needs the contract is parked until Ready, not refused.
    UcsiPpm* ppm = mock_snk_ready();
    const uint32_t contract_rdo = ppm->pe_contract.rdo;
    TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(ppm, true) == UcsiPpmStatusOk);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForDrSwapResponse);

    uint8_t resp[19];
    send_get_connector_status(ppm, resp);
    TEST_ASSERT(read_packed_field(resp, 16u, 3u) == 3u); // Power Operation Mode PD
    TEST_ASSERT((uint32_t)read_packed_field(resp, 32u, 32u) == contract_rdo);
    TEST_ASSERT(read_packed_field(resp, 70u, 16u) == 0x0300u);

    mock_txns_reset();
    TEST_ASSERT(send_set_power_level(ppm, false, 1000u) == UcsiPpmStatusOk);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_COMMAND_COMPLETED);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(ppm->pe_deferred_ams != 0u);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);

    simulate_pd_message(ppm, PD_MSG_TYPE_REJECT, NULL, 0);
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_deferred_ams == 0u);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    TEST_ASSERT(((sent_request_rdo() >> 10) & 0x3FFu) == 100u); // 1000 mA

    // Without a contract the same commands are refused.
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
static uint16_t g_stub_sink_limit_mv;
static UcsiPpmSinkLimitSource g_stub_sink_limit_source;
static uint32_t g_stub_sink_limit_seq;
static int g_stub_sink_limit_calls;
static void stub_sink_limits(void* ctx, const UcsiPpmSinkLimits* limits) {
    (void)ctx;
    g_stub_sink_limit_ma = limits->current_ma;
    g_stub_sink_limit_mv = limits->voltage_mv;
    g_stub_sink_limit_source = limits->source;
    g_stub_sink_limit_seq = limits->seq;
    g_stub_sink_limit_calls++;
    mock_violation(limits->current_ma <= mock_snk_budget_ma(), "sink limit above what the partner allows");
}

// Our own sink list binds the charger whether or not the partner grants the
// Request that follows it: a Reject leaves the contract, not the draw.
static bool test_sink_limit_follows_our_sink_caps_under_a_larger_contract(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ppm->config.sink_limits = stub_sink_limits;
    ppm->sink_limits_valid = false;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_stub_sink_limit_ma == 3000u);

    const uint32_t snk = ucsi_ppm_pdo_fixed_sink(5000, 1000, true, false, false, true, true);
    send_set_pdos(ppm, false, &snk, 1u);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    TEST_ASSERT(g_stub_sink_limit_ma == 1000u);

    simulate_pd_message(ppm, PD_MSG_TYPE_REJECT, NULL, 0);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_contract.current_ma == 3000u);
    TEST_ASSERT(g_stub_sink_limit_ma == 1000u);
    TEST_ASSERT(g_stub_sink_limit_source == UcsiPpmSinkLimitPdContract);

    ucsi_ppm_free(ppm);
    return true;
}

// A Soft_Reset ends the contract and leaves VBUS where it was, with Rp
// still saying SinkTxOk: the contract's current stays the limit until new
// terms or a VBUS that went away.
static bool test_sink_limit_survives_a_soft_reset(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ppm->config.sink_limits = stub_sink_limits;
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1250u) == UcsiPpmStatusOk);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_stub_sink_limit_ma == 1250u);

    simulate_pd_message(ppm, PD_MSG_TYPE_SOFT_RESET, NULL, 0);
    simulate_tx_success(ppm); // Accept
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(!ppm->pe_contract.in_place);
    TEST_ASSERT(g_stub_sink_limit_ma == 1250u);
    TEST_ASSERT(g_stub_sink_limit_source == UcsiPpmSinkLimitPdContract);

    // The new contract's terms replace it.
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_stub_sink_limit_ma == 3000u);

    // Our own sink list still caps what is kept.
    simulate_pd_message(ppm, PD_MSG_TYPE_SOFT_RESET, NULL, 0);
    simulate_tx_success(ppm); // Accept
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_stub_sink_limit_ma == 3000u);
    const uint32_t snk = ucsi_ppm_pdo_fixed_sink(5000, 1000, true, false, false, true, true);
    send_set_pdos(ppm, false, &snk, 1u);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_stub_sink_limit_ma == 1000u);
    TEST_ASSERT(g_stub_sink_limit_source == UcsiPpmSinkLimitPdContract);

    ucsi_ppm_free(ppm);
    return true;
}

// A Hard Reset ends the contract before VBUS has moved: the limit stays
// until VBUS is seen to go, and Rp is a current again after that.
static bool test_sink_limit_survives_a_hard_reset_until_vbus_goes(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ppm->config.sink_limits = stub_sink_limits;
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1250u) == UcsiPpmStatusOk);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_stub_sink_limit_ma == 1250u);

    mock_snk_rp_settled(ppm);
    simulate_hard_reset_rx(ppm);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(!ppm->pe_contract.in_place);
    TEST_ASSERT(g_stub_sink_limit_ma == 1250u);
    TEST_ASSERT(g_stub_sink_limit_source == UcsiPpmSinkLimitPdContract);

    simulate_vbus_changed(ppm, false);
    simulate_vbus_changed(ppm, true);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_stub_sink_limit_source == UcsiPpmSinkLimitTypeC);

    ucsi_ppm_free(ppm);
    return true;
}

static uint32_t mock_snk_pdo(uint16_t mv, uint16_t ma);
static void mock_snk_offer(UcsiPpm* ppm, uint16_t mv, uint16_t ma);

// Sink at 5 V / 3 A, then offered 20 V / 1.25 A as well, which it Requests.
static UcsiPpm* mock_snk_requesting_20v(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ppm->config.sink_limits = stub_sink_limits;
    ppm->config.sink_caps.pdos[1] = ucsi_ppm_pdo_fixed_sink(20000, 1250, false, false, false, false, false);
    ppm->config.sink_caps.count = 2;
    ucsi_ppm_tick(ppm);
    const uint32_t pdos[2] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(20000, 1250, false, false, false, false),
    };
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, pdos, 2);
    return ppm;
}

// A 20 V contract at position 2; the source moves position 2 to 15 V and
// refuses our Request for the new list. Our list then takes 15 V: the RDO
// for it is the contract's, but the voltage is not, so it goes.
static bool test_pe_snk_reselect_same_rdo_other_voltage_requests(void) {
    UcsiPpm* ppm = mock_snk_requesting_20v();
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 20000u && ppm->pe_contract.pdo_index == 2u);
    const uint32_t contract_rdo = ppm->pe_contract.rdo;
    mock_snk_offer(ppm, 15000, 1250);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    simulate_pd_message(ppm, PD_MSG_TYPE_REJECT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 20000u);

    const uint32_t list[2] = {ppm->config.sink_caps.pdos[0], mock_snk_pdo(15000, 1250)};
    mock_txns_reset();
    send_set_pdos(ppm, false, list, 2);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(sent_request_rdo() == contract_rdo);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);

    ucsi_ppm_free(ppm);
    return true;
}

// The current of the advertised 9 V PDO under a SET_POWER_LEVEL cap of
// `cap_ma`, our supply setting its limit in `step_ma` steps.
static uint16_t src_capped_9v_ma(uint16_t step_ma, uint16_t cap_ma) {
    UcsiPpm* ppm = mock_src_ready_at_9v();
    ppm->config.source_current_step_ma = step_ma;
    uint16_t ma = 0u;
    if(send_set_power_level_src(ppm, 0u, cap_ma) == UcsiPpmStatusOk) {
        UcsiPpmPdoList adv;
        if(ucsi_ppm_pe_src_advertised(ppm, &adv) && adv.count == 2u) {
            ma = ucsi_ppm_pdo_fixed_current_ma(adv.pdos[1]);
        }
    }
    ucsi_ppm_free(ppm);
    return ma;
}

// A cap, in UCSI's 50 mA units, is rounded down to a current our supply can
// set, never up past it.
static bool test_src_power_level_cap_rounds_down_to_the_supply_step(void) {
    TEST_ASSERT(src_capped_9v_ma(40u, 150u) == 120u);
    TEST_ASSERT(src_capped_9v_ma(40u, 200u) == 200u);
    TEST_ASSERT(src_capped_9v_ma(40u, 1950u) == 1920u);
    TEST_ASSERT(src_capped_9v_ma(0u, 150u) == 150u);
    return true;
}

// A product list with a current off the step is refused at init.
static bool test_init_refuses_source_current_off_the_step(void) {
    for(unsigned on_step = 0; on_step < 2u; on_step++) {
        UcsiPpm* ppm = ucsi_ppm_alloc();
        UcsiPpmConfig cfg;
        make_valid_config(&cfg);
        cfg.source_current_step_ma = 40u;
        cfg.source_caps.pdos[0] = ucsi_ppm_pdo_fixed_source(5000, on_step ? 3000 : 2220, true, false, true, true);
        cfg.source_caps.count = 1;
        const bool ok = ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusOk;
        TEST_ASSERT(ok == (on_step != 0u));
        if(ok) {
            ucsi_ppm_deinit(ppm);
        }
        ucsi_ppm_free(ppm);
    }
    return true;
}

// A step off the PDO's 10 mA grid is refused at init: no cap could keep to
// it on the wire.
static bool test_init_refuses_a_step_off_the_pdo_grid(void) {
    for(unsigned on_grid = 0; on_grid < 2u; on_grid++) {
        UcsiPpm* ppm = ucsi_ppm_alloc();
        UcsiPpmConfig cfg;
        make_valid_config(&cfg);
        cfg.source_current_step_ma = on_grid ? 50u : 75u;
        cfg.source_caps.pdos[0] = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
        cfg.source_caps.count = 1;
        const bool ok = ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusOk;
        TEST_ASSERT(ok == (on_grid != 0u));
        if(ok) {
            ucsi_ppm_deinit(ppm);
        }
        ucsi_ppm_free(ppm);
    }
    return true;
}

// SET_PDOS keeps to the step as init does, without a product hook: a source
// current off it is refused and the list stays; a sink list is not bound by
// it.
static bool test_set_pdos_refuses_a_source_current_off_the_step(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ppm->config.source_current_step_ma = 40u;
    const UcsiPpmPdoList source_before = ppm->config.source_caps;
    const uint32_t source[2] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(9000, 2220, true, false, true, true),
    };
    send_set_pdos(ppm, true, source, 2);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(memcmp(&ppm->config.source_caps, &source_before, sizeof(source_before)) == 0);
    ack_command_completed(ppm);
    const uint32_t sink[2] = {ppm->config.sink_caps.pdos[0], mock_snk_pdo(9000, 2220)};
    send_set_pdos(ppm, false, sink, 2);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(ppm->config.sink_caps.count == 2u);

    ucsi_ppm_free(ppm);
    return true;
}

// A current cap below the step leaves no current to offer: refused, the
// advertised list stays.
static bool test_src_power_level_cap_below_the_step_is_refused(void) {
    UcsiPpm* ppm = mock_src_ready_at_9v();
    ppm->config.source_current_step_ma = 100u;
    UcsiPpmPdoList before = {0};
    TEST_ASSERT(ucsi_ppm_pe_src_advertised(ppm, &before));
    mock_txns_reset();
    send_set_power_level_src(ppm, 0u, 50u);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    UcsiPpmPdoList after = {0};
    TEST_ASSERT(ucsi_ppm_pe_src_advertised(ppm, &after));
    TEST_ASSERT(memcmp(&before, &after, sizeof(before)) == 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) < 0);

    ucsi_ppm_free(ppm);
    return true;
}

// Source 5, 9, 7 V and sink 5, 9, 9 V: refused, the lists stay.
static bool test_set_pdos_out_of_order_is_refused(void) {
    UcsiPpm* ppm = mock_snk_ready();
    const UcsiPpmPdoList source_before = ppm->config.source_caps;
    const UcsiPpmPdoList sink_before = ppm->config.sink_caps;
    const uint32_t source[3] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(9000, 2200, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(7000, 2200, true, false, true, true),
    };
    send_set_pdos(ppm, true, source, 3);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(memcmp(&ppm->config.source_caps, &source_before, sizeof(source_before)) == 0);
    ack_command_completed(ppm);
    const uint32_t sink[3] = {sink_before.pdos[0], mock_snk_pdo(9000, 2000), mock_snk_pdo(9000, 1000)};
    send_set_pdos(ppm, false, sink, 3);
    TEST_ASSERT(read_cci(ppm) & UCSI_PPM_CCI_ERROR);
    TEST_ASSERT(memcmp(&ppm->config.sink_caps, &sink_before, sizeof(sink_before)) == 0);

    ucsi_ppm_free(ppm);
    return true;
}

// Init refuses a product list out of order, source or sink.
static bool test_init_refuses_pdos_out_of_order(void) {
    for(unsigned sink = 0; sink < 2u; sink++) {
        for(unsigned ordered = 0; ordered < 2u; ordered++) {
            UcsiPpm* ppm = ucsi_ppm_alloc();
            UcsiPpmConfig cfg;
            make_valid_config(&cfg);
            UcsiPpmPdoList* list = sink ? &cfg.sink_caps : &cfg.source_caps;
            const uint16_t second_mv = ordered ? 7000u : 9000u;
            const uint16_t third_mv = ordered ? 9000u : 7000u;
            list->pdos[1] = sink ? mock_snk_pdo(second_mv, 2000) : ucsi_ppm_pdo_fixed_source(second_mv, 2200, true, false, true, true);
            list->pdos[2] = sink ? mock_snk_pdo(third_mv, 2000) : ucsi_ppm_pdo_fixed_source(third_mv, 2200, true, false, true, true);
            list->count = 3;
            const bool ok = ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusOk;
            TEST_ASSERT(ok == (ordered != 0u));
            if(ok) {
                ucsi_ppm_deinit(ppm);
            }
            ucsi_ppm_free(ppm);
        }
    }
    return true;
}

// The same list sent again: nothing changed, nothing goes.
static bool test_pe_snk_reselect_same_terms_sends_nothing(void) {
    UcsiPpm* ppm = mock_snk_requesting_20v();
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    const uint32_t list[2] = {ppm->config.sink_caps.pdos[0], ppm->config.sink_caps.pdos[1]};
    mock_txns_reset();
    send_set_pdos(ppm, false, list, 2);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);

    ucsi_ppm_free(ppm);
    return true;
}

// PD R3.2 §7.2.3: before a rise in voltage the sink draws iSnkStdby, from
// the Request on, as the Accept that lets the source move may be lost; the
// new terms count from PS_RDY.
static bool test_sink_limit_is_standby_while_the_voltage_rises(void) {
    UcsiPpm* ppm = mock_snk_requesting_20v();
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    TEST_ASSERT(ppm->pe_requested_pdo_index == 2u);
    TEST_ASSERT(g_stub_sink_limit_ma == 500u);
    TEST_ASSERT(g_stub_sink_limit_mv == 0u);
    TEST_ASSERT(g_stub_sink_limit_source == UcsiPpmSinkLimitPdContract);

    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(g_stub_sink_limit_ma == 500u);
    // The product owes the acknowledgement by tSnkStdby.
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) <= 15u);
    ucsi_ppm_notify_sink_limits_applied(ppm, g_stub_sink_limit_seq);

    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(g_stub_sink_limit_ma == 1250u);
    TEST_ASSERT(g_stub_sink_limit_mv == 20000u);

    ucsi_ppm_free(ppm);
    return true;
}

// Our Request went out and the source took it, but its Accept never reached
// us: VBUS may be on its way up already, and the limit says so.
static bool test_sink_limit_holds_through_a_lost_accept(void) {
    UcsiPpm* ppm = mock_snk_requesting_20v();
    g_mock_vbus_mv = 20000u;
    simulate_tx_success(ppm); // the Request's GoodCRC
    g_mock_time_ms += 31; // SenderResponse: a Hard Reset
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);
    TEST_ASSERT(g_stub_sink_limit_ma == 500u);

    ucsi_ppm_free(ppm);
    return true;
}

// A refused Request leaves VBUS where it was, and the contract's current with
// it.
static bool test_sink_limit_comes_back_on_a_reject(void) {
    UcsiPpm* ppm = mock_snk_requesting_20v();
    TEST_ASSERT(g_stub_sink_limit_ma == 500u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REJECT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(g_stub_sink_limit_ma == 3000u);
    TEST_ASSERT(g_stub_sink_limit_mv == 5000u);

    ucsi_ppm_free(ppm);
    return true;
}

// PS_RDY never came: our Hard Reset is not a fall of VBUS, and until VBUS is
// seen to go the source may be at the new voltage.
static bool test_sink_limit_holds_through_a_ps_rdy_timeout(void) {
    UcsiPpm* ppm = mock_snk_requesting_20v();
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    ucsi_ppm_notify_sink_limits_applied(ppm, g_stub_sink_limit_seq);
    g_mock_vbus_mv = 20000u;
    g_mock_time_ms += 501;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);
    TEST_ASSERT(g_stub_sink_limit_ma == 500u);
    simulate_hard_reset_sent(ppm);
    TEST_ASSERT(!ppm->pe_contract.in_place);
    TEST_ASSERT(g_stub_sink_limit_ma == 500u);
    TEST_ASSERT(g_stub_sink_limit_mv == 0u);

    g_mock_vbus_mv = 0u;
    simulate_vbus_changed(ppm, false);
    TEST_ASSERT(g_stub_sink_limit_source != UcsiPpmSinkLimitPdContract);

    ucsi_ppm_free(ppm);
    return true;
}

static uint32_t mock_snk_pdo(uint16_t mv, uint16_t ma) {
    return ucsi_ppm_pdo_fixed_sink(mv, ma, false, false, false, false, false);
}

static void mock_snk_offer(UcsiPpm* ppm, uint16_t mv, uint16_t ma) {
    const uint32_t pdos[2] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(mv, ma, false, false, false, false),
    };
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, pdos, 2);
}

// A sink at 5 V that Requested 15 V and then, unanswered, 20 V, our list
// 5, 15 and 20 V; a Soft_Reset between the two when `soft_reset`.
static UcsiPpm* mock_snk_two_requests_unanswered(bool soft_reset, uint32_t* list) {
    UcsiPpm* ppm = mock_snk_ready();
    ppm->config.sink_limits = stub_sink_limits;
    ucsi_ppm_tick(ppm);
    list[0] = ppm->config.sink_caps.pdos[0];
    list[1] = mock_snk_pdo(15000, 1250);
    list[2] = mock_snk_pdo(20000, 1250);
    send_set_pdos(ppm, false, list, 3);
    ack_command_completed(ppm);
    mock_snk_offer(ppm, 15000, 1250);
    if(soft_reset) {
        simulate_pd_message(ppm, PD_MSG_TYPE_SOFT_RESET, NULL, 0);
        simulate_tx_success(ppm);
    }
    mock_snk_offer(ppm, 20000, 1250);
    return ppm;
}

// Either Request may have been granted: VBUS may be at 5, 15 or 20 V, and
// a cut at 15 V binds though it is neither the lowest nor the highest.
static bool sink_limit_binds_at_every_requested_voltage(bool soft_reset) {
    uint32_t list[3];
    UcsiPpm* ppm = mock_snk_two_requests_unanswered(soft_reset, list);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    list[1] = mock_snk_pdo(15000, 200);
    send_set_pdos(ppm, false, list, 3);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_stub_sink_limit_ma <= 200u);
    TEST_ASSERT(g_stub_sink_limit_mv == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_sink_limit_binds_at_every_requested_voltage(void) {
    return sink_limit_binds_at_every_requested_voltage(false);
}

static bool test_sink_limit_binds_at_every_requested_voltage_across_a_soft_reset(void) {
    return sink_limit_binds_at_every_requested_voltage(true);
}

// 15 V gone from our list: VBUS may still be there, and we may draw nothing.
static bool test_sink_limit_is_zero_for_a_requested_voltage_dropped_from_the_list(void) {
    uint32_t list[3];
    UcsiPpm* ppm = mock_snk_two_requests_unanswered(false, list);
    list[1] = list[2];
    send_set_pdos(ppm, false, list, 2);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_stub_sink_limit_ma == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// Three Requests unanswered, 9, 15 and 20 V: a cut at the first binds.
static bool test_sink_limit_binds_through_three_requests(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ppm->config.sink_limits = stub_sink_limits;
    ucsi_ppm_tick(ppm);
    uint32_t list[4] = {
        ppm->config.sink_caps.pdos[0],
        mock_snk_pdo(9000, 2000),
        mock_snk_pdo(15000, 1250),
        mock_snk_pdo(20000, 1250),
    };
    send_set_pdos(ppm, false, list, 4);
    ack_command_completed(ppm);
    mock_snk_offer(ppm, 9000, 2000);
    mock_snk_offer(ppm, 15000, 1250);
    mock_snk_offer(ppm, 20000, 1250);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    TEST_ASSERT(ppm->pe_requested_pdo_index == 2u);
    list[1] = mock_snk_pdo(9000, 100);
    send_set_pdos(ppm, false, list, 4);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_stub_sink_limit_ma <= 100u);

    // The last Request's PS_RDY: VBUS is at 20 V, and only that binds.
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_contract.in_place && ppm->pe_contract.voltage_mv == 20000u);
    TEST_ASSERT(g_stub_sink_limit_ma == 1250u);
    TEST_ASSERT(g_stub_sink_limit_mv == 20000u);

    ucsi_ppm_free(ppm);
    return true;
}

// More voltages than a bound keeps: iSnkStdby, at no voltage.
static bool test_sink_limit_past_the_voltages_kept_is_standby(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ppm->config.sink_limits = stub_sink_limits;
    ucsi_ppm_tick(ppm);
    for(uint16_t mv = 6000u; mv <= 14000u; mv += 1000u) {
        ppm->config.sink_caps.pdos[1] = mock_snk_pdo(mv, 3000);
        ppm->config.sink_caps.count = 2;
        mock_snk_offer(ppm, mv, 3000);
    }
    TEST_ASSERT(ppm->pe_snk_held.overflow);
    uint16_t ma = 0u, mv = 1u;
    TEST_ASSERT(ucsi_ppm_pe_sink_limits(ppm, &ma, &mv));
    TEST_ASSERT(ma <= 500u);
    TEST_ASSERT(mv == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// The same with no contract before: Rp's 3 A is a 5 V figure.
static bool test_sink_limit_holds_through_a_first_ps_rdy_timeout(void) {
    UcsiPpm* ppm = mock_attach(false);
    ppm->config.sink_limits = stub_sink_limits;
    mock_widen_sink_caps(ppm);
    simulate_source_rp(ppm, UCSI_PPM_TC_BC_LVL_SINK_TX_OK);
    g_mock_time_ms += 20;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_stub_sink_limit_ma == 3000u);
    const uint32_t pdos[2] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(9000, 3000, true, false, true, true),
    };
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, pdos, 2);
    TEST_ASSERT(ppm->pe_requested_pdo_index == 2u);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    g_mock_vbus_mv = 9000u;
    g_mock_time_ms += 501;
    ucsi_ppm_tick(ppm);
    simulate_hard_reset_sent(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    TEST_ASSERT(g_stub_sink_limit_ma == 500u);

    ucsi_ppm_free(ppm);
    return true;
}

// VBUS gone and back before the first contract, no reset heard: the Request
// was made of the old VBUS, and a PS_RDY that comes now is stale.
static bool test_sink_vbus_loss_cancels_the_first_request(void) {
    UcsiPpm* ppm = mock_attach(false);
    ppm->config.sink_limits = stub_sink_limits;
    mock_widen_sink_caps(ppm);
    // Rp stays: VBUS alone going is not a detach.
    mock_snk_rp_settled(ppm);
    const uint32_t pdos[2] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(9000, 3000, true, false, true, true),
    };
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, pdos, 2);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForPsRdy);

    g_mock_vbus_mv = 0u;
    simulate_vbus_changed(ppm, false);
    g_mock_time_ms += 25;
    ucsi_ppm_tick(ppm);
    g_mock_vbus_mv = 5000u;
    simulate_vbus_changed(ppm, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(!ppm->pe_contract.in_place);
    TEST_ASSERT(g_stub_sink_limit_source != UcsiPpmSinkLimitPdContract);

    ucsi_ppm_free(ppm);
    return true;
}

// The OPM cuts our sink list under a transition already accepted: the cut
// binds at once, and still after a Soft_Reset.
static bool test_sink_list_cut_binds_a_transition(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ppm->config.sink_limits = stub_sink_limits;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(send_set_power_level(ppm, false, 2000u) == UcsiPpmStatusOk);
    ack_command_completed(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(g_stub_sink_limit_ma == 2000u);

    const uint32_t cut = ucsi_ppm_pdo_fixed_sink(5000, 1000, true, false, false, true, true);
    send_set_pdos(ppm, false, &cut, 1);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(g_stub_sink_limit_ma == 1000u);

    simulate_pd_message(ppm, PD_MSG_TYPE_SOFT_RESET, NULL, 0);
    TEST_ASSERT(g_stub_sink_limit_ma == 1000u);

    ucsi_ppm_free(ppm);
    return true;
}

// PD R3.2 §7.3: a lower current is drawn from the Accept on, not from PS_RDY.
static bool test_sink_limit_steps_down_at_the_accept(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ppm->config.sink_limits = stub_sink_limits;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_stub_sink_limit_ma == 3000u);
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1000u) == UcsiPpmStatusOk);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(g_stub_sink_limit_ma == 1000u);

    // A higher current waits for PS_RDY.
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 3000u) == UcsiPpmStatusOk);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(g_stub_sink_limit_ma == 1000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    TEST_ASSERT(g_stub_sink_limit_ma == 3000u);

    ucsi_ppm_free(ppm);
    return true;
}

// A reset in the middle of the rise keeps the standby current: VBUS may be
// anywhere between the two voltages.
static bool test_sink_limit_stays_standby_through_a_reset_mid_transition(void) {
    UcsiPpm* ppm = mock_snk_requesting_20v();
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    TEST_ASSERT(g_stub_sink_limit_ma == 500u);

    g_test_partner_msg_id = 0;
    simulate_pd_message(ppm, PD_MSG_TYPE_SOFT_RESET, NULL, 0);
    simulate_tx_success(ppm); // Accept
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(!ppm->pe_contract.in_place);
    TEST_ASSERT(g_stub_sink_limit_ma == 500u);
    TEST_ASSERT(g_stub_sink_limit_mv == 0u);
    TEST_ASSERT(g_stub_sink_limit_source == UcsiPpmSinkLimitPdContract);

    ucsi_ppm_free(ppm);
    return true;
}

// A Soft_Reset ends the contract the OPM reads: it hears of it.
static bool test_soft_reset_tells_the_opm_the_contract_ended(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ppm->connector_status_change = 0u;
    g_test_partner_msg_id = 0;
    simulate_pd_message(ppm, PD_MSG_TYPE_SOFT_RESET, NULL, 0);
    TEST_ASSERT(!ppm->pe_contract.in_place);
    TEST_ASSERT(ppm->connector_status_change & UCSI_PPM_CSC_POWER_OP_MODE_CHANGE);

    ucsi_ppm_free(ppm);
    return true;
}

// VBUS gone and back with no Hard Reset: the source started over, and so do
// we. The old contract's limit does not come back with VBUS.
static bool test_vbus_lost_without_a_reset_ends_the_contract(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ppm->config.sink_limits = stub_sink_limits;
    mock_snk_rp_settled(ppm);
    TEST_ASSERT(g_stub_sink_limit_ma == 3000u);
    ppm->connector_status_change = 0u;

    simulate_vbus_changed(ppm, false);
    TEST_ASSERT(!ppm->pe_contract.in_place);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    TEST_ASSERT(ppm->connector_status_change & UCSI_PPM_CSC_POWER_OP_MODE_CHANGE);
    g_mock_time_ms += 30;
    simulate_source_rp(ppm, 0b01u); // USB default
    simulate_vbus_changed(ppm, true);
    g_mock_time_ms += 20;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_stub_sink_limit_ma == 500u);
    TEST_ASSERT(g_stub_sink_limit_source == UcsiPpmSinkLimitTypeC);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateAttachedSnk);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_sink_limit_and_status_follow_the_contract_during_an_ams(void) {
    // docs/type-c.md §3: the negotiated current is the sink's limit while a
    // contract exists, AMS in flight or not. policy-engine.md §4: Get_Status
    // says "powered from the partner" on the same condition, and so does
    // ucsi_ppm_get_contract.
    UcsiPpm* ppm = mock_snk_ready();
    ppm->config.sink_limits = stub_sink_limits;
    ppm->sink_limits_valid = false;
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
    TEST_ASSERT(ppm->sink_limits.current_ma == 3000u);
    TEST_ASSERT(ppm->sink_limits.source == UcsiPpmSinkLimitPdContract);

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

    simulate_pd_message(ppm, PD_MSG_TYPE_REJECT, NULL, 0);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->sink_limits.current_ma == 3000u);

    mock_snk_rp_settled(ppm);
    simulate_hard_reset_rx(ppm);
    simulate_vbus_changed(ppm, false);
    simulate_vbus_changed(ppm, true);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_stub_sink_limit_source == UcsiPpmSinkLimitTypeC);
    TEST_ASSERT(ucsi_ppm_get_contract(ppm, &c) == UcsiPpmStatusOk);
    TEST_ASSERT(!c.contract_in_place);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_src_rp_never_type_c_default_inside_contract(void) {
    // PD R3.2 §5.2.2 item 3: inside an Explicit Contract an R3.0 Source's Rp
    // is SinkTxNG or SinkTxOk, never the configured USB default current.
    UcsiPpm* ppm = mock_attach(true);
    ppm->config.source_rp_current = UcsiPpmRpCurrentUsbDefault;
    ppm->cmp_host_cur_valid = false;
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

// CONTROL bits 16..22 carry the Connector Number, bit 23 the Reset Type
// (0 = Hard, 1 = Data).
static void issue_connector_reset(UcsiPpm* ppm, uint8_t connector, uint8_t reset_type) {
    uint8_t payload[7] = {0};
    payload[1] = (uint8_t)((connector & 0x7Fu) | ((reset_type & 0x01u) << 7));
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL + 1, 7, payload);
    uint8_t op = UCSI_PPM_OPCODE_CONNECTOR_RESET;
    ucsi_ppm_register_write(ppm, UCSI_PPM_OFFSET_CONTROL, 1, &op);
}

static bool test_cmd_get_current_cam_reports_none(void) {
    // No Alternate Modes here, but the Linux ucsi driver asks after partner
    // changes and logs an error on Not Supported: one byte, 0xFF, "not in
    // any" (docs/ucsi-commands.md §7).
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
    // Data Reset is for USB4 ports.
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
    // UCSI 3.0 §6.5.3: a sink with no other power refuses, as opening CC
    // would have the charger cut our power; Dead Battery tells the OPM why.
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
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 0u);
    TEST_ASSERT(ppm->connector_status_change & UCSI_PPM_CSC_CONNECT_CHANGE);
    // The detach was raised inside the command; its indicator survives next
    // to the command's own result.
    TEST_ASSERT(cci & UCSI_PPM_CCI_CONNECTOR_CHANGE_MASK);
    // Open terminations, no toggle: SWITCHES0 is cleared after the chip
    // reset, whose value 0x03 is Rd on both pins, a sink that never left.
    TEST_ASSERT(mock_any_write_with_bits(Fusb302RegReset, FUSB302_RESET_SW_RES));
    TEST_ASSERT(mock_any_write_to(Fusb302RegSwitches0, 0x00u));
    TEST_ASSERT(!mock_any_write_with_bits(Fusb302RegControl2, FUSB302_CONTROL2_TOGGLE));
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) <= 100u);

    // Inside UCSI_PPM_TC_ERROR_RECOVERY_MS.
    g_mock_time_ms += 50;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery);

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
    TEST_ASSERT(g_mock_vbus_source_calls >= 1);
    TEST_ASSERT(!g_mock_vbus_source_last);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_cmd_connector_reset_unattached_is_noop(void) {
    // Success, not an error: the OPM asked for the state we are already in.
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
    TEST_ASSERT(ppm->pe_contract.in_place);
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
    // The OPM is told nothing and the query is not repeated.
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
    TEST_ASSERT(ppm->pe_contract.in_place);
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

// Fault sweep: each scenario runs once per I2C transaction in it, that one
// failing; once per discharge off, that one ignored by the switch; and once
// per step, the partner cutting it there, with the product acknowledging the
// sink limits and without. Power stays safe at every step and every tick,
// no due timer spins, and the next partner gets a contract.

typedef enum {
    SweepCutNone,
    SweepCutDetach,
    SweepCutSoftReset,
    SweepCutHardReset,
    // The partner says nothing more: a lost PS_RDY, Accept, GoodCRC.
    SweepCutSilence,
    // VBUS gone and back without a word, then a PS_RDY from before.
    SweepCutVbusBounce,
} SweepCut;

typedef struct {
    unsigned fail_txn; // 1-based; 0 fails none
    unsigned fail_discharge_off; // 1-based; 0 fails none
    SweepCut cut;
    unsigned cut_at;
    bool limits_unacknowledged;
} SweepFaults;

static SweepCut g_sweep_cut = SweepCutNone;
static unsigned g_sweep_cut_at = 0;
static unsigned g_sweep_steps = 0;
static UcsiPpm* g_sweep_ppm = NULL;
static bool g_sweep_limits_acknowledged = true;
// A step left power unsafe.
static bool g_sweep_unsafe = false;

static bool sweep_power_safe(const UcsiPpm* ppm);

static void sweep_unplug(UcsiPpm* ppm) {
    g_mock_vbus_mv = 0u;
    simulate_bc_lvl_changed(ppm, 0u);
    simulate_vbus_changed(ppm, false);
    simulate_comp_changed(ppm, true);
}

static void sweep_vbus_bounce(UcsiPpm* ppm) {
    const uint16_t back_mv = g_mock_vbus_source_last ? g_mock_rail_target_mv : 5000u;
    g_mock_vbus_mv = 0u;
    simulate_vbus_changed(ppm, false);
    g_mock_time_ms += 25;
    ucsi_ppm_tick(ppm);
    g_mock_vbus_mv = back_mv;
    simulate_vbus_changed(ppm, true);
    // A chip with PD off after a detach hears nothing.
    const UcsiPpmConnectorState state = ucsi_ppm_get_connector_state(ppm);
    if(state == UcsiPpmStateAttachedSrc || state == UcsiPpmStateAttachedSnk) {
        simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    }
}

// True once the cut went in: the scenario stops there.
static bool sweep_step(UcsiPpm* ppm) {
    g_sweep_steps++;
    if(!g_sweep_unsafe && !sweep_power_safe(ppm)) {
        g_sweep_unsafe = true;
    }
    if(g_sweep_cut == SweepCutNone || g_sweep_steps != g_sweep_cut_at) {
        return false;
    }
    switch(g_sweep_cut) {
    case SweepCutDetach:
        sweep_unplug(ppm);
        break;
    case SweepCutSoftReset:
        simulate_pd_message(ppm, PD_MSG_TYPE_SOFT_RESET, NULL, 0);
        break;
    case SweepCutHardReset:
        simulate_hard_reset_rx(ppm);
        break;
    case SweepCutVbusBounce:
        sweep_vbus_bounce(ppm);
        break;
    case SweepCutSilence:
    case SweepCutNone:
        break;
    }
    if(!g_sweep_unsafe && !sweep_power_safe(ppm)) {
        g_sweep_unsafe = true;
    }
    return true;
}

// The cut went in inside a part of the scenario that has returned.
static bool sweep_cut_done(void) {
    return g_sweep_cut != SweepCutNone && g_sweep_steps >= g_sweep_cut_at;
}

#define SWEEP_STEP(ppm, action) \
    do {                        \
        action;                 \
        if(sweep_step(ppm)) {   \
            return;             \
        }                       \
    } while(0)

// The product takes every set of sink limits at once, or never says so.
static void sweep_sink_limits(void* ctx, const UcsiPpmSinkLimits* limits) {
    stub_sink_limits(ctx, limits);
    mock_violation(limits->voltage_mv == 0u || mock_mv_within(g_mock_vbus_mv, limits->voltage_mv), "sink limit for a voltage not on the bus");
    if(g_sweep_limits_acknowledged) {
        ucsi_ppm_notify_sink_limits_applied(g_sweep_ppm, limits->seq);
    }
}

static void sweep_src_contract(UcsiPpm* ppm, uint8_t pdo_pos, uint16_t ma) {
    g_mock_vbus_mv = 0u;
    SWEEP_STEP(ppm, simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1));
    g_mock_time_ms += 150;
    SWEEP_STEP(ppm, ucsi_ppm_tick(ppm)); // the first advertisement
    SWEEP_STEP(ppm, simulate_tx_success(ppm));
    const uint32_t rdo = make_request_rdo(pdo_pos, ma);
    SWEEP_STEP(ppm, simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1));
    SWEEP_STEP(ppm, simulate_tx_success(ppm)); // Accept
    g_mock_time_ms += 30;
    SWEEP_STEP(ppm, ucsi_ppm_tick(ppm)); // the supply moves
    ucsi_ppm_notify_power_supply_ready(ppm);
    SWEEP_STEP(ppm, ucsi_ppm_tick(ppm));
    SWEEP_STEP(ppm, simulate_tx_success(ppm)); // PS_RDY
    SWEEP_STEP(ppm, partner_answers_caps_query(ppm, false));
}

// The partner offers its first `offers` PDOs of 5 and 9 V.
static void sweep_snk_contract(UcsiPpm* ppm, uint16_t voltage_mv, uint8_t offers) {
    SWEEP_STEP(ppm, simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SNKON_CC1));
    g_mock_time_ms += 10;
    SWEEP_STEP(ppm, simulate_vbus_changed(ppm, true));
    SWEEP_STEP(ppm, simulate_source_rp(ppm, UCSI_PPM_TC_BC_LVL_SINK_TX_OK));
    g_mock_time_ms += 140;
    SWEEP_STEP(ppm, ucsi_ppm_tick(ppm));
    const uint32_t pdos[2] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(9000, 3000, true, false, true, true),
    };
    SWEEP_STEP(ppm, simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, pdos, offers));
    SWEEP_STEP(ppm, simulate_tx_success(ppm)); // Request
    SWEEP_STEP(ppm, simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0));
    g_mock_vbus_mv = voltage_mv;
    g_mock_time_ms += 20;
    SWEEP_STEP(ppm, simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0));
    SWEEP_STEP(ppm, partner_answers_caps_query(ppm, false));
}

static void sweep_scenario_src_9v(UcsiPpm* ppm) {
    ppm->config.source_caps.pdos[1] = ucsi_ppm_pdo_fixed_source(9000, 2200, true, false, true, true);
    ppm->config.source_caps.count = 2;
    sweep_src_contract(ppm, 2u, 2200u);
}

static bool sweep_check_src_9v(const UcsiPpm* ppm) {
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 9000u);
    return true;
}

static void sweep_scenario_snk_9v(UcsiPpm* ppm) {
    mock_widen_sink_caps(ppm);
    sweep_snk_contract(ppm, 9000u, 2u);
}

static bool sweep_check_snk_9v(const UcsiPpm* ppm) {
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 9000u);
    return true;
}

static void sweep_scenario_pr_swap_to_snk(UcsiPpm* ppm) {
    sweep_src_contract(ppm, 1u, 3000u);
    if(sweep_cut_done()) {
        return;
    }
    SWEEP_STEP(ppm, mock_src_initiate_pr_swap(ppm));
    SWEEP_STEP(ppm, simulate_tx_success(ppm)); // PR_Swap
    SWEEP_STEP(ppm, simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0));
    g_mock_time_ms += 30;
    SWEEP_STEP(ppm, ucsi_ppm_tick(ppm)); // our supply off
    g_mock_vbus_mv = 0u;
    g_mock_time_ms += 10;
    SWEEP_STEP(ppm, ucsi_ppm_tick(ppm)); // Rd
    g_mock_time_ms += 60;
    SWEEP_STEP(ppm, ucsi_ppm_tick(ppm)); // our PS_RDY
    SWEEP_STEP(ppm, simulate_tx_success(ppm));
    SWEEP_STEP(ppm, simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0));
    g_mock_vbus_mv = 5000u;
    SWEEP_STEP(ppm, simulate_vbus_changed(ppm, true));
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    SWEEP_STEP(ppm, simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1));
    SWEEP_STEP(ppm, simulate_tx_success(ppm)); // Request
    SWEEP_STEP(ppm, simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0));
    SWEEP_STEP(ppm, simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0));
}

static bool sweep_check_snk_5v(const UcsiPpm* ppm) {
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 5000u);
    return true;
}

static void sweep_scenario_pr_swap_to_src(UcsiPpm* ppm) {
    sweep_snk_contract(ppm, 5000u, 1u);
    if(sweep_cut_done()) {
        return;
    }
    SWEEP_STEP(ppm, (void)ucsi_ppm_pe_request_pr_swap_to_source(ppm));
    SWEEP_STEP(ppm, simulate_tx_success(ppm)); // PR_Swap
    SWEEP_STEP(ppm, simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0));
    g_mock_vbus_mv = 0u; // the partner's supply is off
    SWEEP_STEP(ppm, simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0));
    Fusb302Status0RegBits s0 = *((const Fusb302Status0RegBits*)&g_mock_regs[Fusb302RegStatus0]);
    s0.vbusok = 1u;
    g_mock_regs[Fusb302RegStatus0] = *(const uint8_t*)&s0;
    g_mock_time_ms += 60;
    SWEEP_STEP(ppm, ucsi_ppm_tick(ppm)); // our PS_RDY
    SWEEP_STEP(ppm, simulate_tx_success(ppm));
    g_mock_time_ms += 160;
    SWEEP_STEP(ppm, ucsi_ppm_tick(ppm)); // the advertisement
    SWEEP_STEP(ppm, simulate_tx_success(ppm));
    const uint32_t rdo = make_request_rdo(1u, 3000u);
    SWEEP_STEP(ppm, simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1));
    SWEEP_STEP(ppm, simulate_tx_success(ppm)); // Accept
    g_mock_time_ms += 30;
    SWEEP_STEP(ppm, ucsi_ppm_tick(ppm));
    ucsi_ppm_notify_power_supply_ready(ppm);
    SWEEP_STEP(ppm, ucsi_ppm_tick(ppm));
    SWEEP_STEP(ppm, simulate_tx_success(ppm)); // PS_RDY
}

static bool sweep_check_src_5v(const UcsiPpm* ppm) {
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 5000u);
    return true;
}

static void sweep_scenario_dr_swap(UcsiPpm* ppm) {
    sweep_snk_contract(ppm, 5000u, 1u);
    if(sweep_cut_done()) {
        return;
    }
    SWEEP_STEP(ppm, simulate_pd_message(ppm, PD_MSG_TYPE_DR_SWAP, NULL, 0));
    SWEEP_STEP(ppm, let_goodcrc_clear(ppm));
    SWEEP_STEP(ppm, simulate_tx_success(ppm)); // Accept
}

static bool sweep_check_dfp(const UcsiPpm* ppm) {
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    TEST_ASSERT(ppm->pe_data_role_is_dfp);
    return true;
}

// A 5 V contract first, then 9 V on new capabilities.
static void sweep_scenario_snk_5_to_9v(UcsiPpm* ppm) {
    mock_widen_sink_caps(ppm);
    sweep_snk_contract(ppm, 5000u, 1u);
    if(sweep_cut_done()) {
        return;
    }
    const uint32_t pdos[2] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(9000, 3000, true, false, true, true),
    };
    SWEEP_STEP(ppm, simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, pdos, 2));
    SWEEP_STEP(ppm, simulate_tx_success(ppm)); // Request
    SWEEP_STEP(ppm, simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0));
    g_mock_vbus_mv = 9000u;
    g_mock_time_ms += 20;
    SWEEP_STEP(ppm, simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0));
}

// At 9 V the OPM swaps 9 V for 8.5 V and the partner takes it; the rail
// takes its time.
static void sweep_scenario_src_9_to_8v5(UcsiPpm* ppm) {
    sweep_scenario_src_9v(ppm);
    if(sweep_cut_done()) {
        return;
    }
    g_mock_psu_rail_delay_ms = 20u;
    const uint32_t pdos[2] = {
        ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true),
        ucsi_ppm_pdo_fixed_source(8500, 2200, true, false, true, true),
    };
    SWEEP_STEP(ppm, send_set_pdos(ppm, true, pdos, 2));
    g_mock_time_ms += 25;
    SWEEP_STEP(ppm, ucsi_ppm_tick(ppm)); // the new list
    SWEEP_STEP(ppm, simulate_tx_success(ppm));
    const uint32_t rdo = make_request_rdo(2u, 2200u);
    SWEEP_STEP(ppm, simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1));
    SWEEP_STEP(ppm, simulate_tx_success(ppm)); // Accept
    g_mock_time_ms += 30;
    SWEEP_STEP(ppm, ucsi_ppm_tick(ppm)); // the supply moves
    ucsi_ppm_notify_power_supply_ready(ppm);
    SWEEP_STEP(ppm, ucsi_ppm_tick(ppm));
    SWEEP_STEP(ppm, simulate_tx_success(ppm)); // PS_RDY
}

static bool sweep_check_src_ready(const UcsiPpm* ppm) {
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    return true;
}

// Our sink list cut below the current we asked for, between the Accept and
// PS_RDY.
static void sweep_scenario_snk_list_cut(UcsiPpm* ppm) {
    sweep_snk_contract(ppm, 5000u, 1u);
    if(sweep_cut_done()) {
        return;
    }
    SWEEP_STEP(ppm, (void)send_set_power_level(ppm, false, 2000u); ack_command_completed(ppm));
    SWEEP_STEP(ppm, simulate_tx_success(ppm)); // Request
    SWEEP_STEP(ppm, simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0));
    const uint32_t cut = ucsi_ppm_pdo_fixed_sink(5000, 1000, true, false, false, true, true);
    SWEEP_STEP(ppm, send_set_pdos(ppm, false, &cut, 1));
    SWEEP_STEP(ppm, simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0));
}

static bool sweep_check_list_cut(const UcsiPpm* ppm) {
    TEST_ASSERT(ppm->pe_contract.voltage_mv == 5000u);
    TEST_ASSERT(g_stub_sink_limit_ma <= 1000u);
    return true;
}

static void sweep_scenario_src_hard_reset(UcsiPpm* ppm) {
    sweep_src_contract(ppm, 1u, 3000u);
    if(sweep_cut_done()) {
        return;
    }
    SWEEP_STEP(ppm, simulate_hard_reset_rx(ppm));
    SWEEP_STEP(ppm, simulate_src_recovery(ppm));
    SWEEP_STEP(ppm, simulate_tx_success(ppm));
    const uint32_t rdo = make_request_rdo(1u, 3000u);
    SWEEP_STEP(ppm, simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1));
    SWEEP_STEP(ppm, simulate_tx_success(ppm)); // Accept
    g_mock_time_ms += 30;
    SWEEP_STEP(ppm, ucsi_ppm_tick(ppm));
    ucsi_ppm_notify_power_supply_ready(ppm);
    SWEEP_STEP(ppm, ucsi_ppm_tick(ppm));
    SWEEP_STEP(ppm, simulate_tx_success(ppm)); // PS_RDY
}

// What has to hold after every step and tick, faults or not.
static bool sweep_power_safe(const UcsiPpm* ppm) {
    mock_rail_follow();
    if(g_mock_violation) {
        FURI_LOG_E(TAG, "FAIL %s: %s", __func__, g_mock_violation);
        return false;
    }
    TEST_ASSERT(g_stub_sink_limit_calls == 0 || g_stub_sink_limit_ma <= mock_snk_budget_ma());
    TEST_ASSERT(!(g_mock_vbus_source_last && g_mock_vbus_discharge_last));
    TEST_ASSERT(g_mock_vbus_source_last == ppm->pwr_source_on);
    if(ppm->pwr_source_on) {
        TEST_ASSERT(ppm->tc_role_is_src);
        const UcsiPpmConnectorState state = ucsi_ppm_get_connector_state(ppm);
        TEST_ASSERT(state == UcsiPpmStateAttachedSrc || state == UcsiPpmStateAttachedSnk);
    }
    return true;
}

// Runs the port on its own timers, with the partner silent.
static bool sweep_settle(UcsiPpm* ppm, uint32_t span_ms) {
    const uint32_t end = g_mock_time_ms + span_ms;
    unsigned due_in_a_row = 0;
    for(unsigned i = 0; i < 2000u; i++) {
        const int32_t left = (int32_t)(end - g_mock_time_ms);
        if(left <= 0) {
            return true;
        }
        const uint32_t next = ucsi_ppm_next_timeout_ms(ppm);
        if(next == 0u) {
            // A due timer the tick does not take is a spin.
            due_in_a_row++;
            TEST_ASSERT(due_in_a_row < 8u);
        } else {
            due_in_a_row = 0;
            g_mock_time_ms += next < (uint32_t)left ? next : (uint32_t)left;
        }
        ucsi_ppm_tick(ppm);
        if(!sweep_power_safe(ppm)) {
            return false;
        }
    }
    FURI_LOG_E(TAG, "FAIL %s: out of ticks", __func__);
    return false;
}

// The roles the chip signs its GoodCRCs with are the ones the port reports.
static bool sweep_header_roles_match(const UcsiPpm* ppm) {
    const UcsiPpmConnectorState state = ucsi_ppm_get_connector_state(ppm);
    if(state != UcsiPpmStateAttachedSrc && state != UcsiPpmStateAttachedSnk) {
        return true;
    }
    const Fusb302Switches1RegBits sw1 = *((const Fusb302Switches1RegBits*)&g_mock_regs[Fusb302RegSwitches1]);
    TEST_ASSERT(sw1.power_role == (ppm->tc_role_is_src ? 1u : 0u));
    TEST_ASSERT(sw1.data_role == (ppm->pe_data_role_is_dfp ? 1u : 0u));
    return true;
}

// The partner goes, nothing more goes out, and the next one gets a contract.
static bool sweep_replug(UcsiPpm* ppm) {
    sweep_unplug(ppm);
    if(!sweep_settle(ppm, 3000u)) {
        return false;
    }
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);
    TEST_ASSERT(!g_mock_vbus_source_last);
    TEST_ASSERT(!g_mock_vbus_discharge_last);
    TEST_ASSERT(g_stub_sink_limit_calls == 0 || g_stub_sink_limit_source == UcsiPpmSinkLimitNone);
    const unsigned fifo_writes = g_sweep_fifo_writes;
    if(!sweep_settle(ppm, 1000u)) {
        return false;
    }
    TEST_ASSERT(g_sweep_fifo_writes == fifo_writes);

    g_test_partner_msg_id = 0;
    g_mock_fifo_len = 0;
    g_mock_fifo_pos = 0;
    g_mock_vbus_mv = 5000u;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SNKON_CC1);
    g_mock_time_ms += 10;
    simulate_vbus_changed(ppm, true);
    g_mock_time_ms += 140;
    ucsi_ppm_tick(ppm);
    drive_sink_contract(ppm, 3000u);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
    return true;
}

typedef struct {
    const char* name;
    void (*run)(UcsiPpm* ppm);
    bool (*check)(const UcsiPpm* ppm);
} SweepScenario;

static const SweepScenario k_sweep_scenarios[] = {
    {"src 9 V", sweep_scenario_src_9v, sweep_check_src_9v},
    {"snk 9 V", sweep_scenario_snk_9v, sweep_check_snk_9v},
    {"PR_Swap to sink", sweep_scenario_pr_swap_to_snk, sweep_check_snk_5v},
    {"PR_Swap to source", sweep_scenario_pr_swap_to_src, sweep_check_src_5v},
    {"src Hard Reset", sweep_scenario_src_hard_reset, sweep_check_src_5v},
    {"DR_Swap", sweep_scenario_dr_swap, sweep_check_dfp},
    {"snk list cut", sweep_scenario_snk_list_cut, sweep_check_list_cut},
    {"snk 5 to 9 V", sweep_scenario_snk_5_to_9v, sweep_check_snk_9v},
    {"src 9 to 8.5 V", sweep_scenario_src_9_to_8v5, sweep_check_src_ready},
};

// One run; `*reached` says whether the fault or the cut fell inside it, so
// the sweep knows where to stop.
static bool sweep_run(const SweepScenario* sc, const SweepFaults* f, bool* reached) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    TEST_ASSERT(ppm != NULL);
    g_sweep_ppm = ppm;
    g_mock_violation = NULL;
    g_stub_sink_limit_calls = 0;
    ppm->config.sink_limits = sweep_sink_limits;
    g_sweep_limits_acknowledged = !f->limits_unacknowledged;
    g_sweep_on = true;
    g_sweep_unsafe = false;
    g_sweep_txns = 0;
    g_sweep_fail_at = f->fail_txn;
    g_sweep_discharge_offs = 0;
    g_sweep_discharge_fail_at = f->fail_discharge_off;
    g_sweep_fifo_writes = 0;
    g_sweep_cut = f->cut;
    g_sweep_cut_at = f->cut_at;
    g_sweep_steps = 0;

    sc->run(ppm);
    // An I2C fault inside the scenario; a discharge one up to the replug.
    g_sweep_fail_at = 0;

    bool ok = !g_sweep_unsafe;
    if(ok && f->fail_txn == 0u && f->fail_discharge_off == 0u && f->cut == SweepCutNone) {
        ok = sc->check(ppm);
    }
    ok = ok && sweep_settle(ppm, 3000u) && sweep_header_roles_match(ppm);
    if(f->fail_txn != 0u) {
        *reached = g_sweep_txns >= f->fail_txn;
    } else if(f->fail_discharge_off != 0u) {
        *reached = g_sweep_discharge_offs >= f->fail_discharge_off;
    } else {
        *reached = g_sweep_steps >= f->cut_at;
    }
    g_sweep_discharge_fail_at = 0;
    ok = ok && sweep_replug(ppm);
    if(!ok) {
        FURI_LOG_E(
            TAG,
            "sweep %s: txn %u, discharge off %u, cut %d at step %u%s",
            sc->name,
            f->fail_txn,
            f->fail_discharge_off,
            (int)f->cut,
            f->cut_at,
            f->limits_unacknowledged ? ", limits unacknowledged" : "");
    }

    g_sweep_on = false;
    g_sweep_cut = SweepCutNone;
    g_sweep_ppm = NULL;
    g_sweep_limits_acknowledged = true;
    ucsi_ppm_free(ppm);
    return ok;
}

static bool test_fault_sweep(void) {
    unsigned failed = 0;
    for(size_t i = 0; i < COUNT_OF(k_sweep_scenarios); i++) {
        const SweepScenario* sc = &k_sweep_scenarios[i];
        bool reached = false;
        const SweepFaults none = {0};
        if(!sweep_run(sc, &none, &reached)) {
            failed++;
        }
        unsigned runs = 1;
        reached = true;
        for(unsigned n = 1; reached; n++, runs++) {
            const SweepFaults f = {.fail_txn = n};
            failed += sweep_run(sc, &f, &reached) ? 0u : 1u;
        }
        reached = true;
        for(unsigned n = 1; reached; n++, runs++) {
            const SweepFaults f = {.fail_discharge_off = n};
            failed += sweep_run(sc, &f, &reached) ? 0u : 1u;
        }
        for(int unacked = 0; unacked <= 1; unacked++) {
            for(int cut = SweepCutDetach; cut <= SweepCutVbusBounce; cut++) {
                reached = true;
                for(unsigned k = 1; reached; k++, runs++) {
                    const SweepFaults f = {.cut = (SweepCut)cut, .cut_at = k, .limits_unacknowledged = unacked != 0};
                    failed += sweep_run(sc, &f, &reached) ? 0u : 1u;
                }
            }
        }
        FURI_LOG_I(TAG, "sweep %s: %u runs", sc->name, runs);
    }
    TEST_ASSERT(failed == 0u);
    return true;
}

static void mock_step(UcsiPpm* ppm, uint32_t ms) {
    g_mock_time_ms += ms;
    (ucsi_ppm_tick)(ppm);
}

// A frame from the partner, served by one bare tick.
static void mock_bare_rx(UcsiPpm* ppm, uint8_t type, const uint32_t* objs, uint8_t count) {
    uint8_t stream[64];
    const uint16_t hdr = make_partner_header_rev(type, count, g_test_partner_msg_id++, UCSI_PPM_SPEC_REV_3_0);
    const size_t n = build_rx_stream(stream, FUSB302_RX_TOKEN_SOP, hdr, objs, count);
    mock_fifo_load(stream, n);
    g_mock_regs[Fusb302RegInterrupt] = 0;
    g_mock_regs[Fusb302RegInterruptA] = 0;
    g_mock_regs[Fusb302RegInterruptB] = 1;
    ucsi_ppm_notify_fusb302_irq(ppm);
    mock_step(ppm, 0u);
}

// The chip's GoodCRC for our last frame, served by one bare tick.
static void mock_bare_tx_ok(UcsiPpm* ppm) {
    g_mock_regs[Fusb302RegInterrupt] = 0;
    g_mock_regs[Fusb302RegInterruptB] = 0;
    g_mock_regs[Fusb302RegInterruptA] = 4;
    ucsi_ppm_notify_fusb302_irq(ppm);
    mock_step(ppm, 0u);
}

// VBUS left over from elsewhere, and COMP raising an edge each time the
// comparator moves between CC (Rd: low) and VBUS (1.5 V: high). The
// switch-on's own edges are no CC event: the discharge path goes on and the
// port attaches once VBUS is gone.
static bool test_tc_src_attach_over_its_own_comp_edges_discharges(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    g_mock_time_ms = 0;
    g_mock_vbus_mv = 1500u;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
    mock_step(ppm, 150u);
    bool prev = false, discharged = false;
    for(unsigned i = 0u; i < 550u && ppm->tc_state == (int)UcsiPpmTcStateAttachWait; i++) {
        mock_txns_reset();
        const bool high = (g_mock_regs[Fusb302RegMeasure] & 0x40u) && g_mock_vbus_mv > 420u;
        if(high != prev) {
            g_mock_time_ms++;
            mock_comp_edge(ppm);
            prev = high;
        } else {
            mock_step(ppm, 1u);
        }
        if(g_mock_vbus_discharge_last) {
            discharged = true;
            g_mock_vbus_mv = 0u;
        }
    }
    TEST_ASSERT(discharged);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachedSrc);
    TEST_ASSERT(g_mock_vbus_source_last);
    ucsi_ppm_free(ppm);
    return true;
}

// The partner leaves while the window is measured, on a worker that comes
// back every 8 ms, so the window's two reads are always too far apart: the
// comparator still goes back to CC, and the port finds the partner gone.
static bool test_cmp_window_on_a_slow_worker_gives_cc_back(void) {
    UcsiPpm* ppm = mock_src_mid_look();
    g_mock_regs[Fusb302RegStatus0] |= 0x20u;
    mock_comp_edge(ppm);
    for(unsigned i = 0u; i < 20u; i++) {
        mock_txns_reset();
        mock_step(ppm, 8u);
    }
    TEST_ASSERT(ppm->tc_state != (int)UcsiPpmTcStateAttachedSrc);
    TEST_ASSERT(!g_mock_vbus_source_last);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) < 0);
    ucsi_ppm_free(ppm);
    return true;
}

// A window measured for 9 V, then a Soft_Reset and a Request for 5 V with
// the rail left at 9 V: the 9 V measurement does not answer for 5 V.
static bool test_pwr_window_of_an_earlier_supply_is_no_ps_rdy(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    ppm->config.source_supply_settle_ms = 50u;
    const uint32_t first = make_request_rdo(2u, 1000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &first, 1);
    let_supply_move(ppm);
    ucsi_ppm_notify_power_supply_ready(ppm);
    mock_step(ppm, 0u);
    mock_step(ppm, 50u);
    TEST_ASSERT(ppm->cmp_running);
    g_mock_psu_rail_lags = true;
    mock_bare_rx(ppm, PD_MSG_TYPE_SOFT_RESET, NULL, 0u);
    g_mock_time_ms++;
    mock_bare_tx_ok(ppm);
    g_mock_time_ms++;
    mock_bare_tx_ok(ppm);
    mock_step(ppm, 9u);
    mock_step(ppm, 9u);
    const uint32_t newer = make_request_rdo(1u, 1000u);
    mock_bare_rx(ppm, PD_MSG_TYPE_REQUEST_DATA, &newer, 1u);
    g_mock_time_ms++;
    mock_bare_tx_ok(ppm);
    for(unsigned i = 0u; i < 3u; i++) {
        mock_step(ppm, 10u);
    }
    mock_txns_reset();
    ucsi_ppm_notify_power_supply_ready(ppm);
    mock_step(ppm, 0u);
    // The old pair's reads 10 ms apart, then two a settle apart.
    for(unsigned i = 0u; i < 5u; i++) {
        mock_step(ppm, 10u);
    }
    mock_step(ppm, 2u);
    TEST_ASSERT(g_mock_psu_last_voltage_mv == 5000u);
    TEST_ASSERT(g_mock_vbus_mv == 9000u);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) < 0);
    ucsi_ppm_free(ppm);
    return true;
}

// Every write refused while the partner leaves, the worker coming back
// every millisecond: the Rp and threshold retries share one budget a settle
// apart, and the port gives up on the partner with our supply off.
static bool test_tc_src_rp_writes_refused_spend_one_budget(void) {
    for(uint32_t period = 1u; period <= 2u; period++) {
        UcsiPpm* ppm = mock_src_ready_rp_1a5();
        simulate_vbus_changed(ppm, true);
        mock_step(ppm, 5u);
        g_mock_write_fail_count = 10000u;
        TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_sink(ppm) == UcsiPpmStatusOk);
        mock_step(ppm, 0u);
        g_mock_regs[Fusb302RegStatus0] |= 0x20u;
        mock_comp_edge(ppm);
        for(uint32_t i = 0u; i < 2000u / period; i++) {
            mock_txns_reset();
            mock_step(ppm, period);
        }
        TEST_ASSERT(ppm->tc_state != (int)UcsiPpmTcStateAttachedSrc);
        TEST_ASSERT(!g_mock_vbus_source_last);
        TEST_ASSERT(10000u - g_mock_write_fail_count < 100u);
        g_mock_write_fail_count = 0u;
        ucsi_ppm_free(ppm);
    }
    return true;
}

// Rp 3 A, where BC_LVL reads an open pin as it reads Rd: the partner leaves
// while the comparator measures VBUS, and only COMP's edge says anything.
// The edge may be VBUS's, so a VBUS at vSafe0V gets CC read again before the
// supply goes on, and the open pin is found.
static bool test_tc_src_attach_comp_edge_off_cc_reads_cc_again(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    ppm->config.source_rp_current = UcsiPpmRpCurrent3A;
    g_mock_time_ms = 0;
    g_mock_vbus_mv = 0u;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
    mock_step(ppm, 150u);
    for(unsigned i = 0u; i < 40u && !(ppm->cmp_running && ppm->cmp_owner == (uint8_t)UcsiPpmCmpOwnerSourceOn); i++) {
        mock_step(ppm, 1u);
    }
    TEST_ASSERT(ppm->cmp_running && ppm->cmp_owner == (uint8_t)UcsiPpmCmpOwnerSourceOn);
    g_mock_regs[Fusb302RegStatus0] |= 0x20u; // COMP above on CC: no Rd
    mock_comp_edge(ppm);
    for(unsigned i = 0u; i < 40u; i++) {
        mock_step(ppm, 1u);
    }
    TEST_ASSERT(g_mock_vbus_source_ons == 0u);
    TEST_ASSERT(ppm->tc_state != (int)UcsiPpmTcStateAttachedSrc);
    ucsi_ppm_free(ppm);
    return true;
}

// The CC watch moved and its read is owed: no measurement starts before it,
// whoever asks and however long since.
static bool test_cmp_measurement_waits_for_the_owed_cc_read(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    mock_step(ppm, 10u);
    TEST_ASSERT(ucsi_ppm_cmp_watching(ppm));
    ucsi_ppm_cmp_moved(ppm);
    g_mock_time_ms += 20u;
    const UcsiPpmCmpRequest req = {.mv = {4200u}, .count = 1u};
    UcsiPpmCmpOutcome out = {0};
    TEST_ASSERT(ucsi_ppm_cmp_measure(ppm, UcsiPpmCmpOwnerWindow, &req, &out) == UcsiPpmCmpPending);
    TEST_ASSERT(!ppm->cmp_running);
    ucsi_ppm_free(ppm);
    return true;
}

// An outcome answers the request it was made for: the same owner asking
// with other thresholds gets a measurement of its own.
static bool test_cmp_outcome_is_for_its_request(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    mock_step(ppm, 10u);
    g_mock_vbus_mv = 5000u;
    const UcsiPpmCmpRequest high = {.mv = {9660u}, .count = 1u};
    const UcsiPpmCmpRequest low = {.mv = {4200u}, .count = 1u};
    UcsiPpmCmpOutcome out = {0};
    TEST_ASSERT(ucsi_ppm_cmp_measure(ppm, UcsiPpmCmpOwnerWindow, &high, &out) == UcsiPpmCmpPending);
    TEST_ASSERT(ppm->cmp_running);
    g_mock_time_ms += 2u;
    (void)ucsi_ppm_cmp_tick(ppm);
    TEST_ASSERT(!ppm->cmp_running && ppm->cmp_done == 1u);
    TEST_ASSERT(ucsi_ppm_cmp_measure(ppm, UcsiPpmCmpOwnerWindow, &low, &out) == UcsiPpmCmpPending);
    ucsi_ppm_free(ppm);
    return true;
}

// A new supply setting drops a window measured for the one before.
static bool test_pwr_source_set_drops_the_window(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    mock_step(ppm, 10u);
    const UcsiPpmCmpRequest req = {.mv = {4620u, 5460u}, .count = 2u};
    UcsiPpmCmpOutcome out = {0};
    TEST_ASSERT(ucsi_ppm_cmp_measure(ppm, UcsiPpmCmpOwnerWindow, &req, &out) == UcsiPpmCmpPending);
    TEST_ASSERT(ppm->cmp_running);
    TEST_ASSERT(ucsi_ppm_pwr_source_set(ppm, 9000u, 2000u) == UcsiPpmStatusOk);
    TEST_ASSERT(ppm->cmp_owner == (uint8_t)UcsiPpmCmpOwnerNone);
    TEST_ASSERT(!ucsi_ppm_cmp_waiting(ppm, UcsiPpmCmpOwnerWindow));
    ucsi_ppm_free(ppm);
    return true;
}

// A write that puts MEASURE back on CC, or HOST_CUR at 3 A, as the tests below
// make it: slower by g_slow_cc_write_ms, or refused.
static UcsiPpmStatus mock_slow_cc_write(void* ctx, uint8_t addr, const uint8_t* data, size_t len) {
    if(g_refuse_host_cur_3a && len == 2u && data[0] == Fusb302RegControl0 && (data[1] & 0x0Cu) == 0x0Cu) {
        return UcsiPpmStatusHalError;
    }
    if(len >= 2u && data[0] == Fusb302RegMeasure && !(data[1] & 0x40u)) {
        g_mock_time_ms += g_slow_cc_write_ms;
    }
    return mock_i2c_write_fn(ctx, addr, data, len);
}

// The write that puts the comparator back on CC takes 2 ms on the bus: its
// settle counts from when it is done, and COMP still on VBUS is no open CC.
static bool test_cmp_settle_counts_from_the_write_done(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    simulate_vbus_changed(ppm, true);
    mock_step(ppm, 10u);
    g_mock_comp_settle_ms = 1u;
    g_slow_cc_write_ms = 2u;
    ppm->config.i2c_write = mock_slow_cc_write;
    const UcsiPpmCmpRequest req = {.mv = {4200u}, .count = 1u};
    UcsiPpmCmpOutcome out = {0};
    TEST_ASSERT(ucsi_ppm_cmp_measure(ppm, UcsiPpmCmpOwnerVbusUp, &req, &out) == UcsiPpmCmpPending);
    for(unsigned i = 0u; i < 4u; i++) {
        mock_step(ppm, 2u);
    }
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachedSrc);
    TEST_ASSERT(g_mock_vbus_source_last);
    g_slow_cc_write_ms = 0u;
    ucsi_ppm_free(ppm);
    return true;
}

// Rp 3 A, where BC_LVL reads an open pin as it reads Rd: the partner leaves
// while the comparator is on VBUS and no edge comes. Our supply does not go
// on, not even until the watch is back.
static bool test_tc_src_attach_cc_open_without_an_edge_gets_none(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    ppm->config.source_rp_current = UcsiPpmRpCurrent3A;
    g_mock_time_ms = 0;
    g_mock_vbus_mv = 0u;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
    g_mock_regs[Fusb302RegStatus0] = 0x03u;
    mock_step(ppm, 150u);
    TEST_ASSERT(ppm->cmp_running && ppm->cmp_owner == (uint8_t)UcsiPpmCmpOwnerSourceOn);
    g_mock_regs[Fusb302RegStatus0] |= 0x20u; // no Rd, and no IRQ for it
    for(unsigned i = 0u; i < 20u; i++) {
        mock_step(ppm, 1u);
    }
    TEST_ASSERT(g_mock_vbus_source_ons == 0u);
    TEST_ASSERT(ppm->tc_state != (int)UcsiPpmTcStateAttachedSrc);
    ucsi_ppm_free(ppm);
    return true;
}

// Rd gone before the debounce ends, COMP raising an edge each time the
// comparator moves between CC (open: high) and VBUS (0 V: low): the port
// goes back to Unattached at the first check, not through Error Recovery.
static bool test_tc_src_attach_with_cc_open_leaves_at_once(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    ppm->config.source_rp_current = UcsiPpmRpCurrent3A;
    g_mock_time_ms = 0;
    g_mock_vbus_mv = 0u;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
    g_mock_regs[Fusb302RegStatus0] = 0x23u;
    g_mock_time_ms = 90u;
    mock_comp_edge(ppm);
    bool prev = true;
    for(unsigned i = 0u; i < 600u && ppm->tc_state == (int)UcsiPpmTcStateAttachWait; i++) {
        mock_txns_reset();
        const bool high = !(g_mock_regs[Fusb302RegMeasure] & 0x40u);
        if(high != prev) {
            g_mock_time_ms++;
            mock_comp_edge(ppm);
            prev = high;
        } else {
            mock_step(ppm, 1u);
        }
    }
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateUnattached);
    TEST_ASSERT(g_mock_time_ms < 200u);
    TEST_ASSERT(g_mock_vbus_source_ons == 0u);
    ucsi_ppm_free(ppm);
    return true;
}

// PR_Swap to source with the HOST_CUR write for Rp refused: our supply does
// not go on behind an Rp the chip does not hold.
static bool test_pe_pr_swap_to_source_without_rp_gets_no_supply(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ppm->config.source_rp_current = UcsiPpmRpCurrent3A;
    TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    g_mock_vbus_mv = 0u;
    ppm->config.i2c_write = mock_slow_cc_write;
    g_refuse_host_cur_3a = true;
    g_mock_vbus_source_ons = 0u;
    g_mock_regs[Fusb302RegControl0] = 0x04u;
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    for(unsigned i = 0u; i < 50u; i++) {
        mock_step(ppm, 2u);
    }
    TEST_ASSERT(g_mock_vbus_source_ons == 0u);
    g_refuse_host_cur_3a = false;
    ucsi_ppm_free(ppm);
    return true;
}

// VBUS read at vSafe0V, then the worker away for 25 ms before CC is read
// again: that reading no longer stands, and VBUS is measured anew before our
// supply goes on.
static bool test_pwr_switch_on_vsafe0v_reading_ages(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    g_mock_time_ms = 0;
    g_mock_vbus_mv = 0u;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
    mock_step(ppm, 150u);
    for(unsigned i = 0u; i < 20u && ppm->pwr_on_phase != (uint8_t)UcsiPpmPwrOnConfirming; i++) {
        mock_step(ppm, 1u);
    }
    TEST_ASSERT(ppm->pwr_on_phase == (uint8_t)UcsiPpmPwrOnConfirming);
    mock_step(ppm, 25u);
    TEST_ASSERT(g_mock_vbus_source_ons == 0u);
    TEST_ASSERT(ppm->pwr_on_phase != (uint8_t)UcsiPpmPwrOnConfirming);
    for(unsigned i = 0u; i < 30u && ppm->tc_state == (int)UcsiPpmTcStateAttachWait; i++) {
        mock_step(ppm, 1u);
    }
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachedSrc);
    TEST_ASSERT(g_mock_vbus_source_ons == 1u);
    ucsi_ppm_free(ppm);
    return true;
}

// The last read of CC before our supply, made by mock_edge_during_cc_read:
// 1 has someone else's 5 V come up (VBUSOK), 2 has Rd go (BC_LVL 0), each
// with its interrupt, as the STATUS0 read on CC is served.
static UcsiPpm* g_edge_port;
static int g_edge_change;
static UcsiPpmStatus mock_edge_during_cc_read(void* ctx, uint8_t addr, uint8_t* data, size_t len) {
    const bool status = g_mock_txn_count != 0u && g_mock_txns[g_mock_txn_count - 1u].data[0] == Fusb302RegStatus0 && len == 1u;
    // On CC with our Rp on.
    if(g_edge_change != 0 && status && !(g_mock_regs[Fusb302RegMeasure] & 0x40u) && (g_mock_regs[Fusb302RegSwitches0] & 0xC0u)) {
        if(g_edge_change == 3) {
            // The line busy for this read alone, no interrupt.
            const uint8_t was = g_mock_regs[Fusb302RegStatus0];
            g_mock_regs[Fusb302RegStatus0] = (uint8_t)(was | 0x40u);
            const UcsiPpmStatus r = mock_i2c_read_fn(ctx, addr, data, len);
            g_mock_regs[Fusb302RegStatus0] = was;
            g_edge_change = 0;
            return r;
        }
        if(g_edge_change == 1) {
            g_mock_vbus_mv = 5000u;
            g_mock_regs[Fusb302RegStatus0] |= 0x80u;
            g_mock_regs[Fusb302RegInterrupt] = 0x80u;
        } else {
            g_mock_regs[Fusb302RegStatus0] = 0u;
            g_mock_regs[Fusb302RegInterrupt] = 0x01u;
        }
        ucsi_ppm_notify_fusb302_irq(g_edge_port);
        g_edge_change = 0;
    }
    return mock_i2c_read_fn(ctx, addr, data, len);
}

// Rp 3 A, VBUS read at vSafe0V; as CC is read again on the watch, someone
// else's VBUS comes up or Rd goes. That read says so, and our supply stays
// off.
static bool test_pwr_switch_on_last_cc_read_is_read_whole(void) {
    for(int change = 1; change <= 2; change++) {
        UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
        ppm->config.source_rp_current = UcsiPpmRpCurrent3A;
        g_mock_time_ms = 0;
        g_mock_vbus_mv = 0u;
        simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
        g_mock_regs[Fusb302RegStatus0] = 0x03u;
        mock_step(ppm, 150u);
        TEST_ASSERT(ppm->cmp_running);
        mock_step(ppm, 2u);
        TEST_ASSERT(g_mock_vbus_source_ons == 0u);
        g_edge_port = ppm;
        g_edge_change = change;
        ppm->config.i2c_read = mock_edge_during_cc_read;
        mock_step(ppm, 2u);
        TEST_ASSERT(g_edge_change == 0);
        TEST_ASSERT(g_mock_vbus_source_ons == 0u);
        ppm->config.i2c_read = mock_i2c_read_fn;
        ucsi_ppm_free(ppm);
    }
    return true;
}

// VBUS read at vSafe0V, the write back to CC taking 4 ms, and VBUS rising
// to 1.5 V with no edge: the 20 ms a reading stands count from the read, not
// from the write after it.
static bool test_pwr_switch_on_vsafe0v_age_counts_from_the_read(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    ppm->config.source_rp_current = UcsiPpmRpCurrent3A;
    g_mock_time_ms = 0;
    g_mock_vbus_mv = 0u;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
    g_mock_regs[Fusb302RegStatus0] = 0x03u;
    mock_step(ppm, 150u);
    TEST_ASSERT(ppm->cmp_running);
    g_slow_cc_write_ms = 4u;
    ppm->config.i2c_write = mock_slow_cc_write;
    mock_step(ppm, 2u);
    TEST_ASSERT(g_mock_vbus_source_ons == 0u);
    g_mock_vbus_mv = 1500u;
    mock_step(ppm, 18u);
    TEST_ASSERT(g_mock_vbus_source_ons == 0u);
    ucsi_ppm_free(ppm);
    return true;
}

// Our supply back after a Hard Reset, Rp 3 A: the partner leaves while VBUS
// is read, with no edge. CC is read again on the watch before the supply
// goes on, and it does not.
static bool test_pe_src_recover_cc_open_without_an_edge_gets_none(void) {
    for(int open = 0; open <= 1; open++) {
        UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
        ppm->config.source_rp_current = UcsiPpmRpCurrent3A;
        g_mock_time_ms = 0;
        g_mock_vbus_mv = 0u;
        simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
        g_mock_regs[Fusb302RegStatus0] = 0x03u;
        mock_step(ppm, 150u);
        mock_step(ppm, 2u);
        mock_step(ppm, 2u);
        simulate_vbus_changed(ppm, true);
        simulate_hard_reset_rx(ppm);
        mock_step(ppm, 30u);
        TEST_ASSERT(!g_mock_vbus_source_last);
        g_mock_vbus_mv = 0u;
        simulate_vbus_changed(ppm, false);
        g_mock_regs[Fusb302RegStatus0] = 0x03u;
        mock_step(ppm, 10u);
        mock_step(ppm, 2u);
        mock_step(ppm, 2u);
        TEST_ASSERT(ppm->pe_src_recover_drained);
        mock_step(ppm, 760u);
        TEST_ASSERT(ppm->cmp_running);
        g_mock_vbus_source_ons = 0u;
        if(open) {
            g_mock_regs[Fusb302RegStatus0] |= 0x20u;
        }
        for(unsigned i = 0u; i < 10u; i++) {
            mock_step(ppm, 1u);
        }
        TEST_ASSERT(g_mock_vbus_source_ons == (open ? 0u : 1u));
        ucsi_ppm_free(ppm);
    }
    return true;
}

// The last CC read before our supply finds the line busy: BC_LVL means
// nothing then, the supply waits, and goes on after a quiet read.
static bool test_pwr_switch_on_busy_line_reads_again(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    ppm->config.source_rp_current = UcsiPpmRpCurrent3A;
    g_mock_time_ms = 0;
    g_mock_vbus_mv = 0u;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
    g_mock_regs[Fusb302RegStatus0] = 0x03u;
    mock_step(ppm, 150u);
    mock_step(ppm, 2u);
    g_edge_port = ppm;
    g_edge_change = 3;
    ppm->config.i2c_read = mock_edge_during_cc_read;
    mock_step(ppm, 2u);
    TEST_ASSERT(g_edge_change == 0);
    TEST_ASSERT(g_mock_vbus_source_ons == 0u);
    ppm->config.i2c_read = mock_i2c_read_fn;
    for(unsigned i = 0u; i < 40u && g_mock_vbus_source_ons == 0u; i++) {
        mock_step(ppm, 1u);
    }
    TEST_ASSERT(g_mock_vbus_source_ons == 1u);
    ucsi_ppm_free(ppm);
    return true;
}

// Our supply back after a Hard Reset waits for CC read again: the policy
// engine's deadline does not fall to zero meanwhile.
static bool test_pe_src_recover_waits_for_the_cc_read_asleep(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    g_mock_time_ms = 0;
    g_mock_vbus_mv = 0u;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
    mock_step(ppm, 150u);
    mock_step(ppm, 2u);
    mock_step(ppm, 2u);
    simulate_vbus_changed(ppm, true);
    simulate_hard_reset_rx(ppm);
    mock_step(ppm, 30u);
    g_mock_vbus_mv = 0u;
    simulate_vbus_changed(ppm, false);
    mock_step(ppm, 10u);
    mock_step(ppm, 2u);
    mock_step(ppm, 2u);
    TEST_ASSERT(ppm->pe_src_recover_drained);
    mock_step(ppm, 760u);
    for(unsigned i = 0u; i < 10u && ppm->pwr_on_phase != (uint8_t)UcsiPpmPwrOnConfirming; i++) {
        mock_step(ppm, 1u);
    }
    TEST_ASSERT(ppm->pwr_on_phase == (uint8_t)UcsiPpmPwrOnConfirming);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) != 0u);
    ucsi_ppm_free(ppm);
    return true;
}

// Our supply back after a Hard Reset, and the VBUS-OK edge of the drain
// never served: the last CC read before the supply says VBUS-OK is low, the
// switch-on starts over once, and the supply comes back.
static bool test_pe_src_recover_lost_vbus_edge_costs_one_start_over(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    g_mock_time_ms = 0;
    g_mock_vbus_mv = 0u;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
    g_mock_regs[Fusb302RegStatus0] = 0x03u;
    mock_step(ppm, 150u);
    mock_step(ppm, 2u);
    mock_step(ppm, 2u);
    simulate_vbus_changed(ppm, true);
    simulate_hard_reset_rx(ppm);
    mock_step(ppm, 30u);
    g_mock_vbus_mv = 0u;
    g_mock_regs[Fusb302RegStatus0] = 0x03u; // VBUS-OK low, its edge lost
    mock_step(ppm, 10u);
    mock_step(ppm, 2u);
    mock_step(ppm, 2u);
    TEST_ASSERT(ppm->pe_src_recover_drained);
    mock_step(ppm, 760u);
    g_mock_vbus_source_ons = 0u;
    for(unsigned i = 0u; i < 40u && g_mock_vbus_source_ons == 0u; i++) {
        mock_step(ppm, 1u);
    }
    TEST_ASSERT(g_mock_vbus_source_ons == 1u);
    ucsi_ppm_free(ppm);
    return true;
}

// Rp 3 A, our supply off after a Hard Reset and VBUS drained (the VBUS-OK
// fall served or, with `lost_fall`, never), tSrcRecover over: the
// switch-on's look at VBUS under way.
static UcsiPpm* mock_src_recover_checking(bool lost_fall) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    ppm->config.source_rp_current = UcsiPpmRpCurrent3A;
    g_mock_time_ms = 0;
    g_mock_vbus_mv = 0u;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
    g_mock_regs[Fusb302RegStatus0] = 0x03u;
    mock_step(ppm, 150u);
    mock_step(ppm, 2u);
    mock_step(ppm, 2u);
    simulate_vbus_changed(ppm, true);
    simulate_hard_reset_rx(ppm);
    mock_step(ppm, 30u);
    g_mock_vbus_mv = 0u;
    if(!lost_fall) {
        simulate_vbus_changed(ppm, false);
    }
    g_mock_regs[Fusb302RegStatus0] = 0x03u;
    mock_step(ppm, 10u);
    mock_step(ppm, 2u);
    mock_step(ppm, 2u);
    mock_step(ppm, 760u);
    g_mock_vbus_source_ons = 0u;
    return ppm;
}

// Someone else's 5 V comes up as CC is read the last time before our supply
// after a Hard Reset: the VBUS-OK that read says forbids the supply, whatever
// edges were heard before.
static bool test_pe_src_recover_vbus_ok_at_the_last_read_gets_none(void) {
    for(int lost = 0; lost <= 1; lost++) {
        UcsiPpm* ppm = mock_src_recover_checking(lost != 0);
        TEST_ASSERT(ppm->pe_src_recover_drained);
        TEST_ASSERT(ppm->cmp_running);
        mock_step(ppm, 2u);
        g_edge_port = ppm;
        g_edge_change = 1;
        ppm->config.i2c_read = mock_edge_during_cc_read;
        for(unsigned i = 0u; i < 10u && g_edge_change != 0; i++) {
            mock_step(ppm, 1u);
        }
        TEST_ASSERT(g_edge_change == 0);
        TEST_ASSERT(g_mock_vbus_source_ons == 0u);
        ppm->config.i2c_read = mock_i2c_read_fn;
        ucsi_ppm_free(ppm);
    }
    return true;
}

// Rd goes (BC_LVL 0, COMP low) as CC is read the last time before our supply
// after a Hard Reset: the same Rd rule as at attach keeps the supply off.
static bool test_pe_src_recover_rd_gone_at_the_last_read_gets_none(void) {
    UcsiPpm* ppm = mock_src_recover_checking(false);
    mock_step(ppm, 2u);
    g_edge_port = ppm;
    g_edge_change = 2;
    ppm->config.i2c_read = mock_edge_during_cc_read;
    for(unsigned i = 0u; i < 10u && g_edge_change != 0; i++) {
        mock_step(ppm, 1u);
    }
    TEST_ASSERT(g_edge_change == 0);
    TEST_ASSERT(g_mock_vbus_source_ons == 0u);
    ppm->config.i2c_read = mock_i2c_read_fn;
    ucsi_ppm_free(ppm);
    return true;
}

// A switch-on after a Hard Reset that has to start over (VBUS-OK edge lost,
// the line busy, the vSafe0V reading too old) is woken by its own deadline:
// time moved by ucsi_ppm_next_timeout_ms alone brings the supply back.
static bool test_pe_src_recover_start_over_is_woken_by_the_timer(void) {
    for(int mode = 0; mode < 3; mode++) {
        UcsiPpm* ppm = mock_src_recover_checking(mode == 0);
        mock_step(ppm, 2u);
        if(mode == 1) {
            g_mock_regs[Fusb302RegStatus0] |= 0x40u;
        }
        mock_step(ppm, mode == 2 ? 21u : 2u);
        TEST_ASSERT(g_mock_vbus_source_ons == 0u || mode == 0);
        g_mock_regs[Fusb302RegStatus0] = 0x03u;
        unsigned zeros = 0u;
        for(unsigned i = 0u; i < 40u && g_mock_vbus_source_ons == 0u; i++) {
            const uint32_t dt = ucsi_ppm_next_timeout_ms(ppm);
            TEST_ASSERT(dt <= 1000u);
            zeros = dt == 0u ? zeros + 1u : 0u;
            TEST_ASSERT(zeros < 5u);
            mock_step(ppm, dt);
        }
        TEST_ASSERT(g_mock_vbus_source_ons == 1u);
        ucsi_ppm_free(ppm);
    }
    return true;
}

// A line busy for good after a Hard Reset: the switch-on's start-overs share
// one deadline, past which the port goes to Error Recovery, supply off.
static bool test_pe_src_recover_busy_line_gives_up_in_time(void) {
    UcsiPpm* ppm = mock_src_recover_checking(false);
    g_mock_regs[Fusb302RegStatus0] |= 0x40u;
    for(unsigned i = 0u; i < 400u && ppm->pe_state == (int)UcsiPpmPeSrcRecover; i++) {
        mock_txns_reset();
        mock_step(ppm, 1u);
    }
    TEST_ASSERT(ppm->pe_state != (int)UcsiPpmPeSrcRecover);
    TEST_ASSERT(g_mock_vbus_source_ons == 0u);
    TEST_ASSERT(!g_mock_vbus_source_last);
    ucsi_ppm_free(ppm);
    return true;
}

// The first CC read of a source attach finds the line busy (BC_LVL 0): it
// means nothing, the port stays in AttachWait, and attaches once a quiet read
// shows Rd.
static bool test_tc_src_attach_busy_first_read_waits(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    ppm->config.source_rp_current = UcsiPpmRpCurrent3A;
    g_mock_time_ms = 0;
    g_mock_vbus_mv = 0u;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
    g_mock_regs[Fusb302RegStatus0] = 0x40u;
    mock_step(ppm, 150u);
    g_mock_regs[Fusb302RegStatus0] = 0x03u;
    mock_step(ppm, 2u);
    mock_step(ppm, 2u);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachWait || ppm->tc_state == (int)UcsiPpmTcStateAttachedSrc);
    for(unsigned i = 0u; i < 40u && g_mock_vbus_source_ons == 0u; i++) {
        mock_step(ppm, 1u);
    }
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachedSrc);
    TEST_ASSERT(g_mock_vbus_source_ons == 1u);
    ucsi_ppm_free(ppm);
    return true;
}

// A Hard Reset's switch-on woken late, after tSrcRecover's maximum, with
// everything in order by then: too late, the port goes to Error Recovery
// with no supply.
static bool test_pe_src_recover_late_wake_past_the_max_gets_none(void) {
    UcsiPpm* ppm = mock_src_recover_checking(false);
    const uint32_t drained_at = ppm->pe_timer_start_ms;
    g_mock_regs[Fusb302RegStatus0] = 0x43u;
    while((uint32_t)(g_mock_time_ms - drained_at) < 980u) {
        mock_txns_reset();
        mock_step(ppm, 1u);
    }
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcRecover);
    g_mock_regs[Fusb302RegStatus0] = 0x03u;
    while(ppm->pwr_on_phase != (uint8_t)UcsiPpmPwrOnConfirming && (uint32_t)(g_mock_time_ms - drained_at) < 999u) {
        mock_step(ppm, 1u);
    }
    TEST_ASSERT(ppm->pwr_on_phase == (uint8_t)UcsiPpmPwrOnConfirming);
    TEST_ASSERT(g_mock_vbus_source_ons == 0u);
    g_mock_time_ms = drained_at + 1001u;
    mock_step(ppm, 0u);
    TEST_ASSERT(g_mock_vbus_source_ons == 0u);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery);
    ucsi_ppm_free(ppm);
    return true;
}

// A Hard Reset's switch-on starts over after a busy last read; its first
// CC read then shows no Rd, the next one Rd again: the first is enough to
// keep the supply off.
static bool test_pe_src_recover_requires_rd_at_first_sample(void) {
    UcsiPpm* ppm = mock_src_recover_checking(false);
    mock_step(ppm, 2u);
    g_mock_regs[Fusb302RegStatus0] = 0x43u;
    mock_step(ppm, 2u);
    g_mock_regs[Fusb302RegStatus0] = 0u;
    mock_step(ppm, 8u);
    TEST_ASSERT(ppm->cmp_running);
    g_mock_regs[Fusb302RegStatus0] = 0x03u;
    mock_step(ppm, 2u);
    mock_step(ppm, 2u);
    TEST_ASSERT(g_mock_vbus_source_ons == 0u);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery);
    ucsi_ppm_free(ppm);
    return true;
}

// Someone else's 5 V comes up while a PR_Swap puts our Rp on (the
// SWITCHES0 write), after VBUS was read at vSafe0V.
static UcsiPpm* g_rise_port;
static bool g_rise_on_rp;
static unsigned g_rp_writes;
static UcsiPpmStatus mock_rise_on_rp_write(void* ctx, uint8_t addr, const uint8_t* data, size_t len) {
    if(len == 2u && data[0] == Fusb302RegSwitches0 && (data[1] & 0xC0u)) {
        g_rp_writes++;
    }
    if(g_rise_on_rp && len == 2u && data[0] == Fusb302RegSwitches0 && (data[1] & 0xC0u)) {
        g_rise_on_rp = false;
        g_mock_vbus_mv = 5000u;
        g_mock_regs[Fusb302RegStatus0] |= 0x80u;
        g_mock_regs[Fusb302RegInterrupt] = 0x80u;
        ucsi_ppm_notify_fusb302_irq(g_rise_port);
    }
    return mock_i2c_write_fn(ctx, addr, data, len);
}

// PR_Swap to source, Rp 3 A: the partner's PS_RDY in, VBUS read at vSafe0V,
// our Rp on, CC awaited on the watch.
static UcsiPpm* mock_pr_swap_at_confirmation(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ppm->config.source_rp_current = UcsiPpmRpCurrent3A;
    (void)ucsi_ppm_pe_request_pr_swap_to_source(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    g_mock_vbus_mv = 0u;
    g_mock_regs[Fusb302RegStatus0] = 3u;
    g_mock_vbus_source_ons = 0u;
    mock_bare_rx(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0u);
    mock_step(ppm, 2u);
    return ppm;
}

// A line busy for good after our Rp went on: the checks share one limit
// from the PS_RDY, then Error Recovery, no supply.
static bool test_pe_pr_swap_busy_confirmation_has_one_limit(void) {
    UcsiPpm* ppm = mock_pr_swap_at_confirmation();
    TEST_ASSERT(ppm->pwr_on_phase == (uint8_t)UcsiPpmPwrOnConfirming);
    g_mock_regs[Fusb302RegStatus0] = 0x43u;
    for(unsigned i = 3u; i <= 170u; i++) {
        mock_txns_reset();
        mock_step(ppm, 1u);
    }
    TEST_ASSERT(g_mock_vbus_source_ons == 0u);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery);
    ucsi_ppm_free(ppm);
    return true;
}

// A line busy until near the limit, then quiet: past the poll period the
// wakeup is the CC read's, not an immediate one, and the supply goes on.
static bool test_pe_pr_swap_late_confirmation_waits_for_cc(void) {
    UcsiPpm* ppm = mock_pr_swap_at_confirmation();
    g_mock_regs[Fusb302RegStatus0] = 0x43u;
    for(unsigned i = 3u; i <= 145u; i++) {
        mock_txns_reset();
        mock_step(ppm, 1u);
    }
    g_mock_regs[Fusb302RegStatus0] = 3u;
    mock_step(ppm, 5u);
    mock_step(ppm, 2u);
    TEST_ASSERT(ppm->pwr_on_phase == (uint8_t)UcsiPpmPwrOnConfirming);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) == 2u);
    mock_step(ppm, 2u);
    TEST_ASSERT(g_mock_vbus_source_ons == 1u);
    ucsi_ppm_free(ppm);
    return true;
}

// A second PS_RDY while CC is checked is unexpected (Error Recovery, no
// supply); a retransmission of the first is the protocol layer's.
static bool test_pe_pr_swap_second_ps_rdy_is_error_recovery(void) {
    for(unsigned duplicate = 0u; duplicate <= 1u; duplicate++) {
        UcsiPpm* ppm = mock_pr_swap_at_confirmation();
        if(duplicate) {
            g_test_partner_msg_id = (uint8_t)((g_test_partner_msg_id + 7u) & 7u);
        }
        mock_bare_rx(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0u);
        mock_step(ppm, 2u);
        TEST_ASSERT(g_mock_vbus_source_ons == duplicate);
        TEST_ASSERT((ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery) == !duplicate);
        ucsi_ppm_free(ppm);
    }
    return true;
}

// PR_Swap to source: VBUS up at the last CC read, no interrupt, then down
// again. Our Rp stays on from the first pass, not put on again, and the
// next pass checks Rd at its first read.
static bool test_pe_pr_swap_vbus_present_keeps_rp(void) {
    for(unsigned missing = 0u; missing < 2u; missing++) {
        UcsiPpm* ppm = mock_snk_ready();
        ppm->config.source_rp_current = UcsiPpmRpCurrent3A;
        TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
        simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
        g_mock_vbus_mv = 0u;
        g_mock_regs[Fusb302RegStatus0] = 3u;
        g_rp_writes = 0u;
        g_rise_on_rp = false;
        g_mock_vbus_source_ons = 0u;
        ppm->config.i2c_write = mock_rise_on_rp_write;
        mock_bare_rx(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0u);
        mock_step(ppm, 2u);
        g_mock_vbus_mv = 5000u;
        mock_step(ppm, 2u);
        TEST_ASSERT(g_mock_vbus_source_ons == 0u);
        g_mock_vbus_mv = 0u;
        g_mock_regs[Fusb302RegStatus0] = missing ? 0u : 3u;
        mock_step(ppm, 8u);
        g_mock_regs[Fusb302RegStatus0] = 3u;
        mock_step(ppm, 2u);
        mock_step(ppm, 2u);
        TEST_ASSERT(g_rp_writes == 1u);
        TEST_ASSERT(g_mock_vbus_source_ons == (missing ? 0u : 1u));
        ucsi_ppm_free(ppm);
    }
    return true;
}

// PR_Swap to source: the bus is checked again once our Rp is on, and VBUS
// up by then keeps our supply off; with the bus quiet it goes on. A busy
// read on the way, or VBUS that comes and goes, costs a start-over, due at
// once, not a second Rp.
static bool test_pe_pr_swap_to_source_vbus_up_at_rp_gets_no_supply(void) {
    for(int rise = 0; rise <= 3; rise++) {
        UcsiPpm* ppm = mock_snk_ready();
        ppm->config.source_rp_current = UcsiPpmRpCurrent3A;
        TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
        simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
        g_mock_vbus_mv = 0u;
        g_mock_regs[Fusb302RegStatus0] = 0x03u;
        g_rise_port = ppm;
        g_rise_on_rp = rise == 1 || rise == 3;
        g_rp_writes = 0u;
        g_mock_vbus_source_ons = 0u;
        ppm->config.i2c_write = mock_rise_on_rp_write;
        if(rise == 2) {
            g_edge_port = ppm;
            g_edge_change = 3;
            ppm->config.i2c_read = mock_edge_during_cc_read;
        }
        simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
        if(rise == 2) {
            TEST_ASSERT(ppm->pwr_on_phase == (uint8_t)UcsiPpmPwrOnAgain);
            TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) == 0u);
        }
        if(rise == 3) {
            mock_step(ppm, 12u);
            TEST_ASSERT(g_mock_vbus_source_ons == 0u);
            g_mock_vbus_mv = 0u;
            g_mock_regs[Fusb302RegStatus0] &= (uint8_t)~0x80u;
            g_mock_regs[Fusb302RegInterrupt] = 0x80u;
            ucsi_ppm_notify_fusb302_irq(ppm);
        }
        for(unsigned i = 0u; i < 40u && g_mock_vbus_source_ons == 0u && ppm->tc_state != (int)UcsiPpmTcStateErrorRecovery; i++) {
            mock_step(ppm, 1u);
        }
        TEST_ASSERT(!g_rise_on_rp);
        TEST_ASSERT(g_edge_change == 0);
        TEST_ASSERT(g_mock_vbus_source_ons == (rise == 1 ? 0u : 1u));
        TEST_ASSERT(g_rp_writes == 1u);
        g_edge_change = 0;
        ppm->config.i2c_read = mock_i2c_read_fn;
        ppm->config.i2c_write = mock_i2c_write_fn;
        ucsi_ppm_free(ppm);
    }
    return true;
}

// A source attach whose last CC read finds the line busy is asked again at
// once: Type-C's 10 ms poll does not hold it.
static bool test_tc_src_attach_again_is_due_at_once(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    ppm->config.source_rp_current = UcsiPpmRpCurrent3A;
    g_mock_time_ms = 0;
    g_mock_vbus_mv = 0u;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
    g_mock_regs[Fusb302RegStatus0] = 0x03u;
    mock_step(ppm, 150u);
    mock_step(ppm, 2u);
    g_mock_regs[Fusb302RegStatus0] = 0x43u;
    mock_step(ppm, 2u);
    TEST_ASSERT(g_mock_vbus_source_ons == 0u);
    TEST_ASSERT(ppm->pwr_on_phase == (uint8_t)UcsiPpmPwrOnAgain);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) == 0u);
    ucsi_ppm_free(ppm);
    return true;
}

// A vSafe0V reading exactly 20 ms old still stands: the deadline for it is
// the next millisecond, not now, however often asked.
static bool test_pwr_vsafe0v_reading_at_its_last_millisecond_is_no_zero_timeout(void) {
    UcsiPpm* ppm = mock_src_recover_checking(false);
    mock_step(ppm, 2u);
    TEST_ASSERT(ppm->pwr_on_phase == (uint8_t)UcsiPpmPwrOnConfirming);
    g_mock_read_fail_reg = Fusb302RegStatus0;
    g_mock_read_fail_count = 1u;
    g_mock_time_ms = ppm->pwr_on_vbus_ok_at_ms + 20u;
    mock_step(ppm, 0u);
    for(unsigned i = 0u; i < 10u; i++) {
        TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) != 0u);
        mock_step(ppm, 0u);
    }
    ucsi_ppm_free(ppm);
    return true;
}

#define MOCK_ADC_ROUND_MS 35u

// A source attach, Rp 3 A, the product reading VBUS (`adc`; `held_mv` >= 0:
// it lags by a round, answering that first; `adc_fails` reads fail first),
// with `vbus_mv` on the bus our discharge cannot take lower (a light sink fed
// from somewhere at that level): up to 40 ticks of 10 ms.
static UcsiPpm* mock_src_attach_at(uint16_t vbus_mv, bool adc, int32_t held_mv, unsigned adc_fails) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    ppm->config.source_rp_current = UcsiPpmRpCurrent3A;
    g_mock_time_ms = 0;
    if(adc) {
        ppm->config.vbus_read_mv = mock_vbus_read_mv;
    }
    if(adc && held_mv >= 0) {
        mock_adc_lag(ppm, MOCK_ADC_ROUND_MS, (uint16_t)held_mv);
        // Its last round began just before the switch-on's first look.
        g_mock_adc_at_ms = 145u;
    }
    g_mock_adc_fails = adc_fails;
    g_mock_vbus_mv = vbus_mv;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
    g_mock_regs[Fusb302RegStatus0] = 0x03u;
    mock_step(ppm, 150u);
    for(unsigned i = 0u; i < 40u && g_mock_vbus_source_ons == 0u; i++) {
        mock_txns_reset();
        mock_step(ppm, 10u);
    }
    return ppm;
}

// vSafe0V is up to 0.8 V (PD R3.2 Table 7.24). With the product's VBUS
// reading, 0.6 V is that and our supply goes on; the comparator alone, its
// step under 0.8 V at 0.42 V, cannot tell.
static bool test_pwr_vsafe0v_by_the_reading_takes_0v6(void) {
    UcsiPpm* ppm = mock_src_attach_at(600u, true, -1, 0u);
    TEST_ASSERT(g_mock_vbus_source_ons == 1u);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachedSrc);
    ucsi_ppm_free(ppm);
    ppm = mock_src_attach_at(600u, false, -1, 0u);
    TEST_ASSERT(g_mock_vbus_source_ons == 0u);
    ucsi_ppm_free(ppm);
    return true;
}

// 0.81 V or 1.7 V read is not vSafe0V: no supply.
static bool test_pwr_vsafe0v_by_the_reading_refuses_above_0v8(void) {
    static const uint16_t levels[] = {810u, 1700u};
    for(unsigned i = 0u; i < 2u; i++) {
        UcsiPpm* ppm = mock_src_attach_at(levels[i], true, -1, 0u);
        TEST_ASSERT(g_mock_vbus_source_ons == 0u);
        ucsi_ppm_free(ppm);
    }
    return true;
}

// The reading lags by up to a round: one still at 0.6 V while the bus sits
// at 0.81 V, under the comparator's 0.84 V step, gives no supply; 1.7 V
// still held while the bus is at 0.6 V gives it once a new round says so.
// Nor does a reading that fails.
static bool test_pwr_vsafe0v_reading_stale_or_failed_gets_none(void) {
    UcsiPpm* ppm = mock_src_attach_at(810u, true, 600, 0u);
    TEST_ASSERT(g_mock_vbus_source_ons == 0u);
    ucsi_ppm_free(ppm);
    ppm = mock_src_attach_at(600u, true, 1700, 0u);
    TEST_ASSERT(g_mock_vbus_source_ons == 1u);
    TEST_ASSERT(g_mock_vbus_source_at_ms - 150u >= MOCK_ADC_ROUND_MS);
    ucsi_ppm_free(ppm);
    ppm = mock_src_attach_at(0u, true, -1, 1000u);
    TEST_ASSERT(g_mock_vbus_source_ons == 0u);
    ucsi_ppm_free(ppm);
    return true;
}

// After a Hard Reset the drain and the switch-on take the same vSafe0V: a
// bus held at 0.6 V gets the supply back, one held at 0.81 V is not drained,
// even while a lagging reading still says 0.6 V; a lagging one that says
// 0.6 V with the bus there drains it a round later.
static bool test_pe_src_recover_takes_0v6_by_the_reading(void) {
    for(int variant = 0; variant < 4; variant++) {
        const bool held = variant == 1 || variant == 2;
        const bool lag = variant >= 2;
        UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
        ppm->config.source_rp_current = UcsiPpmRpCurrent3A;
        ppm->config.vbus_read_mv = mock_vbus_read_mv;
        g_mock_time_ms = 0;
        g_mock_vbus_mv = 0u;
        simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
        g_mock_regs[Fusb302RegStatus0] = 0x03u;
        mock_step(ppm, 150u);
        for(unsigned i = 0u; i < 10u && g_mock_vbus_source_ons == 0u; i++) {
            mock_step(ppm, 2u);
        }
        TEST_ASSERT(g_mock_vbus_source_ons == 1u);
        simulate_vbus_changed(ppm, true);
        simulate_hard_reset_rx(ppm);
        mock_step(ppm, 30u);
        TEST_ASSERT(!g_mock_vbus_source_last);
        g_mock_vbus_mv = held ? 810u : 600u;
        if(lag) {
            // Its last round, from just before the bus came back to 0.81 V.
            mock_adc_lag(ppm, MOCK_ADC_ROUND_MS, 600u);
        }
        simulate_vbus_changed(ppm, false);
        g_mock_regs[Fusb302RegStatus0] = 0x03u;
        for(unsigned i = 0u; i < 40u && !ppm->pe_src_recover_drained; i++) {
            mock_step(ppm, 2u);
        }
        TEST_ASSERT(ppm->pe_src_recover_drained == !held);
        if(held) {
            ucsi_ppm_free(ppm);
            continue;
        }
        mock_step(ppm, 760u);
        g_mock_vbus_source_ons = 0u;
        for(unsigned i = 0u; i < 40u && g_mock_vbus_source_ons == 0u; i++) {
            mock_step(ppm, 2u);
        }
        TEST_ASSERT(g_mock_vbus_source_ons == 1u);
        ucsi_ppm_free(ppm);
    }
    return true;
}

// A light sink that leaks 1.7 V onto the open VBUS, 0.6 V under our
// discharge: after a Hard Reset the discharge stays on through tSrcRecover
// and goes off only as our supply goes on, so the bus is still at vSafe0V
// then and the supply comes back with no Error Recovery.
static bool test_pe_src_recover_keeps_the_discharge_for_a_leak(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    ppm->config.source_rp_current = UcsiPpmRpCurrent3A;
    ppm->config.vbus_read_mv = mock_vbus_read_mv;
    g_mock_time_ms = 0;
    g_mock_vbus_leak_mv = 1700u;
    g_mock_vbus_mv = 1700u;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
    g_mock_regs[Fusb302RegStatus0] = 0x03u;
    mock_step(ppm, 150u);
    for(unsigned i = 0u; i < 40u && g_mock_vbus_source_ons == 0u; i++) {
        mock_txns_reset();
        mock_step(ppm, 10u);
    }
    TEST_ASSERT(g_mock_vbus_source_ons == 1u);
    simulate_vbus_changed(ppm, true);
    simulate_hard_reset_rx(ppm);
    mock_step(ppm, 30u);
    TEST_ASSERT(!g_mock_vbus_source_last);
    TEST_ASSERT(g_mock_vbus_discharge_last);
    simulate_vbus_changed(ppm, false);
    for(unsigned i = 0u; i < 40u && !ppm->pe_src_recover_drained; i++) {
        mock_step(ppm, 2u);
    }
    TEST_ASSERT(ppm->pe_src_recover_drained);
    g_mock_vbus_source_ons = 0u;
    for(unsigned i = 0u; i < 100u && g_mock_vbus_source_ons == 0u && ppm->tc_state != (int)UcsiPpmTcStateErrorRecovery; i++) {
        mock_txns_reset();
        mock_step(ppm, 10u);
    }
    TEST_ASSERT(ppm->tc_state != (int)UcsiPpmTcStateErrorRecovery);
    TEST_ASSERT(g_mock_vbus_source_ons == 1u);
    TEST_ASSERT(!g_mock_vbus_discharge_last);
    ucsi_ppm_free(ppm);
    return true;
}

// PR_Swap to source: the partner's VBUS, 2 V after its PS_RDY, drops to
// 0.6 V at once or 140 ms on, the reading holding 2 V for a round from
// then. Woken only by the port's own deadlines, our supply goes on once a
// new round says 0.6 V: the swap's limit makes room for the reading's age.
static bool test_pe_pr_swap_to_source_waits_out_a_lagging_reading(void) {
    static const uint32_t drops[] = {0u, 140u};
    for(unsigned k = 0u; k < 2u; k++) {
        UcsiPpm* ppm = mock_snk_ready();
        ppm->config.source_rp_current = UcsiPpmRpCurrent3A;
        TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
        simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
        mock_adc_lag(ppm, MOCK_ADC_ROUND_MS, 2000u);
        g_mock_vbus_mv = 2000u;
        g_mock_regs[Fusb302RegStatus0] = 0x03u;
        g_mock_vbus_source_ons = 0u;
        const uint32_t ps_rdy_at = g_mock_time_ms;
        const uint32_t drop_at = ps_rdy_at + drops[k];
        bool dropped = false;
        simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
        for(unsigned i = 0u; i < 400u && g_mock_vbus_source_ons == 0u && ppm->tc_state != (int)UcsiPpmTcStateErrorRecovery; i++) {
            if(!dropped && g_mock_time_ms >= drop_at) {
                dropped = true;
                g_mock_vbus_mv = 600u;
                mock_adc_lag(ppm, MOCK_ADC_ROUND_MS, 2000u);
            }
            uint32_t dt = ucsi_ppm_next_timeout_ms(ppm);
            if(!dropped && dt > drop_at - g_mock_time_ms) {
                dt = drop_at - g_mock_time_ms;
            }
            mock_step(ppm, dt > 1000u ? 1000u : dt);
        }
        TEST_ASSERT(ppm->tc_state != (int)UcsiPpmTcStateErrorRecovery);
        TEST_ASSERT(g_mock_vbus_source_ons == 1u);
        TEST_ASSERT(g_mock_vbus_source_at_ms - drop_at >= MOCK_ADC_ROUND_MS);
        ucsi_ppm_free(ppm);
    }
    return true;
}

// The bus under vSafe0V on the comparator (first seen at the anchor), a
// round of the reading taken `conv_ms` on at 0.6 V, then the bus above the
// comparator's step from just after it for `up_ms`, seen there, then back at
// 0.81 V. The reading's age counts from the bus seen back under: that round
// is from before and does not count, and a new one says 0.81 V.
static void mock_bus_up_and_back(UcsiPpm* ppm, const bool* below, const uint32_t* since, uint32_t conv_ms, uint32_t up_ms) {
    for(unsigned i = 0u; i < 100u && !*below; i++) {
        mock_step(ppm, 1u);
    }
    const uint32_t anchor = *since;
    while(g_mock_time_ms < anchor + conv_ms + 1u) {
        mock_step(ppm, 1u);
    }
    g_mock_adc_mv = 600u;
    g_mock_adc_at_ms = anchor + conv_ms;
    g_mock_vbus_mv = 2000u;
    for(uint32_t i = 0u; i < up_ms; i++) {
        mock_step(ppm, 1u);
    }
    g_mock_vbus_mv = 810u;
}

// A second Hard Reset inside the first one's drain: the drain starts over,
// its age counted afresh, so a reading of 0.6 V from before does not drain a
// bus at 0.81 V.
static bool test_pe_second_hard_reset_drains_afresh(void) {
    UcsiPpm* ppm = mock_src_attach_at(600u, true, 600, 0u);
    TEST_ASSERT(g_mock_vbus_source_ons == 1u);
    mock_adc_lag(ppm, 40u, 600u);
    simulate_vbus_changed(ppm, true);
    simulate_hard_reset_rx(ppm);
    mock_step(ppm, 30u);
    g_mock_vbus_mv = 600u;
    simulate_vbus_changed(ppm, false);
    for(unsigned i = 0u; i < 10u && !ppm->pwr_drain_below; i++) {
        mock_step(ppm, 2u);
    }
    TEST_ASSERT(ppm->pwr_drain_below);
    mock_step(ppm, 12u);
    simulate_hard_reset_rx(ppm);
    mock_step(ppm, 30u);
    // The reading's last round, just before the bus came back to 0.81 V.
    mock_adc_lag(ppm, 40u, 600u);
    g_mock_vbus_mv = 810u;
    for(unsigned i = 0u; i < 40u && !ppm->pe_src_recover_drained; i++) {
        mock_step(ppm, 2u);
    }
    TEST_ASSERT(!ppm->pe_src_recover_drained);
    ucsi_ppm_free(ppm);
    return true;
}

// A second Hard Reset while the first one's switch-on waits for its reading:
// the second switch-on counts its age afresh, so a reading of 0.6 V taken
// before the bus came back to 0.81 V gives no supply.
static bool test_pe_second_hard_reset_switches_on_afresh(void) {
    UcsiPpm* ppm = mock_src_attach_at(600u, true, 600, 0u);
    TEST_ASSERT(g_mock_vbus_source_ons == 1u);
    mock_adc_lag(ppm, 40u, 600u);
    simulate_vbus_changed(ppm, true);
    simulate_hard_reset_rx(ppm);
    mock_step(ppm, 30u);
    g_mock_vbus_mv = 600u;
    simulate_vbus_changed(ppm, false);
    for(unsigned i = 0u; i < 50u && !ppm->pe_src_recover_drained; i++) {
        mock_step(ppm, 2u);
    }
    TEST_ASSERT(ppm->pe_src_recover_drained);
    mock_step(ppm, 760u);
    mock_step(ppm, 2u);
    TEST_ASSERT(ppm->pwr_on_below);
    simulate_hard_reset_rx(ppm);
    mock_step(ppm, 30u);
    for(unsigned i = 0u; i < 50u && !ppm->pe_src_recover_drained; i++) {
        mock_step(ppm, 2u);
    }
    TEST_ASSERT(ppm->pe_src_recover_drained);
    g_mock_vbus_source_ons = 0u;
    mock_step(ppm, 758u);
    mock_adc_lag(ppm, 40u, 600u);
    g_mock_vbus_mv = 810u;
    mock_step(ppm, 2u);
    for(unsigned i = 0u; i < 28u && g_mock_vbus_source_ons == 0u && ppm->tc_state != (int)UcsiPpmTcStateErrorRecovery; i++) {
        mock_step(ppm, 2u);
    }
    TEST_ASSERT(g_mock_vbus_source_ons == 0u);
    ucsi_ppm_free(ppm);
    return true;
}

// The leaking sink after a Hard Reset, the product refusing the discharge's
// off once or twice as our supply is to go on: the discharge stays on until
// the switch-on's own retry takes it off, so the bus is still at 0.6 V then
// and the supply comes back.
static bool test_pe_src_recover_leak_survives_a_refused_discharge_off(void) {
    for(unsigned refusals = 1u; refusals <= 2u; refusals++) {
        UcsiPpm* ppm = mock_src_attach_at(600u, true, 600, 0u);
        TEST_ASSERT(g_mock_vbus_source_ons == 1u);
        simulate_vbus_changed(ppm, true);
        g_mock_vbus_leak_mv = 1700u;
        simulate_hard_reset_rx(ppm);
        mock_step(ppm, 30u);
        simulate_vbus_changed(ppm, false);
        for(unsigned i = 0u; i < 60u && !ppm->pe_src_recover_drained; i++) {
            mock_step(ppm, 2u);
        }
        TEST_ASSERT(ppm->pe_src_recover_drained);
        g_mock_vbus_source_ons = 0u;
        g_mock_discharge_off_refusals = refusals;
        for(unsigned i = 0u; i < 500u && g_mock_vbus_source_ons == 0u && ppm->tc_state != (int)UcsiPpmTcStateErrorRecovery; i++) {
            mock_txns_reset();
            mock_step(ppm, 2u);
        }
        TEST_ASSERT(ppm->tc_state != (int)UcsiPpmTcStateErrorRecovery);
        TEST_ASSERT(g_mock_vbus_source_ons == 1u);
        ucsi_ppm_free(ppm);
    }
    return true;
}

// PR_Swap to source, our supply switched on at 186 ms after the partner's
// PS_RDY but slow to rise: up by 260 ms, inside tNewSRC (275 ms), our PS_RDY
// follows; still down at 275 ms, the swap ends in Error Recovery with the
// supply off and no PS_RDY, even when it rises at 300 ms.
static bool test_pe_pr_swap_to_source_vbus_up_within_tnewsrc(void) {
    static const uint32_t ups[] = {260u, 300u};
    for(unsigned k = 0u; k < 2u; k++) {
        UcsiPpm* ppm = mock_snk_ready();
        ppm->config.source_rp_current = UcsiPpmRpCurrent3A;
        TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
        simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
        mock_adc_lag(ppm, 40u, 2000u);
        g_mock_vbus_mv = 2000u;
        g_mock_regs[Fusb302RegStatus0] = 0x03u;
        g_mock_vbus_source_dead = true;
        g_mock_vbus_source_ons = 0u;
        const uint32_t start = g_mock_time_ms;
        mock_bare_rx(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
        mock_txns_reset();
        // Woken only by the port's own deadlines and the bus's two changes.
        bool dropped = false, up = false;
        for(unsigned i = 0u; i < 400u && ppm->tc_state != (int)UcsiPpmTcStateErrorRecovery && ppm->pe_state != (int)UcsiPpmPeSrcSendCapabilities; i++) {
            const uint32_t at = g_mock_time_ms - start;
            if(!dropped && at >= 140u) {
                dropped = true;
                g_mock_vbus_mv = 600u;
            }
            if(!up && at >= ups[k]) {
                up = true;
                g_mock_vbus_mv = 5000u;
                simulate_vbus_ok_irq_only(ppm);
            }
            uint32_t dt = ucsi_ppm_next_timeout_ms(ppm);
            const uint32_t next_change = !dropped ? 140u - at : !up ? ups[k] - at : 1000u;
            if(dt > next_change) {
                dt = next_change;
            }
            mock_step(ppm, dt > 1000u ? 1000u : dt);
        }
        TEST_ASSERT(g_mock_vbus_source_ons == 1u);
        if(k == 0u) {
            TEST_ASSERT(g_mock_vbus_source_at_ms - start <= 225u);
            TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
            TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) >= 0);
        } else {
            TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery);
            TEST_ASSERT(g_mock_time_ms - start <= 276u);
            TEST_ASSERT(!g_mock_vbus_source_last);
            TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) < 0);
        }
        ucsi_ppm_free(ppm);
    }
    return true;
}

// An I2C read of STATUS0 on its own that first fails once or takes 2 ms
// with our VBUS rising meanwhile; set per case.
static bool g_t48_fail_status0, g_t48_slow_status0;
static UcsiPpmStatus t48_read(void* ctx, uint8_t addr, uint8_t* data, size_t len) {
    const bool status0 = len == 1u && g_mock_txn_count != 0u &&
                         g_mock_txns[g_mock_txn_count - 1u].data[0] == Fusb302RegStatus0;
    if(status0 && g_t48_fail_status0) {
        g_t48_fail_status0 = false;
        return UcsiPpmStatusHalError;
    }
    if(status0 && g_t48_slow_status0) {
        g_t48_slow_status0 = false;
        g_mock_time_ms += 2u;
        g_mock_vbus_mv = 5000u;
    }
    return mock_i2c_read_fn(ctx, addr, data, len);
}

// PR_Swap to source, our supply on at 186 ms after the partner's PS_RDY:
// what tNewSRC (275 ms) bounds is when our VBUS is first seen up, by a
// read or an interrupt alike, and once seen, losing it is the supply lost.
// First seen at 275 ms, our PS_RDY follows; at 276 or 300 ms after a late
// wake, or at 277 ms by a read begun at 275 ms, Error Recovery. Seen by an
// interrupt at 275 ms with the next read refused, our PS_RDY follows the
// read after. Up at 210 ms, down at 220 ms and back at 300 ms, with or
// without an interrupt for the fall, Error Recovery without our PS_RDY.
static bool test_pe_pr_swap_to_source_vbus_first_seen_by_tnewsrc(void) {
    enum { AtLimit, Late1, Late25, SlowRead, IrqThenNack, Lost, LostIrq, Cases };
    for(unsigned c = 0u; c < (unsigned)Cases; c++) {
        UcsiPpm* ppm = mock_snk_ready();
        ppm->config.source_rp_current = UcsiPpmRpCurrent3A;
        ppm->config.i2c_read = t48_read;
        TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
        simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
        mock_adc_lag(ppm, 40u, 2000u);
        g_mock_vbus_mv = 2000u;
        g_mock_regs[Fusb302RegStatus0] = 0x03u;
        g_mock_vbus_source_dead = true;
        g_mock_vbus_source_ons = 0u;
        const uint32_t start = g_mock_time_ms;
        mock_bare_rx(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
        for(unsigned i = 1u; i <= 274u && ppm->tc_state != (int)UcsiPpmTcStateErrorRecovery; i++) {
            if(i == 140u) {
                g_mock_vbus_mv = 600u;
            }
            if((c == Lost || c == LostIrq) && i == 210u) {
                g_mock_vbus_mv = 5000u;
            }
            if((c == Lost || c == LostIrq) && i == 220u) {
                g_mock_vbus_mv = 600u;
                if(c == LostIrq) {
                    simulate_vbus_ok_irq_only(ppm);
                }
            }
            mock_txns_reset();
            mock_step(ppm, 1u);
        }
        TEST_ASSERT(g_mock_vbus_source_ons == 1u);
        mock_txns_reset();
        switch(c) {
        case AtLimit:
        case Late1:
        case Late25:
            g_mock_time_ms += c == AtLimit ? 1u : c == Late1 ? 2u : 26u;
            g_mock_vbus_mv = 5000u;
            mock_step(ppm, 0u);
            break;
        case SlowRead:
            g_t48_slow_status0 = true;
            mock_step(ppm, 1u);
            break;
        case IrqThenNack:
            g_mock_time_ms += 1u;
            g_mock_vbus_mv = 5000u;
            g_t48_fail_status0 = true;
            simulate_vbus_ok_irq_only(ppm);
            break;
        default:
            for(unsigned at = 275u; at <= 300u && ppm->tc_state != (int)UcsiPpmTcStateErrorRecovery; at++) {
                if(at == 300u) {
                    g_mock_vbus_mv = 5000u;
                }
                mock_step(ppm, 1u);
            }
            break;
        }
        for(unsigned i = 0u; i < 100u && ppm->tc_state != (int)UcsiPpmTcStateErrorRecovery &&
                             find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) < 0;
            i++) {
            mock_step(ppm, 1u);
        }
        g_t48_fail_status0 = g_t48_slow_status0 = false;
        if(c == AtLimit || c == IrqThenNack) {
            TEST_ASSERT(ppm->tc_state != (int)UcsiPpmTcStateErrorRecovery);
            TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) >= 0);
        } else {
            TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery);
            TEST_ASSERT(!g_mock_vbus_source_last);
            TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) < 0);
        }
        (void)start;
        g_mock_vbus_source_dead = false;
        ucsi_ppm_free(ppm);
    }
    return true;
}

// A source's PS_RDY says VBUS is at the new voltage when it goes onto the
// wire, and starts within tSrcTransReq (325 ms) of the Accept's GoodCRC. A
// write the chip refuses is not repeated on the word of the window read
// before it: with the bus back at the old voltage since, no PS_RDY goes
// out, to 9 V and to 5 V alike, and the transition ends in a Hard Reset
// by 325 ms with no PS_RDY after it. Refusals with the bus in the window
// only delay the PS_RDY; a supply ready at 350 ms, or refusals until past
// 325 ms, get the Hard Reset and none.
static bool test_pe_src_ps_rdy_is_written_on_a_window_read_for_it(void) {
    static const struct {
        bool to_5v;
        unsigned refusals;
        bool bus_back;
        unsigned rail_delay_ms;
        bool sent;
    } cases[] = {
        {false, 0u, false, 0u, true},
        {false, 10u, false, 0u, true},
        {false, 15u, false, 0u, true},
        {false, 1u, true, 0u, false},
        {true, 1u, true, 0u, false},
        {false, 10u, true, 0u, false},
        {false, 0u, false, 350u, false},
        {false, 49u, false, 0u, false},
    };
    for(unsigned c = 0u; c < COUNT_OF(cases); c++) {
        UcsiPpm* ppm = cases[c].to_5v ? mock_src_ready_at_9v() : mock_src_ready_two_pdos();
        ppm->config.source_supply_settle_ms = 50u;
        const uint16_t from_mv = cases[c].to_5v ? 9000u : 5000u;
        const uint16_t to_mv = cases[c].to_5v ? 5000u : 9000u;
        const uint32_t rdo = make_request_rdo(cases[c].to_5v ? 1u : 2u, 2000u);
        simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
        simulate_tx_success(ppm); // the Accept
        const uint32_t start = g_mock_time_ms;
        const uint8_t resets = ppm->pe_hard_reset_counter;
        g_mock_psu_rail_delay_ms = cases[c].rail_delay_ms;
        g_mock_fifos_nack_count = cases[c].refusals;
        int sent_at = -1;
        bool back = false, reset = false;
        for(unsigned i = 1u; i <= 400u; i++) {
            mock_txns_reset();
            mock_step(ppm, 1u);
            if(i == 27u) {
                ucsi_ppm_notify_power_supply_ready(ppm);
            }
            if(cases[c].bus_back && ppm->prl_tx_refused && !back) {
                back = true;
                g_mock_vbus_mv = from_mv;
            }
            if(sent_at < 0 && find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) >= 0) {
                sent_at = (int)(g_mock_time_ms - start);
                TEST_ASSERT(g_mock_vbus_mv == to_mv);
                simulate_tx_success(ppm);
            }
            if(ppm->pe_hard_reset_counter != resets && !reset) {
                reset = true;
                TEST_ASSERT(g_mock_time_ms - start <= 325u);
            }
        }
        g_mock_psu_rail_delay_ms = 0u;
        g_mock_fifos_nack_count = 0u;
        if(cases[c].sent) {
            TEST_ASSERT(sent_at >= 0 && sent_at < 325);
            TEST_ASSERT(ppm->pe_contract.voltage_mv == to_mv);
            TEST_ASSERT(ppm->pe_hard_reset_counter == resets);
        } else {
            TEST_ASSERT(sent_at < 0);
            TEST_ASSERT(ppm->pe_hard_reset_counter == resets + 1u);
        }
        ucsi_ppm_free(ppm);
    }
    // A supply that never reports ready, the port woken by its own deadlines
    // only: the Hard Reset is at tSrcTransReq's end all the same.
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    const uint32_t rdo = make_request_rdo(2u, 2000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    simulate_tx_success(ppm); // the Accept
    const uint32_t start = g_mock_time_ms;
    const uint8_t resets = ppm->pe_hard_reset_counter;
    for(unsigned i = 0u; i < 400u && ppm->pe_hard_reset_counter == resets; i++) {
        const uint32_t dt = ucsi_ppm_next_timeout_ms(ppm);
        mock_step(ppm, dt > 1000u ? 1000u : dt);
    }
    TEST_ASSERT(ppm->pe_hard_reset_counter == resets + 1u);
    TEST_ASSERT(g_mock_time_ms - start <= 325u);
    ucsi_ppm_free(ppm);
    return true;
}

// Counts our PS_RDY reaching the chip's FIFO, when the last one did, and
// may take long inside the TX_FLUSH before it.
static UcsiPpm* g_t59_ppm;
static uint32_t g_t59_flush_lag_ms, g_t59_ps_rdy_at_ms;
static unsigned g_t59_ps_rdy_writes;
// With the flush before a PS_RDY: the bus goes to this voltage as it
// starts, when not 0, and the lag is taken once only.
static uint16_t g_t59_flush_bus_mv;
static bool g_t59_flush_lag_once;
static UcsiPpmStatus t59_write(void* ctx, uint8_t addr, const uint8_t* data, size_t len) {
    if(g_t59_ppm->pe_src_ps_rdy_go && len >= 2u && data[0] == Fusb302RegControl0 && (data[1] & FUSB302_CONTROL0_TX_FLUSH)) {
        if(g_t59_flush_bus_mv != 0u) {
            g_mock_vbus_mv = g_t59_flush_bus_mv;
        }
        g_mock_time_ms += g_t59_flush_lag_ms;
        if(g_t59_flush_lag_once) {
            g_t59_flush_lag_ms = 0u;
        }
    }
    if(len >= 7u && data[0] == Fusb302RegFifos && data[len - 1u] == FUSB302_TX_TOKEN_TXON && (data[6] & 0x1Fu) == PD_MSG_TYPE_PS_RDY) {
        g_t59_ps_rdy_writes++;
        g_t59_ps_rdy_at_ms = g_mock_time_ms;
    }
    return mock_i2c_write_fn(ctx, addr, data, len);
}

// A transition to 9 V that ends without its PS_RDY leaves none behind, and
// tSrcTransReq (325 ms) counts from the Accept's write, to the PS_RDY's own
// write to the chip.
// - The Hard Reset budget spent (three before): the bus back at 5 V after
//   a refused write or a collision, the transition ends in Error with no
//   PS_RDY written again, at the deadline or when a message out of place
//   ends it before.
// - The Accept's GoodCRC served 12 ms late: a PS_RDY the chip keeps
//   refusing is not tried past 305 ms of the Accept's write, 20 ms being
//   kept for the write itself.
// - A TX_FLUSH that holds the bus past that: no PS_RDY follows it.
// - The worker back only at 331 ms: the supply is not told to move.
static bool test_pe_src_ps_rdy_ends_with_its_transition(void) {
    enum { SpentNack, SpentCollision, LateAckNacks, SlowFlush, LateWorker, Cases };
    for(unsigned c = 0u; c < (unsigned)Cases; c++) {
        UcsiPpm* ppm;
        if(c == SpentNack || c == SpentCollision) {
            ppm = mock_attach(true);
            ppm->config.source_caps.pdos[1] = ucsi_ppm_pdo_fixed_source(9000, 3000, true, false, true, true);
            ppm->config.source_caps.count = 2;
            for(unsigned j = 0u; j < 3u; j++) {
                simulate_tx_success(ppm);
                g_mock_time_ms += 35;
                ucsi_ppm_tick(ppm);
                TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);
                simulate_hard_reset_sent(ppm);
                simulate_src_recovery(ppm);
            }
            simulate_tx_success(ppm);
            TEST_ASSERT(ppm->pe_hard_reset_counter == 3u);
        } else {
            ppm = mock_src_ready_two_pdos();
        }
        g_t59_ppm = ppm;
        ppm->config.source_supply_settle_ms = 50u;
        const uint32_t rdo = make_request_rdo(2u, 2000u);
        simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
        const uint32_t accept_at = g_mock_time_ms;
        if(c == LateAckNacks) {
            // The GoodCRC is in, its interrupt raised, the worker late.
            const Fusb302InterruptARegBits inta = {.i_tx_sent = 1};
            g_mock_regs[Fusb302RegInterruptA] = *(const uint8_t*)&inta;
            ucsi_ppm_notify_fusb302_irq(ppm);
            g_mock_time_ms += 12;
        }
        simulate_tx_success(ppm); // the Accept
        simulate_vbus_ok_irq_only(ppm);
        ppm->config.i2c_write = t59_write;
        g_t59_flush_lag_ms = c == SlowFlush ? 250u : 0u;
        g_t59_ps_rdy_writes = 0u;
        const unsigned psu_calls = g_mock_psu_calls;
        if(c == LateWorker) {
            g_mock_time_ms = accept_at + 331u;
        }
        if(c == SpentNack) {
            g_mock_fifos_nack_count = 1u;
        } else if(c == LateAckNacks) {
            g_mock_fifos_nack_count = 30u;
        }
        bool back = false;
        for(unsigned i = 1u; i <= 390u; i++) {
            mock_txns_reset();
            mock_step(ppm, 1u);
            if(i == 27u) {
                ucsi_ppm_notify_power_supply_ready(ppm);
            }
            if(c == SpentNack && ppm->prl_tx_refused && !back) {
                back = true;
                g_mock_vbus_mv = 5000u;
            }
            if(c == SpentNack && i == 150u) {
                // A message with no place in the transition ends it early.
                simulate_pd_message(ppm, PD_MSG_TYPE_GET_SOURCE_CAP, NULL, 0);
                TEST_ASSERT(ppm->pe_state != (int)UcsiPpmPeSrcTransitionSupply);
            }
            if(c == SpentCollision && g_t59_ps_rdy_writes == 1u && !back) {
                back = true;
                g_mock_vbus_mv = 5000u;
                simulate_collision_alone(ppm);
            }
        }
        g_mock_fifos_nack_count = 0u;
        switch(c) {
        case SpentNack:
            // Each try got the chip's NACK or none was made: nothing on the wire.
            TEST_ASSERT(back);
            TEST_ASSERT(g_t59_ps_rdy_writes == 1u);
            TEST_ASSERT(ppm->pe_contract.voltage_mv != 9000u);
            break;
        case SpentCollision:
            TEST_ASSERT(back);
            TEST_ASSERT(g_t59_ps_rdy_writes == 1u);
            break;
        case LateAckNacks:
            // By tSrcTransReq less the 20 ms kept for the write itself.
            TEST_ASSERT(g_t59_ps_rdy_writes > 0u);
            TEST_ASSERT(g_t59_ps_rdy_at_ms - accept_at <= 305u);
            break;
        case SlowFlush:
            TEST_ASSERT(g_t59_ps_rdy_writes == 0u);
            break;
        default:
            TEST_ASSERT(g_t59_ps_rdy_writes == 0u);
            TEST_ASSERT(g_mock_psu_calls == psu_calls || g_mock_psu_last_voltage_mv != 9000u);
            break;
        }
        ucsi_ppm_free(ppm);
    }
    // The minimum sink current is one a Request can carry: on the 10 mA grid.
    UcsiPpm* raw = ucsi_ppm_alloc();
    UcsiPpmConfig cfg;
    make_valid_config(&cfg);
    cfg.sink_min_current_ma = 105u;
    TEST_ASSERT(ucsi_ppm_init(raw, &cfg) == UcsiPpmStatusInvalidConfig);
    ucsi_ppm_free(raw);
    return true;
}

// The product's write with a deadline: the bus is waited for, and a frame
// late by then is not written.
static uint32_t g_t64_bus_wait_ms;
static unsigned g_t64_write_by_calls;
static UcsiPpmStatus t64_write_by(void* ctx, uint8_t addr, const uint8_t* data, size_t len, uint32_t deadline_ms) {
    g_t64_write_by_calls++;
    g_mock_time_ms += g_t64_bus_wait_ms;
    if((int32_t)(g_mock_time_ms - deadline_ms) >= 0) {
        return UcsiPpmStatusBusy;
    }
    return t59_write(ctx, addr, data, len);
}

// A source's PS_RDY starts on the wire on a VBUS window read no more than
// a measurement's span before, and a transition that cannot finish inside
// tSrcTransReq does not start.
// - The bus leaves the window as the flush before the write starts, and
//   the flush takes 17 ms: no PS_RDY, to 9 V and to 5 V. With the bus
//   steady, the write after the next reading goes out.
// - The product's deadline write waits 25 ms for the bus: no PS_RDY; 3 ms:
//   it goes out.
// - The Accept's GoodCRC served at 255 or 304 ms with a 50 ms settle to
//   come: the supply is not told to move, and the Hard Reset is at once;
//   served at 240 ms, the port asks to be woken at 251 ms, not after
//   tSrcTransition, and Hard Resets then.
static bool test_pe_src_ps_rdy_goes_out_on_a_fresh_window(void) {
    enum { StaleTo9, StaleTo5, SlowFlushOnce, BusWait25, BusWait3, Ack255, Ack304, Ack240, Late250, Late251, Late254, Cases };
    for(unsigned c = 0u; c < (unsigned)Cases; c++) {
        const bool to_5v = c == StaleTo5;
        UcsiPpm* ppm = to_5v ? mock_src_ready_at_9v() : mock_src_ready_two_pdos();
        g_t59_ppm = ppm;
        ppm->config.source_supply_settle_ms = 50u;
        const uint32_t rdo = make_request_rdo(to_5v ? 1u : 2u, 2000u);
        const uint16_t to_mv = to_5v ? 5000u : 9000u;
        simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
        const uint32_t accept_at = g_mock_time_ms;
        const uint8_t resets = ppm->pe_hard_reset_counter;
        const unsigned psu_calls = g_mock_psu_calls;
        if(c == Ack255 || c == Ack304 || c == Ack240) {
            const Fusb302InterruptARegBits inta = {.i_tx_sent = 1};
            g_mock_regs[Fusb302RegInterruptA] = *(const uint8_t*)&inta;
            ucsi_ppm_notify_fusb302_irq(ppm);
            g_mock_time_ms += c == Ack255 ? 255u : c == Ack304 ? 304u : 240u;
        }
        simulate_tx_success(ppm); // the Accept
        if(c == Ack240) {
            // Not tSrcTransition's 27 ms: the move would come too late.
            TEST_ASSERT(ppm->pe_hard_reset_counter == resets);
            TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) <= 11u);
        }
        // The worker back this long after the Accept's write: the supply
        // settles for 50 ms and the window takes two thresholds' settles
        // more, so a move from 251 ms on cannot be confirmed by 305 ms.
        const bool late = c == Late250 || c == Late251 || c == Late254;
        simulate_vbus_ok_irq_only(ppm);
        if(late) {
            // The next step is the worker's first pass since the Accept.
            g_mock_time_ms = accept_at + (c == Late250 ? 249u : c == Late251 ? 250u : 253u);
        }
        ppm->config.i2c_write = t59_write;
        g_t59_ps_rdy_writes = 0u;
        g_t59_flush_lag_ms = (c == StaleTo9 || c == StaleTo5 || c == SlowFlushOnce) ? 17u : 0u;
        g_t59_flush_lag_once = c == SlowFlushOnce;
        g_t59_flush_bus_mv = c == StaleTo9 ? 5000u : c == StaleTo5 ? 9000u : 0u;
        g_t64_write_by_calls = 0u;
        if(c == BusWait25 || c == BusWait3) {
            g_t64_bus_wait_ms = c == BusWait25 ? 25u : 3u;
            ppm->config.i2c_write_by = t64_write_by;
        }
        uint32_t reset_at = 0u;
        bool late_ready = false;
        for(unsigned i = 1u; i <= 390u; i++) {
            mock_txns_reset();
            mock_step(ppm, 1u);
            if(late ? (!late_ready && g_mock_psu_calls != psu_calls) : i == 27u) {
                late_ready = true;
                ucsi_ppm_notify_power_supply_ready(ppm);
            }
            if(ppm->pe_hard_reset_counter != resets && reset_at == 0u) {
                reset_at = g_mock_time_ms - accept_at;
            }
            if(g_t59_ps_rdy_writes != 0u && ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply && find_fifo_burst_by_msg_type(PD_MSG_TYPE_PS_RDY) >= 0) {
                simulate_tx_success(ppm);
            }
        }
        g_t59_flush_lag_ms = 0u;
        g_t59_flush_lag_once = false;
        g_t59_flush_bus_mv = 0u;
        switch(c) {
        case StaleTo9:
        case StaleTo5:
        case BusWait25:
            TEST_ASSERT(g_t59_ps_rdy_writes == 0u);
            TEST_ASSERT(ppm->pe_contract.voltage_mv != to_mv || !ppm->pe_contract.in_place);
            // The last try's own wait for the bus holds the worker too.
            TEST_ASSERT(reset_at != 0u && reset_at <= (c == BusWait25 ? 330u : 305u));
            TEST_ASSERT(c != BusWait25 || g_t64_write_by_calls != 0u);
            break;
        case SlowFlushOnce:
        case BusWait3:
        case Late250:
            TEST_ASSERT(g_t59_ps_rdy_writes == 1u);
            TEST_ASSERT(ppm->pe_contract.voltage_mv == to_mv);
            TEST_ASSERT(reset_at == 0u);
            TEST_ASSERT(c != BusWait3 || g_t64_write_by_calls == 1u);
            break;
        default:
            TEST_ASSERT(g_t59_ps_rdy_writes == 0u);
            TEST_ASSERT(g_mock_psu_calls == psu_calls);
            TEST_ASSERT(reset_at != 0u && reset_at <= (c == Ack304 ? 305u : 256u));
            break;
        }
        ucsi_ppm_free(ppm);
    }
    return true;
}

static uint8_t last_tx_msg_id(uint8_t msg_type) {
    uint8_t id = 0xFFu;
    for(size_t i = 0; i < g_mock_txn_count; i++) {
        const MockI2cTxn* t = &g_mock_txns[i];
        if(mock_txn_is_tx_frame(t) && t->len > 7u) {
            const uint16_t hdr = (uint16_t)(t->data[6] | ((uint16_t)t->data[7] << 8));
            if((hdr & 0x1Fu) == msg_type) {
                id = (uint8_t)((hdr >> 9) & 0x07u);
            }
        }
    }
    return id;
}

// A PR_Swap ends in PE_SRC_Startup or PE_SNK_Startup, which reset the
// protocol layer (PD R3.2 §9.2.3.1, §9.2.4.1): both sides number from 0
// again, and the partner's first message is no duplicate of its PS_RDY that
// had MessageID 0 too. As the new source ours starts over once our PS_RDY is
// through, by its GoodCRC or without a verdict.
static bool test_pe_pr_swap_restarts_the_message_ids(void) {
    for(unsigned verdict = 0u; verdict < 2u; verdict++) {
        UcsiPpm* ppm = mock_snk_ready();
        TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
        g_test_partner_msg_id = 7u;
        simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
        g_mock_vbus_mv = 0u;
        mock_pr_swap_partner_rd(ppm);
        simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0); // MessageID 0
        mock_pr_swap_until_supply(ppm);
        TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSnkSourceOn);
        g_mock_regs[Fusb302RegStatus0] |= 0x80u; // VBUSOK
        mock_txns_reset();
        const uint8_t ps_rdy_id = ppm->prl_next_tx_msg_id;
        g_mock_time_ms += 60;
        ucsi_ppm_tick(ppm);
        TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
        TEST_ASSERT(last_tx_msg_id(PD_MSG_TYPE_PS_RDY) == ps_rdy_id);
        if(verdict == 0u) {
            simulate_tx_success(ppm);
        }
        g_mock_time_ms += 160;
        ucsi_ppm_tick(ppm);
        TEST_ASSERT(last_tx_msg_id(PD_MSG_TYPE_SOURCE_CAPS_DATA) == 0u);
        g_test_partner_msg_id = 0u;
        const uint32_t rdo = make_request_rdo(1u, 1000u);
        simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
        TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply);
        ucsi_ppm_free(ppm);
    }

    // The new sink's first message may come before our first advertisement.
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
    g_test_partner_msg_id = 7u;
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    g_mock_vbus_mv = 0u;
    mock_pr_swap_partner_rd(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    mock_pr_swap_until_supply(ppm);
    g_mock_regs[Fusb302RegStatus0] |= 0x80u;
    g_mock_time_ms += 60;
    ucsi_ppm_tick(ppm);
    g_mock_time_ms += 20; // no verdict on the PS_RDY, and no pass since
    mock_txns_reset();
    g_test_partner_msg_id = 0u;
    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SINK_CAP, NULL, 0);
    let_goodcrc_clear(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SINK_CAPS_DATA) >= 0);
    TEST_ASSERT(last_tx_msg_id(PD_MSG_TYPE_SINK_CAPS_DATA) == 0u);
    ucsi_ppm_free(ppm);

    // The other way: the partner's PS_RDY makes it the source.
    ppm = mock_src_ready_rp_1a5();
    mock_set_vbus_above_safe0v(true);
    mock_src_initiate_pr_swap(ppm);
    g_test_partner_msg_id = 7u;
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    g_mock_time_ms += 30;
    ucsi_ppm_tick(ppm);
    mock_set_vbus_above_safe0v(false);
    g_mock_time_ms += 10;
    ucsi_ppm_tick(ppm);
    g_mock_time_ms += 60;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSrcWaitSourceOn);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0); // MessageID 0
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities);
    simulate_vbus_changed(ppm, true);
    mock_txns_reset();
    g_test_partner_msg_id = 0u;
    const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
    let_goodcrc_clear(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    TEST_ASSERT(last_tx_msg_id(PD_MSG_TYPE_REQUEST_DATA) == 0u);
    ucsi_ppm_free(ppm);
    return true;
}

// What the partner says while our Hard Reset is on its way belongs to the
// session it ends: a Soft_Reset then does not stand in for the restart, and
// a source's supply is still cycled.
static bool test_pe_messages_before_our_hard_reset_is_out_are_ignored(void) {
    static const uint8_t types[] = {PD_MSG_TYPE_SOFT_RESET, PD_MSG_TYPE_GET_SINK_CAP, PD_MSG_TYPE_PR_SWAP};
    for(unsigned k = 0u; k < COUNT_OF(types); k++) {
        UcsiPpm* ppm = mock_src_ready_at_9v();
        partner_answers_caps_query(ppm, false);
        const uint32_t rdo = make_request_rdo(1u, 1000u);
        simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
        simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1); // out of place
        TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);
        mock_txns_reset();
        if(types[k] == PD_MSG_TYPE_SOFT_RESET) {
            g_test_partner_msg_id = 0u;
        }
        simulate_pd_message(ppm, types[k], NULL, 0);
        TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);
        TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) < 0);
        TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SINK_CAPS_DATA) < 0);
        simulate_hard_reset_sent(ppm);
        TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcRecover);
        g_mock_vbus_source_calls = 0;
        g_mock_time_ms += 30;
        ucsi_ppm_tick(ppm);
        TEST_ASSERT(g_mock_vbus_source_calls >= 1 && !g_mock_vbus_source_last);
        ucsi_ppm_free(ppm);
    }
    return true;
}

// In PE_SRC_Wait_New_Capabilities a Get_Source_Cap is answered by an
// advertisement like any other: its own GoodCRC starts SenderResponse, not
// the acknowledgement of the one that was rejected.
static bool test_pe_src_get_source_cap_after_a_reject_starts_over(void) {
    UcsiPpm* ppm = mock_attach(true);
    simulate_tx_success(ppm);
    const uint32_t bad = make_request_rdo(5u, 1000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &bad, 1);
    simulate_tx_success(ppm); // the Reject
    g_mock_time_ms += 100;
    ucsi_ppm_tick(ppm);
    mock_txns_reset();
    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SOURCE_CAP, NULL, 0);
    let_goodcrc_clear(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA) >= 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);
    simulate_tx_success(ppm);
    g_mock_time_ms += 25;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);
    const uint32_t good = make_request_rdo(1u, 1000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &good, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply);
    ucsi_ppm_free(ppm);

    // Unanswered it is a Hard Reset, as any acknowledged advertisement.
    ppm = mock_attach(true);
    simulate_tx_success(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &bad, 1);
    simulate_tx_success(ppm);
    g_mock_time_ms += 100;
    ucsi_ppm_tick(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SOURCE_CAP, NULL, 0);
    let_goodcrc_clear(ppm);
    simulate_tx_success(ppm);
    g_mock_time_ms += 31;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_hard_reset_counter == 1u);
    ucsi_ppm_free(ppm);
    return true;
}

// A frame given up on is told to PE between its steps, never inside one: the
// PR_Swap we accept does not go on over the reset the give-up started.
static bool test_pe_a_give_up_is_not_told_inside_a_swap_accept(void) {
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    // An earlier answer of ours, given up on in the same pass.
    ppm->prl_tx_give_up_pending = true;
    ppm->prl_tx_give_up_header = PD_MSG_TYPE_NOT_SUPPORTED;
    g_mock_vbus_source_calls = 0;
    simulate_pd_message(ppm, PD_MSG_TYPE_PR_SWAP, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent);
    for(unsigned i = 0u; i < 15u; i++) {
        mock_step(ppm, 1u);
    }
    TEST_ASSERT(g_mock_vbus_source_calls == 0);
    ucsi_ppm_free(ppm);
    return true;
}

// A list set while the partner holds an earlier one waits for its Request;
// the Reject of that Request leaves nothing to wait for, and the new list
// goes out (PE_SRC_Wait_New_Capabilities).
static bool test_pe_src_list_parked_before_a_reject_is_advertised(void) {
    static uint32_t list[2];
    list[0] = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    list[1] = ucsi_ppm_pdo_fixed_source(9000, 2000, true, false, true, true);
    UcsiPpm* ppm = mock_attach(true);
    simulate_tx_success(ppm);
    send_set_pdos(ppm, true, list, 2u);
    TEST_ASSERT(!(read_cci(ppm) & UCSI_PPM_CCI_ERROR));
    TEST_ASSERT(ppm->pe_deferred_ams != 0u);
    mock_txns_reset();
    const uint32_t bad = make_request_rdo(5u, 1000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &bad, 1);
    let_goodcrc_clear(ppm);
    simulate_tx_success(ppm); // the Reject
    g_mock_time_ms += 5;
    ucsi_ppm_tick(ppm);
    const int idx = find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOURCE_CAPS_DATA);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REJECT) >= 0);
    TEST_ASSERT(idx >= 0);
    TEST_ASSERT(fifo_burst_object_count(idx) == 2u);
    TEST_ASSERT(ppm->pe_deferred_ams == 0u);
    simulate_tx_success(ppm);
    const uint32_t rdo = make_request_rdo(2u, 2000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply);
    ucsi_ppm_free(ppm);
    return true;
}

// SET_POWER_LEVEL again after its re-advertisement lost its slot: what
// counts is the list the partner holds, not the limit on record.
static bool test_set_power_level_source_again_after_a_lost_advertisement(void) {
    UcsiPpm* ppm = mock_src_ready_two_pdos();
    TEST_ASSERT(send_set_power_level_src(ppm, 0u, 1500u) == UcsiPpmStatusOk);
    TEST_ASSERT(ppm->pe_deferred_ams != 0u);
    // A later request of the OPM's takes the one slot, and is refused.
    TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(ppm, false) == UcsiPpmStatusOk);
    g_mock_time_ms += 25;
    ucsi_ppm_tick(ppm);
    simulate_tx_success(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_REJECT, NULL, 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    TEST_ASSERT(ppm->pe_deferred_ams == 0u);
    const int idx = src_power_level_readvertised(ppm, 0u, 1500u);
    TEST_ASSERT(idx >= 0);
    TEST_ASSERT((fifo_burst_object(idx, 0) & 0x3FFu) == 150u);
    ucsi_ppm_free(ppm);
    return true;
}

// A swap of the partner's that crosses the first message of an AMS of ours
// is answered (docs/policy-engine.md §7): from Ready when it is our
// capability query it crossed, which is asked again later; Wait, or Reject
// for a VCONN_Swap, over anything else, and ours goes out after it.
static bool test_pe_swaps_crossing_our_first_message_are_answered(void) {
    static const uint8_t swaps[] = {PD_MSG_TYPE_DR_SWAP, PD_MSG_TYPE_PR_SWAP, PD_MSG_TYPE_VCONN_SWAP};
    for(unsigned k = 0u; k < 2u * COUNT_OF(swaps); k++) {
        const uint8_t swap = swaps[k % COUNT_OF(swaps)];
        const bool query = k < COUNT_OF(swaps);
        UcsiPpm* ppm = mock_snk_ready();
        ppm->accept_dr_swap = true;
        ppm->accept_pr_swap = true;
        mock_txns_reset();
        if(query) {
            ppm->pe_partner_snk_known = false;
            ucsi_ppm_tick(ppm);
            TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForPartnerSinkCaps);
        } else {
            TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(ppm, true) == UcsiPpmStatusOk);
            TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForDrSwapResponse);
        }
        mock_txns_reset();
        simulate_collision_with_message(ppm, swap, NULL, 0);
        let_goodcrc_clear(ppm);
        const uint8_t answer = swap == PD_MSG_TYPE_VCONN_SWAP ? PD_MSG_TYPE_REJECT : query ? PD_MSG_TYPE_ACCEPT : PD_MSG_TYPE_WAIT;
        TEST_ASSERT(find_fifo_burst_by_msg_type(answer) >= 0);
        const uint8_t ours = query ? PD_MSG_TYPE_GET_SINK_CAP : PD_MSG_TYPE_DR_SWAP;
        TEST_ASSERT(find_fifo_burst_by_msg_type(ours) < 0);
        if(swap == PD_MSG_TYPE_PR_SWAP && query) {
            TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSnkWaitForSourceOff);
        } else {
            simulate_tx_success(ppm); // the answer
            g_mock_time_ms += 5;
            ucsi_ppm_tick(ppm);
            TEST_ASSERT(find_fifo_burst_by_msg_type(ours) >= 0);
        }
        TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);
        ucsi_ppm_free(ppm);
    }
    return true;
}

// The CC level (docs/type-c.md §4). STATUS0.BC_LVL means nothing while
// ACTIVITY is set, and a line that goes idle raises no I_BC_LVL of its own.
#define TEST_STATUS0_ACTIVITY 0x40u

// What STATUS0 says about CC, with no interrupt.
static void set_cc_line(uint8_t bc_lvl, bool busy) {
    const uint8_t rest = (uint8_t)(g_mock_regs[Fusb302RegStatus0] & ~(TEST_STATUS0_ACTIVITY | 0x03u));
    g_mock_regs[Fusb302RegStatus0] = (uint8_t)(rest | bc_lvl | (busy ? TEST_STATUS0_ACTIVITY : 0u));
}

static void simulate_source_rp_busy(UcsiPpm* ppm, uint8_t bc_lvl) {
    set_cc_line(bc_lvl, true);
    g_mock_regs[Fusb302RegInterruptA] = 0;
    g_mock_regs[Fusb302RegInterruptB] = 0;
    const Fusb302InterruptRegBits intr = {.i_bc_lvl = 1};
    g_mock_regs[Fusb302RegInterrupt] = *(const uint8_t*)&intr;
    ucsi_ppm_notify_fusb302_irq(ppm);
    ucsi_ppm_tick(ppm);
}

// The worker over `ms`, woken only when the stack asked for it.
static void run_wakeups(UcsiPpm* ppm, uint32_t ms) {
    const uint32_t end = g_mock_time_ms + ms;
    for(unsigned guard = 0u; guard < 1000u; guard++) {
        const uint32_t next = ucsi_ppm_next_timeout_ms(ppm);
        if(next == UCSI_PPM_NO_TIMEOUT || next > end - g_mock_time_ms) break;
        g_mock_time_ms += next != 0u ? next : 1u;
        ucsi_ppm_tick(ppm);
        if(g_mock_time_ms >= end) break;
    }
    if(g_mock_time_ms < end) g_mock_time_ms = end;
}

// Attached.SNK whose first look at CC finds `bc_lvl`, busy or not.
static UcsiPpm* mock_attach_snk_reading(uint8_t bc_lvl, bool busy, bool read_fails) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    ppm->config.sink_limits = stub_sink_limits;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SNKON_CC1);
    g_mock_time_ms = 10;
    simulate_vbus_changed(ppm, true);
    set_cc_line(bc_lvl, busy);
    g_mock_time_ms = 150;
    if(read_fails) {
        g_mock_read_fail_reg = Fusb302RegStatus0;
        g_mock_read_fail_count = 1;
    }
    ucsi_ppm_tick(ppm);
    return ppm;
}

static bool test_tc_busy_cc_at_attach_sets_no_limit(void) {
    UcsiPpm* ppm = mock_attach_snk_reading(0b11u, true, false);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachedSnk);
    TEST_ASSERT(ppm->sink_limits.current_ma == 0u);

    // Idle now, at USB default; no interrupt says so.
    set_cc_line(0b01u, false);
    run_wakeups(ppm, 20u);
    TEST_ASSERT(ppm->sink_limits.current_ma == 500u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_busy_cc_at_attach_is_read_again(void) {
    UcsiPpm* ppm = mock_attach_snk_reading(0b00u, true, false);
    TEST_ASSERT(ppm->sink_limits.current_ma == 0u);
    ppm->connector_status_change = 0u;

    // Still busy: polled, not spun on.
    mock_txns_reset();
    run_wakeups(ppm, 20u);
    TEST_ASSERT(g_mock_txn_count >= 2u && g_mock_txn_count <= 40u);
    TEST_ASSERT(ppm->sink_limits.current_ma == 0u);

    set_cc_line(0b10u, false);
    run_wakeups(ppm, 20u);
    TEST_ASSERT(ppm->sink_limits.current_ma == 1500u);
    TEST_ASSERT(ppm->connector_status_change & UCSI_PPM_CSC_POWER_OP_MODE_CHANGE);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_failed_cc_read_at_attach_is_tried_again(void) {
    UcsiPpm* ppm = mock_attach_snk_reading(0b11u, false, true);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachedSnk);
    TEST_ASSERT(ppm->sink_limits.current_ma == 0u);

    run_wakeups(ppm, 20u);
    TEST_ASSERT(ppm->sink_limits.current_ma == 3000u);

    ucsi_ppm_free(ppm);
    return true;
}

// A level not read yet is not "no Rp": VBUS dipping meanwhile is no detach.
static bool test_tc_unread_cc_is_not_a_missing_rp(void) {
    UcsiPpm* ppm = mock_attach_snk_reading(0b00u, true, false);
    simulate_vbus_changed(ppm, false);
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachedSnk);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_level_change_seen_busy_is_read_again(void) {
    UcsiPpm* ppm = mock_attach_snk_reading(0b11u, false, false);
    TEST_ASSERT(ppm->sink_limits.current_ma == 3000u);

    simulate_source_rp_busy(ppm, 0b01u);
    set_cc_line(0b01u, false);
    run_wakeups(ppm, 30u);
    TEST_ASSERT(ppm->sink_limits.current_ma == 500u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_tc_old_candidate_does_not_raise_the_limit(void) {
    UcsiPpm* ppm = mock_attach_snk_reading(0b01u, false, false);
    TEST_ASSERT(ppm->sink_limits.current_ma == 500u);

    simulate_source_rp(ppm, 0b11u);
    g_mock_time_ms += 5u;
    simulate_source_rp_busy(ppm, 0b01u); // moved again, under a frame
    g_mock_time_ms += 12u;
    ucsi_ppm_tick(ppm); // tPDDebounce of the candidate is over, the line busy
    TEST_ASSERT(ppm->sink_limits.current_ma == 500u);
    set_cc_line(0b01u, false);
    run_wakeups(ppm, 30u);
    TEST_ASSERT(ppm->sink_limits.current_ma == 500u);

    // A candidate the idle line confirms keeps its clock.
    simulate_source_rp(ppm, 0b11u);
    g_mock_time_ms += 5u;
    simulate_source_rp_busy(ppm, 0b11u);
    set_cc_line(0b11u, false);
    run_wakeups(ppm, 12u);
    TEST_ASSERT(ppm->sink_limits.current_ma == 3000u);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_no_ams_on_a_cc_level_seen_busy(void) {
    UcsiPpm* ppm = mock_snk_ready();
    simulate_source_rp(ppm, UCSI_PPM_TC_BC_LVL_SINK_TX_OK);
    g_mock_time_ms += 20u;
    ucsi_ppm_tick(ppm);
    simulate_source_rp_busy(ppm, UCSI_PPM_TC_BC_LVL_SINK_TX_NG);
    mock_txns_reset();

    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1500u) == UcsiPpmStatusOk);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);

    // SinkTxNG once idle: still not.
    set_cc_line(UCSI_PPM_TC_BC_LVL_SINK_TX_NG, false);
    run_wakeups(ppm, 20u);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);

    // SinkTxOk seen busy, then idle: goes without another interrupt.
    simulate_source_rp_busy(ppm, UCSI_PPM_TC_BC_LVL_SINK_TX_OK);
    set_cc_line(UCSI_PPM_TC_BC_LVL_SINK_TX_OK, false);
    run_wakeups(ppm, 10u);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) >= 0);

    ucsi_ppm_free(ppm);
    return true;
}

// The same rule for the level read on the way from source to sink.
static bool test_pe_pr_swap_to_sink_busy_cc_sets_no_limit(void) {
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    ppm->config.sink_limits = stub_sink_limits;
    mock_set_vbus_above_safe0v(true);
    mock_src_initiate_pr_swap(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    mock_set_vbus_above_safe0v(false);
    g_mock_time_ms += 30u;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSrcAssertRd);

    // An edge before CC has settled on our Rd is not the partner's Rp yet.
    simulate_source_rp(ppm, 0b11u);
    TEST_ASSERT(ppm->sink_limits.current_ma == 0u);

    set_cc_line(0b11u, true);
    g_mock_time_ms += 60u;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSrcWaitSourceOn);
    TEST_ASSERT(ppm->sink_limits.current_ma == 0u);

    set_cc_line(0b01u, false);
    run_wakeups(ppm, 20u);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSrcWaitSourceOn);
    TEST_ASSERT(ppm->sink_limits.current_ma == 500u);

    ucsi_ppm_free(ppm);
    return true;
}

// A source attach on a bus a light sink leaks 1.7 V onto, 0.6 V under our
// discharge, the product's reading lagging: up to `ms`, on the port's own
// wakeups.
static UcsiPpm* mock_src_attach_leaking(void) {
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    ppm->config.source_rp_current = UcsiPpmRpCurrent3A;
    g_mock_time_ms = 0;
    mock_adc_lag(ppm, MOCK_ADC_ROUND_MS, 1700u);
    g_mock_vbus_leak_mv = 1700u;
    g_mock_vbus_mv = 1700u;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
    g_mock_regs[Fusb302RegStatus0] = 0x03u;
    return ppm;
}

static bool mock_src_attached_within(UcsiPpm* ppm, uint32_t ms) {
    const uint32_t start = g_mock_time_ms;
    while(ppm->tc_state != (int)UcsiPpmTcStateAttachedSrc && ppm->tc_state != (int)UcsiPpmTcStateErrorRecovery && g_mock_time_ms - start < ms) {
        const uint32_t next = ucsi_ppm_next_timeout_ms(ppm);
        mock_txns_reset();
        mock_step(ppm, next == 0u ? 1u : next < 10u ? next : 10u);
    }
    return ppm->tc_state == (int)UcsiPpmTcStateAttachedSrc;
}

// The product's discharge off blocks, and the bus moves under it: whatever
// it finds then is looked at before the supply goes on.
static bool test_pwr_no_supply_onto_what_came_up_under_the_discharge_off(void) {
    static const uint32_t durations[] = {0u, 5u, 25u};
    for(unsigned i = 0u; i < 3u; i++) {
        UcsiPpm* ppm = mock_src_attach_leaking();
        g_mock_discharge_off_ms = durations[i];
        g_mock_discharge_off_then = MockDischargeOffVbusUp;
        TEST_ASSERT(!mock_src_attached_within(ppm, 600u));
        TEST_ASSERT(g_mock_vbus_source_ons == 0u);
        ucsi_ppm_free(ppm);

        ppm = mock_src_attach_leaking();
        g_mock_discharge_off_ms = durations[i];
        g_mock_discharge_off_then = MockDischargeOffCcOpen;
        TEST_ASSERT(!mock_src_attached_within(ppm, 600u));
        TEST_ASSERT(g_mock_vbus_source_ons == 0u);
        ucsi_ppm_free(ppm);

        // The leak back on the bus is no reason not to.
        ppm = mock_src_attach_leaking();
        g_mock_discharge_off_ms = i == 2u ? 15u : durations[i];
        TEST_ASSERT(mock_src_attached_within(ppm, 600u));
        TEST_ASSERT(g_mock_vbus_source_ons == 1u);
        ucsi_ppm_free(ppm);
    }
    return true;
}

// The product's preparation blocks too: it comes before the last look, and a
// failed one gives no supply.
static unsigned g_mock_prepare_calls;
static bool g_mock_prepare_ok;
static bool g_mock_prepare_vbus_up;
static uint32_t g_mock_prepare_ms;
static bool mock_vbus_source_prepare(void* ctx) {
    (void)ctx;
    g_mock_prepare_calls++;
    g_mock_time_ms += g_mock_prepare_ms;
    if(g_mock_prepare_vbus_up) {
        g_mock_vbus_leak_mv = 0u;
        g_mock_vbus_mv = 5000u;
    }
    return g_mock_prepare_ok;
}

static bool test_pwr_supply_prepared_before_the_last_look(void) {
    for(unsigned k = 0u; k < 3u; k++) {
        UcsiPpm* ppm = mock_src_attach_leaking();
        ppm->config.vbus_source_prepare = mock_vbus_source_prepare;
        g_mock_prepare_calls = 0u;
        g_mock_prepare_ok = k != 1u;
        g_mock_prepare_vbus_up = k == 2u;
        TEST_ASSERT(mock_src_attached_within(ppm, 600u) == (k == 0u));
        TEST_ASSERT(g_mock_prepare_calls == 1u);
        TEST_ASSERT(g_mock_vbus_source_ons == (k == 0u ? 1u : 0u));
        if(k == 1u) {
            TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery);
        }
        ucsi_ppm_free(ppm);
    }
    return true;
}

// An off that takes longer than a vSafe0V reading stands: that reading gives
// no supply.
static bool test_pwr_no_supply_on_a_reading_the_discharge_off_outlasted(void) {
    UcsiPpm* ppm = mock_src_attach_leaking();
    g_mock_discharge_off_ms = 25u;
    TEST_ASSERT(!mock_src_attached_within(ppm, 400u));
    TEST_ASSERT(g_mock_vbus_source_ons == 0u);
    // The next one is quick.
    g_mock_discharge_off_ms = 0u;
    TEST_ASSERT(mock_src_attached_within(ppm, 200u));
    ucsi_ppm_free(ppm);
    return true;
}

// A frame on the line, or a look that fails, right after the discharge went
// off: the checks start over, the discharge back on under the leak.
static bool test_pwr_discharge_back_on_when_the_last_look_does_not_count(void) {
    for(unsigned fails = 0u; fails < 2u; fails++) {
        UcsiPpm* ppm = mock_src_attach_leaking();
        g_mock_discharge_off_then = fails ? MockDischargeOffReadFails : MockDischargeOffCcBusy;
        bool again = false;
        for(unsigned i = 0u; i < 400u && ppm->tc_state != (int)UcsiPpmTcStateAttachedSrc && ppm->tc_state != (int)UcsiPpmTcStateErrorRecovery; i++) {
            mock_txns_reset();
            const bool was_armed = g_mock_discharge_off_then != MockDischargeOffNothing;
            mock_step(ppm, 2u);
            if(was_armed && g_mock_discharge_off_then == MockDischargeOffNothing) {
                TEST_ASSERT(g_mock_vbus_source_ons == 0u);
                TEST_ASSERT(g_mock_vbus_discharge_last);
                g_mock_regs[Fusb302RegStatus0] = 0x03u; // idle again
                again = true;
            }
        }
        TEST_ASSERT(again);
        TEST_ASSERT(g_mock_vbus_source_ons == 1u);
        TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachedSrc);
        ucsi_ppm_free(ppm);
    }
    return true;
}

// One refusal of the discharge does not cost the attach: an on that did not
// take is asked again, and so is one wanted back after an off that took but
// was reported refused.
static bool test_pwr_one_refused_discharge_write_keeps_the_attach(void) {
    for(unsigned off = 0u; off < 2u; off++) {
        UcsiPpm* ppm = mock_src_attach_leaking();
        if(off) {
            g_mock_discharge_off_lies = 1u;
        } else {
            g_mock_discharge_on_refusals = 1u;
        }
        TEST_ASSERT(mock_src_attached_within(ppm, 600u));
        TEST_ASSERT(g_mock_discharge_off_lies == 0u && g_mock_discharge_on_refusals == 0u);
        TEST_ASSERT(g_mock_vbus_source_ons == 1u);
        TEST_ASSERT(!g_mock_vbus_discharge_last);
        ucsi_ppm_free(ppm);
    }
    return true;
}

// An off that never takes, of the supply or of the discharge, is asked every
// 10 ms at first and once a second after that.
static bool test_pwr_refused_offs_back_off(void) {
    UcsiPpm* ppm = mock_src_ready_rp_1a5();
    g_mock_vbus_source_off_fails = 100000u;
    ucsi_ppm_tc_connector_reset(ppm);
    TEST_ASSERT(ppm->pwr_off_pending);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) <= 10u);
    g_mock_vbus_source_calls = 0;
    const uint32_t start = g_mock_time_ms;
    unsigned wakeups = 0u;
    while(g_mock_time_ms - start < 5000u) {
        const uint32_t next = ucsi_ppm_next_timeout_ms(ppm);
        TEST_ASSERT(next <= 1000u);
        mock_txns_reset();
        g_mock_time_ms += next != 0u ? next : 1u;
        ucsi_ppm_tick(ppm);
        wakeups++;
    }
    TEST_ASSERT(g_mock_vbus_source_calls >= 10 && g_mock_vbus_source_calls <= 16);
    TEST_ASSERT(wakeups <= 20u);

    // Taken at last: detection starts tErrorRecovery later.
    g_mock_vbus_source_off_fails = 0u;
    g_mock_time_ms += 1000u;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(!ppm->pwr_off_pending);
    g_mock_time_ms += 100u;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ucsi_ppm_get_connector_state(ppm) == UcsiPpmStateUnattached);
    ucsi_ppm_free(ppm);

    ppm = mock_src_hard_reset_drained(100000u);
    ucsi_ppm_tc_connector_reset(ppm);
    TEST_ASSERT(g_mock_vbus_discharge_last);
    g_mock_vbus_discharge_calls = 0;
    for(unsigned i = 0u; i < 500u; i++) {
        mock_txns_reset();
        mock_step(ppm, 10u);
    }
    TEST_ASSERT(g_mock_vbus_discharge_calls >= 10 && g_mock_vbus_discharge_calls <= 16);
    ucsi_ppm_free(ppm);
    return true;
}

// The register dump behind an Info line is not read when Info is filtered.
static bool mock_log_enabled_warn(void* ctx, UcsiPpmLogLevel level) {
    (void)ctx;
    return level >= UcsiPpmLogLevelWarn;
}

static void mock_log_nothing(void* ctx, UcsiPpmLogLevel level, const char* module, const char* fmt, va_list args) {
    (void)ctx;
    (void)level;
    (void)module;
    (void)fmt;
    (void)args;
}

static bool test_phy_config_dump_reads_only_to_be_printed(void) {
    UcsiPpm* ppm = mock_make_ppm();
    ppm->config.log = mock_log_nothing;
    mock_txns_reset();
    ucsi_ppm_phy_log_config(ppm, "test");
    TEST_ASSERT(g_mock_txn_count > 0u);

    ppm->config.log_enabled = mock_log_enabled_warn;
    mock_txns_reset();
    ucsi_ppm_phy_log_config(ppm, "test");
    TEST_ASSERT(g_mock_txn_count == 0u);

    ppm->config.log_enabled = NULL;
    ppm->config.log = NULL;
    ucsi_ppm_phy_log_config(ppm, "test");
    TEST_ASSERT(g_mock_txn_count == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// PPM_RESET with the chip refusing its configuration: the error is reported,
// and the rest is reset all the same.
static bool test_reset_finishes_on_a_chip_error(void) {
    UcsiPpm* ppm = mock_attach(false);
    ppm->regfile[UCSI_PPM_OFFSET_MESSAGE_IN] = 0xA5u;
    ucsi_ppm_notify_power_supply_ready(ppm);
    g_mock_write_fail_count = 1000;
    TEST_ASSERT(ucsi_ppm_reset(ppm) == UcsiPpmStatusHalError);
    g_mock_write_fail_count = 0;
    TEST_ASSERT(ppm->regfile[UCSI_PPM_OFFSET_MESSAGE_IN] == 0u);
    TEST_ASSERT(ppm->pending_flags == 0u);

    ucsi_ppm_free(ppm);
    return true;
}

// GET_CAPABILITY offers only what the PPM does: a flag for a command it has
// no handler for is refused at init.
static bool test_init_refuses_features_without_a_handler(void) {
    for(unsigned i = 0u; i < 9u; i++) {
        UcsiPpm* ppm = ucsi_ppm_alloc();
        UcsiPpmConfig cfg;
        make_valid_config(&cfg);
        bool* const flags[] = {
            &cfg.supports_alt_mode_details,
            &cfg.supports_alt_mode_override,
            &cfg.supports_external_supply_notif,
            &cfg.supports_get_pd_message,
            &cfg.supports_get_attention_vdo,
            &cfg.supports_fw_update_request,
            &cfg.supports_security_request,
            &cfg.supports_set_retimer_mode,
            &cfg.supports_chunking,
        };
        *flags[i] = true;
        TEST_ASSERT(ucsi_ppm_init(ppm, &cfg) == UcsiPpmStatusInvalidConfig);
        ucsi_ppm_free(ppm);
    }
    return true;
}

// The first messages of our own AMS, by what they start.
typedef enum {
    TestOursDrSwap,
    TestOursPrSwapToSource,
    TestOursRequest,
    TestOursPrSwapToSink,
    TestOursSourceCaps,
    TestOursCount,
} TestOurs;

// An AMS of ours just begun in Ready, its first message written, or refused
// by the chip. `type` is that message's.
static UcsiPpm* mock_our_ams_begun(TestOurs which, bool refused, uint8_t* type) {
    UcsiPpm* ppm;
    const uint32_t* pdos;
    if(which == TestOursSourceCaps) {
        ppm = mock_src_ready_with_a_new_list(&pdos);
    } else if(which == TestOursPrSwapToSink) {
        ppm = mock_src_ready_rp_1a5();
    } else {
        ppm = mock_snk_ready();
    }
    ppm->accept_dr_swap = true;
    ppm->accept_pr_swap = true;
    g_mock_time_ms += 30; // nothing of the last exchange still in flight
    if(refused) g_mock_fifos_nack_count = 1000;
    mock_txns_reset();
    switch(which) {
    case TestOursDrSwap:
        *type = PD_MSG_TYPE_DR_SWAP;
        (void)ucsi_ppm_pe_request_dr_swap(ppm, true);
        break;
    case TestOursPrSwapToSource:
        *type = PD_MSG_TYPE_PR_SWAP;
        (void)ucsi_ppm_pe_request_pr_swap_to_source(ppm);
        break;
    case TestOursRequest:
        *type = PD_MSG_TYPE_REQUEST_DATA;
        (void)ucsi_ppm_pe_request_renegotiate(ppm, 1000u);
        break;
    case TestOursPrSwapToSink:
        *type = PD_MSG_TYPE_PR_SWAP;
        (void)ucsi_ppm_pe_request_pr_swap_to_sink(ppm);
        break;
    default:
        *type = PD_MSG_TYPE_SOURCE_CAPS_DATA;
        break;
    }
    if(which == TestOursPrSwapToSink) {
        ucsi_ppm_tick(ppm);
        g_mock_time_ms += 25; // tSinkTx
    }
    if(ppm->tc_role_is_src) ucsi_ppm_tick(ppm);
    return ppm;
}

typedef struct {
    unsigned ours;
    unsigned answers;
    bool ours_before_answer;
} TestCrossing;

// What goes out over `ms`, each frame acknowledged a millisecond later; until
// 5 ms past our own.
static void watch_crossing(UcsiPpm* ppm, uint8_t ours, uint8_t answer, uint32_t ms, TestCrossing* seen) {
    uint32_t left = ms;
    while(left-- != 0u) {
        const int o = find_fifo_burst_by_msg_type(ours);
        const int a = find_fifo_burst_by_msg_type(answer);
        if(o >= 0) {
            seen->ours++;
            if(seen->answers == 0u && (a < 0 || o < a)) seen->ours_before_answer = true;
            if(left > 5u) left = 5u;
        }
        if(a >= 0) seen->answers++;
        mock_txns_reset();
        g_mock_time_ms++;
        if(o >= 0 || a >= 0) {
            simulate_tx_success(ppm);
        } else {
            ucsi_ppm_tick(ppm);
        }
    }
}

// The partner's message crosses the first message of an AMS of ours, refused
// by the chip or collided: the answer goes first, ours once after it.
static bool test_pe_answer_goes_before_our_crossed_first_message(void) {
    static const uint8_t theirs[] = {PD_MSG_TYPE_PR_SWAP, PD_MSG_TYPE_DR_SWAP, PD_MSG_TYPE_GET_SINK_CAP};
    static const uint8_t answers[] = {PD_MSG_TYPE_WAIT, PD_MSG_TYPE_WAIT, PD_MSG_TYPE_SINK_CAPS_DATA};
    for(unsigned which = 0u; which < TestOursCount; which++) {
        for(unsigned k = 0u; k < 2u * COUNT_OF(theirs); k++) {
            const bool refused = k < COUNT_OF(theirs);
            const unsigned t = k % COUNT_OF(theirs);
            uint8_t ours;
            UcsiPpm* ppm = mock_our_ams_begun((TestOurs)which, refused, &ours);
            TEST_ASSERT((find_fifo_burst_by_msg_type(ours) >= 0) == !refused);
            TEST_ASSERT(ppm->pe_state != (int)UcsiPpmPeSnkReady && ppm->pe_state != (int)UcsiPpmPeSrcReady);
            g_mock_fifos_nack_count = 0;
            mock_txns_reset();
            if(refused) {
                simulate_pd_message(ppm, theirs[t], NULL, 0);
            } else {
                simulate_collision_with_message(ppm, theirs[t], NULL, 0);
            }
            TestCrossing seen = {0};
            watch_crossing(ppm, ours, answers[t], 200u, &seen);
            TEST_ASSERT(seen.answers == 1u);
            TEST_ASSERT(seen.ours == 1u);
            TEST_ASSERT(!seen.ours_before_answer);
            TEST_ASSERT(ppm->pe_ams_started);
            TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);
            TEST_ASSERT((ppm->error_info & UCSI_PPM_ERR_CC_COMMUNICATION) == 0u);
            ucsi_ppm_free(ppm);
        }
    }
    return true;
}

// The source goes to SinkTxNG while our first message is unsent, a message of
// its own crossing it or not: the answer goes out, ours waits for SinkTxOk and
// then goes once.
static bool test_pe_unsent_first_message_waits_for_sink_tx_ok(void) {
    for(unsigned which = 0u; which <= TestOursRequest; which++) {
        for(unsigned k = 0u; k < 4u; k++) {
            const bool refused = (k & 1u) != 0u;
            const bool crossed = (k & 2u) != 0u;
            uint8_t ours;
            UcsiPpm* ppm = mock_our_ams_begun((TestOurs)which, refused, &ours);
            g_mock_fifos_nack_count = 0;
            mock_txns_reset();
            if(crossed && refused) {
                simulate_pd_message(ppm, PD_MSG_TYPE_PR_SWAP, NULL, 0);
            } else if(crossed) {
                simulate_collision_with_message(ppm, PD_MSG_TYPE_PR_SWAP, NULL, 0);
            } else if(!refused) {
                g_mock_fifos_nack_count = 1000;
                simulate_collision_alone(ppm);
                g_mock_fifos_nack_count = 0;
            }
            simulate_source_rp(ppm, 0b10u);
            TEST_ASSERT(!ucsi_ppm_tc_sink_tx_allowed(ppm));
            TestCrossing seen = {0};
            watch_crossing(ppm, ours, PD_MSG_TYPE_WAIT, 150u, &seen);
            TEST_ASSERT(seen.answers == (crossed ? 1u : 0u));
            TEST_ASSERT(seen.ours == 0u);
            TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
            TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);

            simulate_source_rp(ppm, 0b11u);
            watch_crossing(ppm, ours, PD_MSG_TYPE_WAIT, 150u, &seen);
            TEST_ASSERT(seen.ours == 1u);
            TEST_ASSERT(ppm->pe_ams_started);
            TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);
            ucsi_ppm_free(ppm);
        }
    }
    return true;
}

// A later request of the OPM's holds the one slot when ours is taken back: the
// later one stays, and the OPM hears that the earlier was lost; the same wish
// asked twice is one.
static bool test_pe_crossed_ams_does_not_displace_a_later_request(void) {
    for(unsigned k = 0u; k < 2u; k++) {
        uint8_t ours;
        UcsiPpm* ppm = mock_our_ams_begun(TestOursDrSwap, true, &ours);
        if(k == 0u) {
            TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
        } else {
            TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(ppm, true) == UcsiPpmStatusOk);
        }
        ppm->error_info = 0u;
        g_mock_fifos_nack_count = 0;
        mock_txns_reset();
        simulate_pd_message(ppm, PD_MSG_TYPE_PR_SWAP, NULL, 0);
        const uint8_t later = k == 0u ? PD_MSG_TYPE_PR_SWAP : PD_MSG_TYPE_DR_SWAP;
        TestCrossing seen = {0};
        watch_crossing(ppm, later, PD_MSG_TYPE_WAIT, 60u, &seen);
        TEST_ASSERT(seen.answers == 1u);
        TEST_ASSERT(seen.ours == 1u);
        TEST_ASSERT(((ppm->error_info & UCSI_PPM_ERR_CC_COMMUNICATION) != 0u) == (k == 0u));
        ucsi_ppm_free(ppm);
    }
    return true;
}

// A Request taken back while a later request holds the slot is asked again
// after it, and nothing is lost; one whose OPM was reset is not asked again.
static bool test_pe_request_taken_back_is_asked_again_after_a_later_one(void) {
    for(unsigned k = 0u; k < 2u; k++) {
        const bool orphaned = k != 0u;
        uint8_t ours;
        UcsiPpm* ppm = mock_our_ams_begun(TestOursRequest, true, &ours);
        if(orphaned) {
            ucsi_ppm_pe_opm_reset(ppm);
        } else {
            TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(ppm, true) == UcsiPpmStatusOk);
        }
        ppm->error_info = 0u;
        g_mock_fifos_nack_count = 0;
        mock_txns_reset();
        simulate_pd_message(ppm, PD_MSG_TYPE_PR_SWAP, NULL, 0);
        TestCrossing seen = {0};
        if(!orphaned) {
            watch_crossing(ppm, PD_MSG_TYPE_DR_SWAP, PD_MSG_TYPE_WAIT, 60u, &seen);
            TEST_ASSERT(seen.answers == 1u && seen.ours == 1u);
            simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
            TEST_ASSERT(ppm->pe_data_role_is_dfp);
            seen = (TestCrossing){0};
        }
        watch_crossing(ppm, ours, PD_MSG_TYPE_WAIT, 200u, &seen);
        TEST_ASSERT(seen.ours == (orphaned ? 0u : 1u));
        TEST_ASSERT(ppm->error_info == 0u);
        TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);
        ucsi_ppm_free(ppm);
    }
    return true;
}

// An advertisement taken back never reached the partner: with the old list
// set again there is nothing to send.
static bool test_pe_source_caps_taken_back_are_not_the_partners(void) {
    uint8_t ours;
    UcsiPpm* ppm = mock_our_ams_begun(TestOursSourceCaps, true, &ours);
    const UcsiPpmPdoList old = ppm->pe_src_caps_seen;
    g_mock_fifos_nack_count = 0;
    simulate_pd_message(ppm, PD_MSG_TYPE_PR_SWAP, NULL, 0);
    send_set_pdos(ppm, true, old.pdos, old.count);
    mock_txns_reset();
    TestCrossing seen = {0};
    watch_crossing(ppm, ours, PD_MSG_TYPE_WAIT, 60u, &seen);
    TEST_ASSERT(seen.ours == 0u);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);
    ucsi_ppm_free(ppm);
    return true;
}

// The collision past the last retry comes with the partner's message: it is
// answered and ours starts anew, no Soft_Reset for a frame taken back.
static bool test_pe_last_collision_with_a_message_is_no_give_up(void) {
    uint8_t ours;
    UcsiPpm* ppm = mock_our_ams_begun(TestOursDrSwap, false, &ours);
    for(unsigned i = 0u; i < 3u; i++) {
        mock_txns_reset();
        g_mock_time_ms++;
        simulate_collision_alone(ppm);
        TEST_ASSERT(find_fifo_burst_by_msg_type(ours) >= 0);
    }
    mock_txns_reset();
    g_mock_time_ms++;
    simulate_collision_with_message(ppm, PD_MSG_TYPE_PR_SWAP, NULL, 0);
    TEST_ASSERT(ppm->pe_state != (int)UcsiPpmPeWaitForSoftResetAccept);
    TestCrossing seen = {0};
    watch_crossing(ppm, ours, PD_MSG_TYPE_WAIT, 60u, &seen);
    TEST_ASSERT(seen.answers == 1u && seen.ours == 1u);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeWaitForDrSwapResponse);
    ucsi_ppm_free(ppm);
    return true;
}

// The product's preparation and a late worker eat into the time PE allows a
// PR_Swap's switch-on: the supply goes on by 225 ms from the PS_RDY, or not at
// all and the port recovers. The clock wraps on the way.
static bool test_pe_pr_swap_supply_prepared_too_long_gets_none(void) {
    unsigned on = 0u, none = 0u;
    for(uint32_t late_ms = 0u; late_ms <= 16u; late_ms += 4u) {
        for(uint32_t prepare_ms = 0u; prepare_ms <= 19u; prepare_ms++) {
            UcsiPpm* ppm = mock_snk_ready();
            ppm->config.source_rp_current = UcsiPpmRpCurrent3A;
            ppm->config.vbus_source_prepare = mock_vbus_source_prepare;
            g_mock_prepare_ok = true;
            g_mock_prepare_vbus_up = false;
            g_mock_prepare_ms = prepare_ms;
            g_mock_time_ms = 0u - 212u;
            TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
            simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
            mock_adc_lag(ppm, 50u, 2000u);
            g_mock_vbus_mv = 2000u;
            g_mock_regs[Fusb302RegStatus0] = 0x03u;
            g_mock_vbus_source_ons = 0u;
            const uint32_t start = g_mock_time_ms;
            mock_bare_rx(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
            for(unsigned i = 1u; i < 400u && g_mock_vbus_source_ons == 0u && ppm->tc_state != (int)UcsiPpmTcStateErrorRecovery; i++) {
                if(i == 145u) g_mock_vbus_mv = 600u;
                if(i == 198u) g_mock_time_ms += late_ms;
                mock_txns_reset();
                mock_step(ppm, 1u);
            }
            if(g_mock_vbus_source_ons != 0u) {
                on++;
                TEST_ASSERT(g_mock_vbus_source_at_ms - start < 225u);
            } else {
                none++;
                TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery);
            }
            g_mock_prepare_ms = 0u;
            ucsi_ppm_free(ppm);
        }
    }
    TEST_ASSERT(on != 0u && none != 0u);
    return true;
}

// The same at the end of tSrcRecover's maximum.
static bool test_pe_src_recover_supply_prepared_too_long_gets_none(void) {
    for(unsigned k = 0u; k < 2u; k++) {
        const uint32_t prepare_ms = k == 0u ? 2u : 15u;
        UcsiPpm* ppm = mock_src_recover_checking(false);
        ppm->config.vbus_source_prepare = mock_vbus_source_prepare;
        g_mock_prepare_ok = true;
        g_mock_prepare_vbus_up = false;
        g_mock_prepare_ms = prepare_ms;
        const uint32_t drained_at = ppm->pe_timer_start_ms;
        g_mock_regs[Fusb302RegStatus0] = 0x43u;
        while((uint32_t)(g_mock_time_ms - drained_at) < 980u) {
            mock_txns_reset();
            mock_step(ppm, 1u);
        }
        g_mock_regs[Fusb302RegStatus0] = 0x03u;
        for(unsigned i = 0u; i < 60u && g_mock_vbus_source_ons == 0u && ppm->pe_state == (int)UcsiPpmPeSrcRecover; i++) {
            mock_step(ppm, 1u);
        }
        g_mock_prepare_ms = 0u;
        TEST_ASSERT(g_mock_vbus_source_ons == (k == 0u ? 1u : 0u));
        TEST_ASSERT(k == 0u || ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery);
        ucsi_ppm_free(ppm);
    }
    return true;
}

// The product refuses every off while a leak keeps the discharge wanted
// between the switch-on's tries: the offs slow down to one a second all the
// same, across the ons that take, and the supply is not prepared for a
// switch-on that cannot be. The port torn down, an off is asked at once.
static bool test_pwr_refused_offs_slow_down_between_the_ons(void) {
    static const uint32_t ages[] = {0u, 50u};
    for(unsigned k = 0u; k < COUNT_OF(ages); k++) {
        UcsiPpm* ppm = mock_src_attach_leaking();
        ppm->config.vbus_read_age_ms = ages[k];
        ppm->config.vbus_source_prepare = mock_vbus_source_prepare;
        g_mock_prepare_ok = true;
        g_mock_prepare_vbus_up = false;
        g_mock_prepare_calls = 0u;
        // The attach gives up on its own long before; its clock is held.
        g_mock_discharge_off_refusals = 100000u;
        for(unsigned i = 0u; i < 5000u; i++) {
            ppm->tc_attach_wait_start_ms = g_mock_time_ms - 200u;
            mock_txns_reset();
            mock_step(ppm, 1u);
        }
        TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachWait);
        const unsigned offs = 100000u - g_mock_discharge_off_refusals;
        TEST_ASSERT(offs >= 11u && offs <= 17u);
        TEST_ASSERT(g_mock_prepare_calls <= offs + 1u);
        TEST_ASSERT(g_mock_vbus_source_ons == 0u);
        // Between the tries the bus is kept drained.
        TEST_ASSERT(g_mock_vbus_discharge_last);

        const unsigned before = g_mock_discharge_off_refusals;
        ucsi_ppm_pwr_teardown(ppm);
        TEST_ASSERT(g_mock_discharge_off_refusals == before - 1u);
        g_mock_discharge_off_refusals = 0u;
        mock_step(ppm, 10u);
        TEST_ASSERT(!g_mock_vbus_discharge_last);
        ucsi_ppm_free(ppm);
    }
    return true;
}

// The chip refuses our first message and is ready for it again when the source
// goes to SinkTxNG: nothing is written until SinkTxOk, then it goes once.
static bool test_pe_refused_first_message_is_not_written_at_sink_tx_ng(void) {
    for(unsigned which = 0u; which <= TestOursRequest; which++) {
        for(uint32_t gap_ms = 3u; gap_ms <= 7u; gap_ms++) {
            uint8_t ours;
            UcsiPpm* ppm = mock_our_ams_begun((TestOurs)which, true, &ours);
            g_mock_fifos_nack_count = 0;
            g_mock_time_ms += gap_ms;
            simulate_source_rp(ppm, 0b10u);
            TestCrossing seen = {0};
            watch_crossing(ppm, ours, PD_MSG_TYPE_WAIT, 150u, &seen);
            TEST_ASSERT(seen.ours == 0u);
            TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);

            simulate_source_rp(ppm, 0b11u);
            watch_crossing(ppm, ours, PD_MSG_TYPE_WAIT, 150u, &seen);
            TEST_ASSERT(seen.ours == 1u);
            TEST_ASSERT(ppm->pe_ams_started);
            TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);
            ucsi_ppm_free(ppm);
        }
    }
    return true;
}

// The Request that answers an advertisement is inside the source's AMS, which
// runs at SinkTxNG: refused by the chip, it is retried there, not taken back.
static bool test_pe_refused_answer_to_source_caps_goes_at_sink_tx_ng(void) {
    UcsiPpm* ppm = mock_snk_ready();
    g_mock_time_ms += 30;
    simulate_source_rp(ppm, 0b10u);
    const uint32_t caps = ucsi_ppm_pdo_fixed_source(5000, 3000, false, false, false, false);
    g_mock_fifos_nack_count = 1000;
    simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &caps, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    g_mock_fifos_nack_count = 0;
    mock_txns_reset();
    TestCrossing seen = {0};
    watch_crossing(ppm, PD_MSG_TYPE_REQUEST_DATA, PD_MSG_TYPE_WAIT, 15u, &seen);
    TEST_ASSERT(seen.ours == 1u);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    ucsi_ppm_free(ppm);
    return true;
}

// A Request of the OPM's that the source said Wait to, and a DR_Swap of the
// OPM's done before it is sent again: the Request is still the OPM's.
static UcsiPpm* mock_opm_request_waits_past_a_dr_swap(void) {
    UcsiPpm* ppm = mock_snk_ready();
    (void)send_set_power_level(ppm, false, 1000u);
    ack_command_completed(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_WAIT, NULL, 0);
    g_mock_time_ms += 30;
    send_set_uor_initiate(ppm, true);
    ack_command_completed(ppm);
    ucsi_ppm_tick(ppm);
    g_mock_time_ms += 2;
    simulate_tx_success(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    ppm->error_info = 0u;
    mock_txns_reset();
    return ppm;
}

static bool test_pe_waiting_request_keeps_its_owner_past_a_swap(void) {
    for(unsigned k = 0u; k < 2u; k++) {
        const bool reset = k == 0u;
        UcsiPpm* ppm = mock_opm_request_waits_past_a_dr_swap();
        TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkReady);
        TEST_ASSERT(ppm->pe_data_role_is_dfp);
        if(reset) mock_ppm_reset(ppm);
        TestCrossing seen = {0};
        watch_crossing(ppm, PD_MSG_TYPE_REQUEST_DATA, PD_MSG_TYPE_WAIT, 200u, &seen);
        TEST_ASSERT(seen.ours == (reset ? 0u : 1u));
        if(!reset) {
            simulate_pd_message(ppm, PD_MSG_TYPE_REJECT, NULL, 0);
            TEST_ASSERT(ppm->error_info == UCSI_PPM_ERR_CONTRACT_NEGOTIATION);
        }
        ucsi_ppm_free(ppm);
    }
    return true;
}

// The source holds SinkTxNG past tSinkRequest: the waiting Request and a
// DR_Swap asked for since both wait, with no spinning; the DR_Swap goes first,
// the Request after it, and nothing is reported lost. At SinkTxNG for good
// both are.
static bool test_pe_waiting_request_leaves_the_slot_to_a_later_command(void) {
    for(unsigned k = 0u; k < 2u; k++) {
        const bool for_good = k != 0u;
        UcsiPpm* ppm = mock_snk_ready();
        (void)send_set_power_level(ppm, false, 1000u);
        ack_command_completed(ppm);
        simulate_pd_message(ppm, PD_MSG_TYPE_WAIT, NULL, 0);
        simulate_source_rp(ppm, 0b10u);
        g_mock_time_ms += 30;
        send_set_uor_initiate(ppm, true);
        ack_command_completed(ppm);
        ppm->error_info = 0u;
        mock_txns_reset();
        const uint32_t end = g_mock_time_ms + (for_good ? 1500u : 200u);
        unsigned wakes = 0u;
        while(g_mock_time_ms < end) {
            const uint32_t next = ucsi_ppm_next_timeout_ms(ppm);
            if(next == UCSI_PPM_NO_TIMEOUT || next > end - g_mock_time_ms) break;
            wakes++;
            TEST_ASSERT(wakes < 60u);
            g_mock_time_ms += next;
            ucsi_ppm_tick(ppm);
        }
        TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_DR_SWAP) < 0);
        TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);
        TEST_ASSERT(ppm->error_info == (for_good ? UCSI_PPM_ERR_CC_COMMUNICATION : 0u));
        if(for_good) {
            TEST_ASSERT(ppm->pe_deferred_ams == 0u);
            TEST_ASSERT(!ppm->pe_snk_request_retry_pending);
        }

        simulate_source_rp(ppm, 0b11u);
        TestCrossing seen = {0};
        watch_crossing(ppm, PD_MSG_TYPE_DR_SWAP, PD_MSG_TYPE_REQUEST_DATA, 20u, &seen);
        TEST_ASSERT(seen.ours == (for_good ? 0u : 1u));
        TEST_ASSERT(seen.answers == 0u);
        if(!for_good) {
            TEST_ASSERT(ucsi_ppm_pe_next_timeout_ms(ppm) != 0u);
            simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
            seen = (TestCrossing){0};
            watch_crossing(ppm, PD_MSG_TYPE_REQUEST_DATA, PD_MSG_TYPE_WAIT, 20u, &seen);
            TEST_ASSERT(seen.ours == 1u);
            TEST_ASSERT(ppm->error_info == 0u);
        }
        ucsi_ppm_free(ppm);
    }
    return true;
}

// A Request waiting to go again ends with the contract it was to change, and
// the OPM that asked for it hears; one of the engine's own ends quietly, until
// the OPM asks for the very same.
static bool test_pe_waiting_request_ends_with_its_contract(void) {
    for(unsigned how = 0u; how < 3u; how++) {
        for(unsigned whose = 0u; whose < 3u; whose++) {
            UcsiPpm* ppm = mock_snk_ready();
            ppm->accept_pr_swap = true;
            if(whose == 0u) {
                TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1000u) == UcsiPpmStatusOk);
            } else {
                const uint32_t caps = ucsi_ppm_pdo_fixed_source(5000, 1500, true, false, true, true);
                simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &caps, 1);
            }
            simulate_pd_message(ppm, PD_MSG_TYPE_WAIT, NULL, 0);
            TEST_ASSERT(ppm->pe_snk_request_retry_pending);
            if(whose == 2u) {
                TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1500u) == UcsiPpmStatusOk);
            }
            ppm->error_info = 0u;
            uint16_t want = UCSI_PPM_ERR_CC_COMMUNICATION;
            if(how == 0u) {
                simulate_pd_message(ppm, PD_MSG_TYPE_SOFT_RESET, NULL, 0);
            } else if(how == 1u) {
                simulate_hard_reset_rx(ppm);
                want = UCSI_PPM_ERR_HARD_RESET;
            } else {
                simulate_pd_message(ppm, PD_MSG_TYPE_PR_SWAP, NULL, 0);
                simulate_tx_success(ppm);
                g_mock_vbus_mv = 0u;
                g_mock_regs[Fusb302RegStatus0] = 0x03u;
                simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
                for(unsigned i = 0u; i < 100u && ppm->pe_contract.in_place; i++) {
                    mock_step(ppm, 1u);
                }
                TEST_ASSERT(!ppm->pe_contract.in_place);
            }
            TEST_ASSERT(!ppm->pe_snk_request_retry_pending);
            TEST_ASSERT(ppm->error_info == (whose == 1u ? 0u : want));
            ucsi_ppm_free(ppm);
        }
    }
    return true;
}

// The first chunk of an extended message longer than one.
static void mock_chunk_of_a_long_message(UcsiPpm* ppm) {
    uint32_t obj[7] = {(1u << 15) | 60u}; // chunked, chunk 0, 60 bytes
    simulate_pd_message_extended(ppm, PD_EXT_MSG_TYPE_FW_UPDATE_REQUEST, obj, 7);
}

// The Not_Supported owed to the first chunk of a long message ends the
// partner's AMS 45 ms later: an AMS of ours asked for meanwhile, parked or
// new, a waiting Request included, starts after it.
static bool test_pe_our_ams_waits_for_the_answer_to_a_chunk(void) {
    for(unsigned which = 0u; which < TestOursCount; which++) {
        uint8_t ours;
        UcsiPpm* ppm = mock_our_ams_begun((TestOurs)which, true, &ours);
        g_mock_fifos_nack_count = 0;
        mock_txns_reset();
        mock_chunk_of_a_long_message(ppm);
        TestCrossing seen = {0};
        watch_crossing(ppm, ours, PD_MSG_TYPE_NOT_SUPPORTED, 150u, &seen);
        TEST_ASSERT(seen.answers == 1u);
        TEST_ASSERT(seen.ours == 1u);
        TEST_ASSERT(!seen.ours_before_answer);
        TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);
        ucsi_ppm_free(ppm);
    }
    for(unsigned k = 0u; k < 2u; k++) {
        UcsiPpm* ppm = mock_snk_ready();
        if(k != 0u) {
            TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1000u) == UcsiPpmStatusOk);
            simulate_pd_message(ppm, PD_MSG_TYPE_WAIT, NULL, 0);
            g_mock_time_ms += 70;
        }
        mock_txns_reset();
        mock_chunk_of_a_long_message(ppm);
        if(k == 0u) {
            TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(ppm, true) == UcsiPpmStatusOk);
        }
        // Woken by its own timers alone, with none spinning.
        const uint8_t ours = k == 0u ? PD_MSG_TYPE_DR_SWAP : PD_MSG_TYPE_REQUEST_DATA;
        const uint32_t start = g_mock_time_ms;
        unsigned wakes = 0u;
        while(find_fifo_burst_by_msg_type(ours) < 0) {
            const uint32_t next = ucsi_ppm_next_timeout_ms(ppm);
            TEST_ASSERT(next <= 60u);
            TEST_ASSERT(++wakes < 20u);
            g_mock_time_ms += next;
            ucsi_ppm_tick(ppm);
        }
        const int answer = find_fifo_burst_by_msg_type(PD_MSG_TYPE_NOT_SUPPORTED);
        TEST_ASSERT(answer >= 0 && answer < find_fifo_burst_by_msg_type(ours));
        TEST_ASSERT(g_mock_time_ms - start >= 45u && g_mock_time_ms - start < 80u);
        ucsi_ppm_free(ppm);
    }
    return true;
}

// The bus fails some of the switch-on's comparator readings: measured again
// inside the caller's bound, at an attach, after a Hard Reset and in a
// PR_Swap alike; with the bus gone for good that bound ends it.
static bool test_pwr_failed_reading_does_not_end_the_switch_on(void) {
    for(unsigned how = 0u; how < 3u; how++) {
        for(unsigned fails = 1u; fails <= 1000u; fails = fails < 3u ? fails + 1u : fails + 997u) {
            UcsiPpm* ppm;
            const uint8_t cc_rd = 0x03u;
            if(how == 0u) {
                ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
                ppm->config.source_rp_current = UcsiPpmRpCurrent3A;
                g_mock_time_ms = 0;
                g_mock_vbus_mv = 0u;
                simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
            } else if(how == 1u) {
                ppm = mock_src_recover_checking(false);
            } else {
                ppm = mock_snk_ready();
                ppm->config.source_rp_current = UcsiPpmRpCurrent3A;
                TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
                simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
                g_mock_vbus_mv = 0u;
                mock_bare_rx(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
            }
            g_mock_regs[Fusb302RegStatus0] = cc_rd;
            g_mock_vbus_source_ons = 0u;
            const uint32_t start = g_mock_time_ms;
            unsigned ticks = 0u;
            unsigned left = fails;
            while(g_mock_vbus_source_ons == 0u && ppm->tc_state != (int)UcsiPpmTcStateErrorRecovery && ppm->tc_state != (int)UcsiPpmTcStateUnattached &&
                  g_mock_time_ms - start < 1200u) {
                // The read of the switch-on's measurement alone fails.
                g_mock_read_fail_reg = Fusb302RegStatus0;
                g_mock_read_fail_count = left != 0u && ppm->cmp_running && ucsi_ppm_cmp_waiting(ppm, UcsiPpmCmpOwnerSourceOn) ? 1u : 0u;
                const unsigned armed = g_mock_read_fail_count;
                const uint32_t next = ucsi_ppm_next_timeout_ms(ppm);
                mock_txns_reset();
                mock_step(ppm, next < 5u ? next : 5u);
                left -= armed - g_mock_read_fail_count;
                g_mock_read_fail_count = 0u;
                TEST_ASSERT(++ticks < 2000u);
            }
            TEST_ASSERT(left < fails);
            TEST_ASSERT((g_mock_vbus_source_ons == 1u) == (fails < 1000u));
            g_mock_read_fail_reg = 0xFFu;
            ucsi_ppm_free(ppm);
        }
    }
    return true;
}

// The look that decides whether our supply came up fails on the bus: looked
// again, up to five times, before the port is torn down.
static bool test_pwr_failed_look_is_not_a_supply_that_is_down(void) {
    for(unsigned fails = 4u; fails <= 5u; fails++) {
        UcsiPpm* ppm = mock_attach(true);
        g_mock_regs[Fusb302RegStatus0] = 0x03u;
        g_mock_regs[Fusb302RegInterrupt] = 0u;
        g_mock_regs[Fusb302RegInterruptA] = 0u;
        g_mock_regs[Fusb302RegInterruptB] = 0u;
        ppm->pwr_vbus_up = false; // its edge lost
        ppm->pe_typec_only = true; // nor does PE look
        g_mock_vbus_mv = 5000u;
        mock_step(ppm, 280u - (g_mock_time_ms - ppm->pwr_on_at_ms));
        unsigned left = fails;
        for(unsigned i = 0u; i < 200u && !ppm->pwr_vbus_up && ppm->tc_state == (int)UcsiPpmTcStateAttachedSrc; i++) {
            if(left != 0u && ppm->cmp_running) {
                g_mock_read_fail_reg = Fusb302RegStatus0;
                g_mock_read_fail_count = 1u;
            }
            const unsigned armed = g_mock_read_fail_count;
            mock_txns_reset();
            mock_step(ppm, 2u);
            left -= armed - g_mock_read_fail_count;
            g_mock_read_fail_count = 0u;
        }
        TEST_ASSERT(ppm->pwr_vbus_up == (fails < 5u));
        TEST_ASSERT((ppm->tc_state == (int)UcsiPpmTcStateAttachedSrc) == (fails < 5u));
        g_mock_read_fail_reg = 0xFFu;
        ucsi_ppm_free(ppm);
    }
    return true;
}

// The end of a PR_Swap's switch-on, 150 ms of polling, a measurement's 20 ms
// and the product reading's 50 ms of age from the PS_RDY, to the millisecond:
// the last pass gives the supply 219 ms after it, and none at 220.
static bool test_pe_pr_swap_supply_limit_is_220_ms(void) {
    for(uint32_t last_ms = 219u; last_ms <= 220u; last_ms++) {
        UcsiPpm* ppm = mock_snk_ready();
        ppm->config.source_rp_current = UcsiPpmRpCurrent3A;
        TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
        simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
        mock_adc_lag(ppm, 50u, 2000u);
        g_mock_vbus_mv = 2000u;
        g_mock_regs[Fusb302RegStatus0] = 0x03u;
        g_mock_vbus_source_ons = 0u;
        const uint32_t start = g_mock_time_ms;
        mock_bare_rx(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
        while(g_mock_time_ms - start < 200u) {
            if(g_mock_time_ms - start == 145u) g_mock_vbus_mv = 600u;
            mock_txns_reset();
            mock_step(ppm, 1u);
        }
        // Every check done but the last, which is the one that is late.
        while(ppm->pwr_on_phase != (uint8_t)UcsiPpmPwrOnConfirming && g_mock_time_ms - start < last_ms) {
            mock_txns_reset();
            mock_step(ppm, 1u);
        }
        TEST_ASSERT(ppm->pwr_on_phase == (uint8_t)UcsiPpmPwrOnConfirming);
        while(!ucsi_ppm_cmp_cc_read_since(ppm, ppm->pwr_on_vbus_ok_at_ms, &(UcsiPpmPhyCcSample){0}) && g_mock_time_ms - start < last_ms) {
            g_mock_time_ms++;
            ucsi_ppm_tc_tick(ppm);
        }
        TEST_ASSERT(g_mock_vbus_source_ons == 0u);
        g_mock_time_ms = start + last_ms;
        mock_txns_reset();
        (ucsi_ppm_tick)(ppm);
        TEST_ASSERT(g_mock_vbus_source_ons == (last_ms == 219u ? 1u : 0u));
        TEST_ASSERT((ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery) == (last_ms == 220u));
        ucsi_ppm_free(ppm);
    }
    return true;
}

// The partner's message is in the FIFO, INT_N high, and its first read fails:
// our own first message, refused before, does not overtake the answer, nor is
// an AMS of ours begun meanwhile.
static bool test_pe_our_ams_waits_for_an_unread_message(void) {
    for(unsigned which = 0u; which <= 2u * TestOursRequest + 1u; which++) {
        const bool begun = (which & 1u) != 0u;
        uint8_t ours;
        UcsiPpm* ppm = mock_our_ams_begun((TestOurs)(which / 2u), true, &ours);
        ppm->config.gpio_read_fusb302_int = mock_gpio_read_int_n;
        if(!begun) {
            // Not asked for yet.
            ucsi_ppm_free(ppm);
            ppm = mock_snk_ready();
            ppm->config.gpio_read_fusb302_int = mock_gpio_read_int_n;
            g_mock_time_ms += 30;
        }
        g_mock_fifos_nack_count = 0;
        g_mock_time_ms += 6;
        g_mock_addr_nack_reg = Fusb302RegFifos;
        g_mock_addr_nack_count = 4;
        mock_txns_reset();
        simulate_pd_message(ppm, PD_MSG_TYPE_GET_SINK_CAP, NULL, 0);
        g_mock_regs[Fusb302RegInterruptB] = 0;
        if(!begun) {
            if(ours == PD_MSG_TYPE_DR_SWAP) {
                TEST_ASSERT(ucsi_ppm_pe_request_dr_swap(ppm, true) == UcsiPpmStatusOk);
            } else if(ours == PD_MSG_TYPE_PR_SWAP) {
                TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
            } else {
                TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1000u) == UcsiPpmStatusOk);
            }
        }
        TestCrossing seen = {0};
        watch_crossing(ppm, ours, PD_MSG_TYPE_SINK_CAPS_DATA, 60u, &seen);
        TEST_ASSERT(seen.answers == 1u);
        TEST_ASSERT(seen.ours == 1u);
        TEST_ASSERT(!seen.ours_before_answer);
        TEST_ASSERT(ppm->pe_hard_reset_counter == 0u);
        ucsi_ppm_free(ppm);
    }
    return true;
}

// The clock moves while the deadline of a waiting Request is worked out: at
// no point does the timeout wrap into "none".
static unsigned g_mock_clock_calls;
static unsigned g_mock_clock_jump_at;
static uint32_t mock_jumping_time_ms(void* ctx) {
    (void)ctx;
    if(++g_mock_clock_calls == g_mock_clock_jump_at) {
        g_mock_time_ms += 2u;
    }
    return g_mock_time_ms;
}

static bool test_pe_waiting_request_timeout_reads_the_clock_once(void) {
    for(unsigned at = 0u; at < 12u; at++) {
        for(uint32_t age = 98u; age <= 101u; age++) {
            UcsiPpm* ppm = mock_opm_request_waits_past_a_dr_swap();
            g_mock_time_ms = ppm->pe_snk_request_retry_at_ms + age;
            ppm->config.time_ms = mock_jumping_time_ms;
            g_mock_clock_calls = 0u;
            g_mock_clock_jump_at = at;
            TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) <= 2u);
            ppm->config.time_ms = mock_time_ms;
            ucsi_ppm_free(ppm);
        }
    }
    return true;
}

// The collision past the last retry, and the partner's message that won the
// bus cannot be read at first: no give-up is told before it is.
static bool test_prl_give_up_waits_for_an_unread_message(void) {
    uint8_t ours;
    UcsiPpm* ppm = mock_our_ams_begun(TestOursDrSwap, false, &ours);
    ppm->config.gpio_read_fusb302_int = mock_gpio_read_int_n;
    for(unsigned i = 0u; i < 3u; i++) {
        mock_txns_reset();
        g_mock_time_ms++;
        simulate_collision_alone(ppm);
        TEST_ASSERT(find_fifo_burst_by_msg_type(ours) >= 0);
    }
    mock_txns_reset();
    g_mock_time_ms++;
    g_mock_addr_nack_reg = Fusb302RegFifos;
    g_mock_addr_nack_count = 3;
    simulate_collision_with_message(ppm, PD_MSG_TYPE_GET_SINK_CAP, NULL, 0);
    g_mock_regs[Fusb302RegInterruptB] = 0;
    TEST_ASSERT(ppm->phy_unread);
    TEST_ASSERT(ppm->pe_state != (int)UcsiPpmPeWaitForSoftResetAccept);
    TestCrossing seen = {0};
    watch_crossing(ppm, ours, PD_MSG_TYPE_SINK_CAPS_DATA, 60u, &seen);
    TEST_ASSERT(seen.answers == 1u && seen.ours == 1u && !seen.ours_before_answer);
    TEST_ASSERT(ppm->pe_state != (int)UcsiPpmPeWaitForSoftResetAccept);
    ucsi_ppm_free(ppm);
    return true;
}

// The chip has Source_Capabilities for us and cannot be read: INT_N stuck low
// with every read good, or the read of the
// block or of the frame's head not begun. Read again every millisecond, with nothing sent and no deadline of PE
// or PRL asking for a tick; answered as soon as it is read, and past the limit
// the port starts over.
static bool test_tick_unread_chip_is_tried_again_then_the_port_starts_over(void) {
    for(unsigned how = 0u; how < 3u; how++) {
        for(uint32_t fails = 0u; fails <= 100u; fails = fails < 5u ? fails + 1u : fails + 95u) {
            UcsiPpm* ppm = mock_attach(false);
            ppm->config.gpio_read_fusb302_int = mock_gpio_read_int_n;
            const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
            const uint16_t header = make_partner_header_rev(PD_MSG_TYPE_SOURCE_CAPS_DATA, 1, g_test_partner_msg_id, UCSI_PPM_SPEC_REV_3_0);
            uint8_t stream[64];
            mock_fifo_load(stream, build_rx_stream(stream, FUSB302_RX_TOKEN_SOP, header, &pdo, 1));
            g_mock_regs[Fusb302RegInterruptA] = 0;
            g_mock_regs[Fusb302RegInterruptB] = 0;
            if(how == 0u) {
                g_mock_int_n_low = fails != 0u;
            } else {
                g_mock_addr_nack_reg = how == 2u ? Fusb302RegFifos : Fusb302RegInterruptA;
                g_mock_addr_nack_count = fails;
            }
            // Overdue, and not to be served meanwhile.
            ppm->pe_timer_start_ms = g_mock_time_ms - 10000u;
            const uint32_t start = g_mock_time_ms;
            ucsi_ppm_notify_fusb302_irq(ppm);
            mock_txns_reset();
            for(unsigned ticks = 0u; find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0 && ppm->tc_state != (int)UcsiPpmTcStateErrorRecovery; ticks++) {
                TEST_ASSERT(ticks <= UCSI_PPM_PHY_UNREAD_MAX_MS + 1u);
                if(ticks != 0u) {
                    const uint32_t next = ucsi_ppm_next_timeout_ms(ppm);
                    TEST_ASSERT(next == 1u);
                    g_mock_time_ms += next;
                    if(how == 0u && g_mock_time_ms - start == fails) g_mock_int_n_low = false;
                }
                mock_txns_reset();
                (ucsi_ppm_tick)(ppm);
            }
            TEST_ASSERT((ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery) == (fails == 100u));
            TEST_ASSERT(g_mock_time_ms - start == (fails == 100u ? UCSI_PPM_PHY_UNREAD_MAX_MS : fails));
            g_mock_int_n_low = false;
            ucsi_ppm_free(ppm);
        }
    }
    return true;
}

// A chip that takes the port's restart no better is tried at the slow pace.
static bool test_tick_dead_chip_is_tried_slowly(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ppm->config.gpio_read_fusb302_int = mock_gpio_read_int_n;
    g_mock_int_n_low = true;
    g_mock_write_fail_count = 1000000;
    g_mock_addr_nack_reg = Fusb302RegInterruptA;
    g_mock_addr_nack_count = 1000000;
    ucsi_ppm_notify_fusb302_irq(ppm);
    run_wakeups(ppm, 60u);
    TEST_ASSERT(ppm->tc_state != (int)UcsiPpmTcStateAttachedSnk);
    run_wakeups(ppm, 2000u);
    const unsigned left = g_mock_addr_nack_count;
    run_wakeups(ppm, 10000u);
    TEST_ASSERT(left - g_mock_addr_nack_count <= 101u);
    ucsi_ppm_free(ppm);
    return true;
}

// A read that empties what it reads is cut, or the block comes back all ones:
// nobody knows what was lost, and the port starts over in the same tick, with
// nothing sent on what we knew. Without a session the detection starts over.
static bool test_tick_a_cut_read_starts_the_port_over(void) {
    for(unsigned how = 0u; how < 4u; how++) {
        for(unsigned where = 0u; where < 5u; where++) {
            if(how >= 2u && where == 4u) continue; // no frames there
            uint8_t ours;
            UcsiPpm* ppm = where == 0u ? mock_snk_ready() :
                           where == 1u ? mock_src_ready_two_pdos() :
                           where == 2u ? mock_our_ams_begun(TestOursDrSwap, false, &ours) :
                           where == 3u ? mock_our_ams_begun(TestOursPrSwapToSource, true, &ours) :
                                         mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
            ppm->config.gpio_read_fusb302_int = mock_gpio_read_int_n;
            g_mock_fifos_nack_count = 0;
            g_mock_time_ms += 30;
            mock_txns_reset();
            if(how != 1u) {
                g_mock_read_fail_reg = how == 0u ? Fusb302RegInterruptA : Fusb302RegFifos;
                g_mock_read_fail_count = 1;
                g_mock_read_fail_after = 3;
                g_mock_read_fail_skip = how == 3u ? 1u : 0u;
            } else {
                for(uint8_t reg = Fusb302RegInterruptA; reg <= Fusb302RegInterrupt; ++reg) {
                    g_mock_regs[reg] = 0xFFu;
                }
            }
            if(how == 1u) {
                ucsi_ppm_notify_fusb302_irq(ppm);
                (ucsi_ppm_tick)(ppm);
            } else {
                const uint32_t pdo = ucsi_ppm_pdo_fixed_source(5000, 2500, true, false, true, true);
                simulate_pd_message(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, &pdo, 1);
            }
            TEST_ASSERT(ppm->tc_state == (where == 4u ? (int)UcsiPpmTcStateUnattached : (int)UcsiPpmTcStateErrorRecovery));
            TEST_ASSERT(!ppm->pe_contract.in_place);
            TEST_ASSERT(!ppm->phy_lost && !ppm->phy_unread);
            for(size_t i = 0u; i < g_mock_txn_count; i++) {
                TEST_ASSERT(!mock_txn_is_tx_frame(&g_mock_txns[i]));
            }
            const Fusb302ResetRegBits sw_reset = {.sw_reset = 1};
            TEST_ASSERT(mock_any_write_to(Fusb302RegReset, *(const uint8_t*)&sw_reset));
            ucsi_ppm_free(ppm);
        }
    }
    return true;
}

// Our Accept to a 9 V Request, to a DR_Swap or to a PR_Swap to sink collided,
// and the interrupt block that says so cannot be read, INT_N low: nothing is
// moved on the presumption that it went out. The block read, it is retried;
// never read, the port starts over.
static bool test_pe_no_presumed_accept_with_its_verdict_unread(void) {
    for(unsigned k = 0u; k < 9u; k++) {
        const unsigned what = k % 3u;
        const unsigned how = k / 3u; // served late, unread since before the deadline, dead for good
        UcsiPpm* ppm = what == 0u ? mock_src_ready_two_pdos() : what == 1u ? mock_snk_ready() : mock_src_ready_rp_1a5();
        if(what == 0u) {
            const uint32_t rdo = make_request_rdo(2, 1000);
            simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
        } else if(what == 1u) {
            ppm->accept_dr_swap = true;
            simulate_pd_message(ppm, PD_MSG_TYPE_DR_SWAP, NULL, 0);
        } else {
            mock_set_vbus_above_safe0v(true);
            simulate_pd_message(ppm, PD_MSG_TYPE_PR_SWAP, NULL, 0);
        }
        const uint32_t at = ppm->prl_tx_inflight_at_ms;
        const bool dfp = ppm->pe_data_role_is_dfp;
        const uint32_t due = what == 1u ? 15u : 46u;
        g_mock_time_ms = at + (how == 1u ? due - 3u : due);
        mock_txns_reset();
        ppm->config.gpio_read_fusb302_int = mock_gpio_read_int_n;
        g_mock_int_n_low = true;
        g_mock_regs[Fusb302RegInterrupt] = 1u << 1; // I_COLLISION
        g_mock_regs[Fusb302RegInterruptA] = 0;
        g_mock_regs[Fusb302RegInterruptB] = 0;
        g_mock_addr_nack_reg = Fusb302RegInterruptA;
        g_mock_addr_nack_count = 100000;
        ucsi_ppm_notify_fusb302_irq(ppm);
        (ucsi_ppm_tick)(ppm);
        if(how == 1u) run_wakeups(ppm, 8u);
        if(how != 2u) {
            TEST_ASSERT(g_mock_vbus_mv == 5000u && ppm->pe_data_role_is_dfp == dfp && (what == 1u || g_mock_vbus_source_last));
            TEST_ASSERT(!ppm->pe_src_supply_commanded || what == 1u);
            TEST_ASSERT(ppm->phy_unread);
            g_mock_addr_nack_count = 0;
            for(unsigned i = 0u; i < 200u && find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) < 0; i++) {
                g_mock_time_ms++;
                g_mock_int_n_low = false; // by the read below
                (ucsi_ppm_tick)(ppm);
                g_mock_regs[Fusb302RegInterrupt] = 0;
            }
            TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) >= 0);
            TEST_ASSERT(g_mock_vbus_mv == 5000u && ppm->pe_data_role_is_dfp == dfp);
        } else {
            const uint32_t from = g_mock_time_ms;
            while(ppm->tc_state != (int)UcsiPpmTcStateErrorRecovery) {
                TEST_ASSERT(!ppm->pe_src_supply_commanded && ppm->pe_data_role_is_dfp == dfp);
                g_mock_time_ms += ucsi_ppm_next_timeout_ms(ppm);
                (ucsi_ppm_tick)(ppm);
                TEST_ASSERT(g_mock_time_ms - from <= UCSI_PPM_PHY_UNREAD_MAX_MS);
            }
            TEST_ASSERT(g_mock_time_ms - from == UCSI_PPM_PHY_UNREAD_MAX_MS);
        }
        ucsi_ppm_free(ppm);
    }
    return true;
}

// The other ways to an unread or a lost chip: a frame thrown away for its
// token, a failed look at whether another frame follows, a bus that hangs for longer
// than the limit in one read; and a loss during ErrorRecovery adds nothing.
static bool test_tick_unread_and_lost_corner_cases(void) {
    UcsiPpm* ppm = mock_snk_ready();
    uint8_t stream[64];
    mock_fifo_load(stream, build_rx_stream(stream, 0u, 0u, NULL, 0)); // no SOP token
    simulate_message_rx_event(ppm);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery);

    const uint32_t start = ppm->tc_error_recovery_start_ms;
    g_mock_time_ms += 5;
    ppm->phy_lost = true;
    (ucsi_ppm_tick)(ppm);
    TEST_ASSERT(ppm->tc_error_recovery_start_ms == start);
    // Given up before, a chip unread anew is tried soon again.
    TEST_ASSERT(ppm->phy_given_up);
    g_mock_addr_nack_reg = Fusb302RegInterruptA;
    g_mock_addr_nack_count = 1;
    ucsi_ppm_notify_fusb302_irq(ppm);
    (ucsi_ppm_tick)(ppm);
    TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) == 1u);
    ucsi_ppm_free(ppm);

    ppm = mock_snk_ready();
    ppm->config.gpio_read_fusb302_int = mock_gpio_read_int_n;
    g_mock_time_ms += 30;
    g_mock_read_fail_reg = Fusb302RegStatus1;
    g_mock_read_fail_count = 1;
    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SINK_CAP, NULL, 0);
    g_mock_regs[Fusb302RegInterruptB] = 0;
    TEST_ASSERT(ppm->phy_unread);
    mock_txns_reset();
    run_wakeups(ppm, 2u);
    TEST_ASSERT(!ppm->phy_unread);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SINK_CAPS_DATA) >= 0);
    ucsi_ppm_free(ppm);

    ppm = mock_snk_ready();
    g_mock_addr_nack_reg = Fusb302RegInterruptA;
    g_mock_addr_nack_count = 1;
    g_mock_addr_nack_ms = 1000u;
    ucsi_ppm_notify_fusb302_irq(ppm);
    (ucsi_ppm_tick)(ppm);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery);
    ucsi_ppm_free(ppm);
    return true;
}

// A chip read to the end lost nothing, however late the worker came to it: the
// message is answered at any age. Until the port has started over the next try
// is never further than a millisecond.
static bool test_tick_unread_chip_read_late_is_answered(void) {
    static const uint32_t late_ms[] = {1u, 49u, 50u, 51u, 99u, 100u, 101u, 151u};
    for(unsigned i = 0u; i < 2u * COUNT_OF(late_ms); i++) {
        const uint32_t late = late_ms[i / 2u];
        const bool again = (i & 1u) != 0u; // still unread then
        UcsiPpm* ppm = mock_snk_ready();
        ppm->config.gpio_read_fusb302_int = mock_gpio_read_int_n;
        g_mock_time_ms += 30;
        g_mock_addr_nack_reg = Fusb302RegInterruptA;
        g_mock_addr_nack_count = again ? 2 : 1;
        const uint32_t start = g_mock_time_ms;
        mock_txns_reset();
        simulate_pd_message(ppm, PD_MSG_TYPE_GET_SINK_CAP, NULL, 0);
        while(g_mock_time_ms - start < late) {
            g_mock_time_ms++;
            TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) == 0u);
        }
        (ucsi_ppm_tick)(ppm);
        if(!again) {
            TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SINK_CAPS_DATA) >= 0);
            TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateAttachedSnk);
        } else {
            TEST_ASSERT((ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery) == (late >= UCSI_PPM_PHY_UNREAD_MAX_MS));
            if(late == 49u) {
                g_mock_time_ms++;
                TEST_ASSERT(ucsi_ppm_next_timeout_ms(ppm) == 0u);
            }
        }
        ucsi_ppm_free(ppm);
    }
    return true;
}

static uint32_t g_mock_irq_age_us;
static uint32_t mock_irq_age_us(void* ctx) {
    (void)ctx;
    return g_mock_irq_age_us;
}

// The time our supply has after the partner's PS_RDY runs from when the chip
// told of it, not from when it was read: VBUS under vSafe0V only 220 ms after
// it gives no supply, with the read refused at first, slow, or the worker late.
// With VBUS down in time the swap goes on.
static bool test_pe_pr_swap_ps_rdy_read_late_gets_no_more_time(void) {
    for(unsigned how = 0u; how < 4u; how++) {
        for(unsigned slow = 0u; slow < 2u; slow++) {
            UcsiPpm* ppm = mock_snk_ready();
            ppm->config.source_rp_current = UcsiPpmRpCurrent3A;
            ppm->config.gpio_read_fusb302_int = mock_gpio_read_int_n;
            ppm->config.irq_age_us = mock_irq_age_us;
            g_mock_irq_age_us = 0u;
            TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
            simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
            mock_adc_lag(ppm, 50u, 2000u);
            g_mock_vbus_mv = 2000u;
            g_mock_regs[Fusb302RegStatus0] = 0x03u;
            g_mock_vbus_source_ons = 0u;
            const uint32_t start = g_mock_time_ms;
            const uint32_t late = how == 0u ? 0u : 95u;
            if(how == 1u) {
                // The frame's read refused, tried again 95 ms later.
                g_mock_addr_nack_reg = Fusb302RegFifos;
                g_mock_addr_nack_count = 1;
            } else if(how == 2u) {
                // The same, the refusal itself taking 40 ms of it.
                g_mock_addr_nack_reg = Fusb302RegFifos;
                g_mock_addr_nack_count = 1;
                g_mock_addr_nack_ms = 40u;
            } else if(how == 3u) {
                g_mock_time_ms += late;
                g_mock_irq_age_us = late * 1000u;
            }
            mock_bare_rx(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
            g_mock_irq_age_us = 0u;
            if(g_mock_time_ms - start < late) g_mock_time_ms = start + late;
            while(g_mock_time_ms - start < 400u && g_mock_vbus_source_ons == 0u && ppm->tc_state != (int)UcsiPpmTcStateErrorRecovery) {
                if(g_mock_time_ms - start >= (slow != 0u ? 220u : 100u)) g_mock_vbus_mv = 600u;
                mock_txns_reset();
                mock_step(ppm, 1u);
            }
            TEST_ASSERT(g_mock_vbus_source_ons == (slow != 0u ? 0u : 1u));
            TEST_ASSERT(g_mock_time_ms - start <= 226u);
            ucsi_ppm_free(ppm);
        }
    }
    return true;
}

// tPSSourceOff may run out anywhere in 750..920 ms from when the chip told of
// the Accept, received or of ours delivered. A PS_RDY read before 900 ms, the
// tick not having seen the timer out, goes on. One read later gives no supply,
// however old the stamp it is read under: that may be of another interrupt.
static bool test_pe_pr_swap_ps_rdy_past_ps_source_off_gives_no_supply(void) {
    static const struct {
        uint16_t accept_lag; // the Accept or its GoodCRC read that late
        uint16_t edge; // the PS_RDY came, from the Accept
        uint16_t lag; // and was read that much later
        bool ok;
    } cases[] = {
        {0u, 799u, 0u, true},
        {0u, 799u, 2u, true},
        {0u, 899u, 0u, true},
        {10u, 899u, 0u, true},
        {0u, 900u, 0u, false},
        {10u, 900u, 0u, false},
        {0u, 799u, 101u, false},
        {0u, 799u, 126u, false},
        {0u, 950u, 0u, false},
    };
    for(unsigned ours = 0u; ours < 2u; ours++) {
        for(unsigned i = 0u; i < COUNT_OF(cases); i++) {
            UcsiPpm* ppm = mock_snk_ready();
            ppm->config.source_rp_current = UcsiPpmRpCurrent3A;
            ppm->config.irq_age_us = mock_irq_age_us;
            g_mock_irq_age_us = 0u;
            if(ours != 0u) {
                simulate_pd_message(ppm, PD_MSG_TYPE_PR_SWAP, NULL, 0);
                g_mock_time_ms += 5u; // the Accept on its way
            } else {
                TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
            }
            const uint32_t start = g_mock_time_ms;
            g_mock_time_ms += cases[i].accept_lag;
            g_mock_irq_age_us = cases[i].accept_lag * 1000u;
            if(ours != 0u) {
                simulate_tx_success(ppm);
            } else {
                simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
            }
            TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSnkWaitForSourceOff);
            mock_adc_lag(ppm, 50u, 0u);
            g_mock_vbus_mv = 0u;
            g_mock_regs[Fusb302RegStatus0] = 0x03u;
            g_mock_vbus_source_ons = 0u;
            g_mock_time_ms = start + cases[i].edge + cases[i].lag;
            g_mock_irq_age_us = cases[i].lag * 1000u;
            mock_bare_rx(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
            g_mock_irq_age_us = 0u;
            TEST_ASSERT((ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery) == !cases[i].ok);
            for(unsigned j = 0u; j < 200u && g_mock_vbus_source_ons == 0u && cases[i].ok; j++) {
                mock_txns_reset();
                mock_step(ppm, 1u);
            }
            TEST_ASSERT(g_mock_vbus_source_ons == (cases[i].ok ? 1u : 0u));
            ucsi_ppm_free(ppm);
        }
    }
    return true;
}

// The PR_Swap, the GoodCRC of our Accept and the PS_RDY read under one stamp,
// older than the Accept: the PS_RDY is in time.
static bool test_pe_pr_swap_ps_rdy_under_a_stamp_older_than_the_accept(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ppm->config.irq_age_us = mock_irq_age_us;
    g_mock_irq_age_us = 10000u;
    simulate_pd_message(ppm, PD_MSG_TYPE_PR_SWAP, NULL, 0);
    simulate_tx_success(ppm);
    TEST_ASSERT(ppm->pe_timer_start_ms == g_mock_time_ms);
    mock_bare_rx(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    g_mock_irq_age_us = 0u;
    TEST_ASSERT(ppm->tc_state != (int)UcsiPpmTcStateErrorRecovery);
    ucsi_ppm_free(ppm);
    return true;
}

// PR_Swap to source with a reading as old as the product says, the
// partner's VBUS at 0.6 V only 140 ms after its PS_RDY: with 40 ms our supply
// goes on; with 100 ms or 160 ms it would go on past 225 ms, too late to be
// up within tNewSRC (275 ms), so the swap ends in Error Recovery with none.
static bool test_pe_pr_swap_to_source_bounded_by_tnewsrc(void) {
    static const uint16_t ages[] = {40u, 100u, 160u};
    for(unsigned k = 0u; k < 3u; k++) {
        UcsiPpm* ppm = mock_snk_ready();
        ppm->config.source_rp_current = UcsiPpmRpCurrent3A;
        TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
        simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
        mock_adc_lag(ppm, ages[k], 2000u);
        g_mock_vbus_mv = 2000u;
        g_mock_regs[Fusb302RegStatus0] = 0x03u;
        g_mock_vbus_source_ons = 0u;
        const uint32_t start = g_mock_time_ms;
        mock_bare_rx(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
        for(unsigned i = 1u; i < 400u && g_mock_vbus_source_ons == 0u && ppm->tc_state != (int)UcsiPpmTcStateErrorRecovery; i++) {
            if(i == 140u) {
                g_mock_vbus_mv = 600u;
            }
            mock_txns_reset();
            mock_step(ppm, 1u);
        }
        if(k == 0u) {
            TEST_ASSERT(g_mock_vbus_source_ons == 1u);
        } else {
            TEST_ASSERT(g_mock_vbus_source_ons == 0u);
            TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery);
        }
        TEST_ASSERT(g_mock_vbus_source_ons == 0u || g_mock_vbus_source_at_ms - start <= 225u);
        ucsi_ppm_free(ppm);
    }
    return true;
}

static bool test_pwr_reading_age_counts_from_the_bus_back_under(void) {
    // The drain after a Hard Reset.
    UcsiPpm* ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    ppm->config.source_rp_current = UcsiPpmRpCurrent3A;
    ppm->config.vbus_read_mv = mock_vbus_read_mv;
    g_mock_time_ms = 0;
    g_mock_vbus_mv = 0u;
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
    g_mock_regs[Fusb302RegStatus0] = 0x03u;
    mock_step(ppm, 150u);
    for(unsigned i = 0u; i < 10u && g_mock_vbus_source_ons == 0u; i++) {
        mock_step(ppm, 2u);
    }
    TEST_ASSERT(g_mock_vbus_source_ons == 1u);
    simulate_vbus_changed(ppm, true);
    simulate_hard_reset_rx(ppm);
    mock_step(ppm, 30u);
    g_mock_vbus_mv = 600u;
    mock_adc_lag(ppm, MOCK_ADC_ROUND_MS, 600u);
    simulate_vbus_changed(ppm, false);
    g_mock_regs[Fusb302RegStatus0] = 0x03u;
    mock_bus_up_and_back(ppm, &ppm->pwr_drain_below, &ppm->pwr_drain_below_since_ms, 10u, 20u);
    for(unsigned i = 0u; i < 100u && !ppm->pe_src_recover_drained; i++) {
        mock_step(ppm, 1u);
    }
    TEST_ASSERT(!ppm->pe_src_recover_drained);
    ucsi_ppm_free(ppm);

    // The switch-on at attach.
    ppm = mock_make_ppm_with_mode(UcsiPpmCcModeDrp, false);
    ppm->config.source_rp_current = UcsiPpmRpCurrent3A;
    g_mock_time_ms = 0;
    g_mock_vbus_mv = 600u;
    mock_adc_lag(ppm, MOCK_ADC_ROUND_MS, 600u);
    simulate_toggle_done(ppm, FUSB302_STATUS1A_TOGSS_SRCON_CC1);
    g_mock_regs[Fusb302RegStatus0] = 0x03u;
    mock_step(ppm, 140u);
    // Up as the wait ends, seen by the measurement after it.
    mock_bus_up_and_back(ppm, &ppm->pwr_on_below, &ppm->pwr_on_below_since_ms, 30u, 15u);
    for(unsigned i = 0u; i < 100u && g_mock_vbus_source_ons == 0u; i++) {
        mock_step(ppm, 1u);
    }
    TEST_ASSERT(g_mock_vbus_source_ons == 0u);
    ucsi_ppm_free(ppm);
    return true;
}

// PR_Swap to source: the partner's VBUS read at 0.6 V after its PS_RDY is
// off, and our supply goes on.
static bool test_pe_pr_swap_to_source_takes_0v6_by_the_reading(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ppm->config.source_rp_current = UcsiPpmRpCurrent3A;
    ppm->config.vbus_read_mv = mock_vbus_read_mv;
    TEST_ASSERT(ucsi_ppm_pe_request_pr_swap_to_source(ppm) == UcsiPpmStatusOk);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    g_mock_vbus_mv = 600u;
    g_mock_regs[Fusb302RegStatus0] = 0x03u;
    g_mock_vbus_source_ons = 0u;
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    mock_pr_swap_until_supply(ppm);
    TEST_ASSERT(g_mock_vbus_source_ons == 1u);
    ucsi_ppm_free(ppm);
    return true;
}

#define TEST_ENTRY(f) {#f, f}

// PD R3.2 Table 7.1: a message with no place in the AMS under way, once our
// first message in it was acknowledged, is a Soft_Reset, left unanswered.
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

// PD R3.2 §9.2.5.1.1: with the first message of our AMS not yet
// acknowledged, the partner's message is handled as from Ready and answered,
// and ours goes out again once the partner's AMS is over.
static bool test_pe_partner_message_before_our_ams_started_is_handled_as_in_ready(void) {
    UcsiPpm* ppm = mock_snk_ready();
    TEST_ASSERT(ucsi_ppm_pe_request_renegotiate(ppm, 1000u) == UcsiPpmStatusOk);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);
    TEST_ASSERT(ppm->prl_tx_inflight_valid); // the Request, no verdict yet
    mock_txns_reset();

    simulate_pd_message(ppm, PD_MSG_TYPE_GET_SINK_CAP, NULL, 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOFT_RESET) < 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SINK_CAPS_DATA) >= 0);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) < 0);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept);

    mock_txns_reset();
    simulate_tx_success(ppm);
    TEST_ASSERT(count_fifo_bursts_by_msg_type(PD_MSG_TYPE_REQUEST_DATA) == 1u);

    ucsi_ppm_free(ppm);
    return true;
}

// Get_Source_Cap inside a contract: the advertisement goes out and the
// Request is awaited as at the first one; nothing in SenderResponse is a
// Hard Reset (PD R3.2 §9.2.3.3).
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
    g_mock_time_ms += 30; // tSrcTransition: supply off, VBUS already low
    ucsi_ppm_tick(ppm);
    g_mock_time_ms += 60; // the settle after Rd
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSrcWaitSourceOn);
    mock_txns_reset();

    simulate_tx_retry_fail(ppm);
    TEST_ASSERT(ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_SOFT_RESET) < 0);

    ucsi_ppm_free(ppm);
    return true;
}

// VBUS that never comes up on our side of the swap is Error Recovery too
// (docs/policy-engine.md §5).
static bool test_pe_pr_swap_snk_source_on_timeout_is_error_recovery(void) {
    UcsiPpm* ppm = mock_snk_ready();
    ucsi_ppm_pe_request_pr_swap_to_source(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_ACCEPT, NULL, 0);
    g_mock_vbus_mv = 0u; // the partner's supply is off
    g_mock_vbus_source_dead = true; // and ours never comes up
    mock_pr_swap_partner_rd(ppm);
    simulate_pd_message(ppm, PD_MSG_TYPE_PS_RDY, NULL, 0);
    mock_pr_swap_until_supply(ppm);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPePrSwapSnkSourceOn);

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
// rather than a Soft_Reset, which PD R3.2 §9.2.20 forbids here.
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
// nothing (docs/policy-engine.md §4); at R3.0 it is Not_Supported.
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

    g_mock_time_ms += 30; // the verdict window and part of tSrcTransition
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_mock_psu_calls == 0);

    g_mock_time_ms += 15;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_mock_psu_calls == 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_src_supply_waits_while_the_accept_is_unwritten(void) {
    UcsiPpm* ppm = mock_attach(true);
    mock_txns_reset();
    g_mock_fifos_nack_count = 100;
    const uint32_t rdo = make_request_rdo(1u, 3000u);
    simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply);
    for(unsigned i = 0; i < 9u; i++) {
        g_mock_time_ms += 5;
        ucsi_ppm_tick(ppm);
    }
    TEST_ASSERT(ppm->prl_tx_refused);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) < 0);
    TEST_ASSERT(g_mock_psu_calls == 0);

    g_mock_fifos_nack_count = 0;
    g_mock_time_ms += 5;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(find_fifo_burst_by_msg_type(PD_MSG_TYPE_ACCEPT) >= 0);
    g_mock_time_ms += TEST_PE_TX_VERDICT_MS + TEST_PE_SRC_TRANSITION_MS - 1u;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_mock_psu_calls == 0);
    g_mock_time_ms += 1;
    ucsi_ppm_tick(ppm);
    TEST_ASSERT(g_mock_psu_calls == 1);

    ucsi_ppm_free(ppm);
    return true;
}

static bool test_pe_src_supply_survives_a_clock_step_inside_the_tick(void) {
    const uint32_t wait_ms = TEST_PE_TX_VERDICT_MS + TEST_PE_SRC_TRANSITION_MS;
    for(uint32_t at = 0u; at < wait_ms; at++) {
        UcsiPpm* ppm = mock_attach(true);
        const uint32_t rdo = make_request_rdo(1u, 3000u);
        simulate_pd_message(ppm, PD_MSG_TYPE_REQUEST_DATA, &rdo, 1);
        const uint32_t written_at = ppm->prl_tx_inflight_at_ms;

        g_mock_time_ms += at;
        g_mock_time_step_ms = 1;
        ucsi_ppm_pe_tick(ppm);
        g_mock_time_step_ms = 0;
        if(g_mock_psu_calls > 0) {
            TEST_ASSERT((uint32_t)(g_mock_psu_at_ms - written_at) >= wait_ms);
        }
        ucsi_ppm_free(ppm);
    }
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
    simulate_tx_success(ppm); // PS_RDY
    TEST_ASSERT(ppm->pe_state == (int)UcsiPpmPeSrcReady);

    ucsi_ppm_free(ppm);
    return true;
}

// An answer of ours spoken over, no verdict and another question in its
// place: the AMS is cut short, a Soft_Reset, and the question goes
// unanswered (docs/protocol.md §4).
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

// PD R3.2 §7.1: an advertisement inside a contract that draws no GoodCRC is
// a Soft_Reset, the pair being Connected; the first one at attach is repeated.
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

// Type-C R2.5 §4.5.2.2.8.2: Attached.SRC only with VBUS at vSafe0V. Until
// then our VBUS stays off, the product's discharge path is on and the tick
// polls.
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
    TEST_ENTRY(test_alloc_returns_nonnull),
    TEST_ENTRY(test_free_null_is_noop),
    TEST_ENTRY(test_free_auto_deinit),

    TEST_ENTRY(test_init_null_args),
    TEST_ENTRY(test_init_double),
    TEST_ENTRY(test_init_validates_callbacks),
    TEST_ENTRY(test_init_refuses_an_empty_identity),
    TEST_ENTRY(test_init_refuses_pdo_lists_set_pdos_refuses),
    TEST_ENTRY(test_init_validates_i2c_addr),
    TEST_ENTRY(test_init_validates_pdo),
    TEST_ENTRY(test_init_validates_power_source),
    TEST_ENTRY(test_init_validates_disabled_mode),
    TEST_ENTRY(test_deinit_before_init),
    TEST_ENTRY(test_deinit_then_reinit),
    TEST_ENTRY(test_reset_before_init),

    TEST_ENTRY(test_register_read_before_init),
    TEST_ENTRY(test_register_read_null),
    TEST_ENTRY(test_register_read_bounds),
    TEST_ENTRY(test_register_read_version),
    TEST_ENTRY(test_register_read_zeros),

    TEST_ENTRY(test_register_write_before_init),
    TEST_ENTRY(test_register_write_bounds),
    TEST_ENTRY(test_register_write_readonly_zones),
    TEST_ENTRY(test_register_write_reserved),
    TEST_ENTRY(test_register_write_reserved_span),
    TEST_ENTRY(test_register_write_control),
    TEST_ENTRY(test_register_write_msg_out),
    TEST_ENTRY(test_reset_clears_regfile),

    TEST_ENTRY(test_pdo_fixed_source_5v),
    TEST_ENTRY(test_pdo_fixed_sink_5v),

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
    TEST_ENTRY(test_cmd_ack_cc_ci_in_idle_completes),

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

    TEST_ENTRY(test_cmd_get_pdos_own_source),
    TEST_ENTRY(test_cmd_get_pdos_own_sink),
    TEST_ENTRY(test_cmd_get_pdos_partner_no_partner),
    TEST_ENTRY(test_cmd_get_pdos_hands_over_the_pdos_there_are),
    TEST_ENTRY(test_cmd_connector_number_is_checked),
    TEST_ENTRY(test_cmd_get_pdos_out_of_range),

    TEST_ENTRY(test_cmd_get_connector_status),
    TEST_ENTRY(test_cmd_get_error_status_initial_zero),
    TEST_ENTRY(test_cmd_error_info_flows_through),
    TEST_ENTRY(test_cmd_error_info_is_the_last_failure),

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

    TEST_ENTRY(test_phy_measure_vbus_threshold_above),
    TEST_ENTRY(test_phy_measure_vbus_threshold_below),
    TEST_ENTRY(test_phy_measure_vbus_threshold_mdac_calc),
    TEST_ENTRY(test_phy_read_comp_null_out),
    TEST_ENTRY(test_phy_arm_vbus_compare),
    TEST_ENTRY(test_phy_read_cc_sample),

    TEST_ENTRY(test_phy_send_message_control),
    TEST_ENTRY(test_phy_send_message_one_object),
    TEST_ENTRY(test_phy_send_message_three_objects),
    TEST_ENTRY(test_phy_send_message_header_ndo_patched),
    TEST_ENTRY(test_phy_send_message_sop_prime),
    TEST_ENTRY(test_phy_send_message_sop_double_prime),
    TEST_ENTRY(test_phy_send_message_validates),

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

    TEST_ENTRY(test_wireup_init_calls_phy_init),
    TEST_ENTRY(test_wireup_init_refuses_a_config_without_i2c_write),
    TEST_ENTRY(test_wireup_deinit_drops_terminations),
    TEST_ENTRY(test_wireup_reset_re_inits_phy),
    TEST_ENTRY(test_wireup_notify_irq_sets_flag_no_i2c),
    TEST_ENTRY(test_wireup_notify_psu_ready_sets_flag),
    TEST_ENTRY(test_wireup_tick_drains_irq),
    TEST_ENTRY(test_wireup_tick_idle_no_i2c),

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

    TEST_ENTRY(test_tc_attach_wait_src_does_not_raise_vbus_yet),
    TEST_ENTRY(test_tc_attach_wait_snk_does_not_raise_vbus),
    TEST_ENTRY(test_tc_attach_commits_src_after_debounce),
    TEST_ENTRY(test_tc_attach_commits_snk_after_debounce),
    TEST_ENTRY(test_tc_attach_snk_commits_with_pre_existing_vbus),
    TEST_ENTRY(test_tc_attach_no_vbus_stays_attach_wait),
    TEST_ENTRY(test_tc_attach_vbus_before_debounce_holds),
    TEST_ENTRY(test_tc_vbus_changed_in_unattached_ignored),
    TEST_ENTRY(test_tc_deinit_drops_vbus_source),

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
    TEST_ENTRY(test_tc_vbus_lost_after_caps_is_error_recovery),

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
    TEST_ENTRY(test_pe_snk_parked_retry_does_not_outlive_its_list),
    TEST_ENTRY(test_contract_reports_a_voltage_in_transition),
    TEST_ENTRY(test_cmd_completion_carries_an_unread_connector_change),
    TEST_ENTRY(test_pe_snk_wait_retry_waits_for_sink_tx_ok),
    TEST_ENTRY(test_ppm_reset_drops_the_opm_request_waiting_out_a_wait),
    TEST_ENTRY(test_ppm_reset_drops_the_opm_request_parked_after_a_wait),
    TEST_ENTRY(test_ppm_reset_keeps_the_engine_request_waiting_out_a_wait),
    TEST_ENTRY(test_ppm_reset_before_the_wait_drops_the_opm_request),
    TEST_ENTRY(test_ppm_reset_before_the_accept_keeps_the_opm_request),
    TEST_ENTRY(test_pe_snk_new_capabilities_cancel_wait_retry),
    TEST_ENTRY(test_pe_snk_one_request_is_out_at_a_time),
    TEST_ENTRY(test_pe_pr_swap_snk_waits_for_vbus_off_before_sourcing),
    TEST_ENTRY(test_pe_pr_swap_snk_vbus_that_stays_up_is_error_recovery),
    TEST_ENTRY(test_tc_snk_vbus_blip_in_attach_wait_is_no_attach),
    TEST_ENTRY(test_tc_snk_detach_with_a_pr_swap_unanswered),
    TEST_ENTRY(test_tc_snk_vbus_gone_is_noticed_after_a_failed_pr_swap),
    TEST_ENTRY(test_prl_repeated_request_over_our_accept_is_a_duplicate),
    TEST_ENTRY(test_pe_snk_wait_retry_does_not_outlive_its_sink_caps),
    TEST_ENTRY(test_pe_snk_caps_cut_before_a_wait_drop_the_retry),
    TEST_ENTRY(test_pe_snk_caps_cut_before_an_accept_ask_again),
    TEST_ENTRY(test_sink_limit_follows_our_sink_caps_under_a_larger_contract),
    TEST_ENTRY(test_sink_limit_survives_a_soft_reset),
    TEST_ENTRY(test_sink_limit_survives_a_hard_reset_until_vbus_goes),
    TEST_ENTRY(test_pe_snk_same_caps_set_again_keep_the_wait),
    TEST_ENTRY(test_set_power_level_again_keeps_the_wait),
    TEST_ENTRY(test_pe_snk_unsent_swap_gives_way_to_new_source_caps),
    TEST_ENTRY(test_tc_snk_vbus_gone_after_a_failed_pr_swap_survives_a_failed_read),
    TEST_ENTRY(test_pe_pr_swap_ps_rdy_the_chip_never_took_is_error_recovery),
    TEST_ENTRY(test_tc_header_roles_retried_after_a_failed_write),
    TEST_ENTRY(test_pe_pr_swap_roles_not_in_the_chip_is_error_recovery),
    TEST_ENTRY(test_set_power_level_refuses_a_position_that_changed_voltage),
    TEST_ENTRY(test_pe_snk_wait_cap_timeout_triggers_hard_reset),
    TEST_ENTRY(test_pe_snk_sender_response_timeout_triggers_hard_reset),
    TEST_ENTRY(test_pe_snk_accept_at_20ms_is_in_time),
    TEST_ENTRY(test_pe_snk_accept_at_40ms_is_a_hard_reset),
    TEST_ENTRY(test_pe_sender_response_runs_from_the_goodcrc),
    TEST_ENTRY(test_pe_snk_ps_transition_timeout_triggers_hard_reset),
    TEST_ENTRY(test_pe_snk_ready_late_accept_is_a_soft_reset),
    TEST_ENTRY(test_pe_snk_detach_returns_to_idle),

    TEST_ENTRY(test_pe_src_attach_sends_source_caps),
    TEST_ENTRY(test_pe_src_recv_request_sends_accept_and_drives_psu),
    TEST_ENTRY(test_pe_src_psu_ready_sends_ps_rdy),
    TEST_ENTRY(test_pe_src_supply_refused_is_a_hard_reset),
    TEST_ENTRY(test_pe_src_ps_rdy_waits_for_vbus_at_the_new_voltage),
    TEST_ENTRY(test_pe_src_ps_rdy_reads_the_comparator_settled),
    TEST_ENTRY(test_tc_comp_edge_during_a_look_is_not_a_detach),
    TEST_ENTRY(test_tc_detach_during_a_look_is_caught_after_it),
    TEST_ENTRY(test_tc_rp_change_waits_for_the_look),
    TEST_ENTRY(test_tc_look_outcome_does_not_outlive_its_pass),
    TEST_ENTRY(test_tc_src_attach_vbus_up_during_the_look_gets_no_supply),
    TEST_ENTRY(test_tc_src_attach_with_a_slow_worker),
    TEST_ENTRY(test_tc_detach_read_that_fails_is_read_again),
    TEST_ENTRY(test_pwr_pr_swap_vbus_wait_ends_with_writes_failing),
    TEST_ENTRY(test_pwr_hard_reset_vbus_wait_ends_with_writes_failing),
    TEST_ENTRY(test_pwr_vbus_window_upper_edge_is_read_last),
    TEST_ENTRY(test_tc_src_attach_cc_open_before_the_supply_gets_none),
    TEST_ENTRY(test_tc_src_attach_with_the_cc_restore_refused_stays),
    TEST_ENTRY(test_tc_src_attach_over_its_own_comp_edges_discharges),
    TEST_ENTRY(test_cmp_window_on_a_slow_worker_gives_cc_back),
    TEST_ENTRY(test_pwr_window_of_an_earlier_supply_is_no_ps_rdy),
    TEST_ENTRY(test_tc_src_rp_writes_refused_spend_one_budget),
    TEST_ENTRY(test_tc_src_attach_comp_edge_off_cc_reads_cc_again),
    TEST_ENTRY(test_cmp_measurement_waits_for_the_owed_cc_read),
    TEST_ENTRY(test_cmp_outcome_is_for_its_request),
    TEST_ENTRY(test_pwr_source_set_drops_the_window),
    TEST_ENTRY(test_cmp_settle_counts_from_the_write_done),
    TEST_ENTRY(test_tc_src_attach_cc_open_without_an_edge_gets_none),
    TEST_ENTRY(test_tc_src_attach_with_cc_open_leaves_at_once),
    TEST_ENTRY(test_pe_pr_swap_to_source_without_rp_gets_no_supply),
    TEST_ENTRY(test_pwr_switch_on_vsafe0v_reading_ages),
    TEST_ENTRY(test_pwr_switch_on_last_cc_read_is_read_whole),
    TEST_ENTRY(test_pwr_switch_on_vsafe0v_age_counts_from_the_read),
    TEST_ENTRY(test_pe_src_recover_cc_open_without_an_edge_gets_none),
    TEST_ENTRY(test_pwr_switch_on_busy_line_reads_again),
    TEST_ENTRY(test_pe_src_recover_waits_for_the_cc_read_asleep),
    TEST_ENTRY(test_pe_src_recover_lost_vbus_edge_costs_one_start_over),
    TEST_ENTRY(test_pe_src_recover_vbus_ok_at_the_last_read_gets_none),
    TEST_ENTRY(test_pe_src_recover_rd_gone_at_the_last_read_gets_none),
    TEST_ENTRY(test_pe_src_recover_start_over_is_woken_by_the_timer),
    TEST_ENTRY(test_pe_src_recover_busy_line_gives_up_in_time),
    TEST_ENTRY(test_tc_src_attach_busy_first_read_waits),
    TEST_ENTRY(test_pe_src_recover_late_wake_past_the_max_gets_none),
    TEST_ENTRY(test_pe_src_recover_requires_rd_at_first_sample),
    TEST_ENTRY(test_pe_pr_swap_busy_confirmation_has_one_limit),
    TEST_ENTRY(test_pe_pr_swap_late_confirmation_waits_for_cc),
    TEST_ENTRY(test_pe_pr_swap_second_ps_rdy_is_error_recovery),
    TEST_ENTRY(test_pe_pr_swap_vbus_present_keeps_rp),
    TEST_ENTRY(test_pe_pr_swap_to_source_vbus_up_at_rp_gets_no_supply),
    TEST_ENTRY(test_tc_src_attach_again_is_due_at_once),
    TEST_ENTRY(test_pwr_vsafe0v_reading_at_its_last_millisecond_is_no_zero_timeout),
    TEST_ENTRY(test_pwr_vsafe0v_by_the_reading_takes_0v6),
    TEST_ENTRY(test_pwr_vsafe0v_by_the_reading_refuses_above_0v8),
    TEST_ENTRY(test_pwr_vsafe0v_reading_stale_or_failed_gets_none),
    TEST_ENTRY(test_pe_src_recover_takes_0v6_by_the_reading),
    TEST_ENTRY(test_pe_src_recover_keeps_the_discharge_for_a_leak),
    TEST_ENTRY(test_pe_pr_swap_to_source_waits_out_a_lagging_reading),
    TEST_ENTRY(test_pwr_reading_age_counts_from_the_bus_back_under),
    TEST_ENTRY(test_pe_second_hard_reset_drains_afresh),
    TEST_ENTRY(test_pe_second_hard_reset_switches_on_afresh),
    TEST_ENTRY(test_pe_src_recover_leak_survives_a_refused_discharge_off),
    TEST_ENTRY(test_pe_pr_swap_to_source_bounded_by_tnewsrc),
    TEST_ENTRY(test_pe_pr_swap_to_source_vbus_up_within_tnewsrc),
    TEST_ENTRY(test_pe_pr_swap_to_source_vbus_first_seen_by_tnewsrc),
    TEST_ENTRY(test_pe_src_ps_rdy_is_written_on_a_window_read_for_it),
    TEST_ENTRY(test_pe_src_ps_rdy_ends_with_its_transition),
    TEST_ENTRY(test_pe_src_ps_rdy_goes_out_on_a_fresh_window),
    TEST_ENTRY(test_pe_answer_goes_before_our_crossed_first_message),
    TEST_ENTRY(test_pe_unsent_first_message_waits_for_sink_tx_ok),
    TEST_ENTRY(test_pe_crossed_ams_does_not_displace_a_later_request),
    TEST_ENTRY(test_pe_request_taken_back_is_asked_again_after_a_later_one),
    TEST_ENTRY(test_pe_source_caps_taken_back_are_not_the_partners),
    TEST_ENTRY(test_pe_last_collision_with_a_message_is_no_give_up),
    TEST_ENTRY(test_pe_pr_swap_supply_prepared_too_long_gets_none),
    TEST_ENTRY(test_pe_src_recover_supply_prepared_too_long_gets_none),
    TEST_ENTRY(test_pwr_refused_offs_slow_down_between_the_ons),
    TEST_ENTRY(test_pe_refused_first_message_is_not_written_at_sink_tx_ng),
    TEST_ENTRY(test_pe_refused_answer_to_source_caps_goes_at_sink_tx_ng),
    TEST_ENTRY(test_pe_waiting_request_keeps_its_owner_past_a_swap),
    TEST_ENTRY(test_pe_waiting_request_leaves_the_slot_to_a_later_command),
    TEST_ENTRY(test_pe_waiting_request_ends_with_its_contract),
    TEST_ENTRY(test_pe_our_ams_waits_for_the_answer_to_a_chunk),
    TEST_ENTRY(test_pwr_failed_reading_does_not_end_the_switch_on),
    TEST_ENTRY(test_pwr_failed_look_is_not_a_supply_that_is_down),
    TEST_ENTRY(test_pe_pr_swap_supply_limit_is_220_ms),
    TEST_ENTRY(test_pe_our_ams_waits_for_an_unread_message),
    TEST_ENTRY(test_pe_waiting_request_timeout_reads_the_clock_once),
    TEST_ENTRY(test_prl_give_up_waits_for_an_unread_message),
    TEST_ENTRY(test_tick_unread_chip_is_tried_again_then_the_port_starts_over),
    TEST_ENTRY(test_tick_dead_chip_is_tried_slowly),
    TEST_ENTRY(test_tick_a_cut_read_starts_the_port_over),
    TEST_ENTRY(test_pe_no_presumed_accept_with_its_verdict_unread),
    TEST_ENTRY(test_tick_unread_and_lost_corner_cases),
    TEST_ENTRY(test_tick_unread_chip_read_late_is_answered),
    TEST_ENTRY(test_pe_pr_swap_ps_rdy_read_late_gets_no_more_time),
    TEST_ENTRY(test_pe_pr_swap_ps_rdy_past_ps_source_off_gives_no_supply),
    TEST_ENTRY(test_pe_pr_swap_ps_rdy_under_a_stamp_older_than_the_accept),
    TEST_ENTRY(test_phy_config_dump_reads_only_to_be_printed),
    TEST_ENTRY(test_reset_finishes_on_a_chip_error),
    TEST_ENTRY(test_init_refuses_features_without_a_handler),
    TEST_ENTRY(test_pwr_no_supply_onto_what_came_up_under_the_discharge_off),
    TEST_ENTRY(test_pwr_supply_prepared_before_the_last_look),
    TEST_ENTRY(test_pwr_no_supply_on_a_reading_the_discharge_off_outlasted),
    TEST_ENTRY(test_pwr_discharge_back_on_when_the_last_look_does_not_count),
    TEST_ENTRY(test_pwr_one_refused_discharge_write_keeps_the_attach),
    TEST_ENTRY(test_pwr_refused_offs_back_off),
    TEST_ENTRY(test_tc_busy_cc_at_attach_sets_no_limit),
    TEST_ENTRY(test_tc_busy_cc_at_attach_is_read_again),
    TEST_ENTRY(test_tc_failed_cc_read_at_attach_is_tried_again),
    TEST_ENTRY(test_tc_unread_cc_is_not_a_missing_rp),
    TEST_ENTRY(test_tc_level_change_seen_busy_is_read_again),
    TEST_ENTRY(test_tc_old_candidate_does_not_raise_the_limit),
    TEST_ENTRY(test_pe_no_ams_on_a_cc_level_seen_busy),
    TEST_ENTRY(test_pe_pr_swap_to_sink_busy_cc_sets_no_limit),
    TEST_ENTRY(test_pe_pr_swap_restarts_the_message_ids),
    TEST_ENTRY(test_pe_messages_before_our_hard_reset_is_out_are_ignored),
    TEST_ENTRY(test_pe_src_get_source_cap_after_a_reject_starts_over),
    TEST_ENTRY(test_pe_a_give_up_is_not_told_inside_a_swap_accept),
    TEST_ENTRY(test_pe_src_list_parked_before_a_reject_is_advertised),
    TEST_ENTRY(test_set_power_level_source_again_after_a_lost_advertisement),
    TEST_ENTRY(test_pe_swaps_crossing_our_first_message_are_answered),
    TEST_ENTRY(test_snk_currents_under_the_products_minimum_are_refused),
    TEST_ENTRY(test_pe_pr_swap_to_source_takes_0v6_by_the_reading),
    TEST_ENTRY(test_pwr_vbus_window_pair_too_far_apart_is_no_ps_rdy),
    TEST_ENTRY(test_pe_src_ps_rdy_waits_the_settle_time),
    TEST_ENTRY(test_pe_src_ps_rdy_waits_the_settle_time_across_the_clock_wrap),
    TEST_ENTRY(test_pe_src_settle_counts_from_this_transitions_supply_set),
    TEST_ENTRY(test_pe_src_request_over_the_pdo_current_is_rejected),
    TEST_ENTRY(test_pe_src_invalid_pdo_rejects),
    TEST_ENTRY(test_pe_src_request_fields_are_checked_whole),
    TEST_ENTRY(test_pe_snk_source_caps_without_vsafe5v_are_hard_reset),
    TEST_ENTRY(test_pe_src_reject_without_contract_waits_for_new_capabilities),
    TEST_ENTRY(test_pe_src_new_capabilities_end_the_wait),
    TEST_ENTRY(test_pe_src_ready_request_renegotiates),
    TEST_ENTRY(test_contract_keeps_the_old_terms_until_ps_rdy),
    TEST_ENTRY(test_tc_src_supply_that_does_not_start_is_error_recovery),
    TEST_ENTRY(test_pe_src_supply_that_does_not_restart_is_error_recovery),
    TEST_ENTRY(test_pe_src_ready_bad_request_rejected_contract_stays),
    TEST_ENTRY(test_pe_src_source_cap_timer_resends),
    TEST_ENTRY(test_pe_src_ps_transition_timeout_triggers_hard_reset),
    TEST_ENTRY(test_pe_src_detach_returns_to_idle),
    TEST_ENTRY(test_tc_src_commit_aborts_on_invalid_bc_lvl),
    TEST_ENTRY(test_pe_src_detach_on_bc_lvl_vra),
    TEST_ENTRY(test_pe_src_detach_via_comp_changed),
    TEST_ENTRY(test_pe_src_comp_changed_low_is_no_op),
    TEST_ENTRY(test_pe_src_psu_ready_ignored_outside_transition),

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
    TEST_ENTRY(test_cs_ack_keeps_the_indicator_for_unread_changes),
    TEST_ENTRY(test_cs_failed_attach_does_not_notify),

    TEST_ENTRY(test_notify_mask_zero_blocks_alert),
    TEST_ENTRY(test_notify_mask_enables_specific_bit),
    TEST_ENTRY(test_notify_mask_blocks_mismatched_bit),
    TEST_ENTRY(test_notify_mask_set_via_command_takes_effect),
    TEST_ENTRY(test_cmd_complete_alert_gated_by_mask_bit0),
    TEST_ENTRY(test_cmd_complete_alert_fires_with_mask_bit0),
    TEST_ENTRY(test_ppm_reset_alert_fires_with_zero_mask),
    TEST_ENTRY(test_cmd_enabling_notifications_alerts_itself),
    TEST_ENTRY(test_cmd_disabling_notifications_alerts_itself),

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
    TEST_ENTRY(test_tick_starts_over_on_an_all_ones_block),
    TEST_ENTRY(test_tc_reapplies_the_chip_configuration_after_a_failed_write),
    TEST_ENTRY(test_tc_chip_configuration_retry_backs_off),
    TEST_ENTRY(test_pe_error_drops_the_contract),
    TEST_ENTRY(test_prl_reset_forgets_a_deferred_give_up),
    TEST_ENTRY(test_prl_refused_write_is_retried_with_the_same_id),
    TEST_ENTRY(test_prl_refused_write_gives_up_after_the_limit),
    TEST_ENTRY(test_pe_refused_dr_swap_does_not_time_out_unwritten),
    TEST_ENTRY(test_pe_hard_reset_drops_unsent_frames),
    TEST_ENTRY(test_pe_dr_swap_accept_never_sent_keeps_the_role),
    TEST_ENTRY(test_pe_unsent_dr_swap_accept_goes_with_a_pr_swap),
    TEST_ENTRY(test_pe_unsent_dr_swap_accept_goes_with_a_second_dr_swap),
    TEST_ENTRY(test_pe_written_dr_swap_accept_ends_at_15_ms),
    TEST_ENTRY(test_pe_written_dr_swap_accept_ends_at_18_ms),
    TEST_ENTRY(test_pe_two_dr_swaps_after_a_lost_goodcrc_end_where_they_began),
    TEST_ENTRY(test_pe_dr_swap_accept_collided_with_a_message_is_dropped),
    TEST_ENTRY(test_pe_dr_swap_accept_retried_after_a_collision_ends_from_the_retry),
    TEST_ENTRY(test_pe_dr_swap_accept_out_of_collision_retries_keeps_the_roles),
    TEST_ENTRY(test_pe_src_accept_collision_served_late),
    TEST_ENTRY(test_pe_src_accept_collision_served_late_and_retry_refused),
    TEST_ENTRY(test_pe_dr_swap_accept_collision_served_late_keeps_the_roles),
    TEST_ENTRY(test_pe_dr_swap_accept_collision_alone_served_late_is_retried),
    TEST_ENTRY(test_pe_dr_swap_accept_given_up_on_a_full_retry_slot_soft_resets),
    TEST_ENTRY(test_prl_collision_after_a_goodcrc_for_a_repeat_is_the_goodcrcs),
    TEST_ENTRY(test_pe_src_accept_given_up_on_a_full_retry_slot_keeps_the_supply),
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
    TEST_ENTRY(test_prl_spec_rev_restored_by_library_reset),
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

    TEST_ENTRY(test_pe_tx_retry_fail_in_snk_ready_triggers_soft_reset),
    TEST_ENTRY(test_pe_soft_reset_accept_restarts_negotiation),
    TEST_ENTRY(test_pe_soft_reset_timeout_escalates_to_hard_reset),
    TEST_ENTRY(test_pe_src_retry_fail_retries_caps_instead_of_resetting),
    TEST_ENTRY(test_pe_src_caps_exhausted_settles_type_c_only),
    TEST_ENTRY(test_pe_src_set_pdos_for_a_type_c_only_partner),
    TEST_ENTRY(test_pe_src_partner_hard_reset_ends_type_c_only),
    TEST_ENTRY(test_pe_src_acknowledged_caps_without_request_is_a_hard_reset),
    TEST_ENTRY(test_pe_src_unacknowledged_caps_keep_the_150_ms_cadence),
    TEST_ENTRY(test_pe_pr_swap_tx_failure_is_a_hard_reset),
    TEST_ENTRY(test_pe_tx_retry_fail_in_wait_soft_reset_escalates_hard),
    TEST_ENTRY(test_pe_rx_soft_reset_accepted_and_restarts),
    TEST_ENTRY(test_pe_soft_reset_keeps_the_swapped_data_role),
    TEST_ENTRY(test_prl_soft_reset_rx_resets_state_before_dedup),

    TEST_ENTRY(test_pe_dr_swap_received_accepted_flips_data_role),
    TEST_ENTRY(test_pe_set_uor_waits_for_our_dr_swap_accept),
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
    TEST_ENTRY(test_pe_pr_swap_supply_stays_on_while_the_accept_is_unwritten),
    TEST_ENTRY(test_pe_pr_swap_supply_stays_on_while_the_accept_awaits_a_retry),
    TEST_ENTRY(test_pe_pr_swap_supply_off_survives_a_clock_step_inside_the_tick),
    TEST_ENTRY(test_pe_pr_swap_received_as_source_rejected_by_policy),
    TEST_ENTRY(test_pe_pr_swap_src_vbus_never_drains_is_error_recovery),
    TEST_ENTRY(test_pe_src_hard_reset_vbus_never_drains_is_error_recovery),
    TEST_ENTRY(test_pe_src_error_is_error_recovery),
    TEST_ENTRY(test_tc_supply_that_stays_on_holds_error_recovery),
    TEST_ENTRY(test_pwr_src_rejected_at_9v_without_contract_is_a_hard_reset),
    TEST_ENTRY(test_pwr_src_unanswered_at_9v_is_a_hard_reset),
    TEST_ENTRY(test_pwr_src_request_too_close_to_the_bus_is_rejected),
    TEST_ENTRY(test_pwr_vbus_window_follows_the_tolerance),
    TEST_ENTRY(test_pwr_distinguishable_voltages_are_told_apart),
    TEST_ENTRY(test_pwr_src_ps_rdy_waits_for_the_bus_to_leave_the_old_voltage),
    TEST_ENTRY(test_pwr_supply_waits_for_vbus_under_vsafe0v),
    TEST_ENTRY(test_pwr_discharge_off_refused_is_asked_again),
    TEST_ENTRY(test_pwr_discharge_stuck_on_keeps_the_supply_off),
    TEST_ENTRY(test_pwr_src_commit_needs_the_comparator_to_see_rd),
    TEST_ENTRY(test_cmd_set_pdos_refuses_source_voltages_too_close),
    TEST_ENTRY(test_pwr_soft_reset_during_pr_swap_is_error_recovery),
    TEST_ENTRY(test_pwr_our_vbus_lost_is_error_recovery),
    TEST_ENTRY(test_pwr_vbus_not_up_in_time_is_error_recovery),
    TEST_ENTRY(test_pwr_vbus_back_before_our_supply_is_error_recovery),
    TEST_ENTRY(test_pe_pr_swap_snk_rp_not_asserted_is_error_recovery),
    TEST_ENTRY(test_pe_pr_swap_src_rd_not_asserted_is_error_recovery),
    TEST_ENTRY(test_pe_pr_swap_src_source_on_timeout_is_error_recovery),
    TEST_ENTRY(test_pe_pr_swap_to_sink_as_a_sink_is_a_no_op),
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

    TEST_ENTRY(test_pe_sink_tx_ng_defers_renegotiate),
    TEST_ENTRY(test_pe_sink_tx_ok_releases_deferred_ams),
    TEST_ENTRY(test_pe_sink_tx_ng_never_lifted_drops_ams),
    TEST_ENTRY(test_pe_sink_tx_ng_ignored_for_pd2_partner),
    TEST_ENTRY(test_pe_sink_tx_ng_defers_pr_swap),
    TEST_ENTRY(test_pe_parked_pr_swap_to_source_rechecks_alt_power),
    TEST_ENTRY(test_pe_sink_tx_ng_defers_dr_swap),
    TEST_ENTRY(test_cmd_set_uor_supersedes_a_parked_swap),
    TEST_ENTRY(test_cmd_set_pdr_supersedes_a_parked_swap),
    TEST_ENTRY(test_cmd_ppm_reset_drops_a_parked_swap),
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
    TEST_ENTRY(test_pe_snk_reselect_same_rdo_other_voltage_requests),
    TEST_ENTRY(test_pe_snk_reselect_same_terms_sends_nothing),
    TEST_ENTRY(test_set_pdos_out_of_order_is_refused),
    TEST_ENTRY(test_init_refuses_pdos_out_of_order),
    TEST_ENTRY(test_src_power_level_cap_rounds_down_to_the_supply_step),
    TEST_ENTRY(test_init_refuses_source_current_off_the_step),
    TEST_ENTRY(test_init_refuses_a_step_off_the_pdo_grid),
    TEST_ENTRY(test_set_pdos_refuses_a_source_current_off_the_step),
    TEST_ENTRY(test_src_power_level_cap_below_the_step_is_refused),
    TEST_ENTRY(test_sink_limit_is_standby_while_the_voltage_rises),
    TEST_ENTRY(test_sink_limit_holds_through_a_lost_accept),
    TEST_ENTRY(test_sink_limit_comes_back_on_a_reject),
    TEST_ENTRY(test_sink_limit_holds_through_a_ps_rdy_timeout),
    TEST_ENTRY(test_sink_limit_holds_through_a_first_ps_rdy_timeout),
    TEST_ENTRY(test_sink_limit_binds_at_every_requested_voltage),
    TEST_ENTRY(test_sink_limit_binds_at_every_requested_voltage_across_a_soft_reset),
    TEST_ENTRY(test_sink_limit_is_zero_for_a_requested_voltage_dropped_from_the_list),
    TEST_ENTRY(test_sink_limit_binds_through_three_requests),
    TEST_ENTRY(test_sink_limit_past_the_voltages_kept_is_standby),
    TEST_ENTRY(test_sink_vbus_loss_cancels_the_first_request),
    TEST_ENTRY(test_sink_list_cut_binds_a_transition),
    TEST_ENTRY(test_sink_limit_steps_down_at_the_accept),
    TEST_ENTRY(test_sink_limit_stays_standby_through_a_reset_mid_transition),
    TEST_ENTRY(test_soft_reset_tells_the_opm_the_contract_ended),
    TEST_ENTRY(test_vbus_lost_without_a_reset_ends_the_contract),
    TEST_ENTRY(test_pe_dr_swap_initiated_same_role_is_no_op),
    TEST_ENTRY(test_cs_partner_type_reflects_data_role_after_dr_swap),

    TEST_ENTRY(test_set_power_level_renegotiates_sink_contract),
    TEST_ENTRY(test_set_power_level_zero_uses_advertised_max),
    TEST_ENTRY(test_set_power_level_clamps_to_advertised_max),
    TEST_ENTRY(test_set_power_level_stays_within_our_sink_caps),
    TEST_ENTRY(test_set_power_level_source_trims_the_advertised_current),
    TEST_ENTRY(test_set_power_level_source_power_cap_drops_pdos),
    TEST_ENTRY(test_pe_src_set_pdos_before_the_contract_readvertises_from_ready),
    TEST_ENTRY(test_cmd_ppm_reset_lifts_the_power_level_cut),
    TEST_ENTRY(test_set_power_level_source_zero_restores_the_full_list),
    TEST_ENTRY(test_set_power_level_source_no_request_is_a_hard_reset),
    TEST_ENTRY(test_set_power_level_source_bad_request_keeps_the_contract),
    TEST_ENTRY(test_set_power_level_source_needs_a_source_contract),
    TEST_ENTRY(test_cmd_set_pdos_source_readvertises),
    TEST_ENTRY(test_pe_src_request_is_judged_by_the_list_the_partner_holds),
    TEST_ENTRY(test_pe_src_request_ignores_a_power_level_cap_not_yet_advertised),
    TEST_ENTRY(test_pe_src_supply_waits_for_the_accept_behind_a_refused_advertisement),
    TEST_ENTRY(test_pe_src_collided_advertisement_waits_for_ready),
    TEST_ENTRY(test_pe_src_sink_tx_counts_from_the_rp_write),
    TEST_ENTRY(test_contract_waits_for_ps_rdy_to_be_delivered),
    TEST_ENTRY(test_contract_in_place_when_the_partner_speaks_past_the_ps_rdy_window),
    TEST_ENTRY(test_cmd_set_pdos_refuses_a_pdo_without_current),
    TEST_ENTRY(test_pe_snk_fallback_request_stays_within_our_sink_caps),
    TEST_ENTRY(test_set_power_level_source_asks_the_product),
    TEST_ENTRY(test_cmd_set_pdos_sink_requests_again),
    TEST_ENTRY(test_cmd_set_pdos_in_chunks),
    TEST_ENTRY(test_cmd_set_pdos_last_chunk_again_replaces_it),
    TEST_ENTRY(test_cmd_ppm_reset_restores_the_product_pdos),
    TEST_ENTRY(test_cmd_set_pdos_rejects_a_bad_list),
    TEST_ENTRY(test_cmd_set_pdos_asks_the_product),
    TEST_ENTRY(test_cmd_set_sink_path_without_a_switch_is_not_supported),
    TEST_ENTRY(test_cmd_set_sink_path_switches_the_product_and_the_status),
    TEST_ENTRY(test_cmd_ppm_reset_readvertises_a_restored_source_list),
    TEST_ENTRY(test_cmd_ppm_reset_puts_the_sink_path_back_on),
    TEST_ENTRY(test_cmd_ppm_reset_puts_the_configured_mode_on_cc),
    TEST_ENTRY(test_cmd_set_sink_path_is_rejected_when_not_sinking),
    TEST_ENTRY(test_cmd_set_sink_path_comes_back_on_at_detach),
    TEST_ENTRY(test_set_power_level_without_contract_rejected),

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
    TEST_ENTRY(test_pe_src_supply_waits_while_the_accept_is_unwritten),
    TEST_ENTRY(test_pe_src_supply_survives_a_clock_step_inside_the_tick),
    TEST_ENTRY(test_pe_src_supply_ready_before_the_command_is_ignored),
    TEST_ENTRY(test_prl_answer_spoken_over_is_a_soft_reset),
    TEST_ENTRY(test_phy_enable_pd_stops_the_toggle_last),
    TEST_ENTRY(test_pe_src_readvertise_unacknowledged_is_a_soft_reset),
    TEST_ENTRY(test_pe_caps_device_flags_only_in_the_first_pdo),
    TEST_ENTRY(test_tc_attach_wait_src_rp_on_both_pins),
    TEST_ENTRY(test_tc_attach_wait_src_waits_for_vsafe0v),
    TEST_ENTRY(test_tc_attach_wait_src_vbus_never_off_is_error_recovery),
    TEST_ENTRY(test_fault_sweep),
};

const size_t test_count = COUNT_OF(k_tests);

bool ucsi_ppm_test_run(void) {
    FURI_LOG_I(TAG, "suite: start (%zu tests)", test_count);
    unsigned failed = 0;
    for(size_t i = 0; i < test_count; ++i) {
        g_mock_violation = NULL;
        bool ok = k_tests[i].fn();
        if(g_mock_violation) {
            FURI_LOG_E(TAG, "FAIL %s: %s", k_tests[i].name, g_mock_violation);
            ok = false;
        }
        if(!ok) {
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
