/*
 * Lab 3 Part 5 demo for NUCLEO-F401RE zones N2 (front) and N3 (rear).
 * Build once per zone with prj_n2.conf or prj_n3.conf; see ../README.md.
 * On the Nucleo, PWM outputs are bench test points. The Team 4 PCB overlays
 * select physical outputs, which start inactive. Rear propulsion stays disabled.
 *
 * Thread priorities (lower number runs first; the MCP2515 driver's RX/INT
 * threads are cooperative and run above all of these):
 *   1 RX dispatch   2 RELAY (N2), BLINK   3 STEER / DRIVE   4 TEST_BTN
 *   5 PID (N3)      6 HB_MON              7 HB_TX           8 FORCE_TX (N2)
 *   10 diagnostics
 */
#include "can_protocol.h"
#include "frame_history.h"
#include "lab5_runtime.h"
#include "timing_probe.h"
#include "timing_stats.h"
#include "timing_trace.h"
#include "zone_state.h"
#include <soc.h>
#include <zephyr/device.h>
#include <zephyr/drivers/can.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/drivers/watchdog.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

#if defined(CONFIG_LAB3_ZONE_N2) == defined(CONFIG_LAB3_ZONE_N3)
#error "Choose exactly one zone: prj_n2.conf or prj_n3.conf"
#endif
#if defined(CONFIG_LAB3_ZONE_N2)
#include "steering_measurement.h"
#define MY_ZONE ZONE_N2
#define MY_HB_ID ID_HB_N2
#define APP_NAME "N2 FRONT"
#define TP_LEFT TP_FL
#define TP_RIGHT TP_FR
#define ACTUATOR_PERIOD PWM_MSEC(20)
#else
#include "pid_measurement.h"
#define MY_ZONE ZONE_N3
#define MY_HB_ID ID_HB_N3
#define APP_NAME "N3 REAR"
#define TP_LEFT TP_RL
#define TP_RIGHT TP_RR
#define ACTUATOR_PERIOD PWM_USEC(100) /* 10 kHz, as the Lab 2 motor bench */
#endif

#define USER_NODE DT_PATH(zephyr_user)
#define PCB_FRONT DT_NODE_HAS_PROP(USER_NODE, team4_pcb_front)
#define PCB_REAR DT_NODE_HAS_PROP(USER_NODE, team4_pcb_rear)
#define TEAM4_PCB (PCB_FRONT || PCB_REAR)

BUILD_ASSERT(!PCB_FRONT || IS_ENABLED(CONFIG_LAB3_ZONE_N2), "Front PCB requires N2 firmware");
BUILD_ASSERT(!PCB_REAR || IS_ENABLED(CONFIG_LAB3_ZONE_N3), "Rear PCB requires N3 firmware");
BUILD_ASSERT(!TEAM4_PCB || !IS_ENABLED(CONFIG_LAB3_SWAP_CAN_AB),
             "The PCB has fixed CAN A/B wiring; remove the Nucleo swap_ab override");
BUILD_ASSERT(!IS_ENABLED(CONFIG_LAB6_PCB_STEERING) || PCB_FRONT,
             "Physical steering requires the Team 4 front PCB overlay");

#define DEBOUNCE_MS 2
#define SINGLE_PRESS_MS 50       /* R2.5: presses less than 50 ms apart are one press */
#define DOUBLE_PRESS_MS 500      /* student clarification: double press within 500 ms */
#define FAULT_MIN_INTERVAL_MS 20 /* catalog: FAULT minimum interarrival */
#define FAULT_SEND_WAIT_MS 50    /* per bus, for a test press or clear to get a transmit buffer */
#define BLINK_HALF_PERIOD_MS 500
#define RX_QUEUE_DEPTH 32

/* Logical bus 0 = A, 1 = B. Everything below indexes by logical bus. */
#if defined(CONFIG_LAB3_SWAP_CAN_AB)
#define BUS_A_NODE DT_NODELABEL(can_b)
#define BUS_B_NODE DT_NODELABEL(can_a)
#else
#define BUS_A_NODE DT_NODELABEL(can_a)
#define BUS_B_NODE DT_NODELABEL(can_b)
#endif
static const struct device *const can_dev[2] = {DEVICE_DT_GET(BUS_A_NODE),
                                                DEVICE_DT_GET(BUS_B_NODE)};
static const struct gpio_dt_spec can_int[2] = {
    GPIO_DT_SPEC_GET(BUS_A_NODE, int_gpios),
    GPIO_DT_SPEC_GET(BUS_B_NODE, int_gpios),
};
static const struct gpio_dt_spec test_button =
    GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), test_button_gpios);
static const struct pwm_dt_spec actuator_pwm = PWM_DT_SPEC_GET(DT_PATH(zephyr_user));
#if PCB_REAR
static const struct pwm_dt_spec right_enable = PWM_DT_SPEC_GET_BY_IDX(USER_NODE, 1);
BUILD_ASSERT(DT_PROP_LEN(USER_NODE, motor_in_gpios) == 4, "L298 needs four direction inputs");
static const struct gpio_dt_spec motor_directions[] = {
    DT_FOREACH_PROP_ELEM_SEP(USER_NODE, motor_in_gpios, GPIO_DT_SPEC_GET_BY_IDX, (,))
};
#endif
static const struct device *const watchdog_dev = DEVICE_DT_GET(DT_NODELABEL(iwdg));

/* dispatch_cycles: cycle count when dispatch took the item (the CAN_RX_x toggle). */
struct rx_item {
    struct can_frame frame;
    uint8_t bus;
    uint32_t received_ms;
    uint32_t dispatch_cycles;
    uint64_t raw_us;
};
K_MSGQ_DEFINE(rx_queue, sizeof(struct rx_item), RX_QUEUE_DEPTH, 4);
#if defined(CONFIG_LAB3_RELAY)
K_MSGQ_DEFINE(relay_queue, sizeof(struct rx_item), 16, 4);
#endif
K_SEM_DEFINE(actuator_wake, 0, 1);
K_SEM_DEFINE(blink_wake, 0, 1);
K_SEM_DEFINE(button_wake, 0, 1);
K_EVENT_DEFINE(app_ready);

/* State shared by dispatch, monitor and actuator tasks; guarded by state_lock. */
K_MUTEX_DEFINE(state_lock);
static struct zone_monitor monitor;
static bool zone_error = true;
/* This zone itself failed (own test press or R4.7 isolation), as opposed to
 * the system error state: N2 then holds steering instead of tracking it. */
