/**
 * @file alpha_mu_decision.cpp
 * @brief Decision-point solver: world pipeline assembly, staged filtering,
 *        root solve dispatch, and decision-policy application.
 *
 * Copyright 2026 by David Jenkins.  All rights reserved.
 */

#include "alpha_mu_core.h"

#include <memory>
#include <mutex>
#include <thread>

#if defined(__APPLE__) && defined(DDS_THREADS_GCD)
#include <dispatch/dispatch.h>
#include <pthread.h>
#endif

namespace alpha_mu
{
  using namespace std;

  namespace
  {
    struct ReusableDecisionTTLease
    {
      std::unique_lock<std::mutex> lock;
      std::unique_ptr<BridgeTranspositionTable> fallbackTT;
      BridgeTranspositionTable * ptr;

      ReusableDecisionTTLease() :
        lock(),
        fallbackTT(),
        ptr(nullptr)
      {
        static std::mutex sPoolMutex;
        static std::unique_ptr<BridgeTranspositionTable> sPooledTT;
        static size_t sPooledCap = 0U;

        const size_t desiredCap = DefaultBridgeTTCapacity();
        std::unique_lock<std::mutex> tryGuard(sPoolMutex, std::try_to_lock);
        if (tryGuard.owns_lock())
        {
          if (! sPooledTT || sPooledCap != desiredCap)
          {
            sPooledTT.reset(new BridgeTranspositionTable(desiredCap));
            sPooledCap = sPooledTT->TotalCapacity();
            sPooledCap = desiredCap;
          }
          else
          {
            sPooledTT->Clear();
          }
          lock = std::move(tryGuard);
          ptr = sPooledTT.get();
        }
        else
        {
          fallbackTT.reset(new BridgeTranspositionTable(desiredCap));
          ptr = fallbackTT.get();
        }
      }
    };
    ParsedWorld BuildActualRemainingWorld(
      const dealPBN& deal,
      const vector<PlayHistoryEvent>& playedCards)
    {
      ParsedWorld world = ParsePBNWorld(deal.remainCards);
      for (unsigned i = 0; i < playedCards.size(); i++)
      {
        Check(WorldHasCard(world, playedCards[i].player, playedCards[i].move.suit,
              playedCards[i].move.rank),
          "actual decision-point world reconstruction should only remove cards held by their recorded owner");
        RemoveCardFromWorld(world, playedCards[i].player, playedCards[i].move);
      }
      return world;
    }

    BridgeState MakeSingleWorldDecisionState(
      const dealPBN& deal,
      const vector<PlayHistoryEvent>& playedCards)
    {
      BridgeState state;
      state.worlds.push_back(BuildActualRemainingWorld(deal, playedCards));
      state.possibleWorlds = WorldMask(1, 0x1ULL);
      state.trumpSuit = (deal.trump == 4 ? -1 : deal.trump);

      const unsigned cardsInCurrentTrick =
        static_cast<unsigned>(playedCards.size() % 4);
      if (cardsInCurrentTrick > 0)
      {
        const unsigned trickStart =
          static_cast<unsigned>(playedCards.size()) - cardsInCurrentTrick;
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
        const unsigned lastTrickStart =
          static_cast<unsigned>(playedCards.size()) - 4U;
        vector<BridgeMove> lastTrick;
        vector<int> lastPlayers;
        for (unsigned i = lastTrickStart; i < playedCards.size(); i++)
        {
          lastTrick.push_back(playedCards[i].move);
          lastPlayers.push_back(playedCards[i].player);
        }
        const unsigned winIdx = WinningCardIndex(lastTrick,
          playedCards[lastTrickStart].move.suit, state.trumpSuit);
        state.trickLeader = lastPlayers[winIdx];
        state.playerToMove = state.trickLeader;
        state.leadSuit = -1;
      }
      else
      {
        state.trickLeader = deal.first;
        state.playerToMove = deal.first;
        state.leadSuit = -1;
      }

      state.maxSide = SeatSide(state.playerToMove);
      state.maxTricksWon = 0;
      return state;
    }

