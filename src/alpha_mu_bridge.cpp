/**
 * @file alpha_mu_bridge.cpp
 * @brief Bridge-state assembly, move generation, legality checking, DDS leaf
 *        evaluation, and recursive bridge-backed alpha-mu search.
 *
 * Copyright 2026 by David Jenkins.  All rights reserved.
 */

#include "alpha_mu/bridge.h"
#include "SafeCopy.h"

#include <memory>
#include <thread>

#if defined(__APPLE__) && defined(DDS_THREADS_GCD)
#include <dispatch/dispatch.h>
#include <pthread.h>
#endif

namespace alpha_mu
{
  using namespace std;

#ifndef NDEBUG
  /** @brief Enforce the Stage 0 compact-world mask invariant for bridge search. */
  static void DebugCheckWorldMaskCapacity(
    const unsigned worldCount,
    const string& context)
  {
    ostringstream oss;
    oss << context
        << " requires at most 64 worlds because WorldMask is backed by one 64-bit word"
        << " (got " << worldCount << ")";
    Check(worldCount <= 64U, oss.str());
  }

  /** @brief Enforce Stage 0 consistency between the active-world mask and the world vector. */
  static void DebugCheckBridgeStateMaskConsistency(
    const BridgeState& state,
    const string& context)
  {
    DebugCheckWorldMaskCapacity(static_cast<unsigned>(state.worlds.size()), context);
    Check(state.possibleWorlds.count == state.worlds.size(),
      context + " should keep BridgeState.worlds and possibleWorlds.count in sync");
    if (state.possibleWorlds.count < 64U)
    {
      const unsigned long long mask =
        (state.possibleWorlds.count == 0U ? 0ULL :
          ((1ULL << state.possibleWorlds.count) - 1ULL));
      Check((state.possibleWorlds.bits & ~mask) == 0ULL,
        context + " should not set active-world bits outside the compacted world vector");
    }
  }

  /** @brief Enforce Stage 0 partial-trick and seat-order invariants for bridge search. */
  static void DebugCheckBridgeStateTrickConsistency(
    const BridgeState& state,
    const string& context)
  {
    Check(state.currentTrick.size() == state.currentTrickPlayers.size(),
      context + " should keep currentTrick and currentTrickPlayers aligned");
    Check(state.currentTrick.size() <= 3U,
      context + " should only represent partial tricks of size 0..3");
    Check(state.playerToMove >= 0 && state.playerToMove < 4,
      context + " should keep playerToMove within the four bridge seats");
    Check(state.trickLeader >= 0 && state.trickLeader < 4,
      context + " should keep trickLeader within the four bridge seats");
    Check(state.leadSuit >= -1 && state.leadSuit < 4,
      context + " should keep leadSuit in the bridge suit range or -1 when no partial trick exists");
    Check(state.trumpSuit >= -1 && state.trumpSuit < 4,
      context + " should keep trumpSuit in the bridge suit range or -1 for notrump");

    if (state.currentTrick.empty())
    {
      Check(state.leadSuit == -1,
        context + " should clear leadSuit when no partial trick is present");
      return;
    }

    Check(state.leadSuit == state.currentTrick[0].suit,
      context + " should keep leadSuit equal to the first card of the current partial trick");
    for (unsigned i = 0; i < state.currentTrickPlayers.size(); i++)
    {
      const int expectedPlayer = (state.trickLeader + static_cast<int>(i)) % 4;
      Check(state.currentTrickPlayers[i] == expectedPlayer,
        context + " should preserve seat order inside the current partial trick");
    }
    Check(state.playerToMove ==
          (state.trickLeader + static_cast<int>(state.currentTrick.size())) % 4,
      context + " should advance playerToMove by the number of cards already played into the current partial trick");
  }

  /** @brief Enforce Stage 0 sparse-front validity against the searched bridge state. */
  static void DebugCheckFrontForBridgeState(
    const ParetoFront& front,
    const BridgeState& state,
    const string& context)
  {
    Check(front.worldCount == state.possibleWorlds.count,
      context + " should return a front whose world count matches the searched bridge state");
    for (unsigned i = 0; i < front.vectors.size(); i++)
    {
      const OutcomeVector& vec = front.vectors[i];
      Check(vec.valid.count == state.possibleWorlds.count,
        context + " should keep every outcome vector aligned with the searched bridge state world count");
      for (unsigned w = 0; w < state.possibleWorlds.count; w++)
      {
        if (vec.valid.Has(w))
        {
          Check(state.possibleWorlds.Has(w),
            context + " should not report a valid world outside the active bridge-state mask");
        }
      }
    }
  }

  static void DebugCheckDDSLeafWorld(
    const BridgeState& state,
    const ParsedWorld& world,
    const unsigned worldIndex)
  {
    Check(state.currentTrick.size() == state.currentTrickPlayers.size(),
      "DDS leaf validation requires currentTrick and currentTrickPlayers to stay aligned");

    unsigned playedInCurrentTrick[4] = {0, 0, 0, 0};
    const unsigned currentTrickSize =
      static_cast<unsigned>(state.currentTrickPlayers.size());
    for (unsigned i = 0; i < currentTrickSize; i++)
    {
      const int player = state.currentTrickPlayers[i];
      Check(player >= 0 && player < 4,
        "DDS leaf validation requires every current-trick player to be a valid seat");
      playedInCurrentTrick[player]++;
      Check(playedInCurrentTrick[player] <= 1U,
        "DDS leaf validation requires a partial trick to contain at most one card per seat");
    }

    const unsigned reference =
      WorldSeatCardCount(world, 0) + playedInCurrentTrick[0];
    for (int seat = 0; seat < 4; seat++)
    {
      const unsigned normalized =
        WorldSeatCardCount(world, seat) + playedInCurrentTrick[seat];
      if (normalized != reference)
      {
        ostringstream oss;
        oss << "DDS leaf validation found inconsistent remaining hand sizes in world "
            << worldIndex
            << ": normalized seat counts were N="
            << (WorldSeatCardCount(world, SEAT_NORTH) + playedInCurrentTrick[SEAT_NORTH])
            << " E="
            << (WorldSeatCardCount(world, SEAT_EAST) + playedInCurrentTrick[SEAT_EAST])
            << " S="
            << (WorldSeatCardCount(world, SEAT_SOUTH) + playedInCurrentTrick[SEAT_SOUTH])
            << " W="
            << (WorldSeatCardCount(world, SEAT_WEST) + playedInCurrentTrick[SEAT_WEST])
            << " with current trick size " << state.currentTrick.size()
            << " and world " << SerializePBNWorld(world);
        Fail(oss.str());
      }
    }
  }
#endif

#ifndef NDEBUG
  static void DebugCheckBridgeSearchContext(
    const BridgeState& state,
    const SearchExecutionContext& context,
    const string& tag)
  {
    if (context.bridgeSearch.hasUsefulWorlds)
    {
      Check(context.bridgeSearch.usefulWorlds.count == state.possibleWorlds.count,
        tag + " should keep useful-world masks aligned with the bridge-state world count");
      Check((context.bridgeSearch.usefulWorlds.bits & ~state.possibleWorlds.bits) == 0ULL,
        tag + " should keep useful worlds within the currently active bridge-state worlds");
    }

    for (unsigned i = 0; i < context.bridgeSearch.upperMaxFronts.size(); i++)
    {
      Check(context.bridgeSearch.upperMaxFronts[i] != NULL,
        tag + " should not carry null ancestor Max-front pointers");
      Check(context.bridgeSearch.upperMaxFronts[i]->worldCount ==
            state.possibleWorlds.count,
        tag + " should keep ancestor Max fronts aligned with the searched bridge-state world count");
    }

    if (context.bridgeSearch.hasOptimisticValues)
    {
      Check(context.bridgeSearch.optimisticValues.valid.count ==
            state.possibleWorlds.count,
        tag + " should keep optimistic completion values aligned with the searched bridge-state world count");
      Check(context.bridgeSearch.optimisticValues.values.size() ==
            state.possibleWorlds.count,
        tag + " should keep optimistic completion storage aligned with the searched bridge-state world count");
    }
  }
#endif

  static WorldMask BridgeSearchUsefulWorlds(
    const BridgeState& state,
    const SearchExecutionContext& context)
  {
    if (! context.bridgeSearch.hasUsefulWorlds)
      return state.possibleWorlds;

    return context.bridgeSearch.usefulWorlds.Intersection(state.possibleWorlds);
  }

  static SearchExecutionContext WithBridgeSearchUsefulWorlds(
    const SearchExecutionContext& context,
    const WorldMask& usefulWorlds)
  {
    SearchExecutionContext childContext(context);
    childContext.bridgeSearch.hasUsefulWorlds = true;
    childContext.bridgeSearch.usefulWorlds = usefulWorlds;
    return childContext;
  }

  static SearchExecutionContext WithBridgeSearchUpperMaxFront(
    const SearchExecutionContext& context,
    const ParetoFront* upperMaxFront)
  {
    SearchExecutionContext childContext(context);
    if (childContext.bridgeSearch.enableAncestorCuts && upperMaxFront != NULL)
      childContext.bridgeSearch.upperMaxFronts.push_back(upperMaxFront);
    return childContext;
  }

  static OutcomeVector MakeBridgeOptimisticValues(
    const BridgeState& state,
    const SearchExecutionContext& context)
  {
    if (state.objective == ALPHA_MU_OBJECTIVE_CONTRACT_TARGET)
    {
      std::uint64_t winBits = 0ULL;
      for (unsigned i = 0; i < state.worlds.size(); i++)
      {
        if (state.possibleWorlds.Has(i))
        {
          const int maxPossible = state.maxTricksWon +
            RemainingTricksInWorld(state, state.worlds[i]);
          if (maxPossible >= state.contractTargetTricks)
            winBits |= (1ULL << i);
        }
      }
      if (context.bridgeSearch.hasOptimisticValues)
      {
        for (unsigned i = 0; i < state.possibleWorlds.count; i++)
        {
          if (context.bridgeSearch.optimisticValues.valid.Has(i) &&
              context.bridgeSearch.optimisticValues.values[i] > 0)
          {
            winBits |= (1ULL << i);
          }
        }
      }
      return OutcomeVector::MakeBinary(
        state.possibleWorlds.count, state.possibleWorlds.bits, winBits);
    }

    OutcomeVector optimistic(state.possibleWorlds.count);
    optimistic.valid = state.possibleWorlds;
    for (unsigned i = 0; i < state.worlds.size(); i++)
    {
      if (state.possibleWorlds.Has(i))
        optimistic.values[i] = state.maxTricksWon +
          RemainingTricksInWorld(state, state.worlds[i]);
    }

    if (context.bridgeSearch.hasOptimisticValues)
    {
      for (unsigned i = 0; i < optimistic.values.size(); i++)
      {
        if (context.bridgeSearch.optimisticValues.valid.Has(i))
          optimistic.values[i] = max(static_cast<int>(optimistic.values[i]),
            context.bridgeSearch.optimisticValues.values[i]);
      }
    }

    return optimistic;
  }

  enum BridgeAlphaCutType
  {
    BRIDGE_ALPHA_CUT_NONE = 0,
    BRIDGE_ALPHA_CUT_EARLY = 1,
    BRIDGE_ALPHA_CUT_DEEP = 2
  };

  static BridgeAlphaCutType BridgeAlphaCutTypeForFront(
    const BridgeState& state,
    const WorldMask& usefulWorlds,
    const ParetoFront& front,
    const SearchExecutionContext& context)
  {
    if (! context.bridgeSearch.enableAncestorCuts ||
        context.bridgeSearch.upperMaxFronts.empty())
    {
      return BRIDGE_ALPHA_CUT_NONE;
    }

    const ParetoFront optimisticFront = front.CompleteOptimistically(
      usefulWorlds,
      MakeBridgeOptimisticValues(state, context));
    if (optimisticFront.ValidWorlds().PopCount() > front.ValidWorlds().PopCount())
      NoteOptimisticCompletion();

    if (context.bridgeSearch.upperMaxFronts.back()->DominatesFront(
          optimisticFront))
    {
      return BRIDGE_ALPHA_CUT_EARLY;
    }

    for (unsigned i = 0; i + 1U < context.bridgeSearch.upperMaxFronts.size(); i++)
    {
      if (context.bridgeSearch.upperMaxFronts[i]->DominatesFront(optimisticFront))
        return BRIDGE_ALPHA_CUT_DEEP;
    }

    return BRIDGE_ALPHA_CUT_NONE;
  }

  static bool ShouldBridgeAlphaCut(
    const BridgeState& state,
    const WorldMask& usefulWorlds,
    const ParetoFront& front,
    const SearchExecutionContext& context)
  {
    const BridgeAlphaCutType cutType = BridgeAlphaCutTypeForFront(state,
      usefulWorlds, front, context);
    if (cutType == BRIDGE_ALPHA_CUT_EARLY)
    {
      NoteEarlyAlphaCut();
      return true;
    }
    else if (cutType == BRIDGE_ALPHA_CUT_DEEP)
    {
      NoteDeepAlphaCut();
      return true;
    }

    return false;
  }

  static ParetoFront MakeBridgeZeroFront(const BridgeState& state)
  {
    ParetoFront front(state.possibleWorlds.count);
    if (state.objective == ALPHA_MU_OBJECTIVE_CONTRACT_TARGET)
    {
      front.Insert(OutcomeVector::MakeBinary(
        state.possibleWorlds.count, state.possibleWorlds.bits, 0ULL));
      return front;
    }
    OutcomeVector vec(state.possibleWorlds.count);
    vec.valid = state.possibleWorlds;
    front.Insert(vec);
    return front;
  }

  static bool CanUseBridgeSingleWorldCut(
    const BridgeState& state,
    const unsigned worldIndex)
  {
    return worldIndex < state.worlds.size() &&
      RemainingTricksInWorld(state, state.worlds[worldIndex]) >= 3;
  }

  namespace
  {
    inline std::uint64_t SplitMix64(std::uint64_t x)
    {
      x += 0x9e3779b97f4a7c15ULL;
      x = (x ^ (x >> 30U)) * 0xbf58476d1ce4e5b9ULL;
      x = (x ^ (x >> 27U)) * 0x94d049bb133111ebULL;
      return x ^ (x >> 31U);
    }

    inline int EvalDDSBatchTask(
      const deal& dl,
      const int ddsTarget,
      const int thrId,
      int& retOut)
    {
      futureTricks fut;
      memset(&fut, 0, sizeof(fut));
      const int ret = SolveBoard(dl, ddsTarget, 1, 1, &fut, thrId);
      retOut = ret;
      if (ret != RETURN_NO_FAULT)
        return 0;
      if (ddsTarget >= 1)
        return (fut.cards > 0 && fut.score[0] >= ddsTarget ? 1 : 0);
      return BestScore(fut);
    }

