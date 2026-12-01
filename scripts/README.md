The `scripts/` directory aggregates helper scripts for setting up ORQ’s dependencies, running experiments, and visualizing results.

Sub-directories:
- `comm/` - communication scripts, including WAN simulation
- `competitors/` - ORQ's scripts for running the competitors of the ORQ paper (not used for the SplitSQL paper)
- `orchestration/` - cluster setup, AWS
- `plot/` - plotting scripts
- `profiling/` - profiling scripts
- `sosp25-replication` - ORQ's SOSP '25 artifact evaluation, kept unchanged (not used for the SplitSQL paper; see the top-level README for its experiments)
- `testing/` - test helpers

Top-level scripts:
- `setup.sh` – One-shot installer for ORQ’s external dependencies; calls:
    - `_setup_required.sh` – `apt install` required dependencies
    - `_setup_libote.sh` – fetches and builds libOTe
    - `_setup_securejoin.sh` – fetches and builds secureJoin
- `_update_hostfile.sh` – Updates the hostfile for multi-node runs.
- `run_experiment.py` – Generic wrapper that compiles and executes a program (`-p 5` runs SplitSQL with 3 parties). `run_experiment.sh` is ORQ's older wrapper; it is not maintained, use `run_experiment.py`.
- `query-experiments.sh` – Helper for query benchmarks.
- `compare-to.py` – Compares two branches' performance.