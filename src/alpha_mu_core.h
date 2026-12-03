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

#include "../test/parse.h"
#include "../include/dll.h"

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
  #include <arm_neon.h>
#endif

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

  /** @brief Structured counters for bridge-search/frontier instrumentation. */
  struct BridgeSearchStats
  {
    unsigned long long frontInsertAttempts;
    unsigned long long frontAcceptedInserts;
    unsigned long long frontDominatedRejects;
    unsigned long long frontDominatedRemoved;
    unsigned long long maxMergeCalls;
    unsigned long long minProductCalls;
    unsigned long long optimisticCompletions;
    unsigned long long earlyAlphaCuts;
    unsigned long long deepAlphaCuts;
    unsigned long long cutOnWinCuts;
    unsigned long long rootCuts;
    unsigned long long emptyWorldCuts;
    unsigned long long ttCuts;
    unsigned long long ddsLeafCuts;
    unsigned long long noMoveLeafCuts;
    unsigned long long terminalFronts;
    unsigned long long equivalentMovesCollapsed;

    BridgeSearchStats() :
      frontInsertAttempts(0ULL),
      frontAcceptedInserts(0ULL),
      frontDominatedRejects(0ULL),
      frontDominatedRemoved(0ULL),
      maxMergeCalls(0ULL),
      minProductCalls(0ULL),
      optimisticCompletions(0ULL),
      earlyAlphaCuts(0ULL),
      deepAlphaCuts(0ULL),
      cutOnWinCuts(0ULL),
      rootCuts(0ULL),
      emptyWorldCuts(0ULL),
      ttCuts(0ULL),
      ddsLeafCuts(0ULL),
      noMoveLeafCuts(0ULL),
      terminalFronts(0ULL),
      equivalentMovesCollapsed(0ULL)
    {
    }

    void Add(const BridgeSearchStats& other)
    {
      frontInsertAttempts += other.frontInsertAttempts;
      frontAcceptedInserts += other.frontAcceptedInserts;
      frontDominatedRejects += other.frontDominatedRejects;
      frontDominatedRemoved += other.frontDominatedRemoved;
      maxMergeCalls += other.maxMergeCalls;
      minProductCalls += other.minProductCalls;
      optimisticCompletions += other.optimisticCompletions;
      earlyAlphaCuts += other.earlyAlphaCuts;
      deepAlphaCuts += other.deepAlphaCuts;
      cutOnWinCuts += other.cutOnWinCuts;
      rootCuts += other.rootCuts;
      emptyWorldCuts += other.emptyWorldCuts;
      ttCuts += other.ttCuts;
      ddsLeafCuts += other.ddsLeafCuts;
      noMoveLeafCuts += other.noMoveLeafCuts;
      terminalFronts += other.terminalFronts;
      equivalentMovesCollapsed += other.equivalentMovesCollapsed;
    }
  };

  void SetActiveBridgeSearchStats(BridgeSearchStats* stats);
  BridgeSearchStats* GetActiveBridgeSearchStats();
  void NoteFrontInsertAttempt();
  void NoteFrontInsertRejectedByDominance();
  void NoteFrontInsertAccepted(const unsigned removedCount);
  void NoteMaxMergeCall();
  void NoteMinProductCall();
  void NoteOptimisticCompletion();
  void NoteEarlyAlphaCut();
  void NoteDeepAlphaCut();
  void NoteCutOnWinCut();
  void NoteRootCut();
  void NoteEmptyWorldCut();
  void NoteTTCut();
  void NoteDDSLeafCut();
  void NoteNoMoveLeafCut();
  void NoteTerminalFront();
  void NoteEquivalentMovesCollapsed(const unsigned count);

  /**
   * @brief Bit-mask representation of the currently relevant possible worlds.
   *
   * Alpha-mu operations repeatedly need to talk about subsets of the sampled
   * worlds: worlds still consistent with the history, worlds still useful at a
   * Min node, worlds reachable by a child move, and so on. This small helper is
   * the core set representation used throughout the alpha-mu solver.
   *
   * Important invariant: the backing storage is a single 64-bit word, so any
   * search state that uses `WorldMask` must first be compacted to at most 64
   * candidate worlds. Larger constructor pools are allowed transiently, but must
   * be deterministically downselected before they are wrapped in a `BridgeState`.
   */
  struct WorldMask
  {
    unsigned count;
    unsigned long long bits;

    WorldMask() : count(0), bits(0ULL) {}

    WorldMask(
      const unsigned countArg,
      const unsigned long long bitsArg) :
      count(countArg),
      bits(bitsArg)
    {
      if (count > 64U)
      {
        throw runtime_error(
          "alpha_mu: WorldMask capacity exceeded (> 64 worlds)");
      }
      if (count < 64U)
      {
        const unsigned long long mask =
          (count == 0 ? 0ULL : ((1ULL << count) - 1ULL));
        bits &= mask;
      }
    }

    /** @brief Construct a mask containing all world indices in the range. */
    static WorldMask All(const unsigned countArg)
    {
      return WorldMask(
        countArg,
        (countArg >= 64 ? ~0ULL :
         (countArg == 0 ? 0ULL : ((1ULL << countArg) - 1ULL))));
    }

    /** @brief Construct an empty mask with the given world capacity. */
    static WorldMask None(const unsigned countArg)
    {
      return WorldMask(countArg, 0ULL);
    }

    bool operator==(const WorldMask& other) const
    {
      return count == other.count && bits == other.bits;
    }

    /** @brief Return whether a world index is currently enabled in the mask. */
    ALPHA_MU_NODISCARD bool Has(const unsigned index) const
    {
      return index < count && ((bits & (1ULL << index)) != 0ULL);
    }

    /** @brief Count the number of active worlds represented by this mask. */
    ALPHA_MU_NODISCARD unsigned PopCount() const
    {
      return static_cast<unsigned>(__builtin_popcountll(bits));
    }

    /** @brief Return the set-theoretic union of two world masks. */
    ALPHA_MU_NODISCARD WorldMask Union(const WorldMask& other) const
    {
      return WorldMask(count, bits | other.bits);
    }

    /** @brief Return the set-theoretic intersection of two world masks. */
    ALPHA_MU_NODISCARD WorldMask Intersection(const WorldMask& other) const
    {
      return WorldMask(count, bits & other.bits);
    }

    /** @brief Return whether no worlds survive in the mask. */
    ALPHA_MU_NODISCARD bool Empty() const
    {
      return bits == 0ULL;
    }

    /** @brief Render the active world indices in a compact debug form. */
    ALPHA_MU_NODISCARD string ToString() const
    {
      ostringstream oss;
      oss << "{";
      for (unsigned i = 0; i < count; i++)
      {
        if (i != 0)
          oss << ",";
        if (Has(i))
          oss << i;
      }
      oss << "}";
      return oss.str();
    }
  };


