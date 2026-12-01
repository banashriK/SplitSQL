# SplitSQL

SplitSQL: Faster Oblivious SQL via Data-Independent Preprocessing.

This repository is the code artifact of the paper above. It implements SplitSQL as a new protocol backend of the ORQ oblivious query engine.

## Overview

Outsourced private analytics lets data owners secret-share their tables with a few non-colluding servers and go offline. The servers evaluate a public SQL query obliviously and return only the result to an analyst. "Fully oblivious" means that nothing beyond the output leaks, not even intermediate result sizes.

Systems built on replicated secret sharing (RSS) have no offline phase. All three servers take part in every step, and every AND or multiplication costs a round of communication. Most of that work depends only on the query plan and the public table sizes, not on the data.

SplitSQL moves this input-independent work to a helper server that is idle while the query runs:

- **Masked secret sharing.** SplitSQL uses the masked sharing of ASTRA. A value `x` is shared as `x = m - λ1 - λ2`. The helper `P0` holds only shares of the mask, and the two evaluators `P1` and `P2` hold the masked value `m`.
- **Same trust model as RSS.** One semi-honest corruption among three servers, with no leakage beyond the output.
- **Two roles.** `P0` works only in the offline phase. `P1` and `P2` answer the query online. Data owners stay offline.
- **Helper-assisted primitives for private SQL:**
  - a shuffle with the permutation known to `P0`, used as a building block;
  - a shuffle whose permutation stays hidden from all parties, `P0` included;
  - shuffling a vector under a given secret-shared permutation;
  - composing two secret-shared permutations.
- **Relational operators.** Filters, join-aggregation, group-by, distinct and order-by run fully obliviously on top of these primitives. ORQ's own sorting protocols are reused.
- **Preprocessing engine.** `P0` streams correlated randomness to `P1` and `P2` in bounded windows, so memory stays bounded.

See the paper for the protocols, the cost analysis and the evaluation.

## Relation to ORQ

