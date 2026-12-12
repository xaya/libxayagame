// Copyright (C) 2019-2026 The Xaya developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "rollingstate.hpp"

#include "protoversion.hpp"
#include "stateproof.hpp"

#include <xayautil/base64.hpp>

#include <google/protobuf/util/message_differencer.h>

#include <glog/logging.h>

#include <exception>

using google::protobuf::util::MessageDifferencer;

namespace xaya
{

namespace
{

/**
 * Maximum size of the state-update queue for unknown reinits.  This protects
 * against DoS.  In practice, the queue is needed only in rare edge cases
 * at all, and then one or two entries in total are most likely more than
 * enough.
 */
constexpr size_t STATE_UPDATE_QUEUE_SIZE = 100;

} // anonymous namespace

/* ************************************************************************** */

void
StateUpdateQueue::Insert (const std::string& reinit,
                          const proto::StateProof& upd)
{
  /* If we are at capacity, drop all reinits apart from the current one
     as a first step.  */
  if (size == maxSize)
    {
      LOG_FIRST_N (WARNING, 10)
          << "StateUpdateQueue has reached maximum size,"
          << " we will drop some elements";

      auto mit = updates.begin ();
      while (mit != updates.end ())
        {
          if (mit->first == reinit)
            ++mit;
          else
            {
              CHECK_GE (size, mit->second.size ());
              size -= mit->second.size ();
              mit = updates.erase (mit);
            }
        }
    }

  /* If we are still at capacity, we only have the current reinit left,
     and start dropping the oldest elements for it.  */
  if (size == maxSize)
    {
      CHECK_EQ (updates.size (), 1);
      const auto mit = updates.begin ();
      CHECK_EQ (mit->first, reinit);
      CHECK_EQ (mit->second.size (), size);
      --size;
      mit->second.pop_front ();
    }

  CHECK_LT (size, maxSize);
  ++size;
  updates[reinit].push_back (upd);
}

std::deque<proto::StateProof>
StateUpdateQueue::ExtractQueue (const std::string& reinit)
{
  auto mit = updates.find (reinit);
  if (mit == updates.end ())
    return {};

  auto res = std::move (mit->second);

  CHECK_GE (size, res.size ());
  size -= res.size ();

  updates.erase (mit);

  return res;
}

bool
StateUpdateQueue::HasUpdates (const std::string& reinit) const
{
  const auto mit = updates.find (reinit);
  return mit != updates.end () && !mit->second.empty ();
}

/* ************************************************************************** */

RollingState::RollingState (const BoardRules& r, const SignatureVerifier& v,
                            const std::string& gId, const uint256& id)
  : rules(r), verifier(v), gameId(gId), channelId(id),
    queuedMovesForReinit(STATE_UPDATE_QUEUE_SIZE)
{}

const ParsedBoardState&
RollingState::GetLatestState () const
{
  CHECK (!reinits.empty ()) << "RollingState has not been initialised yet";
  const auto mit = reinits.find (reinitId);
  CHECK (mit != reinits.end ());

  /* The parsed state contains a reference to ChannelMetadata.  It should
     be exactly the one stored in the reinit entry, because otherwise we
     run the risk of having a bad reference there.  This may catch bugs
     in the code that sets latestState, and ensures there is nothing really
     strange going on.  */
  CHECK_EQ (&mit->second.latestState->GetMetadata (), mit->second.meta.get ());

  return *mit->second.latestState;
}

const proto::StateProof&
RollingState::GetStateProof () const
{
  CHECK (!reinits.empty ()) << "RollingState has not been initialised yet";
  const auto mit = reinits.find (reinitId);
  CHECK (mit != reinits.end ());
  return mit->second.proof;
}

unsigned
RollingState::GetOnChainTurnCount () const
{
  CHECK (!reinits.empty ()) << "RollingState has not been initialised yet";
  const auto mit = reinits.find (reinitId);
  CHECK (mit != reinits.end ());
  return mit->second.onChainTurn;
}

const std::string&
RollingState::GetReinitId () const
{
  CHECK (!reinits.empty ()) << "RollingState has not been initialised yet";
  return reinitId;
}

const proto::ChannelMetadata&
RollingState::GetMetadata () const
{
  CHECK (!reinits.empty ()) << "RollingState has not been initialised yet";
  const auto mit = reinits.find (reinitId);
  CHECK (mit != reinits.end ());
  return *mit->second.meta;
}

bool
RollingState::UpdateReinitWithMove (ReinitData& entry,
                                    const proto::StateProof& proof)
{
  /* Verify that the StateProof proto is valid with the expected version
     and has no unknown fields.  We do not want to accept a current state
     proof that would then be invalid when put on chain!  */
  if (!CheckVersionedProto (rules, *entry.meta, proof))
    {
      LOG (WARNING) << "Off-chain update has invalid versioned state proof";
      return false;
    }

  /* Make sure that the state proof is actually valid.  In contrast to
     on-chain updates (which are filtered through the GSP), the data we get
     here comes straight from the other players and may be complete garbage.  */
  BoardState provenState;
  if (!VerifyStateProof (verifier, rules, gameId, channelId, *entry.meta,
                         entry.reinitState, proof, provenState))
    {
      LOG (WARNING)
          << "Off-chain update for channel " << channelId.ToHex ()
          << " has an invalid state proof";
      return false;
    }
  auto parsed = rules.ParseState (channelId, *entry.meta, provenState);
  CHECK (parsed != nullptr);

  /* The state proof is valid.  Update our state if the provided one is actually
     fresher than what we have already.  */
  const unsigned parsedCnt = parsed->TurnCount ();
  LOG (INFO)
      << "Received off-chain update for channel " << channelId.ToHex ()
      << " with turn count " << parsedCnt;

  const unsigned currentCnt = entry.latestState->TurnCount ();
  if (currentCnt >= parsedCnt)
    {
      LOG (INFO)
          << "The new state is not fresher than the known one"
          << " with turn count " << currentCnt;
      return false;
    }

  LOG (INFO) << "The new state is fresher, updating";
  entry.proof = proof;
  entry.latestState = std::move (parsed);

  return true;
}

void
RollingState::ProcessQueuedUpdatesInternal (const std::string& reinit,
                                            ReinitData& entry, bool& changed)
{
  auto updateQueue = queuedMovesForReinit.ExtractQueue (reinit);

  size_t i = 0;
  try
    {
      for (; i < updateQueue.size (); ++i)
        changed = UpdateReinitWithMove (entry, updateQueue[i]) || changed;
    }
  catch (...)
    {
      /* Updates that were applied already remain valid and should not be
         queued again.  Only retry the failing and remaining ones.  */
      for (size_t j = i; j < updateQueue.size (); ++j)
        queuedMovesForReinit.Insert (reinit, updateQueue[j]);
      throw;
    }
}

bool
RollingState::ProcessQueuedUpdates (const std::string& reinit,
                                    ReinitData& entry)
{
  bool changed = false;
  try
    {
      ProcessQueuedUpdatesInternal (reinit, entry, changed);
    }
  catch (const std::exception& exc)
    {
      LOG (WARNING)
          << "Failed to process queued off-chain updates for channel "
          << channelId.ToHex () << ", will retry: " << exc.what ();
    }
  catch (...)
    {
      LOG (WARNING)
          << "Failed to process queued off-chain updates for channel "
          << channelId.ToHex () << ", will retry";
    }

  return changed;
}

bool
RollingState::UpdateOnChain (const proto::ChannelMetadata& meta,
                             const BoardState& reinitState,
                             const proto::StateProof& proof)
{
  /* Since this comes from on-chain, it "should" be valid!  */
  CHECK (CheckVersionedProto (rules, meta, proof));

  BoardState provenState;
  CHECK (VerifyStateProof (verifier, rules, gameId, channelId, meta,
                           reinitState, proof, provenState))
      << "State proof provided on-chain is not valid";

  /* We keep track of whether or not the reinit ID changed, which we need to
     determine what to return for the case that the ID exists already and our
     state is not as fresh as the known one.  The reinitId is only updated
     once the corresponding entry exists in the map, so that the instance
     remains readable if verification throws.  */
  const std::string newReinitId = meta.reinit ();
  const bool reinitChange = (reinitId != newReinitId);

  LOG (INFO)
      << "Performing on-chain update for channel " << channelId.ToHex ()
      << " and reinitialisation " << EncodeBase64 (newReinitId);

  /* Add a new entry for the reinit map if we don't have the ID yet.  Build
     the verified on-chain base state first, then commit it and merge any
     queued off-chain updates into it.  The on-chain base is ground truth
     and committed right away; if processing the queued updates fails, that
     is logged and they are retried later, without undoing the base.  */
  const auto mit = reinits.find (newReinitId);
  if (mit == reinits.end ())
    {
      ReinitData entry;
      entry.meta = std::make_unique<proto::ChannelMetadata> (meta);
      entry.reinitState = reinitState;
      entry.proof = proof;
      entry.latestState = rules.ParseState (channelId, *entry.meta,
                                            provenState);
      CHECK (entry.latestState != nullptr);
      entry.onChainTurn = entry.latestState->TurnCount ();

      LOG (INFO)
          << "Added previously unknown reinitialisation.  Turn count: "
          << entry.latestState->TurnCount ();

      const auto res = reinits.emplace (newReinitId, std::move (entry));
      CHECK (res.second);

      /* Set the current reinit before processing the queue, so the instance
         is readable (and the queue can be retried) even if processing
         fails.  */
      reinitId = newReinitId;

      ProcessQueuedUpdates (newReinitId, res.first->second);

      return true;
    }

  /* Update the entry to the new state, in case it is actually fresher
     than the state that we already have.  */
  ReinitData& entry = mit->second;
  CHECK (MessageDifferencer::Equals (meta, *entry.meta));
  CHECK_EQ (reinitState, entry.reinitState);

  auto parsed = rules.ParseState (channelId, *entry.meta, provenState);
  CHECK (parsed != nullptr);
  const unsigned parsedCnt = parsed->TurnCount ();
  LOG (INFO) << "Turn count provided in the update: " << parsedCnt;

  reinitId = newReinitId;

  /* The proof provided here reflects the state that is currently confirmed
     on chain, so set the turn count accordingly.  This typically moves
     forward, but can also go backwards in case of a reorg.  */
  VLOG (1) << "Updating on-chain turn count to " << parsedCnt;
  entry.onChainTurn = parsedCnt;

  const unsigned currentCnt = entry.latestState->TurnCount ();
  if (currentCnt >= parsedCnt)
    {
      LOG (INFO)
          << "The new state is not fresher than the known one"
          << " with turn count " << currentCnt;
      const bool queuedChanged
          = ProcessQueuedUpdates (newReinitId, entry);
      return reinitChange || queuedChanged;
    }

  LOG (INFO) << "The new state is fresher, updating";
  entry.proof = proof;
  entry.latestState = std::move (parsed);
  ProcessQueuedUpdates (newReinitId, entry);
  return true;
}

bool
RollingState::HasPendingQueuedUpdates () const
{
  if (reinits.empty ())
    return false;

  return queuedMovesForReinit.HasUpdates (reinitId);
}

bool
RollingState::UpdateWithMove (const std::string& updReinit,
                              const proto::StateProof& proof)
{
  /* For this update, we do not care whether the reinit ID is the "current" one
     or not.  We simply update the associated state if have any, so that we
     stay up-to-date as much as possible.  For instance, it could happen that
     we receive an off-chain move later than an on-chain update that changed
     the channel; then we still want to apply the off-chain update, in case
     the on-chain move gets detached again or something like that.

     Similarly, if we receive an update for a reinit that is not known at all
     yet, we queue it up so that we can process it later in case the reinit
     gets created.  This is needed for situations where our peer might have
     received an on-chain update earlier than us, and we receive their
     off-chain move before the on-chain update.  */

  const auto mit = reinits.find (updReinit);
  if (mit == reinits.end ())
    {
      LOG (WARNING)
          << "Off-chain update for channel " << channelId.ToHex ()
          << " has unknown reinitialisation ID: " << EncodeBase64 (updReinit);
      queuedMovesForReinit.Insert (updReinit, proof);
      return false;
    }
  ReinitData& entry = mit->second;

  /* In this case, we return a change if and only if the update was done to
     the current reinit ID.  We do not want to signal a change when another
     reinit ID was updated (that will instead be signalled by UpdateOnChain
     when switching to that reinit ID).  */
  const bool advanced = UpdateReinitWithMove (entry, proof);
  return advanced && (updReinit == reinitId);
}

/* ************************************************************************** */

} // namespace xaya
