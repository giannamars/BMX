#!/bin/bash
# Lawrencium (LRC) SLURM submission for the NH4+ diagnostics (shakedown) run.
#
# One-time setup, from the repo root on a login node:
#   module load gcc openmpi cmake        # per your LRC module setup
#   cmake -S . -B build-fba \
#         -DCMAKE_BUILD_TYPE=Release -DAMReX_GPU_BACKEND=NONE
#   cmake --build build-fba -j 8
# (mirrors the verified local config: MPI CPU build, Release; the binary
#  lands at build-fba/bmx)
#
# Submit from this directory (the input reads ../fungi/fungi_init_cfg.dat):
#   sbatch lawrencium_nh4.sbatch
#
# Budget: 24 h simulated = ~345k steps at fixed_dt = 0.25 s. At the
# measured ~0.02 s/step (1 particle; grows modestly as the colony does)
# this is ~2-3 h of wall time; 4 h requested for queue safety. Outputs
# land here: plt*/ chk*/, fba_mass_balance.csv, fba_exchange_fluxes.csv,
# and the log below.

#SBATCH --job-name=bmx_nh4
#SBATCH --account=<YOUR-LRC-ACCOUNT>   # <-- set to your LRC project account
#SBATCH --partition=lr6                # CPU partition (es1 for a GPU build)
#SBATCH --qos=lr_normal                # <-- adjust to your allowed QOS
#SBATCH --nodes=1
#SBATCH --ntasks=8
#SBATCH --cpus-per-task=2
#SBATCH --mem=32g
#SBATCH --time=04:00:00

set -euo pipefail
cd "$SLURM_SUBMIT_DIR"

# Set to wherever you built the binary (default: repo-root build-fba/bmx)
BMX_EXE="${BMX_EXE:-../build-fba/bmx}"

export OMP_NUM_THREADS="$SLURM_CPUS_PER_TASK"

# If srun complains about the MPI flavor, add --mpi=pmix (or =openmpi).
srun -n "$SLURM_NTASKS" "$BMX_EXE" input_fungi_fba_nh4 \
    2>&1 | tee "bmx_nh4_${SLURM_JOB_ID}.log"