    BridgeState MakeExactRecommendationState(const PBNBoardRecord& board)
    {
      BridgeState state = MakeBridgeStateFromDDSDeal(board.deal);
      state.maxSide = SeatSide(board.declarerSeat);

      for (unsigned i = 0; i < board.playHistory.size(); i++)
      {
        const PlayHistoryEvent& event = board.playHistory[i];
        Check(event.player == state.playerToMove,
          "PBN play history should advance the exact recommendation state with the recorded player-to-move order");
        Check(WorldCanPlayMove(state.worlds[0], state.playerToMove,
              state.leadSuit, event.move),
          "PBN play history should be legal in the parsed full-information deal");
        state = PlayBridgeMove(state, event.move);
      }
      return state;
    }

    bool BetterExactLineChoice(
      const BridgeState& state,
      const BridgeMove& candidateMove,
      const int candidateScore,
      const BridgeMove& incumbentMove,
      const int incumbentScore)
    {
      const bool maximizing = (SeatSide(state.playerToMove) == state.maxSide);
      if (maximizing)
      {
        return candidateScore > incumbentScore ||
          (candidateScore == incumbentScore &&
            BridgeMoveLess(candidateMove, incumbentMove));
      }
      return candidateScore < incumbentScore ||
        (candidateScore == incumbentScore &&
          BridgeMoveLess(candidateMove, incumbentMove));
    }

    const BridgeRootChildReport * FindRootChildReport(
      const BridgeRootReport& report,
      const BridgeMove& move)
    {
      for (unsigned i = 0; i < report.children.size(); i++)
      {
        if (report.children[i].move == move)
          return &report.children[i];
      }
      return NULL;
    }

    void PopulateDecisionWorldExplanation(
      AlphaMuSolveResult& result,
      DecisionWorldPipelineResult& pipeline)
    {
      result.worldExplanation = std::move(pipeline.explanation);
      result.activeWorldIndices = pipeline.activeWorldIndices;
      result.activeWorldSerializations.clear();
      result.activeWorldSerializations.reserve(pipeline.activeWorlds.size());
      for (unsigned i = 0; i < pipeline.activeWorlds.size(); i++)
      {
        result.activeWorldSerializations.push_back(
          SerializePBNWorld(pipeline.activeWorlds[i]));
      }

      const string survivedMsg(
        "survived into the compacted decision-point world set searched by alpha-mu");
      const string inactiveMsg(
        "not active in the compacted decision-point world set searched by alpha-mu");
      const size_t n = result.worldExplanation.worlds.size();
      const auto annotateSlice = [&](const size_t beginIdx, const size_t endIdx)
      {
        for (size_t idx = beginIdx; idx < endIdx; idx++)
        {
          WorldExplanation& world = result.worldExplanation.worlds[idx];
          world.accepted = binary_search(
            pipeline.activeWorldIndices.begin(),
            pipeline.activeWorldIndices.end(),
            world.worldIndex);
          AddWorldExplanationStep(world, "decision_world_set", world.accepted,
            (world.accepted ? survivedMsg : inactiveMsg));
        }
      };

      if (n >= 2048U)
      {
        const size_t workers = static_cast<size_t>(
          max(1U, ResolveAlphaMuWorkerBudget(0, 0)));
        if (workers > 1U)
        {
#if defined(__APPLE__) && defined(DDS_THREADS_GCD)
          dispatch_apply(workers,
            dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0),
            ^(size_t w)
          {
            (void) pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
            const size_t beginIdx = (w * n) / workers;
            const size_t endIdx = ((w + 1U) * n) / workers;
            annotateSlice(beginIdx, endIdx);
          });
          (void) pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#else
          vector<thread> pool;
          pool.reserve(workers);
          for (size_t w = 0U; w < workers; w++)
          {
            pool.emplace_back([&, w]()
            {
              const size_t beginIdx = (w * n) / workers;
              const size_t endIdx = ((w + 1U) * n) / workers;
              annotateSlice(beginIdx, endIdx);
            });
          }
          for (size_t w = 0U; w < pool.size(); w++)
            pool[w].join();
#endif
          return;
        }
      }

