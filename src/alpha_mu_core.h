/**
 * @file alpha_mu_core.h
 * @brief Shared data structures and callable entry points for the alpha-mu solver.
 *
 * This implementation follows the two-paper alpha-mu line described in
 * `docs/alpha-mu.md` and `docs/action-plan.md`. The first paper contributes the
 * imperfect-information search model over sampled possible worlds using outcome
 * vectors, Pareto fronts, Max-node union, and Min-node product/min backup. The
 * later optimization paper contributes useful-world maintenance, world cuts,
 * cut-on-win, optimistic completion of impossible worlds, deep alpha cuts, and
 * related implementation refinements.
 *
 * This header intentionally exposes both the paper-faithful toy search and the
 * bridge-specific scaffolding that feeds DDS perfect-information leaves into the
 * same front-based search semantics.
 */

#ifndef DDS_TEST_ALPHA_MU_CORE_H
#define DDS_TEST_ALPHA_MU_CORE_H

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "../include/dll.h"
#include "../include/alpha_mu/api.h"

#ifdef __APPLE__
  #include <os/lock.h>
#endif

#if __cplusplus >= 201703L
  #define ALPHA_MU_NODISCARD [[nodiscard]]
#else
  #define ALPHA_MU_NODISCARD
#endif

namespace alpha_mu
{
  namespace chrono = std::chrono;

  /** @brief Lightweight unfair lock on macOS (~8 ns uncontended, TSan-tracked) with std::mutex fallback. */
  class AlphaMuSpinLock
  {
  public:
    AlphaMuSpinLock()
#ifdef __APPLE__
      : lock_(OS_UNFAIR_LOCK_INIT)
#else
      : lock_()
#endif
    {
    }

    AlphaMuSpinLock(const AlphaMuSpinLock&) = delete;
    AlphaMuSpinLock& operator=(const AlphaMuSpinLock&) = delete;

    void lock()
    {
#ifdef __APPLE__
      os_unfair_lock_lock(&lock_);
#else
      lock_.lock();
#endif
    }

    void unlock()
    {
#ifdef __APPLE__
      os_unfair_lock_unlock(&lock_);
#else
      lock_.unlock();
#endif
    }

  private:
#ifdef __APPLE__
    os_unfair_lock lock_;
#else
    std::mutex lock_;
#endif
  };

  using std::find;
  using std::istringstream;
  using std::map;
  using std::max;
  using std::min;
  using std::mt19937_64;
  using std::ostringstream;
  using std::runtime_error;
  using std::set;
  using std::size_t;
  using std::sort;
  using std::stable_sort;
  using std::string;
  using std::vector;


  /** @brief Node role in the small paper-faithful toy search harness. */
  enum ToyNodeType
  {
    TOY_LEAF = 0,
    TOY_MAX = 1,
    TOY_MIN = 2
  };


  /**
   * @brief Minimal game tree node used to exercise paper semantics in isolation.
   *
   * The toy tree lets alpha-mu test non-locality, early cut, cut-on-win,
   * deep alpha cuts, transposition-table behavior, and root cut without bridge
   * move-generation noise.
   */
  struct ToyNode
  {
    string name;
    ToyNodeType type;
    ParetoFront leafFront;
    OutcomeVector optimisticValues;
    vector<const ToyNode *> children;
    vector<WorldMask> childWorlds;

    ToyNode(
      const string& nameArg,
      const ToyNodeType typeArg,
      const unsigned worldCount) :
      name(nameArg),
      type(typeArg),
      leafFront(worldCount),
      optimisticValues(worldCount),
      children(),
      childWorlds()
    {
    }
  };


  /** @brief Counters for the paper-level search mechanics exercised in a run. */
  struct SearchStats
  {
    int nodesVisited;
    int earlyCuts;
    int deepAlphaCuts;
    int optimisticCompletions;
    int ttHits;
    int ttStores;
    int rootCuts;
    int cutOnWinCuts;
    int usefulWorldUpdates;
    int leafWorldEvaluations;
    int worldCutsZero;
    int worldCutsSingle;
    vector<string> visitOrder;

    SearchStats() :
      nodesVisited(0),
      earlyCuts(0),
      deepAlphaCuts(0),
      optimisticCompletions(0),
      ttHits(0),
      ttStores(0),
      rootCuts(0),
      cutOnWinCuts(0),
      usefulWorldUpdates(0),
      leafWorldEvaluations(0),
      worldCutsZero(0),
      worldCutsSingle(0),
      visitOrder()
    {
    }
  };


  /** @brief Exact transposition-table payload for a previously solved front. */
  struct TTEntry
  {
    ParetoFront front;

    explicit TTEntry(const unsigned worldCount = 0) :
      front(worldCount)
    {
    }

    explicit TTEntry(const ParetoFront& frontArg) :
      front(frontArg)
    {
    }
  };


  /**
   * @brief Toy-search transposition table keyed by node, depth, and useful worlds.
   *
   * Only exact fronts are stored, mirroring the paper's preference to avoid
   * mixing partial front information into reuse.
   */
  struct TranspositionTable
  {
    map<string, TTEntry> entries;

    ALPHA_MU_NODISCARD bool Lookup(const string& key, ParetoFront& front) const
    {
      const auto it = entries.find(key);
      if (it == entries.end())
        return false;

      front = it->second.front;
      return true;
    }

    void Store(const string& key, const ParetoFront& front)
    {
      entries[key] = TTEntry(front);
    }
  };


  /** @brief Result of iterative deepening in Max-move horizon. */
  struct IterativeResult
  {
    ParetoFront front;
    int depthReached;
    bool rootCutTriggered;
    vector<SearchStats> statsPerDepth;

    explicit IterativeResult(const unsigned worldCount) :
      front(worldCount),
      depthReached(0),
      rootCutTriggered(false),
      statsPerDepth()
    {
    }
  };


  /**
   * @brief Owning wrapper for parsed DDS hand-file arrays.
   *
   * The benchmark and comparison modes use the legacy C parsing helpers from the
   * test harness; this wrapper gives them a single RAII-managed lifetime.
   */
  struct HandFileData
  {
    int number;
    bool GIBmode;
    int * dealerList;
    int * vulList;
    dealPBN * dealList;
    futureTricks * futList;
    ddTableResults * tableList;
    parResults * parList;
    parResultsDealer * dealerParList;
    playTracePBN * playList;
    solvedPlay * traceList;

    HandFileData() :
      number(0),
      GIBmode(false),
      dealerList(nullptr),
      vulList(nullptr),
      dealList(nullptr),
      futList(nullptr),
      tableList(nullptr),
      parList(nullptr),
      dealerParList(nullptr),
      playList(nullptr),
      traceList(nullptr)
    {
    }

    HandFileData(const HandFileData&) = delete;
    HandFileData& operator=(const HandFileData&) = delete;

    HandFileData(HandFileData&& other) :
      number(other.number),
      GIBmode(other.GIBmode),
      dealerList(other.dealerList),
      vulList(other.vulList),
      dealList(other.dealList),
      futList(other.futList),
      tableList(other.tableList),
      parList(other.parList),
      dealerParList(other.dealerParList),
      playList(other.playList),
      traceList(other.traceList)
    {
      other.Reset();
    }

    HandFileData& operator=(HandFileData&& other)
    {
      if (this != &other)
      {
        Free();
        number = other.number;
        GIBmode = other.GIBmode;
        dealerList = other.dealerList;
        vulList = other.vulList;
        dealList = other.dealList;
        futList = other.futList;
        tableList = other.tableList;
        parList = other.parList;
        dealerParList = other.dealerParList;
        playList = other.playList;
        traceList = other.traceList;
        other.Reset();
      }
      return *this;
    }

    ~HandFileData()
    {
      Free();
    }

  private:
    void Reset()
    {
      number = 0;
      GIBmode = false;
      dealerList = nullptr;
      vulList = nullptr;
      dealList = nullptr;
      futList = nullptr;
      tableList = nullptr;
      parList = nullptr;
      dealerParList = nullptr;
      playList = nullptr;
      traceList = nullptr;
    }

    void Free()
    {
      free(dealerList);
      free(vulList);
      free(dealList);
      free(futList);
      free(tableList);
      free(parList);
      free(dealerParList);
      free(playList);
      free(traceList);
      Reset();
    }
  };


