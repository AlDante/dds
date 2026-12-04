# Alpha-Mu Algorithm and Invariants Reference

## Purpose

This document consolidates the algorithm references, code invariants, and
module-to-paper mappings for the alpha-mu implementation. It serves developers
who need to modify the engine, understand its correctness properties, or trace
implementation choices back to the published papers.

For the bridge-player-oriented explanation, see
[alpha-mu-guide.md](alpha-mu-guide.md).

## Paper references

The implementation follows two papers:

1. **The original alpha-mu paper** introduces the imperfect-information search
   model: sampled possible worlds, outcome vectors, Pareto fronts, Max-node
   union backup, Min-node product/min backup, and the mu decision criterion.

2. **The optimization paper** adds useful-world maintenance, zero-world and
   single-world cuts, optimistic completion, early cut, deep alpha cut,
   cut-on-win, root cut in iterative deepening, and exact-front TT reuse
   semantics.

## Module-to-concept mapping

| Module file | Paper concept | Responsibility |
| --- | --- | --- |
| `alpha_mu_core.h` | All shared types | Defines `WorldMask`, `OutcomeVector`, `ParetoFront`, `BridgeState`, `TranspositionTable`, `BridgeSearchStats`, `AlphaMuSolveResult`, and all bridge-search entry points |
| `alpha_mu_core.cpp` | Bridge search + TT + solve orchestration | `SearchBridgeStateInternal`, `MakeBridgeDDSLeafFront`, TT storage/lookup, iterative deepening, root-cut logic |
| `alpha_mu_front.cpp` | Fronts and toy search | `ParetoFront` insert/merge/product/min, `SearchToy`, optimistic completion, outcome-vector operations |
| `alpha_mu_worlds.cpp` | World construction | `ConstructCandidateWorldsFromHistory`, `GeneratePossibleWorlds`, staged filtering pipeline, follow-suit inference, bidding narrowing |
| `alpha_mu_bridge.cpp` | Bridge state and legality | `MakeBridgeState`, `ApplyBridgeMove`, `GenerateBridgeMoves`, bridge-state serialization, DDS leaf handoff |
| `alpha_mu_decision.cpp` | Decision-point analysis | `SolveDecisionPoint`, information-state assembly, world pipeline, comparison reporting |
| `alpha_mu_reporting.cpp` | Output formatting | Decision report printing, root summary, per-world explanation, machine-readable log lines |
| `alpha_mu_support.cpp` | CLI and configuration | Parallel-mode naming, executable path, option parsing support |
| `alpha_mu_tests.h/.cpp` | Regression bundles | `RunDefaultTestSuite`, `RunBridgeDDSTestSuite`, individual semantic-gate regressions |
| `alpha_mu.cpp` | CLI entry point | Command parsing, mode dispatch, benchmark runner |

## Core data structures

### `WorldMask`

A 4-word (`uint64_t words[4]`, `kMaxWorlds = 256`) bitmask representing a subset
of possible worlds. Each bit position corresponds to one world in the compacted
world vector. Single-word fast paths run whenever `count <= 64`, while `65..256`
world sets use all four 64-bit words.

**Invariant**: `count <= WorldMask::kMaxWorlds` (`256`), and all bits at
positions `>= count` are always zero.

### `OutcomeVector`

A stack-allocated `alignas(128)` per-world outcome array (`int8_t values[256]`)
with a 4-word `WorldMask valid` and a 4-word `WorldMask winMask`. In
`EXACT_TRICKS` mode, `values[i]` holds the exact number of tricks Max makes in
world `i` (accelerated by 4-vector `<=64` or 16-vector `>64` ARM64 NEON
`int8x16_t` kernels). In `CONTRACT_TARGET` mode (`isBinary == true`), `winMask`
records which worlds achieve `contractTargetTricks`, enabling branchless 1-word
or 4-word bitwise `Dominates`, `MinWith`, `RestrictToUseful`,
`CompleteOptimistically`, `UsefulWorlds`, `WinsAll`, and `Mean` operations
alongside synchronized `values`.

**Invariant**: every set bit in `valid` must correspond to an active world in
the enclosing search state, and `winMask` is always a subset of `valid`.

### `ParetoFront`

An ordered collection of non-dominated `OutcomeVector` entries. No entry in
the front is dominated by any other entry. Insertion tests dominance and removes
newly dominated entries.

**Invariant**: after every insert or merge operation, no pair of entries in the
front has one dominating the other on all valid worlds simultaneously.

### `BridgeState`

