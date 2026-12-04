# Alpha-Mu Complete Implementation & M1 Max Master Performance Plan


**Target Platform:** Apple M1 Max (8 Performance cores + 2 Efficiency cores, 32 GB unified memory, 128-byte L1/L2 cache lines, ARM64 NEON, macOS Apple Clang + GCD).  
**Portability Policy:** Portability to non-Apple-Silicon architectures is explicitly **not** required for performance wins.  
**Priority Order:** 1. Correctness & thread safety → 2. Maximum M1 Max performance → 3. Readability & synchronized documentation.

---

## 1. Whole-Project Review Summary

### 1.1 What Is Working Well
- **Functional baseline (`v2.10.0`):** Alpha-Mu core semantics (Pareto fronts, `MaxMerge`, `MinProduct`, early/deep alpha-cuts, cut-on-win, root-cut, iterative deepening, staged world generation, plausibility weighting, PBN replay, and regression suite) are implemented and green.
- **DDS M1 Max path (`ABsearch_m1max.cpp` + compact 8-byte `moveType`):** Delivers −20.7% wall time vs. portable DDS baseline with flat IPC (~3.43).
- **Measurement discipline:** We have repeatable benchmarks, `getrusage` CPU time, Apple PMU hardware counters (`cycles`, `instructions`, `branch_mispred`, `l1d_miss_ld`, `l1d_miss_st`), and sanitizer targets (`asan`, `ubsan`, `tsan`).
- **Key lesson from the PMU ladder:** On M1 Max with `-O3 -flto`, **minimizing instruction count and avoiding abstraction overhead** beats speculative cache-layout tweaks. Every optimization must be measured before and after with wall time, CPU time, and exact correctness verification.

### 1.2 Critical Bottlenecks Discovered in Code Review
On the frozen real-board baseline (`play_board3_depth2_w32`: **22.39 s total**, **73% DDS leaves**, **24% world generation**, **3% alpha-mu tree**), direct inspection of `src/alpha_mu_*.cpp`, `src/alpha_mu_core.h`, and `src/SolveBoard.cpp` revealed **massive untapped speedups (10x–50x+ end-to-end)**:

1. **Single-threaded decision-point solver & serial DDS leaves (`src/alpha_mu_decision.cpp:489-545`, `src/alpha_mu_bridge.cpp:589-678`):**
   - `SolveAlphaMuDecisionPoint` runs 100% on 1 core (`ddsThreadId = 0`), leaving 7 P-cores + 2 E-cores idle.
   - `MakeBridgeDDSLeafFront` evaluates up to 64 active worlds **serially** on a single thread.
2. **PBN ASCII round-trip & unconditional `ostringstream` formatting per DDS leaf (`src/alpha_mu_bridge.cpp:646-662`):**
   - Every world at every leaf formats a binary world into an ASCII PBN string (`MakeDDSDealPBN`), passes it to `SolveBoardPBN` (which parses it right back into binary `deal`), and unconditionally constructs an `ostringstream` error tag even when `ret == RETURN_NO_FAULT`.
3. **Exact-score DDS (`target = -1`) instead of zero-window contract-target DDS (`src/alpha_mu_bridge.cpp:649`):**
   - Always calls DDS with `target = -1` (binary search over trick counts), even when evaluating contract-making objectives (IMPs / rubber / classic Cazenave–Legras–Ventos Alpha-Mu). Zero-window `target = neededTricks` is typically **3x–8x faster per leaf** and produces binary `{0, 1}` Pareto fronts that collapse dramatically.
4. **DDS Transposition Table thrashing across worlds:**
   - Solving world 0, world 1, …, world 31 sequentially on thread 0 invalidates/pollutes DDS's `TransTableL` between worlds. With 32 GB RAM and 8 P-cores, pinning worlds to worker threads (`worldIndex % numWorkers`, or per-world TT affinity) preserves DDS TT reuse across consecutive leaves of the same world.
