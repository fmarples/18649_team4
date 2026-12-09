#include "pcb_battery.h"
#include "battery_guard.h"
#include "pcb_permit.h"
#include "lab5_runtime.h"

#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <stm32_ll_adc.h>

#define PACK_CHANNEL 3U
#define VREF_CHANNEL DT_IO_CHANNELS_INPUT(DT_NODELABEL(vref))
#define SAMPLE_PERIOD_MS 10
#define ARM_BUTTON BIT(1)

struct pack_reading {
    int64_t sampled_ms;
    uint16_t pack_mv;
    bool permit;
};

K_SEM_DEFINE(battery_started, 0, 1);
static void (*send_can)(unsigned, const struct can_frame *);
static const struct device *const adc = DEVICE_DT_GET(DT_NODELABEL(adc1));
static bool adc_ready;
static uint16_t factory_vref;
static struct k_spinlock guard_lock;
static battery_guard guard;
static uint32_t sample_sequence;
static uint16_t last_vdda_mv;

static int configure_channel(unsigned int channel)
{
    const struct adc_channel_cfg cfg = {
        .gain = ADC_GAIN_1,
        .reference = ADC_REF_INTERNAL,
        .acquisition_time = ADC_ACQ_TIME(ADC_ACQ_TIME_TICKS, 480),
        .channel_id = channel,
    };
    return adc_channel_setup(adc, &cfg);
}

static int configure_adc(void)
{
    /* The zero-initialized guard starts disarmed. Never reset a runtime latch. */
    if (!device_is_ready(adc)) {
        return -ENODEV;
    }
    factory_vref = *(const volatile uint16_t *)DT_PROP(DT_NODELABEL(vref), vrefint_cal_addr);
    if (factory_vref == 0 || factory_vref >= 4095U) {
        return -ENODATA;
    }
    int rc = configure_channel(PACK_CHANNEL);
    if (!rc) {
        rc = configure_channel(VREF_CHANNEL);
    }
    if (rc) {
        return rc;
    }
    /* STM32F401 needs TSVREFE enabled to expose its internal reference. */
    ADC_Common_TypeDef *common = __LL_ADC_COMMON_INSTANCE(ADC1);
    LL_ADC_SetCommonPathInternalCh(common, LL_ADC_GetCommonPathInternalCh(common) |
                                           LL_ADC_PATH_INTERNAL_VREFINT);
    k_sleep(K_MSEC(10));  /* Stabilizes VREFINT and the PCB's 100 nF divider filter. */
    adc_ready = true;
    return 0;
}

static int read_channel(unsigned int channel, uint16_t *raw)
{
    const struct adc_sequence seq = {
        .channels = BIT(channel),
        .buffer = raw,
        .buffer_size = sizeof(*raw),
        .resolution = 12,
    };
    return adc_read(adc, &seq);
}

static struct pack_reading sample_pack(void)
{
    uint16_t ref_raw = 0, pack_raw = 0;
    uint32_t vdda_mv = 0, pack_mv = 0;
    int64_t started_ms = k_uptime_get();
    /* Individual conversions avoid IRQ scan overruns on the F401 without DMA. */
    bool valid = adc_ready && read_channel(VREF_CHANNEL, &ref_raw) == 0 &&
                 ref_raw > 0 && ref_raw < 4095U && read_channel(PACK_CHANNEL, &pack_raw) == 0;
    if (valid) {
        vdda_mv = (factory_vref * DT_PROP(DT_NODELABEL(vref), vrefint_cal_mv) +
                   ref_raw / 2U) / ref_raw;
        valid = vdda_mv <= UINT16_MAX && battery_adc_to_mv(pack_raw, vdda_mv, &pack_mv);
    }

