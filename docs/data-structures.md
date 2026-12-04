# Key Data Structures

## Public DDS API structures (`include/dll.h`)

### Solve request and result types

- `deal`
  - Binary in-memory position description.
  - Stores trump, opening leader, a possible partial current trick, and remaining
    cards as rank bitmasks by seat and suit.

- `dealPBN`
  - PBN-string representation of the same logical state.
  - Preferred when the caller already works with textual bridge notation.

- `futureTricks`
  - Output of `SolveBoard*()`.
  - `cards` indicates the number of candidate cards returned.
  - Each populated slot carries suit, rank, equivalence information, and the
    resulting double-dummy trick score.

### Batched solve and table types

- `boards`, `boardsPBN`
  - Batch inputs for the `SolveAll*()` family.
  - Hold per-board target, solution count, and mode arrays alongside the deals.

- `solvedBoards`
  - Batch output parallel to `boards` / `boardsPBN`.

- `ddTableDeal`, `ddTableDealPBN`
  - One deal in the shape expected by the DD-table APIs.

- `ddTableResults`
  - `resTable[strain][declarer]` stores the maximum tricks attainable for each
    declarer and strain.

- `ddTableDeals`, `ddTableDealsPBN`, `ddTablesRes`
  - Batched companions for table workflows.

### Par and play-analysis types

- `parResults`
  - Text-oriented par score and contract strings by side-to-bid view.

- `parResultsDealer`
  - Dealer-sensitive par contract list.

- `contractType`, `parResultsMaster`, `parTextResults`
  - Structured par results and their text conversion formats.

- `playTraceBin`, `playTracePBN`
  - Played-card traces for the play-analysis APIs.

- `solvedPlay`, `solvedPlays`
  - Trick totals after each ply for one trace or a batch of traces.

- `DDSInfo`
  - Runtime/build metadata: platform, compiler, threading backend, thread count,
    and configured TT sizing.

## DDS internal solver structures (`src/dds.h`)

### `pos`

`pos` is the core recursive search object. It is the best place to understand
what state DDS actually carries during `ABsearch*()`.

Important fields:

- `rankInSuit[DDS_HANDS][DDS_SUITS]`
  - Remaining card bitmasks by seat and suit.
- `aggr[DDS_SUITS]`
  - Aggregated suit signatures used in TT lookup and rank reasoning.
- `length[DDS_HANDS][DDS_SUITS]`
  - Remaining length by seat and suit.
- `handDist[DDS_HANDS]`
  - Encoded distribution signature used by TT backends.
- `winRanks[50][DDS_SUITS]`
  - Rank masks of cards that still matter to the proof at each depth.
- `first[50]`
  - Leader for each ply.
- `move[50]`
  - Currently winning move in the trick at each ply.
- `tricksMAX`
  - Tricks already secured by the maximizing side.
- `winner[]`, `secondBest[]`
  - Best and second-best ranks in each suit.

### `moveType` and `movePlyType`

- `moveType`
  - Compact 64-bit move representation.
  - Holds suit, rank, sequence metadata, and move-order weight.
  - Packed for very short-list sorting in the inner loop.

- `movePlyType`
  - A small move list plus current cursor.
  - DDS uses these compact arrays rather than general containers because the
    branching factor is tiny and performance-sensitive.

### `evalType`

Terminal or exact evaluation bundle returned when DDS can settle the node without
further recursion.

### `relRanksType`

A precomputed relative-rank ownership table that helps `Moves` translate compact
aggregate suit patterns into seat-specific rank information efficiently.

## DDS per-thread state (`src/Memory.h`)

### `ThreadData`

`ThreadData` packages nearly everything mutable that a worker needs:

- the active `pos` (`lookAheadPos`),
- root/search bookkeeping such as `nodes` and `trickNodes`,
- move-order history (`bestMove`, `bestMoveTT`),
- proof helpers (`lowestWin`, `winners`),
- the move generator (`moves`),
- the configured TT backend (`transTable`),
- optional timing/debug/reporting outputs.

This thread-local boundary is one of DDS's core architectural assumptions.
Changes that cross it should be made cautiously.

### `Memory`

`Memory` owns the pool of `ThreadData` objects and resizes it to match the
configured threading/memory policy.

## DDS transposition-table structures (`src/TransTable.h`)

### `nodeCardsType`

This is the compact TT payload stored for a solved node:

- `ubound`
- `lbound`
- `bestMoveSuit`
- `bestMoveRank`
- `leastWin[DDS_SUITS]`

These are not arbitrary scores. They are proof-oriented bounds relative to the
current perfect-information node.

### `TransTable`