static bool zone_failed = true;
static struct lab3_ctrl command;
#ifdef CONFIG_LAB6_PCB_STEERING
#define PCB_STEERING_TIMEOUT_MS 100U
static int64_t ctrl_deadline_ms;
#endif
static uint8_t blink_mode, blink_phase;
static bool blink_seen;
static uint32_t blink_ms, blink_count;
static uint8_t tx_seq[ID_FORCE + 1];
static int64_t last_fault_ms;
static bool fault_sent;
/* Own test-button latch: HB_TX stays silent until any FAULT clear (clarification). */
static bool hb_silenced;

/* Dedup and relay claims, guarded by history_lock (dispatch and RELAY). */
K_MUTEX_DEFINE(history_lock);
static struct frame_history history;

static atomic_t rx_dropped, duplicates, bad_crc, tx_rejected[2], tx_completed[2], tx_failed[2];
static atomic_t can_state[2], can_state_changes[2], int_kicks[2], tx_recoveries[2];
static atomic_t can_tx_errors[2], can_rx_errors[2];
#if defined(CONFIG_LAB3_RELAY)
static atomic_t relay_sent, relay_failed, relay_stale, relay_dropped, relay_gated;
/* RELAY C (clarification #6) per forwarded frame: CAN_RX_x toggle to RELAY_TX
 * toggle, in cycles. Written by RELAY only; the console prints and clears the
 * window maximum every 5 s. */
static atomic_t relay_c_max, relay_c_window_max;
#endif
static int watchdog_channel = -1;

static void wait_ready(void) { k_event_wait(&app_ready, BIT(0), false, K_FOREVER); }

/* Phase-locked periodic release; overruns skip missed periods instead of drifting. */
static void periodic_wait(int64_t *next_ms, uint32_t period_ms) {
    *next_ms += period_ms;
    int64_t now = k_uptime_get();
    if (*next_ms <= now)
        *next_ms += ((now - *next_ms) / period_ms + 1) * period_ms;
    k_sleep(K_TIMEOUT_ABS_MS(*next_ms));
}

/* Recompute the zone state, drive ERR and DEG_A/B, and wake the output tasks
 * on an error-state change. Called by HB_MON every 20 ms and after events that
 * can change the state immediately (CTRL, FAULT, test button, bad input). */
static struct zone_health refresh_state(void) {
    k_mutex_lock(&state_lock, K_FOREVER);
    struct zone_health h = zone_monitor_evaluate(&monitor, k_uptime_get_32());
    h.error = lab5_error() || monitor.latched || !monitor.ctrl_seen;
    bool failed = hb_silenced || h.isolated;
    bool changed = h.error != zone_error || failed != zone_failed;
    zone_error = h.error;
    zone_failed = failed;
    lab3_trace_set(TP_ERR, h.error);
    lab3_trace_set(TP_DEG_A, h.degraded[0]);
    lab3_trace_set(TP_DEG_B, h.degraded[1]);
    k_mutex_unlock(&state_lock);
    if (changed) {
        k_sem_give(&actuator_wake);
        k_sem_give(&blink_wake);
    }
    return h;
}

static void can_tx_done(const struct device *dev, int status, void *user_data) {
    ARG_UNUSED(dev);
    unsigned bus = (unsigned)(uintptr_t)user_data;
    atomic_inc(status == 0 ? &tx_completed[bus] : &tx_failed[bus]);
}

/* Queue one frame on one controller; never waits for the wire ACK. */
static int submit(unsigned bus, const struct can_frame *f, k_timeout_t timeout) {
    if (!lab3_measurement_tx_enabled())
        return -EACCES;
    uint32_t start = lab3_timing_start();
    lab3_trace_toggle(bus == 0 ? TP_CAN_TX_A : TP_CAN_TX_B);
    int rc = can_send(can_dev[bus], f, timeout, can_tx_done, (void *)(uintptr_t)bus);
    lab3_timing_end(T_CAN_TX, start);
    return rc;
}

static void lab5_send(unsigned bus, const struct can_frame *frame);
struct lab5_tx_item {
    struct can_frame frame;
    uint64_t queued_us;
};
K_MSGQ_DEFINE(lab5_tx_a, sizeof(struct lab5_tx_item), 128, 4);
K_MSGQ_DEFINE(lab5_tx_b, sizeof(struct lab5_tx_item), 128, 4);
static void lab5_send(unsigned bus, const struct can_frame *frame) {
    struct lab5_tx_item item = {.frame = *frame, .queued_us = lab5_raw_us()};
    if (k_msgq_put(bus ? &lab5_tx_b : &lab5_tx_a, &item, K_NO_WAIT))
        atomic_inc(&tx_rejected[bus]);
}
static void lab5_tx_thread(void *bus_arg, void *b, void *c) {
    ARG_UNUSED(b);
    ARG_UNUSED(c);
    unsigned bus = (uintptr_t)bus_arg;
    wait_ready();
    struct lab5_tx_item item;
    while (true) {
        k_msgq_get(bus ? &lab5_tx_b : &lab5_tx_a, &item, K_FOREVER);
        if (item.frame.id < 0x81 || item.frame.id > 0x83) {
            if (submit(bus, &item.frame, K_MSEC(2)) != 0)
                atomic_inc(&tx_rejected[bus]);
            continue;
        }
        /* REF carries the time it is handed to the controller: add our queue
         * residence, and stamp again on every attempt so a wait for a free
         * transmit buffer is counted too. Frames already in the controller,
         * SPI and the wire are covered by the fixed can_delay_us. */
        uint32_t stamp = 0;
        for (unsigned i = 0; i < 4; i++)
            stamp |= (uint32_t)item.frame.data[3 + i] << (8 * i);
        uint64_t started = lab5_raw_us();
        int rc;
        do {
            uint32_t t = stamp + (uint32_t)(lab5_raw_us() - item.queued_us);
            for (unsigned i = 0; i < 4; i++)
                item.frame.data[3 + i] = (uint8_t)(t >> (8 * i));
            lab3_seal(&item.frame);
            rc = submit(bus, &item.frame, K_NO_WAIT);
            if (rc == -EAGAIN)
                k_sleep(K_USEC(100));
        } while (rc == -EAGAIN && lab5_raw_us() - started < 2000);
        if (rc != 0)
            atomic_inc(&tx_rejected[bus]);
    }
}
K_THREAD_DEFINE(lab5_tx_a_tid, 1024, lab5_tx_thread, (void *)0, NULL, NULL, 3, 0, 0);
K_THREAD_DEFINE(lab5_tx_b_tid, 1024, lab5_tx_thread, (void *)1, NULL, NULL, 3, 0, 0);

/* The send helper: one sequence number per logical message, queued on A then B
 * back to back. A disconnected bus keeps its three TX buffers full, so the
 * first pass never waits; only then are full mailboxes retried briefly. */
