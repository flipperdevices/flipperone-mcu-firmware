#include <furi.h>
#include <furi_bsp_saradc.h>

// On f2 a PWM on GPIO4 tells the host's SARADC which boot entry to take. This board has
// no such line (GPIO4 is the key expander's SDA): the id is only remembered.

static FuriBspSaradcId saradc_id = FuriBspSaradcId1;

void furi_bsp_saradc_init(void) {
}

void furi_bsp_saradc_set_id(FuriBspSaradcId id) {
    furi_check(id >= FuriBspSaradcId1 && id < FuriBspSaradcIdMax);
    saradc_id = id;
}

FuriBspSaradcId furi_bsp_saradc_get_id(void) {
    return saradc_id;
}
