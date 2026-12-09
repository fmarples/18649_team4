#ifndef LAB5_RUNTIME_H
#define LAB5_RUNTIME_H
#include <zephyr/drivers/can.h>
#include <zephyr/toolchain.h>
/* Thread-only console output; never called from CAN/protocol hot paths. */
__printf_like(1, 2) void lab5_console_print(const char *format, ...);
int lab5_runtime_init(unsigned id, void (*send)(unsigned, const struct can_frame *));
bool lab5_runtime_receive(unsigned bus, const struct can_frame *, uint64_t raw_us);
uint64_t lab5_raw_us(void);
uint64_t lab5_global_us(void);
bool lab5_battery_clock(uint32_t *global_ms, uint16_t *term, int64_t *local_ms);
/* Part 6.3: drift-adjusted global time in microseconds. */
uint64_t global_gettime(void);
uint64_t lab5_blink_time(unsigned *hazard_hz);
void lab5_pps_set(bool on);
bool lab5_error(void);
unsigned lab5_hazard_hz(void);
void lab5_pause(bool paused);
void lab5_ready(void);
#endif