/* Send one frame on both buses. `wait` bounds how long a busy controller is
 * given to free a transmit buffer before the copy for that bus is dropped. */
static void send_both_within(struct can_frame *f, k_timeout_t wait) {
    k_mutex_lock(&state_lock, K_FOREVER);
    f->data[0] = (f->data[0] & 0xF0) | (tx_seq[f->id] & 0x0F);
    tx_seq[f->id]++;
    k_mutex_unlock(&state_lock);
    lab3_seal(f);
    int rc[2];
    for (unsigned bus = 0; bus < 2; ++bus)
        rc[bus] = submit(bus, f, K_NO_WAIT);
    for (unsigned bus = 0; bus < 2; ++bus) {
        if (rc[bus] == -EAGAIN)
            rc[bus] = submit(bus, f, wait);
        if (rc[bus] != 0 && rc[bus] != -EACCES)
            atomic_inc(&tx_rejected[bus]);
    }
}
static void send_both(struct can_frame *f) { send_both_within(f, K_MSEC(1)); }

/* FAULT on both buses, at most one per 20 ms (catalog minimum interval) from
 * this node. Test-button press and clear wait for their slot, so only the
 * TEST_BTN thread may block here; repeatable reports (bad input, zone loss)
 * are dropped inside the interval. */
static void send_fault(uint8_t failing_zone, enum fault_reason reason) {
    bool must_send = reason == FAULT_TEST_BUTTON || reason == FAULT_CLEAR;
    int64_t now = k_uptime_get();
    k_mutex_lock(&state_lock, K_FOREVER);
    int64_t slot = fault_sent ? MAX(now, last_fault_ms + FAULT_MIN_INTERVAL_MS) : now;
    bool send = must_send || slot == now;
    if (send) {
        last_fault_ms = slot;
        fault_sent = true;
    }
    k_mutex_unlock(&state_lock);
    if (!send)
        return;
    if (slot > now)
        k_sleep(K_TIMEOUT_ABS_MS(slot));
    struct can_frame f;
    lab3_pack_fault(&f, failing_zone, reason, MY_ZONE);
    /* A test press or clear is sent once and nothing repeats it. On November 18
     * a clear found all transmit buffers busy for 1 ms just after heartbeats
     * resumed and was dropped on both buses, leaving the other zones latched. */
    if (must_send)
        send_both_within(&f, K_MSEC(FAULT_SEND_WAIT_MS));
    else
        send_both(&f);
}

/* Releasing the latch also resumes heartbeats silenced by this node's test button. */
static void set_latch(bool latched) {
    k_mutex_lock(&state_lock, K_FOREVER);
    monitor.latched = latched;
    if (!latched)
        hb_silenced = false;
    k_mutex_unlock(&state_lock);
}

/* Out-of-range or corrupted CTRL: this zone enters error and reports it. */
static void bad_input(enum fault_reason reason) {
    set_latch(true);
    refresh_state();
    send_fault(MY_ZONE, reason);
}

/* Driver RX callback (MCP2515 driver thread): copy and enqueue only. */
static void can_rx_callback(const struct device *dev, struct can_frame *frame, void *user_data) {
    ARG_UNUSED(dev);
    struct rx_item item = {.frame = *frame,
                           .bus = (uint8_t)(uintptr_t)user_data,
                           .received_ms = k_uptime_get_32(),
                           .raw_us = lab5_raw_us()};
    if (k_msgq_put(&rx_queue, &item, K_NO_WAIT) != 0)
        atomic_inc(&rx_dropped);
}

static void can_state_callback(const struct device *dev, enum can_state state,
                               struct can_bus_err_cnt err_cnt, void *user_data) {
    ARG_UNUSED(dev);
    unsigned bus = (unsigned)(uintptr_t)user_data;
    atomic_set(&can_state[bus], state);
    atomic_set(&can_tx_errors[bus], err_cnt.tx_err_cnt);
    atomic_set(&can_rx_errors[bus], err_cnt.rx_err_cnt);
    atomic_inc(&can_state_changes[bus]);
}

static void handle_ctrl(const struct can_frame *f, uint32_t received_ms) {
    struct lab3_ctrl c;
    if (!lab3_ctrl_decode(f, &c)) {
        bad_input(FAULT_BAD_CTRL);
        return;
    }
    k_mutex_lock(&state_lock, K_FOREVER);
    command = c;
#ifdef CONFIG_LAB6_PCB_STEERING
    int64_t now_ms = k_uptime_get();
    uint32_t queued_ms = (uint32_t)now_ms - received_ms;
    ctrl_deadline_ms = now_ms + PCB_STEERING_TIMEOUT_MS - queued_ms;
#else
    ARG_UNUSED(received_ms);
#endif
    zone_monitor_ctrl(&monitor);
    k_mutex_unlock(&state_lock);
#ifdef CONFIG_LAB6_PCB_STEERING
    /* Publish the updated health before scheduling physical motion. */
    refresh_state();
    k_sem_give(&actuator_wake);
#else
    k_sem_give(&actuator_wake);
    refresh_state(); /* the first fresh CTRL may end the error state */
#endif
}

static void handle_fault(const struct can_frame *f) {
    uint8_t reason = f->data[2];
    if (reason == FAULT_ZONE_LOST)
        return; /* informational; HB_MON detects loss locally */
    set_latch(reason != FAULT_CLEAR);
    refresh_state();
}

/* The one dispatch path: record per-bus traffic (R4.7 counts any frame from
 * another node, including our own frames that N2 relays back) and heartbeats,
 * validate, drop our own frames, drop the duplicate copy by (ID, source, seq),
 * hand first copies to RELAY, then to the tasks. */
