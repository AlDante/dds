# Alpha-Mu Architecture and Implementation

## Scope

This page explains the repository's alpha-mu implementation as it exists today:

- a front-based imperfect-information search over sampled possible worlds,
- a bridge-specific world-construction pipeline,
- DDS-backed perfect-information leaf evaluation,
- and reporting, comparison, and benchmark tooling around that engine.

## Public surface and module map

```mermaid
flowchart TB
    CLI["Standalone CLI (build/alpha_mu)<br/>src/alpha_mu_main.cpp<br/>analyze | pbn_recommend | decision | --json"]
    CAPI["C ABI (include/dll.h)<br/>AlphaMuSolveDecisionPBN / AlphaMuRecommendPlayPBN*"]
    CPPAPI["C++ API (include/alpha_mu/api.h)<br/>SolveAlphaMuDecisionPoint / LoadPBNBoardRecords"]
    WORLDS["World Pipeline (src/alpha_mu_worlds.cpp)<br/>History-derived generation, bidding/follow-suit filters,<br/>canonical &amp; stratified sampling (1..256 worlds)"]
    ENGINE["FastBridgeEngine&lt;64 | 256&gt; (src/alpha_mu_bridge.cpp)<br/>YBWC Parallel Root + AlphaMuWorkerPool (8 M1 Max P-cores)<br/>Equivalent-card collapsing, killers/history, exact &amp; contract-target"]
    FRONTS["Pareto Fronts &amp; Sharded TT (src/alpha_mu_front.cpp, src/alpha_mu_core.cpp)<br/>alignas(128) NEON OutcomeVector (4x/16x 128-bit lanes), 4-word WorldMask<br/>256-shard vm_allocate 4-way BridgeTranspositionTable (128 MB default)"]
    LEAF["DDS Leaf Layer (src/alpha_mu_bridge.cpp + libdds.so)<br/>256-stripe BridgeDDSLeafCache (40-byte DDSDealCacheKey)<br/>256-slot DealTableSlot + TransTableL::slotAggr[256] + 32B relRanksType"]

    CLI --> CPPAPI
    CAPI --> CPPAPI
    CPPAPI --> WORLDS
    WORLDS --> ENGINE
    ENGINE --> FRONTS
    ENGINE --> LEAF
```

The supported include surface is:

- `include/alpha_mu/api.h` — standalone public C++ API header (zero dependency on `src/` internal headers)
- `include/alpha_mu/core.h` / `include/alpha_mu/bridge.h` — internal/compatibility headers forwarding to `src/alpha_mu_core.h`
- `include/dll.h` — C ABI exports (`AlphaMuInitDecisionRequestPBN`, `AlphaMuSolveDecisionPBN`, `AlphaMuRecommendPlayPBN`, `AlphaMuRecommendPlayPBNFile`)

The standalone production CLI (`build/alpha_mu`, compiled from `src/alpha_mu_main.cpp`) is decoupled from `test/` and built via `make alpha_mu` or CMake. The `test/` area keeps the test/benchmark runner (`test/alpha_mu.cpp`, `test/alpha_mu_bench_io.cpp`) and regression harnesses (`test/alpha_mu_tests.cpp`).

## Core data model

### World representation

`WorldMask`
: a 4-word (`uint64_t words[4]`, `kMaxWorlds = 256`) set of active world indices, with fast single-word paths when `count <= 64` and validated rejection when `count > 256`.

`ParsedWorld`
: a concrete bridge deal in suit-string form used at API, world-construction, and reporting boundaries.

`BridgeState`
: the public bridge continuation state, combining:
- remaining cards per world,
- currently possible worlds,
- side to move,
- MAX-side trick count,
- trump and trick-leader metadata,
- current partial trick.

`CompactWorld` / `FastBridgeState<MaxW>` (`src/alpha_mu_bridge.cpp`)
: the zero-heap internal search representation compiled once at search entry and template-specialized into `FastBridgeEngine<64>` (`<= 64` worlds) and `FastBridgeEngine<256>` (`65..256` worlds):
- `uint16_t suit[4][4]` bitboards matching DDS `remainCards` bit positions (`1u << (rank + 2)`),
- incremental O(1) Zobrist hash updated via XOR on card removal, trick progression, and trick-winner transitions,
- direct 32-byte binary `deal` construction (`MakeFastDDSDeal`) and bitwise union move generation.

### Value representation

`FixedOutcomeValues` / `OutcomeVector`
: stack-allocated 256-byte `alignas(128)` `int8_t[256]` per-world trick scores plus 4-word `WorldMask valid` and 4-word `WorldMask winMask` (`isBinary` fast path for `ALPHA_MU_OBJECTIVE_CONTRACT_TARGET` `{0, 1}` outcomes). On Apple Silicon (`__ARM_NEON`), multi-valued `Dominates`, `MinWith`, `MakeBinary`, `WinsAll`, and `Mean` execute as vectorized 16-lane `int8x16_t` NEON kernels (4 vectors for `<= 64` worlds, 16 vectors for `65..256` worlds), while binary `{0, 1}` fronts execute as branchless 1-word or 4-word bitwise operations.

