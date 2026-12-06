// Copyright (C) 2018-2026 The Xaya developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "pruningqueue.hpp"

#include <glog/logging.h>

namespace xaya
{
namespace internal
{

PruningQueue::PruningQueue (StorageInterface& s, TransactionManager& tm,
                            const unsigned n)
  : storage(s), transactionManager(tm), nBlocks(n)
{
  LOG (INFO) << "Created empty pruning queue with desired size " << nBlocks;
}

void
PruningQueue::PruneIfTooLong ()
{
  VLOG (1)
      << "Pruning queue has " << hashes.size ()
      << " entries, the desired size is " << nBlocks;

  if (hashes.size () <= nBlocks)
    return;

  VLOG (1) << "Pruning " << (hashes.size () - nBlocks) << " old blocks";

  /* We use just one transaction for pruning all blocks to avoid excessive
     transaction creation.  If a failure occurs, then the deletion of the
     data from the storage is rolled back (together with any other pending
     batched transactions), while the in-memory queue would wrongly think
     the undo data is gone.  To avoid getting out of sync (which could, for
     example, lead to wrongly pruning freshly restored undo data or a
     mismatch when detaching blocks), the whole queue is reset in that case
     so that it is filled from scratch again.  */
  try
    {
      ActiveTransaction tx(transactionManager);
      while (hashes.size () > nBlocks)
        {
          storage.ReleaseUndoData (hashes.front ());
          hashes.pop_front ();
        }
      tx.Commit ();
    }
  catch (...)
    {
      Reset ();
      throw;
    }
}

void
PruningQueue::SetDesiredSize (const unsigned n)
{
  LOG (INFO)
      << "Changing desired size of pruning queue from " << nBlocks
      << " to " << n;
  nBlocks = n;
  PruneIfTooLong ();
}

void
PruningQueue::Reset ()
{
  LOG (INFO) << "Resetting pruning queue";
  hashes.clear ();
  initialPruningDone = false;
}

void
PruningQueue::AttachBlock (const uint256& hash, const unsigned height)
{
  VLOG (1) << "Attaching block to pruning queue: " << hash.ToHex ();
  hashes.push_back (hash);

  if (!initialPruningDone && hashes.size () >= nBlocks)
    {
      /* Start by computing the height of the *front* (oldest) block in the
         queue.  This is guaranteed to be non-negative, as we had at least
         as many attaches in a row as the size of the queue.  */
      CHECK_GE (height + 1, hashes.size ());
      const unsigned frontHeight = height + 1 - hashes.size ();

      LOG (INFO)
          << "Pruning queue has filled up, removing all old blocks before"
             " the front height " << frontHeight;

      if (frontHeight > 0)
        {
          /* As in PruneIfTooLong, a failure here rolls back the pruning (and
             any other pending batched transactions), so the queue is reset to
             avoid getting out of sync with the storage.  */
          try
            {
              ActiveTransaction tx(transactionManager);
              storage.PruneUndoData (frontHeight - 1);
              tx.Commit ();
            }
          catch (...)
            {
              Reset ();
              throw;
            }
        }
      initialPruningDone = true;
    }

  PruneIfTooLong ();
}

std::optional<uint256>
PruningQueue::DetachBlock ()
{
  if (hashes.empty ())
    {
      /* There are two situations in which this may happen:  First, if the
         queue is empty because the node was just started and a reorg
         happened immediately.  This is just "bad luck" and perfectly fine.
         Second, because a reorg longer than the pruning period happened.
         This is very bad, and will fail later when trying to fetch the
         already-pruned undo data.  */
      LOG (WARNING) << "Trying to detach block from empty pruning queue";
      return std::nullopt;
    }

  const uint256 hash = hashes.back ();
  VLOG (1) << "Detaching block from pruning queue: " << hash.ToHex ();
  hashes.pop_back ();
  return hash;
}

} // namespace internal
} // namespace xaya