  /**
   * @brief Bridge continuation state searched by alpha-mu.
   *
   * This wraps the current partial trick, side to move, already won Max-side
   * tricks, trump, and the surviving possible worlds that remain legal after the
   * line of play followed so far.
   */
  struct BridgeState
  {
    vector<ParsedWorld> worlds;
    WorldMask possibleWorlds;
    int playerToMove;
    int maxSide;
    int maxTricksWon;
    int trumpSuit;
    int trickLeader;
    int leadSuit;
    AlphaMuObjective objective;
    int contractTargetTricks;
    vector<BridgeMove> currentTrick;
    vector<int> currentTrickPlayers;

    BridgeState() :
      worlds(),
      possibleWorlds(),
      playerToMove(0),
      maxSide(0),
      maxTricksWon(0),
      trumpSuit(-1),
      trickLeader(0),
      leadSuit(-1),
      objective(ALPHA_MU_OBJECTIVE_EXACT_TRICKS),
      contractTargetTricks(0),
      currentTrick(),
      currentTrickPlayers()
    {
    }
  };


  /** @brief A legal bridge child move paired with the resulting continuation state. */
  struct BridgeChild
  {
    BridgeMove move;
    BridgeState state;
  };


  /** @brief One hidden card plus the seats it may still legally belong to. */
  struct HiddenCardCandidate
  {
    BridgeMove card;
    unsigned allowedSeatsMask;

    HiddenCardCandidate() :
      card(),
      allowedSeatsMask(0U)
    {
    }
  };


  /**
   * @brief Seed specification for constructor-local world building from history.
   */
  struct HistoryDerivedWorldSpec
  {
    ParsedWorld seedWorld;
    vector<int> hiddenSeats;
    bool inferHiddenCardsFromVisibleHands;

    HistoryDerivedWorldSpec() :
      seedWorld(),
      hiddenSeats(),
      inferHiddenCardsFromVisibleHands(false)
    {
    }
  };


  /** @brief Candidate worlds produced by history-derived construction. */
  struct HistoryDerivedConstructionResult
  {
    ParsedWorld visibleSeedWorld;
    vector<HiddenCardCandidate> hiddenCards;
    vector<ParsedWorld> worlds;

    HistoryDerivedConstructionResult() :
      visibleSeedWorld(),
      hiddenCards(),
      worlds()
    {
    }
  };


  /**
   * @brief Unified staged world-pipeline result used by decision-point assembly.
   */
  struct DecisionWorldPipelineResult
  {
    vector<ParsedWorld> candidateWorlds;
    vector<unsigned> activeWorldIndices;
    vector<ParsedWorld> activeWorlds;
    WorldGenerationStats stats;
    WorldGenerationExplanation explanation;

    DecisionWorldPipelineResult() :
      candidateWorlds(),
      activeWorldIndices(),
      activeWorlds(),
      stats(),
      explanation()
    {
    }
  };


  /** @brief Explanation bundle for constructor-local history-derived pruning. */
  struct HistoryDerivedConstructionExplanation
  {
    HistoryDerivedConstructionStats stats;
    vector<WorldConstraint> constructorConstraints;
    vector<WorldExplanation> worlds;

    HistoryDerivedConstructionExplanation() :
      stats(),
      constructorConstraints(),
      worlds()
    {
    }
  };


  /** @brief Result of replaying a history sequence inside one candidate world. */
  struct HistoryCheckResult
  {
    bool ok;
    string reason;

    HistoryCheckResult() :
      ok(true),
      reason()
    {
    }
  };


  /** @brief Scores obtained from DDS leaf evaluation over one or more worlds. */
  struct DDSLeafEvalResult
  {
    OutcomeVector leaf;
    vector<int> bestScores;
    int workerCount;

    explicit DDSLeafEvalResult(const unsigned worldCount = 0) :
      leaf(worldCount),
      bestScores(worldCount, 0),
      workerCount(0)
    {
    }
  };


  /** @brief Per-depth timing and mismatch summary in DDS-vs-alpha-mu comparison mode. */
  struct DDSVsAlphaMuDepthTiming
  {
    int depth;
    double elapsedSeconds;
    unsigned mismatches;

    DDSVsAlphaMuDepthTiming() :
      depth(0),
      elapsedSeconds(0.0),
      mismatches(0)
    {
    }
  };


  /** @brief Aggregate comparison summary across DDS and alpha-mu exact modes. */
  struct DDSVsAlphaMuComparison
  {
    string handFile;
    unsigned boardsTested;
    double ddsElapsedSeconds;
    vector<DDSVsAlphaMuDepthTiming> alphaMuDepths;

    DDSVsAlphaMuComparison() :
      handFile(),
      boardsTested(0),
      ddsElapsedSeconds(0.0),
      alphaMuDepths()
    {
    }
  };


  /** @brief Requested concurrency strategy for alpha-mu benchmark/search entry points. */
  enum AlphaMuParallelMode
  {
    ALPHA_MU_PARALLEL_SERIAL = 0,
    ALPHA_MU_PARALLEL_BOARD = 1,
    ALPHA_MU_PARALLEL_ROOT = 2
  };


  /** @brief Board-worker backend used when alpha-mu runs board-parallel benchmark work. */
  enum AlphaMuWorkerBackend
  {
    ALPHA_MU_WORKER_BACKEND_STL = 0,
    ALPHA_MU_WORKER_BACKEND_GCD = 1
  };


  /** @brief Summary for one exact benchmark method over a hand-file workload. */
  struct BenchmarkMethodSummary
  {
    string method;
    string handFile;
    unsigned boardsTested;
    int depth;
    AlphaMuParallelMode parallelMode;
    AlphaMuWorkerBackend workerBackend;
    int boardWorkers;
    int rootWorkers;
    int ddsThreadId;
    int configuredBoardWorkers;
    double elapsedSeconds;
    unsigned mismatches;
    unsigned long long searchNodes;
    unsigned long long ddsLeafCalls;
    double ddsLeafSeconds;
    double bridgeSearchSeconds;
    vector<double> perBoardSeconds;

    BenchmarkMethodSummary() :
      method(),
      handFile(),
      boardsTested(0),
      depth(0),
      parallelMode(ALPHA_MU_PARALLEL_SERIAL),
      workerBackend(ALPHA_MU_WORKER_BACKEND_STL),
      boardWorkers(1),
      rootWorkers(1),
      ddsThreadId(0),
      configuredBoardWorkers(1),
      elapsedSeconds(0.0),
      mismatches(0),
      searchNodes(0ULL),
      ddsLeafCalls(0ULL),
      ddsLeafSeconds(0.0),
      bridgeSearchSeconds(0.0),
      perBoardSeconds()
    {
    }
  };


  /** @brief Mutable progress-reporting state for long-running benchmark jobs. */
  struct BenchmarkBoardProgressContext
  {
    string method;
    string handFile;
    unsigned boardNumber;
    unsigned totalBoards;
    int depth;
    AlphaMuParallelMode parallelMode;
    AlphaMuWorkerBackend workerBackend;
    int boardWorkers;
    int rootWorkers;
    int ddsThreadId;
    int configuredBoardWorkers;
    double reportIntervalSeconds;
    chrono::steady_clock::time_point totalStart;
    chrono::steady_clock::time_point boardStart;
    double nextReportSeconds;
    unsigned long long recursiveCalls;
    unsigned long long ddsLeafCalls;
    double ddsLeafSeconds;

    BenchmarkBoardProgressContext() :
      method(),
      handFile(),
      boardNumber(0),
      totalBoards(0),
      depth(0),
      parallelMode(ALPHA_MU_PARALLEL_SERIAL),
      workerBackend(ALPHA_MU_WORKER_BACKEND_STL),
      boardWorkers(1),
      rootWorkers(1),
      ddsThreadId(0),
      configuredBoardWorkers(1),
      reportIntervalSeconds(0.0),
      totalStart(),
      boardStart(),
      nextReportSeconds(0.0),
      recursiveCalls(0ULL),
      ddsLeafCalls(0ULL),
      ddsLeafSeconds(0.0)
    {
    }
  };

  /**
   * @brief Stage-1 scaffolding for optimization-paper bridge-search controls.
   *
   * The current bridge search does not yet consume all of these fields. They are
   * introduced here so later Stage 1 slices can port useful-world maintenance,
   * optimistic completion, ancestor-front cuts, and tighter TT exactness rules
   * into the real bridge-backed search without overloading unrelated execution
   * state.
   */
  class BridgeDDSLeafCache;
  class AlphaMuWorkerPool;
  class SharedRootFrontBound;

