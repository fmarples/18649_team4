#include "lab5_runtime.h"
#include "agent.h"
#include "lab5.h"
#include "lab5_config.h"
#include "store.h"
#include <string.h>
#include <time.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <zephyr/shell/shell_uart.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/printk.h>

static struct l5_raft raft;
static struct l5_store store;
static struct l5_clock net_clock;
static struct l5_wire wire;
static struct l5_agent agent;
static const struct flash_area *area;
static void (*send_frame)(unsigned, const struct can_frame *);
K_MUTEX_DEFINE(raft_lock);
/* Copy of the clock and hazard rate for the blink thread. Protocol work holds
 * raft_lock for milliseconds (measured: lamp edges up to 2.2 ms late while the
 * blink thread waited for it), so the lamps read this copy under a spinlock
 * held only for the copy. Refreshed by publish_blink() with raft_lock held. */
static struct k_spinlock blink_snap_lock;
static struct l5_clock blink_clock;
static unsigned blink_hazard_hz = 2;
#define PCB_BATTERY (DT_NODE_HAS_PROP(DT_PATH(zephyr_user), team4_pcb_front) || \
                     DT_NODE_HAS_PROP(DT_PATH(zephyr_user), team4_pcb_rear))
#if PCB_BATTERY
static uint64_t battery_sync_until_ms;
#endif
void lab5_console_print(const char *format, ...) {
    va_list args;
    va_start(args, format);
    /* Use the shell's UART writer for both diagnostics and command output.
     * A separate printk mutex cannot serialize against shell echo/prompt TX.
     * Only startup messages use printk before the shell becomes active. */
    const struct shell *sh = shell_backend_uart_get_ptr();
    if (shell_ready(sh))
        shell_vfprintf(sh, SHELL_NORMAL, format, args);
    else
        vprintk(format, args);
    va_end(args);
}
K_SEM_DEFINE(ready, 0, 1);
K_MSGQ_DEFINE(applied_queue, 8, 128, 4);
struct pps_row {
    uint64_t global, raw;
    int64_t rate_ppb, correction, phase_err;
    uint8_t node;
};
K_MSGQ_DEFINE(pps_queue, sizeof(struct pps_row), 4, 8);
struct debug_row {
    uint16_t term, index, commit;
    uint8_t type, src, dst, role, leader, failed;
};
K_MSGQ_DEFINE(debug_queue, sizeof(struct debug_row), 64, 4);
struct health_row {
    uint64_t raw;
    uint32_t age[3];
    unsigned reasons, node;
};
K_MSGQ_DEFINE(health_queue, sizeof(struct health_row), 16, 8);
struct log_row {
    uint16_t index, term;
    uint8_t event, replay, pad[2];
};
static uint32_t log_drops;
static const struct gpio_dt_spec pps = GPIO_DT_SPEC_GET_OR(DT_PATH(zephyr_user), pps_gpios, {0});
static const struct gpio_dt_spec leader_pin = GPIO_DT_SPEC_GET_OR(DT_PATH(zephyr_user), leader_gpios, {0});
static const struct gpio_dt_spec sync_pin = GPIO_DT_SPEC_GET_OR(DT_PATH(zephyr_user), sync_gpios, {0});
static const struct gpio_dt_spec ref_pin = GPIO_DT_SPEC_GET_OR(DT_PATH(zephyr_user), ref_rx_gpios, {0});
uint64_t lab5_raw_us(void) { return k_cyc_to_us_floor64(k_cycle_get_64()); }
static bool flash_read_cb(void *ctx, uint32_t off, void *p, size_t n) {
    ARG_UNUSED(ctx);
    return flash_area_read(area, off, p, n) == 0;
}
static bool flash_write_cb(void *ctx, uint32_t off, const void *p, size_t n) {
    ARG_UNUSED(ctx);
    return flash_area_write(area, off, p, n) == 0;
}
static bool flash_erase_cb(void *ctx, unsigned bank) {
    ARG_UNUSED(ctx);
    return flash_area_erase(area, bank * L5_BANK_SIZE, L5_BANK_SIZE) == 0;
}
static bool read_entry(void *ctx, uint16_t i, struct l5_entry *e) {
    ARG_UNUSED(ctx);
    return l5_store_read(&store, i, e);
}
static bool append_entry(void *ctx, struct l5_entry e) {
    ARG_UNUSED(ctx);
    return l5_store_append(&store, e);
}
static bool truncate_entries(void *ctx, uint16_t i) {
    ARG_UNUSED(ctx);
    return l5_store_truncate(&store, i);
}
static bool hard_state(void *ctx, uint16_t t, uint8_t v) {
    ARG_UNUSED(ctx);
    return l5_store_hardstate(&store, t, v);
}
static void send_packet(void *ctx, unsigned bus, const struct l5_packet *p) {
    ARG_UNUSED(ctx);
    struct can_frame f = {.id = p->id, .dlc = 8};
    memcpy(f.data, p->data, 8);
    if (p->id == 0x80U + raft.id) {
        /* A durable operation in this tick may have delayed REF creation.
         * Stamp our own reference at enqueue time; preserve relayed origins. */
        uint32_t stamp = (uint32_t)l5_global(&net_clock, lab5_raw_us());
        for (unsigned i = 0; i < 4; i++)
            f.data[3 + i] = (uint8_t)(stamp >> (8 * i));
        f.data[7] = l5_crc(f.data, 7);
    }
    if (send_frame)
        send_frame(bus, &f);
}
static void send_rpc(void *ctx, const struct l5_rpc *m) {
    ARG_UNUSED(ctx);
    l5_agent_rpc(&agent, m);
    if (L5_CFG_DEBUG) {
        struct debug_row row = {m->term, m->index,  m->commit,   m->type,    m->src,
                                m->dst,  raft.role, raft.leader, raft.failed};
        if (k_msgq_put(&debug_queue, &row, K_NO_WAIT))
            log_drops++;
    }
}
static void on_apply(void *ctx, uint16_t i, struct l5_entry e, bool replay) {
    ARG_UNUSED(ctx);
    struct log_row row = {.index = i, .term = e.term, .event = e.event, .replay = replay};
    if (k_msgq_put(&applied_queue, &row, K_NO_WAIT))
        log_drops++;
}
int lab5_runtime_init(unsigned id, void (*send)(unsigned, const struct can_frame *)) {
    send_frame = send;
    int rc = flash_area_open(FIXED_PARTITION_ID(lab5_storage), &area);
    if (rc)
        return rc;
    if (area->fa_size != L5_STORE_SIZE)
        return -EINVAL;
    struct l5_flash_io flash = {NULL, flash_read_cb, flash_write_cb, flash_erase_cb};
    if (!l5_store_open(&store, flash))
        return -EIO;
    /* Sector erases stall this single-bank MCU. Reclaim obsolete entries and
     * full journals only before tasks/watchdog start; runtime store updates
     * program fresh words and preserve the same logical entries/term/vote. */
    uint32_t generation = store.generation;
    if (!l5_store_prepare_boot(&store))
        return -EIO;
    if (store.generation != generation)
        lab5_console_print("STORE boot_compaction preserved term=%u vote=%u entries=%u\n",
               store.term, store.vote, store.length);
    const struct gpio_dt_spec *pins[] = {&pps, &leader_pin, &sync_pin, &ref_pin};
    for (unsigned i = 0; i < ARRAY_SIZE(pins); i++) {
        if (!pins[i]->port)
            continue; /* This PCB has no pad for the corresponding timing signal. */
        if (!gpio_is_ready_dt(pins[i]))
            return -ENODEV;
        rc = gpio_pin_configure_dt(pins[i], GPIO_OUTPUT_INACTIVE);
        if (rc)
            return rc;
    }
    l5_clock_init(&net_clock, lab5_raw_us());
    l5_agent_init(&agent, &raft, &net_clock, &wire, NULL, send_packet, L5_CFG_CAN_DELAY_US);
    blink_clock = net_clock;
    struct l5_config cfg = {L5_CFG_HEARTBEAT_MS, L5_CFG_APPEND_MS, L5_CFG_MISSED_HEARTBEATS,
                            L5_CFG_JITTER_MS,    L5_CFG_CAPACITY,  L5_CFG_DEFAULT_LEADER,
                            L5_CFG_SEED,         L5_CFG_DEBUG};
    struct l5_io io = {NULL,       read_entry, append_entry, truncate_entries,
                       hard_state, send_rpc,   on_apply};
    return l5_init(&raft, id, cfg, io, store.term, store.vote, store.length, lab5_raw_us() / 1000)
               ? 0
               : -EIO;
}
void lab5_ready(void) { k_sem_give(&ready); }
/* The PPS pin, driven from the lamp-edge thread so the pulse lands on the
 * whole second; this file's protocol thread only logs the PPS row. */
