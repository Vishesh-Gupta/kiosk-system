#include "db.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <nlohmann/json.hpp>

using json = nlohmann::json;

namespace {

// Quotes a libpq connection-string value so spaces, quotes and backslashes in
// passwords etc. are passed through intact.
std::string quoteConnValue(const std::string& value) {
  std::string quoted = "'";
  for (char c : value) {
    if (c == '\'' || c == '\\') {
      quoted += '\\';
    }
    quoted += c;
  }
  quoted += '\'';
  return quoted;
}

void overrideFromEnv(const char* name, std::string& target) {
  if (const char* value = std::getenv(name); value != nullptr && *value != '\0') {
    target = value;
  }
}

// Accepts "5432" or 5432 for convenience.
std::string jsonString(const json& config, const char* key, const std::string& fallback) {
  auto it = config.find(key);
  if (it == config.end() || it->is_null()) {
    return fallback;
  }
  if (it->is_string()) {
    return it->get<std::string>();
  }
  return it->dump();
}

// Parses a pool size, keeping `fallback` for anything that is not a number
// from 1 to 64.
std::size_t parsePoolSize(const std::string& value, std::size_t fallback) {
  try {
    std::size_t consumed = 0;
    const long parsed = std::stol(value, &consumed);
    if (consumed == value.size() && parsed >= 1 && parsed <= 64) {
      return static_cast<std::size_t>(parsed);
    }
  } catch (const std::exception&) {
  }
  return fallback;
}

}  // namespace

DBConfig DBConfig::load() {
  const char* path = std::getenv("KIOSK_CONFIG");
  DBConfig config = loadFromFile(path != nullptr && *path != '\0' ? path : "config/config.json");
  config.applyEnvironment();
  return config;
}

DBConfig DBConfig::loadFromFile(const std::string& path) {
  DBConfig config;
  std::ifstream configFile(path);
  if (!configFile.is_open()) {
    return config;
  }

  json parsed;
  try {
    configFile >> parsed;
  } catch (const json::exception& e) {
    throw DBException("Invalid database config " + path + ": " + e.what());
  }

  config.dbName = jsonString(parsed, "database", config.dbName);
  config.host = jsonString(parsed, "host", config.host);
  config.port = jsonString(parsed, "port", config.port);
  config.username = jsonString(parsed, "username", config.username);
  config.password = jsonString(parsed, "password", config.password);
  config.poolSize = parsePoolSize(jsonString(parsed, "pool_size", ""), config.poolSize);
  return config;
}

void DBConfig::applyEnvironment() {
  overrideFromEnv("DB_NAME", dbName);
  overrideFromEnv("DB_HOST", host);
  overrideFromEnv("DB_PORT", port);
  overrideFromEnv("DB_USER", username);
  overrideFromEnv("DB_PASSWORD", password);
  std::string pool;
  overrideFromEnv("DB_POOL_SIZE", pool);
  if (!pool.empty()) {
    poolSize = parsePoolSize(pool, poolSize);
  }
}

std::string DBConfig::connectionString() const {
  return "host=" + quoteConnValue(host) + " port=" + quoteConnValue(port) +
         " dbname=" + quoteConnValue(dbName) + " user=" + quoteConnValue(username) +
         " password=" + quoteConnValue(password) + " connect_timeout=5";
}

DB::DB(DBConfig config) : config(std::move(config)) {
  const std::size_t size = std::max<std::size_t>(this->config.poolSize, 1);
  slots.resize(size);
  // Hand out slot 0 first so a lightly loaded server reuses one connection.
  for (std::size_t i = size; i > 0; --i) {
    freeSlots.push_back(i - 1);
  }
}

DB::~DB() {
  disconnect();
}

DB::Lease::~Lease() {
  if (db == nullptr) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(db->mutex);
    db->freeSlots.push_back(index);
  }
  db->slotReleased.notify_one();
}

DB::Lease DB::acquire() {
  std::unique_lock<std::mutex> lock(mutex);
  if (!slotReleased.wait_for(lock, kAcquireTimeout, [this] { return !freeSlots.empty(); })) {
    throw DBUnavailableException("Timed out waiting for a free database connection");
  }
  const std::size_t index = freeSlots.back();
  freeSlots.pop_back();
  return Lease(*this, index);
}

void DB::openIfClosed(std::unique_ptr<pqxx::connection>& conn) const {
  if (conn && conn->is_open()) {
    return;
  }
  try {
    conn = std::make_unique<pqxx::connection>(config.connectionString());
  } catch (const std::exception& e) {
    conn.reset();
    throw DBUnavailableException("Database connection error: " + std::string(e.what()));
  }
}

void DB::connect() {
  Lease lease = acquire();
  openIfClosed(lease.connection());
}

void DB::disconnect() {
  std::lock_guard<std::mutex> lock(mutex);
  for (std::size_t index : freeSlots) {
    if (slots[index] && slots[index]->is_open()) {
      slots[index]->close();
    }
    slots[index].reset();
  }
}

void DB::reconnect() {
  disconnect();
  connect();
}

bool DB::isConnected() const {
  std::lock_guard<std::mutex> lock(mutex);
  // Slots in use belong to other threads, so only idle ones are inspected.
  return std::any_of(freeSlots.begin(), freeSlots.end(), [this](std::size_t index) {
    return slots[index] != nullptr && slots[index]->is_open();
  });
}

bool DB::ping() {
  try {
    exec("SELECT 1");
    return true;
  } catch (const DBException&) {
    return false;
  }
}

pqxx::result DB::exec(std::string_view sql, const pqxx::params& params) {
  Lease lease = acquire();
  std::unique_ptr<pqxx::connection>& conn = lease.connection();

  // A broken connection is detected before the transaction commits, so it is
  // safe to reconnect and retry exactly once.
  for (int attempt = 0;; ++attempt) {
    openIfClosed(conn);
    try {
      pqxx::work txn(*conn);
      pqxx::result result = txn.exec(sql, params);
      txn.commit();
      return result;
    } catch (const pqxx::broken_connection& e) {
      conn.reset();
      if (attempt > 0) {
        throw DBUnavailableException("Database connection lost: " + std::string(e.what()));
      }
    } catch (const std::exception& e) {
      throw DBException("SQL execution error: " + std::string(e.what()));
    }
  }
}
