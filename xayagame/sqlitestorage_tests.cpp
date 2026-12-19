// Copyright (C) 2018-2026 The Xaya developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "sqlitestorage.hpp"

#include "perftimer.hpp"
#include "storage_tests.hpp"
#include "testutils.hpp"

#include "xayautil/hash.hpp"

#include <gflags/gflags.h>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <limits>
#include <memory>
#include <stdexcept>
#include <thread>

DECLARE_int32 (xaya_sqlite_wal_truncate_ms);

namespace xaya
{
namespace
{

/* ************************************************************************** */

/**
 * Simple utility subclass of SQLiteStorage, which makes it default
 * constructible with an in-memory database.
 */
class InMemorySQLiteStorage : public SQLiteStorage
{

public:

  InMemorySQLiteStorage ()
    : SQLiteStorage (":memory:")
  {}

};

INSTANTIATE_TYPED_TEST_CASE_P (SQLite, BasicStorageTests,
                               InMemorySQLiteStorage);
INSTANTIATE_TYPED_TEST_CASE_P (SQLite, PruningStorageTests,
                               InMemorySQLiteStorage);
INSTANTIATE_TYPED_TEST_CASE_P (SQLite, TransactingStorageTests,
                               InMemorySQLiteStorage);

/* ************************************************************************** */

class SQLiteStatementTests : public testing::Test
{

protected:

  SQLiteDatabase db;

  SQLiteStatementTests ()
    : db("foo", SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_MEMORY)
  {
    db.Execute (R"(
      CREATE TABLE `test`
        (`int` INTEGER NULL,
         `text` TEXT NULL,
         `blob` BLOB NULL);
    )");
  }

