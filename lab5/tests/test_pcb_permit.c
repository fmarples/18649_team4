/* Host regression for the PCB's physical motor permit (no MCU peripherals). */
#include "pcb_permit.h"
#include "lab5.h"
#include <assert.h>

static const uint16_t term = 0x290;

static void sample(struct pcb_permit_rx *rx, uint32_t stamp, uint16_t mv, bool grant,
                   uint64_t local, uint32_t global) {
    uint8_t frame[8];
    pcb_permit_encode(frame, stamp, mv, term, grant);
    pcb_permit_receive(rx, frame, true, local, global, term, true);
}

static void test_lease_and_reordering(void) {
    struct pcb_permit_rx rx = {0};
    assert(!pcb_permit_allowed(&rx, 0, term, true));
    sample(&rx, 975, 12000, true, 470, 980);  /* pre-start frame cannot grant */
    assert(!pcb_permit_allowed(&rx, 470, term, true));
    sample(&rx, 1000, 12000, true, 500, 1010); /* 10 ms old before dispatch */
    assert(pcb_permit_allowed(&rx, 500, term, true));
    assert(rx.expires_ms == 588);
    sample(&rx, 1000, 12000, true, 550, 1060); /* same sample on second bus */
    sample(&rx, 990, 12000, true, 560, 1070);  /* delayed earlier grant */
    assert(rx.expires_ms == 588);
    assert(pcb_permit_allowed(&rx, 587, term, true));
    assert(!pcb_permit_allowed(&rx, 588, term, true));
    sample(&rx, 1090, 12000, true, 600, 1190); /* expired before dispatch */
    assert(!pcb_permit_allowed(&rx, 600, term, true));
    sample(&rx, 1200, 12000, true, 610, 1200);
    sample(&rx, 1210, 10500, false, 620, 1210);
    sample(&rx, 1200, 12000, true, 621, 1211); /* grant buffered before cutoff */
    assert(!pcb_permit_allowed(&rx, 621, term, true));
    sample(&rx, 1220, 12000, false, 630, 1220); /* voltage recovered, still disarmed */
    assert(!pcb_permit_allowed(&rx, 630, term, true));
    sample(&rx, 1230, 12000, true, 640, 1230); /* new grant from a reinitialized and armed N2 */
    assert(pcb_permit_allowed(&rx, 640, term, true));
}

static void test_format_fault_and_epoch(void) {
    uint8_t frame[8];
    struct pcb_permit_rx rx = {0};
    pcb_permit_encode(frame, 0x10203040, 10501, term, true);
    assert(frame[0] == 0x40 && frame[1] == 0x30 && frame[2] == 0x20 && frame[3] == 0x10);
    assert(frame[4] == 0x90 && frame[5] == 2 && frame[6] == 1);
    sample(&rx, 90, 12000, true, 10, 90); /* establish rear boot barrier */
    pcb_permit_encode(frame, 100, 12900, term, true);
    assert(frame[6] == 240);
    pcb_permit_receive(&rx, frame, true, 20, 100, term, true);
    assert(pcb_permit_allowed(&rx, 20, term, true));
    frame[1] ^= 1;
    pcb_permit_receive(&rx, frame, true, 21, 101, term, true);
    assert(!pcb_permit_allowed(&rx, 21, term, true));
    sample(&rx, 103, 12000, true, 22, 102); /* sent before invalidation, clock ahead */
    assert(!pcb_permit_allowed(&rx, 22, term, true));
    sample(&rx, 106, 12000, true, 26, 106);
    pcb_permit_receive(&rx, NULL, false, 27, 107, term, true); /* invalid length/flags */
    assert(!pcb_permit_allowed(&rx, 27, term, true));
    pcb_permit_encode(frame, 108, 12000, term, true);
    frame[6] = 241; /* reserved code, even with good CRC */
    frame[7] = l5_crc(frame, 7);
    pcb_permit_receive(&rx, frame, true, 28, 108, term, true);
    assert(!pcb_permit_allowed(&rx, 28, term, true));
    pcb_permit_encode(frame, 109, 12000, term, true);
    pcb_permit_receive(&rx, frame, true, 29, 109, term + 256, true); /* stale term, same low byte */
    assert(!pcb_permit_allowed(&rx, 29, term + 256, true));
    pcb_permit_encode(frame, 116, 12000, term + 256, true);
    pcb_permit_receive(&rx, frame, true, 36, 116, term + 256, true);
    assert(pcb_permit_allowed(&rx, 36, term + 256, true));
    assert(!pcb_permit_allowed(&rx, 37, term + 256, false));
    assert(!pcb_permit_allowed(&rx, 38, term + 256, true)); /* old lease stays revoked */
    pcb_permit_receive(&rx, frame, true, 38, 118, term + 256, true);
    assert(!pcb_permit_allowed(&rx, 38, term + 256, true)); /* same packet after sync */
    pcb_permit_encode(frame, 126, 12000, term + 256, true);
    pcb_permit_receive(&rx, frame, true, 46, 126, term + 256, true);
    assert(pcb_permit_allowed(&rx, 46, term + 256, true));
    assert(!pcb_permit_allowed(&rx, 47, term, true));
    pcb_permit_encode(frame, 111, 12901, term, true);
    assert(frame[6] == 0);
    pcb_permit_encode(frame, 112, 10500, term, true);
    assert(frame[6] == 0);
}

static void test_wrap_and_skew(void) {
    struct pcb_permit_rx rx = {0};
    sample(&rx, UINT32_MAX - 20, 12000, true, 85, UINT32_MAX - 20);
    sample(&rx, UINT32_MAX - 4, 12000, true, 100, UINT32_MAX - 5); /* sender leads by 1 ms */
    assert(rx.expires_ms == 199);
    sample(&rx, 5, 12000, true, 110, 6); /* next monotonic sample across wrap */
    assert(rx.expires_ms == 207);
    sample(&rx, UINT32_MAX - 4, 12000, true, 119, 15);
    assert(rx.expires_ms == 207); /* pre-wrap replay */
    sample(&rx, 200, 12000, true, 350, 175); /* implausibly far in future */
    assert(!pcb_permit_allowed(&rx, 350, term, true));
    sample(&rx, 202, 12000, true, 375, 200);
    assert(rx.expires_ms == 475);
}

int main(void) {
    test_lease_and_reordering();
    test_format_fault_and_epoch();
    test_wrap_and_skew();
    return 0;
}
