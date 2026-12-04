/**
 * @file alpha_mu_bench_io.cpp
 * @brief Hand-file loading and benchmark/comparison drivers for the alpha_mu CLI and test suite.
 */

#include "alpha_mu_core.h"
#include "parse.h"

#include <atomic>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>

#if defined(__APPLE__) && defined(DDS_THREADS_GCD)
#include <dispatch/dispatch.h>
#endif

namespace alpha_mu
{
  using namespace std;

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
          lock_guard<mutex> lock(*workerFailureMutexPtr);
          if (! *workerFailurePtr)
            *workerFailurePtr = current_exception();
        }
      });

      if (workerFailure)
        rethrow_exception(workerFailure);
#else
      (void) boardWorkerCount;
      (void) worker;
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

