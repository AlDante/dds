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
    for (unsigned w = 0; w < state.possibleWorlds.count && w < 64; w++)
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

unsigned BoardsToBenchmark(
    const HandFileData& data,
    const int maxBoards)
  {
    return static_cast<unsigned>(
      (maxBoards > 0 ? min(data.number, maxBoards) : data.number));
  }
set<unsigned> ParseSkippedBoardNumbers(
    const string& skipSpec,
    const unsigned availableBoards)
  {
    set<unsigned> skipped;
    if (skipSpec.empty())
      return skipped;

    const vector<string> parts = SplitString(skipSpec, ',', false);
    for (const auto& token : parts)
    {
      const size_t dash = token.find('-');
      if (dash == string::npos)
      {
        const int boardNumber = atoi(token.c_str());
        Check(boardNumber > 0,
          "benchmark skip-board spec should use positive 1-based board numbers");
        Check(static_cast<unsigned>(boardNumber) <= availableBoards,
          "benchmark skip-board spec should not reference a board beyond the selected hand-file range");
        skipped.insert(static_cast<unsigned>(boardNumber));
        continue;
      }

      const int startBoard = atoi(token.substr(0, dash).c_str());
      const int endBoard = atoi(token.substr(dash + 1).c_str());
      Check(startBoard > 0 && endBoard > 0 && startBoard <= endBoard,
        "benchmark skip-board ranges should be positive increasing 1-based ranges");
      Check(static_cast<unsigned>(endBoard) <= availableBoards,
        "benchmark skip-board range should not extend beyond the selected hand-file range");
      for (int boardNumber = startBoard; boardNumber <= endBoard; boardNumber++)
        skipped.insert(static_cast<unsigned>(boardNumber));
    }

    return skipped;
  }
