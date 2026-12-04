/**
 * @file alpha_mu_main.cpp
 * @brief Standalone production CLI for the Alpha-Mu incomplete-information
 *        bridge post-mortem analyzer (`build/alpha_mu`).
 *
 * Completely decoupled from `test/alpha_mu_tests.cpp` and test harnesses.
 * Supports single-board and multi-board PBN analysis, contract-target and
 * exact-tricks objectives, external auction/inference constraints (CLI tokens
 * or JSON), and human-readable or RFC 8259 JSON output (`--json`).
 *
 * Copyright 2026 by David Jenkins.  All rights reserved.
 */

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "../include/alpha_mu/api.h"

using namespace std;
using namespace alpha_mu;

namespace
{
  const char * const kVersion = "alpha_mu 2.10.0-m1max (Phase 6)";

  void CheckArg(const bool cond, const string& msg)
  {
    if (! cond)
      throw runtime_error(msg);
  }

  string Upper(const string& s)
  {
    string out(s);
    for (size_t i = 0U; i < out.size(); i++)
      out[i] = static_cast<char>(toupper(static_cast<unsigned char>(out[i])));
    return out;
  }

  bool TryParseInt(const char * text, int& out)
  {
    if (text == nullptr || *text == '\0')
      return false;
    try
    {
      const string raw(text);
      size_t used = 0U;
      out = stoi(raw, &used);
      return used == raw.size();
    }
    catch (const exception&)
    {
      return false;
    }
  }

  bool TryParseDouble(const char * text, double& out)
  {
    if (text == nullptr || *text == '\0')
      return false;
    char * end = nullptr;
    out = strtod(text, &end);
    return end != nullptr && *end == '\0';
  }

  int ParseSeat(const string& text)
  {
    const string u = Upper(text);
    CheckArg(u.size() == 1U, "seat should be N, E, S, or W");
    switch (u[0])
    {
      case 'N': return 0;
      case 'E': return 1;
      case 'S': return 2;
      case 'W': return 3;
      default:
        CheckArg(false, string("unknown seat '") + text + "'");
        return 0;
    }
  }

  int ParseTrump(const string& text)
  {
    const string u = Upper(text);
    if (u == "S" || u == "SPADES") return 0;
    if (u == "H" || u == "HEARTS") return 1;
    if (u == "D" || u == "DIAMONDS") return 2;
    if (u == "C" || u == "CLUBS") return 3;
    if (u == "N" || u == "NT" || u == "NOTRUMP") return 4;
    CheckArg(false, string("unknown trump '") + text + "'");
    return 4;
  }

  AlphaMuObjective ParseObjective(const string& text)
  {
    const string u = Upper(text);
    if (u == "EXACT" || u == "EXACT_TRICKS" || u == "TRICKS")
      return ALPHA_MU_OBJECTIVE_EXACT_TRICKS;
    if (u == "CONTRACT" || u == "CONTRACT_TARGET" || u == "IMP" || u == "IMPS")
      return ALPHA_MU_OBJECTIVE_CONTRACT_TARGET;
    CheckArg(false, string("unknown objective '") + text + "' (use exact|contract)");
    return ALPHA_MU_OBJECTIVE_EXACT_TRICKS;
  }

  AlphaMuSamplingPolicy ParseSampling(const string& text)
  {
    const string u = Upper(text);
    if (u == "AUTO") return ALPHA_MU_SAMPLING_AUTO;
    if (u == "CANONICAL" || u == "HASH" || u == "HASH_STRIDE")
      return ALPHA_MU_SAMPLING_CANONICAL;
    if (u == "STRATIFIED") return ALPHA_MU_SAMPLING_STRATIFIED;
    CheckArg(false, string("unknown sampling policy '") + text + "'");
    return ALPHA_MU_SAMPLING_AUTO;
  }

