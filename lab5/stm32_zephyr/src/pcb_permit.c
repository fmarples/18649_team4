#include "pcb_permit.h"
#include "battery_guard.h"
#include "lab5.h"

/* Allow 1 ms nominal inter-node skew plus millisecond quantization. Including
 * the uncertainty in the age estimate costs at most 4 ms of the 100 ms budget. */
#define CLOCK_MARGIN_MS 2U
#define VOLTAGE_STEP_MV 10U
#define MAX_VOLTAGE_CODE ((BATTERY_MAX_MV - BATTERY_STOP_MV + VOLTAGE_STEP_MV - 1) / VOLTAGE_STEP_MV)
_Static_assert(MAX_VOLTAGE_CODE <= UINT8_MAX, "permitted battery range must fit one byte");

static bool pack_in_drive_range(uint16_t mv) {
    return mv > BATTERY_STOP_MV && mv <= BATTERY_MAX_MV;
}

void pcb_permit_encode(uint8_t data[8], uint32_t sample_global_ms, uint16_t pack_mv,
                       uint16_t term, bool allowed) {
    for (unsigned i = 0; i < 4; ++i)
        data[i] = (uint8_t)(sample_global_ms >> (8 * i));
    data[4] = (uint8_t)term;
    data[5] = (uint8_t)(term >> 8);
    data[6] = allowed && pack_in_drive_range(pack_mv)
                  ? (uint8_t)((pack_mv - BATTERY_STOP_MV + VOLTAGE_STEP_MV - 1) / VOLTAGE_STEP_MV)
                  : 0;
    data[7] = l5_crc(data, 7);
}

/* Within a term, accept strictly newer timestamps across the 32-bit wrap.
 * Equal timestamps are copies of a sample, even if they came on another bus. */
static bool newer(uint32_t sample, uint32_t previous) {
    uint32_t delta = sample - previous;
    return delta != 0 && delta < 0x80000000U;
}

static bool clock_valid(struct pcb_permit_rx *s, uint16_t term, bool synced) {
    if (!synced || s->term != term) {
        s->term = term;
        s->seen = false;
        s->expires_ms = 0;
    }
    return synced;
}

void pcb_permit_receive(struct pcb_permit_rx *s, const uint8_t data[8], bool valid_frame,
                        uint64_t local_now_ms, uint32_t global_now_ms, uint16_t term, bool synced) {
    if (!clock_valid(s, term, synced))
        return;
    if (!s->seen || !valid_frame || l5_crc(data, 7) != data[7] ||
        data[4] != (uint8_t)term || data[5] != (uint8_t)(term >> 8)) {
        s->expires_ms = 0;
        /* On startup, clock recovery or an invalid frame, require an ADC sample
         * taken after this instant, even if the sender's clock runs ahead. */
        uint32_t barrier_ms = global_now_ms + CLOCK_MARGIN_MS;
        if (!s->seen || newer(barrier_ms, s->last_sample_ms)) {
            s->last_sample_ms = barrier_ms;
            s->seen = true;
        }
        return;
    }
    uint32_t stamp = 0;
    for (unsigned i = 0; i < 4; ++i)
        stamp |= (uint32_t)data[i] << (8 * i);
    bool grant = data[6] > 0 && data[6] <= MAX_VOLTAGE_CODE;
    if (!grant)
        s->expires_ms = 0;

    /* Add the uncertainty before the modulo subtraction. A sender up to 2 ms
     * ahead yields age 0..2, whereas further-future samples yield a large age. */
    uint32_t oldest_age = global_now_ms + CLOCK_MARGIN_MS - stamp;
    if (oldest_age >= BATTERY_MAX_AGE_MS || (s->seen && !newer(stamp, s->last_sample_ms)))
        return;
    s->last_sample_ms = stamp;
    s->seen = true;
    if (grant)
        s->expires_ms = local_now_ms + (BATTERY_MAX_AGE_MS - oldest_age);
}

bool pcb_permit_allowed(struct pcb_permit_rx *s, uint64_t local_now_ms,
                        uint16_t term, bool synced) {
    return clock_valid(s, term, synced) && local_now_ms < s->expires_ms;
}
