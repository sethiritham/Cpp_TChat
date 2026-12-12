#include "server/sql_helper.hpp"
#include <cstdio>
#include <filesystem>
#include <iostream>

int exec_sql(const std::string &sql_cmnd, sqlite3 *DB) {
  int exit;

  char *error_msg;
  exit = sqlite3_exec(DB, sql_cmnd.c_str(), NULL, 0, &error_msg);

  if (exit != SQLITE_OK) {
    std::cerr << "SQL Error: " << error_msg << std::endl;
    sqlite3_free(error_msg);
    return -1;
  } else {
    return 0;
  }
}

bool create_user_database() {

  std::error_code ec;

  std::filesystem::create_directories("database", ec);

  if (ec) {
    return false;
  }

  sqlite3 *DB = nullptr;

  int result = sqlite3_open(USER_DATABASE_PATH, &DB);

  if (result != SQLITE_OK) {

    if (DB)
      sqlite3_close(DB);

    return false;
  }

  const char *sql = R"(
        CREATE TABLE IF NOT EXISTS users (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            username TEXT NOT NULL UNIQUE,
            password_hash TEXT NOT NULL
        );
    )";

  char *error_message = nullptr;

  result = sqlite3_exec(DB, sql, nullptr, nullptr, &error_message);

  if (result != SQLITE_OK) {

    sqlite3_free(error_message);
    sqlite3_close(DB);

    return false;
  }

  sqlite3_close(DB);

  return true;
}

// Call after create_user_database(), which creates the database directory.
bool create_session_table() {
  sqlite3 *DB = nullptr;

  if (sqlite3_open(USER_DATABASE_PATH, &DB) != SQLITE_OK) {
    sqlite3_close(DB);
    return false;
  }

  const char *sql = R"(
        CREATE TABLE IF NOT EXISTS sessions (
            username TEXT PRIMARY KEY,
            token_hash BLOB NOT NULL,
            created_at INTEGER NOT NULL,
            expires_at INTEGER NOT NULL
        );
    )";

  const bool ok = exec_sql(sql, DB) == 0;
  sqlite3_close(DB);
  return ok;
}

// Inserts a session, or replaces the token and expiry of an existing one.
bool upsert_session(const std::string &username, const std::string &token_hash,
                    std::int64_t created_at, std::int64_t expires_at) {
  sqlite3 *DB = nullptr;
  sqlite3_stmt *stmt = nullptr;
  bool ok = false;

  const char *sql = R"(
        INSERT INTO sessions (username, token_hash, created_at, expires_at)
        VALUES (?, ?, ?, ?)
        ON CONFLICT(username) DO UPDATE SET
            token_hash = excluded.token_hash,
            expires_at = excluded.expires_at;
    )";

  if (sqlite3_open(USER_DATABASE_PATH, &DB) == SQLITE_OK &&
      sqlite3_prepare_v2(DB, sql, -1, &stmt, nullptr) == SQLITE_OK) {
    sqlite3_bind_text(stmt, 1, username.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_blob(stmt, 2, token_hash.data(),
                      static_cast<int>(token_hash.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, created_at);
    sqlite3_bind_int64(stmt, 4, expires_at);
    ok = sqlite3_step(stmt) == SQLITE_DONE;
  }

  sqlite3_finalize(stmt);
  sqlite3_close(DB);
  return ok;
}

SessionLookupStatus find_session(const std::string &username,
                                 StoredSession &session) {
  sqlite3 *DB = nullptr;
  sqlite3_stmt *stmt = nullptr;
  SessionLookupStatus status = SessionLookupStatus::QueryFailed;

  const char *sql =
      "SELECT token_hash, expires_at FROM sessions WHERE username = ?;";

  if (sqlite3_open(USER_DATABASE_PATH, &DB) == SQLITE_OK &&
      sqlite3_prepare_v2(DB, sql, -1, &stmt, nullptr) == SQLITE_OK) {
    sqlite3_bind_text(stmt, 1, username.c_str(), -1, SQLITE_TRANSIENT);

    const int rc = sqlite3_step(stmt);

    if (rc == SQLITE_ROW) {
      const void *blob = sqlite3_column_blob(stmt, 0);
      const int size = sqlite3_column_bytes(stmt, 0);
      session.token_hash.assign(static_cast<const char *>(blob), size);
      session.expires_at = sqlite3_column_int64(stmt, 1);
      status = SessionLookupStatus::Found;
    } else if (rc == SQLITE_DONE) {
      status = SessionLookupStatus::SessionNotFound;
    }
  }

  sqlite3_finalize(stmt);
  sqlite3_close(DB);
  return status;
}

bool delete_session(const std::string &username) {
  sqlite3 *DB = nullptr;
  sqlite3_stmt *stmt = nullptr;
  bool ok = false;

  const char *sql = "DELETE FROM sessions WHERE username = ?;";

  if (sqlite3_open(USER_DATABASE_PATH, &DB) == SQLITE_OK &&
      sqlite3_prepare_v2(DB, sql, -1, &stmt, nullptr) == SQLITE_OK) {
    sqlite3_bind_text(stmt, 1, username.c_str(), -1, SQLITE_TRANSIENT);
    ok = sqlite3_step(stmt) == SQLITE_DONE;
  }

  sqlite3_finalize(stmt);
  sqlite3_close(DB);
  return ok;
}

bool delete_expired_sessions(std::int64_t now) {
  sqlite3 *DB = nullptr;
  sqlite3_stmt *stmt = nullptr;
  bool ok = false;

  const char *sql = "DELETE FROM sessions WHERE expires_at <= ?;";

  if (sqlite3_open(USER_DATABASE_PATH, &DB) == SQLITE_OK &&
      sqlite3_prepare_v2(DB, sql, -1, &stmt, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(stmt, 1, now);
    ok = sqlite3_step(stmt) == SQLITE_DONE;
  }

  sqlite3_finalize(stmt);
  sqlite3_close(DB);
  return ok;
}