  /**
   * @brief Stage-1..4 controls for optimization-paper bridge-search pruning and YBWC root bounds.
   */
  struct BridgeSearchControlContext
  {
    bool enableAncestorCuts;
    bool hasUsefulWorlds;
    WorldMask usefulWorlds;
    vector<const ParetoFront *> upperMaxFronts;
    bool hasOptimisticValues;
    OutcomeVector optimisticValues;
    bool requireExactTTFronts;
    bool collapseEquivalentMoves;
    bool enableMoveOrdering;
    SharedRootFrontBound * sharedRootFront;
    BridgeMove rootCandidateMove;
    bool hasRootCandidateMove;
    bool allowRootBoundPruning;
    BridgeMove skipRootBoundMove;
    bool hasSkipRootBoundMove;

    BridgeSearchControlContext() :
      enableAncestorCuts(false),
      hasUsefulWorlds(false),
      usefulWorlds(),
      upperMaxFronts(),
      hasOptimisticValues(false),
      optimisticValues(),
      requireExactTTFronts(false),
      collapseEquivalentMoves(true),
      enableMoveOrdering(true),
      sharedRootFront(nullptr),
      rootCandidateMove(),
      hasRootCandidateMove(false),
      allowRootBoundPruning(true),
      skipRootBoundMove(),
      hasSkipRootBoundMove(false)
    {
    }
  };

  /** @brief Explicit execution context carried through bridge search and DDS leaf calls. */
  struct SearchExecutionContext
  {
    int ddsThreadId;
    AlphaMuParallelMode parallelMode;
    AlphaMuWorkerBackend workerBackend;
    int boardWorkers;
    int rootWorkers;
    int leafWorkers;
    BenchmarkBoardProgressContext * benchmarkProgress;
    BridgeDDSLeafCache * ddsLeafCache;
    AlphaMuWorkerPool * workerPool;
    BridgeSearchControlContext bridgeSearch;

    SearchExecutionContext() :
      ddsThreadId(0),
      parallelMode(ALPHA_MU_PARALLEL_SERIAL),
      workerBackend(ALPHA_MU_WORKER_BACKEND_STL),
      boardWorkers(1),
      rootWorkers(1),
      leafWorkers(1),
      benchmarkProgress(nullptr),
      ddsLeafCache(nullptr),
      workerPool(nullptr),
      bridgeSearch()
    {
    }
  };


  /** @brief Benchmark-mode options normalized before the actual workload starts. */
  struct AlphaMuBenchmarkOptions
  {
    string handFile;
    int depth;
    int maxBoards;
    string skipSpec;
    AlphaMuParallelMode parallelMode;
    AlphaMuWorkerBackend workerBackend;
    int boardWorkers;
    int rootWorkers;
    int ddsThreadId;

    AlphaMuBenchmarkOptions() :
      handFile(),
      depth(0),
      maxBoards(0),
      skipSpec(),
      parallelMode(ALPHA_MU_PARALLEL_SERIAL),
      workerBackend(ALPHA_MU_WORKER_BACKEND_STL),
      boardWorkers(1),
      rootWorkers(1),
      ddsThreadId(0)
    {
    }
  };

  /** @brief Prefix used by alpha-mu status and failure messages. */
  extern const char kAlphaMuMessagePrefix[];
  /** @brief Default hand-file used by the alpha-mu DDS leaf regressions. */
  extern const char kAlphaMuPlayHandFile[];

  /** @brief Render a parallel-mode enum in command-line and log-friendly text. */
  string AlphaMuParallelModeName(const AlphaMuParallelMode mode);
  /** @brief Parse a command-line parallel-mode token. */
  AlphaMuParallelMode ParseAlphaMuParallelModeName(const string& text);
  /** @brief Render a worker-backend enum in command-line and log-friendly text. */
  string AlphaMuWorkerBackendName(const AlphaMuWorkerBackend backend);
  /** @brief Parse a command-line worker-backend token. */
  AlphaMuWorkerBackend ParseAlphaMuWorkerBackendName(const string& text);
  /** @brief Construct an explicit search execution context. */
  SearchExecutionContext MakeSearchExecutionContext( const int ddsThreadId, BenchmarkBoardProgressContext * benchmarkProgress, const AlphaMuParallelMode parallelMode = ALPHA_MU_PARALLEL_SERIAL, const AlphaMuWorkerBackend workerBackend = ALPHA_MU_WORKER_BACKEND_STL, const int boardWorkers = 1, const int rootWorkers = 1);
  /** @brief Detect the safe performance-core worker count available for multi-world DDS leaf evaluation. */
  unsigned DetectAlphaMuLeafWorkerCount(const int baseThreadId = 0);
  /** @brief Resolve the unified non-oversubscribing worker budget (0 = auto-detect P-cores / ALPHA_MU_WORKERS). */
  unsigned ResolveAlphaMuWorkerBudget(const int requestedWorkers = 0, const int baseThreadId = 0);
  /** @brief Return the runtime-configured BridgeTranspositionTable bucket budget in MB (ALPHA_MU_TT_MB, default 128 MB). */
  size_t ConfiguredAlphaMuTTMB();
  /** @brief Convert configured MB budget into 4-way BridgeTranspositionTable entry capacity. */
  size_t DefaultBridgeTTCapacity();
  /** @brief Enable the Stage 1 bridge-search controls used by the default decision/root-report path. */
  void EnableDefaultDecisionPointBridgeSearchControls(SearchExecutionContext& context);
  /** @brief Clamp benchmark execution options into a future-proof serial-safe baseline. */
  AlphaMuBenchmarkOptions NormalizeAlphaMuBenchmarkOptions( const AlphaMuBenchmarkOptions& options);

