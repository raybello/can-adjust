#!/usr/bin/env python3
"""
route.py — route a KiCad PCB with TraceMaker via WSL.

Usage:
    python route.py <input.kicad_pcb> <output.kicad_pcb> [options]

Exit codes: 0 = fully routed, 3 = partial (output still written), other = error.
"""
import argparse
import re
import subprocess
import sys
from pathlib import Path

# ── DEFAULTS (override on the command line or edit these) ─────────────────────
TRACEMAKER   = "~/TraceMaker/build/release/src/app/tracemaker"
NO_TRACKS_ON = ["In1.Cu"]
TIME_SECONDS = 120
VARIANTS     = 8
WORK         = None
REROUTE      = False
RELAX        = False
RESCUE_MODE  = "both"
NO_GPU       = False
# ─────────────────────────────────────────────────────────────────────────────


def to_wsl_path(win_path: str) -> str:
    resolved = str(Path(win_path).resolve()).replace("\\", "/")
    m = re.match(r"^([A-Za-z]):/(.*)$", resolved)
    if m:
        return f"/mnt/{m.group(1).lower()}/{m.group(2)}"
    return resolved


def shell_quote(s: str) -> str:
    return "'" + s.replace("'", "'\\''") + "'"


def build_command(a: argparse.Namespace, wsl_in: str, wsl_out: str) -> list[str]:
    cmd = [TRACEMAKER, "route", wsl_in, "-o", wsl_out]

    if a.no_tracks_on:
        cmd += ["--no-tracks-on", ",".join(a.no_tracks_on)]

    cmd += ["--time", str(a.time)]
    cmd += ["--variants", str(a.variants)]

    if a.work is not None:
        cmd += ["--work", str(a.work)]
    if a.reroute:
        cmd.append("--reroute")
    if a.relax:
        cmd.append("--relax")

    cmd += ["--rescue-mode", a.rescue_mode]

    if a.no_gpu:
        cmd.append("--no-gpu")

    return cmd


def main():
    ap = argparse.ArgumentParser(
        description="Route a KiCad PCB with TraceMaker (WSL).",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )

    ap.add_argument("input",  help="Input  .kicad_pcb file")
    ap.add_argument("output", help="Output .kicad_pcb file (must differ from input)")

    ap.add_argument(
        "--no-tracks-on",
        metavar="LAYER",
        nargs="+",
        default=NO_TRACKS_ON,
        dest="no_tracks_on",
        help="Copper layers that get no new tracks (vias still pass through). "
             "Use 'none' to route on all layers.",
    )
    ap.add_argument(
        "--time",
        metavar="SECONDS",
        type=float,
        default=TIME_SECONDS,
        help="Time limit per variant in seconds. "
             "Increase for more complete results at the cost of wall time.",
    )
    ap.add_argument(
        "--variants",
        metavar="N",
        type=int,
        default=VARIANTS,
        help="Portfolio size: number of routing strategies run in parallel. "
             "1 = single router (faster, usually worse).",
    )
    ap.add_argument(
        "--work",
        metavar="EXPANSIONS",
        type=int,
        default=WORK,
        help="Deterministic work budget in search expansions per variant. "
             "Unset = TraceMaker default. e.g. 50000000 for a quick test.",
    )
    ap.add_argument(
        "--reroute",
        action="store_true",
        default=REROUTE,
        help="Remove every existing (unlocked) track and via before routing "
             "(start completely from scratch).",
    )
    ap.add_argument(
        "--relax",
        action="store_true",
        default=RELAX,
        help="Route first under relaxed clearances then legalise up to the real "
             "rules. Helps on congested boards; takes longer.",
    )
    ap.add_argument(
        "--rescue-mode",
        metavar="MODE",
        choices=["warm", "fresh", "both"],
        default=RESCUE_MODE,
        dest="rescue_mode",
        help="Rescue strategy for open connections after the main pass: "
             "warm (retry from existing routes), fresh (retry from scratch), "
             "both (warm then fresh).",
    )
    ap.add_argument(
        "--no-gpu",
        action="store_true",
        default=NO_GPU,
        dest="no_gpu",
        help="Force CPU-only field computation (disables CUDA). "
             "Same results, slower.",
    )

    args = ap.parse_args()

    # 'none' sentinel lets the user clear the default exclusion list
    if args.no_tracks_on == ["none"]:
        args.no_tracks_on = []

    if Path(args.input).resolve() == Path(args.output).resolve():
        sys.exit("error: input and output must be different files")

    wsl_in  = to_wsl_path(args.input)
    wsl_out = to_wsl_path(args.output)
    cmd     = build_command(args, wsl_in, wsl_out)

    # First token is the binary path; leave it unquoted so ~ expands in bash.
    shell_cmd = cmd[0] + " " + " ".join(shell_quote(tok) for tok in cmd[1:])
    print("running:", " ".join(cmd[2:]))

    result = subprocess.run(["wsl", "-e", "bash", "-c", shell_cmd])
    sys.exit(result.returncode)


if __name__ == "__main__":
    main()
