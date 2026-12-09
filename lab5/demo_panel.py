"""Lab 5 bonus demo panel: the cloud-mirror demonstration as buttons.

Double-click lab5/demo_panel.pyw (or run `python lab5/demo_panel.py`). It needs
pyserial and Tk, both Nucleos on USB, and the private files the cloud mirror
already uses:

- lab5/cloud/.env: DOMAIN (the dashboard hostname). For the mirror buttons also
  CLOUD_SSH (an SSH alias from your ~/.ssh/config for the mirror's host) and,
  if docker needs a prefix there, CLOUD_DOCKER (for example `sudo -n docker`).
- lab5/cloud/dashboard_login.txt: `user: ...` and `password: ...` lines.

Buttons: open the dashboard, queue a diagnostic EVENT on either Nucleo (the
console command `lab5 event`), and stop or start the mirror's app container to
show an uplink outage. Pulling the Pi's power stays a hand action. The status
lines repeat what the dashboard reports; the list shows the Nucleos' own
COMMIT lines, newest first, which keep arriving while the dashboard is stale.

The panel holds both ST-LINK serial ports while it is open, so close other
serial terminals first. It finds each board by asking its console which node
it is, so it does not depend on COM numbers or probe serials.

Log and crash reports: logs/lab5/demo-panel/panel.log.
"""
import base64
import json
import logging
import queue
import re
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.request
import webbrowser
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
CLOUD = REPO / "lab5" / "cloud"
LOG_DIR = REPO / "logs" / "lab5" / "demo-panel"
LOG = logging.getLogger("demo_panel")
FLAGS = getattr(subprocess, "CREATE_NO_WINDOW", 0)
COMPOSE_PROJECT = "team4-lab5"  # as in lab5/cloud/README.md
STLINK_USB = (0x0483, 0x374B)
ANSI = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")
SHOWN = re.compile(r"^(COMMIT|EVENT) |RESET cause")
BANNERS = {  # text, background
    "CURRENT": ("MIRROR CURRENT", "#d8f3e3"),
    "STALE": ("MIRROR STALE: no heartbeat from the Pi", "#fff1c5"),
    "UNREACHABLE": ("MIRROR UNREACHABLE", "#f8d7da"),
}


def read_settings(text):
    """KEY=VALUE lines of an env file; blank lines and # comments are skipped."""
    pairs = (line.split("=", 1) for line in text.splitlines() if "=" in line and not line.lstrip().startswith("#"))
    return {key.strip(): value.strip() for key, value in pairs}


def read_login(text):
    """(user, password) from the first two `label: value` lines of dashboard_login.txt."""
    values = [re.sub(r"^[^:=]*[:=]\s*", "", line).strip() for line in text.splitlines() if line.strip()]
    if len(values) < 2:
        raise ValueError("dashboard_login.txt needs a user line and a password line")
    return values[0], values[1]


def clean(raw):
    """One console line without colour codes or the shell prompt."""
    return ANSI.sub("", raw.decode("utf-8", "replace")).strip().removeprefix("uart:~$ ")


def node_of(line):
    """The node number a console line reports about itself (NETWORK, PPS, HEALTH ...), else None."""
    match = re.search(r"\bnode=([123])\b", line)
    return int(match.group(1)) if match else None


def summarise(state):
    """The mirror's /api/state as the panel's banner key and three status lines."""
    heartbeat = state.get("heartbeat") or {}
    raft = heartbeat.get("raft") or {}
    entries = state.get("entries") or []
    nodes, links = raft.get("nodes"), raft.get("links")
    known = isinstance(nodes, int) and isinstance(links, int)
    replay = state.get("last_replay")
    return {
        "banner": "STALE" if state.get("stale") else "CURRENT",
        "leader": (f"Leader N{raft.get('leader') or '?'} · time master N{heartbeat.get('time_master') or '?'} · "
                   f"term {raft.get('term', '?')} · newest entry {entries[-1]['index'] if entries else 'none'}"),
        "nodes": "   ".join(
            f"N{n}: " + ("unknown" if not known else
                         f"{'alive' if nodes >> (n - 1) & 1 else 'down'}, "
                         f"A {'up' if links >> (2 * n - 2) & 1 else 'down'}, "
                         f"B {'up' if links >> (2 * n - 1) & 1 else 'down'}")
            for n in (1, 2, 3)),
        "replay": ("No replayed entries among those shown" if not replay else
                   f"Held during the last Pi outage: {'at least ' if replay['truncated'] else ''}"
                   f"{replay['events']} event(s) in entries {replay['first']}–{replay['last']}"),
    }