vector<unsigned> SelectBenchmarkBoardNumbers(
    const HandFileData& data,
    const int maxBoards,
    const string& skipSpec)
  {
    const unsigned candidateBoards = BoardsToBenchmark(data, maxBoards);
    const set<unsigned> skipped = ParseSkippedBoardNumbers(skipSpec, candidateBoards);
    vector<unsigned> selectedBoards;
    for (unsigned boardNumber = 1; boardNumber <= candidateBoards; boardNumber++)
    {
      if (skipped.find(boardNumber) == skipped.end())
        selectedBoards.push_back(boardNumber);
    }
    return selectedBoards;
  }

  double BenchmarkProgressIntervalSeconds();

  namespace
  {
    struct AlphaMuBenchmarkBoardResult
    {
      unsigned boardNumber;
      double boardElapsedSeconds;
      double completionElapsedSeconds;
      unsigned mismatches;
      unsigned long long searchNodes;
      unsigned long long ddsLeafCalls;
      double ddsLeafSeconds;
      double bridgeSearchSeconds;

      AlphaMuBenchmarkBoardResult() :
        boardNumber(0),
        boardElapsedSeconds(0.0),
        completionElapsedSeconds(0.0),
        mismatches(0),
        searchNodes(0ULL),
        ddsLeafCalls(0ULL),
        ddsLeafSeconds(0.0),
        bridgeSearchSeconds(0.0)
      {
      }
    };

    int ClampDDSBenchmarkThreadId(
      const int requestedThreadId,
      const int configuredThreads)
    {
      if (configuredThreads <= 1)
        return 0;

      return min(max(0, requestedThreadId), configuredThreads - 1);
    }

    unsigned DetermineAlphaMuBoardWorkerCount(
      const AlphaMuBenchmarkOptions& options,
      const unsigned boardsToTest,
      int& baseThreadId)
    {
      if (options.parallelMode != ALPHA_MU_PARALLEL_BOARD || boardsToTest <= 1U)
      {
        baseThreadId = max(0, options.ddsThreadId);
        return 1U;
      }

      SetMaxThreads(max(1, options.boardWorkers));

      DDSInfo info;
      memset(&info, 0, sizeof(info));
      GetDDSInfo(&info);

      const int configuredThreads = max(1, info.noOfThreads);
      baseThreadId = ClampDDSBenchmarkThreadId(options.ddsThreadId,
        configuredThreads);
      const unsigned availableWorkers = static_cast<unsigned>(
        max(1, configuredThreads - baseThreadId));
      const unsigned requestedWorkers = static_cast<unsigned>(
        max(1, options.boardWorkers));
      return min(boardsToTest, min(requestedWorkers, availableWorkers));
    }

    void RunAlphaMuBoardWorkersSTL(
      const unsigned boardWorkerCount,
      const function<void(unsigned)>& worker)
    {
      vector<thread> workers;
      workers.reserve(boardWorkerCount);
      for (unsigned workerIndex = 0; workerIndex < boardWorkerCount; workerIndex++)
        workers.push_back(thread(worker, workerIndex));

      for (auto& workerThread : workers)
        workerThread.join();
    }

    void RunAlphaMuBoardWorkersGCD(
      const unsigned boardWorkerCount,
      const function<void(unsigned)>& worker)
    {
#if defined(__APPLE__) && defined(DDS_THREADS_GCD)
      atomic<bool> stop(false);
      exception_ptr workerFailure;
      mutex workerFailureMutex;
      atomic<bool> * const stopPtr = &stop;
      exception_ptr * const workerFailurePtr = &workerFailure;
      mutex * const workerFailureMutexPtr = &workerFailureMutex;

      dispatch_apply(static_cast<size_t>(boardWorkerCount),
        dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_HIGH, 0),
        ^(size_t workerIndex)
      {
        if (stopPtr->load())
          return;

        try
        {
          worker(static_cast<unsigned>(workerIndex));
        }
        catch (...)
        {
          stopPtr->store(true);
          lock_guard<mutex> lock(* workerFailureMutexPtr);
          if (! *workerFailurePtr)
            *workerFailurePtr = current_exception();
        }
      });

      if (workerFailure)
        rethrow_exception(workerFailure);
#else
      UNUSED(boardWorkerCount);
      UNUSED(worker);
      Fail("benchmark_alpha worker backend gcd is only available on Apple builds with DDS GCD support");
#endif
    }

    void RunAlphaMuBoardWorkers(
      const AlphaMuWorkerBackend workerBackend,
      const unsigned boardWorkerCount,
      const function<void(unsigned)>& worker)
    {
      switch (workerBackend)
      {
        case ALPHA_MU_WORKER_BACKEND_STL:
          RunAlphaMuBoardWorkersSTL(boardWorkerCount, worker);
          return;

        case ALPHA_MU_WORKER_BACKEND_GCD:
          RunAlphaMuBoardWorkersGCD(boardWorkerCount, worker);
          return;

        default:
          Fail("benchmark_alpha worker backend is unknown");
          return;
      }
    }

    AlphaMuBenchmarkBoardResult RunAlphaMuBenchmarkBoard(
      const HandFileData& data,
      const string& resolvedHandFile,
      const unsigned totalBoards,
      const unsigned boardNumber,
      const AlphaMuBenchmarkOptions& options,
      const int configuredBoardWorkers,
      const int ddsThreadId,
      const chrono::steady_clock::time_point benchmarkStart,
      const bool enableProgress)
    {
      const unsigned boardIndex = boardNumber - 1U;
      const chrono::steady_clock::time_point boardStart =
        chrono::steady_clock::now();
      const BridgeState state = MakeBridgeStateFromDDSDeal(data.dealList[boardIndex]);

      BenchmarkBoardProgressContext progress;
      progress.method = "alpha_mu";
      progress.handFile = resolvedHandFile;
      progress.boardNumber = boardNumber;
      progress.totalBoards = totalBoards;
      progress.depth = options.depth;
      progress.parallelMode = options.parallelMode;
      progress.workerBackend = options.workerBackend;
      progress.boardWorkers = options.boardWorkers;
      progress.rootWorkers = options.rootWorkers;
      progress.ddsThreadId = ddsThreadId;
      progress.configuredBoardWorkers = configuredBoardWorkers;
      progress.reportIntervalSeconds = (enableProgress ?
        BenchmarkProgressIntervalSeconds() : 1.0e30);
      progress.totalStart = benchmarkStart;
      progress.boardStart = boardStart;
      progress.nextReportSeconds = progress.reportIntervalSeconds;

      const SearchExecutionContext searchContext = MakeSearchExecutionContext(
        ddsThreadId,
        &progress,
        options.parallelMode,
        options.workerBackend,
        options.boardWorkers,
        options.rootWorkers);

      const ParetoFront front = SearchBridgeState(state, options.depth,
        searchContext);
      const int alphaScore = SingleWorldFrontScore(front, options.depth,
        static_cast<int>(boardIndex));

      AlphaMuBenchmarkBoardResult result;
      result.boardNumber = boardNumber;
      result.boardElapsedSeconds = chrono::duration<double>(
        chrono::steady_clock::now() - boardStart).count();
      result.completionElapsedSeconds = chrono::duration<double>(
        chrono::steady_clock::now() - benchmarkStart).count();
      result.mismatches = static_cast<unsigned>(
        alphaScore != BestScore(data.futList[boardIndex]));
      result.searchNodes = max(1ULL, progress.recursiveCalls);
      result.ddsLeafCalls = progress.ddsLeafCalls;
      result.ddsLeafSeconds = progress.ddsLeafSeconds;
      result.bridgeSearchSeconds = max(0.0,
        result.boardElapsedSeconds - result.ddsLeafSeconds);
      return result;
    }
  }