#if defined(__ARM_NEON) || defined(__ARM_NEON__)
  inline uint8x16_t ExpandWorldMask16NEON(const std::uint16_t mask16)
  {
    static const std::uint8_t kBitPos[16] =
    {
      1U, 2U, 4U, 8U, 16U, 32U, 64U, 128U,
      1U, 2U, 4U, 8U, 16U, 32U, 64U, 128U
    };
    const std::uint64_t lo = static_cast<std::uint64_t>(mask16 & 0xFFU);
    const std::uint64_t hi = static_cast<std::uint64_t>((mask16 >> 8U) & 0xFFU);
    const uint64x2_t pair = { 0x0101010101010101ULL * lo,
                              0x0101010101010101ULL * hi };
    const uint8x16_t bytes = vreinterpretq_u8_u64(pair);
    return vtstq_u8(bytes, vld1q_u8(kBitPos));
  }
#endif

  /**
   * @brief Inline 64-byte fixed storage for per-world scores (`count <= 64`).
   */
  struct FixedOutcomeValues
  {
    struct ValueRef
    {
      std::int8_t * ptr;

      ValueRef& operator=(const int v)
      {
        *ptr = static_cast<std::int8_t>(v);
        return *this;
      }

      ValueRef& operator=(const ValueRef& other)
      {
        *ptr = *other.ptr;
        return *this;
      }

      operator int() const
      {
        return static_cast<int>(*ptr);
      }
    };

    alignas(16) std::int8_t data[64];
    std::uint8_t count;

    FixedOutcomeValues() :
      data{},
      count(0U)
    {
    }

    FixedOutcomeValues(const unsigned worldCount, const int fillVal) :
      data{},
      count(static_cast<std::uint8_t>(worldCount))
    {
      if (worldCount > 64U)
        throw runtime_error("alpha_mu: OutcomeVector capacity exceeded (> 64 worlds)");
      if (fillVal != 0)
      {
        for (unsigned i = 0U; i < worldCount; i++)
          data[i] = static_cast<std::int8_t>(fillVal);
      }
    }

    explicit FixedOutcomeValues(const vector<int>& src) :
      data{},
      count(static_cast<std::uint8_t>(src.size()))
    {
      if (src.size() > 64U)
        throw runtime_error("alpha_mu: OutcomeVector capacity exceeded (> 64 worlds)");
      for (size_t i = 0U; i < src.size(); i++)
        data[i] = static_cast<std::int8_t>(src[i]);
    }

    size_t size() const { return static_cast<size_t>(count); }
    bool empty() const { return count == 0U; }

    ValueRef operator[](const size_t idx) { return ValueRef{ &data[idx] }; }
    int operator[](const size_t idx) const { return static_cast<int>(data[idx]); }

    bool operator==(const FixedOutcomeValues& other) const
    {
      return count == other.count &&
        memcmp(data, other.data, static_cast<size_t>(count)) == 0;
    }
  };


  /**
   * @brief Score vector over the sampled worlds.
   */
  struct OutcomeVector
  {
    WorldMask valid;
    std::uint64_t winBits;
    FixedOutcomeValues values;
    bool isBinary;

    OutcomeVector() :
      valid(),
      winBits(0ULL),
      values(),
      isBinary(false)
    {
    }

    explicit OutcomeVector(const unsigned worldCount) :
      valid(WorldMask::None(worldCount)),
      winBits(0ULL),
      values(worldCount, 0),
      isBinary(false)
    {
    }

    OutcomeVector(
      const WorldMask& validArg,
      const vector<int>& valuesArg) :
      valid(validArg),
      winBits(0ULL),
      values(valuesArg),
      isBinary(false)
    {
    }

    /** @brief Construct a binary `{0, 1}` outcome vector backed by 64-bit bitmasks. */
    static OutcomeVector MakeBinary(
      const unsigned worldCount,
      const std::uint64_t validBits,
      const std::uint64_t winBitsArg)
    {
      OutcomeVector vec(worldCount);
      vec.valid = WorldMask(worldCount, validBits);
      vec.winBits = winBitsArg & vec.valid.bits;
      vec.isBinary = true;
      std::uint64_t w = vec.winBits;
      while (w != 0ULL)
      {
        const unsigned i = static_cast<unsigned>(__builtin_ctzll(w));
        w &= (w - 1ULL);
        vec.values.data[i] = 1;
      }
      return vec;
    }

    /**
     * @brief Return whether this vector weakly dominates another vector.
     */
    ALPHA_MU_NODISCARD bool Dominates(const OutcomeVector& other) const
    {
      if (! (valid == other.valid))
        return false;

      if (isBinary && other.isBinary)
        return ((other.winBits & ~winBits) & valid.bits) == 0ULL;

      std::uint64_t m = valid.bits;
      if (m == 0ULL)
        return true;

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
      for (unsigned base = 0U; base < valid.count; base += 16U)
      {
        const std::uint16_t m16 = static_cast<std::uint16_t>(m & 0xFFFFULL);
        m >>= 16U;
        if (m16 == 0U)
          continue;
        const int8x16_t va = vld1q_s8(values.data + base);
        const int8x16_t vb = vld1q_s8(other.values.data + base);
        const uint8x16_t less = vcltq_s8(va, vb);
        const uint8x16_t activeLess = vandq_u8(less, ExpandWorldMask16NEON(m16));
        if (vmaxvq_u8(activeLess) != 0U)
          return false;
      }
      return true;
#else
      while (m != 0ULL)
      {
        const unsigned i = static_cast<unsigned>(__builtin_ctzll(m));
        m &= (m - 1ULL);
        if (values.data[i] < other.values.data[i])
          return false;
      }
      return true;
#endif
    }

    /** @brief Return the mean score over the currently valid worlds. */
    ALPHA_MU_NODISCARD double Mean() const
    {
      std::uint64_t m = valid.bits;
      if (m == 0ULL)
        return 0.0;

      if (isBinary)
      {
        return static_cast<double>(__builtin_popcountll(winBits & m)) /
          static_cast<double>(__builtin_popcountll(m));
      }

      const unsigned n = static_cast<unsigned>(__builtin_popcountll(m));
      int sum = 0;
      while (m != 0ULL)
      {
        const unsigned i = static_cast<unsigned>(__builtin_ctzll(m));
        m &= (m - 1ULL);
        sum += static_cast<int>(values.data[i]);
      }

      return static_cast<double>(sum) / static_cast<double>(n);
    }

    /**
     * @brief Compute the Min-node product/min combination with another vector.
     */
    ALPHA_MU_NODISCARD OutcomeVector MinWith(const OutcomeVector& other) const
    {
      if (values.size() != other.values.size())
        throw runtime_error("OutcomeVector size mismatch");

      const unsigned n = static_cast<unsigned>(values.size());
      if (isBinary && other.isBinary)
      {
        const std::uint64_t mA = valid.bits;
        const std::uint64_t mB = other.valid.bits;
        const std::uint64_t outValid = mA | mB;
        const std::uint64_t outWin =
          ((winBits & mA) & (~mB | (other.winBits & mB))) |
          ((other.winBits & mB) & ~mA);
        return MakeBinary(n, outValid, outWin);
      }

      OutcomeVector result(n);
      result.valid = valid.Union(other.valid);

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
      std::uint64_t mA = valid.bits;
      std::uint64_t mB = other.valid.bits;
      for (unsigned base = 0U; base < n; base += 16U)
      {
        const std::uint16_t a16 = static_cast<std::uint16_t>(mA & 0xFFFFULL);
        const std::uint16_t b16 = static_cast<std::uint16_t>(mB & 0xFFFFULL);
        mA >>= 16U;
        mB >>= 16U;
        if ((a16 | b16) == 0U)
          continue;
        const int8x16_t va = vld1q_s8(values.data + base);
        const int8x16_t vb = vld1q_s8(other.values.data + base);
        const uint8x16_t maskA = ExpandWorldMask16NEON(a16);
        const uint8x16_t maskB = ExpandWorldMask16NEON(b16);
        const uint8x16_t both = vandq_u8(maskA, maskB);
        const int8x16_t minAB = vminq_s8(va, vb);
        int8x16_t out = vbslq_s8(maskB, vb, vdupq_n_s8(0));
        out = vbslq_s8(maskA, va, out);
        out = vbslq_s8(both, minAB, out);
        vst1q_s8(result.values.data + base, out);
      }
#else
      for (unsigned i = 0U; i < n; i++)
      {
        const bool here = valid.Has(i);
        const bool there = other.valid.Has(i);

        if (here && there)
          result.values.data[i] = min(values.data[i], other.values.data[i]);
        else if (here)
          result.values.data[i] = values.data[i];
        else if (there)
          result.values.data[i] = other.values.data[i];
      }
#endif

      return result;
    }

    /**
     * @brief Zero out worlds that are no longer useful at a Min node.
     */
    ALPHA_MU_NODISCARD OutcomeVector RestrictToUseful(const WorldMask& useful) const
    {
      if (isBinary)
      {
        return MakeBinary(
          static_cast<unsigned>(values.size()),
          valid.bits & useful.bits,
          winBits & useful.bits);
      }

      OutcomeVector result(*this);
      const std::uint64_t dropped = valid.bits & ~useful.bits;
      result.valid = valid.Intersection(useful);
      std::uint64_t m = dropped;
      while (m != 0ULL)
      {
        const unsigned i = static_cast<unsigned>(__builtin_ctzll(m));
        m &= (m - 1ULL);
        result.values.data[i] = 0;
      }
      return result;
    }

    /**
     * @brief Fill missing worlds with optimistic values for dominance checks.
     */
    ALPHA_MU_NODISCARD OutcomeVector CompleteOptimistically(
      const WorldMask& useful,
      const OutcomeVector& optimistic) const
    {
      const unsigned n = static_cast<unsigned>(values.size());
      const std::uint64_t fullMask =
        (n == 0U ? 0ULL : (n >= 64U ? ~0ULL : ((1ULL << n) - 1ULL)));

      if (isBinary && optimistic.isBinary)
      {
        const std::uint64_t missing = fullMask & ~valid.bits;
        const std::uint64_t nonUsefulFill = missing & ~useful.bits;
        const std::uint64_t optFill =
          missing & useful.bits & optimistic.valid.bits;
        const std::uint64_t outValid = valid.bits | nonUsefulFill | optFill;
        const std::uint64_t outWin =
          (winBits & valid.bits) | (optimistic.winBits & optFill);
        return MakeBinary(n, outValid, outWin);
      }

      OutcomeVector result(*this);
      result.isBinary = false;
      result.winBits = 0ULL;
      std::uint64_t missing = fullMask & ~result.valid.bits;
      while (missing != 0ULL)
      {
        const unsigned i = static_cast<unsigned>(__builtin_ctzll(missing));
        missing &= (missing - 1ULL);
        const std::uint64_t bit = (1ULL << i);
        if ((useful.bits & bit) == 0ULL)
        {
          result.valid.bits |= bit;
          result.values.data[i] = 0;
        }
        else if ((optimistic.valid.bits & bit) != 0ULL)
        {
          result.valid.bits |= bit;
          result.values.data[i] = optimistic.values.data[i];
        }
      }

      return result;
    }

    /** @brief Render the vector as debug text with `x` for invalid worlds. */
    ALPHA_MU_NODISCARD string ToString() const
    {
      ostringstream oss;
      oss << "[";
      for (unsigned i = 0; i < values.size(); i++)
      {
        if (i != 0)
          oss << " ";
        if (valid.Has(i))
          oss << values[i];
        else
          oss << "x";
      }
      oss << "]";
      return oss.str();
    }
  };


  /**
   * @brief Small-buffer sequence of `OutcomeVector`s (`SBO = 2`).
   */
  class OutcomeVectorList
  {
  public:
    static constexpr size_t kInlineCap = 2U;

    OutcomeVectorList() :
      inlineBuf_{},
      heapBuf_(),
      size_(0U)
    {
    }

    OutcomeVectorList(const OutcomeVectorList& other) :
      inlineBuf_{},
      heapBuf_(),
      size_(other.size_)
    {
      if (other.size_ <= kInlineCap)
      {
        for (size_t i = 0U; i < other.size_; i++)
          inlineBuf_[i] = other.inlineBuf_[i];
      }
      else
      {
        heapBuf_ = other.heapBuf_;
      }
    }

    OutcomeVectorList(OutcomeVectorList&& other) noexcept :
      inlineBuf_{},
      heapBuf_(std::move(other.heapBuf_)),
      size_(other.size_)
    {
      if (size_ <= kInlineCap)
      {
        for (size_t i = 0U; i < size_; i++)
          inlineBuf_[i] = other.inlineBuf_[i];
      }
      other.size_ = 0U;
    }

    OutcomeVectorList& operator=(const OutcomeVectorList& other)
    {
      if (this == &other)
        return *this;
      size_ = other.size_;
      if (size_ <= kInlineCap)
      {
        heapBuf_.clear();
        for (size_t i = 0U; i < size_; i++)
          inlineBuf_[i] = other.inlineBuf_[i];
      }
      else
      {
        heapBuf_ = other.heapBuf_;
      }
      return *this;
    }

    OutcomeVectorList& operator=(OutcomeVectorList&& other) noexcept
    {
      if (this == &other)
        return *this;
      size_ = other.size_;
      if (size_ <= kInlineCap)
      {
        heapBuf_.clear();
        for (size_t i = 0U; i < size_; i++)
          inlineBuf_[i] = other.inlineBuf_[i];
      }
      else
      {
        heapBuf_ = std::move(other.heapBuf_);
      }
      other.size_ = 0U;
      return *this;
    }

    size_t size() const { return size_; }
    bool empty() const { return size_ == 0U; }

    OutcomeVector * data()
    {
      return (size_ <= kInlineCap ? inlineBuf_ : heapBuf_.data());
    }

    const OutcomeVector * data() const
    {
      return (size_ <= kInlineCap ? inlineBuf_ : heapBuf_.data());
    }

    OutcomeVector * begin() { return data(); }
    OutcomeVector * end() { return data() + size_; }
    const OutcomeVector * begin() const { return data(); }
    const OutcomeVector * end() const { return data() + size_; }

    OutcomeVector& operator[](const size_t idx) { return data()[idx]; }
    const OutcomeVector& operator[](const size_t idx) const { return data()[idx]; }

    void clear()
    {
      size_ = 0U;
      heapBuf_.clear();
    }

    void reserve(const size_t cap)
    {
      if (cap > kInlineCap && size_ > kInlineCap)
        heapBuf_.reserve(cap);
    }

    void resize(const size_t newSize)
    {
      if (newSize == size_)
        return;
      if (size_ <= kInlineCap && newSize <= kInlineCap)
      {
        size_ = newSize;
        return;
      }
      if (size_ <= kInlineCap && newSize > kInlineCap)
      {
        heapBuf_.resize(newSize);
        for (size_t i = 0U; i < size_; i++)
          heapBuf_[i] = inlineBuf_[i];
        size_ = newSize;
        return;
      }
      if (size_ > kInlineCap && newSize <= kInlineCap)
      {
        for (size_t i = 0U; i < newSize; i++)
          inlineBuf_[i] = heapBuf_[i];
        heapBuf_.clear();
        size_ = newSize;
        return;
      }
      heapBuf_.resize(newSize);
      size_ = newSize;
    }

    void push_back(const OutcomeVector& v)
    {
      if (size_ < kInlineCap)
      {
        inlineBuf_[size_++] = v;
        return;
      }
      if (size_ == kInlineCap)
      {
        heapBuf_.reserve(4U);
        heapBuf_.push_back(inlineBuf_[0]);
        heapBuf_.push_back(inlineBuf_[1]);
      }
      heapBuf_.push_back(v);
      size_++;
    }

  private:
    OutcomeVector inlineBuf_[kInlineCap];
    vector<OutcomeVector> heapBuf_;
    size_t size_;
  };


  /**
   * @brief Non-dominated set of outcome vectors.
   */
  struct ParetoFront
  {
    unsigned worldCount;
    OutcomeVectorList vectors;

    explicit ParetoFront(const unsigned worldCountArg = 0) :
      worldCount(worldCountArg),
      vectors()
    {
    }

    /** @brief Insert a vector and discard any newly dominated incumbents. */
    void Insert(const OutcomeVector& candidate)
    {
      NoteFrontInsertAttempt();
      const size_t n = vectors.size();
      const OutcomeVector * const ptr = vectors.data();
      for (size_t i = 0U; i < n; i++)
      {
        if (ptr[i].Dominates(candidate))
        {
          NoteFrontInsertRejectedByDominance();
          return;
        }
      }

      size_t writeIdx = 0U;
      unsigned removed = 0U;
      OutcomeVector * const mutPtr = vectors.data();
      for (size_t readIdx = 0U; readIdx < n; readIdx++)
      {
        if (! candidate.Dominates(mutPtr[readIdx]))
        {
          if (writeIdx != readIdx)
            mutPtr[writeIdx] = mutPtr[readIdx];
          writeIdx++;
        }
        else
        {
          removed++;
        }
      }

      vectors.resize(writeIdx);
      vectors.push_back(candidate);
      NoteFrontInsertAccepted(removed);
    }

    /** @brief Return whether every vector in @p other is dominated here. */
    ALPHA_MU_NODISCARD bool DominatesFront(const ParetoFront& other) const
    {
      for (const auto& otherVector : other.vectors)
      {
        bool found = false;
        for (const auto& existing : vectors)
        {
          if (existing.Dominates(otherVector))
          {
            found = true;
            break;
          }
        }

        if (! found)
          return false;
      }
      return true;
    }

    /** @brief Return whether every vector in @p other is strictly dominated by at least one vector here. */
    ALPHA_MU_NODISCARD bool StrictlyDominatesFront(const ParetoFront& other) const
    {
      if (other.vectors.empty())
        return ! vectors.empty();

      for (const auto& otherVector : other.vectors)
      {
        bool found = false;
        for (const auto& existing : vectors)
        {
          if (existing.Dominates(otherVector) && ! otherVector.Dominates(existing))
          {
            found = true;
            break;
          }
        }

        if (! found)
          return false;
      }
      return true;
    }

    /**
     * @brief Return the best mean score over the front.
     *
     * The solver uses this as the root `mu` value for iterative deepening and
     * the root-cut optimization.
     */
    ALPHA_MU_NODISCARD double Mu() const
    {
      double best = 0.0;
      for (const auto& vector : vectors)
        best = max(best, vector.Mean());
      return best;
    }

    /** @brief Perform the alpha-mu Max-node union/merge operation. */
    static ParetoFront MaxMerge(
      const ParetoFront& left,
      const ParetoFront& right)
    {
      NoteMaxMergeCall();
      ParetoFront result(left.worldCount);
      for (const auto& vector : left.vectors)
        result.Insert(vector);
      for (const auto& vector : right.vectors)
        result.Insert(vector);
      return result;
    }

    /** @brief Perform the alpha-mu Min-node product/min operation. */
    static ParetoFront MinProduct(
      const ParetoFront& left,
      const ParetoFront& right)
    {
      NoteMinProductCall();
      ParetoFront result(left.worldCount);
      for (const auto& leftVector : left.vectors)
      {
        for (const auto& rightVector : right.vectors)
          result.Insert(leftVector.MinWith(rightVector));
      }
      return result;
    }

    /**
     * @brief Compute the useful worlds still capable of affecting Min backup.
     *
     * This implements the optimization-paper notion of useful worlds.
     */
    ALPHA_MU_NODISCARD WorldMask UsefulWorlds() const
    {
      const std::uint64_t fullMask =
        (worldCount == 0U ? 0ULL :
         (worldCount >= 64U ? ~0ULL : ((1ULL << worldCount) - 1ULL)));
      std::uint64_t usefulBits = 0ULL;
      for (const auto& vector : vectors)
      {
        if (vector.isBinary)
        {
          usefulBits |= (~vector.valid.bits | vector.winBits) & fullMask;
        }
        else
        {
          usefulBits |= (~vector.valid.bits) & fullMask;
          std::uint64_t m = vector.valid.bits & ~usefulBits;
          while (m != 0ULL)
          {
            const unsigned w = static_cast<unsigned>(__builtin_ctzll(m));
            m &= (m - 1ULL);
            if (vector.values.data[w] > 0)
              usefulBits |= (1ULL << w);
          }
        }
        if (usefulBits == fullMask)
          break;
      }
      return WorldMask(worldCount, usefulBits);
    }

    /** @brief Return the union of worlds mentioned by any vector in the front. */
    ALPHA_MU_NODISCARD WorldMask ValidWorlds() const
    {
      WorldMask valid = WorldMask::None(worldCount);
      for (const auto& vector : vectors)
        valid = valid.Union(vector.valid);
      return valid;
    }

    /// @brief Apply useful-world reduction to every vector in the front.
    ALPHA_MU_NODISCARD ParetoFront RestrictToUseful(const WorldMask& useful) const
    {
      ParetoFront result(worldCount);
      for (const auto& vector : vectors)
        result.Insert(vector.RestrictToUseful(useful));
      return result;
    }

    /// @brief Optimistically complete every vector for sparse-front comparison.
    ALPHA_MU_NODISCARD ParetoFront CompleteOptimistically(
      const WorldMask& useful,
      const OutcomeVector& optimistic) const
    {
      ParetoFront result(worldCount);
      for (const auto& vector : vectors)
        result.Insert(vector.CompleteOptimistically(useful, optimistic));
      return result;
    }

    /**
     * @brief Return whether some vector wins strictly in every useful world.
     *
     * This is the condition used by the optimization-paper cut-on-win rule.
     */
    ALPHA_MU_NODISCARD bool WinsAll(const WorldMask& useful) const
    {
      const std::uint64_t u = useful.bits;
      if (u == 0ULL)
        return ! vectors.empty();

      for (const auto& vector : vectors)
      {
        if (vector.isBinary)
        {
          if ((vector.winBits & u) == u)
            return true;
          continue;
        }

        if ((vector.valid.bits & u) != u)
          continue;

        std::uint64_t m = u;
        bool wins = true;
        while (m != 0ULL)
        {
          const unsigned w = static_cast<unsigned>(__builtin_ctzll(m));
          m &= (m - 1ULL);
          if (vector.values.data[w] <= 0)
          {
            wins = false;
            break;
          }
        }

        if (wins)
          return true;
      }

      return false;
    }

    /** @brief Render the front as a set of outcome vectors. */
    ALPHA_MU_NODISCARD string ToString() const
    {
      ostringstream oss;
      oss << "{";
      bool first = true;
      for (const auto& vector : vectors)
      {
        if (! first)
          oss << ", ";
        oss << vector.ToString();
        first = false;
      }
      oss << "}";
      return oss.str();
    }
  };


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


  /** @brief Canonical seat numbering used throughout alpha-mu. */
  enum Seat
  {
    SEAT_NORTH = 0,
    SEAT_EAST = 1,
    SEAT_SOUTH = 2,
    SEAT_WEST = 3
  };


  /** @brief Canonical suit numbering used throughout alpha-mu. */
  enum SuitIndex
  {
    SUIT_SPADES = 0,
    SUIT_HEARTS = 1,
    SUIT_DIAMONDS = 2,
    SUIT_CLUBS = 3
  };


  /** @brief Supported world-constraint families for world construction/filtering. */
  enum ConstraintKind
  {
    CONSTRAINT_HAS_CARD = 0,
    CONSTRAINT_NOT_HAS_CARD = 1,
    CONSTRAINT_VOID_SUIT = 2,
    CONSTRAINT_MIN_LENGTH = 3,
    CONSTRAINT_MAX_LENGTH = 4,
    CONSTRAINT_MIN_HCP = 5,
    CONSTRAINT_MAX_HCP = 6,
    CONSTRAINT_BALANCED = 7,
    CONSTRAINT_PARTNERSHIP_MIN_LENGTH = 8,
    CONSTRAINT_PARTNERSHIP_MIN_HCP = 9,
    CONSTRAINT_PARTNERSHIP_MAX_HCP = 10,
    CONSTRAINT_PARTNERSHIP_MAX_LENGTH = 11,
    CONSTRAINT_HAND_TYPE = 12
  };


  /**
   * @brief Auction-side hand-shape categories accepted by the scoped interface.
   *
   * These are consumed as already-derived bidding facts; alpha-mu does not try
   * to interpret the auction itself.
   */
  enum HandType
  {
    HAND_TYPE_BALANCED = 0,
    HAND_TYPE_ONE_SUITER = 1,
    HAND_TYPE_TWO_SUITER = 2,
    HAND_TYPE_THREE_SUITER = 3
  };


  /** @brief Simple PBN-style four-hand world representation. */
  struct ParsedWorld
  {
    string suits[4][4];
  };


  /** @brief Single bridge card play in suit/rank form. */
  struct BridgeMove
  {
    int suit;
    char rank;

    BridgeMove() : suit(0), rank('0') {}

    BridgeMove(
      const int suitArg,
      const char rankArg) :
      suit(suitArg),
      rank(rankArg)
    {
    }

    bool operator==(const BridgeMove& other) const
    {
      return suit == other.suit && rank == other.rank;
    }
  };


  /** @brief Payoff objective evaluated by bridge-backed alpha-mu search. */
  enum AlphaMuObjective
  {
    ALPHA_MU_OBJECTIVE_EXACT_TRICKS = 0,
    ALPHA_MU_OBJECTIVE_CONTRACT_TARGET = 1
  };

  /** @brief Stable text name for an alpha-mu payoff objective. */
  const char * AlphaMuObjectiveName(const AlphaMuObjective objective);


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


  /** @brief Root-level report for one candidate bridge move. */
  struct BridgeRootChildReport
  {
    BridgeMove move;
    ParetoFront front;
    WorldMask validWorlds;
    WorldMask usefulWorlds;
    double mu;
    unsigned searchNodes;
    unsigned ddsLeafCalls;
    double ddsLeafSeconds;

    explicit BridgeRootChildReport(const unsigned worldCount = 0) :
      move(),
      front(worldCount),
      validWorlds(WorldMask::None(worldCount)),
      usefulWorlds(WorldMask::None(worldCount)),
      mu(0.0),
      searchNodes(0),
      ddsLeafCalls(0),
      ddsLeafSeconds(0.0)
    {
    }
  };


  /** @brief Full root report containing all child fronts and the merged root front. */
  struct BridgeRootReport
  {
    vector<BridgeRootChildReport> children;
    ParetoFront rootFront;
    WorldMask validWorlds;
    WorldMask usefulWorlds;
    unsigned searchNodes;
    unsigned ddsLeafCalls;
    double ddsLeafSeconds;

    explicit BridgeRootReport(const unsigned worldCount = 0) :
      children(),
      rootFront(worldCount),
      validWorlds(WorldMask::None(worldCount)),
      usefulWorlds(WorldMask::None(worldCount)),
      searchNodes(0),
      ddsLeafCalls(0),
      ddsLeafSeconds(0.0)
    {
    }
  };


  /** @brief Recorded play-history fact used to constrain legal worlds. */
  struct PlayHistoryEvent
  {
    int player;
    int leadSuit;
    BridgeMove move;

    PlayHistoryEvent() :
      player(0),
      leadSuit(-1),
      move()
    {
    }

    PlayHistoryEvent(
      const int playerArg,
      const int leadSuitArg,
      const BridgeMove& moveArg) :
      player(playerArg),
      leadSuit(leadSuitArg),
      move(moveArg)
    {
    }
  };


  /**
   * @brief Stage-by-stage counts for the shared staged world-filter pipeline.
   *
   * These counts are reported both to the decision runner and to explanation /
   * machine-readable reporting. They therefore describe the actual ordered
   * pipeline applied after constructor-local pruning:
   * known cards, bidding, follow suit, completed-trick replay, current-trick
   * replay, and deterministic downselection after optional deduplication.
   */
  struct WorldGenerationStats
  {
    unsigned candidateWorldCount;
    unsigned afterKnownCardCount;
    unsigned afterBiddingCount;
    unsigned afterFollowSuitCount;
    unsigned afterPlayHistoryCount;
    unsigned afterCurrentTrickCount;
    unsigned afterSamplingCount;
    unsigned finalWorldCount;
    unsigned duplicateWorldsRemoved;
    unsigned sampledOutWorlds;

    WorldGenerationStats() :
      candidateWorldCount(0),
      afterKnownCardCount(0),
      afterBiddingCount(0),
      afterFollowSuitCount(0),
      afterPlayHistoryCount(0),
      afterCurrentTrickCount(0),
      afterSamplingCount(0),
      finalWorldCount(0),
      duplicateWorldsRemoved(0),
      sampledOutWorlds(0)
    {
    }
  };


  /**
   * @brief One externally derived fact about a world.
   *
   * These constraints are the boundary between the alpha-mu world generator and
   * other analysis components such as auction interpretation.
   */
  struct WorldConstraint
  {
    ConstraintKind kind;
    int player;
    int suit;
    char rank;
    int count;

    WorldConstraint() :
      kind(CONSTRAINT_HAS_CARD),
      player(0),
      suit(0),
      rank('0'),
      count(0)
    {
    }

    static WorldConstraint HasCard(
      const int playerArg,
      const int suitArg,
      const char rankArg)
    {
      WorldConstraint c;
      c.kind = CONSTRAINT_HAS_CARD;
      c.player = playerArg;
      c.suit = suitArg;
      c.rank = rankArg;
      return c;
    }

    static WorldConstraint VoidSuit(
      const int playerArg,
      const int suitArg)
    {
      WorldConstraint c;
      c.kind = CONSTRAINT_VOID_SUIT;
      c.player = playerArg;
      c.suit = suitArg;
      return c;
    }

    static WorldConstraint NotHasCard(
      const int playerArg,
      const int suitArg,
      const char rankArg)
    {
      WorldConstraint c;
      c.kind = CONSTRAINT_NOT_HAS_CARD;
      c.player = playerArg;
      c.suit = suitArg;
      c.rank = rankArg;
      return c;
    }

    static WorldConstraint MinLength(
      const int playerArg,
      const int suitArg,
      const int countArg)
    {
      WorldConstraint c;
      c.kind = CONSTRAINT_MIN_LENGTH;
      c.player = playerArg;
      c.suit = suitArg;
      c.count = countArg;
      return c;
    }

    static WorldConstraint MaxLength(
      const int playerArg,
      const int suitArg,
      const int countArg)
    {
      WorldConstraint c;
      c.kind = CONSTRAINT_MAX_LENGTH;
      c.player = playerArg;
      c.suit = suitArg;
      c.count = countArg;
      return c;
    }

    static WorldConstraint MinHCP(
      const int playerArg,
      const int countArg)
    {
      WorldConstraint c;
      c.kind = CONSTRAINT_MIN_HCP;
      c.player = playerArg;
      c.count = countArg;
      return c;
    }

    static WorldConstraint MaxHCP(
      const int playerArg,
      const int countArg)
    {
      WorldConstraint c;
      c.kind = CONSTRAINT_MAX_HCP;
      c.player = playerArg;
      c.count = countArg;
      return c;
    }

    static WorldConstraint Balanced(
      const int playerArg)
    {
      return HandTypeConstraint(playerArg, HAND_TYPE_BALANCED);
    }

    static WorldConstraint HandTypeConstraint(
      const int playerArg,
      const int handTypeArg)
    {
      WorldConstraint c;
      c.kind = CONSTRAINT_HAND_TYPE;
      c.player = playerArg;
      c.count = handTypeArg;
      return c;
    }

    static WorldConstraint PartnershipMinLength(
      const int playerArg,
      const int suitArg,
      const int countArg)
    {
      WorldConstraint c;
      c.kind = CONSTRAINT_PARTNERSHIP_MIN_LENGTH;
      c.player = playerArg;
      c.suit = suitArg;
      c.count = countArg;
      return c;
    }

    static WorldConstraint PartnershipMaxLength(
      const int playerArg,
      const int suitArg,
      const int countArg)
    {
      WorldConstraint c;
      c.kind = CONSTRAINT_PARTNERSHIP_MAX_LENGTH;
      c.player = playerArg;
      c.suit = suitArg;
      c.count = countArg;
      return c;
    }

    static WorldConstraint PartnershipMinHCP(
      const int playerArg,
      const int countArg)
    {
      WorldConstraint c;
      c.kind = CONSTRAINT_PARTNERSHIP_MIN_HCP;
      c.player = playerArg;
      c.count = countArg;
      return c;
    }

    static WorldConstraint PartnershipMaxHCP(
      const int playerArg,
      const int countArg)
    {
      WorldConstraint c;
      c.kind = CONSTRAINT_PARTNERSHIP_MAX_HCP;
      c.player = playerArg;
      c.count = countArg;
      return c;
    }
  };


  /**
   * @brief One soft plausibility preference used only for reporting/ranking.
   *
   * Unlike `WorldConstraint`, a plausibility hint does not reject a world. It
   * contributes a weighted score that can be shown in explanations and used for
   * deterministic ranking of already-surviving worlds.
   */
  struct WorldPlausibilityHint
  {
    WorldConstraint constraint;
    int weight;
    string label;

    WorldPlausibilityHint() :
      constraint(),
      weight(1),
      label()
    {
    }

    static WorldPlausibilityHint Prefer(
      const WorldConstraint& constraintArg,
      const int weightArg = 1,
      const string& labelArg = string())
    {
      WorldPlausibilityHint hint;
      hint.constraint = constraintArg;
      hint.weight = weightArg;
      hint.label = labelArg;
      return hint;
    }
  };


  /**
   * @brief Partial-information package used to generate or explain worlds.
   *
   * The solver separates known cards, bidding facts, follow-suit facts,
   * completed-trick replay, current-trick replay, soft plausibility hints, and
   * deterministic sampling controls so each stage can be tested and explained
   * independently.
   *
   * Contract summary:
   * - `knownCardConstraints`, `biddingConstraints` and
   *   `followSuitConstraints` are hard filters,
   * - `plausibilityHints` are reporting-only ranking inputs,
   * - `playHistory` contains the completed-trick prefix to replay as a hard
   *   legality filter,
   * - `currentTrickHistory` contains the currently open trick prefix to replay
   *   after the completed-trick history,
   * - `deriveFollowSuitConstraints` controls whether deterministic legality
   *   implications are derived from the recorded play,
   * - `deduplicateEquivalentWorlds` applies only after legality replay,
   * - and `sampleLimit` / `samplingSeed` control deterministic downselection of
   *   an oversized surviving pool before the final 64-world search compaction.
   */
  struct BridgeInformationState
  {
    vector<WorldConstraint> knownCardConstraints;
    vector<WorldConstraint> biddingConstraints;
    vector<WorldConstraint> followSuitConstraints;
    vector<WorldPlausibilityHint> plausibilityHints;
    vector<PlayHistoryEvent> playHistory;
    vector<PlayHistoryEvent> currentTrickHistory;
    bool deriveFollowSuitConstraints;
    bool deduplicateEquivalentWorlds;
    unsigned sampleLimit;
    unsigned samplingSeed;

    BridgeInformationState() :
      knownCardConstraints(),
      biddingConstraints(),
      followSuitConstraints(),
      plausibilityHints(),
      playHistory(),
      currentTrickHistory(),
      deriveFollowSuitConstraints(true),
      deduplicateEquivalentWorlds(false),
      sampleLimit(0),
      samplingSeed(0)
    {
    }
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
   *
   * This is a repository-specific extension around the paper algorithm: it turns
   * a partial-information bridge state into a candidate world pool that alpha-mu
   * can search over.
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


  /** @brief Stage counters for constructor-local history-derived pruning. */
  struct HistoryDerivedConstructionStats
  {
    unsigned rawAssignmentCount;
    unsigned afterOwnershipCount;
    unsigned afterCardLocationCount;
    unsigned afterConstructorLengthCount;
    unsigned afterConstructorHCPCount;
    unsigned afterConstructorBalancedCount;
    unsigned afterConstructorConstraintCount;
    unsigned finalWorldCount;

    HistoryDerivedConstructionStats() :
      rawAssignmentCount(0),
      afterOwnershipCount(0),
      afterCardLocationCount(0),
      afterConstructorLengthCount(0),
      afterConstructorHCPCount(0),
      afterConstructorBalancedCount(0),
      afterConstructorConstraintCount(0),
      finalWorldCount(0)
    {
    }
  };


  /** @brief One explanatory acceptance/rejection step for a candidate world. */
  struct WorldExplanationStep
  {
    string stage;
    bool passed;
    string detail;

    WorldExplanationStep() :
      stage(),
      passed(false),
      detail()
    {
    }
  };


  /** @brief Full staged explanation for one candidate world. */
  struct WorldExplanation
  {
    unsigned worldIndex;
    string serializedWorld;
    bool accepted;
    int plausibilityScore;
    int plausibilityMaxScore;
    string rejectionStage;
    string rejectionReason;
    vector<string> satisfiedPlausibilityHints;
    vector<string> unsatisfiedPlausibilityHints;
    vector<WorldExplanationStep> steps;

    WorldExplanation() :
      worldIndex(0),
      serializedWorld(),
      accepted(true),
      plausibilityScore(0),
      plausibilityMaxScore(0),
      rejectionStage(),
      rejectionReason(),
      satisfiedPlausibilityHints(),
      unsatisfiedPlausibilityHints(),
      steps()
    {
    }
  };


  /** @brief Explanation bundle for the staged world-filter pipeline. */
  struct WorldGenerationExplanation
  {
    vector<WorldConstraint> appliedFollowSuitConstraints;
    vector<unsigned> finalWorldIndices;
    WorldMask finalWorldMask;
    vector<unsigned> plausibilityRankedWorldIndices;
    vector<WorldExplanation> worlds;

    WorldGenerationExplanation() :
      appliedFollowSuitConstraints(),
      finalWorldIndices(),
      finalWorldMask(),
      plausibilityRankedWorldIndices(),
      worlds()
    {
    }
  };


  /**
   * @brief Unified staged world-pipeline result used by decision-point assembly.
   *
   * This is the shared handoff between world construction, staged filtering,
   * explanation generation, reporting, and compacted bridge-state assembly. The
   * `activeWorldIndices` field intentionally preserves raw candidate-world ids
   * so the final search state, explanation trace, and machine-readable report
   * all describe the same surviving worlds.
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
  /** @brief Validate that a deal encodes one complete 52-card bridge deal with 13 cards per seat. */
  void ValidateFullDealPBN(const dealPBN& deal, const string& context);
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
  /** @brief Map rank text into ascending rank order for comparisons and sorting. */
  int RankOrder(const char rank);
  /** @brief Convert rank text to DDS numeric rank encoding. */
  int RankValue(const char rank);
  /** @brief Convert DDS numeric rank encoding back to rank text. */
  char RankFromDDSValue(const int value);
  /** @brief Count all remaining cards still present in a world. */
  unsigned WorldCardCount(const ParsedWorld& world);
  /** @brief Count the cards still present in one seat of a world. */
  unsigned WorldSeatCardCount( const ParsedWorld& world, const int player);
  /** @brief Serialize the internal world representation back to compact PBN text. */
  string SerializePBNWorld(const ParsedWorld& world);
  /** @brief Human-readable seat name for diagnostics and explanations. */
  string SeatName(const int seat);
  /** @brief Human-readable suit name for diagnostics and explanations. */
  string SuitName(const int suit);
  /** @brief Return the partner seat in a bridge partnership. */
  int PartnerSeat(const int seat);
  /** @brief Human-readable partnership label anchored at one seat. */
  string PartnershipName(const int seat);
  /** @brief Human-readable card name for diagnostics and explanations. */
  string CardName(const BridgeMove& move);
  /** @brief Check whether a world satisfies one explicit constraint. */
  bool WorldMatchesConstraint( const ParsedWorld& world, const WorldConstraint& constraint);
  /** @brief Remove a played card from the specified seat in a world. */
  void RemoveCardFromWorld( ParsedWorld& world, const int player, const BridgeMove& move);
  /** @brief Render a constraint as explanatory text. */
  string ConstraintToString(const WorldConstraint& constraint);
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
   * @brief Parse the PBN play-card string into PlayHistoryEvent entries.
   *
   * The play string is pairs of (suit-letter, rank-char), e.g. "CTC4CACJ".
   * The opening leader is deal.first; subsequent players follow in seat order.
   */
  vector<PlayHistoryEvent> ParsePBNPlayHistory(
      const playTracePBN& play,
      const int openingLeader,
      const int trumpSuit);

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

  enum AlphaMuDecisionPolicy
  {
    ALPHA_MU_DECISION_POLICY_MU = 0,
    ALPHA_MU_DECISION_POLICY_WEIGHTED = 1
  };

  /** @brief Stable text name for a decision policy used in reports and logs. */
  const char * AlphaMuDecisionPolicyName(const AlphaMuDecisionPolicy policy);

  /** @brief Full explicit request for one post-mortem decision-point analysis. */
  struct AlphaMuDecisionPointRequest
  {
    dealPBN deal;
    int declarerSeat;
    int contractLevel;
    vector<PlayHistoryEvent> playHistory;
    BridgeInformationState informationOverrides;
    int depth;
    unsigned maxWorlds;
    double timeBudgetSeconds;
    int prefixCards;
    unsigned samplingSeed;
    AlphaMuDecisionPolicy decisionPolicy;
    AlphaMuObjective objective;
    int contractTargetTricks;
    int maxWorkers;

    AlphaMuDecisionPointRequest() :
      deal(),
      declarerSeat(0),
      contractLevel(0),
      playHistory(),
      informationOverrides(),
      depth(1),
      maxWorlds(50U),
      timeBudgetSeconds(0.0),
      prefixCards(-1),
      samplingSeed(42U),
      decisionPolicy(ALPHA_MU_DECISION_POLICY_MU),
      objective(ALPHA_MU_OBJECTIVE_EXACT_TRICKS),
      contractTargetTricks(-1),
      maxWorkers(0)
    {
      memset(&deal, 0, sizeof(deal));
      informationOverrides.deriveFollowSuitConstraints = true;
      informationOverrides.deduplicateEquivalentWorlds = true;
    }
  };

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


  /** @brief Result of an end-to-end alpha-mu solve on a single board. */
  struct AlphaMuSolveResult
  {
    BridgeMove chosenMove;
    ParetoFront rootFront;
    BridgeRootReport rootReport;
    WorldGenerationExplanation worldExplanation;
    vector<unsigned> activeWorldIndices;
    vector<string> activeWorldSerializations;
    vector<string> biddingConstraintTexts;
    unsigned worldCount;
    unsigned survivingWorldCount;
    unsigned fullPlayLength;
    unsigned prefixPlayLength;
    int declarerSeat;
    int leaderSeat;
    int contractLevel;
    int contractTrumpSuit;
    int playerToMove;
    bool decisionOnDeclarerSide;
    int depthSearched;
    double worldGenerationSeconds;
    double searchSeconds;
    double ddsLeafSeconds;
    double totalSeconds;
    HistoryDerivedConstructionStats constructorStats;
    WorldGenerationStats worldGenerationStats;
    BridgeSearchStats bridgeSearchStats;
    bool hasActualPlayedMove;
    int actualPlayedBy;
    BridgeMove actualPlayedMove;
    bool hasDDSBestMove;
    BridgeMove ddsBestMove;
    int ddsBestScore;
    bool hasChosenMoveMu;
    double chosenMoveMu;
    bool hasChosenMoveWeightedScore;
    double chosenMoveWeightedScore;
    bool hasActualMoveMu;
    double actualMoveMu;
    bool hasChosenMoveDDSScore;
    int chosenMoveDDSScore;
    bool hasActualMoveDDSScore;
    int actualMoveDDSScore;
    unsigned ddsLeafCalls;
    unsigned searchNodes;
    unsigned long long ttProbes;
    unsigned long long ttHits;
    unsigned long long ttStores;
    unsigned long long ttCollisions;
    AlphaMuDecisionPolicy requestedDecisionPolicy;
    AlphaMuDecisionPolicy appliedDecisionPolicy;
    AlphaMuObjective objective;
    int contractTargetTricks;
    bool valid;

    AlphaMuSolveResult() :
      chosenMove(),
      rootFront(0),
      rootReport(0),
      worldExplanation(),
      activeWorldIndices(),
      activeWorldSerializations(),
      biddingConstraintTexts(),
      worldCount(0),
      survivingWorldCount(0),
      fullPlayLength(0),
      prefixPlayLength(0),
      declarerSeat(0),
      leaderSeat(0),
      contractLevel(0),
      contractTrumpSuit(-1),
      playerToMove(0),
      decisionOnDeclarerSide(false),
      depthSearched(0),
      worldGenerationSeconds(0.0),
      searchSeconds(0.0),
      ddsLeafSeconds(0.0),
      totalSeconds(0.0),
      constructorStats(),
      worldGenerationStats(),
      bridgeSearchStats(),
      hasActualPlayedMove(false),
      actualPlayedBy(0),
      actualPlayedMove(),
      hasDDSBestMove(false),
      ddsBestMove(),
      ddsBestScore(0),
      hasChosenMoveMu(false),
      chosenMoveMu(0.0),
      hasChosenMoveWeightedScore(false),
      chosenMoveWeightedScore(0.0),
      hasActualMoveMu(false),
      actualMoveMu(0.0),
      hasChosenMoveDDSScore(false),
      chosenMoveDDSScore(0),
      hasActualMoveDDSScore(false),
      actualMoveDDSScore(0),
      ddsLeafCalls(0),
      searchNodes(0),
      ttProbes(0),
      ttHits(0),
      ttStores(0),
      ttCollisions(0),
      requestedDecisionPolicy(ALPHA_MU_DECISION_POLICY_MU),
      appliedDecisionPolicy(ALPHA_MU_DECISION_POLICY_MU),
      objective(ALPHA_MU_OBJECTIVE_EXACT_TRICKS),
      contractTargetTricks(0),
      valid(false)
    {
    }
  };

  /** @brief Parsed single-board PBN record used by the exact recommendation path. */
  struct PBNBoardRecord
  {
    string sourcePath;
    string boardLabel;
    dealPBN deal;
    int declarerSeat;
    int contractLevel;
    vector<PlayHistoryEvent> playHistory;

    PBNBoardRecord() :
      sourcePath(),
      boardLabel(),
      deal(),
      declarerSeat(0),
      contractLevel(0),
      playHistory()
    {
      memset(&deal, 0, sizeof(deal));
    }
  };

  /** @brief One exact DDS continuation step emitted for a PBN recommendation line. */
  struct ExactPlayLineStep
  {
    int player;
    BridgeMove move;
    int projectedDeclarerTricks;

    ExactPlayLineStep() :
      player(0),
      move(),
      projectedDeclarerTricks(0)
    {
    }

    ExactPlayLineStep(
      const int playerArg,
      const BridgeMove& moveArg,
      const int projectedDeclarerTricksArg) :
      player(playerArg),
      move(moveArg),
      projectedDeclarerTricks(projectedDeclarerTricksArg)
    {
    }
  };

  /** @brief Exact DDS best-line recommendation derived from one full-information PBN board. */
  struct ExactPlayLineResult
  {
    string sourcePath;
    string boardLabel;
    vector<ExactPlayLineStep> line;
    unsigned prefixPlayLength;
    int declarerSeat;
    int leaderSeat;
    int contractLevel;
    int contractTrumpSuit;
    int playerToMove;
    int currentDeclarerTricks;
    int projectedDeclarerTricks;
    int targetTricks;
    bool makesContract;
    bool valid;
    double totalSeconds;

    ExactPlayLineResult() :
      sourcePath(),
      boardLabel(),
      line(),
      prefixPlayLength(0),
      declarerSeat(0),
      leaderSeat(0),
      contractLevel(0),
      contractTrumpSuit(-1),
      playerToMove(0),
      currentDeclarerTricks(0),
      projectedDeclarerTricks(0),
      targetTricks(0),
      makesContract(false),
      valid(false),
      totalSeconds(0.0)
    {
    }
  };

  /**
   * @brief End-to-end alpha-mu solve with TT and iterative deepening.
   *
   * If timeBudgetSeconds > 0, performs iterative deepening from depth 1 up to
   * the requested depth, stopping when the time budget is exhausted. Returns
   * the result from the deepest completed iteration. Uses TT across iterations.
   * If timeBudgetSeconds <= 0, searches to the requested depth in a single pass.
   */
  AlphaMuSolveResult SolveAlphaMu(
      const dealPBN& deal,
      const int declarerSeat,
      const playTracePBN& play,
      const int depth,
      const unsigned maxWorlds,
      const double timeBudgetSeconds = 0.0,
      const int prefixCards = -1,
      const unsigned samplingSeed = 42U);

  /** @brief Explicit decision-point runner used by the Workstream 3 CLI/API path. */
  AlphaMuSolveResult SolveAlphaMuDecisionPoint(
      const AlphaMuDecisionPointRequest& request);

  /** @brief Load one standard PBN board (`[Deal]`, `[Declarer]`, `[Contract]`, optional `[Play]`). */
  PBNBoardRecord LoadPBNBoardRecord(const string& filePath);

  /** @brief Recommend the exact DDS continuation line for one parsed full-information PBN board. */
  ExactPlayLineResult RecommendExactPlayLine(const PBNBoardRecord& board);

  /** @brief Print a human-readable summary of an alpha-mu solve result. */
  void ReportAlphaMuSolveResult(const AlphaMuSolveResult& result);
  /** @brief Print the exact DDS best-line recommendation for one parsed PBN board. */
  void ReportExactPlayLineResult(const ExactPlayLineResult& result);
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
    static const unsigned MAX_WORLDS = 64;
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
