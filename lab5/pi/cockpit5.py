#!/usr/bin/env python3
"""Lab 5 cockpit: existing vehicle protocol plus the shared C Raft/time agent.

This is a live SocketCAN application. Running it claims CAN/GPIO and can send
vehicle commands. Host tests use fake buses; no deploy/flash is performed here.
"""

from __future__ import annotations
import argparse
import dataclasses
import json
import os
from pathlib import Path
import queue
import signal
import socket
import struct
import sys
import threading
import time

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "lab5/host"))
sys.path.insert(0, str(ROOT / "lab5"))
import can
from vehicle import can_protocol as p
from vehicle.cockpit import Cockpit, EventLog, run, _BusListener, MIN_INTERVAL_S
from vehicle.pi_gpio import NoGpio, PiGpio, PINS
from vehicle.zone_state import UDP_FAIL_S
from native import Agent
from generate_config import load
from ledger import Ledger, Console
from can_outbox import CanOutbox

PPS, LEADER, SYNC, REF_RX = 16, 20, 21, 26
NEW_PINS = (PPS, LEADER, SYNC, REF_RX)
PCB_SELFTEST = 16  # J70 pin 36, SW70 to ground with external pull-up R700
YIELD = getattr(os, "sched_yield", lambda: None)
# A restarted Pi replays its whole history and competes with boot work; ticks
# then overrun the peers' 66 ms liveness window and NODE_1 flaps into the log.
# It therefore announces itself only once it has caught up and has gone
# ANNOUNCE_STEADY_S without two ticks more than ANNOUNCE_LATE_S apart (two
# 20 ms report periods, which still fits the 66 ms window).
ANNOUNCE_STEADY_S = 1.0
ANNOUNCE_LATE_S = 0.040
# If the peers drop this node while it is announced (a committed NODE_1_DOWN),
# it goes quiet and qualifies again, doubling the steady time for each drop
# within ANNOUNCE_CALM_S of the last announcement, up to ANNOUNCE_MAX_S. Each
# down/up cycle writes six entries whose traffic delayed this node's REPORTs
# further; on November 18 that loop ran at 20 entries per second until stopped.
ANNOUNCE_CALM_S = 30.0
ANNOUNCE_MAX_S = 30.0
NODE_1_DOWN = 4  # l5_node_event(1, false)
# No announcement before this much system uptime: the service starts about 11 s
# into a boot that systemd reports finished at 20.6 s, and an announcement at
# 11.8 s was dropped 0.5 s later (November 18, empty log, so no replay delay).
BOOT_SETTLE_S = 25.0


# Send-only CAN socket for REF. The interface's default pfifo_fast queue sends
# priority 6 ahead of ordinary frames, so a REF stamped just before send() is
# not held behind a burst already queued in the kernel.
def presence(can_id):
    """This node's HELLO, or one of its broadcast RPC frames (REPORT, and votes)."""
    return can_id == 0x111 or 0x410 <= can_id <= 0x413


def priority_socket(channel):
    sock = socket.socket(socket.AF_CAN, socket.SOCK_RAW, socket.CAN_RAW)
    sock.setsockopt(socket.SOL_CAN_RAW, socket.CAN_RAW_FILTER, b"")  # receive nothing
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_PRIORITY, 6)
    sock.setblocking(False)
    sock.bind((channel,))
    return sock


class Lab5NoGpio(NoGpio):
    profile = "off"

    def __init__(self):
        super().__init__()
        self.levels.update(dict.fromkeys(NEW_PINS, False))

    def consensus(self, leader, synced, pps):
        self._set(LEADER, leader)
        self._set(SYNC, synced)
        self._set(PPS, pps)

    def ref_rx(self):
        self._set(REF_RX, not self.levels[REF_RX])

    def poll_test_press(self, now):
        return False