`ParetoFront`
: a non-dominated set of `OutcomeVector` values maintained with in-place swap-remove insertion, plus `StrictlyDominatesFront()` (deterministic YBWC tie-breaking) and `ThresholdFrontToContractTarget()` for exact projection onto `{0, 1}` contract-making objectives.

### DDS leaf evaluation, objective modes & caching

`AlphaMuObjective` (`EXACT_TRICKS` vs `CONTRACT_TARGET`)
: bridge search supports both exact trick maximization (`target = -1` DDS leaves) and classic Cazenave–Legras–Ventos binary contract-making probability (`target = neededTricks`, `solutions = 1` zero-window DDS leaves, plus early terminal cuts whenever `maxTricksWon >= contractTargetTricks` or `maxTricksWon + remainingTricks < contractTargetTricks`).

`DDSDealCacheKey` / `BridgeDDSLeafCache`
: a lossless 40-byte binary deal bijection (`uint64_t cards[4]` + `meta`, encoding both exact and zero-window `ddsTarget` queries) backed by a thread-safe 256-stripe, 2-way set-associative score cache. Unique leaf cache misses are solved directly via binary `SolveBoard` and dispatched in parallel across M1 Max performance cores (`dispatch_apply` with `QOS_CLASS_USER_INITIATED`) using deterministic `worldIndex % workers` slot affinity. Inside `libdds.so`, each worker thread maintains a 256-slot LRU `ThreadData::DealTableSlot` cache paired with `TransTableL::slotAggr[256]` and a compact 32-byte `relRanksType` (`256 KB` `rel[8192]` L2-resident table), binding prebuilt per-world lookup tables via O(1) pointer swaps and retaining `TransTableL` entries across sibling leaves whenever `sameWorldDeal || (sameCards * 2 >= cardCount)` and `prevWasMidTrick == isMidTrick`.

`BridgeTranspositionTable` / `BridgeTTBucket`
: a thread-safe 256-shard, 4-way set-associative transposition table (`alignas(128)` `BridgeTTBucket` = `4 × 32`-byte `BridgeTTEntry` ways per M1 Max L2 cache line, protected by per-shard `os_unfair_lock` spinlocks and per-shard deque front pools with Mach `vm_allocate` demand-paged backing, `128 MB` default configurable via `ALPHA_MU_TT_MB`, and O(shards) generation-counter `Clear()`). Supports depth-preferred replacement, `EXACT` / `LOWER` / `UPPER` / `MOVE_ONLY` bound tracking, and `bestMove` hints persisted across iterative-deepening passes. Equivalent-card collapsing (`GenerateFastBridgeMoves`), root equivalence sharing, internal move ordering (`OrderFastBridgeMoves`: TT best move → 2-slot killer moves → history heuristic → tactical card scoring), and Young Brothers Wait Concept (YBWC) parallel root search (`AnalyzeBridgeRootImpl` + `SharedRootFrontBound` + `AlphaMuWorkerPool`) coordinate all 8 M1 Max P-cores across root and leaf work without oversubscription.

This is the algorithmic heart of alpha-mu. The solver does not back up a single
scalar score. It backs up a front of incomparable world-score vectors.

### Constraint and world-pipeline representation

`WorldConstraint`
: hard legality/filter facts (card ownership, void, min/max suit length, min/max HCP, balanced/hand-type, and partnership length/HCP bounds).

`WorldPlausibilityHint`
: soft ranking-only signals used for weighted policy scoring, explanation, and deterministic ordering.

`BridgeInformationState`
: the full partial-information package used to generate, filter, deduplicate, and sample (`ALPHA_MU_SAMPLING_AUTO` / `CANONICAL` / `STRATIFIED`) up to `256` candidate worlds before search.

`DecisionWorldPipelineResult`
: the shared handoff from world generation to the bridge search.

## Module responsibilities