The full state for one bridge-backed alpha-mu search node: the set of worlds,
each world's card distribution, the current trick state, the active-world mask,
the payoff `objective` (`ALPHA_MU_OBJECTIVE_EXACT_TRICKS` or
`ALPHA_MU_OBJECTIVE_CONTRACT_TARGET`), and `contractTargetTricks`. Internally,
search compiles `BridgeState` into template-specialized `FastBridgeEngine<64>`
(`<= 64` worlds) or `FastBridgeEngine<256>` (`65..256` worlds) with identical
mathematical semantics.

**Invariant**: `worlds.size()` must match `possibleWorlds.count`, `count <= 256`,
and `activeWorlds` must be a subset of the compacted world vector indices.

### `BridgeTranspositionTable`

A thread-safe, 256-shard, 4-way set-associative transposition table structured as
128-byte Apple Silicon cache-line-aligned `BridgeTTBucket` buckets (`4 × 32`-byte
`BridgeTTEntry` ways, `128 MB` default via `ALPHA_MU_TT_MB`), keyed by
`(hash, worldMaskHash)` (including `contractTargetTricks` in Zobrist hashing when
in `CONTRACT_TARGET` mode) with `depth`, `generation`, `TTBoundType`
(`TT_BOUND_EXACT`, `TT_BOUND_LOWER`, `TT_BOUND_UPPER`, `TT_BOUND_MOVE_ONLY`), and
`bestMove`. Each shard owns an `alignas(128)` `AlphaMuSpinLock` (`os_unfair_lock`
on macOS) and a `std::deque<ParetoFront>` pool, so concurrent `ProbeCopy` and
`StoreWithMove` calls copy payloads by value under the shard lock with zero
reference invalidation.

**Invariant**: `TT_BOUND_EXACT` entries are stored only when all children were
evaluated without non-exact cuts; `TT_BOUND_LOWER` (from Max cut-on-win on an
exact winning child) and `TT_BOUND_UPPER` (from Min alpha-cut on upper-sound
children with full active-world validity) are reused only when depth matches,
`enableAncestorCuts` is active, and the bound proves a cut under the current
context. Under YBWC parallel root search (`SharedRootFrontBound`), a young-brother
candidate move preceding the incumbent best move under `BridgeMoveLess` requires
`StrictlyDominatesFront` (rather than weak `DominatesFront`) to prune, preserving
deterministic tie-breaking, and Min nodes cutting against `SharedRootFrontBound`
materialize local optimistic values across all reachable `usefulWorlds` so
ancestor `MinWith` backups never mistake pruned worlds for impossible worlds.
`TT_BOUND_MOVE_ONLY` entries supply internal move ordering across iterative
deepening without returning a cached front.

## Bridge-search invariants

These invariants are documented in the completion plan (Stage 0 / S0.2) and
enforced by debug-only assertions.

### 1. World-mask consistency

- `BridgeState.worlds.size()` == `BridgeState.possibleWorlds.count`
- The active-world mask never mentions a world outside the compacted vector
- Any bridge search state fits within the 256-world `WorldMask` representation

### 2. Partial-trick consistency

- `currentTrick` and `currentTrickPlayers` remain aligned
- The partial trick never contains more than one card per seat
- `leadSuit`, `trickLeader`, and `playerToMove` stay consistent with the
  current partial trick

### 3. Sparse-front validity

- Every front returned from bridge search uses the same world count as the
  searched state
- Every outcome vector in that front uses the same world count
- Every valid-world bit in those vectors refers to an active world

### 4. TT exactness assumptions

- The bridge TT stores exact fronts (`TT_BOUND_EXACT`) and validated cut bounds
  (`TT_BOUND_LOWER`, `TT_BOUND_UPPER`, `TT_BOUND_MOVE_ONLY`) keyed by full state
  hash, active-world mask hash, depth, and generation.
- `TransTableL` cross-leaf retention inside `SolveBoardInternal` only preserves
  existing DDS TT entries when `sameWorldDeal || (sameCards * 2 >= cardCount)`
  and `prevWasMidTrick == isMidTrick` (never mixing mid-trick and trick-boundary
  evaluations or unrelated deals).

### 5. DDS leaf legality & 256-slot table cache

- DDS leaf handoff only occurs on legal bridge states via direct binary `deal`
  construction (`MakeFastDDSDeal`), bypassing PBN serialization/parsing.
- Normalized remaining seat counts agree across all four seats once the
  current partial trick is accounted for.
- Each DDS worker thread's 256-slot `DealTableSlot` cache and `TransTableL::slotAggr[256]`
  are keyed by `(trump, suitBitmasks[4])` and invalidated cleanly on
  `TransTableL::ResetMemory()` / `ThreadData::Reset()`.

