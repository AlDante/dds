# Alpha-Mu: A Bridge Player's Guide

## What is alpha-mu?

Alpha-mu is a way of analyzing bridge play when you do not know where all the
cards are. It is the kind of thinking a declarer does at the table:

> "I can see my hand and dummy, but I don't know which defender holds
> the queen of spades. Let me consider all the plausible distributions
> and figure out which play works best across those possibilities."

Alpha-mu formalizes that reasoning into a computer search. It considers many
**possible worlds** — each one a different way the unseen cards might be
distributed — and finds the play that performs best when all those worlds are
taken into account.

## How does it differ from DDS?

DDS (double-dummy solver) computes "perfect" results — the number of tricks
each side can take when all four hands are visible. Alpha-mu answers a different
question:

| | DDS | Alpha-mu |
| --- | --- | --- |
| **Sees** | All four hands | Only declarer's hand and dummy |
| **Assumes** | Perfect play by both sides | Best play under uncertainty |
| **Answer** | "With perfect play, declarer takes 10 tricks" | "Considering what declarer can know, the best play is the 7 of hearts" |

Alpha-mu **uses** DDS internally as a leaf evaluator. When alpha-mu needs to
know how many tricks a specific card layout produces, it hands that layout to
DDS. But alpha-mu reasons across many such layouts simultaneously.

## What are "possible worlds"?

A **possible world** is one complete assignment of the hidden cards to the
two defenders. Alpha-mu generates many candidate worlds and filters them using
everything declarer could know at the decision point:

1. **Visible cards**: declarer's hand and dummy
2. **Cards already played**: which cards appeared on earlier tricks
3. **Follow-suit evidence**: if a defender failed to follow suit, they hold no
   more cards in that suit
4. **Bidding evidence**: auction-derived constraints on shape or strength
5. **Deduplication**: equivalent worlds are collapsed to save search time

## What does the search do?

At each point in the play:

- **Declarer's turn (Max node)**: alpha-mu asks which play is best across all
  worlds simultaneously
- **Defender's turn (Min node)**: each defender plays best in their own actual
  world

Alpha-mu tracks per-world outcomes using **Pareto fronts** — the set of plays
where no other play beats them in every world.

## What does the output mean?

- **Recommended move**: the play with the highest **mu** (average tricks)
- **Alternative moves**: other legal plays and their mu values
- **World summary**: how many worlds were generated, filtered, and searched
- **Per-world outcomes**: tricks per candidate play in each world
- **Plausibility**: soft likelihood weights (when available)

## How to read a decision-point analysis

1. **Check the world count**: fewer surviving worlds means a more constrained
   (stronger) analysis
2. **Compare recommended vs actual play**: mu difference shows significance
3. **Check per-move mu values**: similar mu means the recommendation is weak
4. **Read world explanations**: understand what drove the filtering

## Running Alpha-Mu from the command line

Build the standalone production analyzer with `make alpha_mu` (or PGO-optimized
`make pgo-alpha-mu`), then analyze any standard single-board or multi-board PBN
file:

```bash
# Exact trick-maximizing analysis (64 worlds, depth 2, 8 M1 Max P-cores)
./build/alpha_mu analyze match.pbn --board 1 --depth 2 --worlds 64

# Contract-making probability (classic IMPs / rubber Alpha-Mu) across 128 stratified worlds
./build/alpha_mu analyze match.pbn --board 1 --depth 3 --worlds 128 \
  --objective contract --sampling-policy stratified --json

# Batch post-mortem across all boards in a PBN match with external auction constraints
./build/alpha_mu analyze match.pbn --all --constraints-json auction.json --json
```

## Capabilities & limitations

- **Objective modes**: supports both **exact tricks** (`--objective exact`,
  matchpoints / overtricks) and **contract-making probability** (`--objective
  contract`, IMPs / rubber bridge)
- **Depth**: practical interactive search from depth 2 through depth 6 tricks
  (with optional `--time <seconds>` iterative-deepening budget)
- **World count**: up to **256 simultaneous worlds** with canonical or
  stratified deterministic sampling (`--sampling-policy stratified`)
- **Speed (Apple M1 Max, 8 P-cores, PGO + Full LTO)**: ~0.27–0.34 s/board at
  depth 2 (32 worlds), ~0.32–0.36 s/board at depth 3 (64 worlds), ~0.36–0.46 s
  at depth 4 (64 worlds), ~1.48 s at depth 5 (64 worlds, contract), and
  ~0.64–0.73 s across 256 stratified worlds
- **Defender model**: defenders are assumed to play double-dummy perfectly in
  their own world (the standard Alpha-Mu / strategy-fusion upper bound)

## Terminology

| Term | Meaning |
| --- | --- |
| **World** | One possible distribution of the hidden cards |
| **Outcome vector** | Tricks declarer makes in each world for a given play |
| **Pareto front** | Set of non-dominated outcome vectors |
| **mu** | Average tricks across surviving worlds |
| **Max node** | Declarer's choice point |
| **Min node** | Defender's choice point |
| **DDS leaf** | Position evaluated by DDS for exact results |
| **World cut** | Dropping a world whose outcome cannot affect the result |
| **Plausibility** | Soft weight reflecting how likely a world is |

## Further reading

- [Alpha-mu and DDS](alpha-mu.md) — technical overview
- [Architecture](architecture.md) — solver structure
- [Information-state contract](alpha-mu-information-state.md) — world inputs
