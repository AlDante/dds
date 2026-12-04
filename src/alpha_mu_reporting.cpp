/**
 * @file alpha_mu_reporting.cpp
 * @brief Decision-point reporting: human-readable explanations, machine-readable
 *        ALPHA_MU_DECISION lines, world explanation traces, and stage summaries.
 *
 * Copyright 2026 by David Jenkins.  All rights reserved.
 */

#include <fstream>
#include "alpha_mu_core.h"

namespace alpha_mu
{
  using namespace std;

  namespace
  {
    string ContractTrumpName(const int trumpSuit)
    {
      if (trumpSuit < 0)
        return "NT";
      if (trumpSuit == SUIT_SPADES)
        return "S";
      if (trumpSuit == SUIT_HEARTS)
        return "H";
      if (trumpSuit == SUIT_DIAMONDS)
        return "D";
      return "C";
    }

    void PrintMoveSummary(const BridgeMove& move)
    {
      cout << SuitName(move.suit) << " " << move.rank;
    }

    string CardToken(const BridgeMove& move)
    {
      string token;
      token.push_back("SHDC"[move.suit]);
      token.push_back(move.rank);
      return token;
    }

    string JoinUnsigned(const vector<unsigned>& values)
    {
      ostringstream oss;
      for (unsigned i = 0; i < values.size(); i++)
      {
        if (i != 0)
          oss << ",";
        oss << values[i];
      }
      return oss.str();
    }

    string FriendlyStageName(const string& stage)
    {
      if (stage == "known_cards")
        return "known cards";
      if (stage == "bidding")
        return "bidding";
      if (stage == "follow_suit")
        return "follow suit";
      if (stage == "play_history")
        return "play history";
      if (stage == "current_trick")
        return "current trick";
      if (stage == "deduplication")
        return "deduplication";
      if (stage == "sampling")
        return "sampling";
      if (stage == "decision_world_set")
        return "decision world set";
      if (stage == "constructor_length")
        return "constructor length";
      if (stage == "constructor_hcp")
        return "constructor HCP";
      if (stage == "constructor_balanced")
        return "constructor shape";
      return stage;
    }

    string PassedPathSummary(const WorldExplanation& world)
    {
      ostringstream oss;
      bool first = true;
      for (unsigned i = 0; i < world.steps.size(); i++)
      {
        if (! world.steps[i].passed)
          break;
        if (! first)
          oss << " -> ";
        oss << FriendlyStageName(world.steps[i].stage);
        first = false;
      }
      if (first)
        return "none";
      return oss.str();
    }

    unsigned CountChildFrontVectors(const BridgeRootReport& report)
    {
      unsigned total = 0;
      for (unsigned i = 0; i < report.children.size(); i++)
      {
        total += static_cast<unsigned>(report.children[i].front.vectors.size());
      }
      return total;
    }

    unsigned MaxChildFrontVectors(const BridgeRootReport& report)
    {
      unsigned best = 0;
      for (unsigned i = 0; i < report.children.size(); i++)
      {
        const unsigned childVectors = static_cast<unsigned>(
          report.children[i].front.vectors.size());
        if (childVectors > best)
          best = childVectors;
      }
      return best;
    }

    double SafeRatio(
      const unsigned long long numerator,
      const unsigned long long denominator)
    {
      return (denominator == 0ULL ? 0.0 :
        static_cast<double>(numerator) / static_cast<double>(denominator));
    }

    void AppendAlphaMuBenchmarkMetrics(
      ostream& os,
      const unsigned long long searchNodes,
      const unsigned long long ddsLeafCalls,
      const double ddsLeafSeconds,
      const double bridgeSearchSeconds)
    {
      os << " search_nodes=" << searchNodes
         << " dds_leaf_calls=" << ddsLeafCalls
         << " dds_leaf_seconds=" << ddsLeafSeconds
         << " bridge_search_seconds=" << bridgeSearchSeconds;
    }
  }

  void ReportBenchmarkMethodSummary(
    const BenchmarkMethodSummary& summary)
  {
    double sumPerBoard = 0.0;
    for (unsigned i = 0; i < summary.perBoardSeconds.size(); i++)
      sumPerBoard += summary.perBoardSeconds[i];

    cout.setf(ios::fixed);
    cout << setprecision(6);
    cout << "ALPHA_MU_BENCHMARK method=" << summary.method
         << " file=" << summary.handFile
         << " boards=" << summary.boardsTested
         << " depth=" << summary.depth
         << " parallel=" << AlphaMuParallelModeName(summary.parallelMode)
         << " worker_backend=" << AlphaMuWorkerBackendName(summary.workerBackend)
         << " board_workers=" << summary.boardWorkers
         << " root_workers=" << summary.rootWorkers
         << " dds_thread_id=" << summary.ddsThreadId
         << " configured_board_workers=" << summary.configuredBoardWorkers
         << " total_seconds=" << summary.elapsedSeconds
         << " per_board_seconds="
         << (summary.perBoardSeconds.empty() ?
             (summary.boardsTested == 0 ? 0.0 :
               summary.elapsedSeconds / static_cast<double>(summary.boardsTested)) :
             sumPerBoard / static_cast<double>(summary.perBoardSeconds.size()))
         << " mismatches=" << summary.mismatches;
    if (summary.method == "alpha_mu")
    {
      AppendAlphaMuBenchmarkMetrics(cout, summary.searchNodes,
        summary.ddsLeafCalls, summary.ddsLeafSeconds,
        summary.bridgeSearchSeconds);
    }
    cout
         << "\n";
    Check(summary.mismatches == 0,
      "benchmark mode should preserve the exact golden FUT score on every tested board");
  }

  void ReportBenchmarkCheckpoint(
    const BenchmarkMethodSummary& summary,
    const unsigned completedBoards,
    const double elapsedSeconds)
  {
    cout.setf(ios::fixed);
    cout << setprecision(6);
    cout << "ALPHA_MU_BENCHMARK_CHECKPOINT method=" << summary.method
         << " file=" << summary.handFile
         << " completed_boards=" << completedBoards
         << " total_boards=" << summary.boardsTested
         << " depth=" << summary.depth
         << " parallel=" << AlphaMuParallelModeName(summary.parallelMode)
         << " worker_backend=" << AlphaMuWorkerBackendName(summary.workerBackend)
         << " board_workers=" << summary.boardWorkers
         << " root_workers=" << summary.rootWorkers
         << " dds_thread_id=" << summary.ddsThreadId
         << " configured_board_workers=" << summary.configuredBoardWorkers
         << " elapsed_seconds=" << elapsedSeconds
         << " mismatches=" << summary.mismatches;
    if (summary.method == "alpha_mu")
    {
      AppendAlphaMuBenchmarkMetrics(cout, summary.searchNodes,
        summary.ddsLeafCalls, summary.ddsLeafSeconds,
        summary.bridgeSearchSeconds);
    }
    cout
         << endl;
  }

