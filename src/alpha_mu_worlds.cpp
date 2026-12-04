/**
 * @file alpha_mu_worlds.cpp
 * @brief World construction and information-state helpers: history-derived
 *        dealing, constraint checking, staged filtering, and world-set capping.
 *
 * Copyright 2026 by David Jenkins.  All rights reserved.
 */

#include "alpha_mu_core.h"

#include <thread>

#if defined(__APPLE__) && defined(DDS_THREADS_GCD)
#include <dispatch/dispatch.h>
#include <pthread.h>
#endif

namespace alpha_mu
{
  using namespace std;

#ifndef NDEBUG
  static void DebugCheckWorldMaskCapacity(
    const unsigned worldCount,
    const string& context)
  {
    ostringstream oss;
    oss << context
        << " requires at most 256 worlds because WorldMask is backed by four 64-bit words"
        << " (got " << worldCount << ")";
    Check(worldCount <= kMaxAlphaMuWorlds, oss.str());
  }
#endif

  bool ConstructorLengthConstraintsPossible(
    const vector<int>& hiddenSeats,
    const vector<WorldConstraint>& constraints,
    const ParsedWorld& current,
    const vector<HiddenCardCandidate>& hiddenCards,
    const unsigned nextIndex)
  {
    for (unsigned i = 0; i < constraints.size(); i++)
    {
      const WorldConstraint& constraint = constraints[i];
      if (! ConstructorConstraintTouchesHiddenSeats(hiddenSeats, constraint))
        continue;

      if (constraint.kind != CONSTRAINT_VOID_SUIT &&
          constraint.kind != CONSTRAINT_MIN_LENGTH &&
          constraint.kind != CONSTRAINT_MAX_LENGTH &&
          constraint.kind != CONSTRAINT_PARTNERSHIP_MIN_LENGTH &&
          constraint.kind != CONSTRAINT_PARTNERSHIP_MAX_LENGTH)
      {
        continue;
      }

      if (constraint.kind == CONSTRAINT_PARTNERSHIP_MIN_LENGTH ||
          constraint.kind == CONSTRAINT_PARTNERSHIP_MAX_LENGTH)
      {
        const int partner = PartnerSeat(constraint.player);
        const int currentLength = WorldSuitLength(current, constraint.player,
          constraint.suit) + WorldSuitLength(current, partner, constraint.suit);
        if (constraint.kind == CONSTRAINT_PARTNERSHIP_MAX_LENGTH)
        {
          if (currentLength > constraint.count)
            return false;
          continue;
        }

        const int remaining = PotentialRemainingSuitCardsForSeat(hiddenCards,
          nextIndex, constraint.player, constraint.suit) +
          PotentialRemainingSuitCardsForSeat(hiddenCards, nextIndex, partner,
            constraint.suit);
        if (currentLength + remaining < constraint.count)
          return false;
        continue;
      }

      const int currentLength = WorldSuitLength(current, constraint.player,
        constraint.suit);
      if (constraint.kind == CONSTRAINT_VOID_SUIT)
      {
        if (currentLength > 0)
          return false;
        continue;
      }

      if (constraint.kind == CONSTRAINT_MAX_LENGTH)
      {
        if (currentLength > constraint.count)
          return false;
        continue;
      }

      const int remaining = PotentialRemainingSuitCardsForSeat(hiddenCards,
        nextIndex, constraint.player, constraint.suit);
      if (currentLength + remaining < constraint.count)
        return false;
    }

    return true;
  }

  bool ConstructorHCPConstraintsPossible(
    const vector<int>& hiddenSeats,
    const vector<WorldConstraint>& constraints,
    const ParsedWorld& current,
    const vector<HiddenCardCandidate>& hiddenCards,
    const unsigned nextIndex)
  {
    for (unsigned i = 0; i < constraints.size(); i++)
    {
      const WorldConstraint& constraint = constraints[i];
      if (! ConstructorConstraintTouchesHiddenSeats(hiddenSeats, constraint))
        continue;

      if (constraint.kind != CONSTRAINT_MIN_HCP &&
          constraint.kind != CONSTRAINT_MAX_HCP &&
          constraint.kind != CONSTRAINT_PARTNERSHIP_MIN_HCP &&
          constraint.kind != CONSTRAINT_PARTNERSHIP_MAX_HCP)
      {
        continue;
      }

      if (constraint.kind == CONSTRAINT_PARTNERSHIP_MIN_HCP ||
          constraint.kind == CONSTRAINT_PARTNERSHIP_MAX_HCP)
      {
        const int partner = PartnerSeat(constraint.player);
        const int currentHCP = WorldHighCardPoints(current, constraint.player) +
          WorldHighCardPoints(current, partner);
        if (constraint.kind == CONSTRAINT_PARTNERSHIP_MAX_HCP)
        {
          if (currentHCP > constraint.count)
            return false;
          continue;
        }

        const int remainingHCP =
          PotentialRemainingHighCardPointsForSeat(hiddenCards, nextIndex,
            constraint.player) +
          PotentialRemainingHighCardPointsForSeat(hiddenCards, nextIndex,
            partner);
        if (currentHCP + remainingHCP < constraint.count)
          return false;
        continue;
      }

      const int currentHCP = WorldHighCardPoints(current, constraint.player);
      if (constraint.kind == CONSTRAINT_MAX_HCP)
      {
        if (currentHCP > constraint.count)
          return false;
        continue;
      }

      const int remainingHCP = PotentialRemainingHighCardPointsForSeat(hiddenCards,
        nextIndex, constraint.player);
      if (currentHCP + remainingHCP < constraint.count)
        return false;
    }

    return true;
  }

  bool PartialSeatCanStillReachBalancedShape(
    const ParsedWorld& current,
    const vector<HiddenCardCandidate>& hiddenCards,
    const unsigned nextIndex,
    const int seat,
    const int targetCount,
    const int handType)
  {
    if (targetCount != 13)
      return true;

    int currentLengths[4];
    int maxLengths[4];
    for (int suit = 0; suit < 4; suit++)
    {
      currentLengths[suit] = WorldSuitLength(current, seat, suit);
      maxLengths[suit] = currentLengths[suit] +
        PotentialRemainingSuitCardsForSeat(hiddenCards, nextIndex, seat, suit);
    }

    for (int suit0 = currentLengths[0]; suit0 <= maxLengths[0]; suit0++)
    {
      for (int suit1 = currentLengths[1]; suit1 <= maxLengths[1]; suit1++)
      {
        for (int suit2 = currentLengths[2]; suit2 <= maxLengths[2]; suit2++)
        {
          const int suit3 = 13 - suit0 - suit1 - suit2;
          if (suit3 < currentLengths[3] || suit3 > maxLengths[3])
            continue;

          const int lengths[4] = { suit0, suit1, suit2, suit3 };
          if (LengthsMatchHandType(lengths, 13, handType))
            return true;
        }
      }
    }

    return false;
  }

  bool ConstructorBalancedConstraintsPossible(
    const vector<int>& hiddenSeats,
    const vector<WorldConstraint>& constraints,
    const ParsedWorld& current,
    const vector<HiddenCardCandidate>& hiddenCards,
    const int finalSeatCounts[4],
    const unsigned nextIndex)
  {
    for (unsigned i = 0; i < constraints.size(); i++)
    {
      const WorldConstraint& constraint = constraints[i];
      if (! VectorContainsSeat(hiddenSeats, constraint.player))
        continue;

      if (constraint.kind != CONSTRAINT_BALANCED &&
          constraint.kind != CONSTRAINT_HAND_TYPE)
        continue;

      if (! PartialSeatCanStillReachBalancedShape(current, hiddenCards,
            nextIndex, constraint.player, finalSeatCounts[constraint.player],
            ConstraintHandType(constraint)))
      {
        return false;
      }
    }

    return true;
  }

  bool ConstructorBiddingConstraintsPossible(
    const vector<int>& hiddenSeats,
    const vector<WorldConstraint>& constraints,
    const ParsedWorld& current,
    const vector<HiddenCardCandidate>& hiddenCards,
    const int finalSeatCounts[4],
    const unsigned nextIndex)
  {
    return ConstructorLengthConstraintsPossible(hiddenSeats, constraints, current,
      hiddenCards, nextIndex) &&
      ConstructorHCPConstraintsPossible(hiddenSeats, constraints, current,
        hiddenCards, nextIndex) &&
      ConstructorBalancedConstraintsPossible(hiddenSeats, constraints, current,
        hiddenCards, finalSeatCounts, nextIndex);
  }