Abstract interface implemented by:

- `TransTableS`
- `TransTableL`

The search uses this abstraction so TT layout and sizing can vary independently
of recursive solver logic.

### `TransTableS` internals

- `posSearchTypeSmall`
  - BST node keyed by compacted suit-length signature.
- `winCardType`
  - Linked node for one winning-card pattern below a length signature.
- `ttAggrType`
  - Precomputed aggregate-rank and win-mask expansion for a 13-bit suit holding.

This backend is optimized for lower memory use and simpler incremental growth.

### `TransTableL` internals

- `distHashType` (`alignas(128)`)
  - 128-byte Apple Silicon cache-line-aligned hash bucket keyed by compact hand-distribution signature (with `__builtin_prefetch` on lookup).
- `posSearchType`
  - One keyed distribution entry inside a bucket.
- `winMatchType`
  - Compact winning-card signature plus stored `nodeCardsType` payload.
- `winBlockType`
  - Fixed-size block of `winMatchType` entries.
- `poolType`
  - Page of allocatable TT blocks.
- `harvestedType`
  - Reclaimed blocks ready for reuse.
- `slotAggr[256]` (`TransTableL.h` / `ThreadData::DealTableSlot[256]` in `src/Memory.h`)
  - 256-slot LRU per-thread lookup cache binding prebuilt `rel[8192]` (using compact 32-byte `relRanksType`, `256 KB` L2-resident per slot) and `aggr[8192]` tables via O(1) pointer swaps when switching among up to 256 Alpha-Mu worlds, paired with cross-leaf TT retention in `SolveBoardInternal`.

This backend is optimized for speed and cache reuse on larger memory budgets.

## DDS orchestration and scheduling structures

### `schedType` (`src/Scheduler.h`)

Returned by the scheduler for batch runs:

- `number`
  - next board index to process,
- `repeatOf`
  - earlier equivalent board to reuse, if any.

### `DDSInfo` (`include/dll.h`)

Although public, this structure is also operationally important to the internal
architecture because it summarizes the compiled threading and memory setup.

## Alpha-mu structures (`include/alpha_mu/api.h`, `src/alpha_mu_core.h`)

### World and value structures

- `WorldMask`
  - 4-word (`uint64_t words[4]`, `kMaxWorlds = 256`) bitmask of active possible
    worlds, with single-word fast paths when `count <= 64`.
  - Repository invariant: bridge search compacts to at most 256 active worlds.

- `CompactWorld`, `FastBridgeState<MaxW>` (`src/alpha_mu_bridge.cpp`)
  - 32-byte bitboard world (`uint16_t suit[4][4]` matching DDS `remainCards`)
    and template-specialized zero-heap search state (`FastBridgeEngine<64>` for
    `<= 64` worlds, `FastBridgeEngine<256>` for `65..256` worlds) with O(1)
    incremental Zobrist hashing.

- `FixedOutcomeValues`, `OutcomeVector`
  - Stack-allocated `alignas(128)` `int8_t[256]` array of per-world trick counts
    plus 4-word `WorldMask valid` and 4-word `WorldMask winMask` (zero heap
    allocations).
  - Accelerated with ARM64 NEON 16-lane SIMD (4 vectors for `<= 64` worlds,
    16 vectors for `65..256` worlds) for `Dominates`, `MinWith`, `MakeBinary`,
    `WinsAll`, and `Mean`, plus branchless 1-word / 4-word bitwise paths for
    `ALPHA_MU_OBJECTIVE_CONTRACT_TARGET`.

- `ParetoFront`
  - Non-dominated set of `OutcomeVector` values with in-place swap-remove
    dominance maintenance, `StrictlyDominatesFront()` for deterministic YBWC
    tie-breaking, and `ThresholdFrontToContractTarget()` for contract-target
    projection.
  - Max nodes union fronts (`MaxMerge`).
  - Min nodes form pairwise per-world minima and Pareto-reduce (`MinProduct`).

### Search, Concurrency, and TT structures

- `TTEntry`, `TranspositionTable`
  - Toy-search exact-front table keyed by node/depth/useful-world state.

- `BridgeTTEntry`, `BridgeTTBucket`, `BridgeTranspositionTable`
  - Thread-safe 256-shard, 4-way set-associative transposition table
    (`alignas(128)` `BridgeTTBucket` = `4 × 32`-byte ways per M1 Max L2 cache
    line), backed by Mach `vm_allocate` zero-fill-on-demand memory (`128 MB`
    default, configurable via `ALPHA_MU_TT_MB`), per-shard `os_unfair_lock` +
    `std::deque<ParetoFront>` pools, O(shards) generation-counter `Clear()`,
    depth-aware `EXACT` / `LOWER` / `UPPER` / `MOVE_ONLY` bounds, and `bestMove`
    ordering hints.