static void dispatch(const struct rx_item *item) {
    const struct can_frame *f = &item->frame;
    lab3_trace_toggle(item->bus == 0 ? TP_CAN_RX_A : TP_CAN_RX_B);
    k_mutex_lock(&state_lock, K_FOREVER);
    zone_monitor_traffic(&monitor, item->bus, item->received_ms);
    k_mutex_unlock(&state_lock);
    if (lab5_runtime_receive(item->bus, f, item->raw_us))
        return;
    uint8_t hb_zone = lab3_heartbeat_zone(f->id);
    bool valid = lab3_frame_valid(f);
    bool own = valid && lab3_frame_origin(f) == MY_ZONE;
    k_mutex_lock(&state_lock, K_FOREVER);
    zone_monitor_traffic(&monitor, item->bus, item->received_ms);
    if (valid && !own && hb_zone)
        zone_monitor_heartbeat(&monitor, hb_zone, item->bus, item->received_ms);
    k_mutex_unlock(&state_lock);
    if (!valid) {
        atomic_inc(&bad_crc);
        if (f->id == ID_CTRL)
            bad_input(FAULT_BAD_CRC);
        return;
    }
    if (own)
        return;
    struct frame_key key = {
        .id = (uint16_t)f->id, .source = lab3_dedup_source(f), .seq = f->data[0] & 0x0F};
    k_mutex_lock(&history_lock, K_FOREVER);
    enum frame_observation seen = frame_observe(&history, key, item->bus, item->received_ms);
    k_mutex_unlock(&history_lock);
    if (seen != FRAME_NEW) {
        atomic_inc(seen == FRAME_DUPLICATE ? &duplicates : &rx_dropped);
        return;
    }
#if defined(CONFIG_LAB3_RELAY)
    /* Relay before local processing: the forwarded copy is on N3's brake path. */
    if (k_msgq_put(&relay_queue, item, K_NO_WAIT) != 0)
        atomic_inc(&relay_dropped);
#endif
    switch (f->id) {
    case ID_CTRL:
        handle_ctrl(f, item->received_ms);
        break;
    case ID_BLINK:
        k_mutex_lock(&state_lock, K_FOREVER);
        blink_mode = f->data[1];
        blink_phase = f->data[2] & 1;
        blink_seen = true;
        blink_ms = item->received_ms;
        blink_count++;
        k_mutex_unlock(&state_lock);
        k_sem_give(&blink_wake);
        break;
    case ID_FAULT:
        handle_fault(f);
        break;
    default: /* heartbeats recorded above; FORCE is for N1 */
        break;
    }
}

static void rx_dispatch_thread(void *a, void *b, void *c) {
    ARG_UNUSED(a);
    ARG_UNUSED(b);
    ARG_UNUSED(c);
    wait_ready();
    struct rx_item item;
    while (true) {
        k_mutex_lock(&state_lock, K_FOREVER);
        uint32_t wait_ms = zone_monitor_next_change_ms(&monitor, k_uptime_get_32());
        k_mutex_unlock(&state_lock);
        if (k_msgq_get(&rx_queue, &item, wait_ms == UINT32_MAX ? K_FOREVER : K_MSEC(wait_ms)) !=
            0) {
            refresh_state(); /* a bus just reached 60 ms of silence: DEG_x now, not at HB_MON */
            continue;
        }
        enum lab3_timing_id task = item.bus == 0 ? T_RX_DISPATCH_A : T_RX_DISPATCH_B;
        uint32_t start = lab3_task_start(task);
        item.dispatch_cycles = start;
        dispatch(&item);
        lab3_timing_end(T_RX_DISPATCH, start);
        lab3_task_end(task, start);
    }
}
K_THREAD_DEFINE(rx_dispatch_tid, 2048, rx_dispatch_thread, NULL, NULL, NULL, 1, 0, 0);

#if defined(CONFIG_LAB3_RELAY)
/* RELAY (N2 only, priority 2): forward a foreign first copy to the other bus
 * only while its origin has sent no heartbeat there for 60 ms, and unless that
 * bus already delivered it. Relaying a present origin's frame can start
 * bit-identical with the original on a two-node bus (N3 off B: Pi and N2 only);
 * neither copy is ACKed and both retry in lockstep forever. History claims make
 * it loop-free. */
static void relay_thread(void *a, void *b, void *c) {
    ARG_UNUSED(a);
    ARG_UNUSED(b);
    ARG_UNUSED(c);
    wait_ready();
    struct rx_item item;
    while (true) {
        if (k_msgq_get(&relay_queue, &item, K_FOREVER) != 0)
            continue;
        uint32_t start = lab3_task_start(T_RELAY);
        unsigned destination = item.bus ^ 1U;
        k_mutex_lock(&state_lock, K_FOREVER);
        bool origin_present = zone_monitor_present(&monitor, lab3_frame_origin(&item.frame),
                                                   destination, k_uptime_get_32());
        k_mutex_unlock(&state_lock);
        if (origin_present) {
            atomic_inc(&relay_gated);
            lab3_task_end(T_RELAY, start);
            continue;
        }
        struct frame_key key = {.id = (uint16_t)item.frame.id,
                                .source = lab3_dedup_source(&item.frame),
                                .seq = item.frame.data[0] & 0x0F};
        k_mutex_lock(&history_lock, K_FOREVER);
        enum relay_claim claim =
            frame_claim_relay(&history, key, item.bus, item.received_ms, k_uptime_get_32());
        k_mutex_unlock(&history_lock);
        if (claim == RELAY_SEND) {
            int rc = submit(destination, &item.frame, K_MSEC(1));
            lab3_trace_toggle(TP_RELAY_TX); /* clarification #6: after the send returns */
            atomic_val_t relay_c = (atomic_val_t)(k_cycle_get_32() - item.dispatch_cycles);
            if (relay_c > atomic_get(&relay_c_max))
                atomic_set(&relay_c_max, relay_c);
            if (relay_c > atomic_get(&relay_c_window_max))
                atomic_set(&relay_c_window_max, relay_c);
            atomic_inc(rc == 0 ? &relay_sent : &relay_failed);
        } else if (claim == RELAY_STALE) {
            atomic_inc(&relay_stale);
        }
        lab3_task_end(T_RELAY, start);
    }
}
K_THREAD_DEFINE(relay_tid, 1536, relay_thread, NULL, NULL, NULL, 2, 0, 0);
#endif

#ifdef CONFIG_LAB6_PCB_STEERING
/* The PCB can drive a real servo. Stop sending pulses on a stale input or a
 * system fault, even if other traffic continues and no more CTRL frames arrive. */
static void actuator_thread(void *a, void *b, void *c) {
    ARG_UNUSED(a);
    ARG_UNUSED(b);
    ARG_UNUSED(c);
    wait_ready();
    k_timeout_t next_check = K_FOREVER;
    while (true) {
        k_sem_take(&actuator_wake, next_check);
        k_mutex_lock(&state_lock, K_FOREVER);
        bool active = monitor.ctrl_seen && !zone_error && !zone_failed &&
                      k_uptime_get() < ctrl_deadline_ms;
        uint32_t pulse = active ? PWM_USEC(lab3_steering_pulse(command.steer)) : 0;
        int rc = pwm_set_dt(&actuator_pwm, ACTUATOR_PERIOD, pulse);
        next_check = active ? K_TIMEOUT_ABS_MS(ctrl_deadline_ms) : K_FOREVER;
        k_mutex_unlock(&state_lock);
        if (rc) {
            (void)pwm_set_dt(&actuator_pwm, ACTUATOR_PERIOD, 0);
            lab5_console_print("Front servo PWM fault; steering disabled until reset\n");
            return;
        }
    }
}
#elif !TEAM4_PCB
/* STEER (N2) / DRIVE (N3): apply the latest command or the error fail-safe.
 * N2: SRV follows CTRL, also in the system error state (R3); only when this
 * zone itself failed (own test press or isolation) does it hold the last pulse
 * (R4.7 "steering held"). No pulse until the first valid CTRL.
 * N3: DIR_A high selects forward and PWM_OUT carries throttle duty; brake or
 * error drops DIR_A and holds PWM_OUT high (L298 enable-high, equal-input brake). */
