// Copyright (C) 2018-2026 The Xaya developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "chaintochannel.hpp"

#include "protoutils.hpp"

#include "proto/metadata.pb.h"
#include "proto/stateproof.pb.h"

#include <xayautil/base64.hpp>

#include <jsonrpccpp/common/exception.h>

#include <glog/logging.h>

#include <chrono>
#include <exception>

namespace xaya
{

ChainToChannelFeeder::ChainToChannelFeeder (ChannelGspRpcClient& r,
                                            SynchronisedChannelManager& cm)
  : rpc(r), manager(cm)
{
  auto cmLocked = manager.Read ();
  channelIdHex = cmLocked->GetChannelId ().ToHex ();

  lastBlock.SetNull ();
}

ChainToChannelFeeder::~ChainToChannelFeeder ()
{
  Stop ();
  CHECK (loop == nullptr);
}

namespace
{

/** Time to wait before retrying after an RPC error in the update loop.  */
constexpr auto RETRY_DELAY = std::chrono::seconds (1);

/**
 * Decodes a JSON value (which must be a base64-encoded string) into a
 * protocol buffer instance of the given type.
 */
template <typename Proto>
  Proto
  DecodeProto (const Json::Value& val)
{
  CHECK (val.isString ());

  Proto res;
  CHECK (ProtoFromBase64 (val.asString (), res));

  return res;
}

} // anonymous namespace

bool
ChainToChannelFeeder::UpdateOnce ()
{
  const auto data = rpc.getchannel (channelIdHex);

  /* Parse the block hash that the GSP reports before anything else, so that
     the loop can still tell whether it is up-to-date if the update does not
     get applied (e.g. because the GSP is catching up).  Note that this does
     not touch lastBlock yet: only an update that was actually applied counts
     for that, otherwise a failure would make the retry be discarded as
     "no change" by waitforchange.  */
  uint256 newBlock;
  newBlock.SetNull ();
  const auto& newBlockVal = data["blockhash"];
  if (!newBlockVal.isNull ())
    {
      CHECK (newBlockVal.isString ());
      CHECK (newBlock.FromHex (newBlockVal.asString ()));
    }

  if (data["state"] != "up-to-date")
    {
      LOG (WARNING)
          << "Channel GSP is in state " << data["state"]
          << ", not updating channel";
      return needsRefresh || (!newBlock.IsNull () && newBlock != lastBlock);
    }

  if (newBlockVal.isNull ())
    {
      /* This will typically not happen, since we already check the return
         value of waitforchange.  But there are two situations where we could
         get here:  On the initial update, and (very unlikely) if the
         existing state gets detached between the waitforchange call and when
         we call getchannel.  */
      LOG (WARNING) << "GSP has no current state yet";
      return needsRefresh;
    }

  const auto& heightVal = data["height"];
  CHECK (heightVal.isUInt ());
  const unsigned height = heightVal.asUInt ();

  LOG (INFO)
      << "New on-chain best block: " << newBlock.ToHex ()
      << " at height " << height;

  const auto& channel = data["channel"];
  if (channel.isNull ())
    {
      LOG (INFO) << "Channel " << channelIdHex << " is not known on-chain";
      auto cmLocked = manager.Access ();
      cmLocked->ProcessOnChainNonExistant (newBlock, height);
      lastBlock = newBlock;
      needsRefresh = false;
      return false;
    }
  CHECK (channel.isObject ());

  CHECK_EQ (channel["id"].asString (), channelIdHex);
  const auto meta
      = DecodeProto<proto::ChannelMetadata> (channel["meta"]["proto"]);
  const auto proof = DecodeProto<proto::StateProof> (channel["state"]["proof"]);

  BoardState reinitState;
  CHECK (DecodeBase64 (channel["reinit"]["base64"].asString (), reinitState));

  unsigned disputeHeight = 0;
  const auto& disputeVal = channel["disputeheight"];
  if (!disputeVal.isNull ())
    {
      CHECK (disputeVal.isUInt ());
      disputeHeight = disputeVal.asUInt ();
    }

  auto cmLocked = manager.Access ();
  cmLocked->ProcessOnChain (newBlock, height, meta, reinitState,
                            proof, disputeHeight);
  lastBlock = newBlock;
  needsRefresh = false;
  LOG (INFO) << "Updated channel from on-chain state: " << channelIdHex;

  return false;
}

void
ChainToChannelFeeder::RunLoop ()
{
  while (!stopLoop)
    {
      bool retry = false;

      try
        {
          const bool pending = UpdateOnce ();

          /* If processing queued off-chain updates failed during the
             on-chain update, retry.  This must happen even if no new block
             arrives, so we do not wait in waitforchange in that case.  */
          if (manager.Read ()->HasPendingQueuedUpdates ())
            {
              VLOG (1) << "Retrying pending queued off-chain updates";
              retry = true;
            }

          /* Likewise if the GSP reported a block that we could not apply yet
             (because the update failed or was skipped).  Waiting in
             waitforchange would return that same block immediately, and the
             update would be lost until the next block arrives.  */
          if (pending)
            retry = true;
        }
      catch (const std::exception& exc)
        {
          LOG (WARNING)
              << "Failed to update channel from GSP, retrying: " << exc.what ();
          retry = true;

          /* The exception may have occurred after the manager was updated
             already, so we cannot know which block the manager is at.  Keep
             retrying skipped reads until an update is applied successfully,
             as otherwise a reorg back to our old block would go unnoticed.  */
          needsRefresh = true;
        }

      if (retry)
        {
          std::this_thread::sleep_for (RETRY_DELAY);
          continue;
        }

      /* Wait for the next change, then loop around to update again.  */
      while (!stopLoop)
        {
          const std::string lastBlockHex = lastBlock.ToHex ();

          std::string newBlockHex;
          try
            {
              newBlockHex = rpc.waitforchange (lastBlockHex);
            }
          catch (const jsonrpc::JsonRpcException& exc)
            {
              /* Failures may return immediately (e.g. if the connection is
                 refused), so back off before retrying to avoid busy-looping.
                 Normal calls block until a change or their own timeout.  */
              LOG (WARNING)
                  << "Error calling waitforchange, retrying: " << exc.what ();
              std::this_thread::sleep_for (RETRY_DELAY);
              continue;
            }

          if (newBlockHex.empty ())
            {
              VLOG (1) << "GSP does not have any state yet";
              continue;
            }

          if (newBlockHex == lastBlockHex)
            {
              VLOG (1) << "We are already at newest block";
              continue;
            }

          break;
        }
    }
}

void
ChainToChannelFeeder::Start ()
{
  LOG (INFO) << "Starting chain-to-channel feeder loop...";
  CHECK (loop == nullptr) << "Feeder loop is already running";

  stopLoop = false;
  loop = std::make_unique<std::thread> ([this] ()
    {
      RunLoop ();
    });
}

void
ChainToChannelFeeder::Stop ()
{
  if (loop == nullptr)
    return;

  LOG (INFO) << "Stopping chain-to-channel feeder loop...";

  stopLoop = true;
  loop->join ();
  loop.reset ();
}

} // namespace xaya
