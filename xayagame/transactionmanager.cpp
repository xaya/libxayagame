// Copyright (C) 2018-2026 The Xaya developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "transactionmanager.hpp"

#include <glog/logging.h>

#include <exception>

namespace xaya
{
namespace internal
{

TransactionManager::~TransactionManager ()
{
  /* The code in Game should be written to make sure that all transactions
     are either committed or aborted using RAII, so that it should never
     happen that a transaction stays "in progress" until the manager instance
     itself is destroyed (together with Game).  */
  CHECK (!inTransaction);

  try
    {
      FlushPending ();
    }
  catch (const std::exception& exc)
    {
      LOG (ERROR)
          << "Failed to flush pending transactions during destruction: "
          << exc.what ();
    }
  catch (...)
    {
      LOG (ERROR)
          << "Failed to flush pending transactions during destruction";
    }
}

void
TransactionManager::Flush ()
{
  CHECK (!inTransaction);
  CHECK (!commitFailed);

  LOG (INFO)
      << "Committing " << batchedCommits
      << " batched transactions to the underlying storage instance";

  if (batchedCommits > 0)
    {
      try
        {
          /* It is impossible to fully sync the commit between both
             the coprocessors and the storage.  The rule we apply instead
             is that if they go out of sync, then the coprocessors should be
             "further along" in terms of blocks committed than the storage,
             if we can manage this.  That is what still works for append-only
             archival storage as coprocessors.  */

          if (coproc != nullptr)
            coproc->CommitTransaction ();
          if (storage != nullptr)
            storage->CommitTransaction ();
        }
      catch (...)
        {
          commitFailed = true;
          throw;
        }
      batchedCommits = 0;
    }
}

void
TransactionManager::FlushPending ()
{
  CHECK (!inTransaction);

  /* A previous explicit flush may have failed before it could clean up.  Make
     sure that the old state is gone before attempting a new flush.  */
  if (commitFailed)
    {
      LOG (WARNING)
          << "Previous flush failed, aborting the pending batch"
             " before retrying";
      TryAbortTransaction ();
    }

  try
    {
      Flush ();
    }
  catch (...)
    {
      const auto failure = std::current_exception ();

      LOG (ERROR)
          << "Flushing pending batched transactions failed, rolling back";
      try
        {
          TryAbortTransaction ();
        }
      catch (const std::exception& exc)
        {
          LOG (ERROR)
              << "Rolling back the pending batch failed: " << exc.what ();
        }
      catch (...)
        {
          LOG (ERROR)
              << "Rolling back the pending batch failed with unknown exception";
        }

      std::rethrow_exception (failure);
    }
}

void
TransactionManager::SetStorage (StorageInterface& s)
{
  FlushPending ();
  storage = &s;
}

void
TransactionManager::SetCoprocessor (CoprocessorBatch& c)
{
  FlushPending ();
  coproc = &c;
}

void
TransactionManager::SetBatchSize (const unsigned sz)
{
  CHECK (sz >= 1);
  batchSize = sz;
  LOG (INFO) << "Set batch size for TransactionManager to " << batchSize;

  if (batchedCommits >= batchSize)
    {
      LOG (INFO)
          << "We have " << batchedCommits
          << " batched transactions, trying to commit the batch now";
      if (inTransaction)
        LOG (INFO) << "There is a pending transaction, not committing";
      else
        FlushPending ();
    }
}

void
TransactionManager::BeginTransaction ()
{
  CHECK (storage != nullptr);
  CHECK (!commitFailed);

  CHECK (!inTransaction);

  VLOG (1) << "Starting new transaction on the TransactionManager";

  if (batchedCommits == 0)
    {
      LOG (INFO) << "No pending commits, starting new underlying transaction";
      storage->BeginTransaction ();
      try
        {
          if (coproc != nullptr)
            coproc->BeginTransaction ();
        }
      catch (...)
        {
          /* If the coprocessors fail to begin their transaction, make sure
             not to leave the storage transaction (nor any coprocessors that
             have already begun) open, so that the whole operation can be
             retried cleanly afterwards.  */
          storage->RollbackTransaction ();
          if (coproc != nullptr)
            coproc->AbortTransaction ();
          throw;
        }
    }

  /* Only mark the transaction as active after the underlying transactions
     have been started successfully.  If one of them throws, the exception
     escapes the ActiveTransaction constructor, so its destructor (which
     would do the rollback) never runs; thus we must not leave the manager
     in an inconsistent state in that case.  */
  inTransaction = true;
}

void
TransactionManager::CommitTransaction ()
{
  CHECK (storage != nullptr);
  CHECK (!commitFailed);

  CHECK (inTransaction);
  inTransaction = false;

  ++batchedCommits;
  VLOG (1)
      << "Committing current transaction on TransactionManager, now we have "
      << batchedCommits << " batched transactions";

  if (batchedCommits >= batchSize)
    Flush ();
}

void
TransactionManager::RollbackTransaction ()
{
  CHECK (storage != nullptr);

  CHECK (inTransaction || commitFailed);
  inTransaction = false;
  commitFailed = false;

  LOG (INFO)
      << "Rolling back current and " << batchedCommits
      << " batched transactions";

  storage->RollbackTransaction ();
  if (coproc != nullptr)
    coproc->AbortTransaction ();
  batchedCommits = 0;
}

void
TransactionManager::TryAbortTransaction ()
{
  CHECK (storage != nullptr);

  if (inTransaction || commitFailed || batchedCommits > 0)
    {
      LOG (INFO) << "Aborting current transaction and batched commits";
      storage->RollbackTransaction ();
      if (coproc != nullptr)
        coproc->AbortTransaction ();
    }

  inTransaction = false;
  commitFailed = false;
  batchedCommits = 0;
}

ActiveTransaction::ActiveTransaction (TransactionManager& m)
  : manager(m)
{
  manager.BeginTransaction ();
}

void
ActiveTransaction::Commit ()
{
  CHECK (!committed);
  manager.CommitTransaction ();
  committed = true;
}

ActiveTransaction::~ActiveTransaction ()
{
  if (!committed)
    manager.RollbackTransaction ();
}

} // namespace internal
} // namespace xaya
