"""Run the physical PCB battery guard and CAN permit tests on the host."""

import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "stm32_zephyr" / "src"
CORE = ROOT / "core"


class PcbBatteryTests(unittest.TestCase):
    def compile_and_run(self, name, *sources):
        compiler = shlex.split(os.environ.get("CC", "gcc"))
        if not shutil.which(compiler[0]):
            compiler = [sys.executable, "-m", "ziglang", "cc"]
        with tempfile.TemporaryDirectory() as directory:
            program = Path(directory) / (name + ".exe" if os.name == "nt" else name)
            subprocess.run(
                compiler + ["-std=c11", "-Wall", "-Wextra", "-Werror",
                            f"-I{SRC}", f"-I{CORE}", ROOT / "tests" / (name + ".c"),
                            *sources, "-o", program],
                check=True,
            )
            subprocess.run([program], check=True, timeout=10)

    def test_front_battery_guard(self):
        self.compile_and_run("test_battery_guard", SRC / "battery_guard.c")

    def test_rear_battery_permit(self):
        self.compile_and_run("test_pcb_permit", SRC / "pcb_permit.c", CORE / "lab5.c")