  bool CanAssignHiddenCard(
    const HiddenCardCandidate& candidate,
    const int seat,
    const int targetCounts[4],
    const int assignedCounts[4])
  {
    if ((candidate.allowedSeatsMask & SeatBit(seat)) == 0U)
      return false;

    if (assignedCounts[seat] >= targetCounts[seat])
      return false;

    return true;
  }

  void ConstructHistoryDerivedWorldsRec(
    const vector<int>& hiddenSeats,
    const vector<HiddenCardCandidate>& hiddenCards,
    const vector<WorldConstraint>& activePruningConstraints,
    const int targetCounts[4],
    const int finalSeatCounts[4],
    int assignedCounts[4],
    ParsedWorld& current,
    const unsigned index,
    vector<ParsedWorld>& worlds)
  {
    if (index == hiddenCards.size())
    {
      for (unsigned i = 0; i < hiddenSeats.size(); i++)
      {
        if (assignedCounts[hiddenSeats[i]] != targetCounts[hiddenSeats[i]])
          return;
      }

      ParsedWorld world(current);
      for (unsigned i = 0; i < hiddenSeats.size(); i++)
      {
        const int hs = hiddenSeats[i];
        for (int suit = 0; suit < 4; suit++)
          SortSuitCards(world.suits[hs][suit]);
      }
      worlds.push_back(std::move(world));
      return;
    }

    const HiddenCardCandidate& candidate = hiddenCards[index];
    for (unsigned i = 0; i < hiddenSeats.size(); i++)
    {
      const int seat = hiddenSeats[i];
      if (! CanAssignHiddenCard(candidate, seat, targetCounts, assignedCounts))
        continue;

      current.suits[seat][candidate.card.suit].push_back(candidate.card.rank);
      assignedCounts[seat]++;

      if (activePruningConstraints.empty() ||
          ConstructorBiddingConstraintsPossible(hiddenSeats,
            activePruningConstraints, current, hiddenCards, finalSeatCounts,
            index + 1))
      {
        ConstructHistoryDerivedWorldsRec(hiddenSeats, hiddenCards,
          activePruningConstraints, targetCounts, finalSeatCounts,
          assignedCounts, current, index + 1, worlds);
      }

      assignedCounts[seat]--;
      current.suits[seat][candidate.card.suit].pop_back();
    }
  }

  void EnumerateHistoryDerivedWorldsRec(
    const vector<int>& hiddenSeats,
    const vector<HiddenCardCandidate>& hiddenCards,
    const int targetCounts[4],
    int assignedCounts[4],
    ParsedWorld& current,
    const unsigned index,
    vector<ParsedWorld>& worlds,
    const unsigned worldCap)
  {
    if (worldCap > 0U && worlds.size() >= worldCap)
      return;

    if (index == hiddenCards.size())
    {
      for (unsigned i = 0; i < hiddenSeats.size(); i++)
      {
        if (assignedCounts[hiddenSeats[i]] != targetCounts[hiddenSeats[i]])
          return;
      }

      ParsedWorld world(current);
      CanonicalizeWorld(world);
      worlds.push_back(world);
      return;
    }

    const HiddenCardCandidate& candidate = hiddenCards[index];
    for (unsigned i = 0; i < hiddenSeats.size(); i++)
    {
      const int seat = hiddenSeats[i];
      if (! CanAssignHiddenCard(candidate, seat, targetCounts, assignedCounts))
        continue;

      current.suits[seat][candidate.card.suit].push_back(candidate.card.rank);
      assignedCounts[seat]++;
      EnumerateHistoryDerivedWorldsRec(hiddenSeats, hiddenCards, targetCounts,
        assignedCounts, current, index + 1U, worlds, worldCap);
      assignedCounts[seat]--;
      current.suits[seat][candidate.card.suit].erase(
        current.suits[seat][candidate.card.suit].size() - 1U, 1U);
    }
  }

  vector<ParsedWorld> EnumerateHistoryDerivedWorlds(
    const vector<int>& hiddenSeats,
    const vector<HiddenCardCandidate>& hiddenCards,
    const int targetCounts[4],
    const ParsedWorld& visibleSeedWorld,
    const unsigned worldCap)
  {
    vector<ParsedWorld> worlds;
    ParsedWorld current(visibleSeedWorld);
    int assignedCounts[4];
    memset(assignedCounts, 0, sizeof(assignedCounts));
    EnumerateHistoryDerivedWorldsRec(hiddenSeats, hiddenCards, targetCounts,
      assignedCounts, current, 0U, worlds, worldCap);
    SortConstructedWorlds(worlds);
    return worlds;
  }

  bool WorldMatchesConstructorLengthConstraints(
    const ParsedWorld& world,
    const vector<int>& hiddenSeats,
    const vector<WorldConstraint>& constraints)
  {
    for (unsigned i = 0; i < constraints.size(); i++)
    {
      const WorldConstraint& constraint = constraints[i];
      if (! ConstructorConstraintTouchesHiddenSeats(hiddenSeats, constraint))
        continue;

      if (constraint.kind != CONSTRAINT_VOID_SUIT &&
          constraint.kind != CONSTRAINT_MIN_LENGTH &&
          constraint.kind != CONSTRAINT_MAX_LENGTH &&
          constraint.kind != CONSTRAINT_PARTNERSHIP_MIN_LENGTH &&
          constraint.kind != CONSTRAINT_PARTNERSHIP_MAX_LENGTH)
      {
        continue;
      }

      if (! WorldMatchesConstraint(world, constraint))
        return false;
    }
    return true;
  }

  bool WorldMatchesConstructorHCPConstraints(
    const ParsedWorld& world,
    const vector<int>& hiddenSeats,
    const vector<WorldConstraint>& constraints)
  {
    for (unsigned i = 0; i < constraints.size(); i++)
    {
      const WorldConstraint& constraint = constraints[i];
      if (! ConstructorConstraintTouchesHiddenSeats(hiddenSeats, constraint))
        continue;

      if (constraint.kind != CONSTRAINT_MIN_HCP &&
          constraint.kind != CONSTRAINT_MAX_HCP &&
          constraint.kind != CONSTRAINT_PARTNERSHIP_MIN_HCP &&
          constraint.kind != CONSTRAINT_PARTNERSHIP_MAX_HCP)
      {
        continue;
      }

      if (! WorldMatchesConstraint(world, constraint))
        return false;
    }
    return true;
  }

  bool WorldMatchesConstructorBalancedConstraints(
    const ParsedWorld& world,
    const vector<int>& hiddenSeats,
    const vector<WorldConstraint>& constraints)
  {
    for (unsigned i = 0; i < constraints.size(); i++)
    {
      const WorldConstraint& constraint = constraints[i];
      if (! ConstructorConstraintTouchesHiddenSeats(hiddenSeats, constraint))
        continue;

      if (constraint.kind != CONSTRAINT_BALANCED &&
          constraint.kind != CONSTRAINT_HAND_TYPE)
        continue;

      if (! WorldMatchesConstraint(world, constraint))
        return false;
    }
    return true;
  }

  string FirstConstructorLengthFailureReason(
    const ParsedWorld& world,
    const vector<int>& hiddenSeats,
    const vector<WorldConstraint>& constraints)
  {
    for (unsigned i = 0; i < constraints.size(); i++)
    {
      const WorldConstraint& constraint = constraints[i];
      if (! ConstructorConstraintTouchesHiddenSeats(hiddenSeats, constraint))
        continue;

      if (constraint.kind != CONSTRAINT_VOID_SUIT &&
          constraint.kind != CONSTRAINT_MIN_LENGTH &&
          constraint.kind != CONSTRAINT_MAX_LENGTH &&
          constraint.kind != CONSTRAINT_PARTNERSHIP_MIN_LENGTH &&
          constraint.kind != CONSTRAINT_PARTNERSHIP_MAX_LENGTH)
      {
        continue;
      }

      if (! WorldMatchesConstraint(world, constraint))
        return ConstraintToString(constraint);
    }
    return "all constructor-local length constraints passed";
  }