class Mirror:
    """The cloud mirror: its state over HTTPS and its app container over SSH."""

    def __init__(self, settings, login):
        self.url = f"https://{settings['DOMAIN']}/"
        self.auth = "Basic " + base64.b64encode(":".join(login).encode()).decode()
        self.ssh_host = settings.get("CLOUD_SSH")
        self.docker = settings.get("CLOUD_DOCKER", "docker")

    def state(self):
        request = urllib.request.Request(self.url + "api/state", headers={"Authorization": self.auth})
        with urllib.request.urlopen(request, timeout=4) as response:
            return json.load(response)

    def app(self, verb):
        """`stop` or `start` the app container; Redis and its data are left alone."""
        command = f"{self.docker} compose -p {COMPOSE_PROJECT} {verb} app"
        result = subprocess.run(["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=8", self.ssh_host, command],
                                stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=60,
                                creationflags=FLAGS)
        if result.returncode:
            raise RuntimeError((result.stderr or result.stdout).strip() or f"ssh exited {result.returncode}")


class Console(threading.Thread):
    """One Nucleo console: learns its node number, forwards COMMIT/EVENT lines, sends `lab5 event`."""

    def __init__(self, port, events):
        super().__init__(daemon=True, name=f"console-{port}")
        self.port, self.events, self.node, self.serial = port, events, None, None
        self.closing = threading.Event()

    def run(self):
        import serial

        try:
            with serial.Serial(self.port, 115200, timeout=0.2) as link:
                self.serial = link
                link.write(b"\r\nlab5 network\r\n")
                pending = b""
                while not self.closing.is_set():
                    *lines, pending = (pending + link.read(4096)).split(b"\n")
                    for line in map(clean, lines):
                        if self.node is None and node_of(line):
                            self.node = node_of(line)
                            self.events.put(("node", self))
                        if SHOWN.search(line):
                            LOG.info("N%s %s", self.node or "?", line)
                            self.events.put(("line", f"N{self.node or '?'}  {line}"))
        except serial.SerialException as exc:
            LOG.warning("%s: %s", self.port, exc)
            self.events.put(("line", f"{self.port}: {exc}"))
        finally:
            self.serial = None

    def event(self):
        self.serial.write(b"lab5 event\r\n")


def stlink_ports():
    import serial.tools.list_ports

    return [port.device for port in serial.tools.list_ports.comports() if (port.vid, port.pid) == STLINK_USB]