  /** @brief Abort the current run with an alpha-mu-prefixed fatal message. */
  void Fail(const string& msg);
  /** @brief Assert an alpha-mu invariant and fail with context if it is violated. */
  void Check(const bool condition, const string& msg);
  /** @brief Exact equality check for two outcome vectors. */
  bool SameOutcome( const OutcomeVector& left, const OutcomeVector& right);
  /** @brief Return whether a front contains a vector exactly, not merely by dominance. */
  bool FrontContains( const ParetoFront& front, const OutcomeVector& target);
  /** @brief Convert PBN seat letters to the alpha-mu seat indices. */
  int SeatIndex(const char seat);
  /** @brief Split a string with optional retention of empty fields. */
  vector<string> SplitString( const string& text, const char delimiter, const bool keepEmpty);
  /** @brief Parse a compact PBN world string into the internal world representation. */
  ParsedWorld ParsePBNWorld(const string& pbn);
  /** @brief Return whether a world places a given card at a given seat. */
  bool WorldHasCard( const ParsedWorld& world, const int player, const int suit, const char rank);
  /** @brief Return the length of one suit in one hand. */
  int WorldSuitLength( const ParsedWorld& world, const int player, const int suit);
  /** @brief Convert a rank character to standard high-card-point value. */
  int HonorPointValue(const char rank);
  /** @brief Sum the high-card points held by one seat in one world. */
  int WorldHighCardPoints( const ParsedWorld& world, const int player);
  /** @brief Render a hand-type enum value in auction-facing terminology. */
  string HandTypeName(const int handType);
  /** @brief Classify a full 13-card length pattern against the supported hand types. */
  bool LengthsMatchHandType( const int lengths[4], const int totalCards, const int handType);
  /** @brief Return whether a complete world hand satisfies the given hand-type class. */
  bool WorldHasHandType( const ParsedWorld& world, const int player, const int handType);
  /** @brief Compatibility helper for the balanced-hand special case. */
  bool WorldHasBalancedShape( const ParsedWorld& world, const int player);
  /** @brief Normalize legacy balanced constraints and explicit hand-type constraints. */
  int ConstraintHandType(const WorldConstraint& constraint);
  /** @brief Map rank text into ascending rank order (`0..12`) for comparisons and sorting. */
  inline int RankOrder(const char rank)
  {
    static constexpr signed char kRankOrderTable[128] = {
      -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
      -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
      -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
      -1, -1,  0,  1,  2,  3,  4,  5,  6,  7, -1, -1, -1, -1, -1, -1,
      -1, 12, -1, -1, -1, -1, -1, -1, -1, -1,  9, 11, -1, -1, -1, -1,
      -1, 10, -1, -1,  8, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
      -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
      -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1
    };
    const unsigned char u = static_cast<unsigned char>(rank);
    const int ord = (u < 128U ? static_cast<int>(kRankOrderTable[u]) : -1);
    if (ord < 0)
      throw runtime_error("Unknown card rank");
    return ord;
  }
  /** @brief Convert rank text to DDS numeric rank encoding (`2..14`). */
  inline int RankValue(const char rank)
  {
    return RankOrder(rank) + 2;
  }
  /** @brief Convert DDS numeric rank encoding back to rank text. */
  char RankFromDDSValue(const int value);
  /** @brief Count all remaining cards still present in a world. */
  unsigned WorldCardCount(const ParsedWorld& world);
  /** @brief Count the cards still present in one seat of a world. */
  unsigned WorldSeatCardCount( const ParsedWorld& world, const int player);
  /** @brief Serialize the internal world representation back to compact PBN text. */
  string SerializePBNWorld(const ParsedWorld& world);
  /** @brief Return the partner seat in a bridge partnership. */
  int PartnerSeat(const int seat);
  /** @brief Human-readable partnership label anchored at one seat. */
  string PartnershipName(const int seat);
  /** @brief Check whether a world satisfies one explicit constraint. */
  bool WorldMatchesConstraint( const ParsedWorld& world, const WorldConstraint& constraint);
  /** @brief Remove a played card from the specified seat in a world. */
  void RemoveCardFromWorld( ParsedWorld& world, const int player, const BridgeMove& move);
  /** @brief Render a plausibility hint label for explanations and reporting. */
  string PlausibilityHintLabel(const WorldPlausibilityHint& hint);
  /** @brief Return the first failing constraint as user-facing explanatory text. */
  string FirstConstraintFailureReason( const ParsedWorld& world, const vector<WorldConstraint>& constraints);
  /** @brief Replay a complete prior history against a world and explain failure. */
  HistoryCheckResult CheckWorldReplayHistory( const ParsedWorld& world, const vector<PlayHistoryEvent>& history, const string& stageName);
  /** @brief Replay a partial current trick after an already accepted prior history. */
  HistoryCheckResult CheckWorldReplayHistoryAfterHistory( const ParsedWorld& world, const vector<PlayHistoryEvent>& priorHistory, const vector<PlayHistoryEvent>& history, const string& stageName);
  /** @brief Derive follow-suit impossibility constraints from observed discards. */
  void AppendDerivedFollowSuitConstraints( const vector<PlayHistoryEvent>& history, int playedCount[4][4], vector<WorldConstraint>& constraints);
  /** @brief Gather explicit and derived follow-suit constraints for filtering. */
  vector<WorldConstraint> CollectFollowSuitConstraints( const BridgeInformationState& information);
  /** @brief Select bidding constraints that are safe for constructor-local pruning. */
  vector<WorldConstraint> CollectConstructorConstraints( const BridgeInformationState& information);
  /** @brief Append one explanation step to a world's trace. */
  void AddWorldExplanationStep( WorldExplanation& explanation, const string& stage, const bool passed, const string& detail);
  unsigned SeatBit(const int seat);
  unsigned SeatMask(const vector<int>& seats);
  bool VectorContainsSeat( const vector<int>& seats, const int seat);
  /** @brief Return whether a constructor-local constraint refers to hidden seats. */
  bool ConstructorConstraintTouchesHiddenSeats( const vector<int>& hiddenSeats, const WorldConstraint& constraint);
  string CardKey(const BridgeMove& move);
  void SortSuitCards(string& cards);
  /** @brief Canonicalize suit-card order to stabilize deduplication and explanations. */
  void CanonicalizeWorld(ParsedWorld& world);
  /** @brief Record cards already played, keyed by card name and owner seat. */
  void CollectPlayedCards( const BridgeInformationState& information, map<string, int>& playedBySeat);
  unsigned CountSeatChoices(const unsigned allowedSeatsMask);
  /** @brief Find the current owner seat of a card in a world, or `-1` if absent. */
  int FindCardSeatInWorld( const ParsedWorld& world, const int suit, const char rank);
  /** @brief Extract explicitly unspecified hidden cards from the visible seed world. */
  void CollectSeedHiddenCards( const HistoryDerivedWorldSpec& spec, HistoryDerivedConstructionResult& result, const unsigned hiddenSeatMask, int targetCounts[4]);
  /** @brief Infer hidden cards from the full-deck complement of visible seed hands. */
  void CollectInferredHiddenCardsFromVisibleHands( const HistoryDerivedWorldSpec& spec, HistoryDerivedConstructionResult& result, const unsigned hiddenSeatMask, int targetCounts[4], int finalSeatCounts[4]);
  /** @brief Pin played cards to their known owning hidden seats before enumeration. */
  void ApplyConstructionPlayedCardOwnership( const vector<int>& hiddenSeats, const BridgeInformationState& information, vector<HiddenCardCandidate>& hiddenCards);
  /** @brief Sort hidden-card candidates for stable world construction and reporting. */
  void SortHiddenCardCandidates( vector<HiddenCardCandidate>& hiddenCards);
  /** @brief Sort constructed worlds canonically for deterministic downstream behavior. */
  void SortConstructedWorlds( vector<ParsedWorld>& worlds);
  /** @brief Prepare the constructor-local state used by history-derived world building. */
  void PrepareHistoryDerivedConstruction( const HistoryDerivedWorldSpec& spec, const BridgeInformationState& information, HistoryDerivedConstructionResult& result, vector<WorldConstraint>& constructorConstraints, int targetCounts[4], int finalSeatCounts[4]);
  /** @brief Restrict hidden-card seat choices using explicit card-location constraints. */
  void ApplyConstructionCardLocationConstraints( const vector<int>& hiddenSeats, const vector<WorldConstraint>& constraints, vector<HiddenCardCandidate>& hiddenCards);
  int PotentialRemainingSuitCardsForSeat( const vector<HiddenCardCandidate>& hiddenCards, const unsigned nextIndex, const int seat, const int suit);
  int PotentialRemainingHighCardPointsForSeat( const vector<HiddenCardCandidate>& hiddenCards, const unsigned nextIndex, const int seat);
  /** @brief Check whether unfinished assignments can still satisfy length constraints. */
  bool ConstructorLengthConstraintsPossible( const vector<int>& hiddenSeats, const vector<WorldConstraint>& constraints, const ParsedWorld& current, const vector<HiddenCardCandidate>& hiddenCards, const unsigned nextIndex);
  /** @brief Check whether unfinished assignments can still satisfy HCP constraints. */
  bool ConstructorHCPConstraintsPossible( const vector<int>& hiddenSeats, const vector<WorldConstraint>& constraints, const ParsedWorld& current, const vector<HiddenCardCandidate>& hiddenCards, const unsigned nextIndex);
  /** @brief Conservative balanced/hand-type feasibility test for partial hidden hands. */
  bool PartialSeatCanStillReachBalancedShape( const ParsedWorld& current, const vector<HiddenCardCandidate>& hiddenCards, const unsigned nextIndex, const int seat, const int targetCount, const int handType);
  /** @brief Check whether unfinished assignments can still satisfy shape constraints. */
  bool ConstructorBalancedConstraintsPossible( const vector<int>& hiddenSeats, const vector<WorldConstraint>& constraints, const ParsedWorld& current, const vector<HiddenCardCandidate>& hiddenCards, const int finalSeatCounts[4], const unsigned nextIndex);
  /** @brief Combined constructor-local feasibility check across bidding-derived facts. */
  bool ConstructorBiddingConstraintsPossible( const vector<int>& hiddenSeats, const vector<WorldConstraint>& constraints, const ParsedWorld& current, const vector<HiddenCardCandidate>& hiddenCards, const int finalSeatCounts[4], const unsigned nextIndex);
  /** @brief Check whether one hidden card can still be assigned to one seat. */
  bool CanAssignHiddenCard( const HiddenCardCandidate& candidate, const int seat, const int targetCounts[4], const int assignedCounts[4]);
  /** @brief Enumerate history-derived worlds with constructor-local pruning enabled. */
  void ConstructHistoryDerivedWorldsRec( const vector<int>& hiddenSeats, const vector<HiddenCardCandidate>& hiddenCards, const vector<WorldConstraint>& constructorConstraints, const int targetCounts[4], const int finalSeatCounts[4], int assignedCounts[4], ParsedWorld& current, const unsigned index, vector<ParsedWorld>& worlds);
  /** @brief Enumerate the raw assignment space without constructor-local pruning. */
  void EnumerateHistoryDerivedWorldsRec( const vector<int>& hiddenSeats, const vector<HiddenCardCandidate>& hiddenCards, const int targetCounts[4], int assignedCounts[4], ParsedWorld& current, const unsigned index, vector<ParsedWorld>& worlds, const unsigned worldCap);
  /** @brief Materialize all raw worlds implied by the visible seed and hidden cards. */
  vector<ParsedWorld> EnumerateHistoryDerivedWorlds( const vector<int>& hiddenSeats, const vector<HiddenCardCandidate>& hiddenCards, const int targetCounts[4], const ParsedWorld& visibleSeedWorld, const unsigned worldCap = 0U);
  bool WorldMatchesConstructorLengthConstraints( const ParsedWorld& world, const vector<int>& hiddenSeats, const vector<WorldConstraint>& constraints);
  bool WorldMatchesConstructorHCPConstraints( const ParsedWorld& world, const vector<int>& hiddenSeats, const vector<WorldConstraint>& constraints);
  bool WorldMatchesConstructorBalancedConstraints( const ParsedWorld& world, const vector<int>& hiddenSeats, const vector<WorldConstraint>& constraints);
  string FirstConstructorLengthFailureReason( const ParsedWorld& world, const vector<int>& hiddenSeats, const vector<WorldConstraint>& constraints);
  string FirstConstructorHCPFailureReason( const ParsedWorld& world, const vector<int>& hiddenSeats, const vector<WorldConstraint>& constraints);
  string FirstConstructorBalancedFailureReason( const ParsedWorld& world, const vector<int>& hiddenSeats, const vector<WorldConstraint>& constraints);
  /**
   * @brief Build candidate worlds from a partial-information bridge history.
   *
   * This is the repository-specific bridge front-end that feeds the alpha-mu
   * search layer: start from a visible seed state, enumerate hidden-card
   * assignments, and prune early using only constructor-safe constraints.
   */
  HistoryDerivedConstructionResult ConstructCandidateWorldsFromHistory( const HistoryDerivedWorldSpec& spec, const BridgeInformationState& information);
  /** @brief Explain each constructor-local pruning stage used during world building. */
  HistoryDerivedConstructionExplanation ExplainHistoryDerivedConstruction( const HistoryDerivedWorldSpec& spec, const BridgeInformationState& information);
  /** @brief Fast bitboard computation of constructor stage statistics without materializing string explanations. */
  HistoryDerivedConstructionStats ComputeHistoryDerivedConstructionStats( const HistoryDerivedWorldSpec& spec, const BridgeInformationState& information);
  /** @brief Zero-allocation lexicographic comparison matching SerializePBNWorld(left) < SerializePBNWorld(right). */
  bool ParsedWorldLess(const ParsedWorld& left, const ParsedWorld& right);
  /** @brief Zero-allocation exact equality comparison on ParsedWorld suits. */
  bool ParsedWorldEqual(const ParsedWorld& left, const ParsedWorld& right);

