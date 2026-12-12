#include <cstddef>
#include <string>

enum class RegisterClientStatus {
  UnableToOpenDatabase,
  UsernameExists,
  ExecFailed,
  ClientRegistered,
  UnknownError
};

enum class VerifyClientStatus {
  ExecFailed,
  UserNotFound,
  NotAuthorized,
  Authorized
};

enum class VerifySessionStatus {
  ExecFailed,
  SessionNotFound,
  Verified,
  NotVerifed
};

VerifyClientStatus verify_client(const std::string &username,
                                 const std::string &password);

RegisterClientStatus register_client(const std::string &name,
                                     const std::string &pass);

VerifySessionStatus verify_session(const std::string &name,
                                   const std::string &token);