  string FirstConstructorHCPFailureReason(
    const ParsedWorld& world,
    const vector<int>& hiddenSeats,
    const vector<WorldConstraint>& constraints)
  {
    for (unsigned i = 0; i < constraints.size(); i++)
    {
      const WorldConstraint& constraint = constraints[i];
      if (! ConstructorConstraintTouchesHiddenSeats(hiddenSeats, constraint))
        continue;

      if (constraint.kind != CONSTRAINT_MIN_HCP &&
          constraint.kind != CONSTRAINT_MAX_HCP &&
          constraint.kind != CONSTRAINT_PARTNERSHIP_MIN_HCP &&
          constraint.kind != CONSTRAINT_PARTNERSHIP_MAX_HCP)
      {
        continue;
      }

      if (! WorldMatchesConstraint(world, constraint))
        return ConstraintToString(constraint);
    }
    return "all constructor-local HCP constraints passed";
  }

  string FirstConstructorBalancedFailureReason(
    const ParsedWorld& world,
    const vector<int>& hiddenSeats,
    const vector<WorldConstraint>& constraints)
  {
    for (unsigned i = 0; i < constraints.size(); i++)
    {
      const WorldConstraint& constraint = constraints[i];
      if (! ConstructorConstraintTouchesHiddenSeats(hiddenSeats, constraint))
        continue;

      if (constraint.kind != CONSTRAINT_BALANCED &&
          constraint.kind != CONSTRAINT_HAND_TYPE)
        continue;

      if (! WorldMatchesConstraint(world, constraint))
        return ConstraintToString(constraint);
    }
    return "all constructor-local balanced-shape constraints passed";
  }

  HistoryDerivedConstructionResult ConstructCandidateWorldsFromHistory(
    const HistoryDerivedWorldSpec& spec,
    const BridgeInformationState& information)
  {
    HistoryDerivedConstructionResult result;
    vector<WorldConstraint> constructorConstraints;
    int targetCounts[4];
    int finalSeatCounts[4];
    PrepareHistoryDerivedConstruction(spec, information, result,
      constructorConstraints, targetCounts, finalSeatCounts);

    ApplyConstructionPlayedCardOwnership(spec.hiddenSeats, information,
      result.hiddenCards);
    ApplyConstructionCardLocationConstraints(spec.hiddenSeats,
      constructorConstraints, result.hiddenCards);
    SortHiddenCardCandidates(result.hiddenCards);

    ParsedWorld current(result.visibleSeedWorld);
    CanonicalizeWorld(current);

    vector<WorldConstraint> activePruningConstraints;
    for (unsigned i = 0U; i < constructorConstraints.size(); i++)
    {
      const WorldConstraint& c = constructorConstraints[i];
      if (! ConstructorConstraintTouchesHiddenSeats(spec.hiddenSeats, c))
        continue;
      if (c.kind != CONSTRAINT_HAS_CARD && c.kind != CONSTRAINT_NOT_HAS_CARD)
        activePruningConstraints.push_back(c);
    }

    int assignedCounts[4];
    memset(assignedCounts, 0, sizeof(assignedCounts));
    if (ConstructorBiddingConstraintsPossible(spec.hiddenSeats,
          constructorConstraints, current, result.hiddenCards,
          finalSeatCounts, 0U))
    {
      ConstructHistoryDerivedWorldsRec(spec.hiddenSeats, result.hiddenCards,
        activePruningConstraints, targetCounts, finalSeatCounts, assignedCounts,
        current, 0U, result.worlds);
    }
    SortConstructedWorlds(result.worlds);
    return result;
  }

  HistoryDerivedConstructionExplanation ExplainHistoryDerivedConstruction(
    const HistoryDerivedWorldSpec& spec,
    const BridgeInformationState& information)
  {
    HistoryDerivedConstructionExplanation explanation;
    HistoryDerivedConstructionResult prepared;
    int targetCounts[4];
    int finalSeatCounts[4];
    PrepareHistoryDerivedConstruction(spec, information, prepared,
      explanation.constructorConstraints, targetCounts, finalSeatCounts);

    SortHiddenCardCandidates(prepared.hiddenCards);
    const unsigned explanationCap = 10000U;
    const vector<ParsedWorld> rawWorlds = EnumerateHistoryDerivedWorlds(
      spec.hiddenSeats, prepared.hiddenCards, targetCounts,
      prepared.visibleSeedWorld, explanationCap);
    explanation.stats.rawAssignmentCount = static_cast<unsigned>(rawWorlds.size());

    vector<HiddenCardCandidate> ownershipHiddenCards = prepared.hiddenCards;
    ApplyConstructionPlayedCardOwnership(spec.hiddenSeats, information,
      ownershipHiddenCards);
    SortHiddenCardCandidates(ownershipHiddenCards);
    const vector<ParsedWorld> ownershipWorlds = EnumerateHistoryDerivedWorlds(
      spec.hiddenSeats, ownershipHiddenCards, targetCounts,
      prepared.visibleSeedWorld, explanationCap);
    explanation.stats.afterOwnershipCount = static_cast<unsigned>(ownershipWorlds.size());

    vector<HiddenCardCandidate> cardLocationHiddenCards = ownershipHiddenCards;
    ApplyConstructionCardLocationConstraints(spec.hiddenSeats,
      explanation.constructorConstraints, cardLocationHiddenCards);
    SortHiddenCardCandidates(cardLocationHiddenCards);
    const vector<ParsedWorld> cardLocationWorlds = EnumerateHistoryDerivedWorlds(
      spec.hiddenSeats, cardLocationHiddenCards, targetCounts,
      prepared.visibleSeedWorld, explanationCap);
    explanation.stats.afterCardLocationCount =
      static_cast<unsigned>(cardLocationWorlds.size());

    unsigned lengthAcceptedWorlds = 0U;
    unsigned hcpAcceptedWorlds = 0U;
    unsigned balancedAcceptedWorlds = 0U;
    unsigned acceptedWorlds = 0U;
    for (unsigned i = 0; i < cardLocationWorlds.size(); i++)
    {
      WorldExplanation world;
      world.worldIndex = i;
      world.serializedWorld = SerializePBNWorld(cardLocationWorlds[i]);

      if (! WorldMatchesConstructorLengthConstraints(cardLocationWorlds[i],
            spec.hiddenSeats, explanation.constructorConstraints))
      {
        AddWorldExplanationStep(world, "constructor_length", false,
          FirstConstructorLengthFailureReason(cardLocationWorlds[i],
            spec.hiddenSeats, explanation.constructorConstraints));
        explanation.worlds.push_back(world);
        continue;
      }
      lengthAcceptedWorlds++;
      AddWorldExplanationStep(world, "constructor_length", true,
        "passed constructor-local length constraints");

      if (! WorldMatchesConstructorHCPConstraints(cardLocationWorlds[i],
            spec.hiddenSeats, explanation.constructorConstraints))
      {
        AddWorldExplanationStep(world, "constructor_hcp", false,
          FirstConstructorHCPFailureReason(cardLocationWorlds[i],
            spec.hiddenSeats, explanation.constructorConstraints));
        explanation.worlds.push_back(world);
        continue;
      }
      hcpAcceptedWorlds++;
      AddWorldExplanationStep(world, "constructor_hcp", true,
        "passed constructor-local HCP constraints");

      if (! WorldMatchesConstructorBalancedConstraints(cardLocationWorlds[i],
            spec.hiddenSeats, explanation.constructorConstraints))
      {
        AddWorldExplanationStep(world, "constructor_balanced", false,
          FirstConstructorBalancedFailureReason(cardLocationWorlds[i],
            spec.hiddenSeats, explanation.constructorConstraints));
        explanation.worlds.push_back(world);
        continue;
      }
      balancedAcceptedWorlds++;
      AddWorldExplanationStep(world, "constructor_balanced", true,
        "passed constructor-local balanced-shape constraints");

      world.accepted = true;
      explanation.worlds.push_back(world);
      acceptedWorlds++;
    }

    explanation.stats.afterConstructorLengthCount = lengthAcceptedWorlds;
    explanation.stats.afterConstructorHCPCount = hcpAcceptedWorlds;
    explanation.stats.afterConstructorBalancedCount = balancedAcceptedWorlds;
    explanation.stats.afterConstructorConstraintCount = acceptedWorlds;
    explanation.stats.finalWorldCount = acceptedWorlds;
    return explanation;
  }