5. **String-based `ParsedWorld` & heap-heavy `OutcomeVector` (`src/alpha_mu_core.h:233-237`, `src/alpha_mu_bridge.cpp:432-533`):**
   - `ParsedWorld` stores `std::string suits[4][4]`. Every `PlayBridgeMove` copies up to 64 worlds × 16 `std::string`s = **1,024 strings** per node, calls `LegalMovesInWorld` (allocating `std::vector<BridgeMove>`), scans linearly with `ContainsMove`, and mutates strings with `find`/`erase`.
   - `OutcomeVector` stores `std::vector<int> values`, causing heap allocations on every `MinWith`, `ParetoFront::Insert`, `MaxMerge`, and `MinProduct`.
   - `HashBridgeState` (`src/alpha_mu_core.cpp:146-203`) recomputes Zobrist hashes from scratch by scanning up to `64 × 4 × 4` strings per node instead of O(1) incremental XOR updates.
6. **No equivalent-card collapsing in `GenerateBridgeMoves` (`src/alpha_mu_bridge.cpp:489-512`):**
   - Adjacent/touching cards that are equivalent across all active worlds (e.g. `K, Q, J` or `7, 6, 5, 4, 3, 2`) are all searched as separate branches, multiplying the branching factor by **2x–4x per ply**.
7. **No internal move ordering & exact-only, depthless TT (`src/alpha_mu_core.h:2564-2588`, `src/alpha_mu_bridge.cpp:959-1027`):**
   - `BridgeTTEntry` lacks a `depth` field, forcing `tt.Clear()` on every iterative-deepening pass (`src/alpha_mu_decision.cpp:516`) and risking unsound hits if depth varies.
   - Internal Max/Min nodes have no move ordering (no TT best move, killer moves, or history heuristic).
   - Nodes pruned by alpha-cut or cut-on-win are never cached (no upper/lower-bound TT entries).
   - `BridgeTranspositionTable` is not thread-safe.
8. **Slow string-sorting world generation (`src/alpha_mu_bridge.cpp:1385-1412`):**
   - World generation consumes 24% of runtime on `play_board3_depth2_w32` and sorts candidates by full PBN string serialization (`O(n log n)` string formatting).

### 1.3 Correctness & Thread-Safety Defects to Fix First
| ID | Location | Issue | Fix |
|----|----------|-------|-----|
| **C1** | `src/alpha_mu_core.cpp:136-144` | Unsynchronized `static bool gZobristInitialized` data race | Replace with `std::call_once` |
| **C2** | `src/TransTableL.cpp:99` | Unsynchronized `static bool _constantsSet` data race | Replace with `std::call_once` |
| **C3** | `src/SolveBoard.cpp:73` | `START_THREAD_TIMER(thrId)` references undeclared `thrId` in `CopySolveSingle` | Pass/remove timer arg cleanly |
| **C4** | `src/SolveBoard.cpp:27, 62` | Unprotected global `paramType param` and `RecordRunError` races under concurrent batch calls | Make error recording atomic; guard/document or make batch state local |
| **C5** | `src/alpha_mu_core.h:2564-2571` | `BridgeTTEntry` omits search depth (`tricksRemaining`), forcing `tt.Clear()` per ID iteration | Add `uint8_t depth` + bound type to `BridgeTTEntry` and key/validate on probe |
| **C6** | `src/alpha_mu_core.h:143-155` | `WorldMask` silently truncates if `count > 64` | Assert/throw on overflow until Phase 6 widens world capacity |
| **C7** | `src/dds.h:119-127` | `moveType` 64-bit union CAS relies on layout/endianness without compile-time checks | Add `static_assert` for size, offsets, and little-endian ARM64 |
| **C8** | `src/Moves.h:21`, `src/TransTableL.h:25` | `using namespace std;` at header scope | Remove from headers; qualify types explicitly |
| **C9** | `src/Makefile:50` | `-ffast-math` enabled globally; can affect FP tie-breaking / `fabs` comparisons | Verify/replace with `-fno-math-errno -fno-trapping-math` if any FP instability occurs |

### 1.4 Build System & Packaging Gaps
- `src/Makefile` and `test/Makefiles/Makefile_Mac_clang` still compile with `-std=c++11`, while `src/CMakeLists.txt` declares C++17 (and is docs-only).
- Legacy `src/Makefiles/Makefile_Mac_clang_static` and `Makefile_Mac_clang_shared` lack M1 Max flags and `ABsearch_m1max.cpp`.
- The `alpha_mu` CLI binary is still built inside `test/Makefiles/Makefile_Mac_clang` alongside test binaries rather than as a first-class production target (`bin/alpha_mu` + `libdds.so` / `libalphamu.a`).
- PGO targets exist in top-level `Makefile` but need to be wired to train on the actual `alpha_mu` real-hand workload.