  /**
   * Tests a "roundtrip" of storing a value into our test database
   * with a prepared statement parameter bind, and then extracting
   * it again to test that the binding and extraction works.
   */
  template <typename T>
    void
    Roundtrip (const std::string& column, const T& val)
  {
    auto stmt = db.Prepare (R"(
      INSERT INTO `test`
        (`)" + column + R"(`) VALUES (?1)
    )");
    stmt.Bind (1, val);
    stmt.Execute ();

    stmt = db.PrepareRo (R"(
      SELECT `)" + column + R"(` FROM `test`
    )");

    ASSERT_TRUE (stmt.Step ());
    EXPECT_EQ (stmt.Get<T> (0), val);
    ASSERT_FALSE (stmt.Step ());

    stmt = db.Prepare (R"(
      DELETE FROM `test`
    )");
    stmt.Execute ();
  }

};

TEST_F (SQLiteStatementTests, BindExtract)
{
  Roundtrip<int> ("int", 0);
  Roundtrip<int> ("int", 123);
  Roundtrip<int> ("int", -5);

  Roundtrip<unsigned> ("int", 0);
  Roundtrip<unsigned> ("int", 1 << 20);

  Roundtrip<int64_t> ("int", 0);
  Roundtrip<int64_t> ("int", std::numeric_limits<int64_t>::min ());
  Roundtrip<int64_t> ("int", std::numeric_limits<int64_t>::max ());

  Roundtrip<uint64_t> ("int", 0);
  Roundtrip<uint64_t> ("int", std::numeric_limits<int64_t>::max ());

  Roundtrip<bool> ("int", false);
  Roundtrip<bool> ("int", true);

  Roundtrip<std::string> ("text", "");
  Roundtrip<std::string> ("text", "foobar");
  Roundtrip<std::string> ("text", u8"äöü");
  Roundtrip<std::string> ("text", std::string ("abc\0def", 7));

  uint256 zero;
  zero.SetNull ();
  Roundtrip<uint256> ("blob", zero);
  Roundtrip<uint256> ("blob", SHA256::Hash ("foobar"));
}

TEST_F (SQLiteStatementTests, BindCheckNull)
{
  auto stmt = db.Prepare (R"(
    INSERT INTO `test`
      (`int`, `text`) VALUES (1, ?1), (2, ?2)
  )");
  stmt.Bind<std::string> (1, "foo");
  stmt.Bind<std::string> (2, "wrong");
  stmt.BindNull (2);
  stmt.Execute ();

  stmt = db.PrepareRo (R"(
    SELECT `text`
      FROM `test`
      ORDER BY `int`
  )");
  ASSERT_TRUE (stmt.Step ());
  ASSERT_FALSE (stmt.IsNull (0));
  EXPECT_EQ (stmt.Get<std::string> (0), "foo");
  ASSERT_TRUE (stmt.Step ());
  EXPECT_TRUE (stmt.IsNull (0));
  ASSERT_FALSE (stmt.Step ());
}

TEST_F (SQLiteStatementTests, BindExtractBlob)
{
  std::string binary;
  for (int i = 0; i <= 0xFF; ++i)
    binary.push_back (static_cast<char> (i));

  auto stmt = db.Prepare (R"(
    INSERT INTO `test`
      (`int`, `blob`) VALUES (1, ?1), (2, ?2)
  )");
  stmt.BindBlob (1, "");
  stmt.BindBlob (2, binary);
  stmt.Execute ();

  stmt = db.PrepareRo (R"(
    SELECT `blob`
      FROM `test`
      ORDER BY `int`
  )");
  ASSERT_TRUE (stmt.Step ());
  EXPECT_EQ (stmt.GetBlob (0), "");
  ASSERT_TRUE (stmt.Step ());
  EXPECT_EQ (stmt.GetBlob (0), binary);
  ASSERT_FALSE (stmt.Step ());
}

TEST_F (SQLiteStatementTests, Reset)
{
  auto stmt = db.Prepare (R"(
    INSERT INTO `test`
      (`int`, `text`)
      VALUES
        (1, 'foo'),
        (1, 'bar'),
        (2, 'baz')
  )");
  stmt.Execute ();

  stmt = db.PrepareRo (R"(
    SELECT `text`
      FROM `test`
      WHERE `int` = ?1
      ORDER BY `text`
  )");
  stmt.Bind (1, 1);

  for (int i = 0; i < 10; ++i)
    {
      stmt.Reset ();
      ASSERT_TRUE (stmt.Step ());
      EXPECT_EQ (stmt.Get<std::string> (0), "bar");
      ASSERT_TRUE (stmt.Step ());
      EXPECT_EQ (stmt.Get<std::string> (0), "foo");
      ASSERT_FALSE (stmt.Step ());
    }

  stmt.Reset ();
  stmt.Bind (1, 2);
  ASSERT_TRUE (stmt.Step ());
  EXPECT_EQ (stmt.Get<std::string> (0), "baz");
  ASSERT_FALSE (stmt.Step ());
}

TEST_F (SQLiteStatementTests, ReleaseResetsAndClearsBindings)
{
  {
    auto stmt = db.PrepareRo ("SELECT ?1");
    stmt.Bind<std::string> (1, "foo");
    ASSERT_TRUE (stmt.Step ());
    EXPECT_EQ (stmt.Get<std::string> (0), "foo");
  }

  auto stmt = db.PrepareRo ("SELECT ?1");
  ASSERT_TRUE (stmt.Step ());
  EXPECT_TRUE (stmt.IsNull (0));
  ASSERT_FALSE (stmt.Step ());
}

TEST_F (SQLiteStatementTests, QueryOnlyGuard)
{
  auto stmt = db.Prepare ("INSERT INTO `test` (`int`) VALUES (42)");
  stmt.Execute ();
  stmt.Reset ();

  {
    SQLiteDatabase::QueryOnlyGuard guard (db);
    {
      SQLiteDatabase::QueryOnlyGuard inner (db);
      auto ro = db.PrepareRo ("SELECT COUNT(*) FROM `test`");
      ASSERT_TRUE (ro.Step ());
      EXPECT_EQ (ro.Get<int64_t> (0), 1);
    }
    EXPECT_DEATH (stmt.Execute (), "writes to a query-only database");
    EXPECT_DEATH (db.Execute ("DELETE FROM `test`"),
                  "Execute called on a query-only database");
  }

  /* The guard must not have expired the statement, as it would have
     to be prepared again then.  */
  stmt.Execute ();
  EXPECT_EQ (sqlite3_stmt_status (*stmt, SQLITE_STMTSTATUS_REPREPARE, 0), 0);
}

TEST_F (SQLiteStatementTests, MoveActiveStatement)
{
  auto stmt = db.PrepareRo ("SELECT ?1");
  stmt.Bind<std::string> (1, "foo");
  ASSERT_TRUE (stmt.Step ());

  auto moved = std::move (stmt);
  EXPECT_EQ (moved.Get<std::string> (0), "foo");
  ASSERT_FALSE (moved.Step ());

  stmt = db.PrepareRo ("SELECT 42");
  ASSERT_TRUE (stmt.Step ());
  EXPECT_EQ (stmt.Get<int> (0), 42);
  ASSERT_FALSE (stmt.Step ());
}

TEST_F (SQLiteStatementTests, ConcurrentStatementUse)
{
  /* In this test, we ensure that the statement cache is able to handle
     both concurrent threads accessing the database and also a single
     thread using a single statement twice at the same time (which should
     yield two independent sqlite3_stmt's).  */

  constexpr unsigned numThreads = 10;

  auto stmt = db.Prepare (R"(
    INSERT INTO `test`
      (`int`)
      VALUES (1), (2), (3)
  )");
  stmt.Execute ();

  const std::string sql = R"(
    SELECT `int`
      FROM `test`
      ORDER BY `int`
  )";