  namespace
  {
    void CountHistoryDerivedWorldsRec(
      const vector<int>& hiddenSeats,
      const vector<HiddenCardCandidate>& hiddenCards,
      const int targetCounts[4],
      int assignedCounts[4],
      const unsigned index,
      unsigned& count,
      const unsigned worldCap)
    {
      if (worldCap > 0U && count >= worldCap)
        return;

      if (index == hiddenCards.size())
      {
        for (unsigned i = 0U; i < hiddenSeats.size(); i++)
        {
          if (assignedCounts[hiddenSeats[i]] != targetCounts[hiddenSeats[i]])
            return;
        }
        count++;
        return;
      }

      const HiddenCardCandidate& candidate = hiddenCards[index];
      for (unsigned i = 0U; i < hiddenSeats.size(); i++)
      {
        const int seat = hiddenSeats[i];
        if (! CanAssignHiddenCard(candidate, seat, targetCounts, assignedCounts))
          continue;

        assignedCounts[seat]++;
        CountHistoryDerivedWorldsRec(hiddenSeats, hiddenCards, targetCounts,
          assignedCounts, index + 1U, count, worldCap);
        assignedCounts[seat]--;
        if (worldCap > 0U && count >= worldCap)
          return;
      }
    }

    void CountHistoryDerivedConstraintStagesRec(
      const vector<int>& hiddenSeats,
      const vector<HiddenCardCandidate>& hiddenCards,
      const vector<WorldConstraint>& constraints,
      const int targetCounts[4],
      int assignedCounts[4],
      ParsedWorld& current,
      const unsigned index,
      const unsigned worldCap,
      unsigned& cardLocationCount,
      unsigned& lengthAccepted,
      unsigned& hcpAccepted,
      unsigned& balancedAccepted,
      unsigned& finalAccepted)
    {
      if (worldCap > 0U && cardLocationCount >= worldCap)
        return;

      if (index == hiddenCards.size())
      {
        for (unsigned i = 0U; i < hiddenSeats.size(); i++)
        {
          if (assignedCounts[hiddenSeats[i]] != targetCounts[hiddenSeats[i]])
            return;
        }
        cardLocationCount++;
        if (! WorldMatchesConstructorLengthConstraints(current, hiddenSeats,
              constraints))
        {
          return;
        }
        lengthAccepted++;
        if (! WorldMatchesConstructorHCPConstraints(current, hiddenSeats,
              constraints))
        {
          return;
        }
        hcpAccepted++;
        if (! WorldMatchesConstructorBalancedConstraints(current, hiddenSeats,
              constraints))
        {
          return;
        }
        balancedAccepted++;
        finalAccepted++;
        return;
      }

      const HiddenCardCandidate& candidate = hiddenCards[index];
      for (unsigned i = 0U; i < hiddenSeats.size(); i++)
      {
        const int seat = hiddenSeats[i];
        if (! CanAssignHiddenCard(candidate, seat, targetCounts, assignedCounts))
          continue;

        current.suits[seat][candidate.card.suit].push_back(candidate.card.rank);
        assignedCounts[seat]++;
        CountHistoryDerivedConstraintStagesRec(hiddenSeats, hiddenCards,
          constraints, targetCounts, assignedCounts, current, index + 1U,
          worldCap, cardLocationCount, lengthAccepted, hcpAccepted,
          balancedAccepted, finalAccepted);
        assignedCounts[seat]--;
        current.suits[seat][candidate.card.suit].pop_back();
        if (worldCap > 0U && cardLocationCount >= worldCap)
          return;
      }
    }
  }

  HistoryDerivedConstructionStats ComputeHistoryDerivedConstructionStats(
    const HistoryDerivedWorldSpec& spec,
    const BridgeInformationState& information)
  {
    HistoryDerivedConstructionStats stats;
    HistoryDerivedConstructionResult prepared;
    vector<WorldConstraint> constructorConstraints;
    int targetCounts[4];
    int finalSeatCounts[4];
    PrepareHistoryDerivedConstruction(spec, information, prepared,
      constructorConstraints, targetCounts, finalSeatCounts);

    SortHiddenCardCandidates(prepared.hiddenCards);
    const unsigned explanationCap = 10000U;
    int assignedCounts[4];
    memset(assignedCounts, 0, sizeof(assignedCounts));
    CountHistoryDerivedWorldsRec(spec.hiddenSeats, prepared.hiddenCards,
      targetCounts, assignedCounts, 0U, stats.rawAssignmentCount,
      explanationCap);

    vector<HiddenCardCandidate> ownershipHiddenCards = prepared.hiddenCards;
    ApplyConstructionPlayedCardOwnership(spec.hiddenSeats, information,
      ownershipHiddenCards);
    SortHiddenCardCandidates(ownershipHiddenCards);
    memset(assignedCounts, 0, sizeof(assignedCounts));
    CountHistoryDerivedWorldsRec(spec.hiddenSeats, ownershipHiddenCards,
      targetCounts, assignedCounts, 0U, stats.afterOwnershipCount,
      explanationCap);

    vector<HiddenCardCandidate> cardLocationHiddenCards = ownershipHiddenCards;
    ApplyConstructionCardLocationConstraints(spec.hiddenSeats,
      constructorConstraints, cardLocationHiddenCards);
    SortHiddenCardCandidates(cardLocationHiddenCards);

    bool hasPostCardLocationConstructorConstraints = false;
    for (unsigned i = 0U; i < constructorConstraints.size(); i++)
    {
      const WorldConstraint& c = constructorConstraints[i];
      if (! ConstructorConstraintTouchesHiddenSeats(spec.hiddenSeats, c))
        continue;
      if (c.kind != CONSTRAINT_HAS_CARD &&
          c.kind != CONSTRAINT_NOT_HAS_CARD)
      {
        hasPostCardLocationConstructorConstraints = true;
        break;
      }
    }

    memset(assignedCounts, 0, sizeof(assignedCounts));
    if (! hasPostCardLocationConstructorConstraints)
    {
      CountHistoryDerivedWorldsRec(spec.hiddenSeats, cardLocationHiddenCards,
        targetCounts, assignedCounts, 0U, stats.afterCardLocationCount,
        explanationCap);
      stats.afterConstructorLengthCount = stats.afterCardLocationCount;
      stats.afterConstructorHCPCount = stats.afterCardLocationCount;
      stats.afterConstructorBalancedCount = stats.afterCardLocationCount;
      stats.afterConstructorConstraintCount = stats.afterCardLocationCount;
      stats.finalWorldCount = stats.afterCardLocationCount;
    }
    else
    {
      ParsedWorld current(prepared.visibleSeedWorld);
      CountHistoryDerivedConstraintStagesRec(spec.hiddenSeats,
        cardLocationHiddenCards, constructorConstraints, targetCounts,
        assignedCounts, current, 0U, explanationCap,
        stats.afterCardLocationCount, stats.afterConstructorLengthCount,
        stats.afterConstructorHCPCount, stats.afterConstructorBalancedCount,
        stats.afterConstructorConstraintCount);
      stats.finalWorldCount = stats.afterConstructorConstraintCount;
    }
    return stats;
  }

  bool WorldMatchesConstraint(
    const ParsedWorld& world,
    const WorldConstraint& constraint)
  {
    switch (constraint.kind)
    {
      case CONSTRAINT_HAS_CARD:
        return WorldHasCard(world, constraint.player, constraint.suit,
          constraint.rank);

      case CONSTRAINT_NOT_HAS_CARD:
        return ! WorldHasCard(world, constraint.player, constraint.suit,
          constraint.rank);

      case CONSTRAINT_VOID_SUIT:
        return WorldSuitLength(world, constraint.player, constraint.suit) == 0;

      case CONSTRAINT_MIN_LENGTH:
        return WorldSuitLength(world, constraint.player, constraint.suit) >=
          constraint.count;

      case CONSTRAINT_MAX_LENGTH:
        return WorldSuitLength(world, constraint.player, constraint.suit) <=
          constraint.count;

      case CONSTRAINT_MIN_HCP:
        return WorldHighCardPoints(world, constraint.player) >=
          constraint.count;

      case CONSTRAINT_MAX_HCP:
        return WorldHighCardPoints(world, constraint.player) <=
          constraint.count;

      case CONSTRAINT_BALANCED:
        return WorldHasHandType(world, constraint.player, HAND_TYPE_BALANCED);

      case CONSTRAINT_HAND_TYPE:
        return WorldHasHandType(world, constraint.player, constraint.count);

      case CONSTRAINT_PARTNERSHIP_MIN_LENGTH:
        return WorldSuitLength(world, constraint.player, constraint.suit) +
          WorldSuitLength(world, PartnerSeat(constraint.player),
            constraint.suit) >= constraint.count;

      case CONSTRAINT_PARTNERSHIP_MAX_LENGTH:
        return WorldSuitLength(world, constraint.player, constraint.suit) +
          WorldSuitLength(world, PartnerSeat(constraint.player),
            constraint.suit) <= constraint.count;

      case CONSTRAINT_PARTNERSHIP_MIN_HCP:
        return WorldHighCardPoints(world, constraint.player) +
          WorldHighCardPoints(world, PartnerSeat(constraint.player)) >=
          constraint.count;

      case CONSTRAINT_PARTNERSHIP_MAX_HCP:
        return WorldHighCardPoints(world, constraint.player) +
          WorldHighCardPoints(world, PartnerSeat(constraint.player)) <=
          constraint.count;

      default:
        throw runtime_error("Unknown world constraint kind");
    }
  }

