#pragma once

#include <cstdint>
#include <sqlite3.h>
#include <string>

inline constexpr const char *USER_DATABASE_PATH = "database/user_pass.db";
inline constexpr std::int64_t SESSION_TTL_SECONDS = 60;

struct StoredSession {
  std::string token_hash;
  std::int64_t expires_at = 0;
};

enum class SessionLookupStatus { QueryFailed, SessionNotFound, Found };

int exec_sql(const std::string &sql_cmnd, sqlite3 *DB);

bool create_user_database();
bool create_session_table();

bool upsert_session(const std::string &username, const std::string &token_hash,
                    std::int64_t created_at, std::int64_t expires_at);

SessionLookupStatus find_session(const std::string &username,
                                 StoredSession &session);

bool delete_session(const std::string &username);

bool delete_expired_sessions(std::int64_t now);