---

## 2. Execution Plan (Phased, Verified, Incremental)

Every phase follows the strict engineering loop:
1. **Baseline measurement** (wall time, CPU time, PMU counters where relevant, regression pass).
2. **Implement** cleanly with zero UB and full thread safety.
3. **Verify correctness:** `make check`, differential oracle against DDS/serial reference, plus `asan`/`ubsan`/`tsan` lanes for any memory or concurrency change.
4. **Measure & record:** Log exact before/after metrics in `docs/performance-log.md`. Revert any change that regresses performance.
5. **Document:** Update Doxygen comments and architecture docs (`docs/alpha-mu-architecture.md`, `docs/alpha-mu-dataflow.md`, `docs/data-structures.md`) in the same commit.

---

### Phase 0: Correctness, Thread-Safety & Hygiene Hardening (Prerequisite)
**Goal:** Eliminate all known data races, latent compile bugs, and TT soundness gaps before introducing parallel search and low-level data structure rewrites.

- **Changes:**
  - Fix **C1–C8** from Section 1.3 (`std::call_once` for `InitZobrist` and `TransTableL::_constantsSet`; fix `SolveBoard.cpp:73`; atomic error recording in `SolveBoard.cpp`; add `uint8_t depth` and `TTBoundType` to `BridgeTTEntry`; add `WorldMask` overflow check; add `static_assert`s on `moveType`; remove `using namespace std;` from `Moves.h` and `TransTableL.h`).
  - Add a TSan unit test exercising concurrent `InitZobrist()`, concurrent `SolveBoard()` across 8 workers, and concurrent `BridgeTranspositionTable` probes (preparing for Phase 2/4).
  - Standardize C++ standard to `-std=c++17` (or `-std=c++20` after verifying zero regression vs C++11 on `perf-bench`—we previously saw a slowdown when migrating headers/assertions, so verify compiler-flag-only bump in isolation!).
- **Verification:** `make check`, `make asan-build`, `make tsan-build`, `make ubsan-build`, `make perf-bench` (confirm neutral performance).
- **Definition of Done:** Zero sanitizer warnings, zero data races, `BridgeTTEntry` depth-checked, all existing tests green.

---

### Phase 1: Eliminate Leaf-Call Overhead & Parallelize DDS Leaves Across All 8 P-Cores
**Goal:** Attack the **73% DDS-leaf bottleneck** immediately for a projected **5x–7x wall-clock speedup** on single-hand decision-point solving (`play_board3_depth2_w32`: ~22.4 s → ~3–4 s).

- **Changes:**
  1. **Direct binary `deal` construction (`src/alpha_mu_bridge.cpp`):**
     - Replace `MakeDDSDealPBN` + `SolveBoardPBN` with `MakeDDSDeal` (populates `deal.remainCards[4][4]` directly) + `SolveBoard(...)`.
     - Guard `ostringstream ddsTag` construction strictly behind `if (ret != RETURN_NO_FAULT)`.
     - Guard `steady_clock::now()` timing calls behind `if (context.benchmarkProgress != nullptr)`.
  2. **Parallel GCD leaf evaluation with world-to-thread TT affinity (`src/alpha_mu_bridge.cpp`, `src/alpha_mu_decision.cpp`):**
     - When `active.size() > 1` and `SolveAlphaMuDecisionPoint` (or `MakeBridgeDDSLeafFront`) runs with parallel workers enabled, dispatch active worlds across up to **8 P-cores** using Apple GCD (`dispatch_apply` on `QOS_CLASS_USER_INITIATED` queue — avoiding E-core stragglers on M1 Max!).
     - **World-to-worker pinning:** Assign each worker `wId ∈ [0, numWorkers)` a deterministic partition of `active` worlds (`worldIndex % numWorkers == wId`) using its dedicated `ddsThreadId = wId`. Because the same world always maps to the same DDS thread, DDS's per-thread `TransTableL` retains useful transpositions for that world across leaves!
     - Ensure `SetMaxThreads(8)` (or configurable P-core count) is initialized once cleanly with `TransTableL` sized appropriately for 32 GB RAM (benchmark `512 MB` and `768 MB` per thread = 4–6 GB total across 8 threads).
  3. **Cache single-world DDS leaf scores (`BridgeDDSLeafCache`):**
     - Inside an alpha-mu search, different branches often reach the exact same `(worldIndex, remainingCards, trickState, playerToMove)` at a leaf. A lightweight per-worker or sharded cache keyed by `(worldIndex, singleWorldHash)` avoids redundant `SolveBoard` calls completely!