  AlphaMuDecisionPolicy ParseDecisionPolicy(const string& text)
  {
    const string u = Upper(text);
    if (u == "MU") return ALPHA_MU_DECISION_POLICY_MU;
    if (u == "WEIGHTED" || u == "PLAUSIBILITY") return ALPHA_MU_DECISION_POLICY_WEIGHTED;
    CheckArg(false, string("unknown decision policy '") + text + "'");
    return ALPHA_MU_DECISION_POLICY_MU;
  }

  void PrintUsage()
  {
    cout
      << kVersion << "\n"
      << "Usage:\n"
      << "  alpha_mu analyze <pbn-file> [options]\n"
      << "  alpha_mu pbn_recommend --file <pbn-file> [--board N] [--json]\n"
      << "  alpha_mu decision --deal <PBN> --declarer <N|E|S|W> --trump <S|H|D|C|NT> [options]\n"
      << "  alpha_mu --help | --version\n\n"
      << "Common options:\n"
      << "  --board <N>                 1-based board index in PBN file (default: 1)\n"
      << "  --all                       Analyze all boards in a multi-board PBN file\n"
      << "  --prefix-cards <N>          Number of played cards before decision point\n"
      << "  --depth <N>                 Search depth in tricks (default: 2)\n"
      << "  --worlds <N>                Max sampled worlds, 1..256 (default: 64)\n"
      << "  --time <seconds>            Iterative-deepening time budget (0 = fixed depth)\n"
      << "  --objective <exact|contract> Scoring objective (default: exact)\n"
      << "  --target <N>                Contract target tricks (overrides contract level)\n"
      << "  --workers <N>               Worker threads (default: 8 M1 Max P-cores)\n"
      << "  --seed <N>                  Deterministic sampling seed (default: 42)\n"
      << "  --sampling-policy <auto|canonical|stratified>\n"
      << "  --decision-policy <mu|weighted>\n"
      << "  --constraint <token>        Repeatable inference constraint (e.g. min_hcp:E:12)\n"
      << "  --plausibility <token>      Repeatable plausibility hint (e.g. 3|has_card:E:S:Q)\n"
      << "  --constraints-json <file>   Load constraints and plausibility hints from JSON\n"
      << "  --json                      Emit structured RFC 8259 JSON report to stdout\n";
  }