- `AlphaMuWorkerPool`, `SharedRootFrontBound` (`src/alpha_mu_bridge.cpp`)
  - Non-oversubscribing global M1 Max P-core worker slot allocator and
    thread-safe incumbent root front bound coordinating Young Brothers Wait
    Concept (YBWC) parallel root search with parallel DDS leaf evaluation.

- `DDSDealCacheKey`, `BridgeDDSLeafCache`
  - Lossless 40-byte binary DDS `deal` key (disambiguating exact and
    zero-window `ddsTarget` queries) and 256-stripe 2-way set-associative
    thread-safe cache for single-world `SolveBoard` scores across branches and
    iterative-deepening passes.

- `BridgeSearchStats`
  - Counters for front operations, cuts, TT reuse, DDS leaf calls, and other
    optimization behavior.

- `SearchExecutionContext`, `AlphaMuWorkerPool`, `SharedRootFrontBound`
  - Explicit execution-mode bundle for DDS thread id, unified P-core worker
    budget (`rootWorkers` / `leafWorkers` coordinated via non-oversubscribing
    `AlphaMuWorkerPool` slot bitmasks), `BridgeDDSLeafCache` pointer, shared
    YBWC root-front alpha-cut bound, benchmark reporting, and bridge-search
    controls.

### Bridge state and reporting structures

- `BridgeMove`
  - One bridge card in suit/rank form.

- `BridgeState`
  - Public alpha-mu continuation state: worlds, active mask, side to move,
    MAX-side trick total, trump, trick leader, and current partial trick.

- `CompactWorld`, `FastBridgeState` (`src/alpha_mu_bridge.cpp`)
  - Zero-heap internal search state using 32-byte `uint16_t suit[4][4]`
    bitboards per world, `AlphaMuObjective` / `contractTargetTricks`, and
    incremental O(1) Zobrist hashing.

- `BridgeTTEntry`, `BridgeTTBucket`, `BridgeTranspositionTable`
  - Thread-safe 256-shard, 128-byte cache-line-aligned 4-way set-associative
    transposition table (`4 × 32`-byte ways, `os_unfair_lock` per shard,
    per-shard deque front pools, `128 MB` demand-paged default via
    `ALPHA_MU_TT_MB`, generation-counter `Clear()`) storing `hash`,
    `worldMaskBits`, `depth`, `TTBoundType` (`EXACT`, `LOWER`, `UPPER`,
    `MOVE_ONLY`), and `bestMove`.

- `BridgeChild`
  - One legal child move plus its successor state.

- `BridgeRootChildReport`, `BridgeRootReport`
  - Root-level per-move and aggregate reporting surfaces.

### World-generation structures

- `WorldConstraint`
  - Hard filter facts such as card ownership, voidness, suit length, or HCP.

- `WorldPlausibilityHint`
  - Soft ranking-only hints used for explanation and deterministic ordering.

- `BridgeInformationState`
  - Full partial-information package for constructing and filtering worlds.

- `HistoryDerivedWorldSpec`
  - Constructor-local seed for world generation from visible cards and hidden
    seat information.

- `WorldGenerationStats`, `HistoryDerivedConstructionStats`
  - Per-stage counters describing how many worlds survived each filter phase.

- `WorldExplanation`, `WorldGenerationExplanation`
  - Explanatory traces for accepted/rejected worlds.

- `DecisionWorldPipelineResult`
  - Shared handoff from world construction into bridge search.

## DDS vs alpha-mu: structural contrast

| Topic | DDS | Alpha-mu |
| --- | --- | --- |
| Searched state | One perfect-information deal | Set of possible worlds plus visible bridge state |
| Value type | Scalar trick bounds | Pareto front of outcome vectors |
| TT payload | `nodeCardsType` bounds + move hint | Exact front keyed by state/world information |
| Main pruning | Quick/later-trick proofs, move ordering, TT bounds | Useful worlds, optimistic completion, cut-on-win, deep alpha cuts |
| Leaf evaluator | Internal DDS exact search | DDS exact search called per world |

## Reading strategy

If you are trying to understand the code through the data structures first,
read in this order:

1. `include/dll.h`
2. `src/dds.h`
3. `src/Memory.h`
4. `src/TransTable.h`
5. `src/alpha_mu_core.h`
6. [DDS code flow](dds-code-flow.md)
7. [Alpha-mu architecture](alpha-mu-architecture.md)