void lab5_pps_set(bool on) {
    if (pps.port)
        gpio_pin_set_dt(&pps, on);
}
static void publish_blink(void) {
    uint64_t raw = lab5_raw_us();
    unsigned hz = l5_agent_hazard_hz(&agent, raw);
#if PCB_BATTERY
    /* Each follower must be within half the 1 ms inter-node skew budget. */
    bool leader = raft.role == L5_LEADER;
    bool aligned = leader || (net_clock.have_pair && net_clock.last_error >= -500 &&
                              net_clock.last_error <= 500);
    bool qualified = net_clock.synced && net_clock.term == raft.term &&
                     net_clock.leader == raft.leader && aligned && l5_agent_synced(&agent, raw);
    /* Followers expire from the most recent REF; expire a stalled publisher too. */
    uint64_t until_ms = qualified ? (leader ? raw / 1000U : agent.last_ref) + 60U : 0;
#endif
    k_spinlock_key_t key = k_spin_lock(&blink_snap_lock);
    blink_clock = net_clock;
    blink_hazard_hz = hz;
#if PCB_BATTERY
    battery_sync_until_ms = until_ms;
#endif
    k_spin_unlock(&blink_snap_lock, key);
}
/* Global time for lamp phase, plus the current hazard rate, without raft_lock.
 * The caller keeps its own monotonic guard; see blink_thread. */