- **Verification:**
  - Exact bit-for-bit match of `ParetoFront`, `chosenMove`, `mu`, and `ddsBestScore` against serial reference across all boards in `alpha_mu_play.txt` and `list9.txt`.
  - TSan pass with 8 GCD workers.
  - Benchmark `play_board3_depth2_w32` and `list9.txt` depth 2; record in `docs/performance-log.md`.
- **Definition of Done:** 100% exact equivalence with serial baseline, TSan clean, ≥4x wall-clock speedup on multi-world decision points.

---

### Phase 2: Bitboard Worlds, Fixed-Size NEON Pareto Fronts & Incremental Zobrist
**Goal:** Eliminate all heap allocations and string operations in the alpha-mu tree and world generator (attacking the **24% world-gen bottleneck** and making the alpha-mu tree **10x–30x faster** so deeper searches at depths 3–5 become practical).

- **Changes:**
  1. **Bitboard `BridgeWorld` (`uint16_t hand[4][4]` — 32 bytes, zero heap):**
     - Replace `ParsedWorld` (`std::string suits[4][4]`) inside `BridgeState` and world generation with `struct alignas(32) CompactWorld { uint16_t suit[4][4]; };` (identical bit layout to DDS `remainCards[4][4]`, bits 2..14 = ranks 2..A).
     - Keep PBN parsing/formatting strictly at the I/O boundary (`ParsePBNWorld` → `CompactWorld`, `FormatCompactWorld` → PBN string).
     - `MakeDDSDeal` becomes a 32-byte copy; `WorldCanPlayMove` and `RemoveCardFromWorld` become 1–2 bitwise ops; `GenerateBridgeMoves` becomes a bitwise OR over active worlds (zero `std::vector` per world, zero linear `ContainsMove`).
     - Replace PBN-string sorting in `SelectDeterministicWorldIndices` (`src/alpha_mu_bridge.cpp:1385-1412`) with lexicographical `memcmp`/64-bit integer comparison on `CompactWorld` (eliminating 24% world-gen bottleneck!).
  2. **Fixed-size, stack-allocated, ARM64 NEON `OutcomeVector` (`src/alpha_mu_core.h`):**
     - For `N ≤ 64` worlds with trick counts in `[0..13]`:
       ```cpp
       struct alignas(64) OutcomeVector {
         uint64_t validBits;
         uint8_t count;
         uint8_t values[64]; // 0..13 tricks (or 0/1 in contract-target mode)
       };
       ```
     - Zero heap allocations! Fits in 2 cache lines (128 bytes total on M1 Max).
     - Implement M1 Max **ARM64 NEON** kernels (`#include <arm_neon.h>`):
       - `Dominates(a, b)`: 4× `vcgeq_u8` + `vandq_u8` + `vminvq_u8` (evaluates all 64 worlds in ~4 instructions!).
       - `MinWith(a, b)`: 4× `vminq_u8` with mask blend `vbslq_u8` (~6 instructions!).
       - `Mean()`: 4× `vaddlvq_u8` (~5 instructions!).
     - In `ParetoFront::Insert`, use in-place swap-remove instead of allocating a temporary `vector<OutcomeVector> kept` on every insert.
  3. **Incremental O(1) Zobrist hashing (`src/alpha_mu_core.cpp`, `src/alpha_mu_bridge.cpp`):**
     - Store `uint64_t zobristHash` inside `BridgeState` and update it incrementally via XOR in `PlayBridgeMove` (XOR out played card per active world, XOR trick/player/maxTricksWon changes) instead of rescanning all `64 × 4 × 4` hands from scratch.
     - Add `#ifndef NDEBUG` assertion verifying incremental hash == full recomputed hash on every node in debug builds.
- **Verification:**
  - Debug build verifies incremental Zobrist == full Zobrist on 100% of nodes.
  - Microbenchmark NEON `OutcomeVector` vs scalar; confirm lower instruction count via PMU.
  - Full regression suite + `play_board3_depth2_w32` benchmark (world-gen time should drop from ~5.4 s to <0.5 s).
