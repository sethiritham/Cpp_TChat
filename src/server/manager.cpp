#include "server/manager.hpp"
#include "common/network.hpp"
#include "common/protocol.hpp"
#include "common/ui.hpp"
#include "server/io.hpp"
#include <chrono>
#include <ctime>
#include <functional>
#include <ios>
#include <iostream>
#include <string>
#include <vector>

AcceptClientStatus ClientManager::accept_client(int server_fd, SSL_CTX *ssl_ctx,
                                                int kq) {

  if (ssl_ctx == nullptr) {
    return AcceptClientStatus::FailedHandshake;
  }

  sockaddr_in client_addr{};
  socklen_t len = sizeof(client_addr);

  int client_fd =
      accept(server_fd, reinterpret_cast<sockaddr *>(&client_addr), &len);

  if (client_fd < 0) {
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      return AcceptClientStatus::NoPendingConnection;
    }

    perror("accept");
    return AcceptClientStatus::FailedHandshake;
  }

  set_blocking(client_fd);

  SSL *ssl = SSL_new(ssl_ctx);

  if (ssl == nullptr) {
    close(client_fd);
    return AcceptClientStatus::FailedHandshake;
  }

  if (SSL_set_fd(ssl, client_fd) != 1) {
    SSL_free(ssl);
    close(client_fd);
  }

  if (SSL_accept(ssl) != 1) {
    ERR_print_errors_fp(stderr);
    SSL_free(ssl);
    close(client_fd);
    return AcceptClientStatus::FailedHandshake;
  }

  set_nonblocking(client_fd);

  auto [it, inserted] = connections_.try_emplace(client_fd, client_fd, ssl);

  if (!inserted) {
    SSL_free(ssl);
    close(client_fd);
    return AcceptClientStatus::FailedHandshake;
  }

  struct kevent ev{};
  EV_SET(&ev, client_fd, EVFILT_READ, EV_ADD | EV_ENABLE, 0, 0, nullptr);

  if (kevent(kq, &ev, 1, nullptr, 0, nullptr) == -1) {
    it->second.ssl = nullptr;
    SSL_free(ssl);
    close(client_fd);
    connections_.erase(it);
    return AcceptClientStatus::FailedHandshake;
  }

  return AcceptClientStatus::AcceptedClient;
}

DisconnectStatus ClientManager::disconnect(ClientConnection *connection) {
  if (!connection) {
    return DisconnectStatus::ClientNotFound;
  }

  auto it = connections_.find(connection->fd);

  if (it == connections_.end() || &it->second != connection) {
    return DisconnectStatus::ClientNotFound;
  }

  std::string left_username;

  for (auto &[username, session] : sessions_) {
    if (session.connection == connection) {
      session.connection = nullptr;
      left_username = username;

      if (session.state == SessionState::Connected ||
          session.state == SessionState::Reconnected) {
        session.state = SessionState::Disconnected;
        session.disconnected_at = ClientSession::Clock::now();
        const std::int64_t now = std::time(nullptr);
        upsert_session(username, session.token, now, now + SESSION_TTL_SECONDS);
      }

      break;
    }
  }

  int fd = it->first;
  SSL *ssl = it->second.ssl;

  it->second.ssl = nullptr;

  if (ssl) {
    SSL_free(ssl);
  }

  close(fd);

  connections_.erase(it);

  if (!left_username.empty()) {
    const std::string text = left_username + " has left the chat!";
    auto packet = create_packet_stream(PacketType::Message, "S|" + text);

    for (int other_fd : broadcast(-1, packet, *this)) {
      struct kevent ev{};
      EV_SET(&ev, other_fd, EVFILT_WRITE, EV_ADD | EV_ENABLE, 0, 0, nullptr);
      kevent(kq_, &ev, 1, nullptr, 0, nullptr);
    }

    print_message(text, PrintKind::Server);
  }

  return DisconnectStatus::Disconnected;
}

RemoveSessionStatus ClientManager::remove_session(const std::string &username) {

  auto it = sessions_.find(username);
  if (it == sessions_.end())
    return RemoveSessionStatus::SessionNotFound;

  ClientSession session = it->second;

  if (session.connection != nullptr) {
    return RemoveSessionStatus::SessionStillConnected;
  }

  switch (session.state) {
  case SessionState::Disconnected:
  case SessionState::Kicked:
  case SessionState::Expired:
    break;

  case SessionState::Connected:
  case SessionState::Reconnected:
    return RemoveSessionStatus::InvalidState;
  }

  sessions_.erase(session.username);

  return RemoveSessionStatus::Removed;
}

KickStatus ClientManager::kick(const std::string &username) {

  auto it = sessions_.find(username);

  if (it == sessions_.end()) {
    return KickStatus::ClientNotFound;
  }

  ClientSession &session = it->second;
  session.state = SessionState::Kicked;
  delete_session(username);

  if (session.connection) {
    DisconnectStatus status = disconnect(session.connection);

    if (status != DisconnectStatus::Disconnected) {
      return KickStatus::ClientNotFound;
    }
  }

  return KickStatus::Kicked;
}