  /**
   * @brief Convert a PBN play-card suit character to a suit index.
   *
   * Accepts 'S', 'H', 'D', 'C' and returns SUIT_SPADES..SUIT_CLUBS.
   */
  int SuitFromPlayChar(const char c);


  /**
   * @brief Build a HistoryDerivedWorldSpec from a full deal and the declarer seat.
   *
   * The visible hands are declarer and dummy; the hidden hands are LHO and RHO.
   * Cards already played are removed from the visible seed world.
   * Hidden-seat placeholder cards are then distributed so each hidden defender
   * starts with exactly `13 - playedCardsByThatSeat`, even when the play prefix
   * ends in the middle of a trick. This preserves the per-seat remaining-card
   * counts that later world construction and DDS leaves rely on.
   */
  HistoryDerivedWorldSpec BuildWorldSpecFromDeal(
      const dealPBN& fullDeal,
      const int declarerSeat,
      const vector<PlayHistoryEvent>& playedCards);

  /**
   * @brief Build a BridgeInformationState from a deal, declarer seat, and play history.
   *
   * Known-card constraints are generated for all cards in the visible hands that
   * have not yet been played. Follow-suit derivation is enabled.
   * Completed prior tricks are placed in `playHistory`; the currently open trick
   * prefix, if any, is placed in `currentTrickHistory` so the staged pipeline can
   * replay them separately in a deterministic order.
   * `maxWorlds` is stored as the deterministic sampling budget used later when
   * the constructor or search front-end must shrink an oversized candidate pool
   * to fit the 64-world `WorldMask` representation.
   */
  BridgeInformationState BuildInformationStateFromPlay(
      const dealPBN& fullDeal,
      const int declarerSeat,
      const vector<PlayHistoryEvent>& playedCards,
      const unsigned maxWorlds,
      const unsigned samplingSeed = 42U);
  /**
   * @brief Merge explicit decision-point overrides into a play-derived information state.
   *
   * The current semantics are intentionally simple: hard constraints and soft
   * plausibility hints are appended, sampling controls are overwritten from the
   * explicit decision request, and the replay histories remain those produced by
   * `BuildInformationStateFromPlay()`.
   */
  BridgeInformationState ApplyInformationOverrides(
      const BridgeInformationState& base,
      const BridgeInformationState& overrides,
      const unsigned maxWorlds,
      const unsigned samplingSeed);
  /**
   * @brief Build a compacted bridge search state from an already prepared information state.
   *
   * This runs history-derived constructor pruning, then the shared staged world
   * pipeline, then compacts the accepted worlds into the 64-world bridge search
   * representation. When requested, it also returns the exact staged pipeline
   * result used for explanation and reporting so the search state and reports
   * stay aligned.
   */
  BridgeState MakeBridgeStateFromInformationState(
      const dealPBN& fullDeal,
      const int declarerSeat,
      const vector<PlayHistoryEvent>& playedCards,
      const BridgeInformationState& information,
      WorldGenerationStats* worldGenerationStats = nullptr,
      DecisionWorldPipelineResult* decisionWorldPipeline = nullptr);

  /**
   * @brief Create a multi-world BridgeState from a partial-information scenario.
   *
   * This is the Stage 1 bridge front-end for alpha-mu: given a full deal (for
   * visible-hand extraction), a declarer seat, and a play history prefix, it
   * constructs a world pool from the defending perspective and returns a
   * BridgeState suitable for multi-world alpha-mu search.
   *
   * The returned state must satisfy two practical invariants discovered during
   * regression work: each world must preserve the exact per-seat remaining-card
   * counts implied by the parsed play history, and the final world pool must be
   * compacted to at most 64 deterministically selected worlds before being stored
   * in `WorldMask`.
   */
  BridgeState MakeBridgeStateFromPartialInformation(
      const dealPBN& fullDeal,
      const int declarerSeat,
      const vector<PlayHistoryEvent>& playedCards,
      const unsigned maxWorlds,
      const unsigned samplingSeed = 42U);


  /** @brief Convert a bridge continuation state directly into the binary DDS `deal` leaf format. */
  deal MakeDDSDeal( const BridgeState& state, const ParsedWorld& world);
  /** @brief Convert a bridge continuation state into the DDS `dealPBN` leaf format. */
  dealPBN MakeDDSDealPBN( const BridgeState& state, const ParsedWorld& world);