static void actuator_thread(void *a, void *b, void *c) {
    ARG_UNUSED(a);
    ARG_UNUSED(b);
    ARG_UNUSED(c);
    wait_ready();
    while (true) {
        k_sem_take(&actuator_wake, K_FOREVER);
        k_mutex_lock(&state_lock, K_FOREVER);
        struct lab3_ctrl now = command;
        bool error = zone_error, failed = zone_failed, commanded = monitor.ctrl_seen;
        k_mutex_unlock(&state_lock);
        uint32_t start = lab3_task_start(T_STEER_DRIVE);
#if defined(CONFIG_LAB3_ZONE_N2)
        ARG_UNUSED(error);
        lab3_trace_set(TP_STEER, 1);
        if (commanded && !failed)
            (void)pwm_set_dt(&actuator_pwm, ACTUATOR_PERIOD,
                             PWM_USEC(lab3_steering_pulse(now.steer)));
        lab3_trace_set(TP_STEER, 0);
#else
        ARG_UNUSED(failed);
        ARG_UNUSED(commanded);
        if (error || now.brake > 0) {
            lab3_trace_set(TP_DIR_A, 0);
            (void)pwm_set_dt(&actuator_pwm, ACTUATOR_PERIOD, ACTUATOR_PERIOD);
        } else {
            (void)pwm_set_dt(&actuator_pwm, ACTUATOR_PERIOD, ACTUATOR_PERIOD / 100U * now.throttle);
            lab3_trace_set(TP_DIR_A, 1);
        }
        lab3_trace_toggle(TP_PWM_SET); /* as Lab 2: just after the timer write */
#endif
        lab3_task_end(T_STEER_DRIVE, start);
    }
}
#endif
#if !TEAM4_PCB || defined(CONFIG_LAB6_PCB_STEERING)
K_THREAD_DEFINE(actuator_tid, 1024, actuator_thread, NULL, NULL, NULL, 3, 0, 0);
#endif

/* How long after its global-time boundary each lamp phase change was seen, in
 * microseconds: all-time and per-diagnostic-window maxima, the count at or over
 * 500 us, and the number of changes. Printed as BLINK_EDGE. */
static atomic_t blink_late_max, blink_late_window, blink_late_over, blink_edges;

/* Every lamp phase is computed from global time; packet arrival never rephases it.
 * Priority 0, above all CAN and Raft work, and no raft_lock: an edge must not
 * wait behind either. It sleeps until 250 us before the next boundary, waking
 * early for a mode or error change (blink_wake) and at least every 5 ms to
 * follow clock slew, then busy-waits so the edge lands on the boundary. A
 * 200 us poll here cost enough CPU to starve the watchdog feed in a burst.
 * It also drives PPS: high on each whole global second (always a lamp
 * boundary) and low 1 ms later. From the protocol thread the pulse was up to
 * 1.6 ms off between the two boards (scope, November 18). */
#define BLINK_SPIN_US 250U
#define PPS_PULSE_US 1000U
#define BLINK_POLL_US 5000U
static void blink_thread(void *a, void *b, void *c) {
    ARG_UNUSED(a);
    ARG_UNUSED(b);
    ARG_UNUSED(c);
    wait_ready();
    bool last_phase = false, last_paused = false, pps_high = false;
    uint64_t last_global = 0, pps_second = UINT64_MAX, pps_off = 0;
    while (true) {
        k_mutex_lock(&state_lock, K_FOREVER);
        uint8_t mode = blink_mode;
        bool error = zone_error;
        bool fresh = blink_seen && k_uptime_get_32() - blink_ms < BLINK_TIMEOUT_MS;
        bool paused = hb_silenced;
        k_mutex_unlock(&state_lock);
        if (paused != last_paused) {
            lab5_pause(paused);
            last_paused = paused;
        }
        unsigned hazard_hz;
        uint64_t global = lab5_blink_time(&hazard_hz);
        /* A slew of up to 50 us backwards must not undo an edge just made. */
        if (global < last_global)
            global = last_global;
        last_global = global;
        if (pps_second == UINT64_MAX)
            pps_second = global / 1000000U; /* no pulse for the second we started in */
        if (global / 1000000U != pps_second) {
            pps_second = global / 1000000U;
            lab5_pps_set(true);
            pps_high = true;
            pps_off = global + PPS_PULSE_US;
        } else if (pps_high && global >= pps_off) {
            lab5_pps_set(false);
            pps_high = false;
        }
        uint32_t half_period = error ? 1000000U / (2U * hazard_hz) : 500000U;
        bool phase = ((global / half_period) & 1U) == 0;
        if (phase != last_phase) {
            atomic_val_t late = (atomic_val_t)(global % half_period);
            last_phase = phase;
            if (late > atomic_get(&blink_late_max))
                atomic_set(&blink_late_max, late);
            if (late > atomic_get(&blink_late_window))
                atomic_set(&blink_late_window, late);
            if (late >= 500)
                atomic_inc(&blink_late_over);
            atomic_inc(&blink_edges);
        }
        if (error)
            mode = BLINK_HAZARD;
        else if (!fresh)
            mode = BLINK_OFF;
        lab3_trace_set(TP_LEFT, phase && (mode == BLINK_LEFT || mode == BLINK_HAZARD));
        lab3_trace_set(TP_RIGHT, phase && (mode == BLINK_RIGHT || mode == BLINK_HAZARD));
        uint32_t to_edge = half_period - (uint32_t)(global % half_period);
        if (pps_high)
            to_edge = MIN(to_edge, (uint32_t)(pps_off - global));
        if (to_edge <= BLINK_SPIN_US)
            k_busy_wait(to_edge);
        else
            (void)k_sem_take(&blink_wake, K_USEC(MIN(BLINK_POLL_US, to_edge - BLINK_SPIN_US)));
    }
}
K_THREAD_DEFINE(blink_tid, 1024, blink_thread, NULL, NULL, NULL, 0, 0, 0);

/* GPIO ISR only wakes TEST_BTN; debounce, state and CAN TX run in the thread. */
static struct gpio_callback button_callback;
static void button_isr(const struct device *port, struct gpio_callback *cb, gpio_port_pins_t pins) {
    ARG_UNUSED(port);
    ARG_UNUSED(cb);
    ARG_UNUSED(pins);
    k_sem_give(&button_wake);
}

