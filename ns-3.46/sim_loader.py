#!/usr/bin/env python3
import subprocess
from pathlib import Path

# -----------------------------
# Paths (anchored to this file)
# -----------------------------
NS3_DIR = Path(__file__).resolve().parent          # .../ns-3.46
NS3_BIN = NS3_DIR / "ns3"                           # .../ns-3.46/ns3

LOGS_DIR = NS3_DIR / "logs"
ANALYSIS_DIR = NS3_DIR / "analysis"
PLOTS_DIR = NS3_DIR / "plots"                       # optional if you add plotting later

LOGS_DIR.mkdir(exist_ok=True)
ANALYSIS_DIR.mkdir(exist_ok=True)
PLOTS_DIR.mkdir(exist_ok=True)

TIER_FILE = NS3_DIR / "client_tiers.csv"            # sim writes this each run

# -----------------------------
# Fixed topology (edit if needed)
# -----------------------------
DCS = 5
ISPS = 3

# -----------------------------
# Sweeps
# -----------------------------
clients_list = []
for i in range(1,120):
    if i % 5 == 0:
        clients_list.append(i)
print(clients_list)

# (name, midPercent, basicPercent)
tier_scenarios = [
    ("tier_balanced", 0.33, 0.33),
    ("more_basic",    0.20, 0.70),
    ("more_premium",  0.40, 0.20),
]

policies = [
    ("prio", 1),
    ("noprio", 0),
]

seeds = [1, 2, 3]

# Content-mix scenarios:
# pWeb is probability a client uses TCP web.
# For UDP clients, pVoice/pVideo are normalized inside the sim (your code does that),
# but we still pass them as explicit knobs.
content_scenarios = [
    ("mix_balanced", 0.40, 0.60, 0.40),   # pWeb=0.40, UDP mix voice/video 60/40
    ("mix_more_web", 0.60, 0.60, 0.40),
    ("mix_no_web",   0.00, 0.60, 0.40),
    ("mix_more_video", 0.30, 0.40, 0.60),
]

# -----------------------------
# Helpers
# -----------------------------
def run_cmd_to_file(cmd: str, out_path: Path) -> None:
    out_path.parent.mkdir(exist_ok=True)
    print(cmd)
    with out_path.open("w") as f:
        subprocess.run(cmd, shell=True, check=True, stdout=f, stderr=subprocess.STDOUT)

def build_ns3_cmd(*, seed: int, clients: int, midP: float, basicP: float,
                  usePrio: int, pWeb: float, pVoice: float, pVideo: float) -> str:
    # Quote NS3_BIN so it works even if your path has spaces
    # Also quote the whole ns-3 run string the way ./ns3 expects it.
    return (
        f'"{NS3_BIN}" run "network_sim '
        f'--seed={seed} '
        f'--dcs={DCS} --isps={ISPS} --clients={clients} '
        f'--midPercent={midP} --basicPercent={basicP} '
        f'--usePrio={usePrio} '
        f'--pWeb={pWeb} --pVoice={pVoice} --pVideo={pVideo}'
        f'"'
    )

def build_analyze_cmd(log_file: Path) -> str:
    analyzer = NS3_DIR / "analyze_drops.py"
    return f'python3 "{analyzer}" "{log_file}" "{TIER_FILE}"'


# -----------------------------
# Sanity checks
# -----------------------------
if not NS3_BIN.exists():
    raise SystemExit(
        f"ERROR: ns-3 runner not found at {NS3_BIN}\n"
        f"Make sure this script lives inside your ns-3.46 folder."
    )

# -----------------------------
# Main sweep loop
# -----------------------------
for clients in clients_list:
    for tier_name, midP, basicP in tier_scenarios:
        for content_name, pWeb, pVoice, pVideo in content_scenarios:
            for policy_name, usePrio in policies:
                for seed in seeds:

                    run_id = (
                        f"c{clients}_"
                        f"{tier_name}_"
                        f"{content_name}_"
                        f"{policy_name}_"
                        f"seed{seed}"
                    )

                    log_file = LOGS_DIR / f"{run_id}.log"
                    summary_file = ANALYSIS_DIR / f"{run_id}_summary.txt"

                    ns3_cmd = build_ns3_cmd(
                        seed=seed,
                        clients=clients,
                        midP=midP,
                        basicP=basicP,
                        usePrio=usePrio,
                        pWeb=pWeb,
                        pVoice=pVoice,
                        pVideo=pVideo,
                    )

                    print(f"\n=== Running {run_id} ===")
                    run_cmd_to_file(ns3_cmd, log_file)

                    # Analyzer (writes your summary output)
                    an_cmd = build_analyze_cmd(log_file)
                    print(f"Analyzing -> {summary_file}")
                    run_cmd_to_file(an_cmd, summary_file)

print("\nAll runs complete.")
