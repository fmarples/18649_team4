#ifndef TEAM4_PCB_REAR_H
#define TEAM4_PCB_REAR_H

#include <stdbool.h>
#include <stdint.h>

/* Configure both L298 bridges with their enables held low. */
int pcb_rear_init(void);

/* A forward command uses mirrored wheel polarities. The Lab 5 brake
 * command uses equal inputs and 100% duty on both bridges. */
int pcb_rear_set(bool forward, uint8_t duty, uint64_t expires_ms);
void pcb_rear_off(void);

#endif