/* TEST_BTN: single press latches error, sends one FAULT and stops this node's
 * heartbeats; a second press within 500 ms clears every zone's latch with a
 * FAULT clear and resumes them. */
static void button_thread(void *a, void *b, void *c) {
    ARG_UNUSED(a);
    ARG_UNUSED(b);
    ARG_UNUSED(c);
    wait_ready();
    bool stable = gpio_pin_get_dt(&test_button) > 0;
    uint32_t last_press_ms = 0, last_edge_ms = 0;
    bool armed = false, pressed_before = false;
    while (true) {
        k_sem_take(&button_wake, K_FOREVER);
        k_msleep(DEBOUNCE_MS);
        bool pressed = gpio_pin_get_dt(&test_button) > 0;
        if (pressed == stable)
            continue; /* bounce or coalesced edge */
        stable = pressed;
        if (!pressed)
            continue;
        uint32_t now = k_uptime_get_32();
        /* Measured from the previous raw press, so chatter never adds up to a second press. */
        bool same_press = pressed_before && (uint32_t)(now - last_edge_ms) < SINGLE_PRESS_MS;
        last_edge_ms = now;
        pressed_before = true;
        if (same_press)
            continue;
        uint32_t start = lab3_task_start(T_TEST_BTN);
        bool clear = armed && (uint32_t)(now - last_press_ms) <= DOUBLE_PRESS_MS;
        set_latch(!clear);
        if (!clear) {
            k_mutex_lock(&state_lock, K_FOREVER);
            hb_silenced = true;
            k_mutex_unlock(&state_lock);
        }
        refresh_state();
        send_fault(MY_ZONE, clear ? FAULT_CLEAR : FAULT_TEST_BUTTON);
        armed = !clear;
        last_press_ms = now;
        lab3_task_end(T_TEST_BTN, start);
    }
}
K_THREAD_DEFINE(button_tid, 1024, button_thread, NULL, NULL, NULL, 4, 0, 0);

#if defined(CONFIG_LAB3_ZONE_N3)
/* PID: Lab 2 velocity calculation on synthetic samples every 10 ms. There are
 * no encoders in this lab, so DRIVE applies throttle duty directly. */
static void pid_thread(void *a, void *b, void *c) {
    ARG_UNUSED(a);
    ARG_UNUSED(b);
    ARG_UNUSED(c);
    wait_ready();
    struct lab3_pid_measurement pid;
    lab3_pid_measurement_init(&pid);
    int64_t next = k_uptime_get();
    while (true) {
        uint32_t start = lab3_task_start(T_PID);
        lab3_trace_set(TP_PID, 1);
        struct lab3_pid_result result = lab3_pid_measurement_step(&pid);
        lab3_trace_set(TP_PID, 0);
        lab3_task_end(T_PID, start);
        __ASSERT(result.status == 0, "Synthetic Lab 2 PID calculation failed");
        ARG_UNUSED(result);
        periodic_wait(&next, 10);
    }
}
K_THREAD_DEFINE(pid_tid, 1024, pid_thread, NULL, NULL, NULL, 5, 0, 0);
#endif

/* The MCP2515 INT line is edge-triggered in Zephyr. An edge missed while INT is
 * already low (seen twice as a dead CAN B on Oct 21) leaves the controller
 * unserviced forever. INT held low across two 20 ms checks cannot be a pending
 * frame, so pend the EXTI line in software to rerun the driver's handler. */
static void kick_stuck_int(bool *was_active) {
    for (unsigned bus = 0; bus < 2; ++bus) {
        bool active = gpio_pin_get_dt(&can_int[bus]) > 0;
        if (active && was_active[bus]) {
            EXTI->SWIER = BIT(can_int[bus].pin);
            atomic_inc(&int_kicks[bus]);
        }
        was_active[bus] = active;
    }
}

/* A controller that has finished no transmission for TX_STALL_CHECKS monitor
 * periods while frames for it keep being refused is restarted, at most once
 * per TX_RESTART_MS. N3's bus B has been found in this state twice (October
 * 21 and November 18): still receiving and error-active, every send refused,
 * no completion, cured only by a board reset. An unplugged bus looks the same
 * and is restarted too; that only aborts the frames nobody would acknowledge. */
#define TX_STALL_CHECKS 25
#define TX_RESTART_MS 2000
static void recover_stuck_tx(void) {
    static atomic_val_t finished[2], refused[2];
    static uint8_t stalled[2];
    static int64_t restarted_ms[2];
    for (unsigned bus = 0; bus < 2; ++bus) {
        atomic_val_t done = atomic_get(&tx_completed[bus]) + atomic_get(&tx_failed[bus]);
        atomic_val_t no = atomic_get(&tx_rejected[bus]);
        if (done != finished[bus])
            stalled[bus] = 0;
        else if (no != refused[bus] && stalled[bus] < UINT8_MAX)
            stalled[bus]++;
        finished[bus] = done;
        refused[bus] = no;
        if (stalled[bus] >= TX_STALL_CHECKS && k_uptime_get() - restarted_ms[bus] >= TX_RESTART_MS) {
            (void)can_stop(can_dev[bus]);
            (void)can_start(can_dev[bus]);
            atomic_inc(&tx_recoveries[bus]);
            stalled[bus] = 0;
            restarted_ms[bus] = k_uptime_get();
        }
    }
}

/* HB_MON: every 20 ms, per-bus liveness to DEG_A/DEG_B, error state to ERR,
 * FAULT on a peer zone's failure, and the only watchdog feed. */
static void monitor_thread(void *a, void *b, void *c) {
    ARG_UNUSED(a);
    ARG_UNUSED(b);
    ARG_UNUSED(c);
    wait_ready();
    bool was_alive[ZONE_SLOTS] = {false};
    bool int_was_active[2] = {false};
    int64_t next = k_uptime_get();
    while (true) {
        uint32_t start = lab3_task_start(T_HB_MON);
        struct zone_health h = refresh_state();
        for (uint8_t zone = ZONE_N1; zone <= ZONE_N3; ++zone) {
            if (zone == MY_ZONE)
                continue;
            if (was_alive[zone] && !h.alive[zone])
                send_fault(zone, FAULT_ZONE_LOST);
            was_alive[zone] = h.alive[zone];
        }
        kick_stuck_int(int_was_active);
        recover_stuck_tx();
        (void)wdt_feed(watchdog_dev, watchdog_channel);
        lab3_task_end(T_HB_MON, start);
        periodic_wait(&next, HB_PERIOD_MS);
    }
}
K_THREAD_DEFINE(hb_mon_tid, 1024, monitor_thread, NULL, NULL, NULL, 6, 0, 0);

