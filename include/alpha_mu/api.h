/**
 * @file api.h
 * @brief Standalone public C++ API for the DDS Alpha-Mu incomplete-information solver.
 *
 * External C++ callers can include `<alpha_mu/api.h>` and link directly against
 * `libdds` (`-ldds`) without including any internal `src/` headers. C callers
 * can include `<dll.h>` and call `AlphaMuInitDecisionRequestPBN()`,
 * `AlphaMuSolveDecisionPBN()`, `AlphaMuRecommendPlayPBN()`, and
 * `AlphaMuRecommendPlayPBNFile()`.
 */

#ifndef DDS_INCLUDE_ALPHA_MU_API_H
#define DDS_INCLUDE_ALPHA_MU_API_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "../dll.h"

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
  #include <arm_neon.h>
#endif

#if __cplusplus >= 201703L
  #define ALPHA_MU_API_NODISCARD [[nodiscard]]
#else
  #define ALPHA_MU_API_NODISCARD
#endif

namespace alpha_mu
{
  /** @brief Maximum number of simultaneous possible worlds supported in search (`4 * 64`). */
  static constexpr unsigned kMaxAlphaMuWorlds = 256U;

  /** @brief Number of 64-bit words backing `WorldMask` (`256 / 64 = 4`). */
  static constexpr unsigned kMaxWorldMaskWords = 4U;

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
   * @brief Multi-word bit-mask of active possible worlds (`<= 256` worlds)
   *        with zero-overhead single-word inline fast paths when `count <= 64`.
   */
  struct WorldMask
  {
    unsigned count;
    unsigned long long words[kMaxWorldMaskWords];

    WorldMask() noexcept :
      count(0U),
      words{0ULL, 0ULL, 0ULL, 0ULL}
    {
    }

    WorldMask(
      const unsigned countArg,
      const unsigned long long bitsArg) :
      count(countArg),
      words{bitsArg, 0ULL, 0ULL, 0ULL}
    {
      if (count > kMaxAlphaMuWorlds)
      {
        throw std::runtime_error(
          "alpha_mu: WorldMask capacity exceeded (> 256 worlds)");
      }
      if (count < 64U)
      {
        const unsigned long long mask =
          (count == 0U ? 0ULL : ((1ULL << count) - 1ULL));
        words[0] &= mask;
      }
    }

    inline unsigned WordCount() const noexcept
    {
      return (count + 63U) >> 6U;
    }

    static inline unsigned long long ValidWordMask(
      const unsigned totalCount,
      const unsigned wordIdx) noexcept
    {
      const unsigned base = wordIdx << 6U;
      if (base >= totalCount)
        return 0ULL;
      const unsigned rem = totalCount - base;
      return (rem >= 64U ? ~0ULL : ((1ULL << rem) - 1ULL));
    }

    /** @brief Construct a mask containing all world indices in `[0, countArg)`. */
    static WorldMask All(const unsigned countArg)
    {
      if (countArg > kMaxAlphaMuWorlds)
      {
        throw std::runtime_error(
          "alpha_mu: WorldMask capacity exceeded (> 256 worlds)");
      }
      if (countArg <= 64U)
      {
        return WorldMask(
          countArg,
          (countArg == 64U ? ~0ULL :
           (countArg == 0U ? 0ULL : ((1ULL << countArg) - 1ULL))));
      }
      WorldMask out;
      out.count = countArg;
      for (unsigned w = 0U; w < kMaxWorldMaskWords; w++)
        out.words[w] = ValidWordMask(countArg, w);
      return out;
    }

    /** @brief Construct an empty mask with the given world capacity. */
    static WorldMask None(const unsigned countArg)
    {
      if (countArg > kMaxAlphaMuWorlds)
      {
        throw std::runtime_error(
          "alpha_mu: WorldMask capacity exceeded (> 256 worlds)");
      }
      WorldMask out;
      out.count = countArg;
      return out;
    }

    bool operator==(const WorldMask& other) const noexcept
    {
      if (count != other.count)
        return false;
      if (count <= 64U)
        return words[0] == other.words[0];
      return words[0] == other.words[0] &&
             words[1] == other.words[1] &&
             words[2] == other.words[2] &&
             words[3] == other.words[3];
    }

    inline void SetBit(const unsigned index) noexcept
    {
      if (index < count)
        words[index >> 6U] |= (1ULL << (index & 63U));
    }

    inline void ClearBit(const unsigned index) noexcept
    {
      if (index < count)
        words[index >> 6U] &= ~(1ULL << (index & 63U));
    }

    /** @brief Return whether a world index is currently enabled in the mask. */
    ALPHA_MU_API_NODISCARD inline bool Has(const unsigned index) const noexcept
    {
      return index < count &&
        ((words[index >> 6U] & (1ULL << (index & 63U))) != 0ULL);
    }

    /** @brief Count the number of active worlds represented by this mask. */
    ALPHA_MU_API_NODISCARD inline unsigned PopCount() const noexcept
    {
      if (count <= 64U)
        return static_cast<unsigned>(__builtin_popcountll(words[0]));
      return static_cast<unsigned>(
        __builtin_popcountll(words[0]) +
        __builtin_popcountll(words[1]) +
        __builtin_popcountll(words[2]) +
        __builtin_popcountll(words[3]));
    }

    /** @brief Return the lowest set world index (caller must ensure `!Empty()`). */
    ALPHA_MU_API_NODISCARD inline unsigned FirstSetWorld() const noexcept
    {
      if (words[0] != 0ULL)
        return static_cast<unsigned>(__builtin_ctzll(words[0]));
      if (words[1] != 0ULL)
        return 64U + static_cast<unsigned>(__builtin_ctzll(words[1]));
      if (words[2] != 0ULL)
        return 128U + static_cast<unsigned>(__builtin_ctzll(words[2]));
      return 192U + static_cast<unsigned>(__builtin_ctzll(words[3]));
    }

    /** @brief Return whether every bit set here is also set in @p superset. */
    ALPHA_MU_API_NODISCARD inline bool IsSubsetOf(const WorldMask& superset) const noexcept
    {
      if (count <= 64U)
        return (words[0] & ~superset.words[0]) == 0ULL;
      return ((words[0] & ~superset.words[0]) |
              (words[1] & ~superset.words[1]) |
              (words[2] & ~superset.words[2]) |
              (words[3] & ~superset.words[3])) == 0ULL;
    }

    /** @brief Return the set-theoretic union of two world masks. */
    ALPHA_MU_API_NODISCARD inline WorldMask Union(const WorldMask& other) const
    {
      if (count <= 64U)
        return WorldMask(count, words[0] | other.words[0]);
      WorldMask out;
      out.count = count;
      out.words[0] = (words[0] | other.words[0]) & ValidWordMask(count, 0U);
      out.words[1] = (words[1] | other.words[1]) & ValidWordMask(count, 1U);
      out.words[2] = (words[2] | other.words[2]) & ValidWordMask(count, 2U);
      out.words[3] = (words[3] | other.words[3]) & ValidWordMask(count, 3U);
      return out;
    }

    /** @brief Return the set-theoretic intersection of two world masks. */
    ALPHA_MU_API_NODISCARD inline WorldMask Intersection(const WorldMask& other) const
    {
      if (count <= 64U)
        return WorldMask(count, words[0] & other.words[0]);
      WorldMask out;
      out.count = count;
      out.words[0] = words[0] & other.words[0];
      out.words[1] = words[1] & other.words[1];
      out.words[2] = words[2] & other.words[2];
      out.words[3] = words[3] & other.words[3];
      return out;
    }