  constexpr auto waitTime = std::chrono::milliseconds (100);
  using Clock = std::chrono::steady_clock;
  const auto before = Clock::now ();

  std::vector<std::thread> threads;
  for (unsigned i = 0; i < numThreads; ++i)
    threads.emplace_back ([this, waitTime, &sql] ()
      {
        auto stmt1 = db.PrepareRo (sql);
        ASSERT_TRUE (stmt1.Step ());
        ASSERT_EQ (stmt1.Get<int64_t> (0), 1);

        auto stmt2 = db.PrepareRo (sql);
        for (int j = 1; j <= 3; ++j)
          {
            ASSERT_TRUE (stmt2.Step ());
            ASSERT_EQ (stmt2.Get<int64_t> (0), j);
          }

        std::this_thread::sleep_for (waitTime);

        ASSERT_TRUE (stmt1.Step ());
        ASSERT_EQ (stmt1.Get<int64_t> (0), 2);
        ASSERT_TRUE (stmt1.Step ());
        ASSERT_EQ (stmt1.Get<int64_t> (0), 3);

        ASSERT_FALSE (stmt1.Step ());
        ASSERT_FALSE (stmt2.Step ());
      });
  for (auto& t : threads)
    t.join ();

  const auto after = Clock::now ();
  CHECK (after - before < 2 * waitTime);
}

/* ************************************************************************** */

class SQLiteSavepointTests : public testing::Test
{

protected:

  SQLiteDatabase db;

  SQLiteSavepointTests ()
    : db("foo", SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_MEMORY)
  {
    db.Execute (R"(
      CREATE TABLE `test`
        (`value` INTEGER PRIMARY KEY);
    )");
  }

  ~SQLiteSavepointTests ()
  {
    /* At the end of the test, we never want a savepoint retained.  */
    EXPECT_FALSE (db.HasOpenSavepoints ());
  }

  /**
   * Checks whether the test table contains the given value.
   */
  bool
  HasValue (const int64_t value)
  {
    auto stmt = db.Prepare (R"(
      SELECT COUNT(*)
        FROM `test`
        WHERE `value` = ?1
    )");
    stmt.Bind (1, value);
    CHECK (stmt.Step ());
    const bool res = stmt.Get<int64_t> (0) > 0;
    CHECK (!stmt.Step ());

    return res;
  }

};

TEST_F (SQLiteSavepointTests, RollbackAndRelease)
{
  {
    SQLiteDatabase::Savepoint sp(db, "foo");
    db.Execute (R"(
      INSERT INTO `test` (`value`) VALUES (1)
    )");
    EXPECT_TRUE (db.HasOpenSavepoints ());
  }

  EXPECT_FALSE (HasValue (1));
}

TEST_F (SQLiteSavepointTests, Commit)
{
  {
    SQLiteDatabase::Savepoint sp(db, "foo");
    db.Execute (R"(
      INSERT INTO `test` (`value`) VALUES (2)
    )");
    sp.Commit ();
    EXPECT_FALSE (db.HasOpenSavepoints ());
  }

  EXPECT_TRUE (HasValue (2));
}

TEST_F (SQLiteSavepointTests, MoveConstruction)
{
  {
    SQLiteDatabase::Savepoint sp(db, "foo");
    db.Execute (R"(
      INSERT INTO `test` (`value`) VALUES (3)
    )");

    SQLiteDatabase::Savepoint moved(std::move (sp));
    moved.Commit ();
    EXPECT_FALSE (db.HasOpenSavepoints ());
  }

  EXPECT_TRUE (HasValue (3));
}

TEST_F (SQLiteSavepointTests, PreservesOuterTransaction)
{
  {
    SQLiteDatabase::Savepoint outer(db, "outer");
    db.Execute (R"(
      INSERT INTO `test` (`value`) VALUES (10)
    )");

    try
      {
        SQLiteDatabase::Savepoint inner(db, "inner");
        db.Execute (R"(
          INSERT INTO `test` (`value`) VALUES (11)
        )");
        throw std::runtime_error ("fail inner savepoint");
      }
    catch (const std::runtime_error&)
      {}

    EXPECT_TRUE (db.HasOpenSavepoints ());
    EXPECT_TRUE (HasValue (10));
    EXPECT_FALSE (HasValue (11));

    outer.Commit ();
  }

  EXPECT_TRUE (HasValue (10));
  EXPECT_FALSE (HasValue (11));
}

/* ************************************************************************** */

/**
 * Tests for SQLiteStorage with a temporary on-disk database file (instead of
 * just an in-memory database).  They verify explicitly that data is persisted
 * for a second instantiation of SQLiteStorage that uses the same file.
 */
class PersistentSQLiteStorageTests : public testing::Test
{

protected:

  /** Example uint256 value for use as block hash in the test.  */
  uint256 hash;

  /** Example game state value.  */
  const GameStateData state = "some game state";

  /** Example undo data value.  */
  const UndoData undo = "some undo data";

  /** Name of the temporary file used for the database.  */
  TempFileName file;

  PersistentSQLiteStorageTests ()
  {
    CHECK (hash.FromHex ("99" + std::string (62, '0')));
    LOG (INFO) << "Using temporary database file: " << file.GetName ();
  }

};

TEST_F (PersistentSQLiteStorageTests, PersistsData)
{
  {
    SQLiteStorage storage(file.GetName ());
    storage.Initialise ();

    storage.BeginTransaction ();
    storage.SetCurrentGameState (hash, state);
    storage.AddUndoData (hash, 42, undo);
    storage.CommitTransaction ();
  }

  {
    SQLiteStorage storage(file.GetName ());
    storage.Initialise ();

    uint256 h;
    ASSERT_TRUE (storage.GetCurrentBlockHash (h));
    EXPECT_TRUE (h == hash);
    EXPECT_EQ (storage.GetCurrentGameState (), state);

    UndoData val;
    ASSERT_TRUE (storage.GetUndoData (hash, val));
    EXPECT_EQ (val, undo);
  }
}

TEST_F (PersistentSQLiteStorageTests, CommitAfterRollback)
{
  {
    SQLiteStorage storage(file.GetName ());
    storage.Initialise ();

    /* A rolled back transaction should leave the connection in a clean
       state, so that a following transaction can be committed and is
       actually persisted (see issue #149).  */
    storage.BeginTransaction ();
    storage.SetCurrentGameState (hash, "wrong state");
    storage.RollbackTransaction ();

    storage.BeginTransaction ();
    storage.SetCurrentGameState (hash, state);
    storage.AddUndoData (hash, 42, undo);
    storage.CommitTransaction ();
  }

  {
    SQLiteStorage storage(file.GetName ());
    storage.Initialise ();

    uint256 h;
    ASSERT_TRUE (storage.GetCurrentBlockHash (h));
    EXPECT_TRUE (h == hash);
    EXPECT_EQ (storage.GetCurrentGameState (), state);

    UndoData val;
    ASSERT_TRUE (storage.GetUndoData (hash, val));
    EXPECT_EQ (val, undo);
  }
}

TEST_F (PersistentSQLiteStorageTests, ClearWithOnDiskFile)
{
  SQLiteStorage storage(file.GetName ());
  storage.Initialise ();

  storage.BeginTransaction ();
  storage.SetCurrentGameState (hash, state);
  storage.AddUndoData (hash, 42, undo);
  storage.CommitTransaction ();

  uint256 h;
  UndoData val;
  EXPECT_TRUE (storage.GetCurrentBlockHash (h));
  EXPECT_TRUE (storage.GetUndoData (hash, val));

  storage.Clear ();
  EXPECT_FALSE (storage.GetCurrentBlockHash (h));
  EXPECT_FALSE (storage.GetUndoData (hash, val));
}

TEST_F (PersistentSQLiteStorageTests, ClearFailsWithExternalWriter)
{
  SQLiteStorage storage(file.GetName ());
  storage.Initialise ();

  /* Hold an active write transaction on a separate connection.  */
  SQLiteDatabase external(file.GetName (),
                          SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
  external.Execute ("BEGIN IMMEDIATE");

  EXPECT_DEATH (storage.Clear (), "Failed to obtain exclusive lock");

  external.Execute ("ROLLBACK");
}

TEST_F (PersistentSQLiteStorageTests, ClearFailsWithExternalReader)
{
  class Storage : public SQLiteStorage
  {

  public:

    using SQLiteStorage::SQLiteStorage;
    using SQLiteStorage::GetDatabase;

  };

  Storage storage(file.GetName ());
  storage.Initialise ();

  /* Use rollback journaling, where BEGIN IMMEDIATE would only acquire a
     RESERVED lock and would not conflict with active readers.  */
  {
    auto stmt = storage.GetDatabase ().Prepare (
        "PRAGMA `journal_mode` = DELETE");
    ASSERT_TRUE (stmt.Step ());
    EXPECT_EQ (stmt.Get<std::string> (0), "delete");
    ASSERT_FALSE (stmt.Step ());
  }

  SQLiteDatabase reader(file.GetName (), SQLITE_OPEN_READONLY);
  reader.Execute ("BEGIN");
  {
    auto stmt = reader.PrepareRo ("SELECT COUNT(*) FROM `xayagame_current`");
    ASSERT_TRUE (stmt.Step ());
    ASSERT_FALSE (stmt.Step ());
  }

  EXPECT_DEATH (storage.Clear (), "Failed to obtain exclusive lock");

  reader.Execute ("ROLLBACK");
}

TEST_F (PersistentSQLiteStorageTests, ReadOnlyRollbackJournal)
{
  {
    SQLiteDatabase writable(file.GetName (),
                            SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
    writable.Execute (R"(
      CREATE TABLE `foo` (`bar` INTEGER NOT NULL PRIMARY KEY);
      INSERT INTO `foo` (`bar`) VALUES (42);
    )");

    auto stmt = writable.Prepare ("PRAGMA `journal_mode` = DELETE");
    ASSERT_TRUE (stmt.Step ());
    EXPECT_EQ (stmt.Get<std::string> (0), "delete");
    ASSERT_FALSE (stmt.Step ());
  }

  SQLiteDatabase readonly(file.GetName (), SQLITE_OPEN_READONLY);
  auto stmt = readonly.PrepareRo ("SELECT `bar` FROM `foo`");
  ASSERT_TRUE (stmt.Step ());
  EXPECT_EQ (stmt.Get<int> (0), 42);
  EXPECT_FALSE (stmt.Step ());
}

/* ************************************************************************** */

class SQLiteStorageSnapshotTests : public PersistentSQLiteStorageTests
{

protected:

  class Storage : public SQLiteStorage
  {

  public:

    using SQLiteStorage::SQLiteStorage;
    using SQLiteStorage::GetDatabase;

    std::unique_ptr<SQLiteDatabase>
    GetSnapshot () const
    {
      return GetDatabase ().GetSnapshot ();
    }

  };

  /**
   * Expects that the current game state as seen by the given database
   * matches the given value.  The empty value matches "no state".
   */
  void
  ExpectDatabaseState (const SQLiteDatabase& db, const std::string& value)
  {
    auto stmt = db.PrepareRo (R"(
      SELECT `value`
        FROM `xayagame_current`
        WHERE `key` = 'gamestate'
    )");

    if (!stmt.Step ())
      {
        EXPECT_EQ (value, "") << "No state in the database, expected " << value;
        return;
      }

    EXPECT_EQ (stmt.Get<std::string> (0), value);
    CHECK (!stmt.Step ());
  }

};

TEST_F (SQLiteStorageSnapshotTests, SnapshotNotSupported)
{
  Storage storage(":memory:");
  storage.Initialise ();

  EXPECT_EQ (storage.GetSnapshot (), nullptr);
}

TEST_F (SQLiteStorageSnapshotTests, SnapshotsAreReadonly)
{
  Storage storage(file.GetName ());
  storage.Initialise ();

  auto snapshot = storage.GetSnapshot ();
  ASSERT_NE (snapshot, nullptr);
  auto stmt = snapshot->Prepare (R"(
    INSERT INTO `xayagame_current`
      (`key`, `value`) VALUES ('foo', 'bar')
  )");
  EXPECT_EQ (sqlite3_step (*stmt), SQLITE_READONLY);
}

TEST_F (SQLiteStorageSnapshotTests, MultipleSnapshots)
{
  /* For this test, we need to disable WAL checkpointing.  Unlike real
     usage, this test has snapshots and transaction-commits (triggering
     checkpoints) mixed up into a single thread, so it might deadlock if
     the checkpointing attempted to wait for all outstanding snapshots.  */
  FLAGS_xaya_sqlite_wal_truncate_ms = 0;

  Storage storage(file.GetName ());
  storage.Initialise ();

  storage.BeginTransaction ();
  auto s1 = storage.GetSnapshot ();
  storage.SetCurrentGameState (hash, "first");
  storage.CommitTransaction ();

  auto s2 = storage.GetSnapshot ();
  storage.BeginTransaction ();
  storage.SetCurrentGameState (hash, "second");
  auto s3 = storage.GetSnapshot ();
  storage.CommitTransaction ();
  auto s4 = storage.GetSnapshot ();

  /* Get a second-level snapshot ("copy" of existing snapshot s2),
     which should reflect the original state of that snapshot in a new
     database instance.  */
  auto s5 = s2->GetSnapshot ();

  ExpectDatabaseState (*s1, "");
  ExpectDatabaseState (*s2, "first");
  ExpectDatabaseState (*s3, "first");
  ExpectDatabaseState (*s4, "second");
  ExpectDatabaseState (*s5, "first");
  ExpectDatabaseState (storage.GetDatabase (), "second");
}

TEST_F (SQLiteStorageSnapshotTests, CloseWaitsForOutstandingSnapshots)
{
  Storage storage(file.GetName ());
  storage.Initialise ();

  storage.BeginTransaction ();
  storage.SetCurrentGameState (hash, "state");
  storage.CommitTransaction ();

  auto s1 = storage.GetSnapshot ();
  auto s2 = storage.GetSnapshot ();

  std::atomic<bool> done(false);
  auto clearJob = std::make_unique<std::thread> ([&] ()
    {
      storage.Clear ();
      done = true;
    });

  SleepSome ();
  ExpectDatabaseState (*s1, "state");
  ExpectDatabaseState (*s2, "state");
  EXPECT_FALSE (done);

  s1.reset ();
  s2.reset ();
  clearJob->join ();

  ExpectDatabaseState (storage.GetDatabase (), "");
}

TEST_F (SQLiteStorageSnapshotTests, CloseCanBeRetriedAfterBusy)
{
  Storage storage(file.GetName ());
  storage.Initialise ();

  auto snapshot = storage.GetSnapshot ();
  ASSERT_NE (snapshot, nullptr);

  sqlite3_stmt* raw = nullptr;
  snapshot->AccessDatabase ([&raw] (sqlite3* db)
    {
      ASSERT_EQ (sqlite3_prepare_v2 (db, "SELECT 1", -1, &raw, nullptr),
                 SQLITE_OK);
    });

  /* The raw statement keeps the connection busy, so the snapshot transaction
     is rolled back but closing fails.  */
  EXPECT_THROW (snapshot->Close (), std::runtime_error);
  ASSERT_EQ (sqlite3_finalize (raw), SQLITE_OK);

  /* Retrying must not attempt a second ROLLBACK on the already-ended
     snapshot transaction.  */
  EXPECT_NO_THROW (snapshot->Close ());
}

TEST_F (SQLiteStorageSnapshotTests, StatementsMustAllBeDestructed)
{
  Storage storage(file.GetName ());
  storage.Initialise ();

  storage.BeginTransaction ();
  storage.SetCurrentGameState (hash, "state");
  storage.CommitTransaction ();

  auto s = storage.GetSnapshot ();
  auto stmt = s->PrepareRo (R"(
    SELECT *
      FROM `xayagame_current`
  )");

  /* Destructing the database while the statement is still around
     should CHECK fail.  At the end of the test scope, the statement
     will be destructed before the snapshot, which is fine.  */
  EXPECT_DEATH (s.reset (), "statement is still in use");
}

/* ************************************************************************** */

} // anonymous namespace
} // namespace xaya