  void ReportBenchmarkBoardTiming(
    const BenchmarkMethodSummary& summary,
    const unsigned boardNumber,
    const double boardElapsedSeconds,
    const double totalElapsedSeconds,
    const unsigned long long searchNodes,
    const unsigned long long ddsLeafCalls,
    const double ddsLeafSeconds,
    const double bridgeSearchSeconds)
  {
    cout.setf(ios::fixed);
    cout << setprecision(6);
    cout << "ALPHA_MU_BENCHMARK_BOARD method=" << summary.method
         << " file=" << summary.handFile
         << " board=" << boardNumber
         << " total_boards=" << summary.boardsTested
         << " depth=" << summary.depth
         << " parallel=" << AlphaMuParallelModeName(summary.parallelMode)
         << " worker_backend=" << AlphaMuWorkerBackendName(summary.workerBackend)
         << " board_workers=" << summary.boardWorkers
         << " root_workers=" << summary.rootWorkers
         << " dds_thread_id=" << summary.ddsThreadId
         << " configured_board_workers=" << summary.configuredBoardWorkers
         << " board_seconds=" << boardElapsedSeconds
         << " elapsed_seconds=" << totalElapsedSeconds
         << " mismatches=" << summary.mismatches;
    if (summary.method == "alpha_mu")
    {
      AppendAlphaMuBenchmarkMetrics(cout, searchNodes, ddsLeafCalls,
        ddsLeafSeconds, bridgeSearchSeconds);
    }
    cout
         << endl;
  }

  void ReportDDSVsAlphaMuComparison(
    const DDSVsAlphaMuComparison& summary)
  {
    cout.setf(ios::fixed);
    cout << setprecision(6);
    cout << "ALPHA_MU_COMPARE file=" << summary.handFile
         << " boards=" << summary.boardsTested
         << " max_depth="
         << (summary.alphaMuDepths.empty() ? 0 : summary.alphaMuDepths.back().depth)
         << "\n";
    cout << "ALPHA_MU_COMPARE dds total_seconds=" << summary.ddsElapsedSeconds
         << " per_board_seconds="
         << (summary.boardsTested == 0 ? 0.0 :
             summary.ddsElapsedSeconds / static_cast<double>(summary.boardsTested))
         << "\n";

    for (unsigned i = 0; i < summary.alphaMuDepths.size(); i++)
    {
      const DDSVsAlphaMuDepthTiming& depthTiming = summary.alphaMuDepths[i];
      const double ratio =
        (summary.ddsElapsedSeconds <= 0.0 ? 0.0 :
          depthTiming.elapsedSeconds / summary.ddsElapsedSeconds);
      cout << "ALPHA_MU_COMPARE depth=" << depthTiming.depth
           << " total_seconds=" << depthTiming.elapsedSeconds
           << " per_board_seconds="
           << (summary.boardsTested == 0 ? 0.0 :
               depthTiming.elapsedSeconds /
                 static_cast<double>(summary.boardsTested))
           << " ratio_vs_dds=" << ratio
           << " mismatches=" << depthTiming.mismatches
           << "\n";
      Check(depthTiming.mismatches == 0,
        "DDS comparison should preserve the exact single-world score for every alpha-mu depth tested");
    }
  }

  void PrintAlphaMuStatus(const string& msg)
  {
    cout << kAlphaMuMessagePrefix << msg << "\n";
  }