    /** @brief Return the population count of `this ∩ other` without constructing a mask. */
    ALPHA_MU_API_NODISCARD inline unsigned IntersectionPopCount(const WorldMask& other) const noexcept
    {
      if (count <= 64U)
        return static_cast<unsigned>(__builtin_popcountll(words[0] & other.words[0]));
      return static_cast<unsigned>(
        __builtin_popcountll(words[0] & other.words[0]) +
        __builtin_popcountll(words[1] & other.words[1]) +
        __builtin_popcountll(words[2] & other.words[2]) +
        __builtin_popcountll(words[3] & other.words[3]));
    }

    /** @brief Return the set-theoretic difference `this \ other`. */
    ALPHA_MU_API_NODISCARD inline WorldMask Difference(const WorldMask& other) const
    {
      if (count <= 64U)
        return WorldMask(count, words[0] & ~other.words[0]);
      WorldMask out;
      out.count = count;
      out.words[0] = words[0] & ~other.words[0];
      out.words[1] = words[1] & ~other.words[1];
      out.words[2] = words[2] & ~other.words[2];
      out.words[3] = words[3] & ~other.words[3];
      return out;
    }

    /** @brief Alias for `Difference(other)` (`this \ other`). */
    ALPHA_MU_API_NODISCARD inline WorldMask Without(const WorldMask& other) const
    {
      return Difference(other);
    }

    /** @brief Return whether no worlds survive in the mask. */
    ALPHA_MU_API_NODISCARD inline bool Empty() const noexcept
    {
      if (count <= 64U)
        return words[0] == 0ULL;
      return (words[0] | words[1] | words[2] | words[3]) == 0ULL;
    }

    /** @brief Invoke `fn(worldIndex)` for every active world in ascending order. */
    template <typename Fn>
    inline void ForEachWorld(Fn&& fn) const
    {
      unsigned long long m0 = words[0];
      while (m0 != 0ULL)
      {
        const unsigned w = static_cast<unsigned>(__builtin_ctzll(m0));
        m0 &= (m0 - 1ULL);
        fn(w);
      }
      if (count <= 64U)
        return;
      for (unsigned wi = 1U; wi < kMaxWorldMaskWords; wi++)
      {
        unsigned long long mw = words[wi];
        const unsigned base = wi << 6U;
        while (mw != 0ULL)
        {
          const unsigned w = static_cast<unsigned>(__builtin_ctzll(mw));
          mw &= (mw - 1ULL);
          fn(base + w);
        }
      }
    }