    void RunLeafSolveBatch(
      const vector<deal>& uniqueDeals,
      const int * const ddsTargets,
      const unsigned * const preferredWorlds,
      const int baseThreadId,
      const unsigned workerCount,
      vector<int>& uniqueBestScores,
      vector<int>& uniqueRets)
    {
      const size_t taskCount = uniqueDeals.size();
      if (taskCount == 0U)
        return;

      if (workerCount <= 1U || taskCount == 1U)
      {
        for (size_t u = 0; u < taskCount; u++)
        {
          const int tgt = (ddsTargets != nullptr ? ddsTargets[u] : -1);
          uniqueBestScores[u] = EvalDDSBatchTask(
            uniqueDeals[u], tgt, baseThreadId, uniqueRets[u]);
        }
        return;
      }

      const size_t workers = min(taskCount, static_cast<size_t>(workerCount));
      // Pin worlds deterministically to worker slots (worldIndex % workers)
      // up to ceil(taskCount / workers) per slot so consecutive leaves of the
      // same world reuse the same DDS ThreadData / TransTableL without skew.
      size_t bucketTasks[64][64];
      size_t bucketSizes[64];
      size_t overflowTasks[64];
      size_t overflowCount = 0U;
      const bool useAffinityBuckets =
        (preferredWorlds != nullptr && workers <= 64U && taskCount <= 64U);
      if (useAffinityBuckets)
      {
        memset(bucketSizes, 0, sizeof(size_t) * workers);
        const size_t perWorkerCap = (taskCount + workers - 1U) / workers;
        for (size_t u = 0U; u < taskCount; u++)
        {
          const size_t slot = static_cast<size_t>(preferredWorlds[u]) % workers;
          if (bucketSizes[slot] < perWorkerCap)
            bucketTasks[slot][bucketSizes[slot]++] = u;
          else
            overflowTasks[overflowCount++] = u;
        }
        size_t nextSlot = 0U;
        for (size_t k = 0U; k < overflowCount; k++)
        {
          while (nextSlot < workers && bucketSizes[nextSlot] >= perWorkerCap)
            nextSlot++;
          bucketTasks[nextSlot][bucketSizes[nextSlot]++] = overflowTasks[k];
        }
      }

#if defined(__APPLE__) && defined(DDS_THREADS_GCD)
      const deal * const dealsPtr = uniqueDeals.data();
      const int * const targetsPtr = ddsTargets;
      int * const scoresPtr = uniqueBestScores.data();
      int * const retsPtr = uniqueRets.data();
      const size_t (* const bucketTasksPtr)[64] = bucketTasks;
      const size_t * const bucketSizesPtr = bucketSizes;

      dispatch_apply(workers,
        dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0),
        ^(size_t w)
      {
        (void) pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
        const int thrId = baseThreadId + static_cast<int>(w);
        if (useAffinityBuckets)
        {
          const size_t cnt = bucketSizesPtr[w];
          for (size_t idx = 0U; idx < cnt; idx++)
          {
            const size_t u = bucketTasksPtr[w][idx];
            const int tgt = (targetsPtr != nullptr ? targetsPtr[u] : -1);
            scoresPtr[u] = EvalDDSBatchTask(dealsPtr[u], tgt, thrId, retsPtr[u]);
          }
        }
        else
        {
          const size_t begin = (w * taskCount) / workers;
          const size_t end = ((w + 1U) * taskCount) / workers;
          for (size_t u = begin; u < end; u++)
          {
            const int tgt = (targetsPtr != nullptr ? targetsPtr[u] : -1);
            scoresPtr[u] = EvalDDSBatchTask(dealsPtr[u], tgt, thrId, retsPtr[u]);
          }
        }
      });
#else
      vector<thread> pool;
      pool.reserve(workers);
      for (size_t w = 0; w < workers; w++)
      {
        pool.emplace_back([&, w]()
        {
          const int thrId = baseThreadId + static_cast<int>(w);
          if (useAffinityBuckets)
          {
            const size_t cnt = bucketSizes[w];
            for (size_t idx = 0U; idx < cnt; idx++)
            {
              const size_t u = bucketTasks[w][idx];
              const int tgt = (ddsTargets != nullptr ? ddsTargets[u] : -1);
              uniqueBestScores[u] = EvalDDSBatchTask(
                uniqueDeals[u], tgt, thrId, uniqueRets[u]);
            }
          }
          else
          {
            const size_t begin = (w * taskCount) / workers;
            const size_t end = ((w + 1U) * taskCount) / workers;
            for (size_t u = begin; u < end; u++)
            {
              const int tgt = (ddsTargets != nullptr ? ddsTargets[u] : -1);
              uniqueBestScores[u] = EvalDDSBatchTask(
                uniqueDeals[u], tgt, thrId, uniqueRets[u]);
            }
          }
        });
      }
      for (size_t w = 0; w < pool.size(); w++)
        pool[w].join();
#endif
    }
  }

  DDSDealCacheKey MakeDDSDealCacheKey(const deal& dl, const int ddsTarget)
  {
    DDSDealCacheKey key;
    for (int h = 0; h < DDS_HANDS; h++)
    {
      key.cards[h] =
        (static_cast<std::uint64_t>(dl.remainCards[h][0] & 0xFFFFU)) |
        (static_cast<std::uint64_t>(dl.remainCards[h][1] & 0xFFFFU) << 16U) |
        (static_cast<std::uint64_t>(dl.remainCards[h][2] & 0xFFFFU) << 32U) |
        (static_cast<std::uint64_t>(dl.remainCards[h][3] & 0xFFFFU) << 48U);
    }
    const std::uint64_t targetTag =
      static_cast<std::uint64_t>(static_cast<unsigned>(ddsTarget + 1) & 0xFFU);
    key.meta =
      (static_cast<std::uint64_t>(static_cast<unsigned>(dl.trump) & 0xFU)) |
      (static_cast<std::uint64_t>(static_cast<unsigned>(dl.first) & 0xFU) << 4U) |
      (static_cast<std::uint64_t>(static_cast<unsigned>(dl.currentTrickSuit[0]) & 0xFU) << 8U) |
      (static_cast<std::uint64_t>(static_cast<unsigned>(dl.currentTrickSuit[1]) & 0xFU) << 12U) |
      (static_cast<std::uint64_t>(static_cast<unsigned>(dl.currentTrickSuit[2]) & 0xFU) << 16U) |
      (static_cast<std::uint64_t>(static_cast<unsigned>(dl.currentTrickRank[0]) & 0xFFU) << 20U) |
      (static_cast<std::uint64_t>(static_cast<unsigned>(dl.currentTrickRank[1]) & 0xFFU) << 28U) |
      (static_cast<std::uint64_t>(static_cast<unsigned>(dl.currentTrickRank[2]) & 0xFFU) << 36U) |
      (targetTag << 44U);
    return key;
  }

  std::uint64_t HashDDSDealCacheKey(const DDSDealCacheKey& key)
  {
    std::uint64_t h = SplitMix64(key.meta);
    h ^= SplitMix64(key.cards[0] + 0x100000001b3ULL);
    h = SplitMix64(h ^ key.cards[1]);
    h ^= SplitMix64(key.cards[2] + 0x9e3779b97f4a7c15ULL);
    h = SplitMix64(h ^ key.cards[3]);
    return h;
  }

  BridgeDDSLeafCache::BridgeDDSLeafCache(const unsigned bucketCountHint) :
    buckets(),
    stripes(),
    bucketCount(1U),
    bucketMask(0U),
    hits(0ULL),
    misses(0ULL)
  {
    while (bucketCount < bucketCountHint && bucketCount < (1U << 24U))
      bucketCount <<= 1U;
    bucketMask = bucketCount - 1U;
    buckets.resize(bucketCount);
  }

  void BridgeDDSLeafCache::Clear()
  {
    for (unsigned s = 0; s < kStripeCount; s++)
      stripes[s].mtx.lock();
    fill(buckets.begin(), buckets.end(), Bucket());
    hits.store(0ULL, std::memory_order_relaxed);
    misses.store(0ULL, std::memory_order_relaxed);
    for (unsigned s = 0; s < kStripeCount; s++)
      stripes[kStripeCount - 1U - s].mtx.unlock();
  }

  bool BridgeDDSLeafCache::Lookup(
    const DDSDealCacheKey& key,
    const std::uint64_t hash,
    int& bestScore)
  {
    const unsigned idx = static_cast<unsigned>(hash) & bucketMask;
    std::lock_guard<std::mutex> lock(stripes[idx & (kStripeCount - 1U)].mtx);
    const Bucket& bucket = buckets[idx];
    for (unsigned way = 0; way < 2U; way++)
    {
      if (bucket.ways[way].occupied != 0U && bucket.ways[way].key == key)
      {
        bestScore = static_cast<int>(bucket.ways[way].bestScore);
        hits.fetch_add(1ULL, std::memory_order_relaxed);
        return true;
      }
    }
    misses.fetch_add(1ULL, std::memory_order_relaxed);
    return false;
  }

  void BridgeDDSLeafCache::Store(
    const DDSDealCacheKey& key,
    const std::uint64_t hash,
    const int bestScore)
  {
    const unsigned idx = static_cast<unsigned>(hash) & bucketMask;
    std::lock_guard<std::mutex> lock(stripes[idx & (kStripeCount - 1U)].mtx);
    Bucket& bucket = buckets[idx];
    for (unsigned way = 0; way < 2U; way++)
    {
      if (bucket.ways[way].occupied != 0U && bucket.ways[way].key == key)
      {
        bucket.ways[way].bestScore = static_cast<std::int8_t>(bestScore);
        return;
      }
    }
    for (unsigned way = 0; way < 2U; way++)
    {
      if (bucket.ways[way].occupied == 0U)
      {
        bucket.ways[way].key = key;
        bucket.ways[way].bestScore = static_cast<std::int8_t>(bestScore);
        bucket.ways[way].occupied = 1U;
        bucket.nextReplace = static_cast<std::uint8_t>(1U - way);
        return;
      }
    }
    const unsigned replaceWay = static_cast<unsigned>(bucket.nextReplace & 1U);
    bucket.ways[replaceWay].key = key;
    bucket.ways[replaceWay].bestScore = static_cast<std::int8_t>(bestScore);
    bucket.ways[replaceWay].occupied = 1U;
    bucket.nextReplace = static_cast<std::uint8_t>(1U - replaceWay);
  }

  deal MakeDDSDeal(
    const BridgeState& state,
    const ParsedWorld& world)
  {
    deal dl;
    memset(&dl, 0, sizeof(dl));

    dl.trump = (state.trumpSuit >= 0 ? state.trumpSuit : 4);
    dl.first = (state.currentTrick.empty() ? state.playerToMove : state.trickLeader);

    for (unsigned i = 0; i < state.currentTrick.size() && i < 3U; i++)
    {
      dl.currentTrickSuit[i] = state.currentTrick[i].suit;
      dl.currentTrickRank[i] = RankValue(state.currentTrick[i].rank);
    }

    for (int seat = 0; seat < DDS_HANDS; seat++)
    {
      for (int suit = 0; suit < DDS_SUITS; suit++)
      {
        unsigned mask = 0U;
        const string& cards = world.suits[seat][suit];
        for (size_t c = 0; c < cards.size(); c++)
        {
          const int rv = RankValue(cards[c]);
          mask |= (1U << static_cast<unsigned>(rv));
        }
        dl.remainCards[seat][suit] = mask;
      }
    }
    return dl;
  }

  dealPBN MakeDDSDealPBN(
    const BridgeState& state,
    const ParsedWorld& world)
  {
    dealPBN deal;
    memset(&deal, 0, sizeof(deal));

    deal.trump = (state.trumpSuit >= 0 ? state.trumpSuit : 4);
    deal.first = (state.currentTrick.empty() ? state.playerToMove : state.trickLeader);

    for (unsigned i = 0; i < state.currentTrick.size() && i < 3; i++)
    {
      deal.currentTrickSuit[i] = state.currentTrick[i].suit;
      deal.currentTrickRank[i] = RankValue(state.currentTrick[i].rank);
    }

    const string remain = SerializePBNWorld(world);
    Check(remain.size() < sizeof(deal.remainCards),
      "bridge DDS leaf serialization should fit into dealPBN.remainCards");
    CopyTruncated(deal.remainCards, remain);
    return deal;
  }

  namespace
  {
    static const char kRankFromDDSBit[16] =
    {
      '0', '0', '2', '3', '4', '5', '6', '7',
      '8', '9', 'T', 'J', 'Q', 'K', 'A', '0'
    };

    struct FastBridgeState
    {
      std::uint16_t holdings[64][4][4];
      std::uint64_t worldCardHash[64];
      std::uint8_t worldCardCount[64];
      std::uint64_t zobristHash;
      WorldMask possibleWorlds;
      int playerToMove;
      int maxSide;
      int maxTricksWon;
      int trumpSuit;
      int trickLeader;
      int leadSuit;
      BridgeMove currentTrick[4];
      int currentTrickPlayers[4];
      std::uint8_t trickSize;
      AlphaMuObjective objective;
      int contractTargetTricks;
    };

    struct FastSearchTables
    {
      static constexpr unsigned kMaxPly = 64U;
      BridgeMove killers[kMaxPly][2];
      int history[4][4][15];

      FastSearchTables()
      {
        for (unsigned p = 0U; p < kMaxPly; p++)
        {
          killers[p][0] = BridgeMove(-1, '\0');
          killers[p][1] = BridgeMove(-1, '\0');
        }
        memset(history, 0, sizeof(history));
      }

      void RecordCutoff(
        const unsigned ply,
        const int player,
        const BridgeMove& move,
        const int tricksRemaining)
      {
        if (move.suit < 0 || move.suit >= 4)
          return;
        if (ply < kMaxPly && ! (killers[ply][0] == move))
        {
          killers[ply][1] = killers[ply][0];
          killers[ply][0] = move;
        }
        const int rv = RankValue(move.rank);
        if (rv >= 2 && rv <= 14)
        {
          const int bonus = max(1, tricksRemaining) * max(1, tricksRemaining);
          history[player & 3][move.suit][rv] = min(16384,
            history[player & 3][move.suit][rv] + bonus);
        }
      }
    };

    int FastTrickWinner(
      const BridgeMove (&trick)[4],
      const int (&players)[4],
      const int leadSuit,
      const int trumpSuit)
    {
      unsigned best = 0U;
      for (unsigned i = 1U; i < 4U; i++)
      {
        const bool bestTrump = (trumpSuit >= 0 && trick[best].suit == trumpSuit);
        const bool candTrump = (trumpSuit >= 0 && trick[i].suit == trumpSuit);
        if (candTrump && ! bestTrump)
        {
          best = i;
          continue;
        }
        if (bestTrump && ! candTrump)
          continue;

        const int winningSuit = (bestTrump || candTrump ? trumpSuit : leadSuit);
        if (trick[i].suit == winningSuit && trick[best].suit != winningSuit)
        {
          best = i;
          continue;
        }
        if (trick[i].suit == trick[best].suit &&
            RankValue(trick[i].rank) > RankValue(trick[best].rank))
        {
          best = i;
        }
      }
      return players[best];
    }

#ifndef NDEBUG
    std::uint64_t RecomputeFastZobristHash(const FastBridgeState& fast)
    {
      std::uint64_t h = gZobrist.playerToMove[fast.playerToMove & 3];
      if (fast.maxTricksWon >= 0 &&
          fast.maxTricksWon < static_cast<int>(ZobristTable::MAX_TRICKS))
      {
        h ^= gZobrist.maxTricksWon[fast.maxTricksWon];
      }
      const int trumpIdx = fast.trumpSuit + 1;
      if (trumpIdx >= 0 && trumpIdx < 5)
        h ^= gZobrist.trumpSuit[trumpIdx];
      if (fast.objective == ALPHA_MU_OBJECTIVE_CONTRACT_TARGET)
      {
        const unsigned tgtIdx = static_cast<unsigned>(
          min(max(0, fast.contractTargetTricks),
            static_cast<int>(ZobristTable::MAX_TRICKS + 1)));
        h ^= gZobrist.contractTarget[tgtIdx];
      }
      for (unsigned t = 0U; t < fast.trickSize; t++)
      {
        const int ri = RankCharToIndex(fast.currentTrick[t].rank);
        if (ri >= 0)
          h ^= gZobrist.currentTrickCard[t][fast.currentTrick[t].suit][ri];
      }
      std::uint64_t m = fast.possibleWorlds.bits;
      while (m != 0ULL)
      {
        const unsigned w = static_cast<unsigned>(__builtin_ctzll(m));
        m &= (m - 1ULL);
        h ^= gZobrist.worldMaskBit[w];
        for (unsigned seat = 0U; seat < 4U; seat++)
        {
          for (unsigned suit = 0U; suit < 4U; suit++)
          {
            unsigned sm = static_cast<unsigned>(fast.holdings[w][seat][suit]);
            while (sm != 0U)
            {
              const unsigned rv = static_cast<unsigned>(__builtin_ctz(sm));
              sm &= (sm - 1U);
              h ^= gZobrist.card[w][seat][suit][rv - 2U];
            }
          }
        }
      }
      return h;
    }
#endif

    FastBridgeState MakeFastBridgeState(const BridgeState& state)
    {
      InitZobrist();
      FastBridgeState fast;
      memset(&fast, 0, sizeof(fast));
      fast.possibleWorlds = state.possibleWorlds;
      fast.playerToMove = state.playerToMove;
      fast.maxSide = state.maxSide;
      fast.maxTricksWon = state.maxTricksWon;
      fast.trumpSuit = state.trumpSuit;
      fast.trickLeader = state.trickLeader;
      fast.leadSuit = state.leadSuit;
      fast.trickSize = static_cast<std::uint8_t>(state.currentTrick.size());
      fast.objective = state.objective;
      fast.contractTargetTricks = state.contractTargetTricks;

      std::uint64_t h = gZobrist.playerToMove[state.playerToMove & 3];
      if (state.maxTricksWon >= 0 &&
          state.maxTricksWon < static_cast<int>(ZobristTable::MAX_TRICKS))
      {
        h ^= gZobrist.maxTricksWon[state.maxTricksWon];
      }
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

      for (unsigned t = 0U; t < fast.trickSize; t++)
      {
        fast.currentTrick[t] = state.currentTrick[t];
        fast.currentTrickPlayers[t] = state.currentTrickPlayers[t];
        const int ri = RankCharToIndex(state.currentTrick[t].rank);
        if (ri >= 0)
          h ^= gZobrist.currentTrickCard[t][state.currentTrick[t].suit][ri];
      }

      std::uint64_t m = state.possibleWorlds.bits;
      while (m != 0ULL)
      {
        const unsigned w = static_cast<unsigned>(__builtin_ctzll(m));
        m &= (m - 1ULL);
        h ^= gZobrist.worldMaskBit[w];
        std::uint64_t wHash = 0ULL;
        unsigned count = 0U;
        for (unsigned seat = 0U; seat < 4U; seat++)
        {
          for (unsigned suit = 0U; suit < 4U; suit++)
          {
            std::uint16_t mask = 0U;
            const string& cards = state.worlds[w].suits[seat][suit];
            count += static_cast<unsigned>(cards.size());
            for (size_t c = 0U; c < cards.size(); c++)
            {
              const int rv = RankValue(cards[c]);
              mask = static_cast<std::uint16_t>(
                mask | static_cast<std::uint16_t>(1U << static_cast<unsigned>(rv)));
              wHash ^= gZobrist.card[w][seat][suit][rv - 2];
            }
            fast.holdings[w][seat][suit] = mask;
          }
        }
        fast.worldCardCount[w] = static_cast<std::uint8_t>(count);
        fast.worldCardHash[w] = wHash;
        h ^= wHash;
      }
      fast.zobristHash = h;
      return fast;
    }

    inline int FastRemainingTricksInWorld(
      const FastBridgeState& fast,
      const unsigned w)
    {
      return static_cast<int>(
        (static_cast<unsigned>(fast.worldCardCount[w]) +
         static_cast<unsigned>(fast.trickSize)) / 4U);
    }

    inline deal MakeFastDDSDeal(
      const FastBridgeState& fast,
      const unsigned w)
    {
      deal dl;
      memset(&dl, 0, sizeof(dl));
      dl.trump = (fast.trumpSuit >= 0 ? fast.trumpSuit : 4);
      dl.first = (fast.trickSize == 0U ? fast.playerToMove : fast.trickLeader);
      for (unsigned i = 0U; i < fast.trickSize && i < 3U; i++)
      {
        dl.currentTrickSuit[i] = fast.currentTrick[i].suit;
        dl.currentTrickRank[i] = RankValue(fast.currentTrick[i].rank);
      }
      for (int seat = 0; seat < DDS_HANDS; seat++)
      {
        for (int suit = 0; suit < DDS_SUITS; suit++)
          dl.remainCards[seat][suit] = fast.holdings[w][seat][suit];
      }
      return dl;
    }

    unsigned GenerateFastBridgeMoves(
      const FastBridgeState& fast,
      const bool collapseEquivalent,
      BridgeMove (&moves)[52],
      std::uint64_t (&moveWorldBits)[52])
    {
      std::uint16_t unionMask[4] = { 0U, 0U, 0U, 0U };
      std::uint64_t legalSuitWorlds[4] = { 0ULL, 0ULL, 0ULL, 0ULL };
      const int player = fast.playerToMove;
      const int lead = fast.leadSuit;
      std::uint64_t m = fast.possibleWorlds.bits;
      while (m != 0ULL)
      {
        const unsigned w = static_cast<unsigned>(__builtin_ctzll(m));
        m &= (m - 1ULL);
        const std::uint64_t wBit = (1ULL << w);
        if (lead >= 0 && fast.holdings[w][player][lead] != 0U)
        {
          unionMask[lead] = static_cast<std::uint16_t>(
            unionMask[lead] | fast.holdings[w][player][lead]);
          legalSuitWorlds[lead] |= wBit;
        }
        else
        {
          unionMask[0] = static_cast<std::uint16_t>(
            unionMask[0] | fast.holdings[w][player][0]);
          unionMask[1] = static_cast<std::uint16_t>(
            unionMask[1] | fast.holdings[w][player][1]);
          unionMask[2] = static_cast<std::uint16_t>(
            unionMask[2] | fast.holdings[w][player][2]);
          unionMask[3] = static_cast<std::uint16_t>(
            unionMask[3] | fast.holdings[w][player][3]);
          legalSuitWorlds[0] |= wBit;
          legalSuitWorlds[1] |= wBit;
          legalSuitWorlds[2] |= wBit;
          legalSuitWorlds[3] |= wBit;
        }
      }

      unsigned count = 0U;
      unsigned collapsedTotal = 0U;
      const int p1 = (player + 1) & 3;
      const int p2 = (player + 2) & 3;
      const int p3 = (player + 3) & 3;

      for (int suit = 0; suit < 4; suit++)
      {
        unsigned sm = static_cast<unsigned>(unionMask[suit]);
        if (sm == 0U)
          continue;

        const std::uint64_t suitWorlds = legalSuitWorlds[suit];
        if (! collapseEquivalent || (sm & (sm - 1U)) == 0U)
        {
          while (sm != 0U)
          {
            const unsigned rv = static_cast<unsigned>(__builtin_ctz(sm));
            sm &= (sm - 1U);
            const std::uint16_t rBit = static_cast<std::uint16_t>(1U << rv);
            std::uint64_t cw = 0ULL;
            std::uint64_t sw = suitWorlds;
            while (sw != 0ULL)
            {
              const unsigned w = static_cast<unsigned>(__builtin_ctzll(sw));
              sw &= (sw - 1ULL);
              if ((fast.holdings[w][player][suit] & rBit) != 0U)
                cw |= (1ULL << w);
            }
            moveWorldBits[count] = cw;
            moves[count] = BridgeMove(suit, kRankFromDDSBit[rv]);
            count++;
          }
          continue;
        }

        std::uint16_t trickSuitMask = 0U;
        for (unsigned t = 0U; t < fast.trickSize; t++)
        {
          if (fast.currentTrick[t].suit == suit)
          {
            trickSuitMask = static_cast<std::uint16_t>(
              trickSuitMask |
              static_cast<std::uint16_t>(
                1U << static_cast<unsigned>(RankValue(fast.currentTrick[t].rank))));
          }
        }

        std::uint16_t otherHold[64];
        std::uint64_t swInit = suitWorlds;
        while (swInit != 0ULL)
        {
          const unsigned w = static_cast<unsigned>(__builtin_ctzll(swInit));
          swInit &= (swInit - 1ULL);
          otherHold[w] = static_cast<std::uint16_t>(
            fast.holdings[w][p1][suit] |
            fast.holdings[w][p2][suit] |
            fast.holdings[w][p3][suit]);
        }

        unsigned keptRanks[13];
        std::uint64_t keptWorlds[13];
        std::uint16_t keptOther[13];
        int keptCount = 0;

        while (sm != 0U)
        {
          const unsigned rv = 31U - static_cast<unsigned>(__builtin_clz(sm));
          sm &= ~(1U << rv);
          const std::uint16_t rBit = static_cast<std::uint16_t>(1U << rv);

          std::uint64_t candWorlds = 0ULL;
          std::uint16_t candOther = trickSuitMask;
          std::uint64_t sw = suitWorlds;
          while (sw != 0ULL)
          {
            const unsigned w = static_cast<unsigned>(__builtin_ctzll(sw));
            sw &= (sw - 1ULL);
            if ((fast.holdings[w][player][suit] & rBit) != 0U)
            {
              candWorlds |= (1ULL << w);
              candOther = static_cast<std::uint16_t>(candOther | otherHold[w]);
            }
          }

          bool isEquivalent = false;
          for (int k = 0; k < keptCount; k++)
          {
            if (candWorlds == keptWorlds[k])
            {
              const unsigned betweenClosed =
                ((1U << (keptRanks[k] + 1U)) - 1U) & ~((1U << rv) - 1U);
              if ((static_cast<unsigned>(candOther) & betweenClosed) == 0U)
              {
                isEquivalent = true;
                break;
              }
            }
          }

          if (isEquivalent)
          {
            collapsedTotal++;
          }
          else
          {
            keptRanks[keptCount] = rv;
            keptWorlds[keptCount] = candWorlds;
            keptOther[keptCount] = candOther;
            keptCount++;
          }
        }

        for (int k = keptCount - 1; k >= 0; k--)
        {
          moveWorldBits[count] = keptWorlds[k];
          moves[count] = BridgeMove(suit, kRankFromDDSBit[keptRanks[k]]);
          count++;
        }
      }

      if (collapsedTotal > 0U)
        NoteEquivalentMovesCollapsed(collapsedTotal);
      return count;
    }

    void OrderFastBridgeMoves(
      const FastBridgeState& fast,
      const WorldMask& usefulWorlds,
      const unsigned ply,
      const FastSearchTables& tables,
      const BridgeMove * const ttBestMove,
      const SearchExecutionContext& context,
      const unsigned moveCount,
      BridgeMove (&moves)[52],
      std::uint64_t (&moveWorldBits)[52])
    {
      if (moveCount <= 1U || ! context.bridgeSearch.enableMoveOrdering)
        return;

      int trickBestSuit = -1;
      int trickBestRank = 0;
      bool partnerWinningTrick = false;
      if (fast.trickSize > 0U)
      {
        unsigned bestIdx = 0U;
        for (unsigned t = 1U; t < fast.trickSize; t++)
        {
          const bool bestTrump =
            (fast.trumpSuit >= 0 && fast.currentTrick[bestIdx].suit == fast.trumpSuit);
          const bool candTrump =
            (fast.trumpSuit >= 0 && fast.currentTrick[t].suit == fast.trumpSuit);
          if (candTrump && ! bestTrump)
          {
            bestIdx = t;
            continue;
          }
          if (bestTrump && ! candTrump)
            continue;
          const int winSuit =
            (bestTrump || candTrump ? fast.trumpSuit : fast.leadSuit);
          if (fast.currentTrick[t].suit == winSuit &&
              fast.currentTrick[bestIdx].suit != winSuit)
          {
            bestIdx = t;
            continue;
          }
          if (fast.currentTrick[t].suit == fast.currentTrick[bestIdx].suit &&
              RankValue(fast.currentTrick[t].rank) >
                RankValue(fast.currentTrick[bestIdx].rank))
          {
            bestIdx = t;
          }
        }
        trickBestSuit = fast.currentTrick[bestIdx].suit;
        trickBestRank = RankValue(fast.currentTrick[bestIdx].rank);
        partnerWinningTrick =
          (SeatSide(fast.currentTrickPlayers[bestIdx]) ==
           SeatSide(fast.playerToMove));
      }

      int scores[52];
      const int player = fast.playerToMove & 3;
      for (unsigned i = 0U; i < moveCount; i++)
      {
        const BridgeMove& mv = moves[i];
        const int rv = RankValue(mv.rank);
        int s = 0;

        if (ttBestMove != nullptr && mv == *ttBestMove)
          s += 1000000;

        const unsigned usefulCov = static_cast<unsigned>(
          __builtin_popcountll(moveWorldBits[i] & usefulWorlds.bits));
        s += static_cast<int>(usefulCov) * 4096;

        if (ply < FastSearchTables::kMaxPly)
        {
          if (mv == tables.killers[ply][0])
            s += 2048;
          else if (mv == tables.killers[ply][1])
            s += 1024;
        }

        s += min(512, tables.history[player][mv.suit][rv]);

        if (fast.trickSize == 0U)
        {
          if (mv.suit == fast.trumpSuit)
            s += 16;
          s += (rv >= 12 ? rv * 4 : rv);
        }
        else
        {
          bool beatsCurrent = false;
          if (mv.suit == trickBestSuit)
            beatsCurrent = (rv > trickBestRank);
          else if (fast.trumpSuit >= 0 && mv.suit == fast.trumpSuit &&
                   trickBestSuit != fast.trumpSuit)
          {
            beatsCurrent = true;
          }

          if (partnerWinningTrick)
          {
            s += (! beatsCurrent ? 64 : 0) + (16 - rv);
          }
          else if (fast.trickSize == 3U)
          {
            if (beatsCurrent)
              s += (mv.suit == fast.leadSuit ? 96 : 80) + (16 - rv);
            else
              s += (mv.suit == fast.trumpSuit ? 0 : 16) + (16 - rv);
          }
          else
          {
            if (beatsCurrent)
              s += (fast.trickSize == 2U ? 64 : 48) + rv;
            else
              s += (16 - rv);
          }
        }

        scores[i] = s;
      }

      for (unsigned i = 1U; i < moveCount; i++)
      {
        const int keyScore = scores[i];
        const BridgeMove keyMove = moves[i];
        const std::uint64_t keyWorlds = moveWorldBits[i];
        unsigned j = i;
        while (j > 0U && scores[j - 1U] < keyScore)
        {
          scores[j] = scores[j - 1U];
          moves[j] = moves[j - 1U];
          moveWorldBits[j] = moveWorldBits[j - 1U];
          j--;
        }
        scores[j] = keyScore;
        moves[j] = keyMove;
        moveWorldBits[j] = keyWorlds;
      }
    }

    bool PlayFastBridgeMove(
      const FastBridgeState& src,
      const BridgeMove& move,
      FastBridgeState& dst)
    {
      dst.possibleWorlds = WorldMask::None(src.possibleWorlds.count);
      dst.maxSide = src.maxSide;
      dst.maxTricksWon = src.maxTricksWon;
      dst.trumpSuit = src.trumpSuit;
      dst.trickLeader = (src.trickSize == 0U ? src.playerToMove : src.trickLeader);
      dst.leadSuit = (src.leadSuit < 0 ? move.suit : src.leadSuit);
      dst.objective = src.objective;
      dst.contractTargetTricks = src.contractTargetTricks;

      std::uint64_t h = src.zobristHash;
      h ^= gZobrist.playerToMove[src.playerToMove & 3];
      if (src.maxTricksWon >= 0 &&
          src.maxTricksWon < static_cast<int>(ZobristTable::MAX_TRICKS))
      {
        h ^= gZobrist.maxTricksWon[src.maxTricksWon];
      }

      const int player = src.playerToMove;
      const int moveSuit = move.suit;
      const int rv = RankValue(move.rank);
      const std::uint16_t rankBit = static_cast<std::uint16_t>(
        1U << static_cast<unsigned>(rv));
      const int rankIdx = rv - 2;
      const int srcLead = src.leadSuit;

      std::uint64_t m = src.possibleWorlds.bits;
      while (m != 0ULL)
      {
        const unsigned w = static_cast<unsigned>(__builtin_ctzll(m));
        m &= (m - 1ULL);
        const std::uint16_t suitHold = src.holdings[w][player][moveSuit];
        const bool canPlay = ((suitHold & rankBit) != 0U) &&
          (srcLead < 0 || srcLead == moveSuit ||
           src.holdings[w][player][srcLead] == 0U);
        if (! canPlay)
        {
          h ^= gZobrist.worldMaskBit[w];
          h ^= src.worldCardHash[w];
          continue;
        }

        dst.possibleWorlds.bits |= (1ULL << w);
        memcpy(dst.holdings[w], src.holdings[w], sizeof(dst.holdings[w]));
        dst.holdings[w][player][moveSuit] = static_cast<std::uint16_t>(
          suitHold & ~rankBit);
        dst.worldCardCount[w] = static_cast<std::uint8_t>(
          src.worldCardCount[w] - 1U);
        const std::uint64_t cardZ = gZobrist.card[w][player][moveSuit][rankIdx];
        dst.worldCardHash[w] = src.worldCardHash[w] ^ cardZ;
        h ^= cardZ;
      }

      for (unsigned t = 0U; t < src.trickSize; t++)
      {
        dst.currentTrick[t] = src.currentTrick[t];
        dst.currentTrickPlayers[t] = src.currentTrickPlayers[t];
      }
      dst.currentTrick[src.trickSize] = move;
      dst.currentTrickPlayers[src.trickSize] = player;
      const unsigned newTrickSize = static_cast<unsigned>(src.trickSize) + 1U;
      const bool completedTrick = (newTrickSize == 4U);

      if (completedTrick)
      {
        for (unsigned t = 0U; t < 3U; t++)
        {
          const int tri = RankCharToIndex(src.currentTrick[t].rank);
          if (tri >= 0)
            h ^= gZobrist.currentTrickCard[t][src.currentTrick[t].suit][tri];
        }
        const int winner = FastTrickWinner(dst.currentTrick,
          dst.currentTrickPlayers, dst.leadSuit, dst.trumpSuit);
        if (SeatSide(winner) == dst.maxSide)
          dst.maxTricksWon++;
        dst.trickSize = 0U;
        dst.leadSuit = -1;
        dst.playerToMove = winner;
        dst.trickLeader = winner;
      }
      else
      {
        dst.trickSize = static_cast<std::uint8_t>(newTrickSize);
        dst.playerToMove = (player + 1) & 3;
        h ^= gZobrist.currentTrickCard[src.trickSize][moveSuit][rankIdx];
      }

      h ^= gZobrist.playerToMove[dst.playerToMove & 3];
      if (dst.maxTricksWon >= 0 &&
          dst.maxTricksWon < static_cast<int>(ZobristTable::MAX_TRICKS))
      {
        h ^= gZobrist.maxTricksWon[dst.maxTricksWon];
      }
      dst.zobristHash = h;
#ifndef NDEBUG
      Check(dst.zobristHash == RecomputeFastZobristHash(dst),
        "PlayFastBridgeMove incremental Zobrist hash must match full recomputed Zobrist hash");
#endif
      return (src.trickSize == 3U && completedTrick);
    }

    ParetoFront MakeFastBridgeBinaryConstantFront(
      const FastBridgeState& fast,
      const bool allWin)
    {
      ParetoFront front(fast.possibleWorlds.count);
      front.Insert(OutcomeVector::MakeBinary(
        fast.possibleWorlds.count,
        fast.possibleWorlds.bits,
        (allWin ? fast.possibleWorlds.bits : 0ULL)));
      return front;
    }

    bool SameFastMaxSideHoldings(const FastBridgeState& fast)
    {
      std::uint64_t m = fast.possibleWorlds.bits;
      if ((m & (m - 1ULL)) == 0ULL)
        return true;

      const unsigned w0 = static_cast<unsigned>(__builtin_ctzll(m));
      m &= (m - 1ULL);
      const int s0 = fast.maxSide & 3;
      const int s1 = (fast.maxSide + 2) & 3;
      while (m != 0ULL)
      {
        const unsigned w = static_cast<unsigned>(__builtin_ctzll(m));
        m &= (m - 1ULL);
        for (int suit = 0; suit < 4; suit++)
        {
          if (fast.holdings[w][s0][suit] != fast.holdings[w0][s0][suit] ||
              fast.holdings[w][s1][suit] != fast.holdings[w0][s1][suit])
          {
            return false;
          }
        }
      }
      return true;
    }

    bool TryFastBridgeEarlyContractCut(
      const FastBridgeState& fast,
      const WorldMask& usefulWorlds,
      ParetoFront& outFront)
    {
      if (fast.objective != ALPHA_MU_OBJECTIVE_CONTRACT_TARGET ||
          fast.possibleWorlds.Empty())
      {
        return false;
      }

      int minRemaining = 100;
      int maxRemaining = 0;
      std::uint64_t m = fast.possibleWorlds.bits;
      while (m != 0ULL)
      {
        const unsigned w = static_cast<unsigned>(__builtin_ctzll(m));
        m &= (m - 1ULL);
        const int rem = FastRemainingTricksInWorld(fast, w);
        if (rem < minRemaining)
          minRemaining = rem;
        if (rem > maxRemaining)
          maxRemaining = rem;
      }

      if (minRemaining != maxRemaining)
        return false;

      if (maxRemaining > 0 &&
          (! (usefulWorlds == fast.possibleWorlds) ||
           ! SameFastMaxSideHoldings(fast)))
      {
        return false;
      }

      if (fast.maxTricksWon >= fast.contractTargetTricks)
      {
        NoteTerminalFront();
        outFront = MakeFastBridgeBinaryConstantFront(fast, true);
        return true;
      }

      if (fast.maxTricksWon + maxRemaining < fast.contractTargetTricks)
      {
        NoteTerminalFront();
        outFront = MakeFastBridgeBinaryConstantFront(fast, false);
        return true;
      }

      return false;
    }

    ParetoFront MakeFastBridgeTerminalFront(const FastBridgeState& fast)
    {
      NoteTerminalFront();
      if (fast.objective == ALPHA_MU_OBJECTIVE_CONTRACT_TARGET)
      {
        const bool made = (fast.maxTricksWon >= fast.contractTargetTricks);
        return MakeFastBridgeBinaryConstantFront(fast, made);
      }

      ParetoFront front(fast.possibleWorlds.count);
      OutcomeVector vec(fast.possibleWorlds.count);
      vec.valid = fast.possibleWorlds;
      std::uint64_t m = fast.possibleWorlds.bits;
      while (m != 0ULL)
      {
        const unsigned w = static_cast<unsigned>(__builtin_ctzll(m));
        m &= (m - 1ULL);
        vec.values[w] = fast.maxTricksWon;
      }
      front.Insert(vec);
      return front;
    }

    int EvaluateFastBridgeContractWorld(
      const FastBridgeState& fast,
      const unsigned worldIndex,
      const SearchExecutionContext& context)
    {
      const int tricksRemaining = FastRemainingTricksInWorld(fast, worldIndex);
      const int neededMax = fast.contractTargetTricks - fast.maxTricksWon;
      if (neededMax <= 0)
        return 1;
      if (neededMax > tricksRemaining)
        return 0;

      if (context.benchmarkProgress != NULL)
        context.benchmarkProgress->ddsLeafCalls++;

      const bool maximizingToMove =
        (SeatSide(fast.playerToMove) == fast.maxSide);
      const int ddsTarget =
        (maximizingToMove ? neededMax : (tricksRemaining - neededMax + 1));
      const deal dl = MakeFastDDSDeal(fast, worldIndex);
      int ddsAchieved = 0;

      if (context.ddsLeafCache != nullptr)
      {
        const DDSDealCacheKey key = MakeDDSDealCacheKey(dl, ddsTarget);
        const std::uint64_t keyHash = HashDDSDealCacheKey(key);
        if (! context.ddsLeafCache->Lookup(key, keyHash, ddsAchieved))
        {
          int ret = RETURN_NO_FAULT;
          chrono::steady_clock::time_point ddsStart;
          if (context.benchmarkProgress != NULL)
            ddsStart = chrono::steady_clock::now();
          ddsAchieved = EvalDDSBatchTask(dl, ddsTarget, context.ddsThreadId, ret);
          if (context.benchmarkProgress != NULL)
          {
            context.benchmarkProgress->ddsLeafSeconds += chrono::duration<double>(
              chrono::steady_clock::now() - ddsStart).count();
          }
          if (ret != RETURN_NO_FAULT)
            CheckDDS(ret, "SolveBoard contract-target fast bridge DDS leaf");
          context.ddsLeafCache->Store(key, keyHash, ddsAchieved);
        }
      }
      else
      {
        int ret = RETURN_NO_FAULT;
        chrono::steady_clock::time_point ddsStart;
        if (context.benchmarkProgress != NULL)
          ddsStart = chrono::steady_clock::now();
        ddsAchieved = EvalDDSBatchTask(dl, ddsTarget, context.ddsThreadId, ret);
        if (context.benchmarkProgress != NULL)
        {
          context.benchmarkProgress->ddsLeafSeconds += chrono::duration<double>(
            chrono::steady_clock::now() - ddsStart).count();
        }
        if (ret != RETURN_NO_FAULT)
          CheckDDS(ret, "SolveBoard contract-target fast bridge DDS leaf");
      }

      return (maximizingToMove ? ddsAchieved : (1 - ddsAchieved));
    }

    int ExactFastBridgeDDSScoreForWorld(
      const FastBridgeState& fast,
      const unsigned worldIndex,
      const SearchExecutionContext& context)
    {
      if (context.benchmarkProgress != NULL)
        context.benchmarkProgress->ddsLeafCalls++;

      const deal dl = MakeFastDDSDeal(fast, worldIndex);
      int best = 0;

      if (context.ddsLeafCache != nullptr)
      {
        const DDSDealCacheKey key = MakeDDSDealCacheKey(dl);
        const std::uint64_t keyHash = HashDDSDealCacheKey(key);
        if (! context.ddsLeafCache->Lookup(key, keyHash, best))
        {
          futureTricks fut;
          memset(&fut, 0, sizeof(fut));
          chrono::steady_clock::time_point ddsStart;
          if (context.benchmarkProgress != NULL)
            ddsStart = chrono::steady_clock::now();
          const int ret = SolveBoard(dl, -1, 1, 1, &fut, context.ddsThreadId);
          if (context.benchmarkProgress != NULL)
          {
            context.benchmarkProgress->ddsLeafSeconds += chrono::duration<double>(
              chrono::steady_clock::now() - ddsStart).count();
          }
          if (ret != RETURN_NO_FAULT)
            CheckDDS(ret, "SolveBoard exact fast bridge DDS score");
          best = BestScore(fut);
          context.ddsLeafCache->Store(key, keyHash, best);
        }
      }
      else
      {
        futureTricks fut;
        memset(&fut, 0, sizeof(fut));
        chrono::steady_clock::time_point ddsStart;
        if (context.benchmarkProgress != NULL)
          ddsStart = chrono::steady_clock::now();
        const int ret = SolveBoard(dl, -1, 1, 1, &fut, context.ddsThreadId);
        if (context.benchmarkProgress != NULL)
        {
          context.benchmarkProgress->ddsLeafSeconds += chrono::duration<double>(
            chrono::steady_clock::now() - ddsStart).count();
        }
        if (ret != RETURN_NO_FAULT)
          CheckDDS(ret, "SolveBoard exact fast bridge DDS score");
        best = BestScore(fut);
      }

      const int tricksRemaining = FastRemainingTricksInWorld(fast, worldIndex);
      const int maxAdditional =
        (SeatSide(fast.playerToMove) == fast.maxSide ?
          best : tricksRemaining - best);
      return fast.maxTricksWon + maxAdditional;
    }

    ParetoFront MakeFastBridgeContractLeafFront(
      const FastBridgeState& fast,
      const unsigned (&active)[64],
      const unsigned activeCount,
      const SearchExecutionContext& context)
    {
      const int neededMax = fast.contractTargetTricks - fast.maxTricksWon;
      if (neededMax <= 0)
        return MakeFastBridgeBinaryConstantFront(fast, true);

      const bool maximizingToMove =
        (SeatSide(fast.playerToMove) == fast.maxSide);

      int ddsAchieved[64];
      int worldToUniqueMiss[64];
      unsigned uniquePreferredWorlds[64];
      int uniqueTargets[64];
      vector<deal> uniqueDeals;
      vector<DDSDealCacheKey> uniqueKeys;
      vector<std::uint64_t> uniqueHashes;
      int maxMissTricks = 0;
      unsigned evaluatedWorldCalls = 0U;
      std::uint64_t winBits = 0ULL;

      for (unsigned i = 0U; i < activeCount; i++)
      {
        const unsigned w = active[i];
        const int tricksRemaining = FastRemainingTricksInWorld(fast, w);
        worldToUniqueMiss[i] = -1;
        ddsAchieved[i] = -1;

        if (neededMax > tricksRemaining)
          continue;

        evaluatedWorldCalls++;
        const int ddsTarget =
          (maximizingToMove ? neededMax : (tricksRemaining - neededMax + 1));
        const deal dl = MakeFastDDSDeal(fast, w);
        const DDSDealCacheKey key = MakeDDSDealCacheKey(dl, ddsTarget);
        const std::uint64_t keyHash = HashDDSDealCacheKey(key);

        int cachedAchieved = 0;
        if (context.ddsLeafCache != nullptr &&
            context.ddsLeafCache->Lookup(key, keyHash, cachedAchieved))
        {
          ddsAchieved[i] = cachedAchieved;
          continue;
        }

        int existingUnique = -1;
        for (size_t u = 0U; u < uniqueKeys.size(); u++)
        {
          if (uniqueKeys[u] == key)
          {
            existingUnique = static_cast<int>(u);
            break;
          }
        }
        if (existingUnique >= 0)
        {
          worldToUniqueMiss[i] = existingUnique;
        }
        else
        {
          if (uniqueDeals.empty())
          {
            uniqueDeals.reserve(activeCount);
            uniqueKeys.reserve(activeCount);
            uniqueHashes.reserve(activeCount);
          }
          const size_t nextIdx = uniqueDeals.size();
          worldToUniqueMiss[i] = static_cast<int>(nextIdx);
          uniquePreferredWorlds[nextIdx] = w;
          uniqueTargets[nextIdx] = ddsTarget;
          uniqueDeals.push_back(dl);
          uniqueKeys.push_back(key);
          uniqueHashes.push_back(keyHash);
          if (tricksRemaining > maxMissTricks)
            maxMissTricks = tricksRemaining;
        }
      }

      if (context.benchmarkProgress != NULL && evaluatedWorldCalls > 0U)
        context.benchmarkProgress->ddsLeafCalls += evaluatedWorldCalls;

      if (! uniqueDeals.empty())
      {
        const unsigned effectiveWorkers =
          (context.leafWorkers > 1 && maxMissTricks >= 3 ?
            static_cast<unsigned>(context.leafWorkers) : 1U);
        vector<int> uniqueScores(uniqueDeals.size(), 0);
        vector<int> uniqueRets(uniqueDeals.size(), RETURN_NO_FAULT);

        chrono::steady_clock::time_point ddsStart;
        if (context.benchmarkProgress != NULL)
          ddsStart = chrono::steady_clock::now();
        RunLeafSolveBatch(uniqueDeals, uniqueTargets, uniquePreferredWorlds,
          max(0, context.ddsThreadId), effectiveWorkers,
          uniqueScores, uniqueRets);
        if (context.benchmarkProgress != NULL)
        {
          context.benchmarkProgress->ddsLeafSeconds += chrono::duration<double>(
            chrono::steady_clock::now() - ddsStart).count();
        }

        for (size_t u = 0U; u < uniqueDeals.size(); u++)
        {
          if (uniqueRets[u] != RETURN_NO_FAULT)
            CheckDDS(uniqueRets[u], "SolveBoard contract-target fast bridge DDS leaf");
          if (context.ddsLeafCache != nullptr)
          {
            context.ddsLeafCache->Store(uniqueKeys[u], uniqueHashes[u],
              uniqueScores[u]);
          }
        }

        for (unsigned i = 0U; i < activeCount; i++)
        {
          const int u = worldToUniqueMiss[i];
          if (u >= 0)
            ddsAchieved[i] = uniqueScores[static_cast<size_t>(u)];
        }
      }

      for (unsigned i = 0U; i < activeCount; i++)
      {
        if (ddsAchieved[i] < 0)
          continue;
        const int worldWin =
          (maximizingToMove ? ddsAchieved[i] : (1 - ddsAchieved[i]));
        if (worldWin > 0)
          winBits |= (1ULL << active[i]);
      }

      ParetoFront front(fast.possibleWorlds.count);
      front.Insert(OutcomeVector::MakeBinary(
        fast.possibleWorlds.count, fast.possibleWorlds.bits, winBits));
      return front;
    }

    ParetoFront MakeFastBridgeDDSLeafFront(
      const FastBridgeState& fast,
      const SearchExecutionContext& context)
    {
      unsigned active[64];
      unsigned activeCount = 0U;
      std::uint64_t m = fast.possibleWorlds.bits;
      while (m != 0ULL)
      {
        const unsigned w = static_cast<unsigned>(__builtin_ctzll(m));
        m &= (m - 1ULL);
        active[activeCount++] = w;
      }

      if (activeCount == 0U)
      {
        NoteDDSLeafCut();
        if (fast.objective == ALPHA_MU_OBJECTIVE_CONTRACT_TARGET)
        {
          ParetoFront emptyFront(fast.possibleWorlds.count);
          emptyFront.Insert(OutcomeVector::MakeBinary(
            fast.possibleWorlds.count,
            WorldMask::All(fast.possibleWorlds.count).bits,
            0ULL));
          return emptyFront;
        }
        return MakeZeroFront(fast.possibleWorlds.count);
      }

      bool allFinished = (fast.trickSize == 0U);
      if (allFinished)
      {
        for (unsigned i = 0U; i < activeCount; i++)
        {
          if (fast.worldCardCount[active[i]] != 0U)
          {
            allFinished = false;
            break;
          }
        }
      }
      if (allFinished)
      {
        NoteDDSLeafCut();
        return MakeFastBridgeTerminalFront(fast);
      }

      if (fast.objective == ALPHA_MU_OBJECTIVE_CONTRACT_TARGET)
        return MakeFastBridgeContractLeafFront(fast, active, activeCount, context);

      ParetoFront front(fast.possibleWorlds.count);
      OutcomeVector vec(fast.possibleWorlds.count);
      vec.valid = fast.possibleWorlds;

      if (context.benchmarkProgress != NULL)
        context.benchmarkProgress->ddsLeafCalls += activeCount;

      const bool maximizingToMove =
        (SeatSide(fast.playerToMove) == fast.maxSide);

      int bestScores[64];
      int worldTricks[64];
      int worldToUniqueMiss[64];
      unsigned uniquePreferredWorlds[64];
      vector<deal> uniqueDeals;
      vector<DDSDealCacheKey> uniqueKeys;
      vector<std::uint64_t> uniqueHashes;
      int maxMissTricks = 0;

      for (unsigned i = 0U; i < activeCount; i++)
      {
        const unsigned w = active[i];
        const int tricksRemaining = FastRemainingTricksInWorld(fast, w);
        worldTricks[i] = tricksRemaining;
        worldToUniqueMiss[i] = -1;

        const deal dl = MakeFastDDSDeal(fast, w);
        const DDSDealCacheKey key = MakeDDSDealCacheKey(dl);
        const std::uint64_t keyHash = HashDDSDealCacheKey(key);

        int cachedBest = 0;
        if (context.ddsLeafCache != nullptr &&
            context.ddsLeafCache->Lookup(key, keyHash, cachedBest))
        {
          bestScores[i] = cachedBest;
          continue;
        }

        int existingUnique = -1;
        for (size_t u = 0U; u < uniqueKeys.size(); u++)
        {
          if (uniqueKeys[u] == key)
          {
            existingUnique = static_cast<int>(u);
            break;
          }
        }
        if (existingUnique >= 0)
        {
          worldToUniqueMiss[i] = existingUnique;
        }
        else
        {
          if (uniqueDeals.empty())
          {
            uniqueDeals.reserve(activeCount);
            uniqueKeys.reserve(activeCount);
            uniqueHashes.reserve(activeCount);
          }
          const size_t nextIdx = uniqueDeals.size();
          worldToUniqueMiss[i] = static_cast<int>(nextIdx);
          uniquePreferredWorlds[nextIdx] = w;
          uniqueDeals.push_back(dl);
          uniqueKeys.push_back(key);
          uniqueHashes.push_back(keyHash);
          if (tricksRemaining > maxMissTricks)
            maxMissTricks = tricksRemaining;
        }
      }

      if (! uniqueDeals.empty())
      {
        const unsigned effectiveWorkers =
          (context.leafWorkers > 1 && maxMissTricks >= 3 ?
            static_cast<unsigned>(context.leafWorkers) : 1U);
        vector<int> uniqueBestScores(uniqueDeals.size(), 0);
        vector<int> uniqueRets(uniqueDeals.size(), RETURN_NO_FAULT);

        chrono::steady_clock::time_point ddsStart;
        if (context.benchmarkProgress != NULL)
          ddsStart = chrono::steady_clock::now();
        RunLeafSolveBatch(uniqueDeals, nullptr, uniquePreferredWorlds,
          max(0, context.ddsThreadId), effectiveWorkers,
          uniqueBestScores, uniqueRets);
        if (context.benchmarkProgress != NULL)
        {
          context.benchmarkProgress->ddsLeafSeconds += chrono::duration<double>(
            chrono::steady_clock::now() - ddsStart).count();
        }

        for (size_t u = 0U; u < uniqueDeals.size(); u++)
        {
          if (uniqueRets[u] != RETURN_NO_FAULT)
            CheckDDS(uniqueRets[u], "SolveBoard fast bridge DDS leaf");
          if (context.ddsLeafCache != nullptr)
          {
            context.ddsLeafCache->Store(uniqueKeys[u], uniqueHashes[u],
              uniqueBestScores[u]);
          }
        }

        for (unsigned i = 0U; i < activeCount; i++)
        {
          const int u = worldToUniqueMiss[i];
          if (u >= 0)
            bestScores[i] = uniqueBestScores[static_cast<size_t>(u)];
        }
      }

      for (unsigned i = 0U; i < activeCount; i++)
      {
        const unsigned w = active[i];
        const int best = bestScores[i];
        const int maxAdditional =
          (maximizingToMove ? best : worldTricks[i] - best);
        vec.values[w] = fast.maxTricksWon + maxAdditional;
      }

      front.Insert(vec);
      return front;
    }

    OutcomeVector MakeFastBridgeOptimisticValues(
      const FastBridgeState& fast,
      const SearchExecutionContext& context)
    {
      if (fast.objective == ALPHA_MU_OBJECTIVE_CONTRACT_TARGET)
      {
        std::uint64_t winBits = 0ULL;
        std::uint64_t m = fast.possibleWorlds.bits;
        while (m != 0ULL)
        {
          const unsigned w = static_cast<unsigned>(__builtin_ctzll(m));
          m &= (m - 1ULL);
          if (fast.maxTricksWon + FastRemainingTricksInWorld(fast, w) >=
              fast.contractTargetTricks)
          {
            winBits |= (1ULL << w);
          }
        }
        if (context.bridgeSearch.hasOptimisticValues)
        {
          std::uint64_t om = context.bridgeSearch.optimisticValues.valid.bits;
          while (om != 0ULL)
          {
            const unsigned i = static_cast<unsigned>(__builtin_ctzll(om));
            om &= (om - 1ULL);
            if (context.bridgeSearch.optimisticValues.values[i] > 0)
              winBits |= (1ULL << i);
          }
        }
        return OutcomeVector::MakeBinary(
          fast.possibleWorlds.count, fast.possibleWorlds.bits, winBits);
      }

      OutcomeVector optimistic(fast.possibleWorlds.count);
      optimistic.valid = fast.possibleWorlds;
      std::uint64_t m = fast.possibleWorlds.bits;
      while (m != 0ULL)
      {
        const unsigned w = static_cast<unsigned>(__builtin_ctzll(m));
        m &= (m - 1ULL);
        optimistic.values[w] = fast.maxTricksWon +
          FastRemainingTricksInWorld(fast, w);
      }

      if (context.bridgeSearch.hasOptimisticValues)
      {
        std::uint64_t om = context.bridgeSearch.optimisticValues.valid.bits;
        while (om != 0ULL)
        {
          const unsigned i = static_cast<unsigned>(__builtin_ctzll(om));
          om &= (om - 1ULL);
          optimistic.values[i] = max(
            static_cast<int>(optimistic.values[i]),
            static_cast<int>(context.bridgeSearch.optimisticValues.values[i]));
        }
      }
      return optimistic;
    }

    bool ShouldFastBridgeAlphaCut(
      const FastBridgeState& fast,
      const WorldMask& usefulWorlds,
      const ParetoFront& front,
      const SearchExecutionContext& context)
    {
      if (! context.bridgeSearch.enableAncestorCuts ||
          context.bridgeSearch.upperMaxFronts.empty())
      {
        return false;
      }

      const ParetoFront optimisticFront = front.CompleteOptimistically(
        usefulWorlds,
        MakeFastBridgeOptimisticValues(fast, context));
      if (optimisticFront.ValidWorlds().PopCount() > front.ValidWorlds().PopCount())
        NoteOptimisticCompletion();

      if (context.bridgeSearch.upperMaxFronts.back()->DominatesFront(
            optimisticFront))
      {
        NoteEarlyAlphaCut();
        return true;
      }

      for (unsigned i = 0U; i + 1U < context.bridgeSearch.upperMaxFronts.size(); i++)
      {
        if (context.bridgeSearch.upperMaxFronts[i]->DominatesFront(optimisticFront))
        {
          NoteDeepAlphaCut();
          return true;
        }
      }
      return false;
    }

    ParetoFront MakeFastBridgeZeroFront(const FastBridgeState& fast)
    {
      if (fast.objective == ALPHA_MU_OBJECTIVE_CONTRACT_TARGET)
        return MakeFastBridgeBinaryConstantFront(fast, false);

      ParetoFront front(fast.possibleWorlds.count);
      OutcomeVector vec(fast.possibleWorlds.count);
      vec.valid = fast.possibleWorlds;
      front.Insert(vec);
      return front;
    }

    ParetoFront SearchFastBridgeStateExactImpl(
      const FastBridgeState& fast,
      const int tricksRemaining,
      const unsigned ply,
      FastSearchTables& tables,
      SearchExecutionContext& context,
      bool * exactComplete)
    {
      MaybeReportBenchmarkBoardProgressCounts(
        fast.possibleWorlds.PopCount(),
        static_cast<unsigned>(fast.trickSize),
        fast.playerToMove,
        tricksRemaining,
        context);

      const WorldMask usefulWorlds = (! context.bridgeSearch.hasUsefulWorlds ?
        fast.possibleWorlds :
        context.bridgeSearch.usefulWorlds.Intersection(fast.possibleWorlds));

      if (usefulWorlds.Empty())
      {
        NoteEmptyWorldCut();
        if (exactComplete != NULL)
          *exactComplete = true;
        return MakeFastBridgeZeroFront(fast);
      }

      ParetoFront earlyContractFront(fast.possibleWorlds.count);
      if (TryFastBridgeEarlyContractCut(fast, usefulWorlds, earlyContractFront))
      {
        if (exactComplete != NULL)
          *exactComplete = true;
        return earlyContractFront;
      }

      if (usefulWorlds.PopCount() == 1U)
      {
        const unsigned world = static_cast<unsigned>(
          __builtin_ctzll(usefulWorlds.bits));
        if (FastRemainingTricksInWorld(fast, world) >= 3)
        {
          if (exactComplete != NULL)
            *exactComplete = true;
          if (fast.objective == ALPHA_MU_OBJECTIVE_CONTRACT_TARGET)
          {
            const int winBit = EvaluateFastBridgeContractWorld(
              fast, world, context);
            return MakeSingleWorldBinaryFront(
              fast.possibleWorlds.count, world, winBit);
          }
          const int value = ExactFastBridgeDDSScoreForWorld(fast, world, context);
          return MakeSingleWorldFront(fast.possibleWorlds.count, world, value);
        }
      }

      if (tricksRemaining <= 0)
      {
        NoteDDSLeafCut();
        if (exactComplete != NULL)
          *exactComplete = true;
        return MakeFastBridgeDDSLeafFront(fast, context);
      }

      BridgeMove moves[52];
      std::uint64_t moveWorldBits[52];
      const unsigned moveCount = GenerateFastBridgeMoves(
        fast, context.bridgeSearch.collapseEquivalentMoves, moves, moveWorldBits);
      if (moveCount == 0U)
      {
        NoteNoMoveLeafCut();
        if (exactComplete != NULL)
          *exactComplete = true;
        return MakeFastBridgeDDSLeafFront(fast, context);
      }

      OrderFastBridgeMoves(fast, usefulWorlds, ply, tables, nullptr, context,
        moveCount, moves, moveWorldBits);

      const bool savedHasUseful = context.bridgeSearch.hasUsefulWorlds;
      const WorldMask savedUseful = context.bridgeSearch.usefulWorlds;

      if (SeatSide(fast.playerToMove) == fast.maxSide)
      {
        ParetoFront front(fast.possibleWorlds.count);
        bool complete = true;
        const bool pushedUpper = context.bridgeSearch.enableAncestorCuts;
        if (pushedUpper)
          context.bridgeSearch.upperMaxFronts.push_back(&front);

        FastBridgeState childState;
        for (unsigned i = 0U; i < moveCount; i++)
        {
          const bool trickDone = PlayFastBridgeMove(fast, moves[i], childState);
          const int nextDepth = tricksRemaining - (trickDone ? 1 : 0);
          context.bridgeSearch.hasUsefulWorlds = true;
          context.bridgeSearch.usefulWorlds =
            usefulWorlds.Intersection(childState.possibleWorlds);
          bool childComplete = false;
          const ParetoFront childFront = SearchFastBridgeStateExactImpl(
            childState, nextDepth, ply + 1U, tables, context, &childComplete);
          front = ParetoFront::MaxMerge(front, childFront);
          complete = complete && childComplete;
          if (context.bridgeSearch.enableAncestorCuts &&
              i + 1U < moveCount &&
              childFront.WinsAll(usefulWorlds))
          {
            NoteCutOnWinCut();
            tables.RecordCutoff(ply, fast.playerToMove, moves[i], tricksRemaining);
            complete = false;
            break;
          }
        }

        if (pushedUpper)
          context.bridgeSearch.upperMaxFronts.pop_back();
        context.bridgeSearch.hasUsefulWorlds = savedHasUseful;
        context.bridgeSearch.usefulWorlds = savedUseful;
        if (exactComplete != NULL)
          *exactComplete = complete;
        return front;
      }

      ParetoFront front(fast.possibleWorlds.count);
      bool initialized = false;
      WorldMask currentUseful = usefulWorlds;
      bool complete = true;
      FastBridgeState childState;
      for (unsigned i = 0U; i < moveCount; i++)
      {
        const bool trickDone = PlayFastBridgeMove(fast, moves[i], childState);
        const int nextDepth = tricksRemaining - (trickDone ? 1 : 0);
        context.bridgeSearch.hasUsefulWorlds = true;
        context.bridgeSearch.usefulWorlds =
          currentUseful.Intersection(childState.possibleWorlds);
        bool childComplete = false;
        const ParetoFront childFront = SearchFastBridgeStateExactImpl(
          childState, nextDepth, ply + 1U, tables, context, &childComplete);
        complete = complete && childComplete;
        if (! initialized)
        {
          front = childFront;
          initialized = true;
        }
        else
        {
          front = ParetoFront::MinProduct(front, childFront);
        }

        currentUseful = currentUseful.Intersection(front.UsefulWorlds());
        if (ShouldFastBridgeAlphaCut(fast, currentUseful, front, context))
        {
          tables.RecordCutoff(ply, fast.playerToMove, moves[i], tricksRemaining);
          complete = false;
          break;
        }
      }

      context.bridgeSearch.hasUsefulWorlds = savedHasUseful;
      context.bridgeSearch.usefulWorlds = savedUseful;
      if (exactComplete != NULL)
        *exactComplete = complete;
      return front;
    }

    ParetoFront SearchFastBridgeStateExact(
      const FastBridgeState& fast,
      const int tricksRemaining,
      SearchExecutionContext& context,
      bool * exactComplete)
    {
      FastSearchTables tables;
      return SearchFastBridgeStateExactImpl(
        fast, tricksRemaining, 0U, tables, context, exactComplete);
    }

    ParetoFront SearchFastBridgeStateWithTTExactImpl(
      const FastBridgeState& fast,
      const int tricksRemaining,
      const unsigned ply,
      FastSearchTables& tables,
      SearchExecutionContext& context,
      BridgeTranspositionTable * tt,
      BridgeTTStats * ttStats,
      bool * exactComplete,
      bool * upperSoundOut)
    {
      MaybeReportBenchmarkBoardProgressCounts(
        fast.possibleWorlds.PopCount(),
        static_cast<unsigned>(fast.trickSize),
        fast.playerToMove,
        tricksRemaining,
        context);

      const WorldMask usefulWorlds = (! context.bridgeSearch.hasUsefulWorlds ?
        fast.possibleWorlds :
        context.bridgeSearch.usefulWorlds.Intersection(fast.possibleWorlds));
      const std::uint8_t ttDepth = static_cast<std::uint8_t>(
        tricksRemaining <= 0 ? 0 :
        (tricksRemaining >= static_cast<int>(kTTExactTerminalDepth) ?
          static_cast<int>(kTTExactTerminalDepth) - 1 : tricksRemaining));

      const bool maximizingNode = (SeatSide(fast.playerToMove) == fast.maxSide);
      const unsigned long long hash = fast.zobristHash;
      BridgeMove ttBestMove(-1, '\0');
      bool hasTTBestMove = false;

      if (tt != NULL)
      {
        if (ttStats != NULL)
          ttStats->probes++;

        const BridgeTTEntry * entry = tt->ProbeEntry(hash, usefulWorlds.bits);
        if (entry != NULL)
        {
          if (entry->bestMoveSuit < 4U)
          {
            ttBestMove = BridgeMove(static_cast<int>(entry->bestMoveSuit),
              entry->bestMoveRank);
            hasTTBestMove = true;
          }

          if (entry->boundType != TT_BOUND_MOVE_ONLY &&
              entry->frontIndex != UINT32_MAX &&
              (entry->depth == ttDepth || entry->depth == kTTExactTerminalDepth))
          {
            const ParetoFront& cachedFront = tt->FrontAt(entry->frontIndex);
            if (entry->boundType == TT_BOUND_EXACT)
            {
              if (ttStats != NULL)
                ttStats->hits++;
              NoteTTCut();
              if (exactComplete != NULL)
                *exactComplete = true;
              if (upperSoundOut != NULL)
                *upperSoundOut = true;
              return cachedFront;
            }

            if (context.bridgeSearch.enableAncestorCuts &&
                entry->depth == ttDepth)
            {
              if (maximizingNode && entry->boundType == TT_BOUND_LOWER &&
                  cachedFront.WinsAll(usefulWorlds))
              {
                if (ttStats != NULL)
                  ttStats->hits++;
                NoteTTCut();
                if (exactComplete != NULL)
                  *exactComplete = false;
                if (upperSoundOut != NULL)
                  *upperSoundOut = false;
                return cachedFront;
              }
              if (! maximizingNode && entry->boundType == TT_BOUND_UPPER &&
                  ShouldFastBridgeAlphaCut(
                    fast,
                    usefulWorlds.Intersection(cachedFront.UsefulWorlds()),
                    cachedFront,
                    context))
              {
                if (ttStats != NULL)
                  ttStats->hits++;
                NoteTTCut();
                if (exactComplete != NULL)
                  *exactComplete = false;
                if (upperSoundOut != NULL)
                  *upperSoundOut = true;
                return cachedFront;
              }
            }
          }
        }
        else if (ttStats != NULL)
        {
          ttStats->collisions += tt->CountProbeCollisions(hash, usefulWorlds.bits);
        }
      }

      if (usefulWorlds.Empty())
      {
        NoteEmptyWorldCut();
        const ParetoFront zeroFront = MakeFastBridgeZeroFront(fast);
        if (exactComplete != NULL)
          *exactComplete = true;
        if (upperSoundOut != NULL)
          *upperSoundOut = true;
        if (tt != NULL)
        {
          if (ttStats != NULL)
            ttStats->stores++;
          tt->Store(hash, usefulWorlds.bits, zeroFront,
            kTTExactTerminalDepth, TT_BOUND_EXACT);
        }
        return zeroFront;
      }

      ParetoFront earlyContractFront(fast.possibleWorlds.count);
      if (TryFastBridgeEarlyContractCut(fast, usefulWorlds, earlyContractFront))
      {
        if (exactComplete != NULL)
          *exactComplete = true;
        if (upperSoundOut != NULL)
          *upperSoundOut = true;
        if (tt != NULL)
        {
          if (ttStats != NULL)
            ttStats->stores++;
          tt->Store(hash, usefulWorlds.bits, earlyContractFront,
            kTTExactTerminalDepth, TT_BOUND_EXACT);
        }
        return earlyContractFront;
      }

      if (usefulWorlds.PopCount() == 1U)
      {
        const unsigned world = static_cast<unsigned>(
          __builtin_ctzll(usefulWorlds.bits));
        if (FastRemainingTricksInWorld(fast, world) >= 3)
        {
          ParetoFront singleFront(fast.possibleWorlds.count);
          if (fast.objective == ALPHA_MU_OBJECTIVE_CONTRACT_TARGET)
          {
            const int winBit = EvaluateFastBridgeContractWorld(
              fast, world, context);
            singleFront = MakeSingleWorldBinaryFront(
              fast.possibleWorlds.count, world, winBit);
          }
          else
          {
            const int value = ExactFastBridgeDDSScoreForWorld(
              fast, world, context);
            singleFront = MakeSingleWorldFront(
              fast.possibleWorlds.count, world, value);
          }
          if (exactComplete != NULL)
            *exactComplete = true;
          if (upperSoundOut != NULL)
            *upperSoundOut = true;
          if (tt != NULL)
          {
            if (ttStats != NULL)
              ttStats->stores++;
            tt->Store(hash, usefulWorlds.bits, singleFront,
              kTTExactTerminalDepth, TT_BOUND_EXACT);
          }
          return singleFront;
        }
      }

      if (tricksRemaining <= 0)
      {
        NoteDDSLeafCut();
        const ParetoFront leafFront = MakeFastBridgeDDSLeafFront(fast, context);
        if (exactComplete != NULL)
          *exactComplete = true;
        if (upperSoundOut != NULL)
          *upperSoundOut = true;
        if (tt != NULL)
        {
          if (ttStats != NULL)
            ttStats->stores++;
          tt->Store(hash, usefulWorlds.bits, leafFront, 0U, TT_BOUND_EXACT);
        }
        return leafFront;
      }

      BridgeMove moves[52];
      std::uint64_t moveWorldBits[52];
      const unsigned moveCount = GenerateFastBridgeMoves(
        fast, context.bridgeSearch.collapseEquivalentMoves, moves, moveWorldBits);
      if (moveCount == 0U)
      {
        NoteNoMoveLeafCut();
        const ParetoFront leafFront = MakeFastBridgeDDSLeafFront(fast, context);
        if (exactComplete != NULL)
          *exactComplete = true;
        if (upperSoundOut != NULL)
          *upperSoundOut = true;
        if (tt != NULL)
        {
          if (ttStats != NULL)
            ttStats->stores++;
          tt->Store(hash, usefulWorlds.bits, leafFront,
            kTTExactTerminalDepth, TT_BOUND_EXACT);
        }
        return leafFront;
      }

      OrderFastBridgeMoves(fast, usefulWorlds, ply, tables,
        (hasTTBestMove ? &ttBestMove : nullptr), context,
        moveCount, moves, moveWorldBits);

      ParetoFront front(fast.possibleWorlds.count);
      ParetoFront winningChildFront(fast.possibleWorlds.count);
      bool complete = true;
      bool upperSound = true;
      bool cutByWin = false;
      bool winningChildExact = false;
      bool cutByAlpha = false;
      BridgeMove selectedBestMove = moves[0];
      double selectedBestScore = (maximizingNode ? -1.0e30 : 1.0e30);
      const bool savedHasUseful = context.bridgeSearch.hasUsefulWorlds;
      const WorldMask savedUseful = context.bridgeSearch.usefulWorlds;

      if (maximizingNode)
      {
        const bool pushedUpper = context.bridgeSearch.enableAncestorCuts;
        if (pushedUpper)
          context.bridgeSearch.upperMaxFronts.push_back(&front);

        FastBridgeState childState;
        for (unsigned i = 0U; i < moveCount; i++)
        {
          const bool trickDone = PlayFastBridgeMove(fast, moves[i], childState);
          const int nextDepth = tricksRemaining - (trickDone ? 1 : 0);
          context.bridgeSearch.hasUsefulWorlds = true;
          context.bridgeSearch.usefulWorlds =
            usefulWorlds.Intersection(childState.possibleWorlds);
          bool childComplete = false;
          bool childUpperSound = false;
          const ParetoFront childFront = SearchFastBridgeStateWithTTExactImpl(
            childState, nextDepth, ply + 1U, tables, context, tt, ttStats,
            &childComplete, &childUpperSound);
          const double childMu = childFront.Mu();
          if (childMu > selectedBestScore)
          {
            selectedBestScore = childMu;
            selectedBestMove = moves[i];
          }
          front = ParetoFront::MaxMerge(front, childFront);
          complete = complete && childComplete;
          upperSound = upperSound && childUpperSound;
          if (context.bridgeSearch.enableAncestorCuts &&
              i + 1U < moveCount &&
              childFront.WinsAll(usefulWorlds))
          {
            NoteCutOnWinCut();
            tables.RecordCutoff(ply, fast.playerToMove, moves[i], tricksRemaining);
            selectedBestMove = moves[i];
            cutByWin = true;
            winningChildExact = childComplete;
            if (childComplete)
              winningChildFront = childFront;
            complete = false;
            upperSound = false;
            break;
          }
        }

        if (pushedUpper)
          context.bridgeSearch.upperMaxFronts.pop_back();
      }
      else
      {
        bool initialized = false;
        WorldMask currentUseful = usefulWorlds;
        FastBridgeState childState;
        for (unsigned i = 0U; i < moveCount; i++)
        {
          const bool trickDone = PlayFastBridgeMove(fast, moves[i], childState);
          const int nextDepth = tricksRemaining - (trickDone ? 1 : 0);
          context.bridgeSearch.hasUsefulWorlds = true;
          context.bridgeSearch.usefulWorlds =
            currentUseful.Intersection(childState.possibleWorlds);
          bool childComplete = false;
          bool childUpperSound = false;
          const ParetoFront childFront = SearchFastBridgeStateWithTTExactImpl(
            childState, nextDepth, ply + 1U, tables, context, tt, ttStats,
            &childComplete, &childUpperSound);
          const double childMu = childFront.Mu();
          if (childMu < selectedBestScore)
          {
            selectedBestScore = childMu;
            selectedBestMove = moves[i];
          }
          complete = complete && childComplete;
          upperSound = upperSound && childUpperSound;
          if (! initialized)
          {
            front = childFront;
            initialized = true;
          }
          else
          {
            front = ParetoFront::MinProduct(front, childFront);
          }

          currentUseful = currentUseful.Intersection(front.UsefulWorlds());
          if (ShouldFastBridgeAlphaCut(fast, currentUseful, front, context))
          {
            tables.RecordCutoff(ply, fast.playerToMove, moves[i], tricksRemaining);
            selectedBestMove = moves[i];
            cutByAlpha = true;
            complete = false;
            break;
          }
        }
      }

      context.bridgeSearch.hasUsefulWorlds = savedHasUseful;
      context.bridgeSearch.usefulWorlds = savedUseful;

      if (tt != NULL)
      {
        if (complete)
        {
          if (ttStats != NULL)
            ttStats->stores++;
          tt->StoreWithMove(hash, usefulWorlds.bits, &front, ttDepth,
            TT_BOUND_EXACT, &selectedBestMove);
        }
        else if (maximizingNode && cutByWin && winningChildExact)
        {
          if (ttStats != NULL)
            ttStats->stores++;
          tt->StoreWithMove(hash, usefulWorlds.bits, &winningChildFront, ttDepth,
            TT_BOUND_LOWER, &selectedBestMove);
        }
        else if (! maximizingNode && cutByAlpha && upperSound)
        {
          bool fullValidMask = ! front.vectors.empty();
          for (size_t vi = 0U; vi < front.vectors.size(); vi++)
          {
            if (! (front.vectors[vi].valid == fast.possibleWorlds))
            {
              fullValidMask = false;
              break;
            }
          }
          if (fullValidMask)
          {
            if (ttStats != NULL)
              ttStats->stores++;
            tt->StoreWithMove(hash, usefulWorlds.bits, &front, ttDepth,
              TT_BOUND_UPPER, &selectedBestMove);
          }
          else
          {
            tt->StoreWithMove(hash, usefulWorlds.bits, nullptr, ttDepth,
              TT_BOUND_MOVE_ONLY, &selectedBestMove);
          }
        }
        else
        {
          tt->StoreWithMove(hash, usefulWorlds.bits, nullptr, ttDepth,
            TT_BOUND_MOVE_ONLY, &selectedBestMove);
        }
      }

      if (exactComplete != NULL)
        *exactComplete = complete;
      if (upperSoundOut != NULL)
        *upperSoundOut = upperSound;
      return front;
    }

    ParetoFront SearchFastBridgeStateWithTTExact(
      const FastBridgeState& fast,
      const int tricksRemaining,
      SearchExecutionContext& context,
      BridgeTranspositionTable * tt,
      BridgeTTStats * ttStats,
      bool * exactComplete)
    {
      FastSearchTables tables;
      bool upperSound = false;
      return SearchFastBridgeStateWithTTExactImpl(
        fast, tricksRemaining, 0U, tables, context, tt, ttStats,
        exactComplete, &upperSound);
    }
  }

  int RemainingTricksInWorld(
    const BridgeState& state,
    const ParsedWorld& world)
  {
    return static_cast<int>(
      (WorldCardCount(world) + static_cast<unsigned>(state.currentTrick.size())) / 4U);
  }

  bool BridgeMoveLess(
    const BridgeMove& left,
    const BridgeMove& right)
  {
    if (left.suit != right.suit)
      return left.suit < right.suit;
    return RankOrder(left.rank) < RankOrder(right.rank);
  }

  int SeatSide(const int seat)
  {
    return seat % 2;
  }

  unsigned WinningCardIndex(
    const vector<BridgeMove>& trick,
    const int leadSuit,
    const int trumpSuit)
  {
    if (trick.empty())
      throw runtime_error("WinningCardIndex requires a non-empty trick");

    unsigned best = 0U;
    for (unsigned i = 1U; i < trick.size(); i++)
    {
      const bool bestTrump = (trumpSuit >= 0 && trick[best].suit == trumpSuit);
      const bool candTrump = (trumpSuit >= 0 && trick[i].suit == trumpSuit);

      if (candTrump && ! bestTrump)
      {
        best = i;
        continue;
      }
      if (bestTrump && ! candTrump)
        continue;

      const int winningSuit = (bestTrump || candTrump ? trumpSuit : leadSuit);
      if (trick[i].suit == winningSuit && trick[best].suit != winningSuit)
      {
        best = i;
        continue;
      }
      if (trick[i].suit == trick[best].suit &&
          RankOrder(trick[i].rank) > RankOrder(trick[best].rank))
      {
        best = i;
      }
    }
    return best;
  }

  int TrickWinner(
    const BridgeState& state)
  {
    if (state.currentTrick.size() != 4 ||
        state.currentTrickPlayers.size() != 4)
    {
      throw runtime_error("TrickWinner requires a complete 4-card trick");
    }

    const unsigned best = WinningCardIndex(state.currentTrick, state.leadSuit,
      state.trumpSuit);
    return state.currentTrickPlayers[best];
  }

  bool WorldHasLegalSuit(
    const ParsedWorld& world,
    const int player,
    const int leadSuit)
  {
    return leadSuit >= 0 && WorldSuitLength(world, player, leadSuit) > 0;
  }

  vector<BridgeMove> LegalMovesInWorld(
    const ParsedWorld& world,
    const int player,
    const int leadSuit)
  {
    vector<BridgeMove> moves;

    if (WorldHasLegalSuit(world, player, leadSuit))
    {
      const string& cards = world.suits[player][leadSuit];
      for (unsigned i = 0; i < cards.size(); i++)
        moves.push_back(BridgeMove(leadSuit, cards[i]));
      return moves;
    }

    for (int suit = 0; suit < 4; suit++)
    {
      const string& cards = world.suits[player][suit];
      for (unsigned i = 0; i < cards.size(); i++)
        moves.push_back(BridgeMove(suit, cards[i]));
    }
    return moves;
  }

  bool ContainsMove(
    const vector<BridgeMove>& moves,
    const BridgeMove& move)
  {
    for (unsigned i = 0; i < moves.size(); i++)
    {
      if (moves[i] == move)
        return true;
    }
    return false;
  }

  bool WorldCanPlayMove(
    const ParsedWorld& world,
    const int player,
    const int leadSuit,
    const BridgeMove& move)
  {
    return ContainsMove(LegalMovesInWorld(world, player, leadSuit), move);
  }

  void RemoveCardFromWorld(
    ParsedWorld& world,
    const int player,
    const BridgeMove& move)
  {
    string& cards = world.suits[player][move.suit];
    const size_t pos = cards.find(move.rank);
    if (pos == string::npos)
      throw runtime_error("Tried to remove a card not held in world");
    cards.erase(pos, 1);
  }

  vector<BridgeMove> GenerateBridgeMoves(const BridgeState& state)
  {
    vector<BridgeMove> moves;
    moves.reserve(min(static_cast<size_t>(52U),
      state.worlds.size() * static_cast<size_t>(13U)));
    for (unsigned i = 0; i < state.worlds.size(); i++)
    {
      if (! state.possibleWorlds.Has(i))
        continue;

      const vector<BridgeMove> localMoves = LegalMovesInWorld(
        state.worlds[i],
        state.playerToMove,
        state.leadSuit);
      for (unsigned j = 0; j < localMoves.size(); j++)
      {
        if (! ContainsMove(moves, localMoves[j]))
          moves.push_back(localMoves[j]);
      }
    }

    sort(moves.begin(), moves.end(), BridgeMoveLess);
    return moves;
  }

  BridgeState PlayBridgeMove(
    const BridgeState& state,
    const BridgeMove& move)
  {
    BridgeState next(state);
    next.possibleWorlds = WorldMask::None(state.possibleWorlds.count);

    for (unsigned i = 0; i < state.worlds.size(); i++)
    {
      if (! state.possibleWorlds.Has(i))
        continue;

      if (! WorldCanPlayMove(state.worlds[i], state.playerToMove,
            state.leadSuit, move))
        continue;

      next.possibleWorlds.bits |= (1ULL << i);
      RemoveCardFromWorld(next.worlds[i], state.playerToMove, move);
    }

    if (state.currentTrick.empty())
      next.trickLeader = state.playerToMove;

    next.currentTrick.push_back(move);
    next.currentTrickPlayers.push_back(state.playerToMove);
    if (state.leadSuit < 0)
      next.leadSuit = move.suit;

    if (next.currentTrick.size() == 4)
    {
      const int winner = TrickWinner(next);
      if (SeatSide(winner) == next.maxSide)
        next.maxTricksWon++;
      next.currentTrick.clear();
      next.currentTrickPlayers.clear();
      next.leadSuit = -1;
      next.playerToMove = winner;
      next.trickLeader = winner;
    }
    else
      next.playerToMove = (state.playerToMove + 1) % 4;

    return next;
  }

  vector<BridgeChild> ExpandBridgeChildren(const BridgeState& state)
  {
    vector<BridgeChild> children;
    const vector<BridgeMove> moves = GenerateBridgeMoves(state);
    children.reserve(moves.size());
    for (unsigned i = 0; i < moves.size(); i++)
    {
      BridgeChild child;
      child.move = moves[i];
      child.state = PlayBridgeMove(state, moves[i]);
      children.push_back(child);
    }
    return children;
  }

  vector<BridgeMove> GenerateEquivalentCollapsedBridgeMoves(
    const BridgeState& state)
  {
    const FastBridgeState fast = MakeFastBridgeState(state);
    BridgeMove moves[52];
    std::uint64_t moveWorldBits[52];
    const unsigned count = GenerateFastBridgeMoves(
      fast, true, moves, moveWorldBits);
    return vector<BridgeMove>(moves, moves + count);
  }

  ParetoFront MakeBridgeTerminalFront(const BridgeState& state)
  {
    NoteTerminalFront();
    ParetoFront front(state.possibleWorlds.count);
    if (state.objective == ALPHA_MU_OBJECTIVE_CONTRACT_TARGET)
    {
      const std::uint64_t winBits =
        (state.maxTricksWon >= state.contractTargetTricks ?
          state.possibleWorlds.bits : 0ULL);
      front.Insert(OutcomeVector::MakeBinary(
        state.possibleWorlds.count, state.possibleWorlds.bits, winBits));
      return front;
    }
    OutcomeVector vec(state.possibleWorlds.count);
    vec.valid = state.possibleWorlds;
    for (unsigned i = 0; i < vec.values.size(); i++)
    {
      if (vec.valid.Has(i))
        vec.values[i] = state.maxTricksWon;
    }
    front.Insert(vec);
    return front;
  }

  ParetoFront MakeBridgeDDSLeafFront(
    const BridgeState& state,
    const SearchExecutionContext& context)
  {
#ifndef NDEBUG
    DebugCheckBridgeStateMaskConsistency(state,
      "MakeBridgeDDSLeafFront");
    DebugCheckBridgeStateTrickConsistency(state,
      "MakeBridgeDDSLeafFront");
    for (unsigned i = 0; i < state.worlds.size(); i++)
    {
      if (state.possibleWorlds.Has(i))
        DebugCheckDDSLeafWorld(state, state.worlds[i], i);
    }
#endif
    const FastBridgeState fast = MakeFastBridgeState(state);
    const ParetoFront front = MakeFastBridgeDDSLeafFront(fast, context);
#ifndef NDEBUG
    DebugCheckFrontForBridgeState(front, state,
      "MakeBridgeDDSLeafFront");
#endif
    return front;
  }

  ParetoFront MakeBridgeDDSLeafFront(const BridgeState& state)
  {
    return MakeBridgeDDSLeafFront(state, SearchExecutionContext());
  }

  int BridgeDepthCost(
    const BridgeState& state,
    const BridgeState& child)
  {
    return (state.currentTrick.size() == 3 && child.currentTrick.empty() ? 1 : 0);
  }

  static ParetoFront SearchBridgeStateInternalExact(
    const BridgeState& state,
    const int tricksRemaining,
    const SearchExecutionContext& context,
    bool * exactComplete)
  {
#ifndef NDEBUG
    DebugCheckBridgeStateMaskConsistency(state,
      "SearchBridgeStateInternalExact");
    DebugCheckBridgeStateTrickConsistency(state,
      "SearchBridgeStateInternalExact");
    DebugCheckBridgeSearchContext(state, context,
      "SearchBridgeStateInternalExact");
    for (unsigned i = 0; i < state.worlds.size(); i++)
    {
      if (state.possibleWorlds.Has(i))
        DebugCheckDDSLeafWorld(state, state.worlds[i], i);
    }
#endif
    const FastBridgeState fast = MakeFastBridgeState(state);
    SearchExecutionContext mutableContext(context);
    mutableContext.bridgeSearch.upperMaxFronts.reserve(16U);
    const ParetoFront front = SearchFastBridgeStateExact(
      fast, tricksRemaining, mutableContext, exactComplete);
#ifndef NDEBUG
    DebugCheckFrontForBridgeState(front, state,
      "SearchBridgeStateInternalExact result");
#endif
    return front;
  }

  ParetoFront SearchBridgeStateInternal(
    const BridgeState& state,
    const int tricksRemaining,
    const SearchExecutionContext& context)
  {
    bool exactComplete = false;
    return SearchBridgeStateInternalExact(state, tricksRemaining, context,
      &exactComplete);
  }

  ParetoFront SearchBridgeStateInternal(
    const BridgeState& state,
    const int tricksRemaining)
  {
    return SearchBridgeStateInternal(state, tricksRemaining,
      SearchExecutionContext());
  }

  ParetoFront SearchBridgeState(
    const BridgeState& state,
    const int tricksRemaining,
    const SearchExecutionContext& context)
  {
    return SearchBridgeStateInternal(state, tricksRemaining, context);
  }

  ParetoFront SearchBridgeState(
    const BridgeState& state,
    const int tricksRemaining)
  {
    return SearchBridgeStateInternal(state, tricksRemaining,
      SearchExecutionContext());
  }

  static ParetoFront SearchBridgeStateWithTTExact(
    const BridgeState& state,
    const int tricksRemaining,
    const SearchExecutionContext& context,
    BridgeTranspositionTable* tt,
    BridgeTTStats* ttStats,
    bool * exactComplete)
  {
#ifndef NDEBUG
    DebugCheckBridgeStateMaskConsistency(state,
      "SearchBridgeStateWithTTExact");
    DebugCheckBridgeStateTrickConsistency(state,
      "SearchBridgeStateWithTTExact");
    DebugCheckBridgeSearchContext(state, context,
      "SearchBridgeStateWithTTExact");
    for (unsigned i = 0; i < state.worlds.size(); i++)
    {
      if (state.possibleWorlds.Has(i))
        DebugCheckDDSLeafWorld(state, state.worlds[i], i);
    }
#endif
    const FastBridgeState fast = MakeFastBridgeState(state);
    SearchExecutionContext mutableContext(context);
    mutableContext.bridgeSearch.upperMaxFronts.reserve(16U);
    const ParetoFront front = SearchFastBridgeStateWithTTExact(
      fast, tricksRemaining, mutableContext, tt, ttStats, exactComplete);
#ifndef NDEBUG
    DebugCheckFrontForBridgeState(front, state,
      "SearchBridgeStateWithTTExact result");
#endif
    return front;
  }

  ParetoFront SearchBridgeStateWithTT(
    const BridgeState& state,
    const int tricksRemaining,
    const SearchExecutionContext& context,
    BridgeTranspositionTable* tt,
    BridgeTTStats* ttStats)
  {
    bool exactComplete = false;
    return SearchBridgeStateWithTTExact(state, tricksRemaining, context, tt,
      ttStats, &exactComplete);
  }

  BridgeRootReport AnalyzeBridgeRoot(
    const BridgeState& state,
    const int tricksRemaining,
    const SearchExecutionContext& context)
  {
    BridgeRootReport report(state.possibleWorlds.count);
    if (state.possibleWorlds.Empty())
      return report;

    const vector<BridgeChild> children = ExpandBridgeChildren(state);
    std::unique_ptr<BridgeDDSLeafCache> ownedLeafCache;
    if (context.ddsLeafCache == nullptr)
      ownedLeafCache.reset(new BridgeDDSLeafCache(1U << 14));
    const int liveMaxLeafWorkers = (context.leafWorkers > 1 ?
      static_cast<int>(DetectAlphaMuLeafWorkerCount(context.ddsThreadId)) : 1);

    for (unsigned i = 0; i < children.size(); i++)
    {
      BridgeRootChildReport childReport(state.possibleWorlds.count);
      childReport.move = children[i].move;
      const int nextDepth = tricksRemaining - BridgeDepthCost(state,
        children[i].state);
      BenchmarkBoardProgressContext childProgress;
      childProgress.totalStart = chrono::steady_clock::now();
      childProgress.boardStart = childProgress.totalStart;
      childProgress.reportIntervalSeconds = 1.0e30;
      childProgress.nextReportSeconds = 1.0e30;
      SearchExecutionContext childContext(context);
      childContext.benchmarkProgress = &childProgress;
      childContext.leafWorkers = min(max(1, childContext.leafWorkers),
        liveMaxLeafWorkers);
      if (childContext.ddsLeafCache == nullptr)
        childContext.ddsLeafCache = ownedLeafCache.get();
      childReport.front = SearchBridgeState(children[i].state, nextDepth,
        childContext);
#ifndef NDEBUG
      DebugCheckFrontForBridgeState(childReport.front, children[i].state,
        "AnalyzeBridgeRoot child front");
#endif
      childReport.validWorlds = childReport.front.ValidWorlds();
      childReport.usefulWorlds = childReport.front.UsefulWorlds();
      childReport.mu = childReport.front.Mu();
      childReport.searchNodes = static_cast<unsigned>(childProgress.recursiveCalls);
      childReport.ddsLeafCalls = static_cast<unsigned>(childProgress.ddsLeafCalls);
      childReport.ddsLeafSeconds = childProgress.ddsLeafSeconds;
      report.searchNodes += childReport.searchNodes;
      report.ddsLeafCalls += childReport.ddsLeafCalls;
      report.ddsLeafSeconds += childReport.ddsLeafSeconds;
      report.children.push_back(childReport);
      report.rootFront = ParetoFront::MaxMerge(report.rootFront,
        childReport.front);
    }

    report.validWorlds = report.rootFront.ValidWorlds();
    report.usefulWorlds = report.rootFront.UsefulWorlds();

    return report;
  }

  BridgeRootReport AnalyzeBridgeRoot(
    const BridgeState& state,
    const int tricksRemaining)
  {
    return AnalyzeBridgeRoot(state, tricksRemaining, SearchExecutionContext());
  }

  BridgeRootReport AnalyzeBridgeRootWithTT(
    const BridgeState& state,
    const int tricksRemaining,
    const SearchExecutionContext& context,
    BridgeTranspositionTable* tt,
    BridgeTTStats* ttStats,
    const BridgeRootReport* previousReport)
  {
    BridgeRootReport report(state.possibleWorlds.count);
    if (state.possibleWorlds.Empty())
      return report;

    vector<BridgeChild> children = ExpandBridgeChildren(state);
    if (children.empty())
      return report;

    if (previousReport != NULL && ! previousReport->children.empty())
    {
      map<string, double> moveMu;
      for (unsigned i = 0; i < previousReport->children.size(); i++)
      {
        const BridgeMove& m = previousReport->children[i].move;
        const string key = SuitName(m.suit) + string(1, m.rank);
        moveMu[key] = previousReport->children[i].front.Mu();
      }

      for (unsigned i = 0; i < children.size(); i++)
      {
        for (unsigned j = i + 1; j < children.size(); j++)
        {
          const string ki = SuitName(children[i].move.suit) +
            string(1, children[i].move.rank);
          const string kj = SuitName(children[j].move.suit) +
            string(1, children[j].move.rank);
          const double mi = (moveMu.count(ki) ? moveMu[ki] : -1.0);
          const double mj = (moveMu.count(kj) ? moveMu[kj] : -1.0);
          if (mj > mi)
            swap(children[i], children[j]);
        }
      }
    }

    const double previousRootMu = (previousReport == NULL ? -1.0 :
      previousReport->rootFront.Mu());
    std::unique_ptr<BridgeDDSLeafCache> ownedLeafCache;
    if (context.ddsLeafCache == nullptr)
      ownedLeafCache.reset(new BridgeDDSLeafCache(1U << 14));
    const int liveMaxLeafWorkers = (context.leafWorkers > 1 ?
      static_cast<int>(DetectAlphaMuLeafWorkerCount(context.ddsThreadId)) : 1);

    for (unsigned i = 0; i < children.size(); i++)
    {
      BridgeRootChildReport childReport(state.possibleWorlds.count);
      childReport.move = children[i].move;
      const int nextDepth = tricksRemaining - BridgeDepthCost(state,
        children[i].state);
      BenchmarkBoardProgressContext childProgress;
      childProgress.totalStart = chrono::steady_clock::now();
      childProgress.boardStart = childProgress.totalStart;
      childProgress.reportIntervalSeconds = 1.0e30;
      childProgress.nextReportSeconds = 1.0e30;
      SearchExecutionContext childContext(context);
      childContext.benchmarkProgress = &childProgress;
      childContext.leafWorkers = min(max(1, childContext.leafWorkers),
        liveMaxLeafWorkers);
      if (childContext.ddsLeafCache == nullptr)
        childContext.ddsLeafCache = ownedLeafCache.get();
      childReport.front = SearchBridgeStateWithTT(
        children[i].state, nextDepth, childContext, tt, ttStats);
#ifndef NDEBUG
      DebugCheckFrontForBridgeState(childReport.front, children[i].state,
        "AnalyzeBridgeRootWithTT child front");
#endif
      childReport.validWorlds = childReport.front.ValidWorlds();
      childReport.usefulWorlds = childReport.front.UsefulWorlds();
      childReport.mu = childReport.front.Mu();
      childReport.searchNodes = static_cast<unsigned>(childProgress.recursiveCalls);
      childReport.ddsLeafCalls = static_cast<unsigned>(childProgress.ddsLeafCalls);
      childReport.ddsLeafSeconds = childProgress.ddsLeafSeconds;
      report.searchNodes += childReport.searchNodes;
      report.ddsLeafCalls += childReport.ddsLeafCalls;
      report.ddsLeafSeconds += childReport.ddsLeafSeconds;
      report.children.push_back(childReport);
      report.rootFront = ParetoFront::MaxMerge(report.rootFront,
        childReport.front);
      if (context.bridgeSearch.enableAncestorCuts && previousRootMu >= 0.0 &&
          fabs(report.rootFront.Mu() - previousRootMu) < 1e-9)
      {
        NoteRootCut();
        break;
      }
    }

    report.validWorlds = report.rootFront.ValidWorlds();
    report.usefulWorlds = report.rootFront.UsefulWorlds();

    return report;
  }

  int BestScore(const futureTricks& fut)
  {
    if (fut.cards <= 0)
      return 0;

    int best = fut.score[0];
    for (int i = 1; i < fut.cards; i++)
      best = max(best, fut.score[i]);
    return best;
  }

  void CheckDDS(const int ret, const string& tag)
  {
    if (ret == RETURN_NO_FAULT)
      return;

    char line[80];
    ErrorMessage(ret, line);
    ostringstream oss;
    oss << tag << " failed: " << line;
    Fail(oss.str());
  }

  int ExactBridgeDDSScoreForWorld(
    const BridgeState& state,
    const unsigned worldIndex,
    const SearchExecutionContext& context)
  {
    if (context.benchmarkProgress != NULL)
      context.benchmarkProgress->ddsLeafCalls++;

    const ParsedWorld& world = state.worlds[worldIndex];
    const deal dl = MakeDDSDeal(state, world);
    int best = 0;

    if (context.ddsLeafCache != nullptr)
    {
      const DDSDealCacheKey key = MakeDDSDealCacheKey(dl);
      const std::uint64_t keyHash = HashDDSDealCacheKey(key);
      if (! context.ddsLeafCache->Lookup(key, keyHash, best))
      {
        futureTricks fut;
        memset(&fut, 0, sizeof(fut));
        chrono::steady_clock::time_point ddsStart;
        if (context.benchmarkProgress != NULL)
          ddsStart = chrono::steady_clock::now();
        const int ret = SolveBoard(dl, -1, 1, 1, &fut, context.ddsThreadId);
        if (context.benchmarkProgress != NULL)
        {
          context.benchmarkProgress->ddsLeafSeconds += chrono::duration<double>(
            chrono::steady_clock::now() - ddsStart).count();
        }
        if (ret != RETURN_NO_FAULT)
          CheckDDS(ret, "SolveBoard exact bridge DDS score");
        best = BestScore(fut);
        context.ddsLeafCache->Store(key, keyHash, best);
      }
    }
    else
    {
      futureTricks fut;
      memset(&fut, 0, sizeof(fut));
      chrono::steady_clock::time_point ddsStart;
      if (context.benchmarkProgress != NULL)
        ddsStart = chrono::steady_clock::now();
      const int ret = SolveBoard(dl, -1, 1, 1, &fut, context.ddsThreadId);
      if (context.benchmarkProgress != NULL)
      {
        context.benchmarkProgress->ddsLeafSeconds += chrono::duration<double>(
          chrono::steady_clock::now() - ddsStart).count();
      }
      if (ret != RETURN_NO_FAULT)
        CheckDDS(ret, "SolveBoard exact bridge DDS score");
      best = BestScore(fut);
    }

    const int tricksRemaining = RemainingTricksInWorld(state, world);
    const int maxAdditional =
      (SeatSide(state.playerToMove) == state.maxSide ?
        best : tricksRemaining - best);
    return state.maxTricksWon + maxAdditional;
  }

  int ExactBridgeDDSScoreForWorld(
    const BridgeState& state,
    const unsigned worldIndex)
  {
    return ExactBridgeDDSScoreForWorld(state, worldIndex,
      SearchExecutionContext());
  }

  BridgeState MakeBridgeStateFromDDSDeal(
    const dealPBN& deal)
  {
    BridgeState state;
    state.worlds.push_back(ParsePBNWorld(deal.remainCards));
    state.possibleWorlds = WorldMask(1, 0x1ULL);
    state.trumpSuit = (deal.trump == 4 ? -1 : deal.trump);
    state.trickLeader = deal.first;

    for (int i = 0; i < 3; i++)
    {
      if (deal.currentTrickRank[i] == 0)
        break;

      state.currentTrick.push_back(BridgeMove(
        deal.currentTrickSuit[i],
        RankFromDDSValue(deal.currentTrickRank[i])));
      state.currentTrickPlayers.push_back((deal.first + i) % 4);
    }

    state.leadSuit = (state.currentTrick.empty() ? -1 :
      state.currentTrick[0].suit);
    state.playerToMove =
      (deal.first + static_cast<int>(state.currentTrick.size())) % 4;
    state.maxSide = SeatSide(state.playerToMove);
    state.maxTricksWon = 0;
    return state;
  }

  int SuitFromPlayChar(const char c)
  {
    switch (c)
    {
      case 'S': return SUIT_SPADES;
      case 'H': return SUIT_HEARTS;
      case 'D': return SUIT_DIAMONDS;
      case 'C': return SUIT_CLUBS;
      default:
        throw runtime_error("Unknown suit character in play string");
    }
  }

  vector<PlayHistoryEvent> ParsePBNPlayHistory(
    const playTracePBN& play,
    const int openingLeader,
    const int trumpSuit)
  {
    vector<PlayHistoryEvent> events;
    const string cards(play.cards);
    if (cards.empty() || play.number <= 0)
      return events;

    const unsigned requiredLength = static_cast<unsigned>(play.number) * 2U;
    if (cards.size() < requiredLength)
    {
      throw runtime_error(
        "play string too short for declared play.number ("
        + to_string(cards.size()) + " chars for "
        + to_string(play.number) + " cards, need "
        + to_string(requiredLength) + ")");
    }

    if (play.number > 52)
      throw runtime_error("play.number exceeds maximum of 52 cards");

    if (openingLeader < 0 || openingLeader > 3)
      throw runtime_error("opening leader must be a valid seat (0-3)");

    const string validRanks = "AKQJT98765432";

    int currentPlayer = openingLeader;
    int leadSuit = -1;
    unsigned cardsInTrick = 0;
    vector<BridgeMove> trickCards;
    vector<int> trickPlayers;

    for (int i = 0; i < play.number; i++)
    {
      const unsigned pos = static_cast<unsigned>(i) * 2U;

      const char suitChar = cards[pos];
      if (suitChar != 'S' && suitChar != 'H' &&
          suitChar != 'D' && suitChar != 'C')
      {
        throw runtime_error(
          "invalid suit character '" + string(1, suitChar)
          + "' at position " + to_string(pos) + " in play string");
      }

      const int suit = SuitFromPlayChar(suitChar);
      const char rank = cards[pos + 1];

      if (validRanks.find(rank) == string::npos)
      {
        throw runtime_error(
          "invalid rank character '" + string(1, rank)
          + "' at position " + to_string(pos + 1) + " in play string");
      }

      if (cardsInTrick == 0)
        leadSuit = suit;

      events.push_back(PlayHistoryEvent(currentPlayer, leadSuit,
        BridgeMove(suit, rank)));

      trickCards.push_back(BridgeMove(suit, rank));
      trickPlayers.push_back(currentPlayer);
      cardsInTrick++;

      if (cardsInTrick == 4)
      {
        const unsigned winIdx = WinningCardIndex(trickCards, leadSuit, trumpSuit);
        currentPlayer = trickPlayers[winIdx];
        trickCards.clear();
        trickPlayers.clear();
        cardsInTrick = 0;
        leadSuit = -1;
      }
      else
      {
        currentPlayer = (currentPlayer + 1) % 4;
      }
    }
    return events;
  }

  static vector<unsigned> SelectDeterministicWorldIndices(
    const vector<ParsedWorld>& worlds,
    const vector<unsigned>& candidates,
    const unsigned limit,
    const unsigned samplingSeed)
  {
    if (limit == 0 || candidates.size() <= limit)
      return candidates;

    vector<unsigned> ordered(candidates);
    sort(ordered.begin(), ordered.end(),
      [&](const unsigned left, const unsigned right)
      {
        if (! ParsedWorldEqual(worlds[left], worlds[right]))
          return ParsedWorldLess(worlds[left], worlds[right]);
        return left < right;
      });

    vector<unsigned> selected;
    const unsigned offset = samplingSeed % static_cast<unsigned>(ordered.size());
    for (unsigned i = 0; i < limit; i++)
      selected.push_back(ordered[(offset + i) % ordered.size()]);

    sort(selected.begin(), selected.end());
    return selected;
  }

  /**
   * Turn an information state into the compacted bridge-search state.
   *
   * Constructor-local pruning happens first, then the shared staged pipeline is
   * run over the raw candidate worlds, and only the accepted worlds are carried
   * into the compacted `BridgeState`. The optional pipeline output lets the
   * decision runner report the exact same surviving worlds and stage counts that
   * were handed to search.
   */
  BridgeState MakeBridgeStateFromInformationState(
    const dealPBN& fullDeal,
    const int declarerSeat,
    const vector<PlayHistoryEvent>& playedCards,
    const BridgeInformationState& information,
    WorldGenerationStats* worldGenerationStats,
    DecisionWorldPipelineResult* decisionWorldPipeline)
  {
    const HistoryDerivedWorldSpec spec =
      BuildWorldSpecFromDeal(fullDeal, declarerSeat, playedCards);
    const HistoryDerivedConstructionResult constructed =
      ConstructCandidateWorldsFromHistory(spec, information);

    BridgeInformationState pipelineInformation(information);
    pipelineInformation.followSuitConstraints =
      CollectFollowSuitConstraints(information);
    pipelineInformation.deriveFollowSuitConstraints = false;
    pipelineInformation.playHistory.clear();
    pipelineInformation.currentTrickHistory.clear();
    const DecisionWorldPipelineResult pipeline =
      BuildDecisionWorldPipeline(constructed.worlds, pipelineInformation);
    if (worldGenerationStats != NULL)
      *worldGenerationStats = pipeline.stats;
    if (decisionWorldPipeline != NULL)
      *decisionWorldPipeline = pipeline;

    const vector<ParsedWorld>& worlds = pipeline.activeWorlds;

    const WorldMask possibleMask = WorldMask::All(
      static_cast<unsigned>(worlds.size()));

#ifndef NDEBUG
    DebugCheckWorldMaskCapacity(static_cast<unsigned>(worlds.size()),
      "MakeBridgeStateFromInformationState");
    Check(possibleMask.count == worlds.size(),
      "MakeBridgeStateFromInformationState should keep WorldMask count aligned with the compacted world vector");
    Check(possibleMask.PopCount() == worlds.size(),
      "MakeBridgeStateFromInformationState should leave every compacted world active initially");
#endif

    BridgeState state;
    state.worlds = worlds;
    state.possibleWorlds = possibleMask;

    const int trumpSuit = (fullDeal.trump == 4 ? -1 : fullDeal.trump);
    state.trumpSuit = trumpSuit;

    unsigned cardsInCurrentTrick = playedCards.size() % 4;
    if (cardsInCurrentTrick > 0)
    {
      unsigned trickStart = playedCards.size() - cardsInCurrentTrick;
      state.trickLeader = playedCards[trickStart].player;
      state.leadSuit = playedCards[trickStart].move.suit;
      for (unsigned i = trickStart; i < playedCards.size(); i++)
      {
        state.currentTrick.push_back(playedCards[i].move);
        state.currentTrickPlayers.push_back(playedCards[i].player);
      }
      state.playerToMove =
        (state.trickLeader + static_cast<int>(cardsInCurrentTrick)) % 4;
    }
    else if (! playedCards.empty())
    {
      unsigned lastTrickStart = playedCards.size() - 4;
      vector<BridgeMove> lastTrick;
      vector<int> lastPlayers;
      for (unsigned i = lastTrickStart; i < playedCards.size(); i++)
      {
        lastTrick.push_back(playedCards[i].move);
        lastPlayers.push_back(playedCards[i].player);
      }
      const unsigned winIdx = WinningCardIndex(lastTrick,
        playedCards[lastTrickStart].move.suit, trumpSuit);
      state.trickLeader = lastPlayers[winIdx];
      state.playerToMove = state.trickLeader;
      state.leadSuit = -1;
    }
    else
    {
      state.trickLeader = fullDeal.first;
      state.playerToMove = fullDeal.first;
      state.leadSuit = -1;
    }

    state.maxSide = SeatSide(state.playerToMove);
    state.maxTricksWon = 0;
#ifndef NDEBUG
    DebugCheckBridgeStateMaskConsistency(state,
      "MakeBridgeStateFromInformationState");
#endif
    return state;
  }

  BridgeState MakeBridgeStateFromPartialInformation(
    const dealPBN& fullDeal,
    const int declarerSeat,
    const vector<PlayHistoryEvent>& playedCards,
    const unsigned maxWorlds,
    const unsigned samplingSeed)
  {
    const BridgeInformationState info =
      BuildInformationStateFromPlay(fullDeal, declarerSeat, playedCards,
        maxWorlds, samplingSeed);
    return MakeBridgeStateFromInformationState(fullDeal, declarerSeat,
      playedCards, info);
  }
}

