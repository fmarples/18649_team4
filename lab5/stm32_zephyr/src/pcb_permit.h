#ifndef TEAM4_PCB_PERMIT_H
#define TEAM4_PCB_PERMIT_H

#include "wire.h"

/* Zero-initialize on N3. Serialize receive(), allowed(), and reads of expires_ms. */
struct pcb_permit_rx {
    uint64_t expires_ms; /* exclusive deadline in N3's monotonic uptime */
    uint32_t last_sample_ms;
    uint16_t term;
    bool seen;
};

/* One standard data frame per new N2 ADC sample, identical on A and B.
 * Bytes 0..3 = global sample time in ms, low 32 bits, little endian.
 * Bytes 4..5 = complete Raft term, little endian; byte 7 = catalog CRC-8.
 * Byte 6 = 0 for deny, or the allowed reading in 10 mV steps above cutoff:
 * 1 means (10.50, 10.51] V, ..., 240 means (12.89, 12.90] V. */
void pcb_permit_encode(uint8_t data[8], uint32_t sample_global_ms, uint16_t pack_mv,
                       uint16_t term, bool allowed);

/* Call only for PCB_PERMIT_CAN_ID. valid_frame means standard data, DLC 8;
 * CRC is also checked here. Both nodes must use the same global timebase.
 * local_now_ms / global_now_ms are taken at processing, not CAN interrupt. */
void pcb_permit_receive(struct pcb_permit_rx *s, const uint8_t data[8], bool valid_frame,
                        uint64_t local_now_ms, uint32_t global_now_ms, uint16_t term, bool synced);
/* Observed clock/term loss revokes the old lease immediately. */
bool pcb_permit_allowed(struct pcb_permit_rx *s, uint64_t local_now_ms,
                        uint16_t term, bool synced);

#endif