double BenchmarkCheckpointIntervalSeconds();
void ReportBenchmarkCheckpoint(
    const BenchmarkMethodSummary& summary,
    const unsigned completedBoards,
    const double elapsedSeconds);
double BenchmarkProgressIntervalSeconds();
void ReportBenchmarkBoardTiming(
    const BenchmarkMethodSummary& summary,
    const unsigned boardNumber,
    const double boardElapsedSeconds,
    const double totalElapsedSeconds,
    const unsigned long long searchNodes,
    const unsigned long long ddsLeafCalls,
    const double ddsLeafSeconds,
    const double bridgeSearchSeconds);
BenchmarkMethodSummary BenchmarkDDSExactBoards(
    const string& handFile,
    const int maxBoards,
    const string& skipSpec)
  {
    HandFileData data;
    LoadHandFile(handFile, data);
    Check(data.number > 0,
      "DDS benchmark requires at least one board in the selected hand file");

    BenchmarkMethodSummary summary;
    summary.method = "dds";
    summary.handFile = ResolvePath(handFile);
    summary.parallelMode = ALPHA_MU_PARALLEL_SERIAL;
    summary.workerBackend = ALPHA_MU_WORKER_BACKEND_STL;
    summary.boardWorkers = 1;
    summary.rootWorkers = 1;
    summary.ddsThreadId = 0;
    summary.configuredBoardWorkers = 1;
    const vector<unsigned> boardNumbers = SelectBenchmarkBoardNumbers(data, maxBoards,
      skipSpec);
    summary.boardsTested = static_cast<unsigned>(boardNumbers.size());
    Check(summary.boardsTested > 0,
      "DDS benchmark selected zero boards to test");

    SetMaxThreads(0);
    const double checkpointSeconds = BenchmarkCheckpointIntervalSeconds();
    const chrono::steady_clock::time_point start = chrono::steady_clock::now();
    double lastCheckpoint = 0.0;
    for (unsigned i = 0; i < boardNumbers.size(); i++)
    {
      const unsigned boardNumber = boardNumbers[i];
      const chrono::steady_clock::time_point boardStart =
        chrono::steady_clock::now();
      const unsigned boardIndex = boardNumber - 1U;
      const int score = SolveDDSLeafWorld(data, static_cast<int>(boardIndex), 0);
      if (score != BestScore(data.futList[boardIndex]))
        summary.mismatches++;

      const double boardElapsed = chrono::duration<double>(
        chrono::steady_clock::now() - boardStart).count();
      summary.perBoardSeconds.push_back(boardElapsed);
      const double elapsed = chrono::duration<double>(
        chrono::steady_clock::now() - start).count();
      ReportBenchmarkBoardTiming(summary, boardNumber, boardElapsed, elapsed);

      if (checkpointSeconds > 0.0)
      {
        if ((elapsed - lastCheckpoint >= checkpointSeconds) ||
            (i + 1 == boardNumbers.size()))
        {
          ReportBenchmarkCheckpoint(summary, i + 1, elapsed);
          lastCheckpoint = elapsed;
        }
      }
    }
    const chrono::steady_clock::time_point end = chrono::steady_clock::now();
    summary.elapsedSeconds = chrono::duration<double>(end - start).count();
    return summary;
  }