## Optimization-paper feature status

| Feature | Bridge search | Notes |
| --- | --- | --- |
| World masks | Implemented | Core set representation |
| Outcome vectors | Implemented | Shared front representation |
| Pareto fronts | Implemented | Shared Max/Min front operations |
| Max-node union | Implemented | Used directly in bridge search |
| Min-node product/min | Implemented | Used directly in bridge search |
| Useful-world maintenance | Implemented | Min-node shrinks live useful-world mask |
| Zero-world cut | Implemented | Applied against effective useful-world mask |
| Single-world cut | Implemented | Collapses to exact DDS-backed single-world front |
| Optimistic completion | Implemented | Default decision-point / root-report path now enables ancestor-front comparison; explicit conservative contexts remain available for exact regressions |
| Early cut | Implemented | Default decision path now uses nearest-ancestor early cut with exact-only TT storage |
| Deep alpha cut | Implemented | Default decision path now applies deep alpha cuts against earlier ancestor Max fronts |
| Cut-on-win | Implemented | Max-node stops once a child front wins in every useful world (`TT_BOUND_LOWER` cached) |
| Root cut | Implemented | Default decision-point / root-report iterative deepening now applies root-cut on stable root mu |
| Exact & bounded TT reuse | Implemented | 4-way 128-byte-aligned TT retains entries across ID depths with `EXACT`, `LOWER`, `UPPER`, and `MOVE_ONLY` semantics |
| Contract-target objective | Implemented | Zero-window DDS (`target >= 1, solutions = 1`), early win/loss cuts, and 64-bit `winBits` binary fronts |
| Equivalent-card collapsing | Implemented | Collapses ranks with identical active-world ownership and zero intervening unplayed/current-trick ranks |
| Internal move ordering | Implemented | Orders internal Max/Min moves by TT `bestMove`, per-ply killer moves, history heuristic, and tactical card ranks |
| DDS-backed leaf evaluation | Implemented | Direct binary `SolveBoard` oracle with 256-stripe `BridgeDDSLeafCache` and 8-P-core GCD dispatch |
| Bridge root reporting | Implemented | Practical reporting present |

## Search-control flow

1. **Entry**: `SolveAlphaMu` or `SolveDecisionPoint` called with a bridge
   information state
2. **World construction**: `ConstructCandidateWorldsFromHistory` generates
   candidates, then `BuildDecisionWorldPipeline` applies staged filtering
3. **State assembly**: `MakeBridgeStateFromInformationState` compacts surviving
   worlds into a `BridgeState`
4. **Iterative deepening**: search runs at increasing depths, applying root-cut
   when the root mu stabilizes
5. **Bridge search**: `SearchBridgeStateInternal` recursively explores
   Max/Min nodes, applying front operations and cuts
6. **DDS leaf calls**: `MakeBridgeDDSLeafFront` converts leaf positions to
   `SolveBoardPBN` calls and constructs leaf fronts from exact DDS results
7. **TT interaction**: exact fronts are stored; on TT hit, the stored front
   is returned without re-searching
8. **Root reporting**: the root front yields per-child outcome vectors,
   mu values, and the recommended move

## Semantic-gate regressions

The following regressions must stay green before and after every change:

- `bridge move generation OK`
- `bridge search control OK`
- `bridge deep alpha cut OK`
- `bridge root reporting OK`
- `partial-information world generation OK`
- `follow-suit narrowing in partial information OK`
- `end-to-end alpha-mu solve OK`
- `decision-point comparison reporting OK`
- `explicit decision-point request API OK`
- `practical multi-world depth-2 continuation OK`
- `practical partial-trick depth-2 continuation OK`
- `bridge transposition table OK`
- `debug world-mask assertion regression OK`

## Extension points

When adding new features, the safest insertion points are:

1. **New world-construction constraints**: add to
   `ConstructCandidateWorldsFromHistory` for constructor-local pruning, or
   to the staged filter pipeline in `BuildDecisionWorldPipeline`
2. **New search optimizations**: add inside `SearchBridgeStateInternal` with
   debug-only assertions that the optimization preserves front correctness
3. **New reporting fields**: add to `AlphaMuSolveResult` and the reporting
   functions in `alpha_mu_reporting.cpp`
4. **New CLI modes**: add to the command parser in `alpha_mu.cpp`

## References

- [Alpha-mu completion plan](alpha-mu-completion-plan.md) — full stage plan
- [Information-state contract](alpha-mu-information-state.md) — world inputs
- [Architecture](architecture.md) — DDS solver structure
- [Benchmark baseline](alpha-mu-benchmark-baseline.md) — M1 Max performance