  void ReportAlphaMuSolveResult(const AlphaMuSolveResult& result)
  {
    const unsigned childFrontVectorTotal =
      CountChildFrontVectors(result.rootReport);
    const unsigned childFrontVectorMax =
      MaxChildFrontVectors(result.rootReport);
    const unsigned long long ttProbeMisses =
      (result.ttProbes >= result.ttHits ? result.ttProbes - result.ttHits : 0ULL);
    const double ttHitRate = SafeRatio(result.ttHits, result.ttProbes);

    cout.setf(ios::fixed);
    cout << setprecision(3);

    cout << "=== Alpha-Mu Solve Result ===" << endl;

    if (! result.valid)
    {
      cout << "  Status: no valid result (no surviving worlds or empty front)" << endl;
      cout << "  Total time: " << result.totalSeconds << "s" << endl;
      return;
    }

    cout << "  Chosen move: ";
    PrintMoveSummary(result.chosenMove);
    cout << endl;
    cout << "  Contract: ";
    if (result.contractLevel > 0)
      cout << result.contractLevel;
    else
      cout << "?";
    cout << ContractTrumpName(result.contractTrumpSuit)
         << " by " << SeatName(result.declarerSeat)
         << " (leader=" << SeatName(result.leaderSeat) << ")" << endl;
    cout << "  Decision point: player=" << SeatName(result.playerToMove)
         << ", side="
         << (result.decisionOnDeclarerSide ? "declarer" : "defender")
         << ", play prefix=" << result.prefixPlayLength
         << "/" << result.fullPlayLength << " cards" << endl;
    cout << "  Depth searched: " << result.depthSearched << " tricks" << endl;
    if (result.objective == ALPHA_MU_OBJECTIVE_CONTRACT_TARGET)
    {
      cout << "  Objective: " << AlphaMuObjectiveName(result.objective)
           << " (target_tricks=" << result.contractTargetTricks << ")" << endl;
    }
    cout << "  Worlds: " << result.survivingWorldCount
         << " surviving / " << result.worldCount << " raw" << endl;
    cout << "  Root front: " << result.rootFront.vectors.size()
         << " vectors, mu=" << setprecision(4) << result.rootFront.Mu()
         << ", valid_worlds=" << result.rootReport.validWorlds.PopCount()
         << ", useful_worlds=" << result.rootReport.usefulWorlds.PopCount()
         << endl;

    cout << setprecision(3);
    const double nonDDSSearchSeconds =
      max(0.0, result.searchSeconds - result.ddsLeafSeconds);
    cout << "  Timing: " << result.totalSeconds << "s total ("
         << result.worldGenerationSeconds << "s world-gen, "
         << result.searchSeconds << "s search = "
         << nonDDSSearchSeconds << "s bridge-search + "
         << result.ddsLeafSeconds << "s DDS leaves)" << endl;
    cout << "  Constructor pruning: raw="
         << result.constructorStats.rawAssignmentCount
         << ", ownership=" << result.constructorStats.afterOwnershipCount
         << ", card-location="
         << result.constructorStats.afterCardLocationCount
         << ", length=" << result.constructorStats.afterConstructorLengthCount
         << ", HCP=" << result.constructorStats.afterConstructorHCPCount
         << ", shape=" << result.constructorStats.afterConstructorBalancedCount
         << ", final=" << result.constructorStats.finalWorldCount
         << endl;
    cout << "  World pipeline: known="
         << result.worldGenerationStats.afterKnownCardCount
         << ", bidding=" << result.worldGenerationStats.afterBiddingCount
         << ", follow-suit=" << result.worldGenerationStats.afterFollowSuitCount
         << ", history=" << result.worldGenerationStats.afterPlayHistoryCount
         << ", current-trick=" << result.worldGenerationStats.afterCurrentTrickCount
         << ", sampled=" << result.worldGenerationStats.afterSamplingCount
         << ", duplicates-removed=" << result.worldGenerationStats.duplicateWorldsRemoved
         << ", sampled-out=" << result.worldGenerationStats.sampledOutWorlds
         << endl;
    cout << "  Active raw world ids: "
         << JoinUnsigned(result.activeWorldIndices) << endl;
    cout << "  Front summary: root_vectors="
         << result.rootFront.vectors.size()
         << ", root_valid_worlds="
         << result.rootReport.validWorlds.PopCount()
         << ", root_useful_worlds="
         << result.rootReport.usefulWorlds.PopCount()
         << ", child_count=" << result.rootReport.children.size()
         << ", child_vectors_total=" << childFrontVectorTotal
         << ", child_vectors_max=" << childFrontVectorMax
         << endl;
    cout << "  TT: exact_stores=" << result.ttStores
         << ", exact_reuses=" << result.ttHits
         << ", probes=" << result.ttProbes
         << ", probe_misses=" << ttProbeMisses
         << ", collisions=" << result.ttCollisions
         << ", reuse_cuts=" << result.bridgeSearchStats.ttCuts
         << ", hit_rate=" << ttHitRate
         << endl;
    cout << "  Search activity: nodes=" << result.searchNodes
         << ", DDS leaf calls=" << result.ddsLeafCalls << endl;
    cout << "  Frontier activity: insert-attempts="
         << result.bridgeSearchStats.frontInsertAttempts
         << ", accepted=" << result.bridgeSearchStats.frontAcceptedInserts
         << ", rejected-dominated=" << result.bridgeSearchStats.frontDominatedRejects
         << ", dominated-removed=" << result.bridgeSearchStats.frontDominatedRemoved
         << ", max-merges=" << result.bridgeSearchStats.maxMergeCalls
         << ", min-products=" << result.bridgeSearchStats.minProductCalls
         << ", optimistic-completions="
         << result.bridgeSearchStats.optimisticCompletions
         << endl;
    cout << "  Cut activity: empty-world="
         << result.bridgeSearchStats.emptyWorldCuts
         << ", TT=" << result.bridgeSearchStats.ttCuts
         << ", early-alpha=" << result.bridgeSearchStats.earlyAlphaCuts
         << ", deep-alpha=" << result.bridgeSearchStats.deepAlphaCuts
         << ", cut-on-win=" << result.bridgeSearchStats.cutOnWinCuts
         << ", root=" << result.bridgeSearchStats.rootCuts
         << ", DDS-leaf=" << result.bridgeSearchStats.ddsLeafCuts
         << ", no-move=" << result.bridgeSearchStats.noMoveLeafCuts
         << ", terminal-fronts=" << result.bridgeSearchStats.terminalFronts
         << endl;

    if (! result.worldExplanation.appliedFollowSuitConstraints.empty())
    {
      cout << "  Derived follow-suit constraints:" << endl;
      for (unsigned i = 0; i < result.worldExplanation.appliedFollowSuitConstraints.size(); i++)
      {
        cout << "    - "
             << ConstraintToString(
                  result.worldExplanation.appliedFollowSuitConstraints[i])
             << endl;
      }
    }

    if (! result.biddingConstraintTexts.empty())
    {
      cout << "  Bidding-derived constraints:" << endl;
      for (unsigned i = 0; i < result.biddingConstraintTexts.size(); i++)
        cout << "    - " << result.biddingConstraintTexts[i] << endl;
    }

    if (result.hasActualPlayedMove)
    {
      cout << "  Actual played move: " << SeatName(result.actualPlayedBy) << " ";
      PrintMoveSummary(result.actualPlayedMove);
      if (result.hasActualMoveMu)
        cout << " (alpha-mu mu=" << setprecision(4) << result.actualMoveMu << ")";
      if (result.hasActualMoveDDSScore)
        cout << " (DDS=" << setprecision(3) << result.actualMoveDDSScore << ")";
      cout << endl;
    }

    if (result.hasDDSBestMove)
    {
      cout << "  DDS omniscient move: ";
      PrintMoveSummary(result.ddsBestMove);
      cout << " (DDS=" << setprecision(3) << result.ddsBestScore << ")"
           << endl;
    }

    if (result.hasChosenMoveMu || result.hasChosenMoveDDSScore)
    {
      cout << "  Decision policy: "
           << AlphaMuDecisionPolicyName(result.appliedDecisionPolicy);
      if (result.appliedDecisionPolicy != result.requestedDecisionPolicy)
      {
        cout << " (requested "
             << AlphaMuDecisionPolicyName(result.requestedDecisionPolicy)
             << ", fell back because no surviving world carried positive plausibility weight)";
      }
      cout << endl;

      cout << "  Chosen move detail:";
      if (result.hasChosenMoveMu)
        cout << " mu=" << setprecision(4) << result.chosenMoveMu;
      if (result.hasChosenMoveWeightedScore)
        cout << " weighted=" << setprecision(4) << result.chosenMoveWeightedScore;
      if (result.hasChosenMoveDDSScore)
        cout << " DDS=" << setprecision(3) << result.chosenMoveDDSScore;
      cout << endl;
    }

    if (result.hasActualPlayedMove &&
        ! (result.actualPlayedMove == result.chosenMove) &&
        result.hasChosenMoveMu && result.hasActualMoveMu)
    {
      cout << "  Alpha-mu vs actual: chose a move with higher root mu by "
           << setprecision(4)
           << (result.chosenMoveMu - result.actualMoveMu) << endl;
    }

    if (result.hasDDSBestMove &&
        ! (result.ddsBestMove == result.chosenMove) &&
        result.hasChosenMoveDDSScore)
    {
      cout << "  Alpha-mu vs DDS: chosen move trails the omniscient line by "
           << setprecision(3)
           << (result.ddsBestScore - result.chosenMoveDDSScore)
           << " tricks on the actual world" << endl;
    }

    if (! result.rootReport.children.empty())
    {
      cout << "  Candidate moves:" << endl;
      for (unsigned i = 0; i < result.rootReport.children.size(); i++)
      {
        const BridgeRootChildReport& child = result.rootReport.children[i];
        cout << "    ";
        PrintMoveSummary(child.move);
        cout << ": mu=" << setprecision(4) << child.mu
             << ", vectors=" << child.front.vectors.size()
             << ", valid_worlds=" << child.validWorlds.PopCount()
             << ", useful_worlds=" << child.usefulWorlds.PopCount()
             << ", nodes=" << child.searchNodes
             << ", dds_leaf_calls=" << child.ddsLeafCalls
             << endl;
      }
    }

    if (! result.worldExplanation.plausibilityRankedWorldIndices.empty())
    {
      cout << "  Top surviving worlds by plausibility:" << endl;
      const unsigned worldLines = min(static_cast<unsigned>(3),
        static_cast<unsigned>(result.worldExplanation.plausibilityRankedWorldIndices.size()));
      for (unsigned i = 0; i < worldLines; i++)
      {
        const unsigned worldIndex =
          result.worldExplanation.plausibilityRankedWorldIndices[i];
        const WorldExplanation& world = result.worldExplanation.worlds[worldIndex];
        cout << "    [" << worldIndex << "] score="
             << world.plausibilityScore << "/" << world.plausibilityMaxScore
             << " " << world.serializedWorld;
        if (! world.satisfiedPlausibilityHints.empty())
          cout << " | matched=" << world.satisfiedPlausibilityHints[0];
        cout << " | passed_path=" << PassedPathSummary(world);
        cout << endl;
      }
    }

    unsigned rejectedLines = 0;
    for (unsigned i = 0; i < result.worldExplanation.worlds.size() && rejectedLines < 3; i++)
    {
      if (result.worldExplanation.worlds[i].accepted)
        continue;

      if (rejectedLines == 0)
        cout << "  Sample rejected worlds:" << endl;

      cout << "    [" << result.worldExplanation.worlds[i].worldIndex << "] "
           << "rejected at "
           << FriendlyStageName(result.worldExplanation.worlds[i].rejectionStage)
           << " because "
           << result.worldExplanation.worlds[i].rejectionReason
           << " | passed_path="
           << PassedPathSummary(result.worldExplanation.worlds[i])
           << endl;
      rejectedLines++;
    }

    cout << setprecision(3);
    cout.setf(ios::fixed);
    cout << setprecision(6);
    cout << "ALPHA_MU_DECISION"
         << " raw_worlds=" << result.worldCount
         << " surviving_worlds=" << result.survivingWorldCount
         << " root_vectors=" << result.rootFront.vectors.size()
         << " root_valid_worlds=" << result.rootReport.validWorlds.PopCount()
         << " root_useful_worlds=" << result.rootReport.usefulWorlds.PopCount()
         << " child_count=" << result.rootReport.children.size()
         << " child_vectors_total=" << childFrontVectorTotal
         << " child_vectors_max=" << childFrontVectorMax
         << " tt_exact_stores=" << result.ttStores
         << " tt_exact_reuses=" << result.ttHits
         << " tt_probe_misses=" << ttProbeMisses
         << " tt_collisions=" << result.ttCollisions
         << " tt_reuse_cuts=" << result.bridgeSearchStats.ttCuts
         << " tt_hit_rate=" << ttHitRate
         << " cut_empty_world=" << result.bridgeSearchStats.emptyWorldCuts
         << " cut_tt=" << result.bridgeSearchStats.ttCuts
         << " cut_early_alpha=" << result.bridgeSearchStats.earlyAlphaCuts
         << " cut_deep_alpha=" << result.bridgeSearchStats.deepAlphaCuts
         << " cut_on_win=" << result.bridgeSearchStats.cutOnWinCuts
         << " cut_root=" << result.bridgeSearchStats.rootCuts
         << " cut_dds_leaf=" << result.bridgeSearchStats.ddsLeafCuts
         << " cut_no_move=" << result.bridgeSearchStats.noMoveLeafCuts
         << " terminal_fronts=" << result.bridgeSearchStats.terminalFronts
         << " world_gen_seconds=" << result.worldGenerationSeconds
         << " search_seconds=" << result.searchSeconds
         << " bridge_search_seconds=" << nonDDSSearchSeconds
         << " dds_leaf_seconds=" << result.ddsLeafSeconds
         << " total_seconds=" << result.totalSeconds
         << " after_known_cards=" << result.worldGenerationStats.afterKnownCardCount
         << " after_bidding=" << result.worldGenerationStats.afterBiddingCount
         << " after_follow_suit=" << result.worldGenerationStats.afterFollowSuitCount
         << " after_play_history=" << result.worldGenerationStats.afterPlayHistoryCount
         << " after_current_trick=" << result.worldGenerationStats.afterCurrentTrickCount
         << " after_sampling=" << result.worldGenerationStats.afterSamplingCount
         << " duplicates_removed=" << result.worldGenerationStats.duplicateWorldsRemoved
         << " sampled_out=" << result.worldGenerationStats.sampledOutWorlds
         << " active_world_ids=" << JoinUnsigned(result.activeWorldIndices)
         << " front_insert_attempts=" << result.bridgeSearchStats.frontInsertAttempts
         << " front_insert_accepts=" << result.bridgeSearchStats.frontAcceptedInserts
         << " front_dominated_rejects=" << result.bridgeSearchStats.frontDominatedRejects
         << " front_dominated_removed=" << result.bridgeSearchStats.frontDominatedRemoved
         << " max_merge_calls=" << result.bridgeSearchStats.maxMergeCalls
         << " min_product_calls=" << result.bridgeSearchStats.minProductCalls
         << " optimistic_completions=" << result.bridgeSearchStats.optimisticCompletions
         << " decision_policy=" << AlphaMuDecisionPolicyName(result.appliedDecisionPolicy)
         << " chosen_weighted=" << result.chosenMoveWeightedScore
         << " equivalent_collapsed=" << result.bridgeSearchStats.equivalentMovesCollapsed
         << " objective=" << AlphaMuObjectiveName(result.objective)
         << " target_tricks=" << result.contractTargetTricks
         << endl;

    cout << setprecision(3);
  }

