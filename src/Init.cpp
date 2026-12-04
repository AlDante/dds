/*
   DDS, a bridge double dummy solver.

   Copyright (C) 2006-2014 by Bo Haglund /
   2014-2018 by Bo Haglund & Soren Hein.

   See LICENSE and README.
*/


#include <algorithm>
#include <string.h>

#include "Init.h"
#include "SafeCopy.h"
#include "System.h"
#include "Scheduler.h"
#include "ThreadMgr.h"
#include "debug.h"


std::recursive_mutex ddsApiMutex;
System sysdep;
Memory memory;
Scheduler scheduler;
ThreadMgr threadMgr;


void InitConstants();

void InitDebugFiles();


int lho[DDS_HANDS] = { 1, 2, 3, 0 };
int rho[DDS_HANDS] = { 3, 0, 1, 2 };
int partner[DDS_HANDS] = { 2, 3, 0, 1 };

// bitMapRank[absolute rank] is the absolute suit corresponding
// to that rank. The absolute rank is 2 .. 14, but it is useful
// for some reason that I have forgotten to have number 15
// set as well :-).

unsigned short int bitMapRank[16] =
{
  0x0000, 0x0000, 0x0001, 0x0002, 0x0004, 0x0008, 0x0010, 0x0020,
  0x0040, 0x0080, 0x0100, 0x0200, 0x0400, 0x0800, 0x1000, 0x2000
};

unsigned char cardRank[16] =
{
  'x', 'x', '2', '3', '4', '5', '6', '7',
  '8', '9', 'T', 'J', 'Q', 'K', 'A', '-'
};

unsigned char cardSuit[DDS_STRAINS] =
{
  'S', 'H', 'D', 'C', 'N'
};


unsigned char cardHand[DDS_HANDS] =
{
  'N', 'E', 'S', 'W'
};

// There is no particular reason for the different types here,
// other than historical ones. They could all be char's for
// memory reasons, or all be int's for performance reasons.

int highestRank[8192];
int lowestRank[8192];
int counttable[8192];
char relRank[8192][15];
unsigned short int winRanks[8192][14];

moveGroupType groupData[8192];


int _initialized = 0;


void STDCALL SetMaxThreads(
  int userThreads)
{
  SetResources(0, userThreads);
}


