#ifndef TEAM4_PCB_BATTERY_H
#define TEAM4_PCB_BATTERY_H

#include <stdbool.h>
#include "can_protocol.h"

/* Front PCB only. Begin sampling once both CAN controllers and Lab 5 are ready. */
void pcb_battery_start(void (*send)(unsigned, const struct can_frame *));
/* Called only for an accepted CTRL. received_ms is the local CAN RX timestamp. */
void pcb_battery_control(const struct lab3_ctrl *ctrl, uint32_t received_ms, bool healthy);

#endif
