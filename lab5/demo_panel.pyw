"""Double-click launcher for the Lab 5 bonus demo panel, without a console window.

See lab5/demo_panel.py for what it needs. Log and crash reports:
logs/lab5/demo-panel/panel.log.
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from demo_panel import main  # noqa: E402

sys.exit(main())