- **Definition of Done:** Zero heap allocations in `OutcomeVector`, `CompactWorld`, and `GenerateBridgeMoves`; exact regression match; world-gen and tree-search speedups logged.

---

### Phase 3: Algorithmic Completeness — Contract-Target Mode, Card Equivalence & Search Pruning
**Goal:** Complete every algorithmic optimization from Cazenave, Legras & Ventos (*Alpha-Mu* and *Optimising AlphaMu*) for maximum search depth and pruning power.

- **Changes:**
  1. **Contract-Target (Win/Loss) Objective Mode alongside Exact-Tricks Mode:**
     - Add `AlphaMuObjective { EXACT_TRICKS, CONTRACT_TARGET }` and `int contractTargetTricks` to `AlphaMuDecisionPointRequest` and `BridgeState`.
     - In `CONTRACT_TARGET` mode:
       - Call DDS with zero-window `target = max(0, contractTargetTricks - state.maxTricksWon)` (`solutions = 1`), returning `1` if `best >= target`, else `0`.
       - **Bitmask fast path for binary `OutcomeVector`:** When outcomes are `{0, 1}`, a vector is a single `uint64_t winBits` (+ `validBits`). `Dominates` is `((a.winBits & b.winBits) == b.winBits)`, `MinWith` is `a.winBits & b.winBits`, `WinsAll(u)` is `((winBits & u) == u)` — **1 CPU cycle each**, and Pareto fronts shrink drastically!
       - Early terminal cut: if `state.maxTricksWon >= contractTargetTricks`, immediately return all-wins without calling DDS; if `state.maxTricksWon + remainingTricks < contractTargetTricks`, immediately return all-losses!
  2. **Equivalent-Card Collapsing in `GenerateBridgeMoves` (`src/alpha_mu_bridge.cpp`):**
     - Two cards `r1 > r2` of the same suit held by `playerToMove` are equivalent if, in **every active world** where either is held, both are held by `playerToMove` and no unplayed rank strictly between `r1` and `r2` is held by any *other* seat (and neither breaks a trick-winning distinction in the current trick).
     - Collapse equivalence classes to a single canonical representative card (highest rank in the sequence) before expanding children.
     - **Impact:** Cuts branching factor by **2x–4x per ply** with zero loss of exactness!
  3. **Internal Move Ordering (Max & Min Nodes):**
     - Order moves at internal nodes using:
       1. TT best move (stored in `BridgeTTEntry`),
       2. Killer moves per ply (2 slots per depth),
       3. History heuristic (`history[seat][suit][rank]`),
       4. Bridge tactical heuristics (winning the current trick cheaply on 4th hand, high honours / short-suit leads at trick start).
     - Better move ordering triggers early alpha-cuts and cut-on-win dramatically earlier.
  4. **Transposition Table Bounds & Depth Reuse across Iterative Deepening:**
     - Store `uint8_t depth`, `uint8_t boundType` (`EXACT`, `LOWER_BOUND` from Max cut-on-win, `UPPER_BOUND` from Min alpha-cut), and `BridgeMove bestMove` in `BridgeTTEntry`.
     - Remove `tt.Clear()` between iterative-deepening passes (`src/alpha_mu_decision.cpp:516`) so shallower depths seed move ordering and exact terminal subtrees persist across iterations!
     - Use 4-way set-associative bucketed TT (aligned to 128-byte M1 Max cache lines) with depth-preferred replacement.
- **Verification:**
  - Differential tests proving equivalent-card collapsing produces identical `rootFront` and `mu` to uncollapsed search on all regression boards.
  - Differential tests proving `CONTRACT_TARGET` mode matches thresholding `EXACT_TRICKS` mode on all test boards.
  - Benchmark depth 2, depth 3, and depth 4 on `alpha_mu_play.txt` and `list9.txt`; log node-count reduction, leaf-call reduction, and wall-time speedup.
- **Definition of Done:** All Cazenave/Legras/Ventos optimizations implemented, differentially verified, and documented in `docs/alpha-mu-invariants.md` and `docs/alpha-mu-architecture.md`.

---

