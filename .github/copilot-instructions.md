# Project Context: High-Performance Alpha-Mu Solver for Contract Bridge
This project implements the alpha-mu search algorithm for contract bridge, making high-frequency calls to a Double Dummy Solver (DDS). Execution speed, low latency, and minimal memory overhead are critical.

## Tech Stack & Standards
- Modern C++ (C++20/23).
- Performance-critical domain: game tree search, alpha-beta / alpha-mu pruning, transposition tables, and bitboard/bitmask representations of cards and hands.

## Performance & Architecture Guidelines
- **Zero-Allocation Hot Paths:** Avoid dynamic heap allocations (`new`, `std::vector` resizing, `std::shared_ptr`) inside search loops and DDS wrapper calls. Use stack-allocated arrays (`std::array`), pre-allocated arenas, or `std::span`.
- **Data Representation:** Represent cards, suits, hands, and played tricks using compact bitwise types (`uint64_t`, `uint16_t`) and compiler intrinsics (`std::popcount`, `std::countr_zero`) rather than object-oriented abstractions.
- **Cache Locality & Branching:** Favor flat, cache-friendly data structures (Struct-of-Arrays over Array-of-Structs where appropriate) and predictable branches in inner loops.
- **DDS Integration:** Minimize state serialization/deserialization overhead when marshaling board states to and from the DDS solver. Keep thread-safety in mind if parallelizing tree search across deals.
- **Code Style:** Use `constexpr`, `noexcept`, and `[[likely]]`/`[[unlikely]]` where measurable. Suggest benchmarkable changes and avoid premature abstractions that obscure assembly output. 
- **Portability:** Optimise for Mac OS on an M1 Max processor with 32GB RAM. Other architectures may be supported as long as they do not impact performance on M1 Max.  

