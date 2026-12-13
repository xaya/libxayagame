// Copyright (C) 2019-2026 The Xaya developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "channelmanager.hpp"

#include "channelstatejson.hpp"
#include "stateproof.hpp"

#include <exception>

namespace xaya
{

ChannelManager::DisputeData::DisputeData ()
{
  pendingResolution.SetNull ();
}

ChannelManager::ChannelManager (const BoardRules& r, OpenChannel& oc,
                                const SignatureVerifier& v, SignatureSigner& s,
                                const std::string& gId, const uint256& id,
                                const std::string& name)
  : rules(r), game(oc), verifier(v), signer(s),
    gameId(gId), channelId(id), playerName(name),
    boardStates(rules, verifier, gameId, channelId)
{
  blockHash.SetNull ();
  pendingPutStateOnChain.SetNull ();
  pendingDispute.SetNull ();
}

void
ChannelManager::SetOffChainBroadcast (OffChainBroadcast& s)
{
  CHECK (offChainSender == nullptr);
  offChainSender = &s;
}

void
ChannelManager::SetMoveSender (MoveSender& s)
{
  CHECK (onChainSender == nullptr);
  onChainSender = &s;
}

void
ChannelManager::TryResolveDispute ()
{
  VLOG (1)
      << "Trying to resolve a potential dispute for channel "
      << channelId.ToHex ();

  if (!exists)
    {
      VLOG (1) << "This channel does not exist on-chain";
      return;
    }
  if (dispute == nullptr)
    {
      VLOG (1) << "There is no dispute for the channel";
      return;
    }
  if (!dispute->pendingResolution.IsNull ())
    {
      VLOG (1) << "There may be a pending resolution already";
      return;
    }

  CHECK_NE (dispute->turn, ParsedBoardState::NO_TURN);
  const auto& meta = boardStates.GetMetadata ();
  CHECK_GE (dispute->turn, 0);
  CHECK_LT (dispute->turn, meta.participants_size ());
  const std::string& disputedPlayer = meta.participants (dispute->turn).name ();
  if (disputedPlayer != playerName)
    {
      VLOG (1)
          << "Disputed player is " << disputedPlayer
          << ", we are " << playerName;
      return;
    }

  const unsigned latestCnt = boardStates.GetLatestState ().TurnCount ();
  if (latestCnt <= dispute->count)
    {
      VLOG (1)
          << "We have no better state than the disputed turn count "
          << dispute->count;
      return;
    }

  LOG (INFO)
      << "Channel " << channelId.ToHex ()
      << " has a dispute for our turn, we have a better state"
      << " at turn count " << latestCnt
      << " (dispute: " << dispute->count << ")";
  CHECK (onChainSender != nullptr);
  dispute->pendingResolution
      = onChainSender->SendResolution (boardStates.GetStateProof ());
}

bool
ChannelManager::ProcessAutoMoves ()
{
  if (!exists)
    {
      VLOG (1) << "Channel does not exist on chain, not processing automoves";
      return false;
    }

  VLOG (1) << "Processing potential auto moves...";
  bool found = false;
  while (true)
    {
      const auto& state = boardStates.GetLatestState ();

      const auto& meta = boardStates.GetMetadata ();
      const int turn = state.WhoseTurn ();
      if (turn == ParsedBoardState::NO_TURN)
        {
          VLOG (1) << "We are in a no-turn state";
          break;
        }
      CHECK_GE (turn, 0);
      CHECK_LT (turn, meta.participants_size ());
      if (meta.participants (turn).name () != playerName)
        {
          VLOG (1) << "It is not our turn";
          break;
        }

      BoardMove mv;
      if (!game.MaybeAutoMove (state, mv))
        {
          VLOG (1) << "I didn't find an automove";
          break;
        }

      LOG (INFO) << "Found automove: " << mv;
      CHECK (ApplyLocalMove (mv));
      pendingBroadcast = true;
      /* A move was applied, so the post-update work is due even if the
         next iteration fails (e.g. the next signature throws).  */
      pendingStateUpdate = true;
      found = true;
    }

  return found;
}

void
ChannelManager::BroadcastStateIfNeeded ()
{
  if (!pendingBroadcast)
    return;

  CHECK (offChainSender != nullptr);
  try
    {
      offChainSender->SendNewState (boardStates.GetReinitId (),
                                    boardStates.GetStateProof ());
    }
  catch (const std::exception& exc)
    {
      LOG (WARNING)
          << "Failed to broadcast state for channel " << channelId.ToHex ()
          << ", will retry: " << exc.what ();
      return;
    }

  /* Only clear the flag after the send succeeded.  If it failed, the next
     state update will retry the broadcast.  */
  pendingBroadcast = false;
}

void
ChannelManager::ProcessStateUpdate (bool broadcast)
{
  pendingStateUpdate = true;

  /* Remember the intent to broadcast before running any fallible work.  If
     the automove chain throws (e.g. due to a transient signing error), the
     state accepted here must still be broadcast by a later retry, even if no
     further automove is found then.  */
  if (broadcast)
    pendingBroadcast = true;

  if (ProcessAutoMoves ())
    pendingBroadcast = true;

  /* On-chain recovery must not be blocked by a failed off-chain broadcast.
     The broadcast is retried afterwards, and a failure keeps the pending
     flag set for the next update.  */
  TryResolveDispute ();

  if (onChainSender != nullptr)
    game.MaybeOnChainMove (boardStates.GetLatestState (), *onChainSender);

  NotifyStateChange ();

  /* The post-update work is complete.  A failed broadcast is tracked
     separately by pendingBroadcast.  */
  pendingStateUpdate = false;

  BroadcastStateIfNeeded ();
}

void
ChannelManager::ProcessOffChain (const std::string& reinitId,
                                 const proto::StateProof& proof)
{
  if (!boardStates.UpdateWithMove (reinitId, proof))
    {
      /* A repeated update is not fresher, but it may still be the retry of
         a state update whose processing (e.g. signing an automove) failed
         before, or of a message whose broadcast failed.  */
      if (pendingStateUpdate)
        ProcessStateUpdate (false);
      else
        BroadcastStateIfNeeded ();
      return;
    }

  ProcessStateUpdate (false);
}

void
ChannelManager::ProcessOnChainNonExistant (const uint256& blk, const unsigned h)
{
  LOG_IF (INFO, exists)
      << "Channel " << channelId.ToHex () << " no longer exists on-chain";

  /* If the channel no longer exists on chain, set the list of participants
     for the broadcaster to empty.  */
  if (offChainSender != nullptr)
    offChainSender->SetParticipants (proto::ChannelMetadata ());

  blockHash = blk;
  onChainHeight = h;
  exists = false;

  /* Any pending state update no longer makes sense without an on-chain
     channel, in particular automoves must not be retried.  */
  pendingStateUpdate = false;

  NotifyStateChange ();
}

namespace
{

/**
 * If a txid is non-null, check if it is pending.  If it is not,
 * reset it to null.  This is the common logic we apply for disputes and
 * resolutions when a new block comes in.
 */
void
ResetMinedTxid (MoveSender* sender, uint256& txid)
{
  if (txid.IsNull ())
    return;

  /* Somehow we must have sent the previous tx!  */
  CHECK (sender != nullptr);

  if (sender->IsPending (txid))
    {
      LOG (INFO) << "Transaction " << txid.ToHex () << " is still pending";
      return;
    }

  LOG (INFO) << "Transaction " << txid.ToHex () << " is no longer pending";
  txid.SetNull ();
}

} // anonymous namespace

void
ChannelManager::ProcessOnChain (const uint256& blk, const unsigned h,
                                const proto::ChannelMetadata& meta,
                                const BoardState& reinitState,
                                const proto::StateProof& proof,
                                const unsigned disputeHeight)
{
  /* Stage all fallible work before mutating any manager state.  The pending
     txid lookups perform RPC calls and may throw transiently; running them
     first keeps the manager in its previous coherent snapshot and leaves the
     update retryable if they fail.  */
  uint256 newPendingPutStateOnChain = pendingPutStateOnChain;
  uint256 newPendingDispute = pendingDispute;
  ResetMinedTxid (onChainSender, newPendingPutStateOnChain);
  ResetMinedTxid (onChainSender, newPendingDispute);

  uint256 newPendingResolution;
  newPendingResolution.SetNull ();
  if (disputeHeight != 0 && dispute != nullptr)
    {
      newPendingResolution = dispute->pendingResolution;
      ResetMinedTxid (onChainSender, newPendingResolution);
    }

  /* Update the rolling state.  This verifies the on-chain base and commits
     it; failures there must not publish the channel unless it was initialised
     successfully.  Queued off-chain updates are processed on top of the base,
     but failures there are kept pending (and retried) rather than propagated,
     so that the manager can always commit a consistent on-chain snapshot.  */
  boardStates.UpdateOnChain (meta, reinitState, proof);

  /* Parse dispute data before mutating the dispute state, so that a failure
     cannot leave it partially updated.  */
  std::unique_ptr<ParsedBoardState> disputedState;
  if (disputeHeight != 0)
    {
      disputedState = rules.ParseState (channelId, meta,
                                        UnverifiedProofEndState (proof));
      CHECK (disputedState != nullptr);
    }

  /* All fallible work has succeeded, so commit the new manager state in one
     infallible block.  */
  LOG_IF (INFO, !exists)
      << "Channel " << channelId.ToHex () << " is now found on-chain";

  blockHash = blk;
  onChainHeight = h;
  pendingPutStateOnChain = newPendingPutStateOnChain;
  pendingDispute = newPendingDispute;
  exists = true;

  if (disputeHeight == 0)
    {
      LOG_IF (INFO, dispute != nullptr)
          << "Dispute on channel " << channelId.ToHex () << " is resolved";
      dispute.reset ();
    }
  else
    {
      if (dispute == nullptr)
        {
          LOG (INFO)
              << "Channel " << channelId.ToHex ()
              << " has now a dispute for height " << disputeHeight;
          dispute = std::make_unique<DisputeData> ();
        }

      dispute->height = disputeHeight;
      dispute->pendingResolution = newPendingResolution;

      dispute->turn = disputedState->WhoseTurn ();
      dispute->count = disputedState->TurnCount ();
    }

  /* Update the list of participants for the off-chain broadcaster to the
     latest known version.  */
  if (offChainSender != nullptr)
    offChainSender->SetParticipants (meta);

  ProcessStateUpdate (false);
}

bool
ChannelManager::HasPendingQueuedUpdates () const
{
  /* If the channel is not on chain, we cannot process queued updates now.
     They are picked up again once the channel is found on chain.  */
  return exists && boardStates.HasPendingQueuedUpdates ();
}

bool
ChannelManager::ApplyLocalMove (const BoardMove& mv)
{
  CHECK (exists);

  proto::StateProof newProof;
  if (!ExtendStateProof (verifier, signer, rules, gameId, channelId,
                         boardStates.GetMetadata (),
                         boardStates.GetStateProof (), mv, newProof))
    {
      LOG (ERROR) << "Failed to extend state with local move";
      return false;
    }

  /* The update is guaranteed to yield a change at this point, since otherwise
     ExtendStateProof would already have failed.  */
  CHECK (boardStates.UpdateWithMove (boardStates.GetReinitId (), newProof));

  return true;
}

void
ChannelManager::ProcessLocalMove (const BoardMove& mv)
{
  LOG (INFO) << "Local move: " << mv;

  if (!exists)
    {
      LOG (ERROR) << "Channel does not exist on chain, ingoring local move";
      return;
    }

  if (!ApplyLocalMove (mv))
    return;

  ProcessStateUpdate (true);
}

void
ChannelManager::TriggerAutoMoves ()
{
  if (!exists)
    {
      LOG (INFO) << "Channel does not exist on chain, not triggering automoves";
      return;
    }

  if (pendingStateUpdate)
    {
      LOG (INFO) << "Retrying pending state update before automoves";
      ProcessStateUpdate (false);
      return;
    }

  if (!ProcessAutoMoves ())
    {
      LOG (INFO) << "Automoves triggered explicitly, but none found";
      BroadcastStateIfNeeded ();
      return;
    }

  ProcessStateUpdate (true);
}

uint256
ChannelManager::PutStateOnChain ()
{
  LOG (INFO)
      << "Trying to put the latest state on chain for " << channelId.ToHex ();

  uint256 txidNull;
  txidNull.SetNull ();

  if (!exists)
    {
      LOG (WARNING) << "The channel does not exist on chain";
      return txidNull;
    }

  const unsigned latestCnt = boardStates.GetLatestState ().TurnCount ();
  const unsigned onChainCnt = boardStates.GetOnChainTurnCount ();
  if (latestCnt <= boardStates.GetOnChainTurnCount ())
    {
      /* We always update the latest state based on what we get on chain,
         so it should not happen that the on-chain count is actually
         better than the latest state.  */
      CHECK_EQ (latestCnt, onChainCnt);
      LOG (WARNING)
          << "Latest state on chain matches the best known state already"
          << " at turn count " << onChainCnt
          << ", not sending the state on chain";
      return txidNull;
    }

  CHECK (onChainSender != nullptr);
  pendingPutStateOnChain
      = onChainSender->SendResolution (boardStates.GetStateProof ());
  return pendingPutStateOnChain;
}

uint256
ChannelManager::FileDispute ()
{
  LOG (INFO) << "Trying to file a dispute for channel " << channelId.ToHex ();

  uint256 txidNull;
  txidNull.SetNull ();

  if (!exists)
    {
      LOG (WARNING) << "The channel does not exist on chain";
      return txidNull;
    }
  if (dispute != nullptr)
    {
      LOG (WARNING) << "There is already a dispute for the channel";
      return txidNull;
    }
  if (!pendingDispute.IsNull ())
    {
      LOG (WARNING) << "There may already be a pending dispute";
      return txidNull;
    }

  CHECK (onChainSender != nullptr);
  pendingDispute = onChainSender->SendDispute (boardStates.GetStateProof ());
  return pendingDispute;
}

Json::Value
ChannelManager::ToJson () const
{
  Json::Value res(Json::objectValue);
  res["id"] = channelId.ToHex ();
  res["playername"] = playerName;
  res["existsonchain"] = exists;
  res["version"] = stateVersion;

  if (!blockHash.IsNull ())
    {
      res["blockhash"] = blockHash.ToHex ();
      res["height"] = static_cast<int> (onChainHeight);
    }

  if (!exists)
    return res;

  Json::Value current(Json::objectValue);
  const auto& meta = boardStates.GetMetadata ();
  const auto& proof = boardStates.GetStateProof ();
  current["meta"] = ChannelMetadataToJson (boardStates.GetMetadata ());
  current["state"] = BoardStateToJson (rules, channelId, meta,
                                       UnverifiedProofEndState (proof));
  res["current"] = current;

  if (dispute != nullptr)
    {
      Json::Value disp(Json::objectValue);
      disp["height"] = static_cast<int> (dispute->height);
      disp["whoseturn"] = dispute->turn;

      const unsigned knownCount = boardStates.GetLatestState ().TurnCount ();
      disp["canresolve"] = (knownCount > dispute->count);

      res["dispute"] = disp;
    }

  Json::Value pending(Json::objectValue);
  if (!pendingPutStateOnChain.IsNull ())
    pending["putstateonchain"] = pendingPutStateOnChain.ToHex ();
  if (!pendingDispute.IsNull ())
    pending["dispute"] = pendingDispute.ToHex ();
  if (dispute != nullptr && !dispute->pendingResolution.IsNull ())
    pending["resolution"] = dispute->pendingResolution.ToHex ();
  res["pending"] = pending;

  return res;
}

void
ChannelManager::NotifyStateChange ()
{
  /* Callers are expected to hold a lock on mut already, as is the case in
     all the updating code that will call here anyway.  */
  CHECK_GT (stateVersion, 0);
  ++stateVersion;
  VLOG (1)
      << "Notifying about state change, new version: "
      << stateVersion;
  for (auto* cb : callbacks)
    cb->StateChanged ();
}

void
ChannelManager::RegisterCallback (Callbacks& cb)
{
  callbacks.insert (&cb);
}

void
ChannelManager::UnregisterCallback (Callbacks& cb)
{
  callbacks.erase (&cb);
}

} // namespace xaya