class Lab5PiGpio(Lab5NoGpio):
    def __init__(self, chip="/dev/gpiochip0", profile="bench"):
        Lab5NoGpio.__init__(self)
        import gpiod
        from gpiod.line import Direction, Value

        self.profile = profile
        self._outputs = PINS + ((LEADER, SYNC, REF_RX) if profile == "pcb" else NEW_PINS)
        config = {
            self._outputs: gpiod.LineSettings(direction=Direction.OUTPUT, output_value=Value.INACTIVE)
        }
        if profile == "pcb":
            config[PCB_SELFTEST] = gpiod.LineSettings(direction=Direction.INPUT, active_low=True)
            self._next_poll = 0
            self._button_down = None
        self._value = Value
        self._request = gpiod.request_lines(chip, consumer="lab5-cockpit", config=config)

    def _write(self, pin, active):
        if pin in self._outputs:
            PiGpio._write(self, pin, active)

    def poll_test_press(self, now):
        if self.profile != "pcb" or now < self._next_poll:
            return False
        self._next_poll = now + 0.005
        down = self._request.get_value(PCB_SELFTEST) == self._value.ACTIVE
        pressed = self._button_down is False and down  # a held button at boot is not a press
        self._button_down = down
        return pressed

    def close(self):
        try:
            self._request.set_values({pin: self._value.INACTIVE for pin in self._outputs})
        finally:
            self._request.release()


