# Alpha-Mu Data Flow

## Purpose

This document shows the end-to-end data flow of an alpha-mu decision-point
analysis, from the input hand file through to the final reported recommendation.

## High-level pipeline

```mermaid
flowchart TD
    IN["PBN Board(s) + Play Prefix + CLI / C / C++ Request"]
    BASE["Play-derived base state<br/>BuildInformationStateFromPlay()"]
    OVR["Override application<br/>bidding constraints, plausibility hints, sampling policy"]
    GEN["Constructor-local pruning &amp; Staged pipeline<br/>BuildDecisionWorldPipeline()<br/>known cards -&gt; bidding -&gt; follow-suit -&gt; history -&gt; trick -&gt; dedup -&gt; canonical/stratified sample (1..256)"]
    COMP["Compact bitboard state<br/>FastBridgeEngine&lt;64 | 256&gt; + 4-word WorldMask"]
    ID["Iterative Deepening (depth = 1..D, time budget)<br/>Pooled 256-shard vm_allocate BridgeTranspositionTable"]
    YBWC["YBWC Parallel Root + AlphaMuWorkerPool (8 M1 Max P-cores)<br/>Elder Brother first -&gt; dispatch_apply siblings with SharedRootFrontBound"]
    SEARCH["FastBridgeSearch&lt;MaxW&gt;<br/>Equivalent-card collapsing, TT/killer/history ordering,<br/>NEON 4x/16x OutcomeVector &amp; 4-word binary winMask"]
    TT["256-shard 4-way BridgeTTBucket<br/>(EXACT / LOWER / UPPER / MOVE_ONLY)"]
    LEAF["256-stripe BridgeDDSLeafCache -&gt; Binary SolveBoard()<br/>worldIndex % workers pinning, 256-slot DealTableSlot,<br/>TransTableL::slotAggr[256], 32B relRanksType, cross-leaf TT retention"]
    OUT["Decision Report / RFC 8259 JSON / C ABI Result<br/>Chosen move, mu, weighted score, alternatives, timings, explanations"]

    IN --> BASE --> OVR --> GEN --> COMP --> ID --> YBWC --> SEARCH
    SEARCH <--> TT
    SEARCH --> LEAF --> SEARCH
    YBWC --> OUT
```

## Phase timing splits

The decision-point path collects timing for the following phases:

| Phase | What it measures | Reported as |
| --- | --- | --- |
| World generation | Constructor + staged pipeline + stratified/canonical sampling | `world_gen_seconds` |
| Bridge search (total) | All recursive search time (YBWC root + tree + DDS leaves) | `search_seconds` |
| DDS leaf calls | Time inside binary `SolveBoard` + `BridgeDDSLeafCache` miss batches | `dds_leaf_seconds` |
| Bridge search (excluding DDS) | Search control, NEON front ops, TT probes, bitboard transitions | `search_seconds - dds_leaf_seconds` |

On M1 Max after Phases 1–6 (binary `SolveBoard`, 256-stripe leaf cache, 8 P-core YBWC + leaf parallelism, 32-byte `relRanksType`, 256-slot `DealTableSlot` + `slotAggr`, and cross-leaf `TransTableL` retention), `play_board3_depth2_w32` drops from **22.39 s** (baseline) to **~0.50 s** total (`~0.14 s` search / `~0.11 s` DDS leaves in exact mode; `~0.08 s` search in contract-target mode), with world generation (`~0.35 s` over 184,756 raw deals) now accounting for most of the remaining wall time on shallow depth-2 searches.

## Key data transformations

### World construction

```
Raw deal + play history
    => ParsedWorld candidates (full 52-card distributions)
    => Constructor-local pruning (reject impossible candidates early)
    => Staged filtering (ordered hard checks: known cards, bidding, follow-suit, history, trick)
    => Zero-allocation deduplication (ParsedWorldLess / ParsedWorldEqual)
    => Canonical or stratified downselection (ALPHA_MU_SAMPLING_AUTO / CANONICAL / STRATIFIED, 1..256 worlds)
    => Compacted to 4-word WorldMask-indexed CompactWorld[MaxW] array
```
```

### Bridge search

```
BridgeState (worlds + trick state + active mask)
    => Per-move child states (apply move, update trick)
    => Recursive front computation
    => Front backup (union at Max, product/min at Min)
    => TT store (exact fronts only)
    => Root front with per-child summaries
```

### Decision output

```
Root front
    => Per-child mu values (average across worlds)
    => Recommended move (highest mu)
    => Comparison vs actual play and DDS omniscient
    => Stage-count summary from world pipeline
    => Cut/termination counters from search stats
    => Machine-readable log line
```

## Module ownership summary

| Phase | Primary module | Key function |
| --- | --- | --- |
| CLI dispatch | `alpha_mu.cpp` | `main` |
| Information state | `alpha_mu_worlds.cpp` | `BuildInformationStateFromPlay` |
| World construction | `alpha_mu_worlds.cpp` | `ConstructCandidateWorldsFromHistory` |
| Staged filtering | `alpha_mu_worlds.cpp` | `BuildDecisionWorldPipeline` |
| Bridge state | `alpha_mu_bridge.cpp` | `MakeBridgeState` |
| Bridge search | `alpha_mu_core.cpp` | `SearchBridgeStateInternal` |
| DDS leaf | `alpha_mu_core.cpp` | `MakeBridgeDDSLeafFront` |
| TT | `alpha_mu_core.cpp` | `TranspositionTable` |
| Front operations | `alpha_mu_front.cpp` | `ParetoFront::Insert`, `Merge`, `ProductMin` |
| Decision solve | `alpha_mu_decision.cpp` | `SolveDecisionPoint` |
| Reporting | `alpha_mu_reporting.cpp` | `PrintDecisionReport` |
| Regressions | `alpha_mu_tests.cpp` | `RunDefaultTestSuite` |

## References

- [Invariants reference](alpha-mu-invariants.md) — correctness properties
- [Bridge player guide](alpha-mu-guide.md) — non-technical explanation
- [Information-state contract](alpha-mu-information-state.md) — world inputs
- [Benchmark baseline](alpha-mu-benchmark-baseline.md) — M1 Max performance