### Phase 4: Multi-Core Parallel Alpha-Mu Tree Search (M1 Max 8 P-Cores + 32 GB RAM)
**Goal:** Parallelize not only DDS leaves (Phase 1) but also the alpha-mu search tree itself (root-move parallelism + Young Brothers Wait / Lazy SMP), with a lock-free / striped `BridgeTranspositionTable` sized for 32 GB RAM.

- **Changes:**
  1. **Thread-Safe Sharded / Striped `BridgeTranspositionTable`:**
     - Partition TT into 64–256 cache-line-aligned shards (`alignas(128)`) with lightweight per-shard spinlocks (`os_unfair_lock` on macOS — ~10 ns uncontended!) or atomic bucket versioning.
     - Default size tuned for 32 GB M1 Max (e.g. 128–256 MB default, runtime-configurable via `ALPHA_MU_TT_MB` up to several GB).
  2. **Parallel Root Search with Young Brothers Wait Concept (YBWC):**
     - Search the **first** (PV / best-ordered) root move first using all 8 P-cores on its DDS leaves (Phase 1), establishing a strong root `ParetoFront` and `alpha` bound.
     - Then search remaining root moves in parallel across P-cores (`dispatch_apply` with `QOS_CLASS_USER_INITIATED`), sharing the incumbent root front (atomic/locked max-merge) so sibling root workers benefit from early/deep alpha-cuts and root-cut!
     - Prevent thread oversubscription: use a single global M1 Max worker budget (`maxWorkers = 8` P-cores; optionally benchmark 8 P-cores vs 10 P+E cores) so root parallelism and leaf parallelism compose cleanly via a work-stealing / GCD task pool rather than spawning `8 × 8 = 64` threads.
  3. **Per-Worker DDS Thread Affinity & Memory Tuning:**
     - Benchmark DDS `TransTableL` sizes (`320 MB`, `480 MB`, `640 MB`, `1024 MB` per worker on 8 workers = 2.5–8 GB of the 32 GB RAM) specifically on the real multi-world alpha-mu workload.
- **Verification:**
  - TSan clean under 8-worker parallel root + leaf search.
  - Deterministic tie-breaking: parallel search produces the exact same `chosenMove` and `rootFront` as serial search.
  - Scaling benchmark: measure 1, 2, 4, 8, and 10 workers on depth 2, 3, and 4.
- **Definition of Done:** Near-linear scaling up to 8 P-cores, zero oversubscription, TSan clean, deterministic results.

---

### Phase 5: M1 Max DDS Deep-Dive & PGO/LTO Pipeline
**Goal:** Re-profile DDS hot paths *inside the new parallel, bitboard, zero-window alpha-mu workload* and apply targeted M1 Max-only optimizations + automated PGO.

