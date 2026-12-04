/**
 * @file alpha_mu_core.cpp
 * @brief Core alpha-mu engine: search orchestration, iterative deepening,
 *        bridge-state management, and transposition table.
 *
 * Copyright 2026 by David Jenkins.  All rights reserved.
 */

#include "alpha_mu_core.h"

#include <atomic>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>

#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/vm_map.h>
#endif

#if defined(__APPLE__) && defined(DDS_THREADS_GCD)
#include <dispatch/dispatch.h>
#endif

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
  #define ALPHA_MU_SANITIZER_BUILD 1
#elif defined(__has_feature)
  #if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
    #define ALPHA_MU_SANITIZER_BUILD 1
  #else
    #define ALPHA_MU_SANITIZER_BUILD 0
  #endif
#else
  #define ALPHA_MU_SANITIZER_BUILD 0
#endif

namespace alpha_mu
{
  using namespace std;

  namespace
  {
    thread_local BridgeSearchStats * gActiveBridgeSearchStats = nullptr;
  }

  const char kAlphaMuMessagePrefix[] = "alpha_mu: ";
  const char kAlphaMuPlayHandFile[] = "hands/alpha_mu_play.txt";

  void SetActiveBridgeSearchStats(BridgeSearchStats* stats)
  {
    gActiveBridgeSearchStats = stats;
  }

  BridgeSearchStats* GetActiveBridgeSearchStats()
  {
    return gActiveBridgeSearchStats;
  }

  void NoteFrontInsertAttempt()
  {
    if (gActiveBridgeSearchStats != nullptr)
      gActiveBridgeSearchStats->frontInsertAttempts++;
  }

  void NoteFrontInsertRejectedByDominance()
  {
    if (gActiveBridgeSearchStats != nullptr)
      gActiveBridgeSearchStats->frontDominatedRejects++;
  }

  void NoteFrontInsertAccepted(const unsigned removedCount)
  {
    if (gActiveBridgeSearchStats != nullptr)
    {
      gActiveBridgeSearchStats->frontAcceptedInserts++;
      gActiveBridgeSearchStats->frontDominatedRemoved += removedCount;
    }
  }

  void NoteMaxMergeCall()
  {
    if (gActiveBridgeSearchStats != nullptr)
      gActiveBridgeSearchStats->maxMergeCalls++;
  }

  void NoteMinProductCall()
  {
    if (gActiveBridgeSearchStats != nullptr)
      gActiveBridgeSearchStats->minProductCalls++;
  }

  void NoteOptimisticCompletion()
  {
    if (gActiveBridgeSearchStats != nullptr)
      gActiveBridgeSearchStats->optimisticCompletions++;
  }

  void NoteEarlyAlphaCut()
  {
    if (gActiveBridgeSearchStats != nullptr)
      gActiveBridgeSearchStats->earlyAlphaCuts++;
  }

  void NoteDeepAlphaCut()
  {
    if (gActiveBridgeSearchStats != nullptr)
      gActiveBridgeSearchStats->deepAlphaCuts++;
  }

  void NoteCutOnWinCut()
  {
    if (gActiveBridgeSearchStats != nullptr)
      gActiveBridgeSearchStats->cutOnWinCuts++;
  }

  void NoteRootCut()
  {
    if (gActiveBridgeSearchStats != nullptr)
      gActiveBridgeSearchStats->rootCuts++;
  }

  void NoteEmptyWorldCut()
  {
    if (gActiveBridgeSearchStats != nullptr)
      gActiveBridgeSearchStats->emptyWorldCuts++;
  }

  void NoteTTCut()
  {
    if (gActiveBridgeSearchStats != nullptr)
      gActiveBridgeSearchStats->ttCuts++;
  }

  void NoteDDSLeafCut()
  {
    if (gActiveBridgeSearchStats != nullptr)
      gActiveBridgeSearchStats->ddsLeafCuts++;
  }

  void NoteNoMoveLeafCut()
  {
    if (gActiveBridgeSearchStats != nullptr)
      gActiveBridgeSearchStats->noMoveLeafCuts++;
  }

  void NoteTerminalFront()
  {
    if (gActiveBridgeSearchStats != nullptr)
      gActiveBridgeSearchStats->terminalFronts++;
  }

  void NoteEquivalentMovesCollapsed(const unsigned count)
  {
    if (gActiveBridgeSearchStats != nullptr)
      gActiveBridgeSearchStats->equivalentMovesCollapsed += count;
  }