  /** @brief Count the number of unresolved tricks remaining in one world. */
  int RemainingTricksInWorld( const BridgeState& state, const ParsedWorld& world);
  bool BridgeMoveLess( const BridgeMove& left, const BridgeMove& right);
  int SeatSide(const int seat);
  unsigned WinningCardIndex( const vector<BridgeMove>& trick, const int leadSuit, const int trumpSuit);
  int TrickWinner( const BridgeState& state);
  bool WorldHasLegalSuit( const ParsedWorld& world, const int player, const int leadSuit);
  vector<BridgeMove> LegalMovesInWorld( const ParsedWorld& world, const int player, const int leadSuit);
  bool ContainsMove( const vector<BridgeMove>& moves, const BridgeMove& move);
  bool WorldCanPlayMove( const ParsedWorld& world, const int player, const int leadSuit, const BridgeMove& move);
  /** @brief Generate the union of legal moves across all surviving worlds. */
  vector<BridgeMove> GenerateBridgeMoves(const BridgeState& state);
  /** @brief Generate legal moves collapsed by exact multi-world rank equivalence. */
  vector<BridgeMove> GenerateEquivalentCollapsedBridgeMoves(const BridgeState& state);
  /** @brief Project an exact-tricks Pareto front onto a binary `{0, 1}` contract-target Pareto front. */
  ParetoFront ThresholdFrontToContractTarget(const ParetoFront& exactFront, const int targetTricks);
  /** @brief Apply one move, eliminating worlds where that move was illegal. */
  BridgeState PlayBridgeMove( const BridgeState& state, const BridgeMove& move);
  /** @brief Expand the bridge state into legal move/state children. */
  vector<BridgeChild> ExpandBridgeChildren(const BridgeState& state);
  /** @brief Construct the all-zero front used for empty or impossible world sets. */
  ParetoFront MakeZeroFront(const unsigned worldCount);
  int BestScore(const futureTricks& fut);
  void CheckDDS(const int ret, const string& tag);
  void MaybeReportBenchmarkBoardProgressCounts( const unsigned activeWorlds, const unsigned currentTrickSize, const int playerToMove, const int tricksRemaining, const SearchExecutionContext& context);
  void MaybeReportBenchmarkBoardProgress( const BridgeState& state, const int tricksRemaining, const SearchExecutionContext& context);
  /** @brief Terminal bridge front when no further DDS solve is required. */
  ParetoFront MakeBridgeTerminalFront(const BridgeState& state);
  /**
   * @brief Evaluate all active worlds exactly with DDS and wrap them as one front.
   *
   * DDS acts as the perfect-information oracle beneath the alpha-mu layer.
   * Every active world handed to DDS must be a legal bridge position with equal
   * remaining hand sizes across the four seats once the current partial trick is
   * accounted for; the implementation keeps a debug-time validation for this.
   */
  ParetoFront MakeBridgeDDSLeafFront(const BridgeState& state, const SearchExecutionContext& context);
  /** @brief Compatibility wrapper using the default serial search execution context. */
  ParetoFront MakeBridgeDDSLeafFront(const BridgeState& state);
  /** @brief Charge one unit of alpha-mu depth when a full trick has just completed. */
  int BridgeDepthCost( const BridgeState& state, const BridgeState& child);
  /**
   * @brief Search a bridge continuation using alpha-mu Max/Min front semantics.
   *
   * This is the bridge-specific analogue of the toy search. The current bridge
   * path already applies useful-world maintenance and world cuts, and now also
   * has opt-in optimistic completion plus nearest-ancestor early-cut support for
   * recursive bridge search while preserving exact-only TT storage.
   */
  ParetoFront SearchBridgeStateInternal( const BridgeState& state, const int tricksRemaining, const SearchExecutionContext& context);
  /** @brief Compatibility wrapper using the default serial search execution context. */
  ParetoFront SearchBridgeStateInternal( const BridgeState& state, const int tricksRemaining);
  /** @brief Public bridge-search wrapper for multi-trick continuation analysis. */
  ParetoFront SearchBridgeState( const BridgeState& state, const int tricksRemaining, const SearchExecutionContext& context);
  /** @brief Compatibility wrapper using the default serial search execution context. */
  ParetoFront SearchBridgeState( const BridgeState& state, const int tricksRemaining);
  /** @brief Analyze every legal root move and report its child front summary. */
  BridgeRootReport AnalyzeBridgeRoot( const BridgeState& state, const int tricksRemaining, const SearchExecutionContext& context);
  /** @brief Compatibility wrapper using the default serial search execution context. */
  BridgeRootReport AnalyzeBridgeRoot( const BridgeState& state, const int tricksRemaining);
  /** @brief Check a world against all supplied constraints. */
  bool WorldMatchesAllConstraints( const ParsedWorld& world, const vector<WorldConstraint>& constraints);
  /** @brief Filter a candidate world mask by explicit structural constraints. */
  WorldMask FilterWorldsByConstraints( const vector<ParsedWorld>& worlds, const WorldMask& candidates, const vector<WorldConstraint>& constraints);
  /** @brief Check whether a world can replay an observed history legally. */
  bool WorldCanReplayHistory( const ParsedWorld& world, const vector<PlayHistoryEvent>& history);
  /** @brief Filter candidates by replaying complete prior-trick history. */
  WorldMask FilterWorldsByHistory( const vector<ParsedWorld>& worlds, const WorldMask& candidates, const vector<PlayHistoryEvent>& history);
  /** @brief Filter candidates by replaying the current partial trick after prior history. */
  WorldMask FilterWorldsByHistoryAfterHistory( const vector<ParsedWorld>& worlds, const WorldMask& candidates, const vector<PlayHistoryEvent>& priorHistory, const vector<PlayHistoryEvent>& history);
  /** @brief Keep only one canonical representative of each equivalent world. */
  WorldMask DeduplicateWorldMask( const vector<ParsedWorld>& worlds, const WorldMask& candidates, unsigned& duplicatesRemoved);
  /** @brief Downselect worlds reproducibly after canonical sorting. */
  WorldMask SampleWorldMaskDeterministically( const vector<ParsedWorld>& worlds, const WorldMask& candidates, const unsigned sampleLimit, const unsigned samplingSeed, unsigned& sampledOutWorlds);
  /**
   * @brief Run the staged world-generation pipeline.
   *
   * This is the bridge-specific world supplier for alpha-mu: known cards,
   * bidding-derived facts, follow-suit implications, play history, current-trick
   * replay, deduplication, and deterministic sampling are applied in order.
   * The returned mask still uses the 64-bit `WorldMask` representation, so this
   * routine is appropriate only when the caller's candidate vector already fits
   * in that representation or has been compacted beforehand.
   */
  WorldMask GeneratePossibleWorlds( const vector<ParsedWorld>& worlds, const BridgeInformationState& information, WorldGenerationStats* stats);
  /** @brief Produce an explanation trace for every stage of possible-world filtering. */
  WorldGenerationExplanation ExplainPossibleWorldGeneration( const vector<ParsedWorld>& worlds, const BridgeInformationState& information);
  /** @brief Run the full staged world pipeline and preserve raw-to-active world indexing. */
  /**
   * @brief Apply the shared ordered world-filter pipeline to raw candidate worlds.
   *
   * The current order is: known cards, bidding, follow suit, completed-trick
   * replay, current-trick replay, optional deduplication, and deterministic
   * downselection.
   */
  DecisionWorldPipelineResult BuildDecisionWorldPipeline( const vector<ParsedWorld>& candidateWorlds, const BridgeInformationState& information);
  DecisionWorldPipelineResult BuildDecisionWorldPipeline( vector<ParsedWorld>&& candidateWorlds, const BridgeInformationState& information);
  /** @brief Sum the weights of all matching plausibility hints for one world. */
  int EvaluateWorldPlausibility( const ParsedWorld& world, const BridgeInformationState& information, vector<string>* satisfiedLabels, vector<string>* unsatisfiedLabels);
  /** @brief Rank accepted worlds by descending plausibility score, then canonically. */
  vector<unsigned> RankWorldsByPlausibility( const vector<ParsedWorld>& worlds, const WorldMask& candidates, const BridgeInformationState& information);
  /** @brief Convert compacted active worlds into non-negative plausibility weights. */
  vector<int> BuildActiveWorldPlausibilityWeights( const vector<unsigned>& activeWorldIndices, const WorldGenerationExplanation& explanation);
  /** @brief Weighted root-only score that keeps invalid worlds at zero contribution. */
  double WeightedFrontScore( const ParetoFront& front, const vector<int>& worldWeights);
  /** @brief Choose a root child under either plain `mu` or opt-in weighted policy. */
  unsigned SelectRootChildIndex( const BridgeRootReport& report, const vector<int>& worldWeights, const AlphaMuDecisionPolicy requestedPolicy, AlphaMuDecisionPolicy& appliedPolicy, double* chosenWeightedScore);
  /** @brief Convenience overload for simple constraint-only world filtering. */
  WorldMask GeneratePossibleWorlds( const vector<ParsedWorld>& worlds, const vector<WorldConstraint>& constraints);
  /** @brief Build a binary toy outcome vector from `0`, `1`, and `x` text. */
  OutcomeVector MakeBinaryOutcome( const string& text);
  /** @brief Add a toy child reachable only in the supplied world subset. */
  void AddChild( ToyNode& parent, const ToyNode& child, const WorldMask& worlds);
  /** @brief Add a toy child reachable in all worlds. */
  void AddChild( ToyNode& parent, const ToyNode& child);
  /** @brief Construct the exact-reuse key for the toy transposition table. */
  string MakeTTKey( const ToyNode& node, const int maxMoves, const WorldMask& usefulWorlds);
  /** @brief Build a front from compact textual binary outcomes. */
  ParetoFront MakeFront( const unsigned worldCount, const vector<string>& outcomes);
  /** @brief Resolve a hand-file path relative to either the current or parent directory. */
  string ResolvePath(const string& candidate);
  /** @brief Construct an exact front for a single surviving world. */
  ParetoFront MakeSingleWorldFront( const unsigned worldCount, const unsigned world, const int value);
  /** @brief Construct a binary `{0, 1}` front for a single surviving world. */
  ParetoFront MakeSingleWorldBinaryFront( const unsigned worldCount, const unsigned world, const int winBit);
  /** @brief Return the sole surviving world index, or fail if the mask is empty. */
  unsigned SoleWorldIndex(const WorldMask& mask);
  /** @brief Evaluate the best value assigned to one world by a front. */
  int EvaluateLeafWorld( const ParetoFront& front, const unsigned world);
  /** @brief Solve the toy tree exactly for one specific world. */
  int EvaluateSingleWorld( const ToyNode& node, const int maxMoves, const unsigned world, SearchStats& stats);
  /**
   * @brief Run the paper-faithful alpha-mu recursion on the toy tree.
   *
   * This function contains the main algorithmic ideas from the papers: Max-node
   * front union, Min-node product/min, useful-world maintenance, optimistic
   * completion, early cut, deep alpha cut, cut-on-win, root cut, and exact-only
   * transposition-table storage.
   */
  ParetoFront SearchToy( const ToyNode& node, const int maxMoves, const WorldMask& usefulWorlds, const vector<const ParetoFront *>& upperMaxFronts, const OutcomeVector& optimisticValues, TranspositionTable& tt, const bool isRoot, const double previousRootMu, SearchStats& stats, bool& rootCutTriggered, bool& exactComplete);
  /** @brief Iteratively deepen the toy search in number of Max moves. */
  IterativeResult RunIterativeDeepening( const ToyNode& root, const int maxDepth);
  /** @brief Exact DDS score for one bridge world from the current continuation state. */
  int ExactBridgeDDSScoreForWorld( const BridgeState& state, const unsigned worldIndex, const SearchExecutionContext& context);
  /** @brief Compatibility wrapper using the default serial search execution context. */
  int ExactBridgeDDSScoreForWorld( const BridgeState& state, const unsigned worldIndex);
  /** @brief Parse a DDS hand file into owned arrays for benchmark or comparison modes. */
  void LoadHandFile( const string& fname, HandFileData& data);
  /** @brief Solve one parsed hand-file board exactly with DDS. */
  int SolveDDSLeafWorld( const HandFileData& data, const int index, const int thrId);
  /** @brief Convert one parsed DDS deal into the alpha-mu bridge-state wrapper. */
  BridgeState MakeBridgeStateFromDDSDeal( const dealPBN& deal);
  /** @brief Extract the single-world score expected at a given alpha-mu depth. */
  int SingleWorldFrontScore( const ParetoFront& front, const int depth, const int boardIndex);
  /** @brief Normalize the board-count limit used by benchmarks. */
  unsigned BoardsToBenchmark( const HandFileData& data, const int maxBoards);
  /** @brief Parse a comma/range board-skip specification used by benchmarks. */
  set<unsigned> ParseSkippedBoardNumbers( const string& skipSpec, const unsigned availableBoards);
  /** @brief Select the benchmark board numbers after limits and skips are applied. */
  vector<unsigned> SelectBenchmarkBoardNumbers( const HandFileData& data, const int maxBoards, const string& skipSpec);
  double BenchmarkCheckpointIntervalSeconds();
  void ReportBenchmarkCheckpoint( const BenchmarkMethodSummary& summary, const unsigned completedBoards, const double elapsedSeconds);
  double BenchmarkProgressIntervalSeconds();
  void ReportBenchmarkBoardTiming( const BenchmarkMethodSummary& summary, const unsigned boardNumber, const double boardElapsedSeconds, const double totalElapsedSeconds, const unsigned long long searchNodes = 0ULL, const unsigned long long ddsLeafCalls = 0ULL, const double ddsLeafSeconds = 0.0, const double bridgeSearchSeconds = 0.0);
  /** @brief Benchmark exact DDS solves over a chosen hand-file workload. */
  BenchmarkMethodSummary BenchmarkDDSExactBoards( const string& handFile, const int maxBoards, const string& skipSpec);
  /** @brief Benchmark one-world exact alpha-mu solves over a chosen hand-file workload. */
  BenchmarkMethodSummary BenchmarkAlphaMuExactBoards( const AlphaMuBenchmarkOptions& options);
  /** @brief Compatibility wrapper preserving the legacy positional benchmark API. */
  BenchmarkMethodSummary BenchmarkAlphaMuExactBoards( const string& handFile, const int depth, const int maxBoards, const string& skipSpec);
  /** @brief Print a machine-readable benchmark summary line for one method. */
  void ReportBenchmarkMethodSummary( const BenchmarkMethodSummary& summary);
  /** @brief Compare exact DDS and exact alpha-mu results over multiple depths. */
  DDSVsAlphaMuComparison CompareDDSAndAlphaMu( const string& handFile, const int maxDepth, const int maxBoards);
  /** @brief Print a machine-readable DDS-vs-alpha-mu comparison summary. */
  void ReportDDSVsAlphaMuComparison( const DDSVsAlphaMuComparison& summary);
  /** @brief Verify that DDS leaf best scores match the hand-file goldens. */
  void CheckDDSLeafBestScores( const HandFileData& data, const vector<int>& bestScores);
  /** @brief Evaluate a hand file with serial DDS threshold probes. */
  DDSLeafEvalResult EvaluateDDSLeafThresholdSerial( const HandFileData& data, const int target);
  /** @brief Evaluate a hand file with parallel DDS threshold probes. */
  DDSLeafEvalResult EvaluateDDSLeafThresholdParallel( const HandFileData& data, const int target, const int requestedThreads);