class Cockpit5(Cockpit):
    def __init__(
        self,
        buses,
        gpio,
        log,
        now,
        store=None,
        config=None,
        ledger=None,
        console=None,
        uplink=None,
        offsets=None,
    ):
        super().__init__(buses, gpio, log, now)
        self.config = config or load()
        c = self.config
        self.agent = Agent(
            1,
            leader=1 if c["default_leader"] == "cockpit" else 0,
            seed=c["seed"],
            path=store,
            delay_us=c["pi_can_delay_us"],
        )
        self.epoch = now
        self.rx = queue.Queue(maxsize=4096)
        self.last_second = 0
        self.pps_until = 0
        self.agent_health = {"error": 1, "hazard_hz": 2, "synced": 0}
        self._last_raft = None
        self._last_ref = None
        self.applied_events = []
        self.ledger, self.console = ledger, console
        self.pending_event = False
        self.uplink, self.offsets = uplink, offsets or {}
        self.protocol_tx = [CanOutbox(ref_send_us=c["pi_ref_send_us"]) for _ in range(2)]
        self.ref_tx = None  # main() sets one priority_socket per bus
        self.announced = False
        self._last_tick = self._steady_from = self._announced_at = now
        self._steady_need = ANNOUNCE_STEADY_S
        self.announce_not_before = 0.0  # main() sets BOOT_SETTLE_S; `now` is uptime there
        self._was_silenced, self._unsilenced_at = False, now - ANNOUNCE_STEADY_S
        self._replaying = False

    def raw_us(self, now):
        return max(0, round((now - self.epoch) * 1_000_000))

    def on_frame(self, msg, bus, now):
        # Notifier threads only timestamp/enqueue; one main-loop owner runs C.
        # A notifier can wait milliseconds for the interpreter while the main
        # loop works, so date the frame from SocketCAN's own receive stamp.
        # A fake bus has none; then keep the delivery time.
        if not msg.is_rx and (0x81 <= msg.arbitration_id <= 0x83 or presence(msg.arbitration_id)):
            return  # our own frame, looped back from the priority socket
        age = time.time() - msg.timestamp
        if 0 <= age < 0.1:
            now = time.monotonic() - age
        try:
            self.rx.put_nowait((msg, bus, now))
        except queue.Full:
            self.counters["lab5_rx_dropped"] += 1

    def on_udp(self, data, now):
        previous = self.last_udp
        accepted = super().on_udp(data, now)
        if accepted and previous is not None and now - previous[1] >= 0.060:
            self.log.write("UDP_GAP", json.dumps({
                "gap_ms": round(1000 * (now - previous[1]), 3),
                "counter_advance": (self.last_udp[0] - previous[0]) & 0xffffffff,
                "previous_receive_mono_s": previous[1],
                "receive_mono_s": now,
            }))
        return accepted

    def _write_one(self, index, frame_id, payload):
        try:
            self._send_now(index, frame_id, payload)
        except (can.CanError, OSError) as e:
            self.counters[f"tx_error_{index}"] += 1
            self.log.write("TX_ERROR", f"0x{frame_id:03x} bus={index} {e}")

    def _send_now(self, index, frame_id, payload):
        self.gpio.can_tx(index)
        self.buses[index].send(
            can.Message(arbitration_id=frame_id, is_extended_id=False, data=payload),
            timeout=0,
        )

    def _send_protocol_now(self, bus, can_id, data):
        if self.ref_tx and (0x81 <= can_id <= 0x83 or presence(can_id)):
            # The kernel sends this socket's frames ahead of the ten-frame
            # ordinary queue. REF needs that for timing; HELLO and REPORT need
            # it because a burst of APPEND replies otherwise holds them past
            # the peers' 66 ms liveness window (seen at every announcement on
            # November 18, with ENOBUFS on the ordinary socket).
            self.gpio.can_tx(bus)
            self.ref_tx[bus].send(struct.pack("=IB3x8s", can_id, 8, data))
            if can_id <= 0x83:
                # Let the CAN driver's worker run now instead of after this tick.
                YIELD()
        else:
            self._send_now(bus, can_id, data)
        if self.config["debug"]:
            self.log.write("RAFT_TX", f"bus={bus} id={can_id:03x} data={data.hex()}")

    def _supervise(self, now):
        with self.lock:
            health = self.monitor.evaluate(now)
            error = bool(
                self.agent_health["error"]
                or self.monitor.latched
                or self.latest is None
            )
        health = dataclasses.replace(health, error=error)
        if error != self.error:
            self.log.write("STATE", "ERROR" if error else "OK")
            # Keep the existing STATE format for analyzers; record the snapshot
            # separately so an input timeout is distinguishable from other faults.
            self.log.write("STATE_CAUSE", json.dumps({
                "udp_age_ms": None if self.last_udp is None else
                    round(1000 * (now - self.last_udp[1]), 3),
                "latched": self.monitor.latched,
                "no_controls": self.latest is None,
                "agent_error": bool(self.agent_health["error"]),
                "agent_health": self.agent_health,
                "raft": self.agent.status,
                "can_rx_queued": self.rx.qsize(),
                "can_tx_queue": [q.status() for q in self.protocol_tx],
            }))
        self.error, self.health = error, health
        self.gpio.leds(*health.degraded, error)
        return health

    def _ready(self, now):
        """True once this node may announce itself: leading, or caught up and steady."""
        state = self.agent.status
        if state["role"] == 2:
            return True
        if now < self.announce_not_before:
            self._steady_from = now
            return False
        caught_up = (state["leader"] and state["commit"]
                     and state["applied"] == state["commit"] and not self._replaying
                     and not (self.ledger and self.ledger.queue.qsize()))
        if not caught_up or now - self._last_tick >= ANNOUNCE_LATE_S:
            self._steady_from = now
        return now - self._steady_from >= self._steady_need

    def tick(self, now):
        tick_started = time.monotonic()
        raw = self.raw_us(now)
        if self.gpio.poll_test_press(now):
            self._test_press(now)
        for _ in range(1024):
            try:
                msg, bus, received = self.rx.get_nowait()
            except queue.Empty:
                break
            if msg.is_extended_id or msg.is_remote_frame or msg.dlc != 8:
                continue
            data = bytes(msg.data)
            with self.lock:
                self.monitor.frame(bus, received)
            samples = self.agent.clock_samples
            handled = self.agent.receive_can(
                bus,
                msg.arbitration_id,
                data,
                raw,
                queue_us=max(0, raw - self.raw_us(received)),
            )
            if not handled:
                super().on_frame(msg, bus, received)
            if self.agent.clock_samples != samples:
                self.gpio.ref_rx()
        received_at = time.monotonic()
        udp_ok = self.last_udp is not None and now - self.last_udp[1] < UDP_FAIL_S
        if self._was_silenced and not self.hb_silenced:
            self._unsilenced_at = now
        self._was_silenced = self.hb_silenced
        if not self.announced and self._ready(now):
            self.announced = True
            self._announced_at = now
            self.log.write("ANNOUNCE", json.dumps(self.agent.status))
            if self.console:
                self.console.write("ANNOUNCE " + json.dumps(self.agent.status))
        self._last_tick = now
        self.agent.update(raw, udp_ok and not self.monitor.latched, self.hb_silenced,
                          not self.announced)
        if self.pending_event:
            self.pending_event = False
            if not self.agent.event():
                self.log.write(
                    "EVENT_REJECTED", "no leader, catching up, or storage full"
                )
        updated_at = time.monotonic()
        for bus, can_id, data in self.agent.outgoing():
            self.protocol_tx[bus].enqueue(can_id, data, tick_started, time.monotonic())
        sent_at = time.monotonic()
        # Replay can confirm thousands of old entries in one receive call.
        # Keep control work interleaved and leave notifications in the C queue
        # until the asynchronous ledger has room. Its sole consumer can only
        # increase this free-space budget while this producer submits rows.
        delivery_limit = 64
        if self.ledger and self.ledger.queue.maxsize > 0:
            delivery_limit = min(
                delivery_limit,
                max(0, self.ledger.queue.maxsize - self.ledger.queue.qsize()),
            )
        self._replaying = False
        for index, term, event, replayed in self.agent.applied(limit=delivery_limit):
            self._replaying = self._replaying or bool(replayed)
            # A drop that follows this node's own test-button silence is expected.
            if (event == NODE_1_DOWN and self.announced and not self.hb_silenced
                    and now - self._unsilenced_at >= ANNOUNCE_STEADY_S):
                calm = now - self._announced_at >= ANNOUNCE_CALM_S
                self._steady_need = (ANNOUNCE_STEADY_S if calm
                                     else min(2 * self._steady_need, ANNOUNCE_MAX_S))
                self.announced = False
                self._steady_from = now
                self.log.write("ANNOUNCE_HELD", f"dropped at index {index}; steady for "
                                                f"{self._steady_need:g} s before announcing")
            row = {
                "index": index,
                "term": term,
                "event": event,
                "replayed": bool(replayed),
                "global_us": self.agent.global_us(raw),
            }
            self.log.write("COMMIT", json.dumps(row))
            if self.ledger and not self.ledger.submit(row):
                self.monitor.latched = True
                self.log.write("LEDGER_ERROR", self.ledger.error or "queue full")
            self.applied_events.append(row)
            if len(self.applied_events) > 1000:
                self.applied_events.pop(0)
        self.agent_health = self.agent.health(raw)
        state = self.agent.status
        lead = state["role"] == 2 and not state["failed"] and not self.hb_silenced
        global_us = self.agent.global_us(raw)
        if global_us // 1_000_000 != self.last_second:
            self.last_second = global_us // 1_000_000
            self.pps_until = now + 0.001
            pps_line = (
                f"global_us={global_us} local_us={raw} rate={self.agent.rate:.9f} "
                f"correction_us={self.agent.correction(raw)} phase_err_us={self.agent.phase_error}"
            )
            self.log.write("PPS", pps_line)
            if self.console:
                self.console.write(f"PPS {pps_line}")
            if self.uplink:
                self.uplink.status(
                    dict(
                        wall_clock=time.time(),
                        global_us=global_us,
                        raft=self.agent.status,
                        time_master=self.agent.status["leader"],
                        held_events=self.agent_health["held_events"],
                        fl_rl_offset_us=self.offsets.get("fl_rl_offset_us"),
                    )
                )
        self.gpio.consensus(lead, self.agent_health["synced"], now < self.pps_until)
        changed = (state["term"], state["role"], state["leader"])
        if changed != self._last_raft:
            self.log.write("RAFT", json.dumps(state))
            if self.console:
                self.console.write("RAFT " + json.dumps(state))
            self._last_raft = changed
        super().tick(now)
        outputs_at = time.monotonic()
        # Local CTRL is sent immediately by the UDP path. Local heartbeat,
        # BLINK and fault work also gets its turn before protocol retries.
        # A blocked bus never prevents flushing the other one.
        for bus, outbox in enumerate(self.protocol_tx):
            outbox.flush(lambda ident, data: self._send_protocol_now(bus, ident, data),
                         time.monotonic)
        finished_at = time.monotonic()
        # Diagnostic trigger: one nominal wheel-update period. This is elapsed
        # wall time (including descheduling), not CPU execution time or WCET.
        if finished_at - tick_started >= 0.020:
            self.log.write("TICK_SLOW", json.dumps({
                "total_ms": round(1000 * (finished_at - tick_started), 3),
                "can_receive_ms": round(1000 * (received_at - tick_started), 3),
                "agent_update_ms": round(1000 * (updated_at - received_at), 3),
                "can_send_ms": round(1000 * (sent_at - updated_at + finished_at - outputs_at), 3),
                "apply_outputs_ms": round(1000 * (outputs_at - sent_at), 3),
                "can_rx_queued": self.rx.qsize(),
            }))

    def _blink(self, now):
        mode = self.blinker.mode
        raw = self.raw_us(now)
        t = self.agent.global_us(raw)
        half = (
            1_000_000 // (2 * self.agent_health["hazard_hz"]) if self.error else 500000
        )
        phase = int((t // half) % 2 == 0 and mode != p.BLINK_OFF)
        changed = (mode, phase) != (self.blink_mode, self.blink_phase)
        self.next_blink = now + max(0.0002, (half - t % half) / 1_000_000)
        if (
            changed or now - self.last_blink >= 0.5
        ) and now - self.last_blink >= MIN_INTERVAL_S:
            self.blink_mode, self.blink_phase = mode, phase
            self.last_blink = now
            self.send(p.BLINK, p.blink_body(mode, phase))

    def next_wake(self, now):
        return min(super().next_wake(now), now + 0.0002)

    def emit_status(self):
        # SSH/terminal backpressure must not block CAN, UDP or consensus work.
        if self.console is not None:
            self.console.write(self.status())

    def status(self):
        data = json.loads(super().status()[7:])
        data["gpio_profile"] = self.gpio.profile
        data["raft"] = self.agent.status
        data["clock"] = self.agent_health
        data["announced"] = self.announced
        data["can_tx_queue"] = [q.status() for q in self.protocol_tx]
        # Observe evidence health without doing SQLite I/O in the control loop.
        data["evidence"] = {
            "csv_dropped": self.log.dropped,
            "console_dropped": self.console.dropped if self.console else None,
            "ledger": (
                None
                if self.ledger is None
                else {
                    "durable_index": self.ledger.durable_index,
                    "queued": self.ledger.queue.qsize(),
                    "dropped": self.ledger.dropped,
                    "error": self.ledger.error,
                }
            ),
        }
        return "STATUS " + json.dumps(data)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--bus-a", default="can0")
    ap.add_argument("--bus-b", default="can1")
    ap.add_argument("--udp-port", type=int, default=8000)
    ap.add_argument("--sender")
    ap.add_argument("--no-gpio", action="store_true")
    ap.add_argument("--gpiochip", default="/dev/gpiochip0")
    ap.add_argument("--gpio-profile", choices=("bench", "pcb"),
                    help="Pi GPIO wiring (default: LAB5_GPIO_PROFILE or bench)")
    ap.add_argument("--fifo", type=int)
    ap.add_argument(
        "--cloud-url",
        default=os.environ.get("LAB5_CLOUD_URL"),
        help="Optional HTTPS mirror (default: LAB5_CLOUD_URL); requires LAB5_UPLINK_TOKEN",
    )
    ap.add_argument(
        "--offsets-json",
        type=Path,
        default=os.environ.get("LAB5_OFFSETS_JSON"),
        help='Optional scope reading (default: LAB5_OFFSETS_JSON), read once at start: '
        '{"fl_rl_offset_us": <FL edge time minus RL edge time, microseconds>}',
    )
    ap.add_argument(
        "--state-dir", type=Path, default=Path.home() / ".local/state/team4-lab5"
    )
    args = ap.parse_args(argv)
    profile = args.gpio_profile or os.environ.get("LAB5_GPIO_PROFILE", "bench")
    if profile not in ("bench", "pcb"):
        ap.error("LAB5_GPIO_PROFILE must be 'bench' or 'pcb'")
    config = load()
    args.state_dir.mkdir(parents=True, exist_ok=True)
    # OS file lock prevents two processes from voting as N1 or modifying its log.
    import fcntl

    lock = open(args.state_dir / "owner.lock", "w")
    fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    if args.fifo:
        os.sched_setscheduler(0, os.SCHED_FIFO, os.sched_param(args.fifo))
    log_dir = args.state_dir / time.strftime("%Y%m%d-%H%M%S")
    log_dir.mkdir()
    log = EventLog(log_dir / "events.csv")
    console = Console()
    uplink = None
    if args.cloud_url:
        from uplink import Uplink

        uplink = Uplink(
            args.cloud_url,
            os.environ["LAB5_UPLINK_TOKEN"],
            args.state_dir / "cloud-ack.txt",
        )

    def committed(row):
        console.write("COMMIT " + json.dumps(row))
        if uplink:
            uplink.submit(row)

    ledger = Ledger(args.state_dir / "display.sqlite", committed)
    if uplink:
        for row in ledger.rows()[-1000:]:
            uplink.submit(row)
    offsets = json.loads(args.offsets_json.read_text()) if args.offsets_json else None
    gpio = Lab5NoGpio() if args.no_gpio else Lab5PiGpio(args.gpiochip, profile)
    buses = [
        can.Bus(interface="socketcan", channel=x) for x in (args.bus_a, args.bus_b)
    ]
    app = Cockpit5(
        buses,
        gpio,
        log,
        time.monotonic(),
        args.state_dir / "raft.bin",
        config,
        ledger,
        console,
        uplink,
        offsets,
    )
    app.ref_tx = [priority_socket(x) for x in (args.bus_a, args.bus_b)]
    app.announce_not_before = BOOT_SETTLE_S  # time.monotonic() counts from boot on Linux
    notifiers = [can.Notifier(b, [_BusListener(app, i)]) for i, b in enumerate(buses)]
    udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    udp.setblocking(False)
    udp.bind(("0.0.0.0", args.udp_port))
    stop = threading.Event()
    signal.signal(signal.SIGINT, lambda *_: stop.set())
    signal.signal(signal.SIGTERM, lambda *_: stop.set())
    signal.signal(signal.SIGRTMIN, lambda *_: setattr(app, "pending_test", "latch"))
    signal.signal(signal.SIGRTMIN + 1, lambda *_: setattr(app, "pending_test", "clear"))
    signal.signal(signal.SIGUSR1, lambda *_: setattr(app, "pending_event", True))
    try:
        run(app, udp, stop, args.sender)
    finally:
        udp.close()
        for n in notifiers:
            n.stop()
        for b in buses:
            b.shutdown()
        for sock in app.ref_tx:
            sock.close()
        gpio.close()
        app.agent.close()
        log.close()
        ledger.close()
        if uplink:
            uplink.close()
        console.close()
        lock.close()


if __name__ == "__main__":
    main()