  const char * AlphaMuObjectiveName(const AlphaMuObjective objective)
  {
    switch (objective)
    {
      case ALPHA_MU_OBJECTIVE_EXACT_TRICKS:
        return "exact_tricks";
      case ALPHA_MU_OBJECTIVE_CONTRACT_TARGET:
        return "contract_target";
      default:
        return "unknown";
    }
  }

  const char * AlphaMuSamplingPolicyName(const AlphaMuSamplingPolicy policy)
  {
    switch (policy)
    {
      case ALPHA_MU_SAMPLING_AUTO:
        return "auto";
      case ALPHA_MU_SAMPLING_CANONICAL:
        return "canonical";
      case ALPHA_MU_SAMPLING_STRATIFIED:
        return "stratified";
      default:
        return "unknown";
    }
  }

  // ========================================================================
  // Zobrist hashing and bridge transposition table implementation
  // ========================================================================

  ZobristTable gZobrist;
  static once_flag gZobristInitOnce;

  void InitZobrist()
  {
    call_once(gZobristInitOnce, []()
    {
      gZobrist.Init();
    });
  }

  unsigned long long HashBridgeState(const BridgeState& state)
  {
    InitZobrist();
    unsigned long long h = 0;

    // Hash player to move
    h ^= gZobrist.playerToMove[state.playerToMove & 3];

    // Hash max tricks won
    if (state.maxTricksWon >= 0 &&
        state.maxTricksWon < static_cast<int>(ZobristTable::MAX_TRICKS))
      h ^= gZobrist.maxTricksWon[state.maxTricksWon];

    // Hash trump suit (+1 so notrump=-1 maps to index 0)
    const int trumpIdx = state.trumpSuit + 1;
    if (trumpIdx >= 0 && trumpIdx < 5)
      h ^= gZobrist.trumpSuit[trumpIdx];

    if (state.objective == ALPHA_MU_OBJECTIVE_CONTRACT_TARGET)
    {
      const unsigned tgtIdx = static_cast<unsigned>(
        min(max(0, state.contractTargetTricks),
          static_cast<int>(ZobristTable::MAX_TRICKS + 1)));
      h ^= gZobrist.contractTarget[tgtIdx];
    }

    // Hash current trick cards
    for (unsigned t = 0; t < state.currentTrick.size(); t++)
    {
      const int ri = RankCharToIndex(state.currentTrick[t].rank);
      if (ri >= 0)
        h ^= gZobrist.currentTrickCard[t][state.currentTrick[t].suit][ri];
    }

    // Hash world mask
    for (unsigned w = 0; w < state.possibleWorlds.count && w < ZobristTable::MAX_WORLDS; w++)
    {
      if (state.possibleWorlds.Has(w))
        h ^= gZobrist.worldMaskBit[w];
    }

    // Hash card holdings per world
    for (unsigned w = 0; w < state.worlds.size(); w++)
    {
      if (! state.possibleWorlds.Has(w))
        continue;
      if (w >= ZobristTable::MAX_WORLDS)
        break;

      for (unsigned seat = 0; seat < 4; seat++)
      {
        for (unsigned suit = 0; suit < 4; suit++)
        {
          const string& cards = state.worlds[w].suits[seat][suit];
          for (unsigned c = 0; c < cards.size(); c++)
          {
            const int ri = RankCharToIndex(cards[c]);
            if (ri >= 0)
              h ^= gZobrist.card[w][seat][suit][ri];
          }
        }
      }
    }

    return h;
  }

  size_t ConfiguredAlphaMuTTMB()
  {
    const char * envVal = getenv("ALPHA_MU_TT_MB");
    if (envVal != nullptr && *envVal != '\0')
    {
      const long parsed = strtol(envVal, nullptr, 10);
      if (parsed > 0L)
      {
        const long clamped = min(max(1L, parsed), 16384L);
        return static_cast<size_t>(clamped);
      }
    }
#if ALPHA_MU_SANITIZER_BUILD
    return 16U;
#else
    return (sizeof(void *) >= 8U ? 128U : 32U);
#endif
  }

  size_t DefaultBridgeTTCapacity()
  {
    const size_t bytes = ConfiguredAlphaMuTTMB() * 1024ULL * 1024ULL;
    return max(static_cast<size_t>(4U), bytes / sizeof(BridgeTTEntry));
  }

