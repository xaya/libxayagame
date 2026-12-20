// Copyright (C) 2018-2026 The Xaya developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef XAYAGAME_SQLITESTORAGE_HPP
#define XAYAGAME_SQLITESTORAGE_HPP

#include "storage.hpp"

#include <xayautil/uint256.hpp>

#include <sqlite3.h>

#include <atomic>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace xaya
{

/**
 * Wrapper around an SQLite database connection.  This object mostly holds
 * an sqlite3* handle (that is owned and managed by it), but it also
 * provides some extra services like statement caching.
 */
class SQLiteDatabase
{

public:

  class Statement;
  class Savepoint;

private:

  struct CachedStatement;
  class SnapshotGate;

  /**
   * Filename of the underlying SQLite file.  This is used to re-open it for
   * snapshots.
   */
  const std::string filename;

  /**
   * The SQLite database handle, which is owned and managed by the
   * current instance.  It will be opened in the constructor, and
   * finalised in the destructor.
   */
  sqlite3* db = nullptr;

  /**
   * Whether or not we have WAL mode on the database.  This is required
   * to support snapshots.  It may not be the case if we have an in-memory
   * database.
   */
  bool walMode;

  /**
   * Whether statements that write to the database are refused at the
   * moment.  This is controlled with QueryOnlyGuard.
   */
  std::atomic<bool> queryOnly{false};

  /** The "parent" database if this is a read-only snapshot.  */
  const SQLiteDatabase* parent = nullptr;

  /**
   * If this is a read-only snapshot of a parent database, then this
   * records the SQLite-level WAL snapshot data it corresponds to.
   *
   * In some situations (such as no WAL file present on disk when snapshotting),
   * taking a snapshot fails, so this may be null even if this instance is
   * itself a snapshot.  Then the snapshot by itself works, but cannot be
   * "copied" any further.
   */
  sqlite3_snapshot* sqliteSnapshot = nullptr;

  /**
   * Whether or not the sqliteSnapshot is owned by this instance (should be
   * free'd in the destructor) or is just a reference to the parent's
   * snapshot instead.
   */
  bool ownsSqliteSnapshot;

  /**
   * Mutex protecting the statement cache (but not the statements
   * themselves inside, which are given out thread local).
   */
  mutable std::mutex mutPreparedStatements;

  /**
   * A cache of prepared statements (mapping from the SQL command to the
   * statement).  One SQL string may point to multiple cached
   * entries, in case some of them are currently in use.
   */
  mutable std::multimap<std::string, std::unique_ptr<CachedStatement>>
      preparedStatements;

  /**
   * Number of outstanding snapshots.  This has to drop to zero before
   * we can close the database.
   */
  mutable unsigned snapshots = 0;

  /**
   * Set to true while waiting for snapshots to drop to zero (WaitForSnapshots),
   * prevents new snapshots from being created.
   */
  bool waitingForSnapshots = false;

  /** Mutex for the snapshot number.  */
  mutable std::mutex mutSnapshots;
  /** Condition variable for waiting for snapshot unrefs.  */
  mutable std::condition_variable cvSnapshots;

  /**
   * Marks this is a read-only snapshot (with the given parent database).  When
   * called, this starts a read transaction to ensure that the current view is
   * preserved for all future queries.  It also registers this as outstanding
   * snapshot with the parent.
   *
   * Optionally, an existing snapshot (from the parent) can be used to
   * anchor the read transaction for this snapshot to.
   */
  void SetReadonlySnapshot (const SQLiteDatabase& p, sqlite3_snapshot* atSnap);

  /**
   * Clears the cache of prepared statements.
   */
  void ClearStatementCache ();

  /**
   * Decrements the count of outstanding snapshots.
   */
  void UnrefSnapshot () const;

  /**
   * Returns whether or not the database is using WAL mode.
   */
  bool
  IsWalMode () const
  {
    return walMode;
  }

public:

  /**
   * Opens the database at the given filename into this instance.  The flags
   * are passed on to sqlite3_open_v2.
   */
  explicit SQLiteDatabase (const std::string& file, int flags);

  /**
   * Closes the database connection explicitly.  This waits for outstanding
   * snapshots, rolls them back as needed and closes the SQLite handle.  If
   * closing the handle fails (for instance because a statement is still
   * outstanding), an exception is thrown and the handle remains owned by this
   * instance.
   */
  void Close ();

  /**
   * Closes the database connection.  If closing fails, this logs a fatal
   * error (since destructors cannot throw).
   */
  ~SQLiteDatabase ();

  /**
   * Executes a given callback with access to the raw database handle.
   * This should typically only be used for select use cases; most operations
   * should go through Prepare instead.
   */
  template <typename Fcn>
    auto
    AccessDatabase (const Fcn& cb)
  {
    return cb (db);
  }

  /**
   * Executes a callback with the raw handle, similar to AccessDatabase.
   * This function is meant for code that then only does read operations
   * and no writes.
   */
  template <typename Fcn>
    auto
    ReadDatabase (const Fcn& cb) const
  {
    return cb (db);
  }

  /**
   * Returns whether the connection currently has open savepoints or
   * transactions outstanding.  This is determined from SQLite's autocommit
   * state and is primarily useful for tests.
   */
  bool HasOpenSavepoints () const;

  /**
   * Directly runs a particular SQL statement on the database, without
   * going through a prepared statement.  This can be useful for things like
   * setting up the schema.
   */
  void Execute (const std::string& sql);

  /**
   * Prepares an SQL statement given as string and stores it in the cache,
   * or retrieves the existing statement from the cache.  The prepared statement
   * is also reset, so that it can be reused right away.  The cache takes
   * care of transparently giving out and releasing statements.
   *
   * Note that the returned statement is not thread-safe by itself; but it is
   * fine for multiple threads to concurrently call this method to obtain
   * instances that they can then use.
   */
  Statement Prepare (const std::string& sql);

  /**
   * Prepares an SQL statement given as string like Prepare.  This method
   * is meant for statements that are read-only, i.e. SELECT.
   */
  Statement PrepareRo (const std::string& sql) const;

  /**
   * Performs an explicit WAL checkpoint.
   */
  void WalCheckpoint ();

  /**
   * Acquires an exclusive lock on the database and holds it until the
   * connection is closed.  This CHECK-fails if another connection currently
   * holds a conflicting lock.  Note that SQLite cannot detect other
   * connections that are open but currently hold no lock.
   */
  void AcquireExclusiveLock ();

  /**
   * Blocks until no child snapshots are open, then returns a SnapshotGate
   * that keeps the gate closed (preventing new snapshots from being created)
   * for as long as the caller holds the returned object.  Discarding the
   * return value immediately closes the gate again, which is the right
   * behaviour for callers that only need to drain existing snapshots.
   */
  std::unique_ptr<SnapshotGate> WaitForSnapshots ();

  /**
   * Creates a read-only snapshot of the underlying database and returns
   * the corresponding SQLiteDatabase instance.  May return NULL if the
   * underlying database is not using WAL mode (e.g., in-memory) or some
   * other condition prevents snapshot creation.
   */
  std::unique_ptr<SQLiteDatabase> GetSnapshot () const;

  /**
   * RAII helper that makes a database connection query-only for its entire
   * lifetime, restoring the previous value when it goes out of scope.  This
   * is used for read paths that fall back to a main (writable) connection.
   *
   * While the connection is query-only, Execute as well as stepping any
   * Statement that writes to the database fail, so this also covers
   * statements retrieved from the database's statement cache.  This is
   * enforced by SQLiteDatabase and not by SQLite itself, so code that
   * uses the raw database or statement handle is not covered.
   *
   * We do not use "PRAGMA query_only" for this, because changing it makes
   * SQLite expire all prepared statements of the connection.
   */
  class QueryOnlyGuard
  {

  private:

    /** The database connection whose mode is managed.  */
    SQLiteDatabase& db;

    /** Whether the connection was query-only before the guard.  */
    const bool oldValue;

  public:

    explicit QueryOnlyGuard (SQLiteDatabase& d);
    ~QueryOnlyGuard ();

    QueryOnlyGuard () = delete;
    QueryOnlyGuard (const QueryOnlyGuard&) = delete;
    void operator= (const QueryOnlyGuard&) = delete;

  };

};

/**
 * An entry into the cache of prepared statements.  It handles cleanup
 * of the sqlite3_stmt, and also holds a flag so that statements can be
 * "acquired" and "released" by threads that work concurrently.
 */
struct SQLiteDatabase::CachedStatement
{

  /** The underlying SQLite statement.  */
  sqlite3_stmt* const stmt;

  /** Whether or not this statement is currently in use.  */
  std::atomic_flag used;

  /**
   * Constructs an instance taking over an existing SQLite statement.
   */
  explicit CachedStatement (sqlite3_stmt* s)
    : stmt(s), used(false)
  {}

  CachedStatement () = delete;
  CachedStatement (const CachedStatement&) = delete;
  void operator= (const CachedStatement&) = delete;

  /**
   * Cleans up the SQLite statement and ensures the statement is not in use.
   */
  ~CachedStatement ();

};

/**
 * RAII gate that keeps waitingForSnapshots=true and mutSnapshots locked
 * for its entire lifetime.  Constructed only by WaitForSnapshots().
 */
class SQLiteDatabase::SnapshotGate
{

private:

  SQLiteDatabase& db;
  std::unique_lock<std::mutex> lock;

public:

  explicit SnapshotGate (SQLiteDatabase& db);
  ~SnapshotGate ();

  SnapshotGate () = delete;
  SnapshotGate (const SnapshotGate&) = delete;
  void operator= (const SnapshotGate&) = delete;

};

/**
 * Abstraction around an SQLite prepared statement.  It provides some
 * basic utility methods that make working with it easier, and also enables
 * RAII semantics for acquiring / releasing prepared statements from the
 * built-in statement cache.
 */
class SQLiteDatabase::Statement
{

private:

  /** The database this is associated to.  */
  const SQLiteDatabase* db = nullptr;

  /**
   * The underlying cached statement.  The lock is released when this
   * instance goes out of scope.
   */
  CachedStatement* entry = nullptr;

  /** Number of times the statement has been stepped already.  */
  unsigned steps = 0;

  /**
   * Constructs a statement instance based on the cache entry.  The entry's
   * used flag must already be set by the caller, but will be cleared after this
   * instance goes out of scope.
   */
  explicit Statement (const SQLiteDatabase& d, CachedStatement& s)
    : db(&d), entry(&s)
  {}

  /**
   * Resets the statement, clears its bindings and releases it, setting
   * this instance to null.
   */
  void Clear ();

  friend class SQLiteDatabase;

public:

  Statement () = default;
  Statement (Statement&&);
  Statement& operator= (Statement&&);

  ~Statement ();

  Statement (const Statement&) = delete;
  void operator= (const Statement&) = delete;

  /**
   * Exposes the underlying SQLite handle.
   */
  sqlite3_stmt* operator* ();

  /**
   * Returns the underlying sqlite3_stmt handle for const operations
   * (like extracting column values).
   */
  sqlite3_stmt* ro () const;

  /**
   * Executes the statement without expecting any results (i.e. for anything
   * that is not SELECT).
   */
  void Execute ();

  /**
   * Steps the statement.  This asserts that no error is returned.  It returns
   * true if there are more rows (i.e. sqlite3_step returns SQLITE_ROW) and
   * false if not (SQLITE_DONE).
   */
  bool Step ();

  /**
   * Resets the statement without clearing the parameter bindings.
   */
  void Reset ();

  /**
   * Returns the original SQL statement as a string (for debugging/logging).
   */
  std::string GetSql () const;

  /**
   * Binds a numbered parameter to NULL.
   */
  void BindNull (int ind);

  /**
   * Binds a typed value to a numbered parameter.  Concrete implementations
   * exist for (u)int64_t, (unsigned) int, bool, uint256 and std::string
   * (binding as text).
   */
  template <typename T>
    void Bind (int ind, const T& val);

  /**
   * Binds a numbered parameter to a byte string as BLOB.
   */
  void BindBlob (int ind, const std::string& val);

  /**
   * Checks if the numbered column is NULL in the current row.
   */
  bool IsNull (int ind) const;

  /**
   * Extracts a typed value from the column with the given index in the
   * current row.  Works with int64_t, int, bool, uint256 and
   * std::string (as text).
   */
  template <typename T>
    T Get (int ind) const;

  /**
   * Extracts a byte string as BLOB from a column of the current row.
   */
  std::string GetBlob (int ind) const;

};

/**
 * RAII helper that owns an SQLite savepoint for its lifetime.  If Commit()
 * is not called, the destructor rolls back to the savepoint; in either case,
 * the savepoint is released.  This only affects the guard's own scope and
 * leaves an enclosing transaction or savepoint untouched.
 */
class SQLiteDatabase::Savepoint
{

private:

  /** The database connection, set to null once finished or moved from.  */
  SQLiteDatabase* db = nullptr;

  /** The savepoint name, used for rollback and release.  */
  std::string name;

  /**
   * Rolls back (if requested) and releases the savepoint, then marks
   * this instance as finished.
   */
  void Finish (bool commit);

public:

  Savepoint (SQLiteDatabase& d, const std::string& n);
  ~Savepoint ();

  Savepoint (Savepoint&& o);

  /* Move assignment is intentionally deleted.  Unlike Statement (which is
     just a resource handle), a Savepoint represents an ordered SQL scope.
     Assigning over an active guard would require rolling back/releasing
     its existing savepoint, which is only safe in strict LIFO order and
     can otherwise disturb an enclosing savepoint scope.  */
  Savepoint& operator= (Savepoint&&) = delete;

  Savepoint (const Savepoint&) = delete;
  void operator= (const Savepoint&) = delete;

  /**
   * Releases the savepoint and marks it as committed, so that the
   * destructor will not roll it back.
   */
  void Commit ();

};

/**
 * Implementation of StorageInterface, where all data is stored in an SQLite
 * database.  In general, a no-SQL database would be more suitable for game
 * storage (as only key lookups are required), but this can be useful in
 * combination with games that keep their game state in SQLite as well (so that
 * a single database holds everything).
 *
 * The storage implementation here uses tables with prefix "xayagame_".
 * Subclasses that wish to store custom other data must not use tables
 * with this prefix.
 */
class SQLiteStorage : public StorageInterface
{

private:

  /**
   * The filename of the database.  This is needed for resetting the storage,
   * which removes the file and reopens the database.
   */
  const std::string filename;

  /**
   * The database connection we use (mainly) and for writes, if one is
   * opened at the moment.
   */
  std::unique_ptr<SQLiteDatabase> db;

  /**
   * Set to true when we have a currently open transaction.  This is used to
   * verify that BeginTransaction is not called in a nested way.  (Savepoints
   * would in theory support that, but we exclude it nevertheless.)
   */
  bool startedTransaction = false;

  /** Clock used for timing the WAL checkpointing.  */
  using Clock = std::chrono::steady_clock;
  /** Last time when we did a WAL checkpoint.  */
  Clock::time_point lastWalCheckpoint = Clock::time_point::min ();

  /**
   * Opens the database at filename into db.  It is an error if the
   * database is already opened.
   */
  void OpenDatabase ();

protected:

  /**
   * Sets up the database schema if it does not already exist.  This function is
   * called after opening the database, including when it was first created (but
   * not only then).  It creates the required tables if they do not yet exist.
   *
   * Subclasses can override the method to also set up their schema (and,
   * perhaps, to upgrade the schema when the software version changes).  They
   * should make sure to call the superclass method as well in their
   * implementation.
   */
  virtual void SetupSchema ();

  /**
   * Blocks until no read snapshots are open.  This method is overwritten
   * in the SQLiteGame::Storage class, to add logic for explicitly closing
   * snapshots retained by the class itself.
   */
  virtual void WaitForSnapshots ();

  /**
   * Returns the underlying SQLiteDatabase instance.
   */
  SQLiteDatabase& GetDatabase ();

  /**
   * Returns the underlying SQLiteDatabase instance.
   */
  const SQLiteDatabase& GetDatabase () const;

  /**
   * Returns the current block hash (if any) for the given database connection.
   * This method needs to be separated from the instance GetCurrentBlockHash
   * without database argument so that it can be used with snapshots in
   * SQLiteGame.
   */
  static bool GetCurrentBlockHash (const SQLiteDatabase& db, uint256& hash);

public:

  explicit SQLiteStorage (const std::string& f)
    : filename(f)
  {}

  ~SQLiteStorage ();

  SQLiteStorage () = delete;
  SQLiteStorage (const SQLiteStorage&) = delete;
  void operator= (const SQLiteStorage&) = delete;

  /**
   * Returns true if the database is currently open.
   */
  bool
  IsOpen () const
  {
    return db != nullptr;
  }

  void Initialise () override;

  /**
   * Closes the database, making sure to wait for all outstanding snapshots.
   * The method is overridden (extended) in the SQLiteGame::Storage subclass.
   */
  virtual void CloseDatabase ();

  /**
   * Clears the storage.  This deletes and re-creates the full database,
   * and does not only delete from the tables that SQLiteStorage itself uses.
   * This ensures that all data, including about game states, that is stored
   * in the same database is removed consistently.
   *
   * This method requires exclusive, quiescent use of the database: callers
   * must ensure that there are no other connections (in this process or in
   * external processes), no outstanding statements or snapshots, and no
   * concurrent operations on the database.  Before replacing the file, it
   * tries to establish an exclusive SQLite lock and CHECK-fails if that is
   * not possible.  External processes that have the database open but hold no
   * active lock cannot be detected by SQLite and must be excluded by the
   * caller.  Side-car files (WAL/SHM) are left to SQLite to clean up when the
   * connection closes cleanly.
   */
  void Clear () override;

  bool GetCurrentBlockHash (uint256& hash) const override;
  GameStateData GetCurrentGameState () const override;
  void SetCurrentGameState (const uint256& hash,
                            const GameStateData& data) override;

  bool GetUndoData (const uint256& hash, UndoData& data) const override;
  void AddUndoData (const uint256& hash,
                    unsigned height, const UndoData& data) override;
  void ReleaseUndoData (const uint256& hash) override;
  void PruneUndoData (unsigned height) override;

  void BeginTransaction () override;
  void CommitTransaction () override;
  void RollbackTransaction () override;

};

} // namespace xaya

#endif // XAYAGAME_SQLITESTORAGE_HPP