void STDCALL SetResources(
  int maxMemoryMB,
  int maxThreadsIn)
{
  std::lock_guard<std::recursive_mutex> guard(ddsApiMutex);
  // Figure out system resources.
  int ncores;
  unsigned long long kilobytesFree;
  sysdep.GetHardware(ncores, kilobytesFree);

  // Memory usage will be limited to the lower of:
  // - maxMemoryMB + 30% (if given; statistically this works out)
  // - 70% of free memory
  // - 1800 MB if we're on a 32-bit system.

  const int memMaxGivenMB = (maxMemoryMB == 0 ? 1000000 : 
    static_cast<int>(1.3 * maxMemoryMB));
  const int memMaxFreeMB = static_cast<int>(0.70 * kilobytesFree / 1024);
  const int memMax32bMB = (sizeof(void *) == 4 ? 1800 : 1000000);

  int memMaxMB = min(memMaxGivenMB, memMaxFreeMB);
  memMaxMB = min(memMaxMB, memMax32bMB);

  // The number of threads will be limited by:
  // - If threading set as single-threaded or compiled only 
  //   single-threaded: 1
  // - If threading set as one of the IMPL variants: ncores
  //   whatever the user says (as we currently don't have control)
  // - Otherwise the lower of maxThreads and ncores

  int thrMax;
  if (sysdep.IsSingleThreaded())
    thrMax = 1;
  else if (sysdep.IsIMPL() || maxThreadsIn <= 0)
    thrMax = ncores;
  else
    thrMax = min(maxThreadsIn, ncores);

  // For simplicity we won't vary the amount of memory per thread
  // in the small and large versions.

  int noOfThreads, noOfLargeThreads, noOfSmallThreads;
  const int smallMaxMB = TTSmallMaxMB();
  const int largeMaxMB = TTLargeMaxMB();
  const int smallDefMB = TTSmallDefMB();
  const int largeDefMB = TTLargeDefMB();

  if (thrMax * largeMaxMB <= memMaxMB)
  {
    // We have enough memory for the maximum number of large threads.
    noOfThreads = thrMax;
    noOfLargeThreads = thrMax;
    noOfSmallThreads = 0;
  }
  else if (thrMax * smallMaxMB > memMaxMB)
  {
    // We don't even have enough memory for only small threads.
    // We'll limit the number of threads.
    noOfThreads = static_cast<int>(memMaxMB / 
      static_cast<double>(smallMaxMB));
    noOfLargeThreads = 0;
    noOfSmallThreads = noOfThreads;
  }
  else
  {
    // We'll have a mixture with as many large threads as possible.
    const double d = static_cast<double>(largeMaxMB - smallMaxMB);

    noOfThreads = thrMax;
    noOfLargeThreads = static_cast<int>(
      (memMaxMB - thrMax * smallMaxMB) / d);
    noOfSmallThreads = thrMax - noOfLargeThreads;
  }

  if (noOfThreads < 1)
  {
    noOfThreads = 1;
    noOfLargeThreads = 0;
    noOfSmallThreads = 1;
    if (memMaxMB < smallMaxMB)
      memMaxMB = smallMaxMB;
  }

  sysdep.RegisterParams(noOfThreads, memMaxMB);

  scheduler.RegisterThreads(noOfThreads);

  // Clear the thread memory and fill it up again.
  memory.Resize(0, DDS_TT_SMALL, 0, 0);
  if (noOfLargeThreads > 0)
    memory.Resize(static_cast<unsigned>(noOfLargeThreads),
      DDS_TT_LARGE, largeDefMB, largeMaxMB);
  if (noOfSmallThreads > 0)
    memory.Resize(static_cast<unsigned>(noOfThreads),
      DDS_TT_SMALL, smallDefMB, smallMaxMB);

  threadMgr.Reset(noOfThreads);

  InitDebugFiles();

  if (! _initialized)
  {
    _initialized = 1;
    InitConstants();
  }
}


int STDCALL SetThreading(
  int code)
{
  std::lock_guard<std::recursive_mutex> guard(ddsApiMutex);
  return sysdep.PreferThreading(static_cast<unsigned>(code));
}


