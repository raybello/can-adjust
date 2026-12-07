#!/usr/bin/env python3
"""Fail when the app image exceeds 95% of the OTA slot (partitions.csv: 0x1B0000)."""
import os
import sys

SLOT = 0x1B0000
size = os.path.getsize(sys.argv[1])
pct = 100.0 * size / SLOT
print(f"{sys.argv[1]}: {size} bytes = {pct:.1f}% of the {SLOT:#x} OTA slot")
sys.exit(1 if pct > 95.0 else 0)