class Panel:
    def __init__(self, root, mirror):
        import tkinter as tk
        from tkinter import ttk

        self.tk, self.root, self.mirror = tk, root, mirror
        self.events = queue.Queue()
        self.consoles = {}
        self.stopped_by_panel = False
        self.closing = threading.Event()
        root.title("Lab 5 bonus demo")
        root.minsize(620, 520)
        body = ttk.Frame(root, padding=14)
        body.pack(fill="both", expand=True)
        self.banner = tk.Label(body, text="Contacting the mirror…", anchor="w", padx=12, pady=10,
                               font=("Segoe UI", 13, "bold"), bg="#e9eef4", fg="#17202a")
        self.banner.pack(fill="x")
        self.status = {}
        for key in ("leader", "nodes", "replay"):
            self.status[key] = ttk.Label(body, text="", anchor="w")
            self.status[key].pack(fill="x", pady=(6, 0))

        steps = ttk.Frame(body)
        steps.pack(fill="x", pady=(14, 0))
        steps.columnconfigure(1, weight=1)
        steps.columnconfigure(2, weight=1)
        self.buttons = {}

        def row(number, label, *buttons):
            ttk.Label(steps, text=label, width=26).grid(row=number, column=0, sticky="w", pady=4)
            for column, (key, text, command) in enumerate(buttons, 1):
                self.buttons[key] = ttk.Button(steps, text=text, command=command)
                self.buttons[key].grid(row=number, column=column, sticky="ew", padx=(8, 0), pady=4,
                                       columnspan=3 - len(buttons) if len(buttons) == 1 else 1)

        row(0, "1  Show the login", ("open", "Open dashboard", self.open_dashboard))
        row(1, "2  Commit an event", ("n2", "Event from N2", lambda: self.event(2)),
            ("n3", "Event from N3", lambda: self.event(3)))
        row(2, "3  Uplink outage", ("stop", "Stop mirror", lambda: self.app("stop")),
            ("start", "Start mirror", lambda: self.app("start")))
        ttk.Label(steps, text="4  Cockpit failure").grid(row=3, column=0, sticky="w", pady=4)
        ttk.Label(steps, text="Pull the Pi's power, press Event a few times, plug it back in.",
                  wraplength=380, justify="left").grid(row=3, column=1, columnspan=2, sticky="w", padx=(8, 0))
        for key in ("n2", "n3"):
            self.buttons[key].state(["disabled"])
        if not mirror.ssh_host:
            for key in ("stop", "start"):
                self.buttons[key].state(["disabled"])
            self.say("Mirror buttons are off: add CLOUD_SSH=<ssh alias> to lab5/cloud/.env")

        ttk.Label(body, text="Nucleo consoles and panel actions, newest first").pack(anchor="w", pady=(14, 4))
        self.log = tk.Text(body, height=14, wrap="none", font=("Consolas", 10), state="disabled",
                           relief="solid", borderwidth=1)
        self.log.pack(fill="both", expand=True)

        root.protocol("WM_DELETE_WINDOW", self.close)
        root.report_callback_exception = lambda *exc: LOG.error("GUI callback failed", exc_info=exc)
        for port in stlink_ports():
            Console(port, self.events).start()
        threading.Thread(target=self.watch_mirror, daemon=True, name="mirror").start()
        root.after(100, self.drain)

    def say(self, text):
        """Put one line at the top of the list and in the log file."""
        LOG.info(text)
        self.events.put(("line", text))

    def watch_mirror(self):
        while not self.closing.wait(1):
            try:
                self.events.put(("mirror", summarise(self.mirror.state())))
            except (OSError, ValueError) as exc:  # URLError, timeouts and HTTP errors are OSError
                self.events.put(("mirror", {"banner": "UNREACHABLE", "detail": str(exc)}))

    def drain(self):
        """Apply everything the worker threads reported; runs on the Tk thread."""
        while True:
            try:
                kind, value = self.events.get_nowait()
            except queue.Empty:
                break
            if kind == "mirror":
                text, colour = BANNERS[value["banner"]]
                self.banner.configure(text=text + (f" ({value['detail']})" if value.get("detail") else ""), bg=colour)
                for key, label in self.status.items():
                    if key in value:
                        label.configure(text=value[key])
            elif kind == "node":
                key = f"n{value.node}"
                if key in self.buttons:
                    self.consoles[value.node] = value
                    self.buttons[key].state(["!disabled"])
                    self.say(f"N{value.node} console on {value.port}")
            elif kind == "line":
                self.log.configure(state="normal")
                self.log.insert("1.0", f"{time.strftime('%H:%M:%S')}  {value}\n")
                self.log.configure(state="disabled")
        if not self.closing.is_set():
            self.root.after(100, self.drain)

    def open_dashboard(self):
        webbrowser.open(self.mirror.url)
        self.say("Opened the dashboard in the browser")

    def event(self, node):
        try:
            self.consoles[node].event()
            self.say(f"Sent `lab5 event` to N{node}")
        except Exception as exc:  # a pulled USB cable surfaces here as a serial or attribute error
            self.say(f"N{node} event failed: {exc}")

    def app(self, verb):
        """Stop or start the mirror's app container without freezing the window."""
        for key in ("stop", "start"):
            self.buttons[key].state(["disabled"])
        self.say(f"Mirror app: {verb} requested…")

        def work():
            try:
                self.mirror.app(verb)
                self.stopped_by_panel = verb == "stop"
                self.say(f"Mirror app: {verb} done")
            except Exception as exc:
                LOG.exception("mirror %s failed", verb)
                self.say(f"Mirror app: {verb} failed: {exc}")
            self.root.after(0, lambda: [self.buttons[key].state(["!disabled"]) for key in ("stop", "start")])

        threading.Thread(target=work, daemon=True, name=f"mirror-{verb}").start()

    def close(self):
        """Release the serial ports, and bring the mirror back if this panel left it stopped."""
        self.closing.set()
        for console in self.consoles.values():
            console.closing.set()
        if self.stopped_by_panel:
            try:
                self.mirror.app("start")
                LOG.info("Mirror app started again on close")
            except Exception:
                LOG.exception("could not restart the mirror app on close")
        self.root.destroy()


def main():
    LOG_DIR.mkdir(parents=True, exist_ok=True)
    logging.basicConfig(filename=LOG_DIR / "panel.log", level=logging.INFO, encoding="utf-8",
                        format="%(asctime)s %(levelname)s %(threadName)s %(message)s")
    sys.excepthook = lambda *exc: LOG.critical("Panel crashed", exc_info=exc)
    threading.excepthook = lambda args: LOG.critical(
        "Thread %s crashed", args.thread.name, exc_info=(args.exc_type, args.exc_value, args.exc_traceback))
    import tkinter as tk
    from tkinter import messagebox

    if sys.platform == "win32":
        import ctypes

        ctypes.windll.shcore.SetProcessDpiAwareness(1)  # crisp text on scaled displays
    root = tk.Tk()
    try:
        import serial  # noqa: F401

        mirror = Mirror(read_settings((CLOUD / ".env").read_text(encoding="utf-8")),
                        read_login((CLOUD / "dashboard_login.txt").read_text(encoding="utf-8")))
    except (ImportError, OSError, KeyError, ValueError) as exc:
        LOG.exception("cannot start")
        root.withdraw()
        messagebox.showerror("Lab 5 bonus demo", f"Cannot start: {exc!r}\n\nNeeded: pyserial, and lab5/cloud/.env "
                             "(DOMAIN) plus lab5/cloud/dashboard_login.txt.\nDetails: " + str(LOG_DIR / "panel.log"))
        return 1
    LOG.info("Panel started")
    Panel(root, mirror)
    root.mainloop()
    LOG.info("Panel closed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