    /** @brief Render the active world indices in a compact debug form. */
    ALPHA_MU_API_NODISCARD std::string ToString() const
    {
      std::ostringstream oss;
      oss << "{";
      for (unsigned i = 0U; i < count; i++)
      {
        if (i != 0U)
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
   * @brief Small-buffer per-world outcome storage: 64-byte inline fast buffer
   *        for `count <= 64`, with 256-byte heap buffer when `65 <= count <= 256`.
   */
  struct FixedOutcomeValues
  {
    struct UninitTag {};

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

    alignas(128) std::int8_t data[kMaxAlphaMuWorlds];
    std::uint16_t count;

    FixedOutcomeValues() noexcept :
      data{},
      count(0U)
    {
    }

    FixedOutcomeValues(UninitTag, const unsigned worldCount) :
      count(static_cast<std::uint16_t>(worldCount))
    {
      if (worldCount > kMaxAlphaMuWorlds)
        throw std::runtime_error("alpha_mu: OutcomeVector capacity exceeded (> 256 worlds)");
    }

    FixedOutcomeValues(const unsigned worldCount, const int fillVal) :
      count(static_cast<std::uint16_t>(worldCount))
    {
      if (worldCount > kMaxAlphaMuWorlds)
        throw std::runtime_error("alpha_mu: OutcomeVector capacity exceeded (> 256 worlds)");
      const std::size_t clearBytes = (worldCount <= 64U ? 64U : kMaxAlphaMuWorlds);
      std::memset(data, 0, clearBytes);
      if (fillVal != 0)
      {
        const std::int8_t v = static_cast<std::int8_t>(fillVal);
        std::memset(data, static_cast<unsigned char>(v), worldCount);
      }
    }

    explicit FixedOutcomeValues(const std::vector<int>& src) :
      count(static_cast<std::uint16_t>(src.size()))
    {
      if (src.size() > kMaxAlphaMuWorlds)
        throw std::runtime_error("alpha_mu: OutcomeVector capacity exceeded (> 256 worlds)");
      const std::size_t clearBytes = (src.size() <= 64U ? 64U : kMaxAlphaMuWorlds);
      std::memset(data, 0, clearBytes);
      for (std::size_t i = 0U; i < src.size(); i++)
        data[i] = static_cast<std::int8_t>(src[i]);
    }

    FixedOutcomeValues(const FixedOutcomeValues& other) noexcept :
      count(other.count)
    {
      if (count > 0U)
      {
        const std::size_t bytes = (count <= 64U ? 64U : kMaxAlphaMuWorlds);
        std::memcpy(data, other.data, bytes);
      }
    }

    FixedOutcomeValues(FixedOutcomeValues&& other) noexcept :
      count(other.count)
    {
      if (count > 0U)
      {
        const std::size_t bytes = (count <= 64U ? 64U : kMaxAlphaMuWorlds);
        std::memcpy(data, other.data, bytes);
      }
    }

    FixedOutcomeValues& operator=(const FixedOutcomeValues& other) noexcept
    {
      if (this == &other)
        return *this;
      count = other.count;
      if (count > 0U)
      {
        const std::size_t bytes = (count <= 64U ? 64U : kMaxAlphaMuWorlds);
        std::memcpy(data, other.data, bytes);
      }
      return *this;
    }

    FixedOutcomeValues& operator=(FixedOutcomeValues&& other) noexcept
    {
      if (this == &other)
        return *this;
      count = other.count;
      if (count > 0U)
      {
        const std::size_t bytes = (count <= 64U ? 64U : kMaxAlphaMuWorlds);
        std::memcpy(data, other.data, bytes);
      }
      return *this;
    }

    inline std::int8_t * DataPtr() noexcept
    {
      return data;
    }

    inline const std::int8_t * DataPtr() const noexcept
    {
      return data;
    }

    std::size_t size() const noexcept { return static_cast<std::size_t>(count); }
    bool empty() const noexcept { return count == 0U; }

    ValueRef operator[](const std::size_t idx) { return ValueRef{ data + idx }; }
    int operator[](const std::size_t idx) const { return static_cast<int>(data[idx]); }

    bool operator==(const FixedOutcomeValues& other) const
    {
      return count == other.count &&
        (count == 0U ||
         std::memcmp(data, other.data, static_cast<std::size_t>(count)) == 0);
    }
  };

  /**
   * @brief Score vector over the sampled worlds (`<= 256` worlds), aligned to
   *        128-byte Apple Silicon L1/L2 cache lines with zero heap allocations
   *        and unrolled 4x / 16x ARM64 NEON kernels.
   */
  struct alignas(128) OutcomeVector
  {
    WorldMask valid;
    unsigned long long winWords[kMaxWorldMaskWords];
    bool isBinary;
    FixedOutcomeValues values;

    OutcomeVector() noexcept :
      valid(),
      winWords{0ULL, 0ULL, 0ULL, 0ULL},
      isBinary(false),
      values()
    {
    }

    explicit OutcomeVector(const unsigned worldCount) :
      valid(WorldMask::None(worldCount)),
      winWords{0ULL, 0ULL, 0ULL, 0ULL},
      isBinary(false),
      values(worldCount, 0)
    {
    }

    OutcomeVector(
      const WorldMask& validArg,
      const std::vector<int>& valuesArg) :
      valid(validArg),
      winWords{0ULL, 0ULL, 0ULL, 0ULL},
      isBinary(false),
      values(valuesArg)
    {
    }

  private:
    OutcomeVector(
      FixedOutcomeValues::UninitTag tag,
      const WorldMask& validMask,
      const unsigned long long w0,
      const unsigned long long w1,
      const unsigned long long w2,
      const unsigned long long w3) :
      valid(validMask),
      winWords{w0, w1, w2, w3},
      isBinary(true),
      values(tag, validMask.count)
    {
    }

  public:
    /** @brief Construct a binary `{0, 1}` outcome vector for `worldCount <= 64`. */
    static OutcomeVector MakeBinary(
      const unsigned worldCount,
      const std::uint64_t validBits,
      const std::uint64_t winBitsArg)
    {
      const WorldMask validMask(worldCount, validBits);
      const unsigned long long maskedWin =
        static_cast<unsigned long long>(winBitsArg) & validMask.words[0];
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
      OutcomeVector vec(
        FixedOutcomeValues::UninitTag{}, validMask, maskedWin, 0ULL, 0ULL, 0ULL);
      std::int8_t * const dst = vec.values.data;
      const uint8x16_t ones = vdupq_n_u8(1U);
      const uint8x16_t zeros = vdupq_n_u8(0U);
      auto expand16 = [&](const std::uint16_t w16) noexcept -> int8x16_t
      {
        return vreinterpretq_s8_u8(
          w16 == 0U ? zeros : vandq_u8(ExpandWorldMask16NEON(w16), ones));
      };
      vst1q_s8(dst + 0U,  expand16(static_cast<std::uint16_t>(maskedWin & 0xFFFFULL)));
      vst1q_s8(dst + 16U, expand16(static_cast<std::uint16_t>((maskedWin >> 16U) & 0xFFFFULL)));
      vst1q_s8(dst + 32U, expand16(static_cast<std::uint16_t>((maskedWin >> 32U) & 0xFFFFULL)));
      vst1q_s8(dst + 48U, expand16(static_cast<std::uint16_t>((maskedWin >> 48U) & 0xFFFFULL)));
      return vec;
#else
      OutcomeVector vec(worldCount);
      vec.valid = validMask;
      vec.winWords[0] = maskedWin;
      vec.isBinary = true;
      std::int8_t * const dst = vec.values.DataPtr();
      unsigned long long w = maskedWin;
      while (w != 0ULL)
      {
        const unsigned i = static_cast<unsigned>(__builtin_ctzll(w));
        w &= (w - 1ULL);
        dst[i] = 1;
      }
      return vec;
#endif
    }

    /** @brief Construct a multi-word binary `{0, 1}` outcome vector (`worldCount <= 256`). */
    static OutcomeVector MakeBinary(
      const unsigned worldCount,
      const WorldMask& validMask,
      const WorldMask& winMask)
    {
      if (worldCount <= 64U)
        return MakeBinary(worldCount, validMask.words[0], winMask.words[0]);

      const unsigned long long mw0 = winMask.words[0] & validMask.words[0];
      const unsigned long long mw1 = winMask.words[1] & validMask.words[1];
      const unsigned long long mw2 = winMask.words[2] & validMask.words[2];
      const unsigned long long mw3 = winMask.words[3] & validMask.words[3];
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
      OutcomeVector vec(
        FixedOutcomeValues::UninitTag{}, validMask, mw0, mw1, mw2, mw3);
      std::int8_t * const dst = vec.values.data;
      const uint8x16_t ones = vdupq_n_u8(1U);
      const uint8x16_t zeros = vdupq_n_u8(0U);
      auto storeWord64 = [&](std::int8_t * out, const unsigned long long w) noexcept
      {
        vst1q_s8(out + 0U,  vreinterpretq_s8_u8((w & 0xFFFFULL) == 0ULL ? zeros : vandq_u8(ExpandWorldMask16NEON(static_cast<std::uint16_t>(w)), ones)));
        vst1q_s8(out + 16U, vreinterpretq_s8_u8(((w >> 16U) & 0xFFFFULL) == 0ULL ? zeros : vandq_u8(ExpandWorldMask16NEON(static_cast<std::uint16_t>(w >> 16U)), ones)));
        vst1q_s8(out + 32U, vreinterpretq_s8_u8(((w >> 32U) & 0xFFFFULL) == 0ULL ? zeros : vandq_u8(ExpandWorldMask16NEON(static_cast<std::uint16_t>(w >> 32U)), ones)));
        vst1q_s8(out + 48U, vreinterpretq_s8_u8(((w >> 48U) & 0xFFFFULL) == 0ULL ? zeros : vandq_u8(ExpandWorldMask16NEON(static_cast<std::uint16_t>(w >> 48U)), ones)));
      };
      storeWord64(dst + 0U,   mw0);
      storeWord64(dst + 64U,  mw1);
      storeWord64(dst + 128U, mw2);
      storeWord64(dst + 192U, mw3);
      return vec;
#else
      OutcomeVector vec(worldCount);
      vec.valid = validMask;
      vec.winWords[0] = mw0;
      vec.winWords[1] = mw1;
      vec.winWords[2] = mw2;
      vec.winWords[3] = mw3;
      vec.isBinary = true;
      std::int8_t * const dst = vec.values.DataPtr();
      for (unsigned wi = 0U; wi < validMask.WordCount(); wi++)
      {
        unsigned long long w = vec.winWords[wi];
        const unsigned base = wi << 6U;
        while (w != 0ULL)
        {
          const unsigned b = static_cast<unsigned>(__builtin_ctzll(w));
          w &= (w - 1ULL);
          dst[base + b] = 1;
        }
      }
      return vec;
#endif
    }

    /** @brief Return whether this vector weakly dominates another vector. */
    ALPHA_MU_API_NODISCARD bool Dominates(const OutcomeVector& other) const
    {
      if (! (valid == other.valid))
        return false;

      if (isBinary && other.isBinary)
      {
        if (valid.count <= 64U)
          return ((other.winWords[0] & ~winWords[0]) & valid.words[0]) == 0ULL;
        return (((other.winWords[0] & ~winWords[0]) & valid.words[0]) |
                ((other.winWords[1] & ~winWords[1]) & valid.words[1]) |
                ((other.winWords[2] & ~winWords[2]) & valid.words[2]) |
                ((other.winWords[3] & ~winWords[3]) & valid.words[3])) == 0ULL;
      }

      if (valid.Empty())
        return true;

      const std::int8_t * const aPtr = values.data;
      const std::int8_t * const bPtr = other.values.data;

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
      auto checkWord64 = [&](
        const unsigned wordBase,
        const unsigned long long m) noexcept -> uint8x16_t
      {
        if (m == 0ULL)
          return vdupq_n_u8(0U);
        const uint8x16_t c0 = vandq_u8(
          vcltq_s8(vld1q_s8(aPtr + wordBase + 0U),  vld1q_s8(bPtr + wordBase + 0U)),
          ExpandWorldMask16NEON(static_cast<std::uint16_t>(m)));
        const uint8x16_t c1 = vandq_u8(
          vcltq_s8(vld1q_s8(aPtr + wordBase + 16U), vld1q_s8(bPtr + wordBase + 16U)),
          ExpandWorldMask16NEON(static_cast<std::uint16_t>(m >> 16U)));
        const uint8x16_t c2 = vandq_u8(
          vcltq_s8(vld1q_s8(aPtr + wordBase + 32U), vld1q_s8(bPtr + wordBase + 32U)),
          ExpandWorldMask16NEON(static_cast<std::uint16_t>(m >> 32U)));
        const uint8x16_t c3 = vandq_u8(
          vcltq_s8(vld1q_s8(aPtr + wordBase + 48U), vld1q_s8(bPtr + wordBase + 48U)),
          ExpandWorldMask16NEON(static_cast<std::uint16_t>(m >> 48U)));
        return vorrq_u8(vorrq_u8(c0, c1), vorrq_u8(c2, c3));
      };

      if (valid.count <= 64U)
      {
        return vmaxvq_u8(checkWord64(0U, valid.words[0])) == 0U;
      }

      const uint8x16_t any01 = vorrq_u8(
        checkWord64(0U, valid.words[0]),
        checkWord64(64U, valid.words[1]));
      const uint8x16_t any23 = vorrq_u8(
        checkWord64(128U, valid.words[2]),
        checkWord64(192U, valid.words[3]));
      return vmaxvq_u8(vorrq_u8(any01, any23)) == 0U;
#else
      const unsigned wordsUsed = valid.WordCount();
      for (unsigned wi = 0U; wi < wordsUsed; wi++)
      {
        unsigned long long m = valid.words[wi];
        const unsigned base = wi << 6U;
        while (m != 0ULL)
        {
          const unsigned b = static_cast<unsigned>(__builtin_ctzll(m));
          m &= (m - 1ULL);
          if (aPtr[base + b] < bPtr[base + b])
            return false;
        }
      }
      return true;
#endif
    }

    /** @brief Return the mean score over the currently valid worlds. */
    ALPHA_MU_API_NODISCARD double Mean() const
    {
      if (valid.count <= 64U)
      {
        const unsigned long long m = valid.words[0];
        if (m == 0ULL)
          return 0.0;
        const unsigned n = static_cast<unsigned>(__builtin_popcountll(m));
        if (isBinary)
        {
          return static_cast<double>(__builtin_popcountll(winWords[0] & m)) /
            static_cast<double>(n);
        }
        const std::int8_t * const ptr = values.data;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
        const int8x16_t v0 = vandq_s8(vld1q_s8(ptr + 0U),  vreinterpretq_s8_u8(ExpandWorldMask16NEON(static_cast<std::uint16_t>(m))));
        const int8x16_t v1 = vandq_s8(vld1q_s8(ptr + 16U), vreinterpretq_s8_u8(ExpandWorldMask16NEON(static_cast<std::uint16_t>(m >> 16U))));
        const int8x16_t v2 = vandq_s8(vld1q_s8(ptr + 32U), vreinterpretq_s8_u8(ExpandWorldMask16NEON(static_cast<std::uint16_t>(m >> 32U))));
        const int8x16_t v3 = vandq_s8(vld1q_s8(ptr + 48U), vreinterpretq_s8_u8(ExpandWorldMask16NEON(static_cast<std::uint16_t>(m >> 48U))));
        const int sum =
          static_cast<int>(vaddlvq_s8(v0)) +
          static_cast<int>(vaddlvq_s8(v1)) +
          static_cast<int>(vaddlvq_s8(v2)) +
          static_cast<int>(vaddlvq_s8(v3));
        return static_cast<double>(sum) / static_cast<double>(n);
#else
        unsigned long long bits = m;
        int sum = 0;
        while (bits != 0ULL)
        {
          const unsigned i = static_cast<unsigned>(__builtin_ctzll(bits));
          bits &= (bits - 1ULL);
          sum += static_cast<int>(ptr[i]);
        }
        return static_cast<double>(sum) / static_cast<double>(n);
#endif
      }

      const unsigned n = valid.PopCount();
      if (n == 0U)
        return 0.0;

      if (isBinary)
      {
        const unsigned wins = static_cast<unsigned>(
          __builtin_popcountll(winWords[0] & valid.words[0]) +
          __builtin_popcountll(winWords[1] & valid.words[1]) +
          __builtin_popcountll(winWords[2] & valid.words[2]) +
          __builtin_popcountll(winWords[3] & valid.words[3]));
        return static_cast<double>(wins) / static_cast<double>(n);
      }

      const std::int8_t * const ptr = values.data;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
      auto sumWord64 = [&](const unsigned wordBase, const unsigned long long m) noexcept -> int
      {
        if (m == 0ULL)
          return 0;
        const int8x16_t v0 = vandq_s8(vld1q_s8(ptr + wordBase + 0U),  vreinterpretq_s8_u8(ExpandWorldMask16NEON(static_cast<std::uint16_t>(m))));
        const int8x16_t v1 = vandq_s8(vld1q_s8(ptr + wordBase + 16U), vreinterpretq_s8_u8(ExpandWorldMask16NEON(static_cast<std::uint16_t>(m >> 16U))));
        const int8x16_t v2 = vandq_s8(vld1q_s8(ptr + wordBase + 32U), vreinterpretq_s8_u8(ExpandWorldMask16NEON(static_cast<std::uint16_t>(m >> 32U))));
        const int8x16_t v3 = vandq_s8(vld1q_s8(ptr + wordBase + 48U), vreinterpretq_s8_u8(ExpandWorldMask16NEON(static_cast<std::uint16_t>(m >> 48U))));
        return static_cast<int>(vaddlvq_s8(v0)) +
               static_cast<int>(vaddlvq_s8(v1)) +
               static_cast<int>(vaddlvq_s8(v2)) +
               static_cast<int>(vaddlvq_s8(v3));
      };
      const int sum =
        sumWord64(0U,   valid.words[0]) +
        sumWord64(64U,  valid.words[1]) +
        sumWord64(128U, valid.words[2]) +
        sumWord64(192U, valid.words[3]);
      return static_cast<double>(sum) / static_cast<double>(n);
#else
      int sum = 0;
      valid.ForEachWorld([&](const unsigned w)
      {
        sum += static_cast<int>(ptr[w]);
      });
      return static_cast<double>(sum) / static_cast<double>(n);
#endif
    }

    /** @brief Compute the Min-node product/min combination with another vector. */
    ALPHA_MU_API_NODISCARD OutcomeVector MinWith(const OutcomeVector& other) const
    {
      if (values.size() != other.values.size())
        throw std::runtime_error("OutcomeVector size mismatch");

      const unsigned n = static_cast<unsigned>(values.size());
      if (isBinary && other.isBinary)
      {
        if (n <= 64U)
        {
          const unsigned long long mA = valid.words[0];
          const unsigned long long mB = other.valid.words[0];
          const unsigned long long outValid = mA | mB;
          const unsigned long long outWin =
            ((winWords[0] & mA) & (~mB | (other.winWords[0] & mB))) |
            ((other.winWords[0] & mB) & ~mA);
          return MakeBinary(n, outValid, outWin);
        }

        WorldMask outValid = WorldMask::None(n);
        WorldMask outWin = WorldMask::None(n);
        for (unsigned wi = 0U; wi < kMaxWorldMaskWords; wi++)
        {
          const unsigned long long mA = valid.words[wi];
          const unsigned long long mB = other.valid.words[wi];
          outValid.words[wi] = mA | mB;
          outWin.words[wi] =
            ((winWords[wi] & mA) & (~mB | (other.winWords[wi] & mB))) |
            ((other.winWords[wi] & mB) & ~mA);
        }
        return MakeBinary(n, outValid, outWin);
      }

      OutcomeVector result(n);
      result.valid = valid.Union(other.valid);
      const std::int8_t * const aPtr = values.data;
      const std::int8_t * const bPtr = other.values.data;
      std::int8_t * const rPtr = result.values.data;

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
      const int8x16_t zeros = vdupq_n_s8(0);
      auto minChunk16 = [&](
        const unsigned off,
        const std::uint16_t a16,
        const std::uint16_t b16) noexcept
      {
        if ((a16 | b16) == 0U)
          return;
        const int8x16_t va = vld1q_s8(aPtr + off);
        const int8x16_t vb = vld1q_s8(bPtr + off);
        const uint8x16_t maskA = ExpandWorldMask16NEON(a16);
        const uint8x16_t maskB = ExpandWorldMask16NEON(b16);
        const uint8x16_t both = vandq_u8(maskA, maskB);
        const int8x16_t minAB = vminq_s8(va, vb);
        int8x16_t out = vbslq_s8(maskB, vb, zeros);
        out = vbslq_s8(maskA, va, out);
        out = vbslq_s8(both, minAB, out);
        vst1q_s8(rPtr + off, out);
      };
      auto minWord64 = [&](
        const unsigned wordBase,
        const unsigned long long mA,
        const unsigned long long mB) noexcept
      {
        if ((mA | mB) == 0ULL)
          return;
        minChunk16(wordBase + 0U,  static_cast<std::uint16_t>(mA),        static_cast<std::uint16_t>(mB));
        minChunk16(wordBase + 16U, static_cast<std::uint16_t>(mA >> 16U), static_cast<std::uint16_t>(mB >> 16U));
        minChunk16(wordBase + 32U, static_cast<std::uint16_t>(mA >> 32U), static_cast<std::uint16_t>(mB >> 32U));
        minChunk16(wordBase + 48U, static_cast<std::uint16_t>(mA >> 48U), static_cast<std::uint16_t>(mB >> 48U));
      };

      if (n <= 64U)
      {
        minWord64(0U, valid.words[0], other.valid.words[0]);
      }
      else
      {
        minWord64(0U,   valid.words[0], other.valid.words[0]);
        minWord64(64U,  valid.words[1], other.valid.words[1]);
        minWord64(128U, valid.words[2], other.valid.words[2]);
        minWord64(192U, valid.words[3], other.valid.words[3]);
      }
#else
      for (unsigned i = 0U; i < n; i++)
      {
        const bool here = valid.Has(i);
        const bool there = other.valid.Has(i);
        if (here && there)
          rPtr[i] = std::min(aPtr[i], bPtr[i]);
        else if (here)
          rPtr[i] = aPtr[i];
        else if (there)
          rPtr[i] = bPtr[i];
      }
#endif
      return result;
    }

    /** @brief Zero out worlds that are no longer useful at a Min node. */
    ALPHA_MU_API_NODISCARD OutcomeVector RestrictToUseful(const WorldMask& useful) const
    {
      const unsigned n = static_cast<unsigned>(values.size());
      if (isBinary)
      {
        if (n <= 64U)
        {
          return MakeBinary(
            n,
            valid.words[0] & useful.words[0],
            winWords[0] & useful.words[0]);
        }
        WorldMask outValid = valid.Intersection(useful);
        WorldMask outWin = WorldMask::None(n);
        for (unsigned wi = 0U; wi < outValid.WordCount(); wi++)
          outWin.words[wi] = winWords[wi] & useful.words[wi];
        return MakeBinary(n, outValid, outWin);
      }

      OutcomeVector result(*this);
      std::int8_t * const rPtr = result.values.DataPtr();
      if (n <= 64U)
      {
        unsigned long long dropped = valid.words[0] & ~useful.words[0];
        result.valid.words[0] = valid.words[0] & useful.words[0];
        while (dropped != 0ULL)
        {
          const unsigned i = static_cast<unsigned>(__builtin_ctzll(dropped));
          dropped &= (dropped - 1ULL);
          rPtr[i] = 0;
        }
        return result;
      }

      const WorldMask dropped = valid.Difference(useful);
      result.valid = valid.Intersection(useful);
      dropped.ForEachWorld([&](const unsigned w)
      {
        rPtr[w] = 0;
      });
      return result;
    }

    /** @brief Fill missing worlds with optimistic values for dominance checks. */
    ALPHA_MU_API_NODISCARD OutcomeVector CompleteOptimistically(
      const WorldMask& useful,
      const OutcomeVector& optimistic) const
    {
      const unsigned n = static_cast<unsigned>(values.size());
      if (isBinary && optimistic.isBinary)
      {
        if (n <= 64U)
        {
          const unsigned long long fullMask = WorldMask::ValidWordMask(n, 0U);
          const unsigned long long missing = fullMask & ~valid.words[0];
          const unsigned long long nonUsefulFill = missing & ~useful.words[0];
          const unsigned long long optFill =
            missing & useful.words[0] & optimistic.valid.words[0];
          const unsigned long long outValid =
            valid.words[0] | nonUsefulFill | optFill;
          const unsigned long long outWin =
            (winWords[0] & valid.words[0]) |
            (optimistic.winWords[0] & optFill);
          return MakeBinary(n, outValid, outWin);
        }

        WorldMask outValid = WorldMask::None(n);
        WorldMask outWin = WorldMask::None(n);
        for (unsigned wi = 0U; wi < outValid.WordCount(); wi++)
        {
          const unsigned long long fullMask = WorldMask::ValidWordMask(n, wi);
          const unsigned long long missing = fullMask & ~valid.words[wi];
          const unsigned long long nonUsefulFill = missing & ~useful.words[wi];
          const unsigned long long optFill =
            missing & useful.words[wi] & optimistic.valid.words[wi];
          outValid.words[wi] = valid.words[wi] | nonUsefulFill | optFill;
          outWin.words[wi] =
            (winWords[wi] & valid.words[wi]) |
            (optimistic.winWords[wi] & optFill);
        }
        return MakeBinary(n, outValid, outWin);
      }

      OutcomeVector result(*this);
      result.isBinary = false;
      for (unsigned wi = 0U; wi < kMaxWorldMaskWords; wi++)
        result.winWords[wi] = 0ULL;

      std::int8_t * const rPtr = result.values.DataPtr();
      const std::int8_t * const oPtr = optimistic.values.DataPtr();
      const unsigned wordsUsed = result.valid.WordCount();
      for (unsigned wi = 0U; wi < wordsUsed; wi++)
      {
        const unsigned long long fullMask = WorldMask::ValidWordMask(n, wi);
        unsigned long long missing = fullMask & ~result.valid.words[wi];
        const unsigned base = wi << 6U;
        while (missing != 0ULL)
        {
          const unsigned b = static_cast<unsigned>(__builtin_ctzll(missing));
          missing &= (missing - 1ULL);
          const unsigned long long bit = (1ULL << b);
          if ((useful.words[wi] & bit) == 0ULL)
          {
            result.valid.words[wi] |= bit;
            rPtr[base + b] = 0;
          }
          else if ((optimistic.valid.words[wi] & bit) != 0ULL)
          {
            result.valid.words[wi] |= bit;
            rPtr[base + b] = oPtr[base + b];
          }
        }
      }
      return result;
    }

    /** @brief Render the vector as debug text with `x` for invalid worlds. */
    ALPHA_MU_API_NODISCARD std::string ToString() const
    {
      std::ostringstream oss;
      oss << "[";
      for (unsigned i = 0U; i < values.size(); i++)
      {
        if (i != 0U)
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
    static constexpr std::size_t kInlineCap = 2U;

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
        for (std::size_t i = 0U; i < other.size_; i++)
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
        for (std::size_t i = 0U; i < size_; i++)
          inlineBuf_[i] = std::move(other.inlineBuf_[i]);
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
        for (std::size_t i = 0U; i < size_; i++)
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
        for (std::size_t i = 0U; i < size_; i++)
          inlineBuf_[i] = std::move(other.inlineBuf_[i]);
      }
      else
      {
        heapBuf_ = std::move(other.heapBuf_);
      }
      other.size_ = 0U;
      return *this;
    }

    std::size_t size() const { return size_; }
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

    OutcomeVector& operator[](const std::size_t idx) { return data()[idx]; }
    const OutcomeVector& operator[](const std::size_t idx) const { return data()[idx]; }

    void clear()
    {
      size_ = 0U;
      heapBuf_.clear();
    }

    void reserve(const std::size_t cap)
    {
      if (cap > kInlineCap && size_ > kInlineCap)
        heapBuf_.reserve(cap);
    }

    void resize(const std::size_t newSize)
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
        for (std::size_t i = 0U; i < size_; i++)
          heapBuf_[i] = std::move(inlineBuf_[i]);
        size_ = newSize;
        return;
      }
      if (size_ > kInlineCap && newSize <= kInlineCap)
      {
        for (std::size_t i = 0U; i < newSize; i++)
          inlineBuf_[i] = std::move(heapBuf_[i]);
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
        heapBuf_.push_back(std::move(inlineBuf_[0]));
        heapBuf_.push_back(std::move(inlineBuf_[1]));
      }
      heapBuf_.push_back(v);
      size_++;
    }

  private:
    OutcomeVector inlineBuf_[kInlineCap];
    std::vector<OutcomeVector> heapBuf_;
    std::size_t size_;
  };