  namespace
  {
    inline std::uint32_t MakeShardFrontHandle(
      const unsigned shardIdx,
      const size_t localIdx)
    {
      return ((static_cast<std::uint32_t>(shardIdx) & 0xFFU) << 24U) |
        (static_cast<std::uint32_t>(localIdx) & 0x00FFFFFFU);
    }

    inline size_t DecodeShardLocalFrontIndex(const std::uint32_t handle)
    {
      return static_cast<size_t>(handle & 0x00FFFFFFU);
    }
  }

  BridgeTranspositionTable::BridgeTranspositionTable(size_t capacityHint) :
    buckets(nullptr),
    bucketByteSize(0U),
    usedVmAllocate(false),
    shards(),
    capacity(4U),
    bucketCount(1U),
    bucketMask(0U),
    currentGeneration(1U),
    stored(0U)
  {
    size_t cap = 4U;
    while (cap < capacityHint && cap < (static_cast<size_t>(1ULL) << 30U))
      cap <<= 1U;
    capacity = cap;
    bucketCount = cap >> 2U;
    bucketMask = bucketCount - 1U;
    bucketByteSize = bucketCount * sizeof(BridgeTTBucket);

#if defined(__APPLE__) && !ALPHA_MU_SANITIZER_BUILD
    if (bucketByteSize >= (1U << 20U))
    {
      vm_address_t addr = 0;
      const kern_return_t kr = vm_allocate(
        mach_task_self(),
        &addr,
        static_cast<vm_size_t>(bucketByteSize),
        VM_FLAGS_ANYWHERE);
      if (kr == KERN_SUCCESS && addr != 0 && (addr & 127U) == 0U)
      {
        buckets = reinterpret_cast<BridgeTTBucket *>(addr);
        usedVmAllocate = true;
      }
    }
#endif

    if (buckets == nullptr)
    {
      void * rawPtr = nullptr;
      if (posix_memalign(&rawPtr, 128U, bucketByteSize) != 0 || rawPtr == nullptr)
        throw std::bad_alloc();
      memset(rawPtr, 0, bucketByteSize);
      buckets = static_cast<BridgeTTBucket *>(rawPtr);
      usedVmAllocate = false;
    }
  }

  BridgeTranspositionTable::~BridgeTranspositionTable()
  {
    if (buckets != nullptr)
    {
#if defined(__APPLE__) && !ALPHA_MU_SANITIZER_BUILD
      if (usedVmAllocate)
      {
        (void) vm_deallocate(
          mach_task_self(),
          reinterpret_cast<vm_address_t>(buckets),
          static_cast<vm_size_t>(bucketByteSize));
        buckets = nullptr;
        return;
      }
#endif
      free(buckets);
      buckets = nullptr;
    }
  }

  void BridgeTranspositionTable::Clear()
  {
    for (unsigned s = 0U; s < kShardCount; s++)
      shards[s].lock.lock();

    for (unsigned s = 0U; s < kShardCount; s++)
      shards[s].arena.clear();

    if (currentGeneration >= 65534U)
    {
      memset(buckets, 0, bucketByteSize);
      currentGeneration = 1U;
    }
    else
    {
      currentGeneration = static_cast<std::uint16_t>(currentGeneration + 1U);
    }
    stored.store(0U, std::memory_order_relaxed);

    for (unsigned s = 0U; s < kShardCount; s++)
      shards[kShardCount - 1U - s].lock.unlock();
  }

  bool BridgeTranspositionTable::ProbeCopy(
      unsigned long long hash,
      unsigned long long worldMaskBits,
      std::uint8_t requiredDepth,
      BridgeTTEntry& entryOut,
      ParetoFront * frontOut,
      bool * hasFrontOut,
      unsigned * collisionsOut) const
  {
    const size_t bIdx = static_cast<size_t>(hash) & bucketMask;
    const Shard& shard = shards[bIdx & (kShardCount - 1U)];
    std::lock_guard<AlphaMuSpinLock> guard(shard.lock);

    const std::uint16_t gen = currentGeneration;
    const BridgeTTBucket& bucket = buckets[bIdx];
    unsigned collisions = 0U;
    for (unsigned w = 0U; w < 4U; w++)
    {
      const BridgeTTEntry& e = bucket.ways[w];
      if (! e.occupied || e.generation != gen)
        continue;
      if (e.hash == hash && e.worldMaskBits == worldMaskBits)
      {
        entryOut = e;
        const bool copyFront =
          (frontOut != nullptr) &&
          (e.boundType != TT_BOUND_MOVE_ONLY) &&
          (e.frontIndex != UINT32_MAX) &&
          (e.depth == requiredDepth || e.depth == kTTExactTerminalDepth);
        if (copyFront)
          *frontOut = shard.arena[DecodeShardLocalFrontIndex(e.frontIndex)];
        if (hasFrontOut != nullptr)
          *hasFrontOut = copyFront;
        if (collisionsOut != nullptr)
          *collisionsOut = 0U;
        return true;
      }
      collisions++;
    }

    if (hasFrontOut != nullptr)
      *hasFrontOut = false;
    if (collisionsOut != nullptr)
      *collisionsOut = collisions;
    return false;
  }

