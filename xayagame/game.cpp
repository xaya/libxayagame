// Copyright (C) 2018-2026 The Xaya developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "game.hpp"

#include "perftimer.hpp"

#include <xayautil/cryptorand.hpp>

#include <jsonrpccpp/common/errors.h>
#include <jsonrpccpp/common/exception.h>

#include <gflags/gflags.h>
#include <glog/logging.h>

#include <sstream>
#include <stdexcept>
#include <thread>

/**
 * Timeout for WaitForChange (i.e. return after this time even if there
 * has not been any change).  Having a timeout in the first place avoids
 * collecting more and more blocked threads in the worst case.
 */
DEFINE_int32 (xaya_waitforchange_timeout_ms, 5'000,
              "timeout for waitforchange calls");

/**
 * The maximum accepted staleness of ZMQ.  If no block updates have been
 * received in that time frame, we assume the connection is broken, and
 * try to reconnect.
 */
DEFINE_int32 (xaya_zmq_staleness_ms, 120'000,
              "ZeroMQ staleness before reconnection attempt");

/**
 * If set to non-zero, this indicates the interval (in milliseconds)
 * at which a running Game should probe its connection to Xaya Core.
 */
DEFINE_int32 (xaya_connection_check_ms, 0,
              "if non-zero, interval between connection checks");

/**
 * If set to true, crash (CHECK-fail) when a block detach happens beyond
 * pruning depth instead of resetting and syncing from scratch.
 */
DEFINE_bool (xaya_crash_without_undo, false,
             "if true, crash instead of syncing from scratch for a reorg"
             " beyond pruning depth");

namespace xaya
{

/* ************************************************************************** */

/**
 * Helper class that runs a background thread.  At regular intervals,
 * it calls Game::ProbeAndFixConnection.
 */
class Game::ConnectionCheckerThread
{

private:

  /** The Game instance to call the check on.  */
  Game& game;

  /** The interval for checks.  */
  const std::chrono::milliseconds intv;

  /** Mutex for this instance.  */
  std::mutex mut;

  /** Condition variable to wait on / signal a stop request.  */
  std::condition_variable cv;

  /** The actual thread running.  */
  std::unique_ptr<std::thread> runner;

  /** Set to true if the thread should stop.  */
  bool shouldStop;

  /**
   * Runs the thread's main loop.
   */
  void
  Run ()
  {
    std::unique_lock<std::mutex> lock(mut);
    while (!shouldStop)
      {
        cv.wait_for (lock, intv, [this] () { return shouldStop; });
        if (shouldStop)
          break;

        game.ProbeAndFixConnection ();
      }
  }

public:

  explicit ConnectionCheckerThread (Game& g)
    : game(g), intv(FLAGS_xaya_connection_check_ms), shouldStop(false)
  {
    runner = std::make_unique<std::thread> ([this] () { Run (); });
  }

