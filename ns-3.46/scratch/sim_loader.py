#!/usr/bin/env python3
import subprocess
import os

# Fixed topology
DCS = 5
ISPS = 2

# Sweeps
clients_list = [60, 70, 75, 80, 85, 90, 95, 100, 105, 110, 115, 120, 125, 130, 140, 150, 160, 170]
tier_scenarios = [
    ("baseline", 0.3, 0.5),  # (name, midPercent, basicPercent)
    ("more_basic", 0.2, 0.7),
    ("more_premium", 0.4, 0.2),
]
seeds = [1, 2]  # or [1,2,3,4,5]

policies = [
    ("prio", 1),
    ("noprio", 0),
]

os.makedirs("logs", exist_ok=True)
os.makedirs("analysis", exist_ok=True)

for clients in clients_list:
    for scen_name, midP, basicP in tier_scenarios:
        for policy_name, usePrio in policies:
            for seed in seeds:
                run_id = f"c{clients}_{scen_name}_{policy_name}_seed{seed}"

                log_file = f"logs/{run_id}.log"
                tier_file = "client_tiers.csv"  # your sim always writes this

                # 1) Run ns-3
                cmd = (
                    f'./ns3 run "firstt '
                    f'--seed={seed} '
                    f'--dcs={DCS} --isps={ISPS} --clients={clients} '
                    f'--midPercent={midP} --basicPercent={basicP} '
                    f'--usePrio={usePrio}"'
                )

                print(f"\n=== Running {run_id} ===")
                print(cmd)

                with open(log_file, "w") as lf:
                    subprocess.run(cmd, shell=True, check=True, stdout=lf)

                # 2) Run analyzer
                analysis_out = f"analysis/{run_id}_summary.txt"
                cmd_an = f"python3 analyze_drops.py {log_file} {tier_file}"
                print(f"Analyzing → {analysis_out}")
                with open(analysis_out, "w") as af:
                    subprocess.run(cmd_an, shell=True, check=True, stdout=af)