  const BridgeTTEntry* BridgeTranspositionTable::ProbeEntry(
      unsigned long long hash,
      unsigned long long worldMaskBits) const
  {
    const size_t bIdx = static_cast<size_t>(hash) & bucketMask;
    const Shard& shard = shards[bIdx & (kShardCount - 1U)];
    std::lock_guard<AlphaMuSpinLock> guard(shard.lock);

    const std::uint16_t gen = currentGeneration;
    const BridgeTTBucket& bucket = buckets[bIdx];
    for (unsigned w = 0U; w < 4U; w++)
    {
      const BridgeTTEntry& e = bucket.ways[w];
      if (! e.occupied || e.generation != gen)
        continue;
      if (e.hash == hash && e.worldMaskBits == worldMaskBits)
        return &e;
    }
    return nullptr;
  }

  const ParetoFront* BridgeTranspositionTable::Probe(
      unsigned long long hash,
      unsigned long long worldMaskBits,
      std::uint8_t depth,
      TTBoundType requiredBound) const
  {
    const size_t bIdx = static_cast<size_t>(hash) & bucketMask;
    const Shard& shard = shards[bIdx & (kShardCount - 1U)];
    std::lock_guard<AlphaMuSpinLock> guard(shard.lock);

    const std::uint16_t gen = currentGeneration;
    const BridgeTTBucket& bucket = buckets[bIdx];
    for (unsigned w = 0U; w < 4U; w++)
    {
      const BridgeTTEntry& e = bucket.ways[w];
      if (! e.occupied || e.generation != gen)
        continue;
      if (e.hash == hash && e.worldMaskBits == worldMaskBits)
      {
        if (e.boundType == requiredBound &&
            e.boundType != TT_BOUND_MOVE_ONLY &&
            e.frontIndex != UINT32_MAX &&
            (e.depth == depth || e.depth == kTTExactTerminalDepth))
        {
          return &shard.arena[DecodeShardLocalFrontIndex(e.frontIndex)];
        }
        return nullptr;
      }
    }
    return nullptr;
  }

  unsigned BridgeTranspositionTable::CountProbeCollisions(
      unsigned long long hash,
      unsigned long long worldMaskBits) const
  {
    const size_t bIdx = static_cast<size_t>(hash) & bucketMask;
    const Shard& shard = shards[bIdx & (kShardCount - 1U)];
    std::lock_guard<AlphaMuSpinLock> guard(shard.lock);

    unsigned collisions = 0U;
    const std::uint16_t gen = currentGeneration;
    const BridgeTTBucket& bucket = buckets[bIdx];
    for (unsigned w = 0U; w < 4U; w++)
    {
      const BridgeTTEntry& e = bucket.ways[w];
      if (! e.occupied || e.generation != gen)
        continue;
      if (e.hash == hash && e.worldMaskBits == worldMaskBits)
        break;
      collisions++;
    }
    return collisions;
  }