uint64_t lab5_blink_time(unsigned *hazard_hz) {
    k_spinlock_key_t key = k_spin_lock(&blink_snap_lock);
    struct l5_clock c = blink_clock;
    *hazard_hz = blink_hazard_hz;
    k_spin_unlock(&blink_snap_lock, key);
    return l5_global(&c, lab5_raw_us());
}
void lab5_pause(bool paused) {
    k_mutex_lock(&raft_lock, K_FOREVER);
    agent.paused = paused;
    k_mutex_unlock(&raft_lock);
}
bool lab5_runtime_receive(unsigned bus, const struct can_frame *f, uint64_t raw) {
    if (f->flags & (CAN_FRAME_IDE | CAN_FRAME_RTR) || f->dlc != 8)
        return false;
    struct l5_packet p = {.id = (uint16_t)f->id};
    memcpy(p.data, f->data, 8);
    k_mutex_lock(&raft_lock, K_FOREVER);
    uint32_t samples = net_clock.samples;
    uint64_t processed = lab5_raw_us();
    uint32_t delay = agent.delay_us;
    agent.delay_us += (uint32_t)(processed - raw);
    bool used = l5_agent_receive(&agent, bus, &p, processed);
    agent.delay_us = delay;
    if (net_clock.samples != samples) {
        if (ref_pin.port)
            gpio_pin_toggle_dt(&ref_pin);
        uint64_t global = l5_global(&net_clock, lab5_raw_us());
        struct timespec t = {.tv_sec = (time_t)(global / 1000000),
                             .tv_nsec = (long)(global % 1000000) * 1000};
        (void)clock_settime(CLOCK_REALTIME, &t); /* uptime/cycle clock is unchanged */
        publish_blink(); /* the clock moved; other changes reach the lamps via protocol_thread */
    }
    k_mutex_unlock(&raft_lock);
    return used;
}
uint64_t lab5_global_us(void) {
    k_mutex_lock(&raft_lock, K_FOREVER);
    uint64_t t = l5_global(&net_clock, lab5_raw_us());
    k_mutex_unlock(&raft_lock);
    return t;
}
uint64_t global_gettime(void) { return lab5_global_us(); }
#if PCB_BATTERY
/* The motor deadline cannot wait behind flash I/O. Read the protocol snapshot
 * that already drives the lamp phase. Pair uptime and raw time in that copy. */
bool lab5_battery_clock(uint32_t *global_ms, uint16_t *term, int64_t *local_ms) {
    k_spinlock_key_t key = k_spin_lock(&blink_snap_lock);
    struct l5_clock clock = blink_clock;
    uint64_t until_ms = battery_sync_until_ms;
    uint64_t raw = lab5_raw_us();
    *local_ms = k_uptime_get();
    k_spin_unlock(&blink_snap_lock, key);
    *term = clock.term;
    *global_ms = (uint32_t)(l5_global(&clock, raw) / 1000U);
    return raw / 1000U < until_ms;
}
#endif