  /**
   * @brief Non-dominated Pareto front of outcome vectors (`<= 256` worlds).
   */
  struct ParetoFront
  {
    unsigned worldCount;
    OutcomeVectorList vectors;

    explicit ParetoFront(const unsigned worldCountArg = 0U) :
      worldCount(worldCountArg),
      vectors()
    {
    }

    /** @brief Insert a vector and discard any newly dominated incumbents. */
    void Insert(const OutcomeVector& candidate)
    {
      NoteFrontInsertAttempt();
      const std::size_t n = vectors.size();
      const OutcomeVector * const ptr = vectors.data();
      for (std::size_t i = 0U; i < n; i++)
      {
        if (ptr[i].Dominates(candidate))
        {
          NoteFrontInsertRejectedByDominance();
          return;
        }
      }

      std::size_t writeIdx = 0U;
      unsigned removed = 0U;
      OutcomeVector * const mutPtr = vectors.data();
      for (std::size_t readIdx = 0U; readIdx < n; readIdx++)
      {
        if (! candidate.Dominates(mutPtr[readIdx]))
        {
          if (writeIdx != readIdx)
            mutPtr[writeIdx] = std::move(mutPtr[readIdx]);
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
    ALPHA_MU_API_NODISCARD bool DominatesFront(const ParetoFront& other) const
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

    /** @brief Return whether every vector in @p other is strictly dominated here. */
    ALPHA_MU_API_NODISCARD bool StrictlyDominatesFront(const ParetoFront& other) const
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

    /** @brief Return the best mean score (`mu`) over the front. */
    ALPHA_MU_API_NODISCARD double Mu() const
    {
      double best = 0.0;
      for (const auto& vector : vectors)
        best = std::max(best, vector.Mean());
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

    /** @brief Compute the useful worlds still capable of affecting Min backup. */
    ALPHA_MU_API_NODISCARD WorldMask UsefulWorlds() const
    {
      if (worldCount <= 64U)
      {
        const unsigned long long fullMask = WorldMask::ValidWordMask(worldCount, 0U);
        unsigned long long usefulBits = 0ULL;
        for (const auto& vector : vectors)
        {
          if (vector.isBinary)
          {
            usefulBits |= (~vector.valid.words[0] | vector.winWords[0]) & fullMask;
          }
          else
          {
            const std::int8_t * const ptr = vector.values.DataPtr();
            usefulBits |= (~vector.valid.words[0]) & fullMask;
            unsigned long long m = vector.valid.words[0] & ~usefulBits;
            while (m != 0ULL)
            {
              const unsigned w = static_cast<unsigned>(__builtin_ctzll(m));
              m &= (m - 1ULL);
              if (ptr[w] > 0)
                usefulBits |= (1ULL << w);
            }
          }
          if (usefulBits == fullMask)
            break;
        }
        return WorldMask(worldCount, usefulBits);
      }

      WorldMask out = WorldMask::None(worldCount);
      const unsigned wordsUsed = out.WordCount();
      for (const auto& vector : vectors)
      {
        const std::int8_t * const ptr = vector.values.DataPtr();
        for (unsigned wi = 0U; wi < wordsUsed; wi++)
        {
          const unsigned long long fullMask = WorldMask::ValidWordMask(worldCount, wi);
          if (vector.isBinary)
          {
            out.words[wi] |= (~vector.valid.words[wi] | vector.winWords[wi]) & fullMask;
          }
          else
          {
            out.words[wi] |= (~vector.valid.words[wi]) & fullMask;
            unsigned long long m = vector.valid.words[wi] & ~out.words[wi];
            const unsigned base = wi << 6U;
            while (m != 0ULL)
            {
              const unsigned b = static_cast<unsigned>(__builtin_ctzll(m));
              m &= (m - 1ULL);
              if (ptr[base + b] > 0)
                out.words[wi] |= (1ULL << b);
            }
          }
        }
      }
      return out;
    }

    /** @brief Return the union of worlds mentioned by any vector in the front. */
    ALPHA_MU_API_NODISCARD WorldMask ValidWorlds() const
    {
      WorldMask valid = WorldMask::None(worldCount);
      for (const auto& vector : vectors)
        valid = valid.Union(vector.valid);
      return valid;
    }

    /** @brief Apply useful-world reduction to every vector in the front. */
    ALPHA_MU_API_NODISCARD ParetoFront RestrictToUseful(const WorldMask& useful) const
    {
      ParetoFront result(worldCount);
      for (const auto& vector : vectors)
        result.Insert(vector.RestrictToUseful(useful));
      return result;
    }

    /** @brief Optimistically complete every vector for sparse-front comparison. */
    ALPHA_MU_API_NODISCARD ParetoFront CompleteOptimistically(
      const WorldMask& useful,
      const OutcomeVector& optimistic) const
    {
      ParetoFront result(worldCount);
      for (const auto& vector : vectors)
        result.Insert(vector.CompleteOptimistically(useful, optimistic));
      return result;
    }

    /** @brief Return whether some vector wins strictly in every useful world. */
    ALPHA_MU_API_NODISCARD bool WinsAll(const WorldMask& useful) const
    {
      if (useful.Empty())
        return ! vectors.empty();

      if (worldCount <= 64U)
      {
        const unsigned long long u = useful.words[0];
        for (const auto& vector : vectors)
        {
          if (vector.isBinary)
          {
            if ((vector.winWords[0] & u) == u)
              return true;
            continue;
          }
          if ((vector.valid.words[0] & u) != u)
            continue;
          const std::int8_t * const ptr = vector.values.DataPtr();
          unsigned long long m = u;
          bool wins = true;
          while (m != 0ULL)
          {
            const unsigned w = static_cast<unsigned>(__builtin_ctzll(m));
            m &= (m - 1ULL);
            if (ptr[w] <= 0)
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

      const unsigned wordsUsed = useful.WordCount();
      for (const auto& vector : vectors)
      {
        if (vector.isBinary)
        {
          bool allWin = true;
          for (unsigned wi = 0U; wi < wordsUsed; wi++)
          {
            const unsigned long long u = useful.words[wi];
            if ((vector.winWords[wi] & u) != u)
            {
              allWin = false;
              break;
            }
          }
          if (allWin)
            return true;
          continue;
        }

        if (! useful.IsSubsetOf(vector.valid))
          continue;

        const std::int8_t * const ptr = vector.values.DataPtr();
        bool wins = true;
        for (unsigned wi = 0U; wi < wordsUsed && wins; wi++)
        {
          unsigned long long m = useful.words[wi];
          const unsigned base = wi << 6U;
          while (m != 0ULL)
          {
            const unsigned b = static_cast<unsigned>(__builtin_ctzll(m));
            m &= (m - 1ULL);
            if (ptr[base + b] <= 0)
            {
              wins = false;
              break;
            }
          }
        }
        if (wins)
          return true;
      }
      return false;
    }

    /** @brief Render the front as a set of outcome vectors. */
    ALPHA_MU_API_NODISCARD std::string ToString() const
    {
      std::ostringstream oss;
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

  /** @brief Auction-side hand-shape categories accepted by the scoped interface. */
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
    std::string suits[4][4];
  };

  /** @brief Single bridge card play in suit/rank form. */
  struct BridgeMove
  {
    int suit;
    char rank;

    BridgeMove() : suit(0), rank('0') {}

    BridgeMove(const int suitArg, const char rankArg) :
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

  const char * AlphaMuObjectiveName(const AlphaMuObjective objective);

  /** @brief Downselection policy when surviving worlds exceed `sampleLimit`. */
  enum AlphaMuSamplingPolicy
  {
    ALPHA_MU_SAMPLING_AUTO = 0,
    ALPHA_MU_SAMPLING_CANONICAL = 1,
    ALPHA_MU_SAMPLING_HASH_STRIDE = 1,
    ALPHA_MU_SAMPLING_STRATIFIED = 2
  };

  const char * AlphaMuSamplingPolicyName(const AlphaMuSamplingPolicy policy);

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

    explicit BridgeRootChildReport(const unsigned worldCount = 0U) :
      move(),
      front(worldCount),
      validWorlds(WorldMask::None(worldCount)),
      usefulWorlds(WorldMask::None(worldCount)),
      mu(0.0),
      searchNodes(0U),
      ddsLeafCalls(0U),
      ddsLeafSeconds(0.0)
    {
    }
  };

  /** @brief Full root report containing all child fronts and the merged root front. */
  struct BridgeRootReport
  {
    std::vector<BridgeRootChildReport> children;
    ParetoFront rootFront;
    WorldMask validWorlds;
    WorldMask usefulWorlds;
    unsigned searchNodes;
    unsigned ddsLeafCalls;
    double ddsLeafSeconds;

    explicit BridgeRootReport(const unsigned worldCount = 0U) :
      children(),
      rootFront(worldCount),
      validWorlds(WorldMask::None(worldCount)),
      usefulWorlds(WorldMask::None(worldCount)),
      searchNodes(0U),
      ddsLeafCalls(0U),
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

  /** @brief Stage-by-stage counts for the shared staged world-filter pipeline. */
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
      candidateWorldCount(0U),
      afterKnownCardCount(0U),
      afterBiddingCount(0U),
      afterFollowSuitCount(0U),
      afterPlayHistoryCount(0U),
      afterCurrentTrickCount(0U),
      afterSamplingCount(0U),
      finalWorldCount(0U),
      duplicateWorldsRemoved(0U),
      sampledOutWorlds(0U)
    {
    }
  };

  /** @brief One externally derived hard constraint about a world. */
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

    static WorldConstraint HasCard(const int playerArg, const int suitArg, const char rankArg)
    {
      WorldConstraint c;
      c.kind = CONSTRAINT_HAS_CARD;
      c.player = playerArg;
      c.suit = suitArg;
      c.rank = rankArg;
      return c;
    }

    static WorldConstraint VoidSuit(const int playerArg, const int suitArg)
    {
      WorldConstraint c;
      c.kind = CONSTRAINT_VOID_SUIT;
      c.player = playerArg;
      c.suit = suitArg;
      return c;
    }

    static WorldConstraint NotHasCard(const int playerArg, const int suitArg, const char rankArg)
    {
      WorldConstraint c;
      c.kind = CONSTRAINT_NOT_HAS_CARD;
      c.player = playerArg;
      c.suit = suitArg;
      c.rank = rankArg;
      return c;
    }

    static WorldConstraint MinLength(const int playerArg, const int suitArg, const int countArg)
    {
      WorldConstraint c;
      c.kind = CONSTRAINT_MIN_LENGTH;
      c.player = playerArg;
      c.suit = suitArg;
      c.count = countArg;
      return c;
    }

    static WorldConstraint MaxLength(const int playerArg, const int suitArg, const int countArg)
    {
      WorldConstraint c;
      c.kind = CONSTRAINT_MAX_LENGTH;
      c.player = playerArg;
      c.suit = suitArg;
      c.count = countArg;
      return c;
    }

    static WorldConstraint MinHCP(const int playerArg, const int countArg)
    {
      WorldConstraint c;
      c.kind = CONSTRAINT_MIN_HCP;
      c.player = playerArg;
      c.count = countArg;
      return c;
    }

    static WorldConstraint MaxHCP(const int playerArg, const int countArg)
    {
      WorldConstraint c;
      c.kind = CONSTRAINT_MAX_HCP;
      c.player = playerArg;
      c.count = countArg;
      return c;
    }

    static WorldConstraint Balanced(const int playerArg)
    {
      return HandTypeConstraint(playerArg, HAND_TYPE_BALANCED);
    }

    static WorldConstraint HandTypeConstraint(const int playerArg, const int handTypeArg)
    {
      WorldConstraint c;
      c.kind = CONSTRAINT_HAND_TYPE;
      c.player = playerArg;
      c.count = handTypeArg;
      return c;
    }

    static WorldConstraint PartnershipMinLength(const int playerArg, const int suitArg, const int countArg)
    {
      WorldConstraint c;
      c.kind = CONSTRAINT_PARTNERSHIP_MIN_LENGTH;
      c.player = playerArg;
      c.suit = suitArg;
      c.count = countArg;
      return c;
    }

    static WorldConstraint PartnershipMaxLength(const int playerArg, const int suitArg, const int countArg)
    {
      WorldConstraint c;
      c.kind = CONSTRAINT_PARTNERSHIP_MAX_LENGTH;
      c.player = playerArg;
      c.suit = suitArg;
      c.count = countArg;
      return c;
    }

    static WorldConstraint PartnershipMinHCP(const int playerArg, const int countArg)
    {
      WorldConstraint c;
      c.kind = CONSTRAINT_PARTNERSHIP_MIN_HCP;
      c.player = playerArg;
      c.count = countArg;
      return c;
    }

    static WorldConstraint PartnershipMaxHCP(const int playerArg, const int countArg)
    {
      WorldConstraint c;
      c.kind = CONSTRAINT_PARTNERSHIP_MAX_HCP;
      c.player = playerArg;
      c.count = countArg;
      return c;
    }
  };

  /** @brief Soft plausibility preference used for stratified sampling and weighted root choice. */
  struct WorldPlausibilityHint
  {
    WorldConstraint constraint;
    int weight;
    std::string label;

    WorldPlausibilityHint() :
      constraint(),
      weight(1),
      label()
    {
    }

    static WorldPlausibilityHint Prefer(
      const WorldConstraint& constraintArg,
      const int weightArg = 1,
      const std::string& labelArg = std::string())
    {
      WorldPlausibilityHint hint;
      hint.constraint = constraintArg;
      hint.weight = weightArg;
      hint.label = labelArg;
      return hint;
    }
  };

  /** @brief Partial-information package used to generate, sample, or explain worlds. */
  struct BridgeInformationState
  {
    std::vector<WorldConstraint> knownCardConstraints;
    std::vector<WorldConstraint> biddingConstraints;
    std::vector<WorldConstraint> followSuitConstraints;
    std::vector<WorldPlausibilityHint> plausibilityHints;
    std::vector<PlayHistoryEvent> playHistory;
    std::vector<PlayHistoryEvent> currentTrickHistory;
    bool deriveFollowSuitConstraints;
    bool deduplicateEquivalentWorlds;
    unsigned sampleLimit;
    unsigned samplingSeed;
    AlphaMuSamplingPolicy samplingPolicy;

    BridgeInformationState() :
      knownCardConstraints(),
      biddingConstraints(),
      followSuitConstraints(),
      plausibilityHints(),
      playHistory(),
      currentTrickHistory(),
      deriveFollowSuitConstraints(true),
      deduplicateEquivalentWorlds(false),
      sampleLimit(0U),
      samplingSeed(0U),
      samplingPolicy(ALPHA_MU_SAMPLING_AUTO)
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
      rawAssignmentCount(0U),
      afterOwnershipCount(0U),
      afterCardLocationCount(0U),
      afterConstructorLengthCount(0U),
      afterConstructorHCPCount(0U),
      afterConstructorBalancedCount(0U),
      afterConstructorConstraintCount(0U),
      finalWorldCount(0U)
    {
    }
  };

  /** @brief One explanatory acceptance/rejection step for a candidate world. */
  struct WorldExplanationStep
  {
    std::string stage;
    bool passed;
    std::string detail;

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
    std::string serializedWorld;
    bool accepted;
    int plausibilityScore;
    int plausibilityMaxScore;
    std::string rejectionStage;
    std::string rejectionReason;
    std::vector<std::string> satisfiedPlausibilityHints;
    std::vector<std::string> unsatisfiedPlausibilityHints;
    std::vector<WorldExplanationStep> steps;

    WorldExplanation() :
      worldIndex(0U),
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
    std::vector<WorldConstraint> appliedFollowSuitConstraints;
    std::vector<unsigned> finalWorldIndices;
    WorldMask finalWorldMask;
    std::vector<unsigned> plausibilityRankedWorldIndices;
    std::vector<WorldExplanation> worlds;

    WorldGenerationExplanation() :
      appliedFollowSuitConstraints(),
      finalWorldIndices(),
      finalWorldMask(),
      plausibilityRankedWorldIndices(),
      worlds()
    {
    }
  };

  enum AlphaMuDecisionPolicy
  {
    ALPHA_MU_DECISION_POLICY_MU = 0,
    ALPHA_MU_DECISION_POLICY_WEIGHTED = 1
  };

  const char * AlphaMuDecisionPolicyName(const AlphaMuDecisionPolicy policy);

  /** @brief Full explicit request for one incomplete-information decision-point analysis. */
  struct AlphaMuDecisionPointRequest
  {
    dealPBN deal;
    int declarerSeat;
    int contractLevel;
    std::vector<PlayHistoryEvent> playHistory;
    BridgeInformationState informationOverrides;
    int depth;
    unsigned maxWorlds;
    double timeBudgetSeconds;
    int prefixCards;
    unsigned samplingSeed;
    AlphaMuSamplingPolicy samplingPolicy;
    AlphaMuDecisionPolicy decisionPolicy;
    AlphaMuObjective objective;
    int contractTargetTricks;
    int maxWorkers;
    bool quietConsole;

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
      samplingPolicy(ALPHA_MU_SAMPLING_AUTO),
      decisionPolicy(ALPHA_MU_DECISION_POLICY_MU),
      objective(ALPHA_MU_OBJECTIVE_EXACT_TRICKS),
      contractTargetTricks(-1),
      maxWorkers(0),
      quietConsole(false)
    {
      std::memset(&deal, 0, sizeof(deal));
      informationOverrides.deriveFollowSuitConstraints = true;
      informationOverrides.deduplicateEquivalentWorlds = true;
    }
  };

  /** @brief Result of an end-to-end alpha-mu solve on a single decision point. */
  struct AlphaMuSolveResult
  {
    BridgeMove chosenMove;
    ParetoFront rootFront;
    BridgeRootReport rootReport;
    WorldGenerationExplanation worldExplanation;
    std::vector<unsigned> activeWorldIndices;
    std::vector<std::string> activeWorldSerializations;
    std::vector<std::string> biddingConstraintTexts;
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
      rootFront(0U),
      rootReport(0U),
      worldExplanation(),
      activeWorldIndices(),
      activeWorldSerializations(),
      biddingConstraintTexts(),
      worldCount(0U),
      survivingWorldCount(0U),
      fullPlayLength(0U),
      prefixPlayLength(0U),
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
      ddsLeafCalls(0U),
      searchNodes(0U),
      ttProbes(0ULL),
      ttHits(0ULL),
      ttStores(0ULL),
      ttCollisions(0ULL),
      requestedDecisionPolicy(ALPHA_MU_DECISION_POLICY_MU),
      appliedDecisionPolicy(ALPHA_MU_DECISION_POLICY_MU),
      objective(ALPHA_MU_OBJECTIVE_EXACT_TRICKS),
      contractTargetTricks(0),
      valid(false)
    {
    }
  };

  /** @brief Parsed PBN board record (`[Deal]`, `[Declarer]`, `[Contract]`, optional `[Play]`). */
  struct PBNBoardRecord
  {
    std::string sourcePath;
    std::string boardLabel;
    dealPBN deal;
    int declarerSeat;
    int contractLevel;
    std::vector<PlayHistoryEvent> playHistory;

    PBNBoardRecord() :
      sourcePath(),
      boardLabel(),
      deal(),
      declarerSeat(0),
      contractLevel(0),
      playHistory()
    {
      std::memset(&deal, 0, sizeof(deal));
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
    std::string sourcePath;
    std::string boardLabel;
    std::vector<ExactPlayLineStep> line;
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
      prefixPlayLength(0U),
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

  /** @brief Parse a PBN play-card string into `PlayHistoryEvent` entries. */
  std::vector<PlayHistoryEvent> ParsePBNPlayHistory(
    const playTracePBN& play,
    const int openingLeader,
    const int trumpSuit);

  /** @brief Validate that a `dealPBN` encodes a complete 52-card deal with 13 cards per seat. */
  void ValidateFullDealPBN(const dealPBN& deal, const std::string& context);

  /** @brief Human-readable seat / suit / card / constraint formatting helpers. */
  std::string SeatName(const int seat);
  std::string SuitName(const int suit);
  std::string CardName(const BridgeMove& move);
  std::string ConstraintToString(const WorldConstraint& constraint);

  /** @brief End-to-end alpha-mu solve convenience wrapper. */
  AlphaMuSolveResult SolveAlphaMu(
    const dealPBN& deal,
    const int declarerSeat,
    const playTracePBN& play,
    const int depth,
    const unsigned maxWorlds,
    const double timeBudgetSeconds = 0.0,
    const int prefixCards = -1,
    const unsigned samplingSeed = 42U);

  /** @brief Solve an explicit incomplete-information bridge decision point. */
  AlphaMuSolveResult SolveAlphaMuDecisionPoint(
    const AlphaMuDecisionPointRequest& request);

  /** @brief Load the first standard PBN board from `filePath`. */
  PBNBoardRecord LoadPBNBoardRecord(const std::string& filePath);

  /** @brief Load all standard PBN boards from a single-board or multi-board PBN file. */
  std::vector<PBNBoardRecord> LoadPBNBoardRecords(const std::string& filePath);

  /** @brief Recommend the exact DDS continuation line for one parsed PBN board. */
  ExactPlayLineResult RecommendExactPlayLine(const PBNBoardRecord& board);

  /** @brief Print human-readable summaries to `std::cout`. */
  void ReportAlphaMuSolveResult(const AlphaMuSolveResult& result);
  void ReportExactPlayLineResult(const ExactPlayLineResult& result);

  /** @brief Format structured RFC 8259 JSON payloads for GUI / tool integration. */
  std::string FormatAlphaMuSolveResultJSON(const AlphaMuSolveResult& result);
  std::string FormatAlphaMuSolveResultsJSON(const std::vector<AlphaMuSolveResult>& results);
  std::string FormatExactPlayLineResultJSON(const ExactPlayLineResult& result);

  /**
   * @brief Parse CLI constraint and plausibility tokens or load them from a JSON file.
   *
   * Supported constraint tokens include `has_card:E:S:Q`, `not_has_card:W:H:T`,
   * `min_length:E:S:5`, `max_length:W:D:2`, `min_hcp:E:12`, `max_hcp:W:10`,
   * `balanced:E`, `hand_type:E:one_suiter`, `partnership_min_length:E:H:8`,
   * `partnership_max_length:E:H:9`, `partnership_min_hcp:E:20`, and
   * `partnership_max_hcp:E:24`.
   */
  WorldConstraint ParseAlphaMuConstraintToken(const std::string& token);
  WorldPlausibilityHint ParseAlphaMuPlausibilityToken(const std::string& token);
  void LoadAlphaMuConstraintsJSON(
    const std::string& filePath,
    std::vector<WorldConstraint>& constraintsOut,
    std::vector<WorldPlausibilityHint>& hintsOut);
  std::string FormatExactPlayLineResultsJSON(const std::vector<ExactPlayLineResult>& results);
}

#undef ALPHA_MU_API_NODISCARD

#endif