  void ReportExactPlayLineResult(const ExactPlayLineResult& result)
  {
    cout.setf(ios::fixed);
    cout << setprecision(3);

    cout << "=== PBN Exact Recommendation ===" << endl;
    if (! result.valid)
    {
      cout << "  Status: no valid exact recommendation" << endl;
      cout << "  Total time: " << result.totalSeconds << "s" << endl;
      return;
    }

    cout << "  Source: " << result.sourcePath;
    if (! result.boardLabel.empty())
      cout << " (board=" << result.boardLabel << ")";
    cout << endl;

    cout << "  Contract: " << result.contractLevel
         << ContractTrumpName(result.contractTrumpSuit)
         << " by " << SeatName(result.declarerSeat)
         << " (leader=" << SeatName(result.leaderSeat) << ")" << endl;
    cout << "  Position: player=" << SeatName(result.playerToMove)
         << ", play prefix=" << result.prefixPlayLength
         << " cards, declarer tricks so far="
         << result.currentDeclarerTricks << endl;
    cout << "  Projection: declarer takes "
         << result.projectedDeclarerTricks << " tricks";
    if (result.makesContract)
      cout << " (makes contract)";
    else
      cout << " (down " << (result.targetTricks - result.projectedDeclarerTricks)
           << ")";
    cout << endl;
    cout << "  Time: " << result.totalSeconds << "s" << endl;

    if (result.line.empty())
    {
      cout << "  Recommended line: no cards remain" << endl;
    }
    else
    {
      cout << "  Recommended line:" << endl;
      unsigned trickNumber = result.prefixPlayLength / 4U + 1U;
      unsigned cardsInTrick = result.prefixPlayLength % 4U;
      for (unsigned i = 0; i < result.line.size(); i++)
      {
        if (cardsInTrick == 0)
        {
          cout << "    Trick " << trickNumber << ":" << endl;
        }
        else if (i == 0)
        {
          cout << "    Trick " << trickNumber << " (continuing with "
               << cardsInTrick << "/4 cards already played):" << endl;
        }

        cout << "      " << SeatName(result.line[i].player) << " ";
        PrintMoveSummary(result.line[i].move);
        cout << " -> projected=" << result.line[i].projectedDeclarerTricks
             << endl;

        cardsInTrick++;
        if (cardsInTrick == 4)
        {
          cardsInTrick = 0;
          trickNumber++;
        }
      }
    }

    cout << setprecision(6);
    cout << "ALPHA_MU_PBN_RECOMMEND"
         << " prefix_cards=" << result.prefixPlayLength
         << " player_to_move=" << SeatName(result.playerToMove)
         << " projected_tricks=" << result.projectedDeclarerTricks
         << " target_tricks=" << result.targetTricks
         << " makes_contract=" << (result.makesContract ? 1 : 0)
         << " line_cards=" << result.line.size()
         << " first_move="
         << (result.line.empty() ? string("-") : CardToken(result.line[0].move))
         << " total_seconds=" << result.totalSeconds
         << endl;

    cout << setprecision(3);
  }