BenchmarkMethodSummary BenchmarkAlphaMuExactBoards(
    const AlphaMuBenchmarkOptions& rawOptions)
  {
    const AlphaMuBenchmarkOptions options =
      NormalizeAlphaMuBenchmarkOptions(rawOptions);
    Check(options.depth >= 0,
      "alpha-mu benchmark depth should be non-negative");

    HandFileData data;
    LoadHandFile(options.handFile, data);
    Check(data.number > 0,
      "alpha-mu benchmark requires at least one board in the selected hand file");

    BenchmarkMethodSummary summary;
    summary.method = "alpha_mu";
    summary.handFile = ResolvePath(options.handFile);
    summary.parallelMode = options.parallelMode;
    summary.workerBackend = options.workerBackend;
    summary.boardWorkers = options.boardWorkers;
    summary.rootWorkers = options.rootWorkers;
    const vector<unsigned> boardNumbers = SelectBenchmarkBoardNumbers(data,
      options.maxBoards, options.skipSpec);
    summary.boardsTested = static_cast<unsigned>(boardNumbers.size());
    summary.depth = options.depth;
    Check(summary.boardsTested > 0,
      "alpha-mu benchmark selected zero boards to test");

    int baseThreadId = 0;
    const unsigned boardWorkerCount = DetermineAlphaMuBoardWorkerCount(options,
      summary.boardsTested, baseThreadId);
    if (boardWorkerCount <= 1U)
      SetMaxThreads(0);

    DDSInfo info;
    memset(&info, 0, sizeof(info));
    GetDDSInfo(&info);
    baseThreadId = ClampDDSBenchmarkThreadId(baseThreadId,
      max(1, info.noOfThreads));
    summary.ddsThreadId = baseThreadId;
    summary.configuredBoardWorkers = static_cast<int>(boardWorkerCount);

    const double checkpointSeconds = BenchmarkCheckpointIntervalSeconds();
    const chrono::steady_clock::time_point start = chrono::steady_clock::now();
    double lastCheckpoint = 0.0;

    if (boardWorkerCount <= 1U)
    {
      for (unsigned i = 0; i < boardNumbers.size(); i++)
      {
        const AlphaMuBenchmarkBoardResult result = RunAlphaMuBenchmarkBoard(data,
          summary.handFile, summary.boardsTested, boardNumbers[i], options,
          summary.configuredBoardWorkers,
          baseThreadId, start, true);
        summary.mismatches += result.mismatches;
        summary.searchNodes += result.searchNodes;
        summary.ddsLeafCalls += result.ddsLeafCalls;
        summary.ddsLeafSeconds += result.ddsLeafSeconds;
        summary.bridgeSearchSeconds += result.bridgeSearchSeconds;
        summary.perBoardSeconds.push_back(result.boardElapsedSeconds);
        ReportBenchmarkBoardTiming(summary, result.boardNumber,
          result.boardElapsedSeconds, result.completionElapsedSeconds,
          result.searchNodes, result.ddsLeafCalls, result.ddsLeafSeconds,
          result.bridgeSearchSeconds);

        if (checkpointSeconds > 0.0)
        {
          if ((result.completionElapsedSeconds - lastCheckpoint >= checkpointSeconds) ||
              (i + 1 == boardNumbers.size()))
          {
            ReportBenchmarkCheckpoint(summary, i + 1,
              result.completionElapsedSeconds);
            lastCheckpoint = result.completionElapsedSeconds;
          }
        }
      }
    }
    else
    {
      vector<AlphaMuBenchmarkBoardResult> results(boardNumbers.size());
      atomic<unsigned> nextBoardIndex(0U);
      exception_ptr workerFailure;
      mutex workerFailureMutex;

      const auto worker = [&](const unsigned workerIndex)
      {
        try
        {
          while (true)
          {
            const unsigned index = nextBoardIndex.fetch_add(1U);
            if (index >= boardNumbers.size())
              break;

            results[index] = RunAlphaMuBenchmarkBoard(data, summary.handFile,
              summary.boardsTested, boardNumbers[index], options,
              summary.configuredBoardWorkers,
              baseThreadId + static_cast<int>(workerIndex), start, false);
          }
        }
        catch (...)
        {
          lock_guard<mutex> lock(workerFailureMutex);
          if (! workerFailure)
            workerFailure = current_exception();
        }
      };

      RunAlphaMuBoardWorkers(options.workerBackend, boardWorkerCount, worker);

      if (workerFailure)
        rethrow_exception(workerFailure);

      double reportedElapsedSeconds = 0.0;
      for (unsigned i = 0; i < results.size(); i++)
      {
        summary.mismatches += results[i].mismatches;
        summary.searchNodes += results[i].searchNodes;
        summary.ddsLeafCalls += results[i].ddsLeafCalls;
        summary.ddsLeafSeconds += results[i].ddsLeafSeconds;
        summary.bridgeSearchSeconds += results[i].bridgeSearchSeconds;
        summary.perBoardSeconds.push_back(results[i].boardElapsedSeconds);
        reportedElapsedSeconds = max(reportedElapsedSeconds,
          results[i].completionElapsedSeconds);
        ReportBenchmarkBoardTiming(summary, results[i].boardNumber,
          results[i].boardElapsedSeconds, reportedElapsedSeconds,
          results[i].searchNodes, results[i].ddsLeafCalls,
          results[i].ddsLeafSeconds, results[i].bridgeSearchSeconds);

        if (checkpointSeconds > 0.0)
        {
          if ((reportedElapsedSeconds - lastCheckpoint >= checkpointSeconds) ||
              (i + 1 == results.size()))
          {
            ReportBenchmarkCheckpoint(summary, i + 1, reportedElapsedSeconds);
            lastCheckpoint = reportedElapsedSeconds;
          }
        }
      }
    }

    const chrono::steady_clock::time_point end = chrono::steady_clock::now();
    summary.elapsedSeconds = chrono::duration<double>(end - start).count();
    return summary;
  }