/* HB_TX: zone state and per-bus health every 20 ms, except while silenced by
 * this node's test button. */
static void heartbeat_thread(void *a, void *b, void *c) {
    ARG_UNUSED(a);
    ARG_UNUSED(b);
    ARG_UNUSED(c);
    wait_ready();
    int64_t next = k_uptime_get();
    while (true) {
        uint32_t start = lab3_task_start(T_HB_TX);
        k_mutex_lock(&state_lock, K_FOREVER);
        struct zone_health h = zone_monitor_evaluate(&monitor, k_uptime_get_32());
        bool error = zone_error, silenced = hb_silenced;
        k_mutex_unlock(&state_lock);
        if (!silenced) {
            struct can_frame f;
            lab3_pack_heartbeat(&f, MY_HB_ID, error ? STATE_ERROR : STATE_OK, h.bus_ok[0],
                                h.bus_ok[1]);
            send_both(&f);
        }
        lab3_task_end(T_HB_TX, start);
        periodic_wait(&next, HB_PERIOD_MS);
    }
}
K_THREAD_DEFINE(hb_tx_tid, 1024, heartbeat_thread, NULL, NULL, NULL, 7, 0, 0);

#if defined(CONFIG_LAB3_ZONE_N2)
/* FORCE_TX: dummy signed counter every 50 ms (no force feedback this lab). */
static void force_thread(void *a, void *b, void *c) {
    ARG_UNUSED(a);
    ARG_UNUSED(b);
    ARG_UNUSED(c);
    wait_ready();
    int8_t counter = 0;
    int64_t next = k_uptime_get();
    while (true) {
        uint32_t start = lab3_task_start(T_FORCE_TX);
        struct can_frame f;
        lab3_pack_force(&f, counter++);
        send_both(&f);
        lab3_task_end(T_FORCE_TX, start);
        periodic_wait(&next, 50);
    }
}
K_THREAD_DEFINE(force_tid, 1024, force_thread, NULL, NULL, NULL, 8, 0, 0);
#endif

/* Low-priority console every 5 s; nothing prints on the receive path. */
static void diagnostics_thread(void *a, void *b, void *c) {
    ARG_UNUSED(a);
    ARG_UNUSED(b);
    ARG_UNUSED(c);
    wait_ready();
    while (true) {
        k_msleep(5000);
        k_mutex_lock(&state_lock, K_FOREVER);
        struct zone_health h = zone_monitor_evaluate(&monitor, k_uptime_get_32());
        struct lab3_ctrl ctrl = command;
        h.error = zone_error;
        bool latched = monitor.latched, silenced = hb_silenced, commanded = monitor.ctrl_seen;
        k_mutex_unlock(&state_lock);
        lab5_console_print("%s state=%s latched=%d hb_silenced=%d isolated=%d alive=N1:%d,N2:%d,N3:%d deg_a=%d "
               "deg_b=%d "
               "ctrl_seen=%d steer=%d throttle=%u brake=%u\n",
               APP_NAME, h.error ? "ERROR" : "OK", latched, silenced, h.isolated, h.alive[1],
               h.alive[2], h.alive[3], h.degraded[0], h.degraded[1], commanded, ctrl.steer,
               ctrl.throttle, ctrl.brake);
        lab5_console_print("CAN state_a=%d state_b=%d changes_a=%d changes_b=%d int_kicks_a=%d int_kicks_b=%d "
               "rx_dropped=%d dup=%d bad_crc=%d\n",
               (int)atomic_get(&can_state[0]), (int)atomic_get(&can_state[1]),
               (int)atomic_get(&can_state_changes[0]), (int)atomic_get(&can_state_changes[1]),
               (int)atomic_get(&int_kicks[0]), (int)atomic_get(&int_kicks[1]),
               (int)atomic_get(&rx_dropped), (int)atomic_get(&duplicates),
               (int)atomic_get(&bad_crc));
        lab5_console_print("CAN_ERRORS last_state_change tx_a=%d rx_a=%d tx_b=%d rx_b=%d\n",
               (int)atomic_get(&can_tx_errors[0]), (int)atomic_get(&can_rx_errors[0]),
               (int)atomic_get(&can_tx_errors[1]), (int)atomic_get(&can_rx_errors[1]));
        lab5_console_print("TX_COUNTS rejected_a=%d rejected_b=%d completed_a=%d completed_b=%d failed_a=%d "
               "failed_b=%d restarted_a=%d restarted_b=%d\n",
               (int)atomic_get(&tx_rejected[0]), (int)atomic_get(&tx_rejected[1]),
               (int)atomic_get(&tx_completed[0]), (int)atomic_get(&tx_completed[1]),
               (int)atomic_get(&tx_failed[0]), (int)atomic_get(&tx_failed[1]),
               (int)atomic_get(&tx_recoveries[0]), (int)atomic_get(&tx_recoveries[1]));
#if defined(CONFIG_LAB3_RELAY)
        /* k_cyc_to_us_floor32 may evaluate its argument more than once. */
        uint32_t relay_c_all = (uint32_t)atomic_get(&relay_c_max);
        uint32_t relay_c_window = (uint32_t)atomic_set(&relay_c_window_max, 0);
        lab5_console_print("RELAY sent=%d failed=%d stale=%d queue_dropped=%d gated=%d relay_c_us max=%u "
               "window_max=%u\n",
               (int)atomic_get(&relay_sent), (int)atomic_get(&relay_failed),
               (int)atomic_get(&relay_stale), (int)atomic_get(&relay_dropped),
               (int)atomic_get(&relay_gated), k_cyc_to_us_floor32(relay_c_all),
               k_cyc_to_us_floor32(relay_c_window));
#endif
        lab5_console_print("BLINK_EDGE late_us max=%d window_max=%d over_500us=%d edges=%d\n",
               (int)atomic_get(&blink_late_max), (int)atomic_set(&blink_late_window, 0),
               (int)atomic_get(&blink_late_over), (int)atomic_get(&blink_edges));
        for (int id = 0; id < T_COUNT; ++id) {
            uint32_t count = lab3_timing_count(id);
            if (count == 0)
                continue;
            uint32_t cycles = lab3_timing_max_cycles(id);
            lab5_console_print("OBS_TASK zone=%s uptime_ms=%u name=%s max_cycles=%u max_us=%u count=%u\n",
                   MY_ZONE == ZONE_N2 ? "N2" : "N3", k_uptime_get_32(), lab3_timing_name(id),
                   cycles, k_cyc_to_us_ceil32(cycles), count);
        }
    }
}
K_THREAD_DEFINE(diag_tid, 1536, diagnostics_thread, NULL, NULL, NULL, 10, 0, 0);