  int RunAnalyze(const int argc, char ** argv)
  {
    CheckArg(argc >= 3, "analyze mode requires a PBN file path");
    string filePath;
    int startIdx = 2;
    if (strcmp(argv[2], "--file") == 0)
    {
      CheckArg(argc >= 4, "--file requires a path");
      filePath = argv[3];
      startIdx = 4;
    }
    else
    {
      filePath = argv[2];
      startIdx = 3;
    }

    int boardNumber = 1;
    bool allBoards = false;
    bool jsonOut = false;

    AlphaMuDecisionPointRequest baseReq;
    baseReq.depth = 2;
    baseReq.maxWorlds = 64U;
    baseReq.maxWorkers = 8;

    for (int i = startIdx; i < argc; i++)
    {
      const string flag(argv[i]);
      if (flag == "--json")
      {
        jsonOut = true;
        continue;
      }
      if (flag == "--all")
      {
        allBoards = true;
        continue;
      }
      CheckArg(i + 1 < argc, string("option ") + flag + " requires a value");
      const char * val = argv[++i];

      if (flag == "--board")
      {
        CheckArg(TryParseInt(val, boardNumber) && boardNumber >= 1,
          "--board must be a positive integer");
      }
      else if (flag == "--prefix-cards")
      {
        CheckArg(TryParseInt(val, baseReq.prefixCards) && baseReq.prefixCards >= 0,
          "--prefix-cards must be a non-negative integer");
      }
      else if (flag == "--depth")
      {
        CheckArg(TryParseInt(val, baseReq.depth) && baseReq.depth >= 0,
          "--depth must be a non-negative integer");
      }
      else if (flag == "--worlds" || flag == "--max-worlds")
      {
        int w = 0;
        CheckArg(TryParseInt(val, w) && w >= 1 &&
                 static_cast<unsigned>(w) <= kMaxAlphaMuWorlds,
          "--worlds must be in [1, 256]");
        baseReq.maxWorlds = static_cast<unsigned>(w);
      }
      else if (flag == "--time")
      {
        CheckArg(TryParseDouble(val, baseReq.timeBudgetSeconds) &&
                 baseReq.timeBudgetSeconds >= 0.0,
          "--time must be a non-negative number");
      }
      else if (flag == "--objective")
      {
        baseReq.objective = ParseObjective(val);
      }
      else if (flag == "--target")
      {
        CheckArg(TryParseInt(val, baseReq.contractTargetTricks) &&
                 baseReq.contractTargetTricks >= 0,
          "--target must be a non-negative integer");
      }
      else if (flag == "--workers")
      {
        CheckArg(TryParseInt(val, baseReq.maxWorkers) && baseReq.maxWorkers >= 0,
          "--workers must be a non-negative integer");
      }
      else if (flag == "--seed")
      {
        int s = 0;
        CheckArg(TryParseInt(val, s) && s >= 0, "--seed must be non-negative");
        baseReq.samplingSeed = static_cast<unsigned>(s);
      }
      else if (flag == "--sampling-policy")
      {
        baseReq.samplingPolicy = ParseSampling(val);
      }
      else if (flag == "--decision-policy")
      {
        baseReq.decisionPolicy = ParseDecisionPolicy(val);
      }
      else if (flag == "--constraint")
      {
        baseReq.informationOverrides.biddingConstraints.push_back(
          ParseAlphaMuConstraintToken(val));
      }
      else if (flag == "--plausibility")
      {
        baseReq.informationOverrides.plausibilityHints.push_back(
          ParseAlphaMuPlausibilityToken(val));
      }
      else if (flag == "--constraints-json")
      {
        LoadAlphaMuConstraintsJSON(
          val,
          baseReq.informationOverrides.biddingConstraints,
          baseReq.informationOverrides.plausibilityHints);
      }
      else
      {
        CheckArg(false, string("unknown option ") + flag);
      }
    }

    baseReq.quietConsole = jsonOut;
    const vector<PBNBoardRecord> boards = LoadPBNBoardRecords(filePath);

    vector<size_t> selected;
    if (allBoards)
    {
      for (size_t b = 0U; b < boards.size(); b++)
        selected.push_back(b);
    }
    else
    {
      CheckArg(static_cast<size_t>(boardNumber) <= boards.size(),
        string("requested --board ") + to_string(boardNumber) +
        " but PBN file contains only " + to_string(boards.size()) + " board(s)");
      selected.push_back(static_cast<size_t>(boardNumber - 1));
    }

    vector<AlphaMuSolveResult> results;
    results.reserve(selected.size());
    for (size_t idx = 0U; idx < selected.size(); idx++)
    {
      const PBNBoardRecord& brd = boards[selected[idx]];
      AlphaMuDecisionPointRequest req(baseReq);
      req.deal = brd.deal;
      req.declarerSeat = brd.declarerSeat;
      req.contractLevel = brd.contractLevel;
      req.playHistory = brd.playHistory;
      if (req.prefixCards < 0)
        req.prefixCards = static_cast<int>(brd.playHistory.size());

      const AlphaMuSolveResult res = SolveAlphaMuDecisionPoint(req);
      results.push_back(res);
      if (! jsonOut)
      {
        if (selected.size() > 1U)
        {
          cout << "\n--- Board "
               << (brd.boardLabel.empty() ? to_string(selected[idx] + 1U) : brd.boardLabel)
               << " ---\n";
        }
        ReportAlphaMuSolveResult(res);
      }
    }

    if (jsonOut)
    {
      if (allBoards || results.size() > 1U)
        cout << FormatAlphaMuSolveResultsJSON(results) << "\n";
      else
        cout << FormatAlphaMuSolveResultJSON(results[0]) << "\n";
    }
    return 0;
  }