  bool WorldMatchesAllConstraints(
    const ParsedWorld& world,
    const vector<WorldConstraint>& constraints)
  {
    for (unsigned i = 0; i < constraints.size(); i++)
    {
      if (! WorldMatchesConstraint(world, constraints[i]))
        return false;
    }
    return true;
  }

  WorldMask FilterWorldsByConstraints(
    const vector<ParsedWorld>& worlds,
    const WorldMask& candidates,
    const vector<WorldConstraint>& constraints)
  {
    if (constraints.empty())
      return candidates;

    WorldMask mask = WorldMask::None(candidates.count);
    for (unsigned i = 0; i < worlds.size(); i++)
    {
      if (! candidates.Has(i))
        continue;

      if (WorldMatchesAllConstraints(worlds[i], constraints))
        mask.SetBit(i);
    }
    return mask;
  }

  bool WorldCanReplayHistory(
    const ParsedWorld& world,
    const vector<PlayHistoryEvent>& history)
  {
    return CheckWorldReplayHistory(world, history, "history").ok;
  }

  WorldMask FilterWorldsByHistory(
    const vector<ParsedWorld>& worlds,
    const WorldMask& candidates,
    const vector<PlayHistoryEvent>& history)
  {
    if (history.empty())
      return candidates;

    WorldMask mask = WorldMask::None(candidates.count);
    for (unsigned i = 0; i < worlds.size(); i++)
    {
      if (! candidates.Has(i))
        continue;

      if (WorldCanReplayHistory(worlds[i], history))
        mask.SetBit(i);
    }
    return mask;
  }

  WorldMask FilterWorldsByHistoryAfterHistory(
    const vector<ParsedWorld>& worlds,
    const WorldMask& candidates,
    const vector<PlayHistoryEvent>& priorHistory,
    const vector<PlayHistoryEvent>& history)
  {
    if (history.empty())
      return candidates;

    WorldMask mask = WorldMask::None(candidates.count);
    for (unsigned i = 0; i < worlds.size(); i++)
    {
      if (! candidates.Has(i))
        continue;

      if (CheckWorldReplayHistoryAfterHistory(worlds[i], priorHistory, history,
            "history").ok)
      {
        mask.SetBit(i);
      }
    }
    return mask;
  }

  WorldMask DeduplicateWorldMask(
    const vector<ParsedWorld>& worlds,
    const WorldMask& candidates,
    unsigned& duplicatesRemoved)
  {
    WorldMask deduped = WorldMask::None(candidates.count);
    duplicatesRemoved = 0;

    vector<unsigned> active;
    for (unsigned i = 0; i < worlds.size(); i++)
    {
      if (candidates.Has(i))
        active.push_back(i);
    }
    if (active.empty())
      return deduped;

    sort(active.begin(), active.end(),
      [&](const unsigned left, const unsigned right)
      {
        if (! ParsedWorldEqual(worlds[left], worlds[right]))
          return ParsedWorldLess(worlds[left], worlds[right]);
        return left < right;
      });

    deduped.SetBit(active[0]);
    unsigned canonical = active[0];
    for (size_t k = 1U; k < active.size(); k++)
    {
      const unsigned idx = active[k];
      if (ParsedWorldEqual(worlds[canonical], worlds[idx]))
      {
        duplicatesRemoved++;
      }
      else
      {
        canonical = idx;
        deduped.SetBit(idx);
      }
    }

    return deduped;
  }

  WorldMask SampleWorldMaskDeterministically(
    const vector<ParsedWorld>& worlds,
    const WorldMask& candidates,
    const unsigned sampleLimit,
    const unsigned samplingSeed,
    unsigned& sampledOutWorlds)
  {
    sampledOutWorlds = 0;
    if (sampleLimit == 0)
      return candidates;

    vector<unsigned> active;
    for (unsigned i = 0; i < worlds.size(); i++)
    {
      if (candidates.Has(i))
        active.push_back(i);
    }

    if (active.size() <= sampleLimit)
      return candidates;

    sort(active.begin(), active.end(),
      [&](const unsigned left, const unsigned right)
      {
        if (! ParsedWorldEqual(worlds[left], worlds[right]))
          return ParsedWorldLess(worlds[left], worlds[right]);
        return left < right;
      });

    WorldMask sampled = WorldMask::None(candidates.count);
    const unsigned offset = samplingSeed % static_cast<unsigned>(active.size());
    for (unsigned i = 0; i < sampleLimit; i++)
    {
      const unsigned picked = active[(offset + i) % active.size()];
      sampled.SetBit(picked);
    }

    sampledOutWorlds = static_cast<unsigned>(active.size()) - sampleLimit;
    return sampled;
  }

  int EvaluateWorldPlausibility(
    const ParsedWorld& world,
    const BridgeInformationState& information,
    vector<string>* satisfiedLabels,
    vector<string>* unsatisfiedLabels)
  {
    int score = 0;
    for (unsigned i = 0; i < information.plausibilityHints.size(); i++)
    {
      const WorldPlausibilityHint& hint = information.plausibilityHints[i];
      const string label = PlausibilityHintLabel(hint);
      if (WorldMatchesConstraint(world, hint.constraint))
      {
        score += hint.weight;
        if (satisfiedLabels != NULL)
          satisfiedLabels->push_back(label);
      }
      else if (unsatisfiedLabels != NULL)
        unsatisfiedLabels->push_back(label);
    }
    return score;
  }

  namespace
  {
    struct WorldPipelineState
    {
      vector<char> knownCards;
      vector<char> bidding;
      vector<char> followSuit;
      vector<char> playHistory;
      vector<char> currentTrick;
      vector<char> deduplication;
      vector<char> finalSelection;
      vector<unsigned> canonicalDuplicateOf;
      vector<WorldConstraint> appliedFollowSuitConstraints;
    };

    static unsigned CountAccepted(const vector<char>& accepted)
    {
      unsigned count = 0;
      for (unsigned i = 0; i < accepted.size(); i++)
      {
        if (accepted[i])
          count++;
      }
      return count;
    }

    static vector<unsigned> AcceptedIndices(const vector<char>& accepted)
    {
      vector<unsigned> indices;
      for (unsigned i = 0; i < accepted.size(); i++)
      {
        if (accepted[i])
          indices.push_back(i);
      }
      return indices;
    }

    static vector<unsigned> RankWorldIndicesByPlausibility(
      const vector<ParsedWorld>& worlds,
      const vector<unsigned>& indices,
      const BridgeInformationState& information)
    {
      vector<unsigned> ranked(indices);
      stable_sort(ranked.begin(), ranked.end(),
        [&](const unsigned left, const unsigned right)
        {
          const int leftScore = EvaluateWorldPlausibility(worlds[left], information,
            NULL, NULL);
          const int rightScore = EvaluateWorldPlausibility(worlds[right], information,
            NULL, NULL);
          if (leftScore != rightScore)
            return leftScore > rightScore;

          if (! ParsedWorldEqual(worlds[left], worlds[right]))
            return ParsedWorldLess(worlds[left], worlds[right]);
          return left < right;
        });
      return ranked;
    }

    static WorldMask MakeWorldMaskFromIndices(
      const unsigned worldCount,
      const vector<unsigned>& indices)
    {
      WorldMask mask = WorldMask::None(worldCount);
      for (unsigned i = 0; i < indices.size(); i++)
      {
        Check(indices[i] < worldCount,
          "world-mask conversion should not reference a world outside the candidate vector");
        mask.SetBit(indices[i]);
      }
      return mask;
    }