  namespace
  {
    string JsonEscape(const string& input)
    {
      string out;
      out.reserve(input.size() + 8U);
      out.push_back('"');
      for (size_t i = 0U; i < input.size(); i++)
      {
        const unsigned char c = static_cast<unsigned char>(input[i]);
        switch (c)
        {
          case '"': out += "\\\""; break;
          case '\\': out += "\\\\"; break;
          case '\b': out += "\\b"; break;
          case '\f': out += "\\f"; break;
          case '\n': out += "\\n"; break;
          case '\r': out += "\\r"; break;
          case '\t': out += "\\t"; break;
          default:
            if (c < 0x20U)
            {
              char buf[8];
              snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
              out += buf;
            }
            else
            {
              out.push_back(static_cast<char>(c));
            }
            break;
        }
      }
      out.push_back('"');
      return out;
    }

    string UppercaseToken(const string& text)
    {
      string out(text);
      for (size_t i = 0U; i < out.size(); i++)
        out[i] = static_cast<char>(toupper(static_cast<unsigned char>(out[i])));
      return out;
    }

    int ParseSeatTokenStrict(const string& text)
    {
      const string up = UppercaseToken(text);
      Check(up.size() == 1U,
        string("seat token should be one of N, E, S, W, got '") + text + "'");
      const int seat = SeatIndex(up[0]);
      Check(seat >= 0,
        string("unknown seat token '") + text + "'");
      return seat;
    }

    int ParseSuitTokenStrict(const string& text)
    {
      const string up = UppercaseToken(text);
      Check(up.size() == 1U,
        string("suit token should be one of S, H, D, C, got '") + text + "'");
      return SuitFromPlayChar(up[0]);
    }

    char ParseRankTokenStrict(const string& text)
    {
      const string up = UppercaseToken(text);
      Check(up.size() == 1U && RankCharToIndex(up[0]) >= 0,
        string("rank token should be a valid card rank, got '") + text + "'");
      return up[0];
    }

    int ParseIntTokenStrict(const string& text, const string& label)
    {
      size_t used = 0U;
      int val = 0;
      try
      {
        val = stoi(text, &used);
      }
      catch (const exception&)
      {
        Check(false, label + " should be a valid integer, got '" + text + "'");
      }
      Check(used == text.size(),
        label + " should be a valid integer, got '" + text + "'");
      return val;
    }

    HandType ParseHandTypeTokenStrict(const string& text)
    {
      const string up = UppercaseToken(text);
      if (up == "BALANCED")
        return HAND_TYPE_BALANCED;
      if (up == "ONE_SUITER" || up == "ONESUITER")
        return HAND_TYPE_ONE_SUITER;
      if (up == "TWO_SUITER" || up == "TWOSUITER")
        return HAND_TYPE_TWO_SUITER;
      if (up == "THREE_SUITER" || up == "THREESUITER")
        return HAND_TYPE_THREE_SUITER;
      Check(false, string("unknown hand_type '") + text + "'");
      return HAND_TYPE_BALANCED;
    }

    // Minimal recursive-descent JSON parser for external constraint files.
    struct MiniJsonParser
    {
      const string& src;
      size_t pos;

      explicit MiniJsonParser(const string& s) : src(s), pos(0U) {}

      void SkipWs()
      {
        while (pos < src.size() &&
               (src[pos] == ' ' || src[pos] == '\t' ||
                src[pos] == '\r' || src[pos] == '\n'))
        {
          pos++;
        }
      }

      char Peek()
      {
        SkipWs();
        return (pos < src.size() ? src[pos] : '\0');
      }

      void Expect(const char ch)
      {
        SkipWs();
        Check(pos < src.size() && src[pos] == ch,
          string("JSON parse error: expected '") + string(1, ch) + "'");
        pos++;
      }

      string ParseString()
      {
        Expect('"');
        string out;
        while (pos < src.size())
        {
          const char c = src[pos++];
          if (c == '"')
            return out;
          if (c == '\\')
          {
            Check(pos < src.size(), "JSON parse error: truncated escape");
            const char esc = src[pos++];
            switch (esc)
            {
              case '"': out.push_back('"'); break;
              case '\\': out.push_back('\\'); break;
              case '/': out.push_back('/'); break;
              case 'b': out.push_back('\b'); break;
              case 'f': out.push_back('\f'); break;
              case 'n': out.push_back('\n'); break;
              case 'r': out.push_back('\r'); break;
              case 't': out.push_back('\t'); break;
              default: out.push_back(esc); break;
            }
          }
          else
          {
            out.push_back(c);
          }
        }
        Check(false, "JSON parse error: unterminated string");
        return out;
      }

      int ParseInt()
      {
        SkipWs();
        const size_t start = pos;
        if (pos < src.size() && (src[pos] == '-' || src[pos] == '+'))
          pos++;
        while (pos < src.size() && isdigit(static_cast<unsigned char>(src[pos])))
          pos++;
        Check(pos > start, "JSON parse error: expected integer");
        return ParseIntTokenStrict(src.substr(start, pos - start), "JSON integer");
      }