    k_spinlock_key_t key = k_spin_lock(&guard_lock);
    int64_t now_ms = k_uptime_get();
    valid = valid && now_ms - started_ms <= BATTERY_MAX_AGE_MS;
    battery_guard_sample(&guard, (uint32_t)started_ms, pack_mv, valid);
    last_vdda_mv = vdda_mv <= UINT16_MAX ? (uint16_t)vdda_mv : 0;
    ++sample_sequence;
    struct pack_reading reading = {
        .sampled_ms = started_ms,
        .pack_mv = (uint16_t)guard.pack_mv,
        .permit = battery_guard_can_drive(&guard, (uint32_t)now_ms),
    };
    k_spin_unlock(&guard_lock, key);
    return reading;
}

void pcb_battery_control(const struct lab3_ctrl *ctrl, uint32_t received_ms, bool healthy)
{
    k_spinlock_key_t key = k_spin_lock(&guard_lock);
    battery_guard_arm_control(&guard, k_uptime_get_32(), received_ms,
                              (ctrl->buttons & ARM_BUTTON) != 0,
                              ctrl->throttle == 0 && ctrl->brake == 0, healthy);
    k_spin_unlock(&guard_lock, key);
}

static void send_reading(const struct pack_reading *reading)
{
    uint32_t global_ms;
    int64_t local_ms;
    uint16_t term;
    if (!lab5_battery_clock(&global_ms, &term, &local_ms)) {
        return; /* The rear independently expires its last dated grant. */
    }
    /* Timestamp the ADC acquisition. Time in the CAN queues consumes the
       same freshness budget as time spent in conversion or preempted here. */
    int64_t age_ms = local_ms - reading->sampled_ms;
    bool fresh = age_ms >= 0 && age_ms <= BATTERY_MAX_AGE_MS;
    uint32_t sample_ms = fresh ? global_ms - (uint32_t)age_ms : global_ms;
    struct can_frame frame = {.id = PCB_PERMIT_CAN_ID, .dlc = 8};
    pcb_permit_encode(frame.data, sample_ms, reading->pack_mv, term, fresh && reading->permit);
    send_can(0, &frame);
    send_can(1, &frame);
}

static void battery_thread(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p1);
    ARG_UNUSED(p2);
    ARG_UNUSED(p3);
    k_sem_take(&battery_started, K_FOREVER);
    int rc = configure_adc();
    if (rc) {
        lab5_console_print("Front battery ADC unavailable (%d), motors disabled\n", rc);
    }
    int64_t next_ms = k_uptime_get();
    while (true) {
        struct pack_reading reading = sample_pack();
        send_reading(&reading);
        next_ms += SAMPLE_PERIOD_MS;
        int64_t now_ms = k_uptime_get();
        if (next_ms <= now_ms) {
            next_ms = now_ms + SAMPLE_PERIOD_MS;
        }
        k_sleep(K_TIMEOUT_ABS_MS(next_ms));
    }
}
K_THREAD_DEFINE(pcb_battery_tid, 1536, battery_thread, NULL, NULL, NULL, 4, 0, 0);

void pcb_battery_start(void (*send)(unsigned, const struct can_frame *))
{
    send_can = send;
    k_sem_give(&battery_started);
}

static int battery_status(const struct shell *sh, size_t argc, char **argv)
{
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);
    k_spinlock_key_t key = k_spin_lock(&guard_lock);
    uint32_t now = k_uptime_get_32();
    bool permit = battery_guard_can_drive(&guard, now);
    battery_guard snapshot = guard;
    uint16_t vdda_mv = last_vdda_mv;
    uint32_t sequence = sample_sequence;
    k_spin_unlock(&guard_lock, key);
    if (!snapshot.seen) {
        shell_print(sh, "No battery sample yet; motors disarmed");
        return 0;
    }
    shell_print(sh, "pack_mv=%u vdda_mv=%u sample=%u age_ms=%u permit=%u fault=%u",
                snapshot.pack_mv, vdda_mv, sequence, now - snapshot.last_ms,
                permit, snapshot.fault);
    return 0;
}
SHELL_CMD_REGISTER(battery_status, NULL, "Front battery ADC and drive-permit status", battery_status);