void InitConstants()
{
  // highestRank[aggr] is the highest absolute rank in the
  // suit represented by aggr. The absolute rank is 2 .. 14.
  // Similarly for lowestRank.
  highestRank[0] = 0;
  lowestRank [0] = 0;
  for (int aggr = 1; aggr < 8192; aggr++)
  {
    for (int r = 14; r >= 2; r--)
    {
      if (aggr & bitMapRank[r])
      {
        highestRank[aggr] = r;
        break;
      }
    }
    for (int r = 2; r <= 14; r++)
    {
      if (aggr & bitMapRank[r])
      {
        lowestRank[aggr] = r;
        break;
      }
    }
  }

  // The use of the counttable to give the number of bits set to
  // one in an integer follows an implementation by Thomas Andrews.

  // counttable[aggr] is the number of '1' bits (binary weight)
  // in aggr.
  for (int aggr = 0; aggr < 8192; aggr++)
  {
    counttable[aggr] = 0;
    for (int r = 0; r < 13; r++)
    {
      if (aggr & (1 << r))
      {
        counttable[aggr]++;
      }
    }
  }

  // relRank[aggr][absolute rank] is the relative rank of
  // that absolute rank in the suit represented by aggr.
  // The relative rank is 2 .. 14.
  memset(relRank[0], 0, 15);
  for (int aggr = 1; aggr < 8192; aggr++)
  {
    char ord = 0;
    for (int r = 14; r >= 2; r--)
    {
      if (aggr & bitMapRank[r])
      {
        ord++;
        relRank[aggr][r] = ord;
      }
    }
  }

  // winRanks[aggr][leastWin] is the absolute suit represented
  // by aggr, but limited to its top "leastWin" bits.
  for (int aggr = 0; aggr < 8192; aggr++)
  {
    winRanks[aggr][0] = 0;
    for (int leastWin = 1; leastWin < 14; leastWin++)
    {
      int res = 0;
      int nextBitNo = 1;
      for (int r = 14; r >= 2; r--)
      {
        if (aggr & bitMapRank[r])
        {
          if (nextBitNo <= leastWin)
          {
            res |= bitMapRank[r];
            nextBitNo++;
          }
          else
            break;
        }
      }
      winRanks[aggr][leastWin] = static_cast<unsigned short>(res);
    }
  }

  // groupData[ris] is a representation of the suit (ris is
  // "rank in suit") in terms of runs of adjacent bits.
  // 1 1100 1101 0110
  // has 4 runs, so lastGroup is 3, and the entries are
  // 0: 4 and 0x0002, gap 0x0000 (lowest gap unused, though)
  // 1: 6 and 0x0000, gap 0x0008
  // 2: 9 and 0x0040, gap 0x0020
  // 3: 14 and 0x0c00, gap 0x0300

  int topside[15] =
  {
    0x0000, 0x0000, 0x0000, 0x0001, // 2, 3,
    0x0003, 0x0007, 0x000f, 0x001f, // 4, 5, 6, 7,
    0x003f, 0x007f, 0x00ff, 0x01ff, // 8, 9, T, J,
    0x03ff, 0x07ff, 0x0fff          // Q, K, A
  };

  int botside[15] =
  {
    0xffff, 0xffff, 0x1ffe, 0x1ffc, // 2, 3,
    0x1ff8, 0x1ff0, 0x1fe0, 0x1fc0, // 4, 5, 6, 7,
    0x1f80, 0x1f00, 0x1e00, 0x1c00, // 8, 9, T, J,
    0x1800, 0x1000, 0x0000          // Q, K, A
  };

  // So the bit vector in the gap between a top card of K
  // and a bottom card of T is
  // topside[K] = 0x07ff &
  // botside[T] = 0x1e00
  // which is 0x0600, the binary code for QJ.

  groupData[0].lastGroup = -1;

  groupData[1].lastGroup = 0;
  groupData[1].rank[0] = 2;
  groupData[1].sequence[0] = 0;
  groupData[1].fullseq[0] = 1;
  groupData[1].gap[0] = 0;

  int topBitRank = 1;
  int nextBitRank = 0;
  int topBitNo = 2;
  int g;

  for (int ris = 2; ris < 8192; ris++)
  {
    if (ris >= (topBitRank << 1))
    {
      // Next top bit
      nextBitRank = topBitRank;
      topBitRank <<= 1;
      topBitNo++;
    }

    groupData[ris] = groupData[ris ^ topBitRank];

    if (ris & nextBitRank) // 11... Extend group
    {
      g = groupData[ris].lastGroup;
      groupData[ris].rank[g]++;
      groupData[ris].sequence[g] |= nextBitRank;
      groupData[ris].fullseq[g] |= topBitRank;
    }
    else // 10... New group
    {
      g = ++groupData[ris].lastGroup;
      groupData[ris].rank[g] = topBitNo;
      groupData[ris].sequence[g] = 0;
      groupData[ris].fullseq[g] = topBitRank;
      groupData[ris].gap[g] =
        (g == 0 ? topside[topBitNo] :
         (topside[topBitNo] & botside[ groupData[ris].rank[g - 1] ]));
    }
  }
}


void InitDebugFiles()
{
  for (unsigned thrId = 0; thrId < memory.NumThreads(); thrId++)
  {
    ThreadData * thrp = memory.GetPtr(thrId);
    UNUSED(thrp); // To avoid compile errors
    const string send = to_string(thrId) + DDS_DEBUG_SUFFIX;

#ifdef DDS_TOP_LEVEL
    thrp->fileTopLevel.SetName(DDS_TOP_LEVEL_PREFIX + send);
#endif

#ifdef DDS_AB_STATS
    thrp->fileABstats.SetName(DDS_AB_STATS_PREFIX + send);
#endif

#ifdef DDS_AB_HITS
    thrp->fileRetrieved.SetName(DDS_AB_HITS_RETRIEVED_PREFIX + send);
    thrp->fileStored.SetName(DDS_AB_HITS_STORED_PREFIX + send);
#endif

#ifdef DDS_TT_STATS
    thrp->fileTTstats.SetName(DDS_TT_STATS_PREFIX + send);
#endif

#ifdef DDS_TIMING
    thrp->fileTimerList.SetName(DDS_TIMING_PREFIX + send);
#endif

#ifdef DDS_MOVES
    thrp->fileMoves.SetName(DDS_MOVES_PREFIX + send);
#endif
  }
}