| File | Responsibility |
| --- | --- |
| `include/alpha_mu/api.h` | Standalone public C++ API header (types, requests, results, JSON/PBN helpers) |
| `include/dll.h` | Exported C ABI (`AlphaMuSolveDecisionPBN`, `AlphaMuRecommendPlayPBN*`) |
| `src/alpha_mu_core.h` | Internal search structures, `BridgeTranspositionTable`, `BridgeDDSLeafCache` |
| `src/alpha_mu_core.cpp` | Sharded `vm_allocate` TT, incremental Zobrist tables, C ABI wrappers |
| `src/alpha_mu_front.cpp` | NEON 4x/16x `OutcomeVector`, binary `winMask`, and `ParetoFront` operations |
| `src/alpha_mu_worlds.cpp` | History-derived world construction, filtering, stratified sampling, explanations |
| `src/alpha_mu_bridge.cpp` | `FastBridgeEngine<64|256>`, YBWC parallel root, `AlphaMuWorkerPool`, DDS leaves |
| `src/alpha_mu_decision.cpp` | Decision-point assembly, pooled TT lease, iterative deepening, policy selection |
| `src/alpha_mu_reporting.cpp` | Human-readable reports, RFC 8259 JSON formatters, JSON constraint loader |
| `src/alpha_mu_support.cpp` | PBN parser (single & multi-board), option/formatting helpers |
| `src/alpha_mu_main.cpp` | Standalone production CLI (`build/alpha_mu`: `analyze`, `pbn_recommend`, `decision`) |
| `test/alpha_mu.cpp` | Test & benchmark runner CLI (`test/build/alpha_mu`) |
| `test/alpha_mu_tests.*` | 100+ unit, differential-oracle, parity, and Phase 0–6 regression tests |

## Search semantics

### Max nodes

At Max nodes, child fronts are unioned and then reduced by dominance.
In code this is `ParetoFront::MaxMerge()`.

### Min nodes

At Min nodes, child fronts are combined by pairwise per-world minima and then
Pareto-reduced. In code this is `ParetoFront::MinProduct()`.

### Useful worlds

The optimization-paper idea of useful worlds is implemented through
`ParetoFront::UsefulWorlds()` and the related `RestrictToUseful()` path. This
allows the solver to discard worlds that can no longer influence the Min backup.

### Optimistic completion

Sparse fronts can be compared by optimistically filling in missing worlds. That
behavior is represented by `OutcomeVector::CompleteOptimistically()` and the
corresponding front-level helper.

### Cut families

The implementation tracks several cut families explicitly in
`BridgeSearchStats`:

- early alpha cuts,
- deep alpha cuts,
- cut-on-win cuts,
- root cuts,
- empty-world cuts,
- TT cuts,
- DDS-leaf cuts.

## World-construction pipeline

The bridge-specific front end is the largest repository-specific extension around
paper alpha-mu. The pipeline works in stages:

1. build a visible seed world,
2. identify hidden cards and allowed hidden seats,
3. enumerate or prune hidden-card assignments,
4. apply known-card constraints,
5. apply bidding constraints,
6. derive and apply follow-suit constraints,
7. replay completed-trick history,
8. replay the current partial trick,
9. optionally deduplicate and rank worlds,
10. deterministically downselect to the 64-world search cap.

That staged design exists for three reasons:

- correctness: each filter family has a clear contract,
- explainability: the code can show why a world survived or failed,
- performance: cheap constructor-local pruning happens before expensive replay.

## DDS leaf integration

Alpha-mu does not replace DDS. It calls DDS as an exact evaluator for
perfect-information leaves.

The handoff is:

1. one active world is materialized into a DDS-compatible deal state,
2. DDS solves that perfect-information position,
3. the returned score is written into an `OutcomeVector`,
4. the vector is inserted into a front for the bridge-backed alpha-mu search.

This division of labor is central to the current architecture:

- DDS remains the exact perfect-information solver,
- alpha-mu adds imperfect-information world reasoning above it.

## Transposition table

The alpha-mu TT differs from DDS in both key and payload semantics.

DDS stores bounds keyed by a compressed perfect-information state.
Alpha-mu instead stores exact fronts keyed by the bridge state plus active-world
information. The key idea is that the same visible card position can have a
meaningfully different value if the surviving useful worlds differ.

## Reporting and inspection

The implementation exposes several explanation-oriented structures:

- `WorldGenerationStats`
- `WorldGenerationExplanation`
- `WorldExplanation`
- `BridgeRootReport`
- `BridgeRootChildReport`
- `DDSVsAlphaMuComparison`

These make the solver easier to reason about than a pure performance-oriented
prototype because the caller can inspect:

- which worlds survived,
- which constraints rejected worlds,
- which root move produced which front,
- and how much work was spent in DDS leaves versus alpha-mu search.

## Relationship to DDS architecture

The clean mental model is:

- DDS answers exact perfect-information bridge questions quickly,
- alpha-mu wraps DDS in an imperfect-information layer,
- world generation and front backup are alpha-mu-specific,
- deep card-play evaluation remains DDS's job.

## Recommended reading order

1. `include/alpha_mu/core.h`
2. `src/alpha_mu_core.h`
3. `src/alpha_mu_front.cpp`
4. `src/alpha_mu_worlds.cpp`
5. `src/alpha_mu_bridge.cpp`
6. `src/alpha_mu_core.cpp`
7. `src/alpha_mu_decision.cpp`
8. `src/alpha_mu_reporting.cpp`
9. `test/alpha_mu.cpp`
10. `test/alpha_mu_tests.cpp`

For visual call-flow and ownership diagrams, see [Architecture diagrams](architecture-diagrams.md).