      annotateSlice(0U, n);
    }

    bool BetterMuChoice(
      const BridgeRootChildReport& candidate,
      const BridgeRootChildReport& incumbent)
    {
      const double candidateMu = candidate.front.Mu();
      const double incumbentMu = incumbent.front.Mu();
      return candidateMu > incumbentMu ||
        (candidateMu == incumbentMu &&
         BridgeMoveLess(candidate.move, incumbent.move));
    }
  }

  const char * AlphaMuDecisionPolicyName(const AlphaMuDecisionPolicy policy)
  {
    switch (policy)
    {
      case ALPHA_MU_DECISION_POLICY_MU:
        return "mu";
      case ALPHA_MU_DECISION_POLICY_WEIGHTED:
        return "weighted";
      default:
        return "unknown";
    }
  }

  vector<int> BuildActiveWorldPlausibilityWeights(
    const vector<unsigned>& activeWorldIndices,
    const WorldGenerationExplanation& explanation)
  {
    vector<int> weights(activeWorldIndices.size(), 0);
    for (unsigned i = 0; i < activeWorldIndices.size(); i++)
    {
      const unsigned rawWorldIndex = activeWorldIndices[i];
      Check(rawWorldIndex < explanation.worlds.size(),
        "active world indices should reference explanatory worlds when building plausibility weights");
      weights[i] = max(0, explanation.worlds[rawWorldIndex].plausibilityScore);
    }
    return weights;
  }

  double WeightedFrontScore(
    const ParetoFront& front,
    const vector<int>& worldWeights)
  {
    Check(front.worldCount == worldWeights.size(),
      "weighted root scoring expects one compacted plausibility weight per searched world");

    double totalWeight = 0.0;
    double weightedScore = 0.0;
    for (unsigned world = 0; world < front.worldCount; world++)
    {
      const double weight = static_cast<double>(max(0, worldWeights[world]));
      if (weight <= 0.0)
        continue;
      totalWeight += weight;
      weightedScore += weight * static_cast<double>(EvaluateLeafWorld(front, world));
    }

    if (totalWeight <= 0.0)
      return front.Mu();
    return weightedScore / totalWeight;
  }

  unsigned SelectRootChildIndex(
    const BridgeRootReport& report,
    const vector<int>& worldWeights,
    const AlphaMuDecisionPolicy requestedPolicy,
    AlphaMuDecisionPolicy& appliedPolicy,
    double* chosenWeightedScore)
  {
    Check(! report.children.empty(),
      "root-child selection requires at least one candidate move");

    appliedPolicy = requestedPolicy;
    bool havePositiveWeight = false;
    for (unsigned i = 0; i < worldWeights.size(); i++)
    {
      if (worldWeights[i] > 0)
      {
        havePositiveWeight = true;
        break;
      }
    }
    if (requestedPolicy == ALPHA_MU_DECISION_POLICY_WEIGHTED &&
        ! havePositiveWeight)
    {
      appliedPolicy = ALPHA_MU_DECISION_POLICY_MU;
    }

    bool haveChoice = false;
    unsigned bestChildIndex = 0;
    double bestWeightedScore = 0.0;
    double bestMu = 0.0;
    for (unsigned i = 0; i < report.children.size(); i++)
    {
      const BridgeRootChildReport& child = report.children[i];
      const double childMu = child.front.Mu();
      const double childWeightedScore = WeightedFrontScore(child.front,
        worldWeights);
      const bool candidateBetter =
        (! haveChoice ||
         (appliedPolicy == ALPHA_MU_DECISION_POLICY_WEIGHTED &&
          (childWeightedScore > bestWeightedScore ||
           (childWeightedScore == bestWeightedScore &&
            (childMu > bestMu ||
             (childMu == bestMu &&
              BridgeMoveLess(child.move,
                report.children[bestChildIndex].move)))))) ||
         (appliedPolicy == ALPHA_MU_DECISION_POLICY_MU &&
          BetterMuChoice(child, report.children[bestChildIndex])));
      if (candidateBetter)
      {
        haveChoice = true;
        bestChildIndex = i;
        bestWeightedScore = childWeightedScore;
        bestMu = childMu;
      }
    }

    if (chosenWeightedScore != NULL)
      *chosenWeightedScore = bestWeightedScore;
    return bestChildIndex;
  }

  AlphaMuSolveResult SolveAlphaMu(
    const dealPBN& deal,
    const int declarerSeat,
    const playTracePBN& play,
    const int depth,
    const unsigned maxWorlds,
    const double timeBudgetSeconds,
    const int prefixCards,
    const unsigned samplingSeed)
  {
    ValidateFullDealPBN(deal, "solve input deal");

    const int trumpSuit = (deal.trump == 4 ? -1 : deal.trump);
    AlphaMuDecisionPointRequest request;
    request.deal = deal;
    request.declarerSeat = declarerSeat;
    request.contractLevel = 0;
    request.playHistory = ParsePBNPlayHistory(play, deal.first, trumpSuit);
    request.depth = depth;
    request.maxWorlds = maxWorlds;
    request.timeBudgetSeconds = timeBudgetSeconds;
    request.prefixCards = prefixCards;
    request.samplingSeed = samplingSeed;
    return SolveAlphaMuDecisionPoint(request);
  }

  ExactPlayLineResult RecommendExactPlayLine(const PBNBoardRecord& board)
  {
    ValidateFullDealPBN(board.deal, "exact PBN recommendation deal");

    ExactPlayLineResult result;
    result.sourcePath = board.sourcePath;
    result.boardLabel = board.boardLabel;
    result.prefixPlayLength = static_cast<unsigned>(board.playHistory.size());
    result.declarerSeat = board.declarerSeat;
    result.leaderSeat = board.deal.first;
    result.contractLevel = board.contractLevel;
    result.contractTrumpSuit = (board.deal.trump == 4 ? -1 : board.deal.trump);
    result.targetTricks = board.contractLevel + 6;

    const chrono::steady_clock::time_point start = chrono::steady_clock::now();

    SetMaxThreads(0);
    BridgeState state = MakeExactRecommendationState(board);
    result.playerToMove = state.playerToMove;
    result.currentDeclarerTricks = state.maxTricksWon;

    SearchExecutionContext context;
    if (state.possibleWorlds.Has(0))
    {
      const bool terminal =
        (WorldCardCount(state.worlds[0]) == 0 && state.currentTrick.empty());
      result.projectedDeclarerTricks = (terminal ? state.maxTricksWon :
        ExactBridgeDDSScoreForWorld(state, 0, context));
      result.makesContract =
        (result.projectedDeclarerTricks >= result.targetTricks);
      result.valid = true;
    }

    while (state.possibleWorlds.Has(0))
    {
      const vector<BridgeChild> children = ExpandBridgeChildren(state);
      if (children.empty())
        break;

      bool haveBest = false;
      unsigned bestIndex = 0;
      int bestScore = 0;
      for (unsigned i = 0; i < children.size(); i++)
      {
        const bool terminalChild =
          (WorldCardCount(children[i].state.worlds[0]) == 0 &&
           children[i].state.currentTrick.empty());
        const int score = (terminalChild ? children[i].state.maxTricksWon :
          ExactBridgeDDSScoreForWorld(children[i].state, 0, context));
        if (! haveBest || BetterExactLineChoice(state, children[i].move, score,
              children[bestIndex].move, bestScore))
        {
          haveBest = true;
          bestIndex = i;
          bestScore = score;
        }
      }

      Check(haveBest,
        "exact PBN recommendation should choose one continuation move whenever legal moves exist");
      result.line.push_back(ExactPlayLineStep(state.playerToMove,
        children[bestIndex].move, bestScore));
      state = children[bestIndex].state;
    }

    result.totalSeconds = chrono::duration<double>(
      chrono::steady_clock::now() - start).count();
    return result;
  }

  AlphaMuSolveResult SolveAlphaMuDecisionPoint(
    const AlphaMuDecisionPointRequest& request)
  {
#if defined(__APPLE__) && defined(DDS_THREADS_GCD)
    (void) pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
    ValidateFullDealPBN(request.deal, "decision input deal");

    AlphaMuSolveResult result;

    const chrono::steady_clock::time_point totalStart =
      chrono::steady_clock::now();
    const chrono::steady_clock::time_point worldGenStart =
      chrono::steady_clock::now();

    result.declarerSeat = request.declarerSeat;
    result.leaderSeat = request.deal.first;
    result.contractLevel = request.contractLevel;
    result.contractTrumpSuit = (request.deal.trump == 4 ? -1 : request.deal.trump);
    result.requestedDecisionPolicy = request.decisionPolicy;
    result.appliedDecisionPolicy = request.decisionPolicy;

    const vector<PlayHistoryEvent>& fullHistory = request.playHistory;
    result.fullPlayLength = static_cast<unsigned>(fullHistory.size());
    if (request.prefixCards >= 0)
    {
      Check(static_cast<unsigned>(request.prefixCards) <= fullHistory.size(),
        "solve decision-point prefix should not exceed the available play history length");
      result.prefixPlayLength = static_cast<unsigned>(request.prefixCards);
    }
    else
      result.prefixPlayLength = static_cast<unsigned>(fullHistory.size());

    const vector<PlayHistoryEvent>::difference_type prefixSize =
      static_cast<vector<PlayHistoryEvent>::difference_type>(
        result.prefixPlayLength);
    vector<PlayHistoryEvent> history(fullHistory.begin(),
      fullHistory.begin() + prefixSize);

    if (result.prefixPlayLength < fullHistory.size())
    {
      result.hasActualPlayedMove = true;
      result.actualPlayedBy = fullHistory[result.prefixPlayLength].player;
      result.actualPlayedMove = fullHistory[result.prefixPlayLength].move;
    }

    const HistoryDerivedWorldSpec spec =
      BuildWorldSpecFromDeal(request.deal, request.declarerSeat, history);
    BridgeInformationState information = ApplyInformationOverrides(
      BuildInformationStateFromPlay(request.deal, request.declarerSeat, history,
        request.maxWorlds, request.samplingSeed),
      request.informationOverrides,
      request.maxWorlds,
      request.samplingSeed);
    if (request.samplingPolicy != ALPHA_MU_SAMPLING_AUTO)
      information.samplingPolicy = request.samplingPolicy;
    for (unsigned i = 0; i < information.biddingConstraints.size(); i++)
      result.biddingConstraintTexts.push_back(
        ConstraintToString(information.biddingConstraints[i]));
    result.constructorStats =
      ComputeHistoryDerivedConstructionStats(spec, information);

    DecisionWorldPipelineResult decisionWorldPipeline;
    BridgeState state = MakeBridgeStateFromInformationState(
      request.deal, request.declarerSeat, history, information,
      &result.worldGenerationStats, &decisionWorldPipeline);
    PopulateDecisionWorldExplanation(result, decisionWorldPipeline);
    result.playerToMove = state.playerToMove;
    result.decisionOnDeclarerSide =
      (SeatSide(state.playerToMove) == SeatSide(request.declarerSeat));
    result.objective = request.objective;
    if (request.objective == ALPHA_MU_OBJECTIVE_CONTRACT_TARGET)
    {
      int effectiveTargetTricks = request.contractTargetTricks;
      if (effectiveTargetTricks < 0)
      {
        Check(request.contractLevel >= 1 && request.contractLevel <= 7,
          "contract_target objective requires either contractTargetTricks >= 0 or contractLevel in [1..7]");
        int priorDeclarerTricks = 0;
        int priorDefenderTricks = 0;
        const unsigned completedTricks =
          static_cast<unsigned>(history.size()) / 4U;
        for (unsigned t = 0U; t < completedTricks; t++)
        {
          vector<BridgeMove> trick(4);
          for (unsigned k = 0U; k < 4U; k++)
            trick[k] = history[t * 4U + k].move;
          const unsigned winIdx = WinningCardIndex(
            trick, trick[0].suit, result.contractTrumpSuit);
          const int winSeat = history[t * 4U + winIdx].player;
          if (SeatSide(winSeat) == SeatSide(request.declarerSeat))
            priorDeclarerTricks++;
          else
            priorDefenderTricks++;
        }
        const int declarerNeededTotal = request.contractLevel + 6;
        const int defenderNeededTotal = 8 - request.contractLevel;
        effectiveTargetTricks = max(0,
          result.decisionOnDeclarerSide ?
            (declarerNeededTotal - priorDeclarerTricks) :
            (defenderNeededTotal - priorDefenderTricks));
      }
      state.objective = ALPHA_MU_OBJECTIVE_CONTRACT_TARGET;
      state.contractTargetTricks = effectiveTargetTricks;
      result.contractTargetTricks = effectiveTargetTricks;
    }
    if (result.hasActualPlayedMove)
    {
      Check(result.actualPlayedBy == state.playerToMove,
        "solve decision-point reporting should align the next recorded play with the computed player-to-move");
    }

    const chrono::steady_clock::time_point worldGenEnd =
      chrono::steady_clock::now();
    result.worldGenerationSeconds =
      chrono::duration<double>(worldGenEnd - worldGenStart).count();

    result.worldCount = result.worldGenerationStats.candidateWorldCount;
    result.survivingWorldCount = static_cast<unsigned>(
      decisionWorldPipeline.activeWorldIndices.size());

    if (result.survivingWorldCount == 0)
    {
      result.totalSeconds =
        chrono::duration<double>(chrono::steady_clock::now() - totalStart).count();
      return result;
    }

    const chrono::steady_clock::time_point searchStart =
      chrono::steady_clock::now();

    unsigned maxCards = 0;
    for (unsigned i = 0; i < state.worlds.size(); i++)
    {
      if (state.possibleWorlds.Has(i))
      {
        const unsigned c = WorldCardCount(state.worlds[i]);
        if (c > maxCards)
          maxCards = c;
      }
    }
    const int tricksRemaining = static_cast<int>(
      (maxCards + state.currentTrick.size()) / 4U);
    const int maxSearchDepth =
      (request.depth <= 0 || request.depth > tricksRemaining)
      ? tricksRemaining : request.depth;

    DDSInfo ddsInfo;
    memset(&ddsInfo, 0, sizeof(ddsInfo));
    GetDDSInfo(&ddsInfo);
    const int minDesiredDDSThreads = max(8, request.maxWorkers);
    if (ddsInfo.noOfThreads < minDesiredDDSThreads)
    {
      SetMaxThreads(request.maxWorkers > 8 ? request.maxWorkers : 0);
    }
    const unsigned workerBudget = ResolveAlphaMuWorkerBudget(request.maxWorkers, 0);

    InitZobrist();
    ReusableDecisionTTLease ttLease;
    BridgeTranspositionTable& tt = *ttLease.ptr;
    BridgeDDSLeafCache leafCache(1U << 16);
    BridgeTTStats ttStats;
    BenchmarkBoardProgressContext progress;
    progress.totalStart = searchStart;
    progress.boardStart = searchStart;
    progress.reportIntervalSeconds = 1.0e30;
    progress.nextReportSeconds = 1.0e30;
    SearchExecutionContext context;
    EnableDefaultDecisionPointBridgeSearchControls(context);
    context.rootWorkers = static_cast<int>(workerBudget);
    context.leafWorkers = static_cast<int>(workerBudget);
    context.benchmarkProgress = &progress;
    context.ddsLeafCache = &leafCache;
    if (request.decisionPolicy == ALPHA_MU_DECISION_POLICY_WEIGHTED &&
        ! information.plausibilityHints.empty())
    {
      context.bridgeSearch.allowRootBoundPruning = false;
    }
    if (result.hasActualPlayedMove)
    {
      context.bridgeSearch.hasSkipRootBoundMove = true;
      context.bridgeSearch.skipRootBoundMove = result.actualPlayedMove;
    }
    SetActiveBridgeSearchStats(&result.bridgeSearchStats);

    BridgeRootReport bestReport(state.possibleWorlds.count);
    int bestDepth = 0;

    if (request.timeBudgetSeconds > 0.0 && maxSearchDepth > 1)
    {
      const BridgeRootReport* prevReport = NULL;
      for (int d = 1; d <= maxSearchDepth; d++)
      {
        const double elapsed =
          chrono::duration<double>(chrono::steady_clock::now() - searchStart).count();
        if (d > 1 && elapsed > request.timeBudgetSeconds)
          break;

        BridgeTTStats iterStats;
        const BridgeRootReport report = AnalyzeBridgeRootWithTT(
          state, d, context, &tt, &iterStats, prevReport);

        ttStats.probes += iterStats.probes;
        ttStats.hits += iterStats.hits;
        ttStats.stores += iterStats.stores;
        ttStats.collisions += iterStats.collisions;

        bestReport = report;
        bestDepth = d;
        prevReport = &bestReport;

        const double iterElapsed =
          chrono::duration<double>(chrono::steady_clock::now() - searchStart).count();
        if (! request.quietConsole)
        {
          cout << "  ID depth=" << d
               << " mu=" << fixed << setprecision(4) << report.rootFront.Mu()
               << " vectors=" << report.rootFront.vectors.size()
               << " tt_hits=" << iterStats.hits
               << " tt_stores=" << iterStats.stores
               << " elapsed=" << setprecision(3) << iterElapsed << "s"
               << endl;
        }
      }
    }
    else
    {
      bestReport = AnalyzeBridgeRootWithTT(
        state, maxSearchDepth, context, &tt, &ttStats);
      bestDepth = maxSearchDepth;
    }
    SetActiveBridgeSearchStats(NULL);

    const chrono::steady_clock::time_point searchEnd =
      chrono::steady_clock::now();
    result.searchSeconds =
      chrono::duration<double>(searchEnd - searchStart).count();

    result.rootReport = bestReport;
    result.rootFront = bestReport.rootFront;
    result.depthSearched = bestDepth;
    result.valid = ! bestReport.rootFront.vectors.empty();
    result.ddsLeafSeconds = (progress.ddsLeafSeconds > 0.0 ?
      progress.ddsLeafSeconds : bestReport.ddsLeafSeconds);
    result.ttProbes = ttStats.probes;
    result.ttHits = ttStats.hits;
    result.ttStores = ttStats.stores;
    result.ttCollisions = ttStats.collisions;
    result.searchNodes = (progress.recursiveCalls == 0ULL ?
      bestReport.searchNodes : static_cast<unsigned>(progress.recursiveCalls));
    result.ddsLeafCalls = (progress.ddsLeafCalls == 0ULL ?
      bestReport.ddsLeafCalls : static_cast<unsigned>(progress.ddsLeafCalls));

    bool haveChosenChild = false;
    unsigned bestChildIndex = 0;
    if (! bestReport.children.empty())
    {
      const vector<int> compactedWorldWeights = BuildActiveWorldPlausibilityWeights(
        result.activeWorldIndices, result.worldExplanation);
      bestChildIndex = SelectRootChildIndex(bestReport, compactedWorldWeights,
        request.decisionPolicy, result.appliedDecisionPolicy,
        &result.chosenMoveWeightedScore);
      haveChosenChild = true;
      result.chosenMove = bestReport.children[bestChildIndex].move;
      result.hasChosenMoveMu = true;
      result.chosenMoveMu = bestReport.children[bestChildIndex].front.Mu();
      result.hasChosenMoveWeightedScore = true;
    }

    if (result.hasActualPlayedMove)
    {
      const BridgeRootChildReport * actualReport = FindRootChildReport(bestReport,
        result.actualPlayedMove);
      if (actualReport != NULL)
      {
        result.hasActualMoveMu = true;
        result.actualMoveMu = actualReport->front.Mu();
      }
    }

    const BridgeState actualState = MakeSingleWorldDecisionState(request.deal,
      history);
    const vector<BridgeChild> actualChildren = ExpandBridgeChildren(actualState);
    vector<int> actualScores(actualChildren.size(), 0);
    if (! actualChildren.empty())
    {
      const int actualRemTricks =
        RemainingTricksInWorld(actualState, actualState.worlds[0]);
      if (workerBudget > 1U && actualChildren.size() > 1U && actualRemTricks >= 3)
      {
        const size_t actCount = actualChildren.size();
        const size_t actWorkers = min(actCount, static_cast<size_t>(workerBudget));
#if defined(__APPLE__) && defined(DDS_THREADS_GCD)
        const BridgeChild * const actPtr = actualChildren.data();
        int * const scoresOutPtr = actualScores.data();
        BridgeDDSLeafCache * const cachePtr = &leafCache;
        dispatch_apply(actWorkers,
          dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0),
          ^(size_t w)
        {
          (void) pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
          SearchExecutionContext actCtx;
          actCtx.ddsThreadId = static_cast<int>(w);
          actCtx.ddsLeafCache = cachePtr;
          const size_t begin = (w * actCount) / actWorkers;
          const size_t end = ((w + 1U) * actCount) / actWorkers;
          for (size_t i = begin; i < end; i++)
            scoresOutPtr[i] = ExactBridgeDDSScoreForWorld(actPtr[i].state, 0U, actCtx);
        });
        (void) pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#else
        vector<thread> actThreads;
        actThreads.reserve(actWorkers);
        for (size_t w = 0U; w < actWorkers; w++)
        {
          actThreads.emplace_back([&, w]()
          {
            SearchExecutionContext actCtx;
            actCtx.ddsThreadId = static_cast<int>(w);
            actCtx.ddsLeafCache = &leafCache;
            const size_t begin = (w * actCount) / actWorkers;
            const size_t end = ((w + 1U) * actCount) / actWorkers;
            for (size_t i = begin; i < end; i++)
              actualScores[i] = ExactBridgeDDSScoreForWorld(actualChildren[i].state, 0U, actCtx);
          });
        }
        for (size_t w = 0U; w < actThreads.size(); w++)
          actThreads[w].join();
#endif
      }
      else
      {
        SearchExecutionContext actCtx;
        actCtx.ddsThreadId = 0;
        actCtx.ddsLeafCache = &leafCache;
        for (size_t i = 0U; i < actualChildren.size(); i++)
        {
          actualScores[i] = ExactBridgeDDSScoreForWorld(
            actualChildren[i].state, 0U, actCtx);
        }
      }
    }

    for (unsigned i = 0; i < actualChildren.size(); i++)
    {
      const int score = actualScores[i];
      if (! result.hasDDSBestMove || score > result.ddsBestScore ||
          (score == result.ddsBestScore &&
           BridgeMoveLess(actualChildren[i].move, result.ddsBestMove)))
      {
        result.hasDDSBestMove = true;
        result.ddsBestMove = actualChildren[i].move;
        result.ddsBestScore = score;
      }
      if (result.valid && actualChildren[i].move == result.chosenMove)
      {
        result.hasChosenMoveDDSScore = true;
        result.chosenMoveDDSScore = score;
      }
      if (result.hasActualPlayedMove &&
          actualChildren[i].move == result.actualPlayedMove)
      {
        result.hasActualMoveDDSScore = true;
        result.actualMoveDDSScore = score;
      }
    }

    result.totalSeconds =
      chrono::duration<double>(chrono::steady_clock::now() - totalStart).count();
    return result;
  }
}