  int RunPBNRecommend(const int argc, char ** argv)
  {
    string filePath;
    int boardNumber = 1;
    bool jsonOut = false;

    for (int i = 2; i < argc; i++)
    {
      const string flag(argv[i]);
      if (flag == "--json")
      {
        jsonOut = true;
        continue;
      }
      CheckArg(i + 1 < argc, string("option ") + flag + " requires a value");
      const char * val = argv[++i];
      if (flag == "--file")
        filePath = val;
      else if (flag == "--board")
        CheckArg(TryParseInt(val, boardNumber) && boardNumber >= 1,
          "--board must be a positive integer");
      else
        CheckArg(false, string("unknown pbn_recommend option ") + flag);
    }
    CheckArg(! filePath.empty(), "pbn_recommend requires --file <path>");

    const vector<PBNBoardRecord> boards = LoadPBNBoardRecords(filePath);
    CheckArg(static_cast<size_t>(boardNumber) <= boards.size(),
      "requested --board out of range");

    const ExactPlayLineResult res = RecommendExactPlayLine(boards[static_cast<size_t>(boardNumber - 1)]);
    if (jsonOut)
      cout << FormatExactPlayLineResultJSON(res) << "\n";
    else
      ReportExactPlayLineResult(res);
    return 0;
  }