SplitSQL is built on the open-source ORQ codebase (SOSP '25, [arXiv:2509.10793](https://arxiv.org/abs/2509.10793), [github.com/CASP-Systems-BU/orq](https://github.com/CASP-Systems-BU/orq)), which provides the relational operators, the sorting protocols, the communication layer and the other MPC protocols used as baselines. We gratefully acknowledge the ORQ project and its contributors (see [CONTRIBUTORS.md](CONTRIBUTORS.md)).

This repository is a modified version of ORQ, based on ORQ commit [`d2c1094`](https://github.com/CASP-Systems-BU/orq/commit/d2c1094b4ba053ad3a555ce8954d14c03b1ef39e) (June 2026). We add the SplitSQL backend (`include/core/protocols/astra/`, `include/core/operators/astra/`), the hooks that ORQ's operators and containers need to call it, profiling of the offline and online phases, and new tests and micro-benchmarks. 

## Repository layout

| Path | Contents |
| --- | --- |
| `include/core/protocols/astra/` | the SplitSQL backend (ASTRA masked sharing): `astra_3pc.h` (protocol class), `offline/` (helper `P0`), `online/` (evaluators `P1`, `P2`), `preproc/` (frames, PRG, stream, store, session) |
| `include/core/operators/astra/` | SplitSQL's shuffle and permutation operators, and versions of ORQ's quicksort and PPA rank sort adapted to the offline/online split (same sorting protocols; `P0` never receives data) |
| `include/core/operators/` | ORQ relational operators |
| `bench/queries/tpch/` | the 22 TPC-H queries |
| `bench/queries/other/` | the SECRECY queries and other workloads |
| `bench/queries/secretflow/` | the SecretFlow-SCQL queries |
| `bench/micro/` | micro-benchmarks |
| `tests/` | test suite, including `test_astra_preproc`, `test_quicksort_astra`, `test_multi_and`, `test_shuffle` |
| `scripts/` | setup, experiment and benchmark scripts |
| `doc/` | documentation sources |

A more detailed description of the backend, including its options, is in [include/core/protocols/astra/README.md](include/core/protocols/astra/README.md).

## Dependencies

- C++20 compiler, CMake, and a threading library (`pthread`)
- [libsodium](https://libsodium.gitbook.io/doc/installation)
- [libOTe](https://github.com/osu-crypto/libOTe) and its `cryptoTools` library, which CMake requires; `scripts/setup.sh` downloads and builds them (so the machine needs network access during setup)
- MPI (we use Open MPI), which launches the parties
- `sqlite`, for the optional correctness checks of queries
- Python 3, for the experiment scripts

On Ubuntu, `scripts/setup.sh` installs the dependencies and builds the third-party libraries:

```bash
./scripts/setup.sh
```

On other platforms, install the dependencies yourself and still run `setup.sh`; you can ignore errors about `apt`.

## Building

The SplitSQL backend is selected with `-DPROTOCOL=5`:

```bash
mkdir build && cd build
cmake .. -DPROTOCOL=5
make q1          # one TPC-H query
make -j tests-only
make -j tpch-queries
```

Other values of `-DPROTOCOL` select the ORQ protocols: `3` is replicated 3PC (ORQ-RSS, the default), `2` is two-party with Beaver triples, `4` is a malicious-secure 4PC, and `1` is a plaintext test protocol. Other options include `-DCOMM=MPI|NOCOPY` and `-DNO_X86_SSE=1` on ARM machines. See `CMakeLists.txt` and `include/debug/orq_debug.h`.

## Running

`scripts/run_experiment.py` configures, compiles and runs a program. Run it from `build/`, and run it with `-h` to see all options. With `-p 5` it starts three parties: party 0 is the helper `P0`, and parties 1 and 2 are the evaluators, `P1` and `P2` respectively.

```bash
cd build

# tests, all three parties as local processes
python3 ../scripts/run_experiment.py -p 5 test_primitives
python3 ../scripts/run_experiment.py -p 5 test_shuffle
python3 ../scripts/run_experiment.py -p 5 test_astra_preproc

# one TPC-H query at scale factor 0.1, 16 threads per party
python3 ../scripts/run_experiment.py -p 5 -f 0.1 -T 16 q1

# the same query on the ORQ-RSS baseline
python3 ../scripts/run_experiment.py -p 3 -f 0.1 -T 16 q1
```

Main options:

- `-s same|lan|wan` selects a single machine or a cluster. `same` uses the MPI communicator; `lan` and `wan` use ORQ's no-copy TCP communicator.
- `-T` is the number of computation threads per party, `-n` the number of communicator threads, `-e` the number of repetitions, and `-m` passes extra CMake arguments (a value that starts with `-` needs an equals sign: `-m=-DNO_X86_SSE=1`).
- `-a` passes arguments to the program, for example the SplitSQL options below: `-a="-astra-window-mb 0"` (as with `-m`, a value that starts with `-` needs the equals sign).

### SplitSQL options

| Option | Default | Meaning |
| --- | --- | --- |
| `-astra-window-mb N` | 1024 (RAM), -1 (disk) | window size of the preprocessing loaded by each evaluator; `0` is one window per operation that needs preprocessing; negative means the whole offline phase runs before the whole online phase |
| `-astra-store ram\|disk` | `ram` | where the evaluators keep loaded preprocessing |
| `-astra-store-dir PATH` | `.` | directory for the disk store |
| `-astra-prefetch 0\|1` | 0 | load the next window while the current one runs (NoCopy communicator, RAM store) |
| `-astra-and-arity k` | 4 | fan-in of one multi-input AND gate, from 2 to 6; must be the same on all parties |

At exit, each party prints an `[=ASTRA]` line with the number of windows, the bytes received from `P0`, the peak store size and the number of frames used. `P0` also prints the bytes it sent per gate kind. On `P1`, the `[=PROFILE] Online/Offline` lines split the wall-clock time of the main thread into the online phase and the time spent loading preprocessing.

## Reproducing the experiments of the paper

### Cluster

The paper uses three identical servers, one party per server (16 computation threads per party; Ubuntu 22.04, gcc 11.4, Open MPI 4.1). The scripts expect:

- hostnames `node0`, `node1`, `node2` (use `-x <prefix>` for another prefix); under `-p 5`, `node0` runs the helper `P0`;
- password-less SSH from `node0` to the other nodes, and the repository at the same path on all nodes;
- the dependencies installed on every node (`scripts/setup.sh`; `scripts/_update_hostfile.sh` and `scripts/orchestration/deploy.sh` help with this).

Run all commands below on `node0`, from `build/`. The scripts copy the binary to the other nodes.

### Network settings

- **LAN:** the physical network, with `-s lan -n 4` (4 communicator threads per party).
- **WAN:** 100 Mbps per node and about 21 ms round-trip time, emulated with `tc netem`, with `-s wan -n 16`. Turn the emulation on before the runs and off afterwards (this needs `sudo` on every node):

```bash
WAN_ARGS="--rate 100Mbit --delay 10ms --limit 100000" ../scripts/comm/cluster-wan-sim.sh on node1 node2
# ... runs with -s wan -n 16 ...
../scripts/comm/cluster-wan-sim.sh off node1 node2
```

### Workloads

Each paper experiment runs SplitSQL (`-p 5`) and a baseline at scale factors 0.1 and 1, in the LAN and the WAN, and we recommend three repetitions (`-e 3`) per data point. For example, TPC-H Q1 at SF 1 in the LAN:

```bash
python3 ../scripts/run_experiment.py -p 5 -s lan -n 4 -T 16 -e 3 -f 1 q1   # SplitSQL
python3 ../scripts/run_experiment.py -p 3 -s lan -n 4 -T 16 -e 3 -f 1 q1   # ORQ-RSS
```

| Paper experiment | Programs | Baseline |
| --- | --- | --- |
| TPC-H (Sec. 7.2) | `q1` ... `q22` | ORQ-RSS: `-p 3` |
| SECRECY (Sec. 7.3) | `aspirin`, `comorbidity`, `credit_score`, `pwd-reuse`, `rcdiff`, `q4`, `q6`, `q13` | ORQ-RSS: `-p 3` |
| SecretFlow-SCQL (Sec. 7.4) | `sf-q1-mod`, `sf-q12`, `sf-q14` | TTP-assisted 2PC: `-p 2 -y zero` |
| Offline phase (Sec. 7.5) | the SplitSQL runs above | none |

A loop over all TPC-H queries:

```bash
for q in q{1..22}; do
  python3 ../scripts/run_experiment.py -p 5 -s lan -n 4 -T 16 -e 3 -f 1 $q
done
```

For the SCQL queries, the scale factor is SCQL's own: SF 1 has 2^20 rows per table. `-y zero` (the default for `-p 2`) makes the 2PC baseline use all-zero Beaver triples (CMake option `-DTRIPLES=ZERO`). This is insecure and only measures the online phase of a protocol whose triples come from a trusted third party.

For SplitSQL we report the online time and the online communication. The offline phase is reported separately; its time and traffic are in the `[=PROFILE] Offline` and `[=ASTRA]` lines. For the baselines we report the total time and communication, as they have no separate offline phase.

## License

GNU Affero General Public License v3.0. See [LICENSE](LICENSE).
