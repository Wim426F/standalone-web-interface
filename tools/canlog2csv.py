#!/usr/bin/env python3
"""Convert a raw CAN log (canlog-*.bin) to CSV.

Thin wrapper around openinverter_web.canlog.main(); works from a repo checkout
without installing the package, or from an installed wheel.
"""
import sys
from pathlib import Path

try:
    from openinverter_web.canlog import main
except ImportError:
    sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "pyapp"))
    from openinverter_web.canlog import main

if __name__ == "__main__":
    sys.exit(main())