void CloseDebugFiles()
{
  for (unsigned thrId = 0; thrId < memory.NumThreads(); thrId++)
  {
    ThreadData * thrp = memory.GetPtr(thrId);
    UNUSED(thrp); // To avoid compiler warning

#ifdef DDS_TOP_LEVEL
    thrp->fileTopLevel.Close();
#endif

#ifdef DDS_AB_STATS
    thrp->fileABstats.Close();
#endif

#ifdef DDS_AB_HITS
    thrp->fileRetrieved.Close();
    thrp->fileStored.Close();
#endif

#ifdef DDS_TT_STATS
    thrp->fileTTstats.Close();
#endif

#ifdef DDS_TIMING
    thrp->fileTimerList.Close();
#endif

#ifdef DDS_MOVES
    thrp->fileMoves.Close();
#endif
  }
}


void SetDeal(
  ThreadData * thrp)
{
  /* Initialization of the rel structure is inspired by
     a solution given by Thomas Andrews */

  for (int s = 0; s < DDS_SUITS; s++)
  {
    thrp->lookAheadPos.aggr[s] = 0;
    for (int h = 0; h < DDS_HANDS; h++)
    {
      thrp->lookAheadPos.rankInSuit[h][s] = thrp->suit[h][s];
      thrp->lookAheadPos.aggr[s] |= thrp->suit[h][s];
    }
  }

  for (int s = 0; s < DDS_SUITS; s++)
  {
    for (int h = 0; h < DDS_HANDS; h++)
      thrp->lookAheadPos.length[h][s] = static_cast<unsigned char>(
        counttable[thrp->lookAheadPos.rankInSuit[h][s]]);
  }

  // Clubs are implicit, for a given trick number.
  for (int h = 0; h < DDS_HANDS; h++)
  {
    thrp->lookAheadPos.handDist[h] =
      static_cast<long long>(
        (thrp->lookAheadPos.length[h][0] << 8) |
        (thrp->lookAheadPos.length[h][1] << 4) |
        (thrp->lookAheadPos.length[h][2] ));
  }
}


namespace
{
  void BuildHandLookupFromSuit(
    const unsigned short int suitArg[DDS_HANDS][DDS_SUITS],
    int (&handLookup)[DDS_SUITS][15])
  {
    std::memset(handLookup, 0, sizeof(handLookup));
    for (int h = 1; h < DDS_HANDS; h++)
    {
      for (int s = 0; s < DDS_SUITS; s++)
      {
        unsigned m = static_cast<unsigned>(suitArg[h][s]) & 0x1FFFU;
        while (m != 0U)
        {
          const unsigned bit = static_cast<unsigned>(__builtin_ctz(m));
          m &= (m - 1U);
          handLookup[s][bit + 2U] = h;
        }
      }
    }
  }

  void BuildRelRanksTable(
    relRanksType * targetRel,
    const int (&handLookup)[DDS_SUITS][15])
  {
    for (int ord = 0; ord < 4; ord++)
    {
      for (int s = 0; s < DDS_SUITS; s++)
      {
        targetRel[0].absRank[ord][s].hand = -1;
        targetRel[0].absRank[ord][s].rank = 0;
      }
    }

    absRankType topRanks[15][DDS_SUITS];
    std::memset(topRanks, 0, sizeof(topRanks));
    for (int r = 2; r <= 14; r++)
    {
      for (int s = 0; s < DDS_SUITS; s++)
      {
        topRanks[r][s].hand = static_cast<signed char>(handLookup[s][r]);
        topRanks[r][s].rank = static_cast<char>(r);
      }
    }

    unsigned int topBitRank = 1U;
    unsigned int topBitNo = 2U;

    for (unsigned int aggr = 1U; aggr < 8192U; aggr++)
    {
      if (aggr >= (topBitRank << 1))
      {
        topBitRank <<= 1;
        topBitNo++;
      }

      const relRanksType& prev = targetRel[aggr ^ topBitRank];
      relRanksType& dst = targetRel[aggr];
      dst.absRank[0][0].hand = -1;
      dst.absRank[0][0].rank = 0;
      dst.absRank[0][1].hand = -1;
      dst.absRank[0][1].rank = 0;
      dst.absRank[0][2].hand = -1;
      dst.absRank[0][2].rank = 0;
      dst.absRank[0][3].hand = -1;
      dst.absRank[0][3].rank = 0;
      std::memcpy(&dst.absRank[1][0], &topRanks[topBitNo][0], 8U);
      std::memcpy(&dst.absRank[2][0], &prev.absRank[1][0], 16U);
    }
  }