bool lab5_error(void) {
    k_mutex_lock(&raft_lock, K_FOREVER);
    bool e = l5_agent_error(&agent, lab5_raw_us());
    k_mutex_unlock(&raft_lock);
    return e;
}
unsigned lab5_hazard_hz(void) {
    k_mutex_lock(&raft_lock, K_FOREVER);
    unsigned hz = l5_agent_hazard_hz(&agent, lab5_raw_us());
    k_mutex_unlock(&raft_lock);
    return hz;
}
static void protocol_thread(void *a, void *b, void *c) {
    ARG_UNUSED(a);
    ARG_UNUSED(b);
    ARG_UNUSED(c);
    k_sem_take(&ready, K_FOREVER);
    uint64_t last_second = 0;
    uint16_t previous_term = 0;
    uint8_t previous_role = 255;
    unsigned previous_health = UINT32_MAX;
    while (true) {
        k_mutex_lock(&raft_lock, K_FOREVER);
        /* Reception can move the clock anchor while this task waits. Read raw
         * only after acquiring ownership, then refresh after durable writes. */
        uint64_t raw = lab5_raw_us();
        agent.upstream_ok = true;
        l5_agent_tick(&agent, raw);
        raw = lab5_raw_us();
        unsigned reasons = l5_agent_error_reason(&agent, raw);
        if (reasons != previous_health) {
            struct health_row h = {.raw = raw, .reasons = reasons, .node = raft.id};
            for (unsigned n = 1; n <= 3; n++)
                h.age[n - 1] = l5_agent_report_age(&agent, n, raw);
            if (k_msgq_put(&health_queue, &h, K_NO_WAIT))
                log_drops++;
            previous_health = reasons;
        }
        uint64_t global = l5_global(&net_clock, raw);
        if (leader_pin.port)
            gpio_pin_set_dt(&leader_pin, raft.role == L5_LEADER && !agent.paused && !raft.failed);
        if (sync_pin.port)
            gpio_pin_set_dt(&sync_pin, l5_agent_synced(&agent, raw));
        if (global / 1000000 != last_second) {
            last_second = global / 1000000;
            struct pps_row row = {
                .global = global,
                .raw = raw,
                .rate_ppb = (int64_t)((net_clock.rate - 1.0) * 1e9),
                .correction = (int64_t)((raw - net_clock.local_anchor) * (net_clock.rate - 1.0)),
                .phase_err = net_clock.last_error,
                .node = raft.id};
            if (k_msgq_put(&pps_queue, &row, K_NO_WAIT))
                log_drops++;
        }
        if (raft.term != previous_term || raft.role != previous_role) {
            struct debug_row row = {raft.term, raft.length, raft.commit, 0,          raft.id,
                                    0,         raft.role,   raft.leader, raft.failed};
            if (k_msgq_put(&debug_queue, &row, K_NO_WAIT))
                log_drops++;
            previous_term = raft.term;
            previous_role = raft.role;
        }
        publish_blink();
        k_mutex_unlock(&raft_lock);
        k_sleep(K_USEC(200));
    }
}
K_THREAD_DEFINE(protocol_tid, 3072, protocol_thread, NULL, NULL, NULL, 2, 0, 0);
static void log_thread(void *a, void *b, void *c) {
    ARG_UNUSED(a);
    ARG_UNUSED(b);
    ARG_UNUSED(c);
    struct log_row row;
    while (true) {
        if (!k_msgq_get(&applied_queue, &row, K_MSEC(10)))
            lab5_console_print("COMMIT index=%u term=%u event=%s replayed=%u\n", row.index, row.term,
                   l5_event_name(row.event), row.replay);
        struct pps_row p;
        while (!k_msgq_get(&pps_queue, &p, K_NO_WAIT))
            lab5_console_print("PPS node=%u global_us=%llu local_us=%llu rate_ppb=%lld correction_us=%lld "
                   "phase_err_us=%lld\n",
                   p.node, (unsigned long long)p.global, (unsigned long long)p.raw,
                   (long long)p.rate_ppb, (long long)p.correction, (long long)p.phase_err);
        struct debug_row d;
        struct health_row h;
        for (unsigned i = 0; i < 4 && !k_msgq_get(&health_queue, &h, K_NO_WAIT); i++)
            lab5_console_print("HEALTH node=%u local_us=%llu reasons=0x%x "
                               "report_age_ms=%u,%u,%u log_drops=%u\n",
                               h.node, (unsigned long long)h.raw, h.reasons,
                               h.age[0], h.age[1], h.age[2], log_drops);
        /* A debug burst must not postpone committed entries indefinitely. */
        for (unsigned i = 0; i < 8 && !k_msgq_get(&debug_queue, &d, K_NO_WAIT); i++)
            lab5_console_print("RAFT type=%u src=%u dst=%u term=%u index=%u commit=%u role=%u leader=%u "
                   "failed=%u log_drops=%u\n",
                   d.type, d.src, d.dst, d.term, d.index, d.commit, d.role, d.leader, d.failed,
                   log_drops);
    }
}
K_THREAD_DEFINE(log_tid, 1024, log_thread, NULL, NULL, NULL, 11, 0, 0);
/* Part 6.3: periodically sample global_gettime() and report the drift error
 * currently being corrected. Runs below the protocol and log threads. It does
 * not wait on `ready` (a binary semaphore owned by protocol_thread); the start
 * delay and the synced check cover startup instead. */