    static double DeterministicUnitOffsetFromSeed(const unsigned seed) noexcept
    {
      std::uint64_t z = static_cast<std::uint64_t>(seed) + 0x9e3779b97f4a7c15ULL;
      z = (z ^ (z >> 30U)) * 0xbf58476d1ce4e5b9ULL;
      z = (z ^ (z >> 27U)) * 0x94d049bb133111ebULL;
      z = z ^ (z >> 31U);
      return static_cast<double>(z >> 11U) * (1.0 / static_cast<double>(1ULL << 53U));
    }

    static vector<unsigned> SelectStratifiedPlausibilitySample(
      const vector<ParsedWorld>& worlds,
      const vector<unsigned>& canonicalSelected,
      const BridgeInformationState& information,
      const unsigned sampleLimit)
    {
      struct WeightedItem
      {
        unsigned worldIdx;
        int score;
        double weight;
      };

      const size_t n = canonicalSelected.size();
      vector<WeightedItem> items(n);
      for (size_t i = 0U; i < n; i++)
      {
        const unsigned wIdx = canonicalSelected[i];
        const int score = (! information.plausibilityHints.empty()) ?
          EvaluateWorldPlausibility(worlds[wIdx], information, nullptr, nullptr) : 0;
        items[i].worldIdx = wIdx;
        items[i].score = score;
        items[i].weight = static_cast<double>(1 + max(0, score));
      }

      stable_sort(items.begin(), items.end(),
        [](const WeightedItem& a, const WeightedItem& b)
        {
          return a.score > b.score;
        });

      vector<char> chosen(n, 0);
      unsigned remainingK = sampleLimit;

      while (remainingK > 0U)
      {
        double remWeight = 0.0;
        for (size_t i = 0U; i < n; i++)
        {
          if (! chosen[i])
            remWeight += items[i].weight;
        }
        if (remWeight <= 0.0)
          break;

        const double cap = remWeight / static_cast<double>(remainingK);
        bool cappedAny = false;
        for (size_t i = 0U; i < n && remainingK > 0U; i++)
        {
          if (! chosen[i] && items[i].weight >= cap)
          {
            chosen[i] = 1;
            remainingK--;
            cappedAny = true;
          }
        }
        if (! cappedAny)
          break;
      }

      if (remainingK > 0U)
      {
        double remWeight = 0.0;
        for (size_t i = 0U; i < n; i++)
        {
          if (! chosen[i])
            remWeight += items[i].weight;
        }

        const double u0 = DeterministicUnitOffsetFromSeed(information.samplingSeed);
        const double step = remWeight / static_cast<double>(remainingK);
        double cumBefore = 0.0;
        size_t scan = 0U;
        for (unsigned m = 0U; m < remainingK; m++)
        {
          const double target = (static_cast<double>(m) + u0) * step;
          while (scan < n)
          {
            if (chosen[scan])
            {
              scan++;
              continue;
            }
            const double cumAfter = cumBefore + items[scan].weight;
            if (target < cumAfter)
            {
              chosen[scan] = 1;
              cumBefore = cumAfter;
              scan++;
              break;
            }
            cumBefore = cumAfter;
            scan++;
          }
        }
      }

      vector<unsigned> sampled;
      sampled.reserve(sampleLimit);
      for (size_t i = 0U; i < n && sampled.size() < sampleLimit; i++)
      {
        if (chosen[i])
          sampled.push_back(items[i].worldIdx);
      }
      for (size_t i = 0U; i < n && sampled.size() < sampleLimit; i++)
      {
        if (! chosen[i])
          sampled.push_back(items[i].worldIdx);
      }

      sort(sampled.begin(), sampled.end());
      return sampled;
    }

    static WorldPipelineState EvaluateWorldPipeline(
      const vector<ParsedWorld>& worlds,
      const BridgeInformationState& information,
      WorldGenerationStats* stats)
    {
      WorldPipelineState pipeline;
      const unsigned worldCount = static_cast<unsigned>(worlds.size());
      pipeline.knownCards.assign(worldCount, 0);
      pipeline.bidding.assign(worldCount, 0);
      pipeline.followSuit.assign(worldCount, 0);
      pipeline.playHistory.assign(worldCount, 0);
      pipeline.currentTrick.assign(worldCount, 0);
      pipeline.deduplication.assign(worldCount, 0);
      pipeline.finalSelection.assign(worldCount, 0);
      pipeline.canonicalDuplicateOf.assign(worldCount, 0U);
      pipeline.appliedFollowSuitConstraints =
        CollectFollowSuitConstraints(information);

      if (stats != NULL)
      {
        *stats = WorldGenerationStats();
        stats->candidateWorldCount = worldCount;
      }

      for (unsigned i = 0; i < worldCount; i++)
      {
        if (WorldMatchesAllConstraints(worlds[i], information.knownCardConstraints))
          pipeline.knownCards[i] = 1;
      }
      if (stats != NULL)
        stats->afterKnownCardCount = CountAccepted(pipeline.knownCards);

      for (unsigned i = 0; i < worldCount; i++)
      {
        if (pipeline.knownCards[i] &&
            WorldMatchesAllConstraints(worlds[i], information.biddingConstraints))
        {
          pipeline.bidding[i] = 1;
        }
      }
      if (stats != NULL)
        stats->afterBiddingCount = CountAccepted(pipeline.bidding);

      for (unsigned i = 0; i < worldCount; i++)
      {
        if (pipeline.bidding[i] &&
            WorldMatchesAllConstraints(worlds[i],
              pipeline.appliedFollowSuitConstraints))
        {
          pipeline.followSuit[i] = 1;
        }
      }
      if (stats != NULL)
        stats->afterFollowSuitCount = CountAccepted(pipeline.followSuit);

      for (unsigned i = 0; i < worldCount; i++)
      {
        if (pipeline.followSuit[i] &&
            CheckWorldReplayHistory(worlds[i], information.playHistory,
              "history").ok)
        {
          pipeline.playHistory[i] = 1;
        }
      }
      if (stats != NULL)
        stats->afterPlayHistoryCount = CountAccepted(pipeline.playHistory);

      for (unsigned i = 0; i < worldCount; i++)
      {
        if (pipeline.playHistory[i] &&
            CheckWorldReplayHistoryAfterHistory(worlds[i], information.playHistory,
              information.currentTrickHistory, "history").ok)
        {
          pipeline.currentTrick[i] = 1;
        }
      }
      if (stats != NULL)
        stats->afterCurrentTrickCount = CountAccepted(pipeline.currentTrick);

      bool alreadyCanonicalOrder = true;
      if (information.deduplicateEquivalentWorlds)
      {
        vector<unsigned> trickSurvivors = AcceptedIndices(pipeline.currentTrick);
        for (size_t k = 1U; k < trickSurvivors.size(); k++)
        {
          if (ParsedWorldLess(worlds[trickSurvivors[k]],
                worlds[trickSurvivors[k - 1U]]))
          {
            alreadyCanonicalOrder = false;
            break;
          }
        }

        if (! alreadyCanonicalOrder)
        {
          sort(trickSurvivors.begin(), trickSurvivors.end(),
            [&](const unsigned left, const unsigned right)
            {
              if (! ParsedWorldEqual(worlds[left], worlds[right]))
                return ParsedWorldLess(worlds[left], worlds[right]);
              return left < right;
            });
        }

        if (! trickSurvivors.empty())
        {
          unsigned canonical = trickSurvivors[0];
          pipeline.deduplication[canonical] = 1;
          pipeline.canonicalDuplicateOf[canonical] = canonical;
          for (size_t k = 1U; k < trickSurvivors.size(); k++)
          {
            const unsigned idx = trickSurvivors[k];
            if (ParsedWorldEqual(worlds[canonical], worlds[idx]))
            {
              pipeline.canonicalDuplicateOf[idx] = canonical;
            }
            else
            {
              canonical = idx;
              pipeline.deduplication[idx] = 1;
              pipeline.canonicalDuplicateOf[idx] = idx;
            }
          }
        }
      }
      else
      {
        alreadyCanonicalOrder = false;
        for (unsigned i = 0; i < worldCount; i++)
          pipeline.deduplication[i] = pipeline.currentTrick[i];
      }

      if (stats != NULL)
      {
        stats->duplicateWorldsRemoved = CountAccepted(pipeline.currentTrick) -
          CountAccepted(pipeline.deduplication);
      }

      vector<unsigned> selected = AcceptedIndices(pipeline.deduplication);
      const unsigned effectiveSampleLimit =
        (information.sampleLimit == 0U ?
         kMaxAlphaMuWorlds :
         min(kMaxAlphaMuWorlds, information.sampleLimit));
      if (selected.size() > effectiveSampleLimit)
      {
        if (! alreadyCanonicalOrder)
        {
          sort(selected.begin(), selected.end(),
            [&](const unsigned left, const unsigned right)
            {
              if (! ParsedWorldEqual(worlds[left], worlds[right]))
                return ParsedWorldLess(worlds[left], worlds[right]);
              return left < right;
            });
        }

        const bool useStratified =
          (information.samplingPolicy == ALPHA_MU_SAMPLING_STRATIFIED) ||
          (information.samplingPolicy == ALPHA_MU_SAMPLING_AUTO &&
           ! information.plausibilityHints.empty());

        if (useStratified)
        {
          vector<unsigned> sampled = SelectStratifiedPlausibilitySample(
            worlds, selected, information, effectiveSampleLimit);
          selected.swap(sampled);
        }
        else
        {
          vector<unsigned> sampled;
          sampled.reserve(effectiveSampleLimit);
          const unsigned offset = information.samplingSeed %
            static_cast<unsigned>(selected.size());
          for (unsigned i = 0; i < effectiveSampleLimit; i++)
            sampled.push_back(selected[(offset + i) % selected.size()]);
          sort(sampled.begin(), sampled.end());
          selected.swap(sampled);
        }
      }

      for (unsigned i = 0; i < selected.size(); i++)
        pipeline.finalSelection[selected[i]] = 1;

      if (stats != NULL)
      {
        stats->sampledOutWorlds = CountAccepted(pipeline.deduplication) -
          CountAccepted(pipeline.finalSelection);
        stats->afterSamplingCount = CountAccepted(pipeline.finalSelection);
        stats->finalWorldCount = CountAccepted(pipeline.finalSelection);
      }

      return pipeline;
    }
  }