      void SkipValue()
      {
        const char c = Peek();
        if (c == '"')
        {
          (void)ParseString();
          return;
        }
        if (c == '{')
        {
          Expect('{');
          if (Peek() == '}')
          {
            Expect('}');
            return;
          }
          for (;;)
          {
            (void)ParseString();
            Expect(':');
            SkipValue();
            if (Peek() == ',')
              Expect(',');
            else
              break;
          }
          Expect('}');
          return;
        }
        if (c == '[')
        {
          Expect('[');
          if (Peek() == ']')
          {
            Expect(']');
            return;
          }
          for (;;)
          {
            SkipValue();
            if (Peek() == ',')
              Expect(',');
            else
              break;
          }
          Expect(']');
          return;
        }
        const size_t start = pos;
        while (pos < src.size() &&
               src[pos] != ',' && src[pos] != '}' && src[pos] != ']' &&
               ! isspace(static_cast<unsigned char>(src[pos])))
        {
          pos++;
        }
        Check(pos > start, "JSON parse error: unexpected token");
      }

      WorldConstraint ParseConstraintObject()
      {
        Expect('{');
        string kind;
        string seat;
        string suit;
        string rank;
        string handType;
        bool hasValue = false;
        int value = 0;

        if (Peek() != '}')
        {
          for (;;)
          {
            const string key = ParseString();
            Expect(':');
            if (key == "kind" || key == "type")
              kind = ParseString();
            else if (key == "seat")
              seat = ParseString();
            else if (key == "suit")
              suit = ParseString();
            else if (key == "rank")
              rank = ParseString();
            else if (key == "hand_type" || key == "handType")
              handType = ParseString();
            else if (key == "value" || key == "length" || key == "hcp")
            {
              value = ParseInt();
              hasValue = true;
            }
            else
            {
              SkipValue();
            }

            if (Peek() == ',')
              Expect(',');
            else
              break;
          }
        }
        Expect('}');

        Check(! kind.empty(), "JSON constraint object requires 'kind'");
        const string upKind = UppercaseToken(kind);
        if (upKind == "HAS_CARD")
        {
          return WorldConstraint::HasCard(
            ParseSeatTokenStrict(seat), ParseSuitTokenStrict(suit), ParseRankTokenStrict(rank));
        }
        if (upKind == "NOT_HAS_CARD")
        {
          return WorldConstraint::NotHasCard(
            ParseSeatTokenStrict(seat), ParseSuitTokenStrict(suit), ParseRankTokenStrict(rank));
        }
        if (upKind == "MIN_LENGTH")
        {
          Check(hasValue, "JSON min_length constraint requires 'value'");
          return WorldConstraint::MinLength(
            ParseSeatTokenStrict(seat), ParseSuitTokenStrict(suit), value);
        }
        if (upKind == "MAX_LENGTH")
        {
          Check(hasValue, "JSON max_length constraint requires 'value'");
          return WorldConstraint::MaxLength(
            ParseSeatTokenStrict(seat), ParseSuitTokenStrict(suit), value);
        }
        if (upKind == "MIN_HCP")
        {
          Check(hasValue, "JSON min_hcp constraint requires 'value'");
          return WorldConstraint::MinHCP(ParseSeatTokenStrict(seat), value);
        }
        if (upKind == "MAX_HCP")
        {
          Check(hasValue, "JSON max_hcp constraint requires 'value'");
          return WorldConstraint::MaxHCP(ParseSeatTokenStrict(seat), value);
        }
        if (upKind == "BALANCED")
        {
          return WorldConstraint::Balanced(ParseSeatTokenStrict(seat));
        }
        if (upKind == "HAND_TYPE")
        {
          return WorldConstraint::HandTypeConstraint(
            ParseSeatTokenStrict(seat), ParseHandTypeTokenStrict(handType));
        }
        if (upKind == "PARTNERSHIP_MIN_LENGTH")
        {
          Check(hasValue, "JSON partnership_min_length constraint requires 'value'");
          return WorldConstraint::PartnershipMinLength(
            ParseSeatTokenStrict(seat), ParseSuitTokenStrict(suit), value);
        }
        if (upKind == "PARTNERSHIP_MAX_LENGTH")
        {
          Check(hasValue, "JSON partnership_max_length constraint requires 'value'");
          return WorldConstraint::PartnershipMaxLength(
            ParseSeatTokenStrict(seat), ParseSuitTokenStrict(suit), value);
        }
        if (upKind == "PARTNERSHIP_MIN_HCP")
        {
          Check(hasValue, "JSON partnership_min_hcp constraint requires 'value'");
          return WorldConstraint::PartnershipMinHCP(ParseSeatTokenStrict(seat), value);
        }
        if (upKind == "PARTNERSHIP_MAX_HCP")
        {
          Check(hasValue, "JSON partnership_max_hcp constraint requires 'value'");
          return WorldConstraint::PartnershipMaxHCP(ParseSeatTokenStrict(seat), value);
        }
        Check(false, string("unknown JSON constraint kind '") + kind + "'");
        return WorldConstraint();
      }

      WorldPlausibilityHint ParsePlausibilityObject()
      {
        Expect('{');
        int weight = 1;
        string label;
        bool haveConstraint = false;
        WorldConstraint constraint;

        if (Peek() != '}')
        {
          for (;;)
          {
            const string key = ParseString();
            Expect(':');
            if (key == "weight")
            {
              weight = ParseInt();
            }
            else if (key == "label")
            {
              label = ParseString();
            }
            else if (key == "constraint")
            {
              if (Peek() == '"')
                constraint = ParseAlphaMuConstraintToken(ParseString());
              else
                constraint = ParseConstraintObject();
              haveConstraint = true;
            }
            else
            {
              SkipValue();
            }
            if (Peek() == ',')
              Expect(',');
            else
              break;
          }
        }
        Expect('}');
        Check(haveConstraint, "JSON plausibility object requires 'constraint'");
        if (label.empty())
          label = ConstraintToString(constraint);
        return WorldPlausibilityHint::Prefer(constraint, weight, label);
      }
    };
  }

