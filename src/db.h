#ifndef DB_H
#define DB_H

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <pqxx/pqxx>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

// Raised for connection failures and SQL errors.
class DBException : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// Raised when the database cannot be reached at all.
class DBUnavailableException : public DBException {
 public:
  using DBException::DBException;
};

struct DBConfig {
  std::string dbName = "kiosk";
  std::string host = "localhost";
  std::string port = "5432";
  std::string username = "postgres";
  std::string password = "postgres";
  // Maximum number of connections opened to the database.
  std::size_t poolSize = 4;

  // Loads settings from a JSON file (path from $KIOSK_CONFIG, otherwise
  // config/config.json), then applies DB_HOST, DB_PORT, DB_NAME, DB_USER,
  // DB_PASSWORD and DB_POOL_SIZE environment overrides. Missing values keep
  // their defaults.
  static DBConfig load();
  static DBConfig loadFromFile(const std::string& path);
  void applyEnvironment();

  std::string connectionString() const;
};

// A small pool of PostgreSQL connections shared by all callers, so requests
// run concurrently up to DBConfig::poolSize. Every query runs in its own
// transaction on a connection borrowed from the pool. Connections are opened
// lazily and reopened after a failure, so the service recovers if the
// database restarts.
class DB {
 public:
  // How long exec() waits for a free connection before giving up.
  static constexpr std::chrono::seconds kAcquireTimeout{5};

  explicit DB(DBConfig config = DBConfig::load());
  ~DB();

  DB(const DB&) = delete;
  DB& operator=(const DB&) = delete;

  // Runs `sql` with positional parameters ($1, $2, ...) and commits.
  pqxx::result exec(std::string_view sql, const pqxx::params& params = {});

  // Returns true if the database answers a trivial query.
  bool ping();

  // True if at least one idle pooled connection is open.
  bool isConnected() const;
  // Opens a connection now (rather than on first use) to check the database
  // is reachable. Throws DBUnavailableException if it is not.
  void connect();
  // Closes every connection not currently in use.
  void disconnect();
  void reconnect();

  std::size_t poolSize() const {
    return slots.size();
  }
  const std::string& getDbName() const {
    return config.dbName;
  }
  const std::string& getHost() const {
    return config.host;
  }

 private:
  // A connection borrowed from the pool; returned when destroyed.
  class Lease {
   public:
    Lease(DB& db, std::size_t index) : db(&db), index(index) {}
    Lease(Lease&& other) noexcept : db(other.db), index(other.index) {
      other.db = nullptr;
    }
    Lease(const Lease&) = delete;
    Lease& operator=(const Lease&) = delete;
    Lease& operator=(Lease&&) = delete;
    ~Lease();

    std::unique_ptr<pqxx::connection>& connection() const {
      return db->slots[index];
    }

   private:
    DB* db;
    std::size_t index;
  };

  Lease acquire();
  void openIfClosed(std::unique_ptr<pqxx::connection>& conn) const;

  DBConfig config;
  // One entry per pool slot; null until first opened. A slot is touched only
  // by the thread holding its Lease, or under `mutex` while it is free.
  std::vector<std::unique_ptr<pqxx::connection>> slots;
  std::vector<std::size_t> freeSlots;
  mutable std::mutex mutex;
  std::condition_variable slotReleased;
};

#endif  // DB_H
