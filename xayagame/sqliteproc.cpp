// Copyright (C) 2022-2026 The Xaya developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "sqliteproc.hpp"

#include "sqliteintro.hpp"

#include <xayautil/hash.hpp>

#include <glog/logging.h>

#include <chrono>

namespace xaya
{

namespace
{

/** Clock used for timing the processors.  */
using PerformanceTimer = std::chrono::steady_clock;

/** Duration type used for the timings.  */
using TimerDuration = std::chrono::milliseconds;
/** Unit (as string) for the timings.  */
constexpr const char* TIMER_DURATION_UNIT = "ms";

} // anonymous namespace

/* ************************************************************************** */

SQLiteProcessor::~SQLiteProcessor ()
{
  /* If we had async processes started, they should have been closed
     already in Finish().  */
  CHECK (runner == nullptr);
}

void
SQLiteProcessor::StoreResult (SQLiteDatabase& db)
{
  SQLiteDatabase::Savepoint sp(db, "xayagame-processor");
  Store (db);
  sp.Commit ();
}

void
SQLiteProcessor::TimedCompute (const Json::Value& blockData,
                               const SQLiteDatabase& db)
{
  const auto start = PerformanceTimer::now ();
  Compute (blockData, db);
  const auto end = PerformanceTimer::now ();

  LOG (INFO)
      << "Processor '" << name << "' on block " << blockData["hash"].asString ()
      << " took "
      << std::chrono::duration_cast<TimerDuration> (end - start).count ()
      << " " << TIMER_DURATION_UNIT;
}

bool
SQLiteProcessor::ShouldRun (const Json::Value& blockData) const
{
  if (blockInterval == 0)
    return false;

  CHECK (blockData.isObject ());
  const auto& heightVal = blockData["height"];
  CHECK (heightVal.isUInt64 ());
  const uint64_t height = heightVal.asUInt64 ();

  return (height % blockInterval) == blockModulo;
}

void
SQLiteProcessor::SetupSchema (SQLiteDatabase& db)
{}

void
SQLiteProcessor::HandleFinishedRunner (SQLiteDatabase& db)
{
  if (runner == nullptr)
    return;

  runner->join ();
  runner.reset ();

  if (state == RunState::Failed)
    {
      auto exception = workerException;
      state = RunState::NotStarted;
      workerException = nullptr;
      std::rethrow_exception (exception);
    }

  state = RunState::NotStarted;
  StoreResult (db);
}

void
SQLiteProcessor::Finish (SQLiteDatabase& db)
{
  /* Make sure to wait for and store the result of any running process.  */
  HandleFinishedRunner (db);
}

void
SQLiteProcessor::Process (const Json::Value& blockData,
                          SQLiteDatabase& db,
                          std::shared_ptr<SQLiteDatabase> snapshot)
{
  const bool shouldRun = ShouldRun (blockData);

  /* If we have a finished thread, store its result.  Also if we start
     a run now, make sure to always wait for the previous one to be done.  */
  if (runner != nullptr && (shouldRun || state != RunState::Running))
    {
      LOG_IF (WARNING, state == RunState::Running)
          << "Previous instance of '" << name << "' is still running,"
              " waiting for it synchronously now...";

      HandleFinishedRunner (db);
    }

  if (!shouldRun)
    return;

  CHECK (runner == nullptr);

  /* If we don't have a snapshot, run synchronously.  */
  if (snapshot == nullptr)
    {
      LOG (INFO)
          << "Running '" << name << "' on block "
          << blockData["hash"].asString ()
          << " synchronously";
      {
        /* Even though Compute is meant to be read-only, it would otherwise
           run on the main writable connection.  Enforce read-only access for
           its duration.  */
        SQLiteDatabase::QueryOnlyGuard guard (db);
        TimedCompute (blockData, db);
      }
      StoreResult (db);
      return;
    }

  /* We have a snapshot, on which we can run asynchronous processing.  The
     running state is published before launching the thread, so it can never
     be observed as NotStarted while a run is actually going on.  */
  state = RunState::Running;
  try
    {
      runner = std::make_unique<std::thread> ([this, blockData, snapshot] ()
        {
          LOG (INFO)
              << "Running '" << name << "' on block "
              << blockData["hash"].asString ()
              << " asynchronously";
          try
            {
              TimedCompute (blockData, *snapshot);
              state = RunState::Finished;
            }
          catch (...)
            {
              /* Pass the exception on to the owner, which will rethrow it
                 when joining the thread.  */
              workerException = std::current_exception ();
              state = RunState::Failed;
            }
        });
    }
  catch (...)
    {
      /* Launching the thread failed (e.g. due to resource exhaustion), so
         roll back the state and let the exception propagate.  */
      state = RunState::NotStarted;
      throw;
    }
}

void
SQLiteProcessor::SetInterval (const uint64_t intv, const uint64_t modulo)
{
  blockInterval = intv;
  blockModulo = modulo;
}

/* ************************************************************************** */

void
SQLiteHasher::SetupSchema (SQLiteDatabase& db)
{
  SQLiteProcessor::SetupSchema (db);
  db.Execute (R"(
    CREATE TABLE IF NOT EXISTS `xayagame_statehashes`
        (`block` BLOB PRIMARY KEY,
         `hash` BLOB NOT NULL);
  )");
} 

std::set<std::string>
SQLiteHasher::GetTables (const SQLiteDatabase& db)
{
  return GetSqliteTables (db);
}

void
SQLiteHasher::Compute (const Json::Value& blockData, const SQLiteDatabase& db)
{
  const auto hashVal = blockData["hash"];
  CHECK (hashVal.isString ());
  CHECK (block.FromHex (hashVal.asString ()));

  SHA256 hasher;
  WriteTables (hasher, db, GetTables (db));
  hash = hasher.Finalise ();
}

void
SQLiteHasher::Store (SQLiteDatabase& db)
{
  /* First check that if a hash exists already, it matches what we computed.
     Otherwise there is some kind of serious bug.  */
  uint256 existing;
  if (GetHash (db, block, existing))
    CHECK (existing == hash)
        << "Already stored game-state differs from computed for block "
        << block.ToHex ();

  auto stmt = db.Prepare (R"(
    INSERT OR IGNORE INTO `xayagame_statehashes`
      (`block`, `hash`) VALUES (?1, ?2)
  )");
  stmt.Bind (1, block);
  stmt.Bind (2, hash);
  stmt.Execute ();
}

bool
SQLiteHasher::GetHash (const SQLiteDatabase& db, const uint256& block,
                       uint256& hash) const
{
  auto stmt = db.PrepareRo (R"(
    SELECT `hash`
      FROM `xayagame_statehashes`
      WHERE `block` = ?1
  )");
  stmt.Bind (1, block);

  if (!stmt.Step ())
    return false;

  hash = stmt.Get<uint256> (0);
  CHECK (!stmt.Step ());
  return true;
}

/* ************************************************************************** */

} // namespace xaya