  bool IsSubsetOfSlotSuit(
    const unsigned short int cand[DDS_HANDS][DDS_SUITS],
    const unsigned short int superset[DDS_HANDS][DDS_SUITS])
  {
    unsigned diff = 0U;
    for (int h = 0; h < DDS_HANDS; h++)
    {
      for (int s = 0; s < DDS_SUITS; s++)
        diff |= static_cast<unsigned>(cand[h][s] & ~superset[h][s]);
    }
    return diff == 0U;
  }

  bool TryDisjointUnionSuit(
    const unsigned short int a[DDS_HANDS][DDS_SUITS],
    const unsigned short int b[DDS_HANDS][DDS_SUITS],
    const int minOverlapCards,
    unsigned short int (&outUnion)[DDS_HANDS][DDS_SUITS])
  {
    int overlapCards = 0;
    for (int s = 0; s < DDS_SUITS; s++)
    {
      const unsigned short u0 = static_cast<unsigned short>(a[0][s] | b[0][s]);
      const unsigned short u1 = static_cast<unsigned short>(a[1][s] | b[1][s]);
      const unsigned short u2 = static_cast<unsigned short>(a[2][s] | b[2][s]);
      const unsigned short u3 = static_cast<unsigned short>(a[3][s] | b[3][s]);

      if (((u0 & u1) | (u0 & u2) | (u0 & u3) |
           (u1 & u2) | (u1 & u3) | (u2 & u3)) != 0U)
      {
        return false;
      }

      outUnion[0][s] = u0;
      outUnion[1][s] = u1;
      outUnion[2][s] = u2;
      outUnion[3][s] = u3;

      overlapCards += counttable[a[0][s] & b[0][s]] +
                      counttable[a[1][s] & b[1][s]] +
                      counttable[a[2][s] & b[2][s]] +
                      counttable[a[3][s] & b[3][s]];
    }
    return overlapCards >= minOverlapCards;
  }
}


void SetDealTables(
  ThreadData * thrp)
{
  int handLookup[DDS_SUITS][15];
  BuildHandLookupFromSuit(thrp->suit, handLookup);
  thrp->rel = thrp->defaultRel;
  thrp->activeDealSlot = -1;
  thrp->transTable->InitUncached(handLookup);
  BuildRelRanksTable(thrp->defaultRel, handLookup);
}