- **Changes:**
  1. **Re-profile with Apple `sample` / Instruments + PMU counters** on the post-Phase-4 alpha-mu workload (profiling on the real workload matters because zero-window `target >= 0` changes DDS's hot-path profile vs `target = -1`).
  2. **DDS TransTableL M1 Max tuning:**
     - Align `distHashType` buckets to 128-byte M1 Max cache lines where PMU confirms reduced L1D/L2 misses without instruction growth.
     - Evaluate `__builtin_prefetch` on TT bucket lookup before linear scan.
     - Evaluate avoiding unnecessary TT resets (`mode = 1` vs persistent per-world TT handle) when alpha-mu queries the same world at successively deeper tricks.
  3. **Automated Alpha-Mu PGO Build (`make pgo-alpha-mu`):**
     - Train Apple Clang `-fprofile-instr-generate` on a representative mix of `alpha_mu_play.txt` + `list9.txt` (both `CONTRACT_TARGET` and `EXACT_TRICKS` modes), merge with `xcrun llvm-profdata`, and rebuild both `libdds.so` and `alpha_mu` with `-fprofile-instr-use` + `-flto=full` + `-mcpu=apple-m1`.
     - Verify whether `-mcpu=apple-m1` + `-flto=full` + PGO beats non-PGO on wall time and PMU cycles.
- **Verification:** PMU ladder comparison (cycles, instructions, IPC, branch mispred, L1D misses), `make check`, `docs/performance-log.md` update.
- **Definition of Done:** Measurable net wall-time and CPU-time win verified by PMU counters, reproducible via a single `make` target.

---

### Phase 6: Complete Alpha-Mu Usability, >64 World Support & Production Packaging
**Goal:** Close the remaining gaps between "engine prototype/test harness" and a **complete, standalone, production-grade Alpha-Mu post-mortem bridge analyzer**.

- **Changes:**
  1. **>64 World Support (128/256 Worlds):**
     - Generalize `WorldMask` and `OutcomeVector` via a compile-time/template capacity (`MAX_WORLDS = 64` fast path, `128` / `256` extended path using `uint64_t bits[2]` / `bits[4]` with NEON loops), removing the hard 64-world ceiling cleanly without slowing down the ≤64-world fast path.
  2. **First-Class Production Build & CLI (`bin/alpha_mu`):**
     - Move the `alpha_mu` CLI entry point out of `test/` into `src/alpha_mu_main.cpp` (or `apps/alpha_mu_cli.cpp`), built directly by top-level `Makefile` into `build/alpha_mu` (cleanly separated from `test/alpha_mu_tests`).
     - Support complete PBN post-mortem CLI workflow:
       - Read any standard PBN file (single board or multi-board match),
       - Accept contract/objective (`--objective contract|tricks`, `--target N`),
       - Accept external auction/inference constraints (JSON or CLI flags: HCP ranges, shape/hand-type, suit min/max lengths, plausibility weights),
       - Support time budget (`--time`), depth (`--depth`), world count (`--worlds`), worker count (`--workers`),
       - Output human-readable bridge post-mortem report (recommended line, `mu` / win probability, comparison with actual played card and double-dummy best play, world breakdown) **and** optional structured JSON (`--json`).
  3. **Build System Unification:**
     - Clean up legacy Mac Makefiles or align them with `src/Makefile` so there is one authoritative M1 Max build definition; align `CMakeLists.txt` C++ standard and targets so CLion indexing, debugging, and Doxygen stay 100% in sync.
- **Verification:** End-to-end CLI integration tests on real PBN files (both full hands and partial hands), JSON schema checks, 128-world regression tests, `make docs` Doxygen build with zero warnings.
- **Definition of Done:** Standalone `build/alpha_mu` binary works out-of-the-box on real PBN files, supports >64 worlds, full test suite green, zero Doxygen warnings.

---

### Phase 7: Documentation, Readability & Final Acceptance Audit
**Goal:** Ensure every optimization, data structure, concurrency invariant, and algorithm is crystal clear to both a bridge player and a C++ performance engineer.

- **Changes:**
  - Update `docs/alpha-mu-architecture.md`, `docs/alpha-mu-dataflow.md`, `docs/alpha-mu-invariants.md`, `docs/data-structures.md`, and `docs/performance-log.md` with final architecture diagrams (Mermaid/GraphViz), NEON/bitboard memory layouts, concurrency model, and full before/after performance charts.
  - Ensure all new functions/structs have Doxygen docstrings explaining *why* (including paper references to Cazenave, Legras & Ventos and M1 Max hardware rationale).
  - Run full acceptance gate: `make check`, `make check-slow`, `make asan-build`, `make ubsan-build`, `make tsan-build`, `make docs`, and final M1 Max benchmark tag.

---

## 3. Summary of Expected & Measured Impact by Phase

| Phase | Primary Focus | Status & Measured / Expected Impact | Risk |
|---|---|---|---|
| **Phase 0** | Correctness, races, TT depth, C++17 | **Completed & Verified** — ASan/UBSan/TSan clean across `regression_api` + 96-test `alpha_mu` suite | Low |
| **Phase 1** | Binary DDS API + 8 P-core GCD leaves + leaf cache + TT affinity | **Completed & Verified** — **4.95x** DDS leaf speedup (`16.45 s` → `3.32 s` on `play_board3_depth2_w32`) | Low–Med |
| **Phase 2** | Bitboard `FastBridgeState` + NEON `OutcomeVector` + O(1) Zobrist + fast world sort | **Completed & Verified** — **8.70x** world-gen (`5.37 s` → `0.62 s`), **6.48x** tree (`0.56 s` → `0.087 s`), **5.52x** end-to-end (`22.39 s` → `4.06 s`) | Medium |
| **Phase 3** | Contract-target zero-window DDS + card equivalence + move ordering + TT bounds | **Completed & Verified** — **−48.9% nodes / −56.0% leaves** (`3.29 s` median, `2.09 s` search) in `EXACT_TRICKS`; **−71.1% nodes / −75.5% leaves / 13.24x end-to-end speedup** (`1.69 s` median, `0.99 s` search) in `CONTRACT_TARGET` on `play_board3_depth2_w32`; depth 4 in `0.18 s` | Medium |
| **Phase 4** | Parallel alpha-mu tree (YBWC) + 256-shard TT + unified P-core worker budget + 32 GB RAM tuning | **Completed & Verified** — **26.08x** end-to-end (`0.858 s` median, **`0.247 s` search = 68.9x faster search**) in `EXACT_TRICKS` and **29.59x** end-to-end (`0.757 s` median, **`0.150 s` search = 113.6x faster search**) in `CONTRACT_TARGET` on `play_board3_depth2_w32`; **25.7x** depth-3 speedup (`7.63 s` → `0.297 s` search on `play_board3` d3 w32); depth 4 w32 in `0.479 s` search | Med–High |
| **Phase 5** | M1 Max DDS 64-slot `DealTableSlot`/`slotAggr` cache + 32B `relRanksType` + `alignas(128) distHashType`/prefetch + GCD world pipeline + NEON `MakeBinary` + PGO (`make pgo-alpha-mu`) | **Completed & Verified** — **74.97x** end-to-end (`22.392 s` → **`0.299 s`** subprocess median; **`0.270 s`** internal total) and **376x–468x faster search** (`17.02 s` → **`0.045 s` `EXACT_TRICKS` / `0.036 s` `CONTRACT_TARGET`**) on `play_board3_depth2_w32`; **3.8x faster world-gen** (`0.848 s` → **`0.223 s`**); **depth 4 w64** search **`0.203 s`** (`EXACT_TRICKS`) & **`0.129 s`** (`CONTRACT_TARGET`); **depth 5 w64** contract in **`1.300 s`** (`3.89` IPC); **depth 6 w64** contract in **`6.23 s`**; pure DDS `list100` **`0.53 s`** (−13.6% instructions with PGO) | Low–Med |
| **Phase 6** | >64 worlds (256-world `FastBridgeEngine<64\|256>`, `alignas(128)` zero-heap 4×/16× NEON `OutcomeVector`, 256-slot DDS `DealTableSlot`/`slotAggr` cache, stratified sampling) + standalone `build/alpha_mu` CLI + RFC 8259 `--json` & `--constraints-json` + multi-board PBN + build unification | **Completed & Verified** — Zero-overhead `<= 64`-world template fast path (`FastBridgeEngine<64>` cut `play_board3_depth2_w32` search from `0.099 s` → **`0.067 s`** non-PGO, −32% vs unspecialized 256-world state); **128 worlds d2** in **`0.249 s` search** (`0.507 s` total); **256 worlds d2** in **`0.330–0.411 s` search** (`0.583–0.669 s` total) with zero DDS slot thrashing; standalone `build/alpha_mu` CLI + `--json` + `--constraints-json` + multi-board PBN + unified `src/CMakeLists.txt` & legacy Mac Makefiles; `make check` + all 100 `alpha_mu` tests green | Low |
| **Phase 7** | Docs, Mermaid diagrams, Doxygen (0 warnings), full sanitizer & acceptance gate, final PGO + Full LTO scaling ladder | **Completed & Verified** — Updated `alpha-mu-architecture.md`, `alpha-mu-dataflow.md` (with Mermaid diagrams), `alpha-mu-invariants.md`, `data-structures.md`, `alpha-mu-guide.md`, and `performance-log.md`; fixed Doxygen LaTeX hang and verified `make docs` builds cleanly in `2.4 s` with **0 warnings**; verified `make check`, `make perf-check`, `make perf-bench`, `make pgo-alpha-mu`, standalone `./build/alpha_mu` JSON/multi-board CLI, CMake Release build, and ASan/UBSan/TSan (including 8-worker 128-world TSan solve) all 100% green; final PGO + LTO scaling ladder verified from `d=2` (`0.292 s` exact / `0.267 s` contract) through `d=6` (`7.27 s`, 8.53M nodes) and `256` stratified worlds (`0.638 s` d2 exact / `0.725 s` d3 contract) | Low |

**Project Status:** **All Phases (0–7) Completed & Verified.**