  void BridgeTranspositionTable::StoreWithMove(
      unsigned long long hash,
      unsigned long long worldMaskBits,
      const ParetoFront* front,
      std::uint8_t depth,
      TTBoundType boundType,
      const BridgeMove* bestMove)
  {
    const size_t bIdx = static_cast<size_t>(hash) & bucketMask;
    const unsigned shardIdx = static_cast<unsigned>(bIdx & (kShardCount - 1U));
    Shard& shard = shards[shardIdx];
    std::lock_guard<AlphaMuSpinLock> guard(shard.lock);

    const std::uint16_t gen = currentGeneration;
    BridgeTTBucket& bucket = buckets[bIdx];
    unsigned matchWay = 4U;
    unsigned freeWay = 4U;
    unsigned replaceWay = 0U;
    int lowestPriority = 0x7FFFFFFF;

    const auto entryPriority = [](const BridgeTTEntry& entry) -> int
    {
      const int kindBonus =
        (entry.boundType == TT_BOUND_MOVE_ONLY ? 0 :
         (entry.boundType == TT_BOUND_EXACT ? 2 : 1));
      return static_cast<int>(entry.depth) * 4 + kindBonus;
    };

    for (unsigned w = 0U; w < 4U; w++)
    {
      const BridgeTTEntry& e = bucket.ways[w];
      if (! e.occupied || e.generation != gen)
      {
        if (freeWay == 4U)
          freeWay = w;
        continue;
      }

      if (e.hash == hash && e.worldMaskBits == worldMaskBits)
      {
        matchWay = w;
        break;
      }

      const int prio = entryPriority(e);
      if (prio < lowestPriority)
      {
        lowestPriority = prio;
        replaceWay = w;
      }
    }

    if (matchWay < 4U)
    {
      BridgeTTEntry& e = bucket.ways[matchWay];
      if (bestMove != nullptr && bestMove->suit >= 0 && bestMove->suit < 4 &&
          (depth >= e.depth || e.bestMoveSuit >= 4U))
      {
        e.bestMoveSuit = static_cast<std::uint8_t>(bestMove->suit);
        e.bestMoveRank = bestMove->rank;
      }

      if (front != nullptr)
      {
        const bool shouldUpgrade =
          (e.boundType == TT_BOUND_MOVE_ONLY) ||
          (depth > e.depth) ||
          (depth == e.depth &&
           (boundType == TT_BOUND_EXACT || e.boundType != TT_BOUND_EXACT));
        if (shouldUpgrade)
        {
          if (e.frontIndex == UINT32_MAX)
          {
            if (shard.arena.size() >= 0x00FFFFFEU)
              return;
            const size_t localIdx = shard.arena.size();
            shard.arena.push_back(*front);
            e.frontIndex = MakeShardFrontHandle(shardIdx, localIdx);
          }
          else
          {
            shard.arena[DecodeShardLocalFrontIndex(e.frontIndex)] = *front;
          }
          e.depth = depth;
          e.boundType = boundType;
        }
      }
      return;
    }

    if (freeWay < 4U)
    {
      BridgeTTEntry& e = bucket.ways[freeWay];
      e.hash = hash;
      e.worldMaskBits = worldMaskBits;
      if (front != nullptr)
      {
        if (shard.arena.size() >= 0x00FFFFFEU)
          return;
        const size_t localIdx = shard.arena.size();
        shard.arena.push_back(*front);
        e.frontIndex = MakeShardFrontHandle(shardIdx, localIdx);
      }
      else
      {
        e.frontIndex = UINT32_MAX;
      }
      e.generation = gen;
      e.depth = depth;
      e.boundType = boundType;
      if (bestMove != nullptr && bestMove->suit >= 0 && bestMove->suit < 4)
      {
        e.bestMoveSuit = static_cast<std::uint8_t>(bestMove->suit);
        e.bestMoveRank = bestMove->rank;
      }
      else
      {
        e.bestMoveSuit = 0xFFU;
        e.bestMoveRank = '\0';
      }
      e.occupied = true;
      stored.fetch_add(1U, std::memory_order_relaxed);
      return;
    }

    BridgeTTEntry& victim = bucket.ways[replaceWay];
    if (front == nullptr && static_cast<int>(depth) * 4 <= lowestPriority)
      return;

    victim.hash = hash;
    victim.worldMaskBits = worldMaskBits;
    if (front != nullptr)
    {
      if (victim.frontIndex == UINT32_MAX)
      {
        if (shard.arena.size() >= 0x00FFFFFEU)
          return;
        const size_t localIdx = shard.arena.size();
        shard.arena.push_back(*front);
        victim.frontIndex = MakeShardFrontHandle(shardIdx, localIdx);
      }
      else
      {
        shard.arena[DecodeShardLocalFrontIndex(victim.frontIndex)] = *front;
      }
    }
    victim.generation = gen;
    victim.depth = depth;
    victim.boundType = boundType;
    if (bestMove != nullptr && bestMove->suit >= 0 && bestMove->suit < 4)
    {
      victim.bestMoveSuit = static_cast<std::uint8_t>(bestMove->suit);
      victim.bestMoveRank = bestMove->rank;
    }
    else
    {
      victim.bestMoveSuit = 0xFFU;
      victim.bestMoveRank = '\0';
    }
    victim.occupied = true;
  }