void ClientManager::pong(ClientConnection *connection) {
  connection->last_seen = ClientConnection::Clock::now();

  std::vector<uint8_t> pong_packet = create_packet_stream(PacketType::Pong, "");
  queue_write(connection, pong_packet);
}

ClientSession *
ClientManager::find_sesssion_from_connection(ClientConnection *connection) {
  for (auto &[username, session] : sessions_) {
    if (session.connection == connection) {
      return &session;
    }
  }

  return nullptr;
}

bool ClientManager::reconnect_client(std::string username,
                                     ClientConnection *connection) {

  auto it = connections_.find(connection->fd);

  auto sess_it = sessions_.find(username);

  if (sess_it == sessions_.end() || it == connections_.end()) {
    return false;
  }

  ClientSession &session = sess_it->second;

  if (session.state != SessionState::Disconnected) {
    return false;
  }

  session.connection = connection;
  session.state = SessionState::Reconnected;
  session.disconnected_at = {};

  connection->status = ConnectionStatus::Authenticated;
  connection->last_seen = ClientConnection::Clock::now();

  return true;
}

void ClientManager::mark_timed_out_connections() {
  using Clock = std::chrono::steady_clock;
  std::vector<int> timed_out_fds;

  for (auto &[fd, connection] : connections_) {

    const auto age =
        std::chrono::duration<double>(Clock::now() - connection.last_seen)
            .count();

    if (connection.status == ConnectionStatus::Closing ||
        connection.status == ConnectionStatus::AwaitingAuth)
      continue;

    if (Clock::now() - connection.last_seen >= std::chrono::seconds(10)) {
      connection.status = ConnectionStatus::Closing;
    }
  }
}

void ClientManager::remove_timed_out_connections() {
  for (auto it = connections_.begin(); it != connections_.end();) {

    auto current = it++;

    if (current->second.status == ConnectionStatus::AwaitingAuth)
      continue;

    if (current->second.status == ConnectionStatus::Closing &&
        current->second.tx_queue.empty()) {

      disconnect(&current->second);
    }
  }
}

void ClientManager::mark_expired_sessions() {
  const std::int64_t wall_now = std::time(nullptr);
  const auto now = ClientConnection::Clock::now();
  constexpr auto grace_period = std::chrono::seconds(SESSION_TTL_SECONDS);

  delete_expired_sessions(wall_now);

  for (auto &[username, session] : sessions_) {
    if (session.state == SessionState::Connected ||
        session.state == SessionState::Reconnected) {
      upsert_session(username, session.token, wall_now,
                     wall_now + SESSION_TTL_SECONDS);
      continue;
    }

    if (session.state != SessionState::Disconnected) {
      continue;
    }

    if (session.connection != nullptr) {
      continue;
    }

    if (now - session.disconnected_at >= grace_period) {
      session.state = SessionState::Expired;
    }
  }
}

void ClientManager::remove_expired_sessions() {
  std::vector<std::string> expired_usernames;

  for (const auto &[username, session] : sessions_) {
    if (session.state == SessionState::Expired) {
      expired_usernames.push_back(username);
    }
  }

  for (const auto &username : expired_usernames) {
    RemoveSessionStatus status = remove_session(username);
  }
}

bool ClientManager::verify_session(const std::string &username,
                                   const std::string &token) {
  unsigned char digest[SHA256_DIGEST_LENGTH];
  SHA256(reinterpret_cast<const unsigned char *>(token.data()), token.size(),
         digest);
  const std::string hash(reinterpret_cast<const char *>(digest),
                         sizeof(digest));

  auto it = sessions_.find(username);
  if (it != sessions_.end())
    return it->second.token == hash;

  StoredSession stored;
  if (find_session(username, stored) != SessionLookupStatus::Found ||
      stored.expires_at <= std::time(nullptr) || stored.token_hash != hash)
    return false;

  ClientSession session;
  session.username = username;
  session.token = hash;
  session.connection = nullptr;
  session.state = SessionState::Disconnected;
  session.disconnected_at = ClientSession::Clock::now();

  add_session(session);
  return true;
}

void ClientManager::for_each_connection(
    const std::function<void(int, ClientConnection &)> &callback) {
  for (auto &[fd, connection] : connections_) {
    callback(fd, connection);
  }
}

ClientConnection *ClientManager::find_connection(int fd) {
  auto it = connections_.find(fd);

  if (it != connections_.end())
    return &it->second;

  return nullptr;
}

void ClientManager::add_session(ClientSession session) {
  sessions_[session.username] = session;

  const std::int64_t now = std::time(nullptr);
  if (!upsert_session(session.username, session.token, now,
                      now + SESSION_TTL_SECONDS)) {
    print_message("Could not persist session for " + session.username,
                  PrintKind::Error);
  }
}