  WorldConstraint ParseAlphaMuConstraintToken(const string& token)
  {
    const vector<string> parts = SplitString(token, ':', false);
    Check(! parts.empty(), "constraint token should not be empty");
    const string kind = UppercaseToken(parts[0]);

    if (kind == "HAS_CARD")
    {
      Check(parts.size() == 4U,
        "has_card constraint should look like has_card:E:S:Q");
      return WorldConstraint::HasCard(
        ParseSeatTokenStrict(parts[1]),
        ParseSuitTokenStrict(parts[2]),
        ParseRankTokenStrict(parts[3]));
    }
    if (kind == "NOT_HAS_CARD")
    {
      Check(parts.size() == 4U,
        "not_has_card constraint should look like not_has_card:W:H:T");
      return WorldConstraint::NotHasCard(
        ParseSeatTokenStrict(parts[1]),
        ParseSuitTokenStrict(parts[2]),
        ParseRankTokenStrict(parts[3]));
    }
    if (kind == "MIN_LENGTH" || kind == "MAX_LENGTH")
    {
      Check(parts.size() == 4U,
        "length constraint should look like min_length:E:S:5");
      const int length = ParseIntTokenStrict(parts[3], "length constraint");
      return (kind == "MIN_LENGTH" ?
        WorldConstraint::MinLength(
          ParseSeatTokenStrict(parts[1]), ParseSuitTokenStrict(parts[2]), length) :
        WorldConstraint::MaxLength(
          ParseSeatTokenStrict(parts[1]), ParseSuitTokenStrict(parts[2]), length));
    }
    if (kind == "MIN_HCP" || kind == "MAX_HCP")
    {
      Check(parts.size() == 3U,
        "HCP constraint should look like min_hcp:E:12");
      const int hcp = ParseIntTokenStrict(parts[2], "HCP constraint");
      return (kind == "MIN_HCP" ?
        WorldConstraint::MinHCP(ParseSeatTokenStrict(parts[1]), hcp) :
        WorldConstraint::MaxHCP(ParseSeatTokenStrict(parts[1]), hcp));
    }
    if (kind == "BALANCED")
    {
      Check(parts.size() == 2U,
        "balanced constraint should look like balanced:E");
      return WorldConstraint::Balanced(ParseSeatTokenStrict(parts[1]));
    }
    if (kind == "HAND_TYPE")
    {
      Check(parts.size() == 3U,
        "hand_type constraint should look like hand_type:E:one_suiter");
      return WorldConstraint::HandTypeConstraint(
        ParseSeatTokenStrict(parts[1]), ParseHandTypeTokenStrict(parts[2]));
    }
    if (kind == "PARTNERSHIP_MIN_LENGTH" || kind == "PARTNERSHIP_MAX_LENGTH")
    {
      Check(parts.size() == 4U,
        "partnership length constraint should look like partnership_min_length:E:H:8");
      const int length = ParseIntTokenStrict(parts[3], "partnership length constraint");
      return (kind == "PARTNERSHIP_MIN_LENGTH" ?
        WorldConstraint::PartnershipMinLength(
          ParseSeatTokenStrict(parts[1]), ParseSuitTokenStrict(parts[2]), length) :
        WorldConstraint::PartnershipMaxLength(
          ParseSeatTokenStrict(parts[1]), ParseSuitTokenStrict(parts[2]), length));
    }
    if (kind == "PARTNERSHIP_MIN_HCP" || kind == "PARTNERSHIP_MAX_HCP")
    {
      Check(parts.size() == 3U,
        "partnership HCP constraint should look like partnership_min_hcp:E:20");
      const int hcp = ParseIntTokenStrict(parts[2], "partnership HCP constraint");
      return (kind == "PARTNERSHIP_MIN_HCP" ?
        WorldConstraint::PartnershipMinHCP(ParseSeatTokenStrict(parts[1]), hcp) :
        WorldConstraint::PartnershipMaxHCP(ParseSeatTokenStrict(parts[1]), hcp));
    }

    Check(false, string("unknown constraint token kind ") + parts[0]);
    return WorldConstraint();
  }

  WorldPlausibilityHint ParseAlphaMuPlausibilityToken(const string& token)
  {
    const vector<string> parts = SplitString(token, '|', false);
    Check(parts.size() == 2U || parts.size() == 3U,
      "plausibility hints should look like weight|constraint or weight|constraint|label");
    const int weight = ParseIntTokenStrict(parts[0], "plausibility hint weight");
    const WorldConstraint constraint = ParseAlphaMuConstraintToken(parts[1]);
    const string label = (parts.size() == 3U ? parts[2] : ConstraintToString(constraint));
    return WorldPlausibilityHint::Prefer(constraint, weight, label);
  }

  void LoadAlphaMuConstraintsJSON(
    const string& filePath,
    vector<WorldConstraint>& constraintsOut,
    vector<WorldPlausibilityHint>& hintsOut)
  {
    ifstream fin(filePath.c_str());
    Check(fin.is_open(), string("could not open constraints JSON file ") + filePath);
    ostringstream buffer;
    buffer << fin.rdbuf();
    const string content = buffer.str();

    MiniJsonParser parser(content);
    parser.Expect('{');
    if (parser.Peek() != '}')
    {
      for (;;)
      {
        const string key = parser.ParseString();
        parser.Expect(':');
        if (key == "constraints" || key == "bidding_constraints")
        {
          parser.Expect('[');
          if (parser.Peek() != ']')
          {
            for (;;)
            {
              if (parser.Peek() == '"')
                constraintsOut.push_back(ParseAlphaMuConstraintToken(parser.ParseString()));
              else
                constraintsOut.push_back(parser.ParseConstraintObject());
              if (parser.Peek() == ',')
                parser.Expect(',');
              else
                break;
            }
          }
          parser.Expect(']');
        }
        else if (key == "plausibility" || key == "plausibility_hints")
        {
          parser.Expect('[');
          if (parser.Peek() != ']')
          {
            for (;;)
            {
              if (parser.Peek() == '"')
                hintsOut.push_back(ParseAlphaMuPlausibilityToken(parser.ParseString()));
              else
                hintsOut.push_back(parser.ParsePlausibilityObject());
              if (parser.Peek() == ',')
                parser.Expect(',');
              else
                break;
            }
          }
          parser.Expect(']');
        }
        else
        {
          parser.SkipValue();
        }
        if (parser.Peek() == ',')
          parser.Expect(',');
        else
          break;
      }
    }
    parser.Expect('}');
  }