bool SelectOrBuildDealTables(
  ThreadData * thrp,
  const int handRelFirst,
  const int cardCount)
{
  if (handRelFirst > 0 || ! thrp->transTable->SupportsSlotCache())
  {
    SetDealTables(thrp);
    return false;
  }

  // Fast Path A: Current active slot already covers every remaining card bit.
  if (thrp->activeDealSlot >= 0)
  {
    const unsigned active = static_cast<unsigned>(thrp->activeDealSlot);
    ThreadData::DealTableSlot& slot = thrp->dealSlots[active];
    if (slot.valid && IsSubsetOfSlotSuit(thrp->suit, slot.tableSuit))
    {
      slot.lruTick = ++thrp->dealSlotClock;
      thrp->rel = slot.rel.get();
      thrp->transTable->BindSlot(active);
      return true;
    }
  }

  // Fast Path B: Another cached world slot already covers every remaining card bit.
  const unsigned usedSlots = thrp->dealSlotCount;
  for (unsigned k = 0U; k < usedSlots; k++)
  {
    if (static_cast<int>(k) == thrp->activeDealSlot)
      continue;
    ThreadData::DealTableSlot& slot = thrp->dealSlots[k];
    if (slot.valid && IsSubsetOfSlotSuit(thrp->suit, slot.tableSuit))
    {
      slot.lruTick = ++thrp->dealSlotClock;
      thrp->activeDealSlot = static_cast<int>(k);
      thrp->rel = slot.rel.get();
      thrp->transTable->BindSlot(k);
      return false;
    }
  }

  // Fast Path C: Sibling sub-deal of an already-cached world (disjoint union).
  const int minOverlap = (cardCount + 1) / 2;
  unsigned short int mergedSuit[DDS_HANDS][DDS_SUITS];
  for (unsigned k = 0U; k < usedSlots; k++)
  {
    ThreadData::DealTableSlot& slot = thrp->dealSlots[k];
    if (! slot.valid)
      continue;
    if (TryDisjointUnionSuit(slot.tableSuit, thrp->suit, minOverlap, mergedSuit))
    {
      const bool wasActive = (static_cast<int>(k) == thrp->activeDealSlot);
      std::memcpy(slot.tableSuit, mergedSuit, sizeof(slot.tableSuit));
      slot.lruTick = ++thrp->dealSlotClock;
      int handLookup[DDS_SUITS][15];
      BuildHandLookupFromSuit(slot.tableSuit, handLookup);
      BuildRelRanksTable(slot.rel.get(), handLookup);
      thrp->transTable->InitAndBindSlot(k, handLookup);
      thrp->rel = slot.rel.get();
      thrp->activeDealSlot = static_cast<int>(k);
      return wasActive;
    }
  }

  // Path D: Allocate an unused slot in O(1) or evict the least-recently-used slot.
  unsigned victim = 0U;
  if (usedSlots < ThreadData::kDealTableCacheSlots)
  {
    victim = usedSlots;
    thrp->dealSlotCount = usedSlots + 1U;
  }
  else
  {
    std::uint64_t oldestTick = thrp->dealSlots[0].lruTick;
    victim = 0U;
    for (unsigned k = 1U; k < ThreadData::kDealTableCacheSlots; k++)
    {
      if (thrp->dealSlots[k].lruTick < oldestTick)
      {
        oldestTick = thrp->dealSlots[k].lruTick;
        victim = k;
      }
    }
  }

  ThreadData::DealTableSlot& dstSlot = thrp->dealSlots[victim];
  if (! dstSlot.rel)
    dstSlot.rel.reset(new relRanksType[8192]);
  std::memcpy(dstSlot.tableSuit, thrp->suit, sizeof(dstSlot.tableSuit));
  dstSlot.valid = true;
  dstSlot.lruTick = ++thrp->dealSlotClock;

  int handLookup[DDS_SUITS][15];
  BuildHandLookupFromSuit(dstSlot.tableSuit, handLookup);
  BuildRelRanksTable(dstSlot.rel.get(), handLookup);
  thrp->transTable->InitAndBindSlot(victim, handLookup);
  thrp->rel = dstSlot.rel.get();
  thrp->activeDealSlot = static_cast<int>(victim);
  return false;
}


void InitWinners(
  const deal& dl,
  pos& posPoint,
  ThreadData const * thrp)
{
  int hand, suit, rank;
  unsigned short int startMovesBitMap[DDS_HANDS][DDS_SUITS];

  for (int h = 0; h < DDS_HANDS; h++)
    for (int s = 0; s < DDS_SUITS; s++)
      startMovesBitMap[h][s] = 0;

  for (int k = 0; k < posPoint.handRelFirst; k++)
  {
    hand = handId(dl.first, k);
    suit = dl.currentTrickSuit[k];
    rank = dl.currentTrickRank[k];
    startMovesBitMap[hand][suit] |= bitMapRank[rank];
  }

  int aggr;
  for (int s = 0; s < DDS_SUITS; s++)
  {
    aggr = 0;
    for (int h = 0; h < DDS_HANDS; h++)
      aggr |= startMovesBitMap[h][s] | thrp->suit[h][s];

    posPoint.winner[s].rank = thrp->rel[aggr].absRank[1][s].rank;
    posPoint.winner[s].hand = thrp->rel[aggr].absRank[1][s].hand;
    posPoint.secondBest[s].rank = thrp->rel[aggr].absRank[2][s].rank;
    posPoint.secondBest[s].hand = thrp->rel[aggr].absRank[2][s].hand;
  }
}