static void drift_thread(void *a, void *b, void *c) {
    ARG_UNUSED(a);
    ARG_UNUSED(b);
    ARG_UNUSED(c);
    while (true) {
        k_sleep(K_MSEC(1000));
        uint64_t global = global_gettime(); /* takes raft_lock itself */
        k_mutex_lock(&raft_lock, K_FOREVER);
        bool synced = net_clock.synced;
        uint64_t raw = lab5_raw_us();
        int64_t phase_err = net_clock.last_error;
        int64_t rate_ppb = (int64_t)((net_clock.rate - 1.0) * 1e9);
        int64_t correction = (int64_t)((raw - net_clock.local_anchor) * (net_clock.rate - 1.0));
        uint32_t samples = net_clock.samples;
        uint8_t node = raft.id;
        k_mutex_unlock(&raft_lock);
        if (!synced)
            continue;
        lab5_console_print("DRIFT node=%u global_us=%llu phase_err_us=%lld rate_ppb=%lld "
                           "correction_us=%lld samples=%u\n",
                           node, (unsigned long long)global, (long long)phase_err,
                           (long long)rate_ppb, (long long)correction, samples);
    }
}
K_THREAD_DEFINE(drift_tid, 1536, drift_thread, NULL, NULL, NULL, 12, 0, 1000);
static int network_cmd(const struct shell *sh, size_t argc, char **argv) {
    ARG_UNUSED(sh);
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);
    k_mutex_lock(&raft_lock, K_FOREVER);
    uint8_t node = raft.id, leader = raft.leader;
    uint16_t term = raft.term, commit = raft.commit;
    struct l5_graph graph = raft.graph;
    k_mutex_unlock(&raft_lock);
    lab5_console_print(
                "NETWORK node=%u term=%u leader=%u commit=%u nodes=0x%x links=0x%x cockpit_ok=%u\n",
                node, term, leader, commit, graph.nodes, graph.links, graph.cockpit_ok);
    return 0;
}
static int log_cmd(const struct shell *sh, size_t argc, char **argv) {
    ARG_UNUSED(sh);
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);
    k_mutex_lock(&raft_lock, K_FOREVER);
    uint16_t end = raft.commit;
    uint8_t node = raft.id;
    k_mutex_unlock(&raft_lock);
    lab5_console_print("LOG_BEGIN node=%u through_index=%u\n", node, end);
    /* Committed entries are immutable. Snapshot the end once and copy each
     * entry under the lock, but never hold it across slow UART output. This
     * also permits a storage-bank switch between reads without racing one. */
    for (uint16_t i = 1; i <= end; i++) {
        struct l5_entry e;
        k_mutex_lock(&raft_lock, K_FOREVER);
        bool ok = l5_store_read(&store, i, &e);
        k_mutex_unlock(&raft_lock);
        if (!ok) {
            lab5_console_print("LOG_ERROR node=%u index=%u through_index=%u\n", node, i, end);
            return -EIO;
        }
        lab5_console_print("LOG index=%u term=%u event=%s\n", i, e.term, l5_event_name(e.event));
    }
    lab5_console_print("LOG_END node=%u through_index=%u entries=%u\n", node, end, end);
    return 0;
}
static int event_cmd(const struct shell *sh, size_t argc, char **argv) {
    ARG_UNUSED(sh);
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);
    k_mutex_lock(&raft_lock, K_FOREVER);
    bool queued = l5_user_event(&raft);
    k_mutex_unlock(&raft_lock);
    lab5_console_print("EVENT %s\n",
                queued ? "queued; wait for COMMIT"
                       : "not queued: no leader, catching up, or storage full");
    return queued ? 0 : -EAGAIN;
}
SHELL_STATIC_SUBCMD_SET_CREATE(
    lab5_sub, SHELL_CMD(network, NULL, "Committed getNetwork snapshot", network_cmd),
    SHELL_CMD(log, NULL, "Dump committed log (use while idle)", log_cmd),
    SHELL_CMD(event, NULL, "Queue one replicated EVENT from this node", event_cmd),
    SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(lab5, &lab5_sub, "Lab 5 consensus diagnostics", NULL);