  int RunDecision(const int argc, char ** argv)
  {
    AlphaMuDecisionPointRequest req;
    req.depth = 2;
    req.maxWorlds = 64U;
    req.maxWorkers = 8;

    bool haveDeal = false;
    bool haveDeclarer = false;
    bool haveTrump = false;
    bool jsonOut = false;
    string playCards;
    int explicitPlayCount = -1;

    for (int i = 2; i < argc; i++)
    {
      const string flag(argv[i]);
      if (flag == "--json")
      {
        jsonOut = true;
        continue;
      }
      CheckArg(i + 1 < argc, string("option ") + flag + " requires a value");
      const char * val = argv[++i];

      if (flag == "--deal")
      {
        const string dealStr(val);
        CheckArg(dealStr.size() < sizeof(req.deal.remainCards),
          "--deal string too long");
        strncpy(req.deal.remainCards, dealStr.c_str(), sizeof(req.deal.remainCards) - 1U);
        req.deal.remainCards[sizeof(req.deal.remainCards) - 1U] = '\0';
        haveDeal = true;
      }
      else if (flag == "--declarer")
      {
        req.declarerSeat = ParseSeat(val);
        haveDeclarer = true;
      }
      else if (flag == "--trump")
      {
        req.deal.trump = ParseTrump(val);
        haveTrump = true;
      }
      else if (flag == "--contract-level")
      {
        CheckArg(TryParseInt(val, req.contractLevel) &&
                 req.contractLevel >= 1 && req.contractLevel <= 7,
          "--contract-level must be in [1, 7]");
      }
      else if (flag == "--play-cards")
      {
        playCards = val;
      }
      else if (flag == "--play-count")
      {
        CheckArg(TryParseInt(val, explicitPlayCount) && explicitPlayCount >= 0,
          "--play-count must be non-negative");
      }
      else if (flag == "--prefix-cards")
      {
        CheckArg(TryParseInt(val, req.prefixCards) && req.prefixCards >= 0,
          "--prefix-cards must be non-negative");
      }
      else if (flag == "--depth")
      {
        CheckArg(TryParseInt(val, req.depth) && req.depth >= 0,
          "--depth must be non-negative");
      }
      else if (flag == "--worlds" || flag == "--max-worlds")
      {
        int w = 0;
        CheckArg(TryParseInt(val, w) && w >= 1 &&
                 static_cast<unsigned>(w) <= kMaxAlphaMuWorlds,
          "--worlds must be in [1, 256]");
        req.maxWorlds = static_cast<unsigned>(w);
      }
      else if (flag == "--time")
      {
        CheckArg(TryParseDouble(val, req.timeBudgetSeconds) &&
                 req.timeBudgetSeconds >= 0.0,
          "--time must be non-negative");
      }
      else if (flag == "--objective")
      {
        req.objective = ParseObjective(val);
      }
      else if (flag == "--target")
      {
        CheckArg(TryParseInt(val, req.contractTargetTricks) &&
                 req.contractTargetTricks >= 0,
          "--target must be non-negative");
      }
      else if (flag == "--workers")
      {
        CheckArg(TryParseInt(val, req.maxWorkers) && req.maxWorkers >= 0,
          "--workers must be non-negative");
      }
      else if (flag == "--seed")
      {
        int s = 0;
        CheckArg(TryParseInt(val, s) && s >= 0, "--seed must be non-negative");
        req.samplingSeed = static_cast<unsigned>(s);
      }
      else if (flag == "--sampling-policy")
      {
        req.samplingPolicy = ParseSampling(val);
      }
      else if (flag == "--decision-policy")
      {
        req.decisionPolicy = ParseDecisionPolicy(val);
      }
      else if (flag == "--constraint")
      {
        req.informationOverrides.biddingConstraints.push_back(
          ParseAlphaMuConstraintToken(val));
      }
      else if (flag == "--plausibility")
      {
        req.informationOverrides.plausibilityHints.push_back(
          ParseAlphaMuPlausibilityToken(val));
      }
      else if (flag == "--constraints-json")
      {
        LoadAlphaMuConstraintsJSON(
          val,
          req.informationOverrides.biddingConstraints,
          req.informationOverrides.plausibilityHints);
      }
      else
      {
        CheckArg(false, string("unknown decision option ") + flag);
      }
    }

    CheckArg(haveDeal && haveDeclarer && haveTrump,
      "decision mode requires --deal, --declarer, and --trump");
    ValidateFullDealPBN(req.deal, "decision --deal");
    req.deal.first = (req.declarerSeat + 1) % 4;
    req.quietConsole = jsonOut;

    playTracePBN play;
    memset(&play, 0, sizeof(play));
    if (! playCards.empty())
    {
      CheckArg(playCards.size() % 2U == 0U,
        "--play-cards must consist of suit/rank pairs");
      const int inferred = static_cast<int>(playCards.size() / 2U);
      play.number = (explicitPlayCount >= 0 ? explicitPlayCount : inferred);
      CheckArg(play.number <= inferred && playCards.size() < sizeof(play.cards),
        "--play-count / --play-cards invalid");
      strcpy(play.cards, playCards.c_str());
    }
    req.playHistory = ParsePBNPlayHistory(
      play, req.deal.first, (req.deal.trump == 4 ? -1 : req.deal.trump));

    const AlphaMuSolveResult res = SolveAlphaMuDecisionPoint(req);
    if (jsonOut)
      cout << FormatAlphaMuSolveResultJSON(res) << "\n";
    else
      ReportAlphaMuSolveResult(res);
    return 0;
  }
}

int main(int argc, char ** argv)
{
  try
  {
    if (argc < 2)
    {
      PrintUsage();
      return 1;
    }

    const string mode(argv[1]);
    if (mode == "--help" || mode == "-h" || mode == "help")
    {
      PrintUsage();
      return 0;
    }
    if (mode == "--version" || mode == "-v")
    {
      cout << kVersion << "\n";
      return 0;
    }
    if (mode == "analyze")
      return RunAnalyze(argc, argv);
    if (mode == "pbn_recommend")
      return RunPBNRecommend(argc, argv);
    if (mode == "decision")
      return RunDecision(argc, argv);

    cerr << "alpha_mu: unknown mode '" << mode << "'. Run 'alpha_mu --help'.\n";
    return 1;
  }
  catch (const exception& ex)
  {
    cerr << "alpha_mu: error: " << ex.what() << "\n";
    return 1;
  }
}

