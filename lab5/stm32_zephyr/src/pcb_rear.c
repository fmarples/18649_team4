#include <zephyr/devicetree.h>

#define USER_NODE DT_PATH(zephyr_user)
#if DT_NODE_HAS_PROP(USER_NODE, team4_pcb_rear)

#include "pcb_rear.h"
#include <errno.h>
#include <stm32_ll_tim.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/kernel.h>

static const struct pwm_dt_spec enables[] = {
    PWM_DT_SPEC_GET_BY_IDX(USER_NODE, 0), PWM_DT_SPEC_GET_BY_IDX(USER_NODE, 1),
};
static const struct gpio_dt_spec enable_pins[] = {
    DT_FOREACH_PROP_ELEM_SEP(USER_NODE, motor_enable_gpios, GPIO_DT_SPEC_GET_BY_IDX, (,))
};
static const struct gpio_dt_spec inputs[] = {
    DT_FOREACH_PROP_ELEM_SEP(USER_NODE, motor_in_gpios, GPIO_DT_SPEC_GET_BY_IDX, (,))
};
BUILD_ASSERT(ARRAY_SIZE(enable_pins) == 2 && ARRAY_SIZE(inputs) == 4);
BUILD_ASSERT(DT_PWMS_PERIOD_BY_IDX(USER_NODE, 0) == PWM_USEC(100));
BUILD_ASSERT(DT_PWMS_PERIOD_BY_IDX(USER_NODE, 1) == PWM_USEC(100));

/* The permit can expire while a task is blocked in CAN/flash code.
 * The timer interrupt clears both compare registers without waiting on a task
 * or a driver lock. Hardware latches the zero within one 100 us PWM period. */
BUILD_ASSERT(DT_PWMS_CHANNEL_BY_IDX(USER_NODE, 0) == 2 &&
             DT_PWMS_CHANNEL_BY_IDX(USER_NODE, 1) == 2);
#define ENABLE_TIMER(i) ((TIM_TypeDef *)DT_REG_ADDR(DT_PARENT(DT_PWMS_CTLR_BY_IDX(USER_NODE, i))))

void pcb_rear_off(void) {
    LL_TIM_OC_SetCompareCH2(ENABLE_TIMER(0), 0);
    LL_TIM_OC_SetCompareCH2(ENABLE_TIMER(1), 0);
}

static void expire_permit(struct k_timer *timer) {
    ARG_UNUSED(timer);
    pcb_rear_off();
}

K_TIMER_DEFINE(permit_cutoff, expire_permit, NULL);

/* Reclaim both enable pads as low GPIOs if a device fails. The caller
 * exits the actuator task after a failure, so no later command re-enables it. */
static int force_off(int cause) {
    for (size_t i = 0; i < ARRAY_SIZE(enable_pins); i++) {
        if (gpio_is_ready_dt(&enable_pins[i]))
            (void)gpio_pin_configure_dt(&enable_pins[i], GPIO_OUTPUT_INACTIVE);
    }
    for (size_t i = 0; i < ARRAY_SIZE(inputs); i++) {
        if (gpio_is_ready_dt(&inputs[i]))
            (void)gpio_pin_configure_dt(&inputs[i], GPIO_OUTPUT_INACTIVE);
    }
    return cause;
}

static int write_duty(uint8_t percent) {
    for (size_t i = 0; i < ARRAY_SIZE(enables); i++) {
        int rc = pwm_set_pulse_dt(&enables[i], enables[i].period / 100U * percent);
        if (rc)
            return rc;
    }
    return 0;
}

int pcb_rear_init(void) {
    for (size_t i = 0; i < ARRAY_SIZE(enables); i++) {
        if (!pwm_is_ready_dt(&enables[i]) || !gpio_is_ready_dt(&enable_pins[i]))
            return force_off(-ENODEV);
    }
    int rc = write_duty(0);
    if (rc)
        return force_off(rc);
    for (size_t i = 0; i < ARRAY_SIZE(inputs); i++) {
        if (!gpio_is_ready_dt(&inputs[i]))
            return force_off(-ENODEV);
        rc = gpio_pin_configure_dt(&inputs[i], GPIO_OUTPUT_INACTIVE);
        if (rc)
            return force_off(rc);
    }
    return 0;
}

int pcb_rear_set(bool forward, uint8_t duty, uint64_t expires_ms) {
    if (!duty || !expires_ms) {
        pcb_rear_off();
        return 0;
    }
    static bool forward_selected;
    if (forward != forward_selected) {
        int rc = write_duty(0);
        if (rc)
            return force_off(rc);
        /* Let the 10 kHz enable PWM reach zero before changing bridge inputs.
         * The chassis bench's forward polarity is left IN1/2=01, right IN3/4=10. */
        k_busy_wait(100);
        rc = gpio_pin_set_dt(&inputs[1], forward);
        if (rc)
            return force_off(rc);
        rc = gpio_pin_set_dt(&inputs[2], forward);
        if (rc)
            return force_off(rc);
        forward_selected = forward;
    }
    /* Serialize the two PWM writes with the cutoff ISR. Arm one ms early
     * to cover millisecond scheduling and the hardware PWM update boundary. */
    unsigned int key = irq_lock();
    int rc = 0;
    if (expires_ms <= (uint64_t)k_uptime_get() + 1) {
        pcb_rear_off();
    } else {
        k_timer_start(&permit_cutoff, K_TIMEOUT_ABS_MS(expires_ms - 1), K_NO_WAIT);
        rc = write_duty(duty);
        if (rc)
            pcb_rear_off();
    }
    irq_unlock(key);
    return rc ? force_off(rc) : 0;
}

#endif