  vector<unsigned> RankWorldsByPlausibility(
    const vector<ParsedWorld>& worlds,
    const WorldMask& candidates,
    const BridgeInformationState& information)
  {
    vector<unsigned> ranked;
    for (unsigned i = 0; i < worlds.size(); i++)
    {
      if (candidates.Has(i))
        ranked.push_back(i);
    }

    return RankWorldIndicesByPlausibility(worlds, ranked, information);
  }

  /**
   * Apply the shared staged decision-world pipeline.
   *
   * This is the single ordered filter path now shared by explanation,
   * reporting, and compacted bridge-state assembly. It intentionally preserves
   * raw candidate-world indices in `activeWorldIndices` so later reporting can
   * talk about the same worlds that survive into search.
   */
  namespace
  {
    void PopulateDecisionWorldPipelineFromOwnedCandidates(
      DecisionWorldPipelineResult& result,
      const BridgeInformationState& information)
    {
      const vector<ParsedWorld>& candidateWorlds = result.candidateWorlds;
      const WorldPipelineState pipeline = EvaluateWorldPipeline(candidateWorlds,
        information, &result.stats);
      result.activeWorldIndices = AcceptedIndices(pipeline.finalSelection);
      result.activeWorlds.reserve(result.activeWorldIndices.size());
      for (unsigned i = 0; i < result.activeWorldIndices.size(); i++)
        result.activeWorlds.push_back(candidateWorlds[result.activeWorldIndices[i]]);

      result.explanation.appliedFollowSuitConstraints =
        pipeline.appliedFollowSuitConstraints;
      result.explanation.finalWorldIndices = result.activeWorldIndices;
      if (candidateWorlds.size() <= kMaxAlphaMuWorlds)
      {
        result.explanation.finalWorldMask = MakeWorldMaskFromIndices(
          static_cast<unsigned>(candidateWorlds.size()), result.activeWorldIndices);
      }
      else
      {
        result.explanation.finalWorldMask = WorldMask::All(static_cast<unsigned>(
          result.activeWorldIndices.size()));
      }
      result.explanation.plausibilityRankedWorldIndices =
        RankWorldIndicesByPlausibility(candidateWorlds,
          result.activeWorldIndices, information);

      int maxPlausibilityScore = 0;
      for (unsigned h = 0; h < information.plausibilityHints.size(); h++)
        maxPlausibilityScore += information.plausibilityHints[h].weight;

      const string followSuitPassReason =
        (result.explanation.appliedFollowSuitConstraints.empty() ?
          "no explicit follow-suit implications" :
          "passed explicit follow-suit implications");
      const string samplingSkipReason =
        string("deterministic sampling seed ") +
        to_string(information.samplingSeed) +
        " skipped this world after canonical ordering";

      const size_t n = candidateWorlds.size();
      result.explanation.worlds.resize(n);

      const auto buildSlice = [&](const size_t beginIdx, const size_t endIdx)
      {
        for (size_t idx = beginIdx; idx < endIdx; idx++)
        {
          const unsigned i = static_cast<unsigned>(idx);
          WorldExplanation& world = result.explanation.worlds[idx];
          world.steps.reserve(8U);
          world.worldIndex = i;
          world.serializedWorld = SerializePBNWorld(candidateWorlds[idx]);
          world.plausibilityMaxScore = maxPlausibilityScore;
          if (! information.plausibilityHints.empty())
          {
            world.plausibilityScore = EvaluateWorldPlausibility(
              candidateWorlds[idx], information,
              &world.satisfiedPlausibilityHints,
              &world.unsatisfiedPlausibilityHints);
          }

          if (! pipeline.knownCards[idx])
          {
            world.accepted = false;
            AddWorldExplanationStep(world, "known_cards", false,
              FirstConstraintFailureReason(candidateWorlds[idx],
                information.knownCardConstraints));
            continue;
          }
          AddWorldExplanationStep(world, "known_cards", true,
            "passed known-card constraints");

          if (! pipeline.bidding[idx])
          {
            world.accepted = false;
            AddWorldExplanationStep(world, "bidding", false,
              FirstConstraintFailureReason(candidateWorlds[idx],
                information.biddingConstraints));
            continue;
          }
          AddWorldExplanationStep(world, "bidding", true,
            "passed bidding constraints");

          if (! pipeline.followSuit[idx])
          {
            world.accepted = false;
            AddWorldExplanationStep(world, "follow_suit", false,
              FirstConstraintFailureReason(candidateWorlds[idx],
                result.explanation.appliedFollowSuitConstraints));
            continue;
          }
          AddWorldExplanationStep(world, "follow_suit", true,
            followSuitPassReason);

          if (! pipeline.playHistory[idx])
          {
            world.accepted = false;
            AddWorldExplanationStep(world, "play_history", false,
              CheckWorldReplayHistory(candidateWorlds[idx],
                information.playHistory, "play-history").reason);
            continue;
          }
          AddWorldExplanationStep(world, "play_history", true,
            "replayed prior tricks legally");

          if (! pipeline.currentTrick[idx])
          {
            world.accepted = false;
            AddWorldExplanationStep(world, "current_trick", false,
              CheckWorldReplayHistoryAfterHistory(candidateWorlds[idx],
                information.playHistory, information.currentTrickHistory,
                "current-trick").reason);
            continue;
          }
          AddWorldExplanationStep(world, "current_trick", true,
            "replayed the current partial trick legally");

          if (information.deduplicateEquivalentWorlds &&
              ! pipeline.deduplication[idx])
          {
            world.accepted = false;
            const string dupReason =
              string("duplicate of surviving world ") +
              to_string(pipeline.canonicalDuplicateOf[idx]);
            AddWorldExplanationStep(world, "deduplication", false, dupReason);
            continue;
          }
          if (information.deduplicateEquivalentWorlds)
          {
            AddWorldExplanationStep(world, "deduplication", true,
              "kept as the canonical surviving world");
          }

          if (! pipeline.finalSelection[idx])
          {
            world.accepted = false;
            AddWorldExplanationStep(world, "sampling", false,
              samplingSkipReason);
            continue;
          }

          if (information.sampleLimit != 0)
          {
            AddWorldExplanationStep(world, "sampling", true,
              "retained by deterministic sampling");
          }

          world.accepted = true;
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
            buildSlice(beginIdx, endIdx);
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
              buildSlice(beginIdx, endIdx);
            });
          }
          for (size_t w = 0U; w < pool.size(); w++)
            pool[w].join();
#endif
          return;
        }
      }

      buildSlice(0U, n);
    }
  }

  DecisionWorldPipelineResult BuildDecisionWorldPipeline(
    const vector<ParsedWorld>& candidateWorlds,
    const BridgeInformationState& information)
  {
    DecisionWorldPipelineResult result;
    result.candidateWorlds = candidateWorlds;
    PopulateDecisionWorldPipelineFromOwnedCandidates(result, information);
    return result;
  }

  DecisionWorldPipelineResult BuildDecisionWorldPipeline(
    vector<ParsedWorld>&& candidateWorlds,
    const BridgeInformationState& information)
  {
    DecisionWorldPipelineResult result;
    result.candidateWorlds = std::move(candidateWorlds);
    PopulateDecisionWorldPipelineFromOwnedCandidates(result, information);
    return result;
  }

  WorldMask GeneratePossibleWorlds(
    const vector<ParsedWorld>& worlds,
    const BridgeInformationState& information,
    WorldGenerationStats* stats)
  {
#ifndef NDEBUG
    DebugCheckWorldMaskCapacity(static_cast<unsigned>(worlds.size()),
      "GeneratePossibleWorlds");
#endif
    const DecisionWorldPipelineResult pipeline = BuildDecisionWorldPipeline(
      worlds, information);
    if (stats != NULL)
      *stats = pipeline.stats;
    return MakeWorldMaskFromIndices(static_cast<unsigned>(worlds.size()),
      pipeline.activeWorldIndices);
  }

  WorldGenerationExplanation ExplainPossibleWorldGeneration(
    const vector<ParsedWorld>& worlds,
    const BridgeInformationState& information)
  {
    return BuildDecisionWorldPipeline(worlds, information).explanation;
  }

  WorldMask GeneratePossibleWorlds(
    const vector<ParsedWorld>& worlds,
    const vector<WorldConstraint>& constraints)
  {
    BridgeInformationState information;
    information.knownCardConstraints = constraints;
    return GeneratePossibleWorlds(worlds, information, NULL);
  }

  HistoryDerivedWorldSpec BuildWorldSpecFromDeal(
    const dealPBN& fullDeal,
    const int declarerSeat,
    const vector<PlayHistoryEvent>& playedCards)
  {
    HistoryDerivedWorldSpec spec;
    const ParsedWorld fullWorld = ParsePBNWorld(fullDeal.remainCards);

    const int dummySeat = (declarerSeat + 2) % 4;
    const int lho = (declarerSeat + 1) % 4;
    const int rho = (declarerSeat + 3) % 4;

    set<pair<int,char> > allPlayed;
    for (unsigned i = 0; i < playedCards.size(); i++)
      allPlayed.insert(make_pair(playedCards[i].move.suit,
                                 playedCards[i].move.rank));

    ParsedWorld seedWorld;
    for (int s = 0; s < 4; s++)
    {
      for (int visSeat = 0; visSeat < 2; visSeat++)
      {
        const int seat = (visSeat == 0) ? declarerSeat : dummySeat;
        seedWorld.suits[seat][s] = "";
        const string& orig = fullWorld.suits[seat][s];
        for (unsigned c = 0; c < orig.size(); c++)
        {
          if (allPlayed.find(make_pair(s, orig[c])) == allPlayed.end())
            seedWorld.suits[seat][s] += orig[c];
        }
      }
      seedWorld.suits[lho][s] = "";
      seedWorld.suits[rho][s] = "";
    }

    spec.hiddenSeats.push_back(lho);
    spec.hiddenSeats.push_back(rho);
    spec.inferHiddenCardsFromVisibleHands = false;

    vector<BridgeMove> hiddenPool;
    const string ranks = "AKQJT98765432";
    for (int suit = 0; suit < 4; suit++)
    {
      for (unsigned r = 0; r < ranks.size(); r++)
      {
        const char rank = ranks[r];
        if (allPlayed.find(make_pair(suit, rank)) != allPlayed.end())
          continue;
        if (FindCardSeatInWorld(seedWorld, suit, rank) >= 0)
          continue;
        hiddenPool.push_back(BridgeMove(suit, rank));
      }
    }

    int cardsPlayedBySeat[4] = {0, 0, 0, 0};
    for (unsigned i = 0; i < playedCards.size(); i++)
      cardsPlayedBySeat[playedCards[i].player]++;

    unsigned idx = 0;
    for (unsigned h = 0; h < spec.hiddenSeats.size(); h++)
    {
      const int seat = spec.hiddenSeats[h];
      const unsigned remaining = static_cast<unsigned>(
        13 - cardsPlayedBySeat[seat]);
      for (unsigned c = 0; c < remaining && idx < hiddenPool.size(); c++, idx++)
        seedWorld.suits[seat][hiddenPool[idx].suit] += hiddenPool[idx].rank;
    }
    spec.seedWorld = seedWorld;

    return spec;
  }


  /**
   * Build the default play-derived information state for one decision point.
   *
   * Visible remaining cards become hard known-card constraints, completed tricks
   * are separated from the currently open trick for staged legality replay, and
   * deterministic sampling / deduplication defaults are initialized here before
   * any external override facts are appended.
   */
  BridgeInformationState BuildInformationStateFromPlay(
    const dealPBN& fullDeal,
    const int declarerSeat,
    const vector<PlayHistoryEvent>& playedCards,
    const unsigned maxWorlds,
    const unsigned samplingSeed)
  {
    BridgeInformationState info;
    const ParsedWorld fullWorld = ParsePBNWorld(fullDeal.remainCards);
    const int dummySeat = (declarerSeat + 2) % 4;

    set<pair<int,char> > playedByVisible;
    for (unsigned i = 0; i < playedCards.size(); i++)
    {
      const int player = playedCards[i].player;
      if (player == declarerSeat || player == dummySeat)
        playedByVisible.insert(make_pair(
          playedCards[i].move.suit, playedCards[i].move.rank));
    }

    for (int seat = 0; seat < 4; seat++)
    {
      if (seat != declarerSeat && seat != dummySeat)
        continue;
      for (int s = 0; s < 4; s++)
      {
        const string& hand = fullWorld.suits[seat][s];
        for (unsigned c = 0; c < hand.size(); c++)
        {
          if (playedByVisible.find(make_pair(s, hand[c])) ==
              playedByVisible.end())
          {
            info.knownCardConstraints.push_back(
              WorldConstraint::HasCard(seat, s, hand[c]));
          }
        }
      }
    }

    unsigned cardsInCurrentTrick = playedCards.size() % 4;
    unsigned completedCards = playedCards.size() - cardsInCurrentTrick;

    for (unsigned i = 0; i < completedCards; i++)
      info.playHistory.push_back(playedCards[i]);

    for (unsigned i = completedCards; i < playedCards.size(); i++)
      info.currentTrickHistory.push_back(playedCards[i]);

    info.deriveFollowSuitConstraints = true;
    info.deduplicateEquivalentWorlds = true;
    info.sampleLimit = maxWorlds;
    info.samplingSeed = samplingSeed;
    return info;
  }

  /**
   * Merge externally supplied decision-point facts onto the play-derived base
   * information state.
   *
   * Current semantics intentionally append hard constraints and plausibility
   * hints while leaving replay histories authoritative from the play-derived
   * state. Sampling controls are taken from the explicit decision request so the
   * final world set remains reproducible for the requested budget and seed.
   */
  BridgeInformationState ApplyInformationOverrides(
    const BridgeInformationState& base,
    const BridgeInformationState& overrides,
    const unsigned maxWorlds,
    const unsigned samplingSeed)
  {
    BridgeInformationState merged(base);
    merged.knownCardConstraints.insert(merged.knownCardConstraints.end(),
      overrides.knownCardConstraints.begin(),
      overrides.knownCardConstraints.end());
    merged.biddingConstraints.insert(merged.biddingConstraints.end(),
      overrides.biddingConstraints.begin(),
      overrides.biddingConstraints.end());
    merged.followSuitConstraints.insert(merged.followSuitConstraints.end(),
      overrides.followSuitConstraints.begin(),
      overrides.followSuitConstraints.end());
    merged.plausibilityHints.insert(merged.plausibilityHints.end(),
      overrides.plausibilityHints.begin(),
      overrides.plausibilityHints.end());
    merged.deriveFollowSuitConstraints =
      overrides.deriveFollowSuitConstraints;
    merged.deduplicateEquivalentWorlds =
      overrides.deduplicateEquivalentWorlds;
    merged.sampleLimit = maxWorlds;
    merged.samplingSeed = samplingSeed;
    merged.samplingPolicy = overrides.samplingPolicy;
    return merged;
  }
}