  string FormatAlphaMuSolveResultJSON(const AlphaMuSolveResult& result)
  {
    ostringstream oss;
    oss.setf(ios::fixed);

    oss << "{\n";
    oss << "  \"valid\": " << (result.valid ? "true" : "false") << ",\n";
    oss << "  \"chosen_move\": "
        << (result.valid ? JsonEscape(CardToken(result.chosenMove)) : "null") << ",\n";
    oss << "  \"contract\": {\n";
    oss << "    \"level\": " << result.contractLevel << ",\n";
    oss << "    \"trump\": " << JsonEscape(ContractTrumpName(result.contractTrumpSuit)) << ",\n";
    oss << "    \"declarer\": " << JsonEscape(SeatName(result.declarerSeat)) << ",\n";
    oss << "    \"leader\": " << JsonEscape(SeatName(result.leaderSeat)) << "\n";
    oss << "  },\n";
    oss << "  \"decision_point\": {\n";
    oss << "    \"player\": " << JsonEscape(SeatName(result.playerToMove)) << ",\n";
    oss << "    \"side\": " << JsonEscape(result.decisionOnDeclarerSide ? "declarer" : "defender") << ",\n";
    oss << "    \"prefix_cards\": " << result.prefixPlayLength << ",\n";
    oss << "    \"full_play_cards\": " << result.fullPlayLength << "\n";
    oss << "  },\n";
    oss << "  \"objective\": {\n";
    oss << "    \"mode\": " << JsonEscape(AlphaMuObjectiveName(result.objective)) << ",\n";
    oss << "    \"target_tricks\": " << result.contractTargetTricks << ",\n";
    oss << "    \"decision_policy\": " << JsonEscape(AlphaMuDecisionPolicyName(result.appliedDecisionPolicy)) << "\n";
    oss << "  },\n";
    oss << "  \"search\": {\n";
    oss << "    \"depth_tricks\": " << result.depthSearched << ",\n";
    oss << "    \"mu\": " << setprecision(6) << result.rootFront.Mu() << ",\n";
    oss << "    \"chosen_weighted_score\": " << setprecision(6)
        << (result.hasChosenMoveWeightedScore ? result.chosenMoveWeightedScore : result.rootFront.Mu()) << ",\n";
    oss << "    \"root_vectors\": " << result.rootFront.vectors.size() << ",\n";
    oss << "    \"nodes\": " << result.searchNodes << ",\n";
    oss << "    \"dds_leaf_calls\": " << result.ddsLeafCalls << ",\n";
    oss << "    \"tt_probes\": " << result.ttProbes << ",\n";
    oss << "    \"tt_hits\": " << result.ttHits << ",\n";
    oss << "    \"tt_stores\": " << result.ttStores << ",\n";
    oss << "    \"equivalent_collapsed\": " << result.bridgeSearchStats.equivalentMovesCollapsed << "\n";
    oss << "  },\n";
    oss << "  \"worlds\": {\n";
    oss << "    \"raw\": " << result.worldCount << ",\n";
    oss << "    \"surviving\": " << result.survivingWorldCount << ",\n";
    oss << "    \"valid_root_worlds\": " << result.rootReport.validWorlds.PopCount() << ",\n";
    oss << "    \"useful_root_worlds\": " << result.rootReport.usefulWorlds.PopCount() << ",\n";
    oss << "    \"active_indices\": [";
    for (size_t i = 0U; i < result.activeWorldIndices.size(); i++)
    {
      if (i > 0U) oss << ", ";
      oss << result.activeWorldIndices[i];
    }
    oss << "]\n";
    oss << "  },\n";
    oss << "  \"timing_seconds\": {\n";
    oss << setprecision(6);
    oss << "    \"total\": " << result.totalSeconds << ",\n";
    oss << "    \"world_gen\": " << result.worldGenerationSeconds << ",\n";
    oss << "    \"search\": " << result.searchSeconds << ",\n";
    oss << "    \"bridge_search\": " << max(0.0, result.searchSeconds - result.ddsLeafSeconds) << ",\n";
    oss << "    \"dds_leaves\": " << result.ddsLeafSeconds << "\n";
    oss << "  },\n";
    oss << "  \"comparison\": {\n";
    oss << "    \"actual_played_move\": "
        << (result.hasActualPlayedMove ? JsonEscape(CardToken(result.actualPlayedMove)) : "null") << ",\n";
    oss << "    \"actual_move_mu\": ";
    if (result.hasActualMoveMu)
      oss << setprecision(6) << result.actualMoveMu;
    else
      oss << "null";
    oss << ",\n";
    oss << "    \"actual_move_dds_score\": ";
    if (result.hasActualMoveDDSScore)
      oss << result.actualMoveDDSScore;
    else
      oss << "null";
    oss << ",\n";
    oss << "    \"chosen_move_dds_score\": ";
    if (result.hasChosenMoveDDSScore)
      oss << result.chosenMoveDDSScore;
    else
      oss << "null";
    oss << ",\n";
    oss << "    \"dds_best_move\": "
        << (result.hasDDSBestMove ? JsonEscape(CardToken(result.ddsBestMove)) : "null") << ",\n";
    oss << "    \"dds_best_score\": ";
    if (result.hasDDSBestMove)
      oss << result.ddsBestScore;
    else
      oss << "null";
    oss << "\n";
    oss << "  },\n";
    oss << "  \"candidate_moves\": [\n";
    for (size_t i = 0U; i < result.rootReport.children.size(); i++)
    {
      const BridgeRootChildReport& ch = result.rootReport.children[i];
      oss << "    {\n";
      oss << "      \"move\": " << JsonEscape(CardToken(ch.move)) << ",\n";
      oss << "      \"mu\": " << setprecision(6) << ch.mu << ",\n";
      oss << "      \"vectors\": " << ch.front.vectors.size() << ",\n";
      oss << "      \"valid_worlds\": " << ch.validWorlds.PopCount() << ",\n";
      oss << "      \"search_nodes\": " << ch.searchNodes << ",\n";
      oss << "      \"dds_leaf_calls\": " << ch.ddsLeafCalls << "\n";
      oss << "    }" << (i + 1U < result.rootReport.children.size() ? "," : "") << "\n";
    }
    oss << "  ]\n";
    oss << "}";
    return oss.str();
  }

  string FormatAlphaMuSolveResultsJSON(const vector<AlphaMuSolveResult>& results)
  {
    ostringstream oss;
    oss << "[\n";
    for (size_t i = 0U; i < results.size(); i++)
    {
      oss << FormatAlphaMuSolveResultJSON(results[i]);
      if (i + 1U < results.size())
        oss << ",";
      oss << "\n";
    }
    oss << "]";
    return oss.str();
  }

  string FormatExactPlayLineResultJSON(const ExactPlayLineResult& result)
  {
    ostringstream oss;
    oss.setf(ios::fixed);
    oss << "{\n";
    oss << "  \"valid\": " << (result.valid ? "true" : "false") << ",\n";
    oss << "  \"board_label\": " << JsonEscape(result.boardLabel) << ",\n";
    oss << "  \"contract\": {\n";
    oss << "    \"level\": " << result.contractLevel << ",\n";
    oss << "    \"trump\": " << JsonEscape(ContractTrumpName(result.contractTrumpSuit)) << ",\n";
    oss << "    \"declarer\": " << JsonEscape(SeatName(result.declarerSeat)) << "\n";
    oss << "  },\n";
    oss << "  \"prefix_cards\": " << result.prefixPlayLength << ",\n";
    oss << "  \"player_to_move\": " << JsonEscape(SeatName(result.playerToMove)) << ",\n";
    oss << "  \"projected_declarer_tricks\": " << result.projectedDeclarerTricks << ",\n";
    oss << "  \"target_tricks\": " << result.targetTricks << ",\n";
    oss << "  \"makes_contract\": " << (result.makesContract ? "true" : "false") << ",\n";
    oss << "  \"total_seconds\": " << setprecision(6) << result.totalSeconds << ",\n";
    oss << "  \"line\": [\n";
    for (size_t i = 0U; i < result.line.size(); i++)
    {
      oss << "    {\"player\": " << JsonEscape(SeatName(result.line[i].player))
          << ", \"move\": " << JsonEscape(CardToken(result.line[i].move))
          << ", \"projected_tricks\": " << result.line[i].projectedDeclarerTricks
          << "}" << (i + 1U < result.line.size() ? "," : "") << "\n";
    }
    oss << "  ]\n";
    oss << "}";
    return oss.str();
  }
}