void ResetBestMoves(
  ThreadData * thrp)
{
  for (int d = 0; d <= 49; d++)
  {
    thrp->bestMove [d].rank = 0;
    thrp->bestMoveTT[d].rank = 0;
  }

  thrp->memUsed = thrp->transTable->MemoryInUse() +
                  ThreadMemoryUsed();

#ifdef DDS_AB_STATS
  thrp->ABStats.Reset();
#endif
}


void STDCALL GetDDSInfo(DDSInfo * info)
{
  (void) sysdep.str(info);
}


void STDCALL FreeMemory()
{
  std::lock_guard<std::recursive_mutex> guard(ddsApiMutex);
  for (unsigned thrId = 0; thrId < memory.NumThreads(); thrId++)
    memory.ReturnThread(thrId);
}


double ThreadMemoryUsed()
{
  // TODO:  Only needed because SolverIF wants to set it. Avoid?
  double memUsed =
    8192 * sizeof(relRanksType)
    / static_cast<double>(1024.);

  return memUsed;
}


static const char * ErrorText(const int code)
{
  switch (code)
  {
    case RETURN_NO_FAULT:
      return TEXT_NO_FAULT;
    case RETURN_UNKNOWN_FAULT:
      return TEXT_UNKNOWN_FAULT;
    case RETURN_ZERO_CARDS:
      return TEXT_ZERO_CARDS;
    case RETURN_TARGET_TOO_HIGH:
      return TEXT_TARGET_TOO_HIGH;
    case RETURN_DUPLICATE_CARDS:
      return TEXT_DUPLICATE_CARDS;
    case RETURN_TARGET_WRONG_LO:
      return TEXT_TARGET_WRONG_LO;
    case RETURN_TARGET_WRONG_HI:
      return TEXT_TARGET_WRONG_HI;
    case RETURN_SOLNS_WRONG_LO:
      return TEXT_SOLNS_WRONG_LO;
    case RETURN_SOLNS_WRONG_HI:
      return TEXT_SOLNS_WRONG_HI;
    case RETURN_TOO_MANY_CARDS:
      return TEXT_TOO_MANY_CARDS;
    case RETURN_SUIT_OR_RANK:
      return TEXT_SUIT_OR_RANK;
    case RETURN_PLAYED_CARD:
      return TEXT_PLAYED_CARD;
    case RETURN_CARD_COUNT:
      return TEXT_CARD_COUNT;
    case RETURN_THREAD_INDEX:
      return TEXT_THREAD_INDEX;
    case RETURN_MODE_WRONG_LO:
      return TEXT_MODE_WRONG_LO;
    case RETURN_MODE_WRONG_HI:
      return TEXT_MODE_WRONG_HI;
    case RETURN_TRUMP_WRONG:
      return TEXT_TRUMP_WRONG;
    case RETURN_FIRST_WRONG:
      return TEXT_FIRST_WRONG;
    case RETURN_PLAY_FAULT:
      return TEXT_PLAY_FAULT;
    case RETURN_PBN_FAULT:
      return TEXT_PBN_FAULT;
    case RETURN_TOO_MANY_BOARDS:
      return TEXT_TOO_MANY_BOARDS;
    case RETURN_THREAD_CREATE:
      return TEXT_THREAD_CREATE;
    case RETURN_THREAD_WAIT:
      return TEXT_THREAD_WAIT;
    case RETURN_THREAD_MISSING:
      return TEXT_THREAD_MISSING;
    case RETURN_NO_SUIT:
      return TEXT_NO_SUIT;
    case RETURN_TOO_MANY_TABLES:
      return TEXT_TOO_MANY_TABLES;
    case RETURN_CHUNK_SIZE:
      return TEXT_CHUNK_SIZE;
    case RETURN_ALPHA_MU_FAULT:
      return TEXT_ALPHA_MU_FAULT;
    case RETURN_ALPHA_MU_NO_WORLDS:
      return TEXT_ALPHA_MU_NO_WORLDS;
    default:
      return "Not a DDS error code";
  }
}


void STDCALL ErrorMessage(int code, char line[80])
{
  // The C API fixes the buffer at 80 bytes; truncate rather than overflow.
  CopyTruncated(line, 80, ErrorText(code));
}

