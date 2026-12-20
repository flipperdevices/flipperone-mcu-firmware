/** @file
 * UCSI PPM core: lifecycle, tick and deadlines of a single-connector FUSB302 port, and its UCSI register file.
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>

#include "ucsi_ppm_errors.h"
#include "ucsi_ppm_hal.h"
#include "ucsi_ppm_config.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UCSI_PPM_VERSION_UCSI 0x0300
#define UCSI_PPM_VERSION_PD 0x0300
#define UCSI_PPM_VERSION_TYPEC 0x0200
#define UCSI_PPM_VERSION_BC 0x0000
#define UCSI_PPM_NUM_ALT_MODES 0
#define UCSI_PPM_NUM_CONNECTORS 1

#define UCSI_PPM_API_VERSION_MAJOR 0
#define UCSI_PPM_API_VERSION_MINOR 1
#define UCSI_PPM_API_VERSION_PATCH 0

typedef struct UcsiPpm UcsiPpm;

UcsiPpm* ucsi_ppm_alloc(void);

void ucsi_ppm_free(UcsiPpm* ppm);

UcsiPpmStatus ucsi_ppm_init(UcsiPpm* ppm, const UcsiPpmConfig* config);

UcsiPpmStatus ucsi_ppm_deinit(UcsiPpm* ppm);

UcsiPpmStatus ucsi_ppm_reset(UcsiPpm* ppm);

UcsiPpmStatus ucsi_ppm_tick(UcsiPpm* ppm);

/** Returned by ucsi_ppm_next_timeout_ms when no timer is armed. */
#define UCSI_PPM_NO_TIMEOUT UINT32_MAX

/** Milliseconds until the next Type-C, policy engine or protocol layer
 * deadline; 0 when one is already due, UCSI_PPM_NO_TIMEOUT when none is
 * armed. Any call into the core may bring it closer, so ask again after each.
 * Chip events do not show here: they come through
 * ucsi_ppm_notify_fusb302_irq. */
uint32_t ucsi_ppm_next_timeout_ms(const UcsiPpm* ppm);

UcsiPpmStatus ucsi_ppm_notify_fusb302_irq(UcsiPpm* ppm);

UcsiPpmStatus ucsi_ppm_notify_power_supply_ready(UcsiPpm* ppm);

/** The product has put the sink limits set `seq` (UcsiPpmSinkLimits) in
 * force. Any context. */
UcsiPpmStatus ucsi_ppm_notify_sink_limits_applied(UcsiPpm* ppm, uint32_t seq);

UcsiPpmStatus ucsi_ppm_register_read(
    UcsiPpm* ppm,
    uint16_t offset,
    uint16_t length,
    uint8_t* buf);

UcsiPpmStatus ucsi_ppm_register_write(
    UcsiPpm* ppm,
    uint16_t offset,
    uint16_t length,
    const uint8_t* buf);

typedef enum {
    UcsiPpmStateUnattached,
    UcsiPpmStateAttachWait,
    UcsiPpmStateAttachedSrc,
    UcsiPpmStateAttachedSnk,
    UcsiPpmStateErrorRecovery,
    UcsiPpmStateDisabled,
} UcsiPpmConnectorState;

UcsiPpmConnectorState ucsi_ppm_get_connector_state(const UcsiPpm* ppm);

typedef struct {
    bool contract_in_place;
    uint16_t voltage_mv;
    uint16_t current_ma;
    bool is_source;
    bool is_dfp;
    /** As a sink: the source accepted a Request for another voltage and VBUS
     * is on its way there. voltage_mv is still the old one. */
    bool voltage_in_transition;
} UcsiPpmContractInfo;

UcsiPpmStatus ucsi_ppm_get_contract(const UcsiPpm* ppm, UcsiPpmContractInfo* out);

#ifdef __cplusplus
}
#endif