BenchmarkMethodSummary BenchmarkAlphaMuExactBoards(
    const string& handFile,
    const int depth,
    const int maxBoards,
    const string& skipSpec)
  {
    AlphaMuBenchmarkOptions options;
    options.handFile = handFile;
    options.depth = depth;
    options.maxBoards = maxBoards;
    options.skipSpec = skipSpec;
    return BenchmarkAlphaMuExactBoards(options);
  }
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
DDSVsAlphaMuComparison CompareDDSAndAlphaMu(
    const string& handFile,
    const int maxDepth,
    const int maxBoards)
  {
    Check(maxDepth >= 0,
      "DDS comparison max depth should be non-negative");

    HandFileData data;
    LoadHandFile(handFile, data);
    Check(data.number > 0,
      "DDS comparison requires at least one board in the selected hand file");

    const unsigned boardsToTest = BoardsToBenchmark(data, maxBoards);
    Check(boardsToTest > 0,
      "DDS comparison selected zero boards to test");

    DDSVsAlphaMuComparison summary;
    summary.handFile = ResolvePath(handFile);
    summary.boardsTested = boardsToTest;

    SetMaxThreads(0);
    const chrono::steady_clock::time_point ddsStart =
      chrono::steady_clock::now();
    vector<int> ddsScores(boardsToTest, 0);
    for (unsigned i = 0; i < boardsToTest; i++)
      ddsScores[i] = SolveDDSLeafWorld(data, static_cast<int>(i), 0);
    const chrono::steady_clock::time_point ddsEnd =
      chrono::steady_clock::now();

    summary.ddsElapsedSeconds = chrono::duration<double>(ddsEnd - ddsStart).
      count();

    for (int depth = 0; depth <= maxDepth; depth++)
    {
      DDSVsAlphaMuDepthTiming depthTiming;
      depthTiming.depth = depth;

      const chrono::steady_clock::time_point alphaStart =
        chrono::steady_clock::now();
      for (unsigned i = 0; i < boardsToTest; i++)
      {
        const BridgeState state = MakeBridgeStateFromDDSDeal(data.dealList[i]);
        const ParetoFront front = SearchBridgeState(state, depth);
        const int alphaScore = SingleWorldFrontScore(front, depth,
          static_cast<int>(i));
        if (alphaScore != ddsScores[i])
          depthTiming.mismatches++;
      }
      const chrono::steady_clock::time_point alphaEnd =
        chrono::steady_clock::now();

      depthTiming.elapsedSeconds = chrono::duration<double>(
        alphaEnd - alphaStart).count();
      summary.alphaMuDepths.push_back(depthTiming);
    }

    return summary;
  }