  void BridgeTranspositionTable::Store(
      unsigned long long hash,
      unsigned long long worldMaskBits,
      const ParetoFront& front,
      std::uint8_t depth,
      TTBoundType boundType)
  {
    StoreWithMove(hash, worldMaskBits, &front, depth, boundType, nullptr);
  }


void Fail(const string& msg)
  {
    throw runtime_error(msg);
  }

void Check(const bool condition, const string& msg)
  {
    if (! condition)
      Fail(msg);
  }

  // Bridge-state assembly/search helpers now live in alpha_mu_bridge.cpp.
  // World-construction/information-state helpers live in alpha_mu_worlds.cpp.
  // Front/outcome-vector and toy-search helpers live in alpha_mu_front.cpp.

double BenchmarkCheckpointIntervalSeconds()
  {
    const char * value = getenv("DDS_ALPHA_MU_BENCHMARK_CHECKPOINT_SECONDS");
    if (value == nullptr || *value == '\0')
      return 0.0;

    const double parsed = atof(value);
    return (parsed > 0.0 ? parsed : 0.0);
  }
double BenchmarkProgressIntervalSeconds()
  {
    const char * value = getenv("DDS_ALPHA_MU_BENCHMARK_PROGRESS_SECONDS");
    if (value != nullptr && *value != '\0')
    {
      const double parsed = atof(value);
      if (parsed > 0.0)
        return parsed;
    }

    return BenchmarkCheckpointIntervalSeconds();
  }
void MaybeReportBenchmarkBoardProgressCounts(
    const unsigned activeWorlds,
    const unsigned currentTrickSize,
    const int playerToMove,
    const int tricksRemaining,
    const SearchExecutionContext& context)
  {
    BenchmarkBoardProgressContext * progress = context.benchmarkProgress;
    if (progress == nullptr || progress->reportIntervalSeconds <= 0.0)
    {
      return;
    }

    progress->recursiveCalls++;
    if ((progress->recursiveCalls & 0x3FFULL) != 0ULL)
      return;

    const double boardElapsed = chrono::duration<double>(
      chrono::steady_clock::now() - progress->boardStart).count();
    if (boardElapsed < progress->nextReportSeconds)
      return;

    const double totalElapsed = chrono::duration<double>(
      chrono::steady_clock::now() - progress->totalStart).count();

    cout.setf(ios::fixed);
    cout << setprecision(6);
    cout << "ALPHA_MU_BENCHMARK_PROGRESS method="
         << progress->method
         << " file=" << progress->handFile
         << " board=" << progress->boardNumber
         << " total_boards=" << progress->totalBoards
         << " depth=" << progress->depth
         << " parallel=" << AlphaMuParallelModeName(progress->parallelMode)
         << " worker_backend=" << AlphaMuWorkerBackendName(progress->workerBackend)
         << " board_workers=" << progress->boardWorkers
         << " root_workers=" << progress->rootWorkers
         << " dds_thread_id=" << progress->ddsThreadId
         << " configured_board_workers=" << progress->configuredBoardWorkers
         << " board_elapsed_seconds=" << boardElapsed
         << " elapsed_seconds=" << totalElapsed
         << " recursive_calls=" << progress->recursiveCalls
         << " dds_leaf_calls=" << progress->ddsLeafCalls
         << " dds_leaf_seconds=" << progress->ddsLeafSeconds
         << " tricks_remaining=" << tricksRemaining
         << " active_worlds=" << activeWorlds
         << " current_trick_size=" << currentTrickSize
         << " player=" << playerToMove
         << endl;

    while (progress->nextReportSeconds <= boardElapsed)
      progress->nextReportSeconds += progress->reportIntervalSeconds;
  }

void MaybeReportBenchmarkBoardProgress(
    const BridgeState& state,
    const int tricksRemaining,
    const SearchExecutionContext& context)
  {
    MaybeReportBenchmarkBoardProgressCounts(
      state.possibleWorlds.PopCount(),
      static_cast<unsigned>(state.currentTrick.size()),
      state.playerToMove,
      tricksRemaining,
      context);
  }
}