  /** @brief Print a successful alpha-mu status line with the standard prefix. */
  void PrintAlphaMuStatus(const string& msg);

  /** @brief Record the current alpha-mu executable path for self-spawn tests. */
  void SetAlphaMuExecutablePath(const string& path);
  /** @brief Return the current alpha-mu executable path for self-spawn tests. */
  string GetAlphaMuExecutablePath();

  // ========================================================================
  // Bridge transposition table — Zobrist hashing
  // ========================================================================

  /** @brief Map rank character to index 0..12 for Zobrist table indexing. */
  inline int RankCharToIndex(const char r)
  {
    switch (r)
    {
      case '2': return 0;  case '3': return 1;  case '4': return 2;
      case '5': return 3;  case '6': return 4;  case '7': return 5;
      case '8': return 6;  case '9': return 7;  case 'T': return 8;
      case 'J': return 9;  case 'Q': return 10; case 'K': return 11;
      case 'A': return 12; default: return -1;
    }
  }

  /** @brief Pre-computed random 64-bit Zobrist values for bridge state hashing. */
  struct ZobristTable
  {
    static const unsigned MAX_WORLDS = kMaxAlphaMuWorlds;
    static const unsigned NUM_SEATS = 4;
    static const unsigned NUM_SUITS = 4;
    static const unsigned NUM_RANKS = 13;
    static const unsigned MAX_TRICKS = 14;

    unsigned long long card[MAX_WORLDS][NUM_SEATS][NUM_SUITS][NUM_RANKS];
    unsigned long long playerToMove[NUM_SEATS];
    unsigned long long maxTricksWon[MAX_TRICKS];
    unsigned long long trumpSuit[NUM_SUITS + 1];
    unsigned long long currentTrickCard[NUM_SEATS][NUM_SUITS][NUM_RANKS];
    unsigned long long worldMaskBit[MAX_WORLDS];
    unsigned long long contractTarget[MAX_TRICKS + 2];

    void Init(unsigned long long seed = 0x12345678ABCDEF01ULL)
    {
      mt19937_64 rng(seed);
      unsigned long long * p = reinterpret_cast<unsigned long long *>(this);
      const size_t n = sizeof(ZobristTable) / sizeof(unsigned long long);
      for (size_t i = 0; i < n; i++)
        p[i] = rng();
    }
  };

  extern ZobristTable gZobrist;
  void InitZobrist();
  unsigned long long HashBridgeState(const BridgeState& state);

  /**
   * @brief Compute the 64-bit useful-world tag stored in 32-byte `BridgeTTEntry`.
   *
   * For `<= 64` worlds, returns `mask.words[0]` verbatim (exact lossless bitmask,
   * 1 load instruction). For `65..256` worlds, mixes all 4 words + `count` via
   * SplitMix64 finalizer, giving a 128-bit combined TT key `(zobristHash, tag)`.
   */
  inline unsigned long long HashWorldMaskTag(const WorldMask& mask) noexcept
  {
    if (mask.count <= 64U)
      return mask.words[0];

    auto mix64 = [](unsigned long long x) noexcept -> unsigned long long
    {
      x ^= (x >> 30U);
      x *= 0xbf58476d1ce4e5b9ULL;
      x ^= (x >> 27U);
      x *= 0x94d049bb133111ebULL;
      x ^= (x >> 31U);
      return x;
    };

    unsigned long long h = 0x9e3779b97f4a7c15ULL ^ static_cast<unsigned long long>(mask.count);
    h = mix64(h ^ mask.words[0]);
    h = mix64(h ^ (mask.words[1] + 0x517cc1b727220a95ULL));
    h = mix64(h ^ (mask.words[2] + 0x94d049bb133111ebULL));
    h = mix64(h ^ (mask.words[3] + 0xbf58476d1ce4e5b9ULL));
    return h;
  }