void LoadHandFile(
    const string& fname,
    HandFileData& data)
  {
    const string path = ResolvePath(fname);
    if (! read_file(path,
        data.number,
        data.GIBmode,
        &data.dealerList,
        &data.vulList,
        &data.dealList,
        &data.futList,
        &data.tableList,
        &data.parList,
        &data.dealerParList,
        &data.playList,
        &data.traceList))
    {
      Fail("read_file failed for " + path);
    }
  }
int SolveDDSLeafWorld(
    const HandFileData& data,
    const int index,
    const int thrId)
  {
    futureTricks fut;
    memset(&fut, 0, sizeof(fut));

    const int ret = SolveBoardPBN(data.dealList[index], -1, 1, 1, &fut, thrId);
    CheckDDS(ret, "SolveBoardPBN DDS leaf demo");

    return BestScore(fut);
  }
void CheckDDSLeafBestScores(
    const HandFileData& data,
    const vector<int>& bestScores)
  {
    Check(static_cast<int>(bestScores.size()) == data.number,
      "DDS leaf evaluation should return one score per world");

    for (int i = 0; i < data.number; i++)
    {
      const int goldenBest = BestScore(data.futList[i]);
      Check(bestScores[static_cast<unsigned>(i)] == goldenBest,
        "DDS leaf demo optimum should match the golden FUT optimum");
    }
  }
DDSLeafEvalResult EvaluateDDSLeafThresholdSerial(
    const HandFileData& data,
    const int target)
  {
    DDSLeafEvalResult result(static_cast<unsigned>(data.number));
    result.leaf.valid = WorldMask::All(static_cast<unsigned>(data.number));
    result.workerCount = 1;

    for (int i = 0; i < data.number; i++)
    {
      const int best = SolveDDSLeafWorld(data, i, 0);
      result.bestScores[static_cast<unsigned>(i)] = best;
      result.leaf.values[static_cast<unsigned>(i)] = (best >= target ? 1 : 0);
    }

    CheckDDSLeafBestScores(data, result.bestScores);
    return result;
  }
DDSLeafEvalResult EvaluateDDSLeafThresholdParallel(
    const HandFileData& data,
    const int target,
    const int requestedThreads)
  {
    DDSLeafEvalResult result(static_cast<unsigned>(data.number));
    result.leaf.valid = WorldMask::All(static_cast<unsigned>(data.number));

    DDSInfo info;
    memset(&info, 0, sizeof(info));
    GetDDSInfo(&info);

    (void) requestedThreads;
    Check(info.noOfThreads >= 1,
      "DDS should expose at least one configured thread for leaf parallelization");
    result.workerCount = max(1, min(data.number, info.noOfThreads));

    boardsPBN boards;
    memset(&boards, 0, sizeof(boards));
    boards.noOfBoards = data.number;

    for (int i = 0; i < data.number; i++)
    {
      boards.deals[i] = data.dealList[i];
      boards.target[i] = -1;
      boards.solutions[i] = 1;
      boards.mode[i] = 1;
    }

    solvedBoards solved;
    memset(&solved, 0, sizeof(solved));

    const int ret = SolveAllBoards(&boards, &solved);
    CheckDDS(ret, "SolveAllBoards DDS leaf demo");
    Check(solved.noOfBoards == data.number,
      "parallel DDS leaf evaluation should solve every requested world");

    for (int i = 0; i < data.number; i++)
    {
      const int best = BestScore(solved.solvedBoard[i]);
      result.bestScores[static_cast<unsigned>(i)] = best;
      result.leaf.values[static_cast<unsigned>(i)] = (best >= target ? 1 : 0);
    }

    CheckDDSLeafBestScores(data, result.bestScores);
    return result;
  }
}