  ~ConnectionCheckerThread ()
  {
    {
      std::lock_guard<std::mutex> lock(mut);
      shouldStop = true;
      cv.notify_all ();
    }

    runner->join ();
    runner.reset ();
  }

};

/* ************************************************************************** */

Game::Game (const std::string& id)
  : gameId(id), state(State::DISCONNECTED),
    trackingToken(CryptoRand ().Get<uint256> ().ToHex ()),
    genesisHeight(-1)
{
  transactionManager.SetCoprocessor (coproc);
  targetBlock.SetNull ();
  genesisHash.SetNull ();
  zmq.AddListener (gameId, this);
}

Game::~Game ()
{
  if (!started)
    return;

  /* Make sure that all background threads have been joined before any of
     our members (in particular the coprocessor batch and the transaction
     manager) are destructed.  This also makes custom lifecycles safe that
     use Start() directly and do not call Stop() explicitly.  */
  try
    {
      Stop ();
    }
  catch (const std::exception& exc)
    {
      LOG (ERROR) << "Failed to stop game during destruction: " << exc.what ();
    }
  catch (...)
    {
      LOG (ERROR) << "Unknown exception while stopping game during destruction";
    }
}

void
Game::SetVersionString (const std::string& version)
{
  versionString = version;
  LOG_IF (INFO, !version.empty ()) << "Version: " << versionString;
}

std::string
Game::StateToString (const State s)
{
  switch (s)
    {
    case State::UNKNOWN:
      return "unknown";
    case State::PREGENESIS:
      return "pregenesis";
    case State::OUT_OF_SYNC:
      return "out-of-sync";
    case State::CATCHING_UP:
      return "catching-up";
    case State::AT_TARGET:
      return "at-target";
    case State::UP_TO_DATE:
      return "up-to-date";
    case State::DISCONNECTED:
      return "disconnected";
    }

  std::ostringstream out;
  out << "invalid-" << static_cast<int> (s);
  return out.str ();
}

bool
Game::UpdateStateForAttach (const uint256& parent, const uint256& hash,
                            const Json::Value& blockData)
{
  uint256 currentHash;
  CHECK (storage->GetCurrentBlockHash (currentHash));
  if (currentHash != parent)
    {
      LOG (WARNING)
          << "Game state hash " << currentHash.ToHex ()
          << " does not match attached block's parent " << parent.ToHex ();
      return false;
    }

  const GameStateData oldState = storage->GetCurrentGameState ();

  CHECK (blockData.isObject ());
  const auto& blockHeader = blockData["block"];
  CHECK (blockHeader.isObject ());
  const unsigned height = blockHeader["height"].asUInt ();

  {
    internal::ActiveTransaction tx(transactionManager);

    CoprocessorBatch::Block coprocBlk(coproc, blockHeader,
                                      Coprocessor::Op::FORWARD);
    coprocBlk.Start ();

    UndoData undo;
    PerformanceTimer timer;
    const GameStateData newState
        = rules->ProcessForward (oldState, blockData, undo, &coprocBlk);
    timer.Stop ();
    LOG (INFO)
        << "Processing block " << height << " forward took " << timer;

    storage->AddUndoData (hash, height, undo);
    storage->SetCurrentGameStateWithHeight (hash, height, newState);

    coprocBlk.Finish ();
    tx.Commit ();
    rules->GameStateUpdated (newState, blockHeader);
  }

  LOG (INFO)
      << "Current game state is at height " << height
      << " (block " << hash.ToHex () << ")";
  NotifyStateChange ();

  return true;
}

bool
Game::UpdateStateForDetach (const uint256& parent, const uint256& hash,
                            const Json::Value& blockData)
{
  uint256 currentHash;
  CHECK (storage->GetCurrentBlockHash (currentHash));
  if (currentHash != hash)
    {
      LOG (WARNING)
          << "Game state hash " << currentHash.ToHex ()
          << " does not match detached block's hash " << hash.ToHex ();
      return false;
    }

  UndoData undo;
  if (!storage->GetUndoData (hash, undo))
    {
      LOG (ERROR)
          << "Failed to retrieve undo data for block " << hash.ToHex ()
          << ".  Need to resync from scratch.";
      transactionManager.TryAbortTransaction ();
      CHECK (!FLAGS_xaya_crash_without_undo)
          << "Block " << hash.ToHex ()
          << " is being detached without undo data";
      storage->Clear ();
      coproc.Clear ();

      /* The storage history is gone, so the pruning queue must not keep
         referring to any of the blocks it contained.  */
      if (pruningQueue != nullptr)
        pruningQueue->Reset ();

      return false;
    }

  const GameStateData newState = storage->GetCurrentGameState ();

  {
    internal::ActiveTransaction tx(transactionManager);

    CHECK (blockData.isObject ());
    const auto& blockHeader = blockData["block"];
    CHECK (blockHeader.isObject ());
    const unsigned height = blockHeader["height"].asUInt ();
    CHECK_GT (height, 0);

    /* Note that here (unlike GameStateUpdated below), we want to pass the block
       that is being undone, not the new best block (its parent).  */
    CoprocessorBatch::Block coprocBlk(coproc, blockHeader,
                                      Coprocessor::Op::BACKWARD);
    coprocBlk.Start ();

    PerformanceTimer timer;
    const GameStateData oldState
        = rules->ProcessBackwards (newState, blockData, undo, &coprocBlk);
    timer.Stop ();
    LOG (INFO)
        << "Undoing block " << height << " took " << timer;

    storage->SetCurrentGameStateWithHeight (parent, height - 1, oldState);
    storage->ReleaseUndoData (hash);

    /* The new state's block data is not directly known, but we can conclude
       some information about it.  */
    Json::Value stateBlockHeader(Json::objectValue);
    stateBlockHeader["height"] = static_cast<Json::Int64> (height - 1);
    stateBlockHeader["hash"] = parent.ToHex ();

    coprocBlk.Finish ();
    tx.Commit ();
    rules->GameStateUpdated (oldState, stateBlockHeader);
  }

  LOG (INFO)
      << "Detached " << hash.ToHex () << ", restored state for block "
      << parent.ToHex ();
  NotifyStateChange ();

  return true;
}

bool
Game::IsReqtokenRelevant (const Json::Value& data) const
{
  std::string msgReqToken;
  if (data.isMember ("reqtoken"))
    msgReqToken = data["reqtoken"].asString ();

  if (state == State::CATCHING_UP)
    return msgReqToken == reqToken;

  return msgReqToken.empty ();
}

void
Game::BlockAttach (const std::string& id, const Json::Value& data,
                   const bool seqMismatch)
{
  CHECK_EQ (id, gameId);
  VLOG (2) << "Attached:\n" << data;

  uint256 parent;
  CHECK (parent.FromHex (data["block"]["parent"].asString ()));
  uint256 hash;
  CHECK (hash.FromHex (data["block"]["hash"].asString ()));
  VLOG (1) << "Attaching block " << hash.ToHex ();

  std::lock_guard<std::mutex> lock(mut);

  /* If we are at the desired sync target, do nothing.  */
  if (state == State::AT_TARGET)
    {
      VLOG (1) << "Ignoring attach, we are at sync target";
      return;
    }

  /* If we missed notifications, always reinitialise the state to make sure
     that all is again consistent.  */
  if (seqMismatch)
    {
      LOG (WARNING) << "Missed ZMQ notifications, reinitialising state";
      ReinitialiseState ();
      if (pruningQueue != nullptr)
        pruningQueue->Reset ();
      NotifyInstanceStateChanged ();
      return;
    }

  /* Ignore notifications that are not relevant at the moment.  */
  if (!IsReqtokenRelevant (data))
    {
      VLOG (1) << "Ignoring irrelevant attach notification";
      return;
    }

  const unsigned height = data["block"]["height"].asUInt ();

  bool needReinit = false;
  bool attached = false;
  try
    {
      /* Handle the notification depending on the current state.  */
      switch (state)
        {
        case State::PREGENESIS:
          CHECK_GE (genesisHeight, 0);
          /* Check if we have reached the game's genesis height.  If we have,
             reinitialise which will store the initial game state.  */
          if (height >= static_cast<unsigned> (genesisHeight))
            needReinit = true;
          break;

        case State::CATCHING_UP:
          if (UpdateStateForAttach (parent, hash, data))
            attached = true;
          else
            needReinit = true;

          /* If we are now at the last catching-up's target block hash,
             reinitialise the state as well.  This will check the current best
             tip and set the state to UP_TO_DATE or request more updates.  */
          if (hash == catchingUpTarget)
            needReinit = true;

          break;

        case State::UP_TO_DATE:
          if (UpdateStateForAttach (parent, hash, data))
            attached = true;
          else
            needReinit = true;
          break;

        case State::UNKNOWN:
        case State::DISCONNECTED:
        case State::OUT_OF_SYNC:
        default:
          LOG (FATAL) << "Unexpected state: " << StateToString (state);
          break;
        }

      /* Attach the block in the pruning queue, but only if the attach was
         accepted, so that the queue reflects the accepted storage history.
         This is done after updating the state so that a potential pruning
         with nBlocks=0 can take place.  */
      if (attached && pruningQueue != nullptr)
        pruningQueue->AttachBlock (hash, height);
    }
  catch (const StorageInterface::RetryWithNewTransaction& exc)
    {
      LOG (WARNING) << "Storage update failed, retrying: " << exc.what ();

      /* The pending transaction batch has been rolled back, so any queue
         entries for the batched blocks need to be reconciled.  */
      if (pruningQueue != nullptr)
        pruningQueue->Reset ();

      needReinit = true;
    }
  catch (...)
    {
      /* Any other exception may also have rolled back the pending batch, so
         reconcile the pruning queue before rethrowing.  */
      if (pruningQueue != nullptr)
        pruningQueue->Reset ();
      throw;
    }

  /* If UpdateStateForAttach failed to attach the block, then hash might
     not actually correspond to the current game state.  But in that case,
     needReinit is true, and then ReinitialiseState() below will ensure that
     we fix everything "from scratch", no matter what we do now.  Likewise,
     reaching the target block is handled through ReinitialiseState, so that
     any pending batch is flushed before we report AT_TARGET.  */
  if (hash == targetBlock)
    needReinit = true;

  if (needReinit)
    ReinitialiseState ();

  LOG_IF (INFO, state == State::AT_TARGET)
      << "Reached target block " << targetBlock.ToHex ()
      << ", pausing sync for now";

  /* If the attach was not accepted, the pending state may be based on a
     different confirmed block context.  Discard it rather than forwarding
     the rejected change.  */
  if (!attached && pending != nullptr)
    {
      PendingStateChangeNotifier notifier(*this);
      pending->Invalidate ();
    }

  /* Only forward accepted block changes to the pending processor.  */
  if (attached && state == State::UP_TO_DATE && pending != nullptr)
    {
      /* The notifier fires on scope exit, so the cache is invalidated and
         waiters are woken even if the processor callback throws.  */
      PendingStateChangeNotifier notifier(*this);
      pending->ProcessAttachedBlock (storage->GetCurrentGameState (), data);
    }

  NotifyInstanceStateChanged ();
}

void
Game::BlockDetach (const std::string& id, const Json::Value& data,
                   const bool seqMismatch)
{
  CHECK_EQ (id, gameId);
  VLOG (2) << "Detached:\n" << data;

  uint256 parent;
  CHECK (parent.FromHex (data["block"]["parent"].asString ()));
  uint256 hash;
  CHECK (hash.FromHex (data["block"]["hash"].asString ()));
  VLOG (1) << "Detaching block " << hash.ToHex ();

  std::lock_guard<std::mutex> lock(mut);

  /* If we are at the desired sync target, do nothing.  */
  if (state == State::AT_TARGET)
    {
      VLOG (1) << "Ignoring detach, we are at sync target";
      return;
    }

  /* If we missed notifications, always reinitialise the state to make sure
     that all is again consistent.  */
  if (seqMismatch)
    {
      LOG (WARNING) << "Missed ZMQ notifications, reinitialising state";
      ReinitialiseState ();
      if (pruningQueue != nullptr)
        pruningQueue->Reset ();
      NotifyInstanceStateChanged ();
      return;
    }

  /* Ignore notifications that are not relevant at the moment.  */
  if (!IsReqtokenRelevant (data))
    {
      VLOG (1) << "Ignoring irrelevant detach notification";
      return;
    }

  bool needReinit = false;
  bool detached = false;
  try
    {
      /* Handle the notification depending on the current state.  */
      switch (state)
        {
        case State::PREGENESIS:
          /* Detaches are irrelevant (and unlikely).  */
          break;

        case State::CATCHING_UP:
          if (UpdateStateForDetach (parent, hash, data))
            detached = true;
          else
            needReinit = true;

          /* We may reach a catching-up target also when detaching blocks.  This
             happens, for instance, when a block was declared invalid and a
             couple of blocks was just detached.  If a ZMQ message is missed
             at the same time (*or if this was the very first detach
             notification*!), then the client is catching-up while only
             detaching.  */
          if (parent == catchingUpTarget)
            needReinit = true;

          break;

        case State::UP_TO_DATE:
          if (UpdateStateForDetach (parent, hash, data))
            detached = true;
          else
            needReinit = true;
          break;

        case State::UNKNOWN:
        case State::DISCONNECTED:
        case State::OUT_OF_SYNC:
        default:
          LOG (FATAL) << "Unexpected state: " << StateToString (state);
          break;
        }

      /* Detach the block in the pruning queue as well, but only if the detach
         was accepted, so that the queue reflects the accepted storage history.  */
      if (detached && pruningQueue != nullptr)
        {
          const auto popped = pruningQueue->DetachBlock ();
          CHECK (!popped || *popped == hash)
              << "Pruning queue detached " << popped->ToHex ()
              << " instead of expected " << hash.ToHex ();
        }
    }
  catch (const StorageInterface::RetryWithNewTransaction& exc)
    {
      LOG (WARNING) << "Storage update failed, retrying: " << exc.what ();

      /* The pending transaction batch has been rolled back, so any queue
         entries for the batched blocks need to be reconciled.  */
      if (pruningQueue != nullptr)
        pruningQueue->Reset ();

      needReinit = true;
    }
  catch (...)
    {
      /* Any other exception may also have rolled back the pending batch, so
         reconcile the pruning queue before rethrowing.  */
      if (pruningQueue != nullptr)
        pruningQueue->Reset ();
      throw;
    }

  /* If UpdateStateForDetach failed to attach the block, then parent might
     not actually correspond to the current game state.  But in that case,
     needReinit is true, and then ReinitialiseState() below will ensure that
     we fix everything "from scratch", no matter what we do now.  Likewise,
     reaching the target block is handled through ReinitialiseState, so that
     any pending batch is flushed before we report AT_TARGET.  */
  if (parent == targetBlock)
    needReinit = true;

  if (needReinit)
    ReinitialiseState ();

  LOG_IF (INFO, state == State::AT_TARGET)
      << "Reached target block " << targetBlock.ToHex ()
      << ", pausing sync for now";

  /* If the detach was not accepted, the pending state may be based on a
     different confirmed block context.  Discard it rather than forwarding
     the rejected change.  */
  if (!detached && pending != nullptr)
    {
      PendingStateChangeNotifier notifier(*this);
      pending->Invalidate ();
    }

  /* Only forward accepted detach changes to the pending processor.  */
  if (detached && state == State::UP_TO_DATE && pending != nullptr)
    {
      /* The height passed to the PendingMoveProcessor should be the "confirmed"
         height for processing moves, which means that it is one less than the
         currently detached height.  */
      const unsigned height = data["block"]["height"].asUInt ();
      CHECK_GT (height, 0);

      /* The notifier fires on scope exit, so the cache is invalidated and
         waiters are woken even if the processor callback throws.  */
      PendingStateChangeNotifier notifier(*this);
      pending->ProcessDetachedBlock (storage->GetCurrentGameState (), data);
    }

  NotifyInstanceStateChanged ();
}

void
Game::PendingMove (const std::string& id, const Json::Value& data)
{
  CHECK_EQ (id, gameId);

  std::lock_guard<std::mutex> lock(mut);
  if (state == State::UP_TO_DATE)
    {
      uint256 hash;
      CHECK (storage->GetCurrentBlockHash (hash));

      CHECK (pending != nullptr);

      /* The notifier fires on scope exit, so the cache is invalidated and
         waiters are woken even if the processor callback throws.  */
      PendingStateChangeNotifier notifier(*this);
      pending->ProcessTx (storage->GetCurrentGameState (), data);
    }
  else
    {
      VLOG (1) << "Ignoring pending move while not up-to-date";
      VLOG (2) << "Full data: " << data;
    }
}

void
Game::HasStopped ()
{
  std::lock_guard<std::mutex> lock(mut);
  state = State::DISCONNECTED;
  LOG (INFO) << "ZMQ subscriber has stopped listening";
  NotifyInstanceStateChanged ();
}

void
Game::ConnectRpcClient (const XayaRpcProvider& rpc)
{
  std::lock_guard<std::mutex> lock(mut);
  CHECK (chain == Chain::UNKNOWN) << "RPC client is already connected";

  rpcProvider = &rpc;

  const Json::Value info = (**rpcProvider).getblockchaininfo ();
  const std::string chainStr = info["chain"].asString ();
  chain = ChainFromString (chainStr);
  CHECK (chain != Chain::UNKNOWN)
      << "Unexpected chain type returned by Xaya Core: " << chainStr;

  LOG (INFO) << "Connected to RPC daemon with chain " << ChainToString (chain);
  if (rules != nullptr)
    rules->InitialiseGameContext (chain, gameId, rpcProvider);
  if (pending != nullptr)
    pending->InitialiseGameContext (chain, gameId, rpcProvider);
}

unsigned
Game::GetXayaVersion () const
{
  std::lock_guard<std::mutex> lock(mut);
  CHECK (rpcProvider != nullptr && *rpcProvider);

  const auto info = (**rpcProvider).getnetworkinfo ();
  CHECK (info.isObject ());
  const auto& version = info["version"];
  CHECK (version.isUInt ());

  return version.asUInt ();
}

Chain
Game::GetChain () const
{
  std::lock_guard<std::mutex> lock(mut);
  CHECK (chain != Chain::UNKNOWN);
  return chain;
}

namespace
{

/**
 * Hash-to-height translation function that calls Xaya Core by RPC.
 */
unsigned
GetHeightForBlockHash (XayaRpcClient& rpc, const uint256& hash)
{
  const Json::Value data = rpc.getblockheader (hash.ToHex ());
  CHECK (data.isMember ("height"));
  const int height = data["height"].asInt ();
  CHECK_GE (height, 0);
  return height;
}

} // anonymous namespace

void
Game::SetStorage (StorageInterface& s)
{
  std::lock_guard<std::mutex> lock(mut);
  CHECK (!mainLoop.IsRunning ());
  CHECK (pruningQueue == nullptr);

  storage = std::make_unique<internal::StorageWithCachedHeight> (s,
      [this] (const uint256& hash) {
        CHECK (rpcProvider != nullptr && *rpcProvider);
        return GetHeightForBlockHash (**rpcProvider, hash);
      });

  LOG (INFO) << "Storage has been added to Game, initialising it now";
  storage->Initialise ();

  if (chain == Chain::REGTEST)
    {
      LOG (INFO) << "Enabling height-cache cross-checks for regtest mode";
      storage->EnableCrossChecks ();
    }

  transactionManager.SetStorage (*storage);
}

void
Game::SetGameLogic (GameLogic& gl)
{
  std::lock_guard<std::mutex> lock(mut);
  CHECK (!mainLoop.IsRunning ());
  rules = &gl;
  if (chain != Chain::UNKNOWN)
    rules->InitialiseGameContext (chain, gameId, rpcProvider);
}

void
Game::SetPendingMoveProcessor (PendingMoveProcessor& p)
{
  std::lock_guard<std::mutex> lock(mut);
  CHECK (!mainLoop.IsRunning ());
  pending = &p;
  cachedPendingJson.reset ();

  if (chain != Chain::UNKNOWN)
    pending->InitialiseGameContext (chain, gameId, rpcProvider);

  UpdatePendingEndpoint ();
}

void
Game::UpdatePendingEndpoint ()
{
  if (pending == nullptr)
    zmq.SetEndpointForPending ("");
  else
    zmq.SetEndpointForPending (pendingZmqEndpoint);
}

void
Game::EnablePruning (const unsigned nBlocks)
{
  LOG (INFO) << "Enabling pruning with " << nBlocks << " blocks to keep";

  std::lock_guard<std::mutex> lock(mut);
  CHECK (storage != nullptr);

  if (pruningQueue == nullptr)
    pruningQueue = std::make_unique<internal::PruningQueue> (*storage,
                                                             transactionManager,
                                                             nBlocks);
  else
    pruningQueue->SetDesiredSize (nBlocks);
}

void
Game::SetTargetBlock (const uint256& blk)
{
  LOG (INFO) << "Setting desired target block to " << blk.ToHex ();

  std::lock_guard<std::mutex> lock(mut);
  targetBlock = blk;

  if (state != State::DISCONNECTED)
    try
      {
        ReinitialiseState ();
        NotifyInstanceStateChanged ();
      }
    catch (const std::exception& exc)
      {
        LOG (ERROR)
            << "Failed to reinitialise after setting target block: "
            << exc.what ();
      }
    catch (...)
      {
        LOG (ERROR)
            << "Unknown exception while reinitialising after setting target"
               " block";
      }
}

void
Game::AddCoprocessor (const std::string& name, Coprocessor& p)
{
  coproc.Add (name, p);
}

bool
Game::DetectZmqEndpoint ()
{
  Json::Value notifications;

  {
    std::lock_guard<std::mutex> lock(mut);
    CHECK (rpcProvider != nullptr && *rpcProvider)
        << "RPC client is not yet set up";
    notifications = (**rpcProvider).getzmqnotifications ();
  }
  VLOG (1) << "Configured ZMQ notifications:\n" << notifications;

  bool foundBlocks = false;
  std::string detectedPending;
  for (const auto& val : notifications)
    {
      const auto& typeVal = val["type"];
      if (!typeVal.isString ())
        continue;

      const auto& addrVal = val["address"];
      CHECK (addrVal.isString ());
      const std::string address = addrVal.asString ();
      CHECK (!address.empty ());

      const std::string type = typeVal.asString ();
      if (type == "pubgameblocks")
        {
          LOG (INFO) << "Detected ZMQ blocks endpoint: " << address;
          zmq.SetEndpoint (address);
          foundBlocks = true;
          continue;
        }
      if (type == "pubgamepending")
        {
          LOG (INFO) << "Detected ZMQ pending endpoint: " << address;
          detectedPending = address;
          continue;
        }
    }

  {
    std::lock_guard<std::mutex> lock(mut);
    pendingZmqEndpoint = detectedPending;
    UpdatePendingEndpoint ();
  }

  if (foundBlocks)
    return true;

  LOG (WARNING) << "No -zmqpubgameblocks notifier seems to be set up";
  return false;
}

Json::Value
Game::UnlockedGetInstanceStateJson (uint256& hash, unsigned& height) const
{
  Json::Value res(Json::objectValue);
  res["gameid"] = gameId;
  res["chain"] = ChainToString (chain);
  res["state"] = StateToString (state);

  if (!versionString.empty ())
    res["version"] = versionString;

  /* Getting the height for the hash value might throw, if we revert
     back to Xaya RPC and that is down.  In that case return a partial
     state without the height; callers must handle the missing field.  */
  hash.SetNull ();
  try
    {
      if (!storage->GetCurrentBlockHashWithHeight (hash, height))
        return res;
    }
  catch (const std::exception& exc)
    {
      LOG (WARNING) << "Failed to get block height: " << exc.what ();

      CHECK (!hash.IsNull ())
          << "Height lookup failed without a current block hash";
      res["blockhash"] = hash.ToHex ();

      return res;
    }

  CHECK (!hash.IsNull ());
  res["blockhash"] = hash.ToHex ();
  res["height"] = height;

  if (rules != nullptr)
    {
      const auto gameState = storage->GetCurrentGameState ();
      const Json::Value custom
          = rules->GetCustomInstanceStateJson (hash, height, gameState);
      if (!custom.isNull ())
        res["custom"] = custom;
    }

  return res;
}

void
Game::NotifyInstanceStateChanged () const
{
  uint256 hash;
  unsigned height;
  const auto state = UnlockedGetInstanceStateJson (hash, height);
  /* InstanceStateChanged must be called first, before updating the cache.
     This is because InstanceStateChanged (e.g. in SQLiteGame) is where the
     read-only database snapshot gets updated to reflect the new block.  If we
     updated cachedNullState first, a concurrent GetNullJsonState caller could
     observe the new block hash in the cache and immediately call a state RPC,
     which would still read the old snapshot and return inconsistent data.  */
  rules->InstanceStateChanged (state);
  {
    std::lock_guard<std::mutex> lock(mutNullState);

    /* Do not cache a state that has a block hash but no height.  Otherwise
       getnullstate would keep returning the incomplete entry even after a
       later GetCurrentJsonState call recovers the height.  */
    if (state.isMember ("blockhash") && !state.isMember ("height"))
      {
        VLOG (1) << "Clearing cached instance 'null' state due to missing"
                    " height";
        cachedNullState = Json::Value ();
        return;
      }

    VLOG (1) << "Updating cached instance 'null' state:\n" << state;
    cachedNullState = state;
  }
}

Json::Value
Game::GetCustomStateData (
    const std::string& jsonField,
    const ExtractJsonFromStateWithLock& cb) const
{
  std::unique_lock<std::mutex> lock(mut);

  uint256 hash;
  unsigned height;
  auto res = UnlockedGetInstanceStateJson (hash, height);

  if (hash.IsNull () || !res.isMember ("height"))
    return res;

  const GameStateData gameState = storage->GetCurrentGameState ();
  res[jsonField] = cb (gameState, hash, height, std::move (lock));

  return res;
}

Json::Value
Game::GetCustomStateData (
    const std::string& jsonField,
    const ExtractJsonFromStateWithBlock& cb) const
{
  return GetCustomStateData (jsonField,
    [&cb] (const GameStateData& state, const uint256& hash,
           const unsigned height,
           std::unique_lock<std::mutex> lock)
    {
      lock.unlock ();
      return cb (state, hash, height);
    });
}

Json::Value
Game::GetCustomStateData (
    const std::string& jsonField,
    const ExtractJsonFromState& cb) const
{
  return GetCustomStateData (jsonField,
    [&cb] (const GameStateData& state, const uint256& hash,
           const unsigned height)
    {
      return cb (state);
    });
}

Json::Value
Game::GetCurrentJsonState () const
{
  return GetCustomStateData ("gamestate",
      [this] (const GameStateData& state,
              const uint256& hash, const unsigned height,
              std::unique_lock<std::mutex> lock)
        {
          /* We keep the lock for the callback here, since e.g. SQLiteGame
             requires the state to be locked during GameStateToJson.  This
             method is not meant for performance critical tasks anyway, in
             which case specific data should be extracted using
             GetCustomStateData instead.  */
          return rules->GameStateToJson (state);
        });
}

Json::Value
Game::GetNullJsonState () const
{
  {
    std::lock_guard<std::mutex> lock(mutNullState);
    if (!cachedNullState.isNull ())
      return cachedNullState;
  }

  /* Fall back to the full locked path if the cache is not yet populated
     (i.e. before the first call to NotifyInstanceStateChanged).  */
  Json::Value res = GetCustomStateData ("data",
      [] (const GameStateData& state)
        {
          return Json::Value ();
        });
  res.removeMember ("data");
  return res;
}

Json::Value
Game::GetPendingJsonState () const
{
  std::unique_lock<std::mutex> lock(mut);
  return UnlockedPendingJsonState ();
}

Json::Value
Game::UnlockedPendingJsonState () const
{
  if (!zmq.IsPendingEnabled ())
    throw jsonrpc::JsonRpcException (jsonrpc::Errors::ERROR_RPC_INTERNAL_ERROR,
                                     "pending moves are not tracked");
  CHECK (pending != nullptr);

  Json::Value res(Json::objectValue);
  res["version"] = pendingStateVersion;
  res["gameid"] = gameId;
  res["chain"] = ChainToString (chain);
  res["state"] = StateToString (state);

  uint256 hash;
  hash.SetNull ();
  unsigned height;
  try
    {
      if (storage->GetCurrentBlockHashWithHeight (hash, height))
        {
          res["blockhash"] = hash.ToHex ();
          res["height"] = height;
        }
    }
  catch (const std::exception& exc)
    {
      LOG (WARNING)
          << "Failed to get block height for pending state: " << exc.what ();

      CHECK (!hash.IsNull ())
          << "Height lookup failed without a current block hash";
      res["blockhash"] = hash.ToHex ();
    }

  if (!cachedPendingJson)
    cachedPendingJson = pending->ToJson ();
  res["pending"] = *cachedPendingJson;

  return res;
}

bool
Game::IsHealthy () const
{
  return state == State::UP_TO_DATE;
}

void
Game::NotifyStateChange () const
{
  /* Callers are expected to already hold the mut lock here (as that is the
     typical case when they make changes to the state anyway).  */
  VLOG (1) << "Notifying waiting threads about state change...";
  cvStateChanged.notify_all ();
}

void
Game::NotifyPendingStateChange ()
{
  /* Callers are expected to already hold the mut lock here (as that is the
     typical case when they make changes to the state anyway).  */
  CHECK_GT (pendingStateVersion, WAITFORCHANGE_ALWAYS_BLOCK);
  cachedPendingJson.reset ();
  ++pendingStateVersion;
  VLOG (1)
      << "Notifying waiting threads about change of pending state,"
      << " new version: " << pendingStateVersion;
  cvPendingStateChanged.notify_all ();
}

void
Game::WaitForChange (const uint256& oldBlock, uint256& newBlock) const
{
  std::unique_lock<std::mutex> lock(mut);

  if (!oldBlock.IsNull () && storage->GetCurrentBlockHash (newBlock)
          && newBlock != oldBlock)
    {
      VLOG (1)
          << "Current block is different from old block,"
             " immediate return from WaitForChange";
      return;
    }

  if (zmq.IsRunning ())
    {
      VLOG (1) << "Waiting for state change on condition variable...";
      cvStateChanged.wait_for (lock,
          std::chrono::milliseconds (FLAGS_xaya_waitforchange_timeout_ms));
      VLOG (1) << "Potential state change detected in WaitForChange";
    }
  else
    LOG (WARNING)
        << "WaitForChange called with no active ZMQ listener,"
           " returning immediately";

  if (!storage->GetCurrentBlockHash (newBlock))
    newBlock.SetNull ();
}

Json::Value
Game::WaitForPendingChange (const int oldVersion) const
{
  std::unique_lock<std::mutex> lock(mut);

  if (oldVersion != WAITFORCHANGE_ALWAYS_BLOCK
        && oldVersion != pendingStateVersion)
    {
      VLOG (1)
          << "Known version differs from current one,"
             " returning immediately from WaitForPendingState";
      return UnlockedPendingJsonState ();
    }

  if (zmq.IsRunning () && zmq.IsPendingEnabled ())
    {
      VLOG (1) << "Waiting for pending state change on condition variable...";
      cvPendingStateChanged.wait_for (lock,
          std::chrono::milliseconds (FLAGS_xaya_waitforchange_timeout_ms));
      VLOG (1) << "Potential state change detected in WaitForPendingChange";
    }
  else
    LOG (WARNING)
        << "WaitForPendingChange called with no ZMQ listener on pending moves,"
           " returning immediately";

  return UnlockedPendingJsonState ();
}

namespace
{

/**
 * Checks whether the given RPC error indicates that token-based tracking is
 * not supported by the daemon.  The HTTP connector turns non-2xx responses
 * (which Xaya Core sends for unknown methods) into an INTERNAL_ERROR with the
 * raw response body as message.  Thus we have to inspect both the exception
 * code and any wrapped JSON-RPC error.
 */
bool
IsUnsupportedTokenTracking (const jsonrpc::JsonRpcException& exc)
{
  const int code = exc.GetCode ();
  if (code == jsonrpc::Errors::ERROR_RPC_METHOD_NOT_FOUND
        || code == jsonrpc::Errors::ERROR_RPC_INVALID_PARAMS)
    return true;

  if (code != jsonrpc::Errors::ERROR_RPC_INTERNAL_ERROR)
    return false;

  const std::string& message = exc.GetMessage ();
  const auto start = message.find ('{');
  if (start == std::string::npos)
    return false;

  Json::Value body;
  std::string errors;
  const std::unique_ptr<Json::CharReader> reader
      = std::unique_ptr<Json::CharReader> (
            Json::CharReaderBuilder ().newCharReader ());
  if (!reader->parse (message.data () + start,
                      message.data () + message.size (),
                      &body, &errors))
    return false;

  if (!body.isObject () || !body.isMember ("error")
        || !body["error"].isObject ())
    return false;

  const Json::Value& error = body["error"];
  if (!error.isMember ("code") || !error["code"].isInt ())
    return false;

  const int innerCode = error["code"].asInt ();
  return innerCode == jsonrpc::Errors::ERROR_RPC_METHOD_NOT_FOUND
          || innerCode == jsonrpc::Errors::ERROR_RPC_INVALID_PARAMS;
}

} // anonymous namespace

void
Game::TrackGame ()
{
  std::lock_guard<std::mutex> lock(mut);
  CHECK (rpcProvider != nullptr && *rpcProvider)
      << "RPC client is not yet set up";

  if (trackingMode == TrackingMode::UNKNOWN)
    try
      {
        (**rpcProvider).trackedgameswithtoken ("add", gameId, trackingToken);
        trackingMode = TrackingMode::TOKEN;
        gameTracked = true;
        LOG (INFO) << "Added " << gameId << " to tracked games with token";
        return;
      }
    catch (const jsonrpc::JsonRpcException& exc)
      {
        if (!IsUnsupportedTokenTracking (exc))
          throw;

        LOG (INFO)
            << "Token-based tracking is not supported, using legacy tracking";
        trackingMode = TrackingMode::LEGACY;
      }

  if (trackingMode == TrackingMode::TOKEN)
    {
      (**rpcProvider).trackedgameswithtoken ("add", gameId, trackingToken);
      LOG (INFO) << "Added " << gameId << " to tracked games with token";
    }
  else
    {
      CHECK (trackingMode == TrackingMode::LEGACY);
      (**rpcProvider).trackedgames ("add", gameId);
      LOG (INFO) << "Added " << gameId << " to tracked games";
    }

  gameTracked = true;
}

void
Game::UntrackGame ()
{
  std::lock_guard<std::mutex> lock(mut);
  CHECK (rpcProvider != nullptr && *rpcProvider)
      << "RPC client is not yet set up";

  if (!gameTracked)
    {
      VLOG (1) << "Game " << gameId << " is not tracked";
      return;
    }

  /* Clear the flag before the RPC call so that it is cleared even if
     the RPC throws.  */
  gameTracked = false;

  if (trackingMode == TrackingMode::TOKEN)
    {
      (**rpcProvider).trackedgameswithtoken ("remove", gameId, trackingToken);
      LOG (INFO) << "Removed " << gameId << " from tracked games with token";
    }
  else
    {
      CHECK (trackingMode == TrackingMode::LEGACY);
      (**rpcProvider).trackedgames ("remove", gameId);
      LOG (INFO) << "Removed " << gameId << " from tracked games";
    }
}

void
Game::ConnectToZmq ()
{
  {
    std::lock_guard<std::mutex> lock(mut);
    if (pending == nullptr)
      LOG (WARNING)
          << "No PendingMoveProcessor has been set, disabling pending moves"
             " in the ZMQ subscriber";
    UpdatePendingEndpoint ();
  }

  TrackGame ();
  zmq.Start ();

  std::lock_guard<std::mutex> lock(mut);
  ReinitialiseState ();
  NotifyInstanceStateChanged ();
}

void
Game::Start ()
{
  started = true;

  try
    {
      ConnectToZmq ();
    }
  catch (const std::exception& exc)
    {
      LOG (ERROR) << "Exception during initial ConnectToZmq: " << exc.what ();
      if (zmq.IsRunning ())
        zmq.RequestStop ();

      std::lock_guard<std::mutex> lock(mut);
      state = State::DISCONNECTED;
      NotifyInstanceStateChanged ();
    }

  if (FLAGS_xaya_connection_check_ms > 0)
    connectionChecker = std::make_unique<ConnectionCheckerThread> (*this);
}

void
Game::Stop ()
{
  connectionChecker.reset ();

  zmq.Stop ();

  if (rpcProvider != nullptr)
    try
      {
        UntrackGame ();
      }
    catch (const std::exception& exc)
      {
        /* If the block source is unavailable (e.g. because it is itself
           already shut down), untracking the game fails.  This should not
           prevent a clean shutdown of the GSP.  */
        LOG (ERROR) << "Failed to untrack game on shutdown: " << exc.what ();
      }

  /* Make sure to wake up all listeners waiting for a state update (as there
     won't be one anymore).  This must hold the mut lock, as the notification
     also updates shared state (the cached pending JSON).  Note that this must
     not be held across UntrackGame() above or zmq.Stop(), both of which
     acquire the lock / join a thread that does.  */
  {
    std::lock_guard<std::mutex> lock(mut);
    state = State::DISCONNECTED;
    NotifyStateChange ();
    NotifyPendingStateChange ();
  }

  const bool wasStarted = started;
  started = false;

  /* Give the RPC server some more time to return still active calls.  Avoid
     delaying destructors of games that never actually started.  */
  if (wasStarted)
    std::this_thread::sleep_for (std::chrono::milliseconds (100));
}

void
Game::Run ()
{
  CHECK (storage != nullptr && rules != nullptr)
      << "Storage and GameLogic must be set before starting the main loop";

  internal::MainLoop::Functor startAction = [this] () { Start (); };
  internal::MainLoop::Functor stopAction = [this] () { Stop (); };

  mainLoop.Run (startAction, stopAction);
}

void
Game::FlushPendingTransactions ()
{
  try
    {
      transactionManager.FlushPending ();
    }
  catch (...)
    {
      /* The pending batch was rolled back on the failure, so any queue
         entries for the batched blocks need to be reconciled.  */
      if (pruningQueue != nullptr)
        pruningQueue->Reset ();
      throw;
    }
}

void
Game::SyncFromCurrentState (const Json::Value& blockchainInfo,
                            const uint256& currentHash)
{
  CHECK (state == State::OUT_OF_SYNC);

  /* If we are at the desired target, flush any pending batch before reporting
     it, so that the target state is actually persisted.  */
  if (currentHash == targetBlock)
    {
      LOG (INFO) << "Game state matches sync target";
      FlushPendingTransactions ();
      state = State::AT_TARGET;
      transactionManager.SetBatchSize (1);
      return;
    }

  if (targetBlock.IsNull ())
    {
      const int daemonHeight = blockchainInfo["blocks"].asInt ();
      if (daemonHeight == -1)
        {
          LOG (WARNING) << "Daemon tip is not available yet";
          throw std::runtime_error ("Daemon tip is not available yet");
        }

      const std::string bestHash = blockchainInfo["bestblockhash"].asString ();
      uint256 daemonBestHash;
      CHECK (daemonBestHash.FromHex (bestHash));
      if (daemonBestHash == currentHash)
        {
          LOG (INFO) << "Game state matches current tip, we are up-to-date";
          FlushPendingTransactions ();
          state = State::UP_TO_DATE;
          transactionManager.SetBatchSize (1);
          return;
        }
    }

  LOG (INFO)
      << "Game state does not match current tip or target,"
         " requesting updates from "
      << currentHash.ToHex ();
  /* At this point, mut is locked.  This means that even if game_sendupdates
     pushes ZMQ notifications before returning from the RPC, the ZMQ thread
     will only be able to get them processed by BlockAttach and BlockDetach
     once game_sendupdates and the code here are done.  This ensures that
     we won't ignore ZMQ messages that we just requested simply because we
     are not yet aware of the associated reqtoken.  */
  Json::Value upd;
  {
    Json::Value params;
    params["fromblock"] = currentHash.ToHex ();
    params["gameid"] = gameId;
    if (!targetBlock.IsNull ())
      params["toblock"] = targetBlock.ToHex ();
    upd = (**rpcProvider).CallMethod ("game_sendupdates", params);
    if (!upd.isObject ())
      throw jsonrpc::JsonRpcException (
          jsonrpc::Errors::ERROR_CLIENT_INVALID_RESPONSE,
          upd.toStyledString ());
  }

  /* If an error is returned, such as when Xaya X is not yet synced to
     our "fromblock", we cannot proceed.  Throw an exception so that
     ReinitialiseState can restore a consistent state and reset the ZMQ
     connection for a later retry.

     In an edge case (load-balanced RPC node or a reorg race condition
     with the "best chain tip" we checked against above), it may also happen
     that there is no real error returned, but the server is not able to
     provide any step towards our target.  In this case, we also fail.  */
  const auto errValue = upd["error"];
  const bool isError = errValue.isBool () && errValue.asBool ();

  uint256 responseTarget;
  const bool responseTargetValid
      = !isError && responseTarget.FromHex (upd["toblock"].asString ());

  if (isError || (responseTargetValid && currentHash == responseTarget))
    {
      LOG (ERROR)
          << "Game blocks update request failed, resetting ZMQ connection...";
      throw std::runtime_error ("Game blocks update request failed");
    }

  LOG (INFO)
      << "Retrieving " << upd["steps"]["detach"].asInt () << " detach and "
      << upd["steps"]["attach"].asInt () << " attach steps with reqtoken = "
      << upd["reqtoken"].asString ()
      << ", leading to block " << upd["toblock"].asString ();

  state = State::CATCHING_UP;
  transactionManager.SetBatchSize (transactionBatchSize);

  CHECK (responseTargetValid);
  catchingUpTarget = responseTarget;
  reqToken = upd["reqtoken"].asString ();
}

void
Game::ReinitialiseState ()
{
  const State oldState = state;
  bool storageReset = false;

  try
    {
      state = State::UNKNOWN;
      LOG (INFO) << "Reinitialising game state";

      const Json::Value data = (**rpcProvider).getblockchaininfo ();

      uint256 currentHash;
      if (storage->GetCurrentBlockHash (currentHash))
        {
          LOG (INFO) << "We have a current game state, syncing from there";
          state = State::OUT_OF_SYNC;
          SyncFromCurrentState (data, currentHash);
          return;
        }

      /* We do not have a current state in the storage.  This means that we
         have to reset to the initial state.  */

      if (genesisHeight < 0)
        {
          CHECK_EQ (genesisHeight, -1);

          /* GetInitialState may be expensive, and it may do things like update
             some external game state (setting it to the initial one) as we do
             e.g. with SQLiteGame.  Hence we should avoid calling it often, and
             cache the genesis height once known.  That way, we call the
             function exactly twice, independent of how many blocks /
             reinitialisations we process in the mean time.  */

          std::string genesisHashHex;
          unsigned genesisHeightFromGame;
          rules->GetInitialState (genesisHeightFromGame, genesisHashHex,
                                  nullptr);
          genesisHeight = genesisHeightFromGame;
          LOG (INFO) << "Got genesis height from game: " << genesisHeight;
        }
      CHECK_GE (genesisHeight, 0);

      /* A height of -1 is used by Xaya X to indicate that it does not
         have an indexed tip yet.  Treat this like being before genesis,
         waiting for a usable height.  */
      const int daemonHeight = data["blocks"].asInt ();
      if (daemonHeight == -1)
        {
          LOG (INFO) << "Daemon block height is unavailable, waiting";
          state = State::PREGENESIS;
          return;
        }
      CHECK_GE (daemonHeight, 0);

      /* If the current block height in the daemon is not yet the game's
         genesis height, simply wait for the genesis hash to be attached.  */
      if (daemonHeight < genesisHeight)
        {
          LOG (INFO)
              << "Block height " << daemonHeight
              << " is before the genesis height " << genesisHeight;
          state = State::PREGENESIS;
          return;
        }

      /* Otherwise, we can store the initial state and start to sync from
         there.  Note that we need to clear the storage *before* we call
         GetInitialState again here, because the latter will update the
         external state for the initial game state with SQLiteGame (and
         potentially other storage modules in the future).  */

      storageReset = true;
      transactionManager.TryAbortTransaction ();
      storage->Clear ();
      coproc.Clear ();

      /* The storage history is gone, so the pruning queue must not keep
         referring to any of the blocks it contained.  */
      if (pruningQueue != nullptr)
        pruningQueue->Reset ();

      const std::string blockHashHex
          = (**rpcProvider).getblockhash (genesisHeight);
      uint256 blockHash;
      CHECK (blockHash.FromHex (blockHashHex));

      Json::Value stateBlockHeader(Json::objectValue);
      stateBlockHeader["height"] = static_cast<Json::Int64> (genesisHeight);
      stateBlockHeader["hash"] = blockHash.ToHex ();

      std::string genesisHashHex;
      unsigned genesisHeightDummy;
      GameStateData genesisData;
      try
        {
          /* The coprocessor batch is started before we call GetInitialState,
             which will be able to access coprocessors from the Context.  We
             manage the Coprocessor transaction manually here, since it is
             detached from the storage update later (which uses the
             transactionManager).  */
          CoprocessorBatch::Block coprocBlk(coproc, stateBlockHeader,
                                            Coprocessor::Op::INITIALISATION);
          coproc.BeginTransaction ();
          coprocBlk.Start ();
          genesisData = rules->GetInitialState (genesisHeightDummy,
                                                genesisHashHex, &coprocBlk);
          coprocBlk.Finish ();
          coproc.CommitTransaction ();
        }
      catch (...)
        {
          coproc.AbortTransaction ();
          throw;
        }
      CHECK_EQ (genesisHeight, genesisHeightDummy);

      if (genesisHashHex.empty ())
        {
          LOG (WARNING)
              << "Game did not specify genesis hash, retrieved "
              << blockHash.ToHex ();
          genesisHash = blockHash;
        }
      else
        {
          CHECK (genesisHash.FromHex (genesisHashHex));
          CHECK (blockHash == genesisHash)
            << "The game's genesis block hash and height do not match";
        }

      while (true)
        try
          {
            internal::ActiveTransaction tx(transactionManager);

            storage->SetCurrentGameStateWithHeight (genesisHash, genesisHeight,
                                                    genesisData);

            tx.Commit ();
            rules->GameStateUpdated (genesisData, stateBlockHeader);

            break;
          }
        catch (const StorageInterface::RetryWithNewTransaction& exc)
          {
            LOG (WARNING)
                << "Storage update failed, retrying: " << exc.what ();
          }

      LOG (INFO)
          << "We are at the genesis height, stored initial game state for"
             " block " << genesisHash.ToHex ();
      NotifyStateChange ();

      state = State::OUT_OF_SYNC;
      SyncFromCurrentState (data, genesisHash);
    }
  catch (...)
    {
      state = storageReset ? State::PREGENESIS : oldState;
      if (zmq.IsRunning ())
        zmq.RequestStop ();
      throw;
    }
}

void
Game::ProbeAndFixConnection ()
{
  VLOG (1) << "Probing game connection to Xaya...";

  if (state == State::DISCONNECTED)
    {
      if (zmq.IsRunning ())
        {
          VLOG (1) << "ZMQ subscriber is still stopping, deferring reconnect";
          return;
        }

      LOG (INFO) << "Attempting to re-establish the Xaya connection...";
      try
        {
          CHECK (DetectZmqEndpoint ())
              << "ZMQ endpoints not configured in Xaya";
          ConnectToZmq ();
        }
      catch (const std::exception& exc)
        {
          LOG_FIRST_N (ERROR, 10) << "Exception caught: " << exc.what ();
          if (zmq.IsRunning ())
            zmq.RequestStop ();
          return;
        }
    }

  const auto maxStaleness
      = std::chrono::milliseconds (FLAGS_xaya_zmq_staleness_ms);
  /* If we haven't received an update in this timeframe, we try to
     trigger one (even if no actual blocks have been mined since) by
     requesting a game_sendupdates just for that purpose.  With this being
     half the maximum allowed staleness, we (except for edge cases) ensure
     that we will ping & process the ping before attempting a reconnect
     in case the connection is still working fine.  */
  const auto pingStaleness = maxStaleness / 2;
  const auto staleness = zmq.GetBlockStaleness<std::chrono::milliseconds> ();

  if (staleness < pingStaleness)
    return;

  if (staleness > maxStaleness)
    {
      LOG (ERROR) << "ZMQ connection is stale, disconnecting...";
      zmq.RequestStop ();
      return;
    }

  try
    {
      LOG (WARNING) << "ZMQ connection seems stale, requesting a block";
      /* Request some updates to be sent, so we get out of staleness
         in case the ZMQ connection still works.  We want to request an
         update that is as cheap as possible.  So try to request just the
         last block (or thereabouts).  */
      XayaRpcClient& rpcClient = **rpcProvider;
      const auto data = rpcClient.getblockchaininfo ();
      /* A connector without an indexed tip, or at genesis, cannot supply
         a preceding block.  Let the normal stale timeout reconnect it.  */
      const auto height = data["blocks"].asInt ();
      if (height <= 0)
        return;
      const std::string fromHash
          = rpcClient.getblockhash (height - 1);
      rpcClient.game_sendupdates (fromHash, gameId);
    }
  catch (const std::exception& exc)
    {
      LOG_FIRST_N (ERROR, 10) << "Exception caught: " << exc.what ();
      zmq.RequestStop ();
    }
}

/* ************************************************************************** */

} // namespace xaya