  /** @brief Bound classification for entries stored in `BridgeTranspositionTable`. */
  enum TTBoundType : std::uint8_t
  {
    TT_BOUND_EXACT = 0,
    TT_BOUND_LOWER = 1,
    TT_BOUND_UPPER = 2,
    TT_BOUND_MOVE_ONLY = 3
  };

  /** @brief Sentinel TT depth indicating a true end-of-deal / single-world exact front valid at all search depths. */
  static const std::uint8_t kTTExactTerminalDepth = 255U;

  struct BridgeTTEntry
  {
    unsigned long long hash;
    unsigned long long worldMaskBits;
    std::uint32_t frontIndex;
    std::uint16_t generation;
    std::uint8_t depth;
    TTBoundType boundType;
    std::uint8_t bestMoveSuit;
    char bestMoveRank;
    bool occupied;
    std::uint8_t pad[5];

    BridgeTTEntry() :
      hash(0ULL),
      worldMaskBits(0ULL),
      frontIndex(UINT32_MAX),
      generation(0U),
      depth(0U),
      boundType(TT_BOUND_EXACT),
      bestMoveSuit(0xFFU),
      bestMoveRank('\0'),
      occupied(false),
      pad{0U, 0U, 0U, 0U, 0U}
    {
    }
  };

  static_assert(sizeof(BridgeTTEntry) == 32U,
    "BridgeTTEntry must be 32 bytes so 4 ways fit in one 128-byte Apple Silicon L2 cache line");

  struct alignas(128) BridgeTTBucket
  {
    BridgeTTEntry ways[4];
  };

  static_assert(sizeof(BridgeTTBucket) == 128U,
    "BridgeTTBucket must occupy exactly one 128-byte Apple Silicon L2 cache line");

  class BridgeTranspositionTable
  {
  public:
    static constexpr unsigned kShardCount = 256U;

    explicit BridgeTranspositionTable(size_t capacityHint = DefaultBridgeTTCapacity());
    ~BridgeTranspositionTable();
    BridgeTranspositionTable(const BridgeTranspositionTable&) = delete;
    BridgeTranspositionTable& operator=(const BridgeTranspositionTable&) = delete;

    void Clear();
    bool ProbeCopy(
      unsigned long long hash,
      unsigned long long worldMaskBits,
      std::uint8_t requiredDepth,
      BridgeTTEntry& entryOut,
      ParetoFront * frontOut,
      bool * hasFrontOut = nullptr,
      unsigned * collisionsOut = nullptr) const;
    const BridgeTTEntry * ProbeEntry(
      unsigned long long hash,
      unsigned long long worldMaskBits) const;
    const ParetoFront * Probe(
      unsigned long long hash,
      unsigned long long worldMaskBits,
      std::uint8_t depth = 0U,
      TTBoundType requiredBound = TT_BOUND_EXACT) const;
    const ParetoFront& FrontAt(const std::uint32_t frontIndex) const
    {
      const unsigned shardIdx = static_cast<unsigned>(frontIndex >> 24U);
      const size_t localIdx = static_cast<size_t>(frontIndex & 0x00FFFFFFU);
      return shards[shardIdx].arena[localIdx];
    }
    unsigned CountProbeCollisions(
      unsigned long long hash,
      unsigned long long worldMaskBits) const;
    void StoreWithMove(
      unsigned long long hash,
      unsigned long long worldMaskBits,
      const ParetoFront * front,
      std::uint8_t depth,
      TTBoundType boundType,
      const BridgeMove * bestMove);
    void Store(
      unsigned long long hash,
      unsigned long long worldMaskBits,
      const ParetoFront& front,
      std::uint8_t depth = 0U,
      TTBoundType boundType = TT_BOUND_EXACT);
    unsigned Size() const
    {
      return static_cast<unsigned>(stored.load(std::memory_order_relaxed));
    }
    size_t StoredCount() const
    {
      return stored.load(std::memory_order_relaxed);
    }
    unsigned Capacity() const
    {
      return static_cast<unsigned>(min(capacity, static_cast<size_t>(UINT32_MAX)));
    }
    size_t TotalCapacity() const { return capacity; }
    unsigned BucketCount() const
    {
      return static_cast<unsigned>(min(bucketCount, static_cast<size_t>(UINT32_MAX)));
    }
    size_t TotalBucketCount() const { return bucketCount; }
    size_t ByteSize() const { return bucketByteSize; }
    unsigned ShardCount() const { return kShardCount; }

  private:
    struct alignas(128) Shard
    {
      mutable AlphaMuSpinLock lock;
      vector<ParetoFront> arena;
    };

    BridgeTTBucket * buckets;
    size_t bucketByteSize;
    bool usedVmAllocate;
    std::array<Shard, kShardCount> shards;
    size_t capacity;
    size_t bucketCount;
    size_t bucketMask;
    std::uint16_t currentGeneration;
    std::atomic<size_t> stored;
  };

  struct BridgeTTStats
  {
    unsigned long long probes;
    unsigned long long hits;
    unsigned long long stores;
    unsigned long long collisions;
    BridgeTTStats() : probes(0), hits(0), stores(0), collisions(0) {}
  };

  struct DDSDealCacheKey
  {
    std::uint64_t cards[4];
    std::uint64_t meta;

    DDSDealCacheKey() :
      cards{0ULL, 0ULL, 0ULL, 0ULL},
      meta(0ULL)
    {
    }

    bool operator==(const DDSDealCacheKey& other) const
    {
      return meta == other.meta &&
        cards[0] == other.cards[0] &&
        cards[1] == other.cards[1] &&
        cards[2] == other.cards[2] &&
        cards[3] == other.cards[3];
    }
  };

  DDSDealCacheKey MakeDDSDealCacheKey(
    const deal& dl,
    int ddsTarget = -1);
  std::uint64_t HashDDSDealCacheKey(const DDSDealCacheKey& key);

  class BridgeDDSLeafCache
  {
  public:
    explicit BridgeDDSLeafCache(unsigned bucketCountHint = 1U << 16);
    BridgeDDSLeafCache(const BridgeDDSLeafCache&) = delete;
    BridgeDDSLeafCache& operator=(const BridgeDDSLeafCache&) = delete;

    void Clear();
    bool Lookup(
      const DDSDealCacheKey& key,
      std::uint64_t hash,
      int& bestScore);
    void Store(
      const DDSDealCacheKey& key,
      std::uint64_t hash,
      int bestScore);

    unsigned long long Hits() const
    {
      return hits.load(std::memory_order_relaxed);
    }

    unsigned long long Misses() const
    {
      return misses.load(std::memory_order_relaxed);
    }

    unsigned BucketCount() const
    {
      return bucketCount;
    }

  private:
    struct Slot
    {
      DDSDealCacheKey key;
      std::int8_t bestScore;
      std::uint8_t occupied;

      Slot() :
        key(),
        bestScore(0),
        occupied(0U)
      {
      }
    };

    struct Bucket
    {
      Slot ways[2];
      std::uint8_t nextReplace;

      Bucket() :
        ways(),
        nextReplace(0U)
      {
      }
    };

    struct alignas(128) StripeMutex
    {
      AlphaMuSpinLock mtx;
    };

    static constexpr unsigned kStripeCount = 256U;

    vector<Bucket> buckets;
    std::array<StripeMutex, kStripeCount> stripes;
    unsigned bucketCount;
    unsigned bucketMask;
    std::atomic<unsigned long long> hits;
    std::atomic<unsigned long long> misses;
  };

  ParetoFront SearchBridgeStateWithTT(
      const BridgeState& state,
      const int tricksRemaining,
      const SearchExecutionContext& context,
      BridgeTranspositionTable* tt,
      BridgeTTStats* ttStats);

  BridgeRootReport AnalyzeBridgeRootWithTT(
      const BridgeState& state,
      const int tricksRemaining,
      const SearchExecutionContext& context,
      BridgeTranspositionTable* tt,
      BridgeTTStats* ttStats,
      const BridgeRootReport* previousReport = nullptr);
}

#undef ALPHA_MU_NODISCARD

#endif