static int setup_can(unsigned bus) {
    const struct device *dev = can_dev[bus];
    if (!device_is_ready(dev)) {
        lab5_console_print("CAN %c not ready\n", 'A' + bus);
        return -ENODEV;
    }
    can_set_state_change_callback(dev, can_state_callback, (void *)(uintptr_t)bus);
    int rc = can_start(dev);
    if (rc && rc != -EALREADY) {
        lab5_console_print("can_start %c failed: %d\n", 'A' + bus, rc);
        return rc;
    }
    for (unsigned i = 0; i < 1; ++i) {
        /* One software filter accepts the legacy catalog and Lab 5 extension. */
        struct can_filter filter = {.id = 0, .mask = 0};
        rc = can_add_rx_filter(dev, can_rx_callback, (void *)(uintptr_t)bus, &filter);
        if (rc < 0) {
            lab5_console_print("CAN %c filter failed: %d\n", 'A' + bus, rc);
            return rc;
        }
    }
    return 0;
}

static int setup_button(void) {
    if (!gpio_is_ready_dt(&test_button))
        return -ENODEV;
    int rc = gpio_pin_configure_dt(&test_button, GPIO_INPUT);
    if (rc)
        return rc;
    gpio_init_callback(&button_callback, button_isr, BIT(test_button.pin));
    rc = gpio_add_callback(test_button.port, &button_callback);
    return rc ? rc : gpio_pin_interrupt_configure_dt(&test_button, GPIO_INT_EDGE_BOTH);
}

static int setup_watchdog(void) {
    if (!device_is_ready(watchdog_dev))
        return -ENODEV;
    struct wdt_timeout_cfg cfg = {.window = {.min = 0, .max = 1000}, .flags = WDT_FLAG_RESET_SOC};
    watchdog_channel = wdt_install_timeout(watchdog_dev, &cfg);
    if (watchdog_channel < 0)
        return watchdog_channel;
    return wdt_setup(watchdog_dev, 0);
}

#if TEAM4_PCB
/* Two flashes for front, three for rear, including when CAN is unavailable.
 * This LED identifies the executing image independently of network health. */
static void pcb_status_thread(void *a, void *b, void *c) {
    ARG_UNUSED(a);
    ARG_UNUSED(b);
    ARG_UNUSED(c);
    const struct gpio_dt_spec status = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);
    if (!gpio_is_ready_dt(&status) || gpio_pin_configure_dt(&status, GPIO_OUTPUT_INACTIVE))
        return;
    while (true) {
        for (unsigned i = 0; i < MY_ZONE; i++) {
            gpio_pin_set_dt(&status, 1);
            k_sleep(K_MSEC(120));
            gpio_pin_set_dt(&status, 0);
            k_sleep(K_MSEC(160));
        }
        k_sleep(K_MSEC(900));
    }
}
K_THREAD_DEFINE(pcb_status_tid, 768, pcb_status_thread, NULL, NULL, NULL, 10, 0, 0);

static int setup_pcb_actuators(void) {
    if (!pwm_is_ready_dt(&actuator_pwm))
        return -ENODEV;
    int rc = pwm_set_dt(&actuator_pwm, ACTUATOR_PERIOD, 0);
#if PCB_REAR
    /* Pull-downs hold both bridges off on reset. Until a fresh battery permit
     * is available, no thread drives either enable or direction after setup. */
    if (rc)
        return rc;
    if (!pwm_is_ready_dt(&right_enable))
        return -ENODEV;
    rc = pwm_set_dt(&right_enable, ACTUATOR_PERIOD, 0);
    if (rc)
        return rc;
    for (unsigned i = 0; i < ARRAY_SIZE(motor_directions); ++i) {
        if (!gpio_is_ready_dt(&motor_directions[i]))
            return -ENODEV;
        rc = gpio_pin_configure_dt(&motor_directions[i], GPIO_OUTPUT_INACTIVE);
        if (rc)
            return rc;
    }
#endif
    return rc;
}
#endif

int main(void) {
    uint32_t reset_cause = 0;
    if (hwinfo_get_reset_cause(&reset_cause) == 0) {
        lab5_console_print("%s RESET cause=0x%x watchdog=%u\n", APP_NAME, reset_cause,
               !!(reset_cause & RESET_WATCHDOG));
        (void)hwinfo_clear_reset_cause();
    }
    zone_monitor_init(&monitor, MY_ZONE, k_uptime_get_32());
    int rc = lab3_trace_init();
    if (rc) {
        lab5_console_print("Test-point GPIO setup failed: %d\n", rc);
        return rc;
    }
    lab3_trace_set(TP_ERR, 1); /* power-up in error */
#if TEAM4_PCB
    rc = setup_pcb_actuators();
    if (rc) {
        lab5_console_print("PCB actuator GPIO/PWM setup failed: %d\n", rc);
        return rc;
    }
#ifdef CONFIG_LAB6_PCB_STEERING
    lab5_console_print("%s Team 4 PCB: servo enabled on fresh healthy controls\n", APP_NAME);
#else
    lab5_console_print("%s Team 4 PCB commissioning: actuator outputs inactive\n", APP_NAME);
#endif
#else
    if (!pwm_is_ready_dt(&actuator_pwm)) {
        lab5_console_print("PWM not ready\n");
        return -ENODEV;
    }
#if defined(CONFIG_LAB3_ZONE_N3)
    (void)pwm_set_dt(&actuator_pwm, ACTUATOR_PERIOD, ACTUATOR_PERIOD); /* braked */
#else
    (void)pwm_set_dt(&actuator_pwm, ACTUATOR_PERIOD, 0); /* servo off */
#endif
#endif
    rc = setup_button();
    if (rc) {
        lab5_console_print("Test button setup failed: %d\n", rc);
        return rc;
    }
    for (unsigned bus = 0; bus < 2; ++bus) {
        rc = setup_can(bus);
        if (rc)
            return rc;
    }
    rc = lab5_runtime_init(MY_ZONE, lab5_send);
    if (rc) {
        lab5_console_print("Lab 5 storage/config init failed: %d\n", rc);
        return rc;
    }
    rc = setup_watchdog();
    if (rc) {
        lab5_console_print("IWDG setup failed: %d\n", rc);
        return rc;
    }
    lab5_console_print("%s Lab 5 online: CAN A/B 500 kbit/s, relay=%d, swap_ab=%d, SPI request %u Hz\n",
           APP_NAME, IS_ENABLED(CONFIG_LAB3_RELAY), IS_ENABLED(CONFIG_LAB3_SWAP_CAN_AB),
           (unsigned)DT_PROP(DT_NODELABEL(can_a), spi_max_frequency));
    lab3_probe_ready();
    k_event_post(&app_ready, BIT(0));
    lab5_ready();
    return 0;
}
