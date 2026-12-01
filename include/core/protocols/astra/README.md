# ASTRA (3PC, offline-online)

P0 is the dealer: it only produces preprocessing (offline). P1 and P2 run the query on it (online).
Shares: P0 holds (λ1, λ2), P1 holds (m, λ1), P2 holds (m, λ2), with x = m − λ1 − λ2 (arithmetic)
or x = m ⊕ λ1 ⊕ λ2 (Boolean). Build with `-DPROTOCOL=5`.

## Layout

| Path | Who runs it | What |
| --- | --- | --- |
| `astra_3pc.h` | all | protocol class; sends each primitive to the dealer or to the evaluator |
| `offline/dealer.h`, `offline/frame_builder.h` | P0 | dealing code of every primitive |
| `online/eval.h` | P1, P2 | evaluation code of every primitive |
| `preproc/` | all | frames, PRG, stream, store, loader, session (windows, barrier, report) |
| `common.h` | all | definitions shared by dealer and evaluator |
| `core/operators/astra/` | all | ASTRA versions of shuffle, quicksort, PPA rank sort |

## How the phases are separated

For every gate call P0 writes one *frame* per online party: a header plus items that are either
expanded by the receiver from a PRG key it shares with P0 (only the description travels) or sent
by P0. P0 never receives anything during the query, so it runs ahead. For the benchmarking, it plays the role of an analyst, hence it receives the query output at the end.

P1 and P2 load frames in *windows*. When the online phase reaches the first operation of a window,
both load the whole window (every worker lane in parallel), exchange a READY token, run the load
hooks (input-independent P1↔P2 work, e.g. the shuffle's re-masking), and only then continue online.
During the online phase they never read from P0. A frame is moved out of the store when its gate
runs and freed when the gate returns; frames the online phase skips (quicksort iterations that were
not needed) are dropped once it passes them. On disk, a segment file is deleted once fully read.

## Options

Written with one dash like ORQ's other options (two dashes also work).

| Option | Default | Meaning |
| --- | --- | --- |
| `-astra-window-mb N` | 1024 (ram), −1 (disk) | load in windows of about N MB per online party; `0` = one window per operation that needs preprocessing; `< 0` = one window: the whole offline phase, then the whole online phase |
| `-astra-store ram\|disk` | `ram` | where P1/P2 keep loaded preprocessing |
| `-astra-store-dir PATH` | `.` | directory for the disk store's segment files |
| `-astra-prefetch 0\|1` | 0 | load the next window while the current one runs online (NoCopy, RAM store) |
| `-astra-and-arity k` | 4 | inputs of one multi-input AND gate, 2–6. A k-input gate needs 2^k − k − 1 correction vectors from P0 and replaces k − 1 binary ANDs, so lower k sends much less offline data but takes more online rounds (log_k of the AND tree's width). Measured: quicksort n = 65,536 P0 traffic 3.98 GB (k = 4) → 1.16 GB (k = 2), Q12 2.61 → 1.87 GB, with 65% / 25% more online exchanges. Must be the same on all parties |

At exit each party prints an `[=ASTRA]` line: windows, bytes received from P0, peak store, frames
used. P0 also prints the bytes it sent per gate kind (`sent by gate`), which shows where the
offline traffic goes. On P1, `[=PROFILE] Online/Offline` is the main thread's wall clock
outside/inside window loads.

## Tests

`test_astra_preproc` (pipeline: hooks across windows, freeing), `test_quicksort_astra` (MPI only:
P0 never receives, traffic independent of the data), plus `test_multi_and`, `test_shuffle`,
`test_primitives`, `test_ppa_rank_sort`, `test_sorting`, `test_fixed_point_ops` (truncation,
division, sorting and aggregation helpers on fixed-point values). Run them with several windows
(`-astra-window-mb 0`, `1`, `-1`), thread counts, `-astra-store disk` and `-astra-prefetch 1`.
