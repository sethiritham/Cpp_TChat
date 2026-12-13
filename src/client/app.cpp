#include "client/app.hpp"
#include "common/protocol.hpp"
#include "common/ui.hpp"
#include <algorithm>
#include <chrono>
#include <ios>
#include <thread>

SSL_CTX *ClientApp::init_client_ssl_context() {

  SSL_library_init();
  OpenSSL_add_all_algorithms();
  SSL_load_error_strings();

  const SSL_METHOD *method = TLS_client_method();
  SSL_CTX *ctx = SSL_CTX_new(method);

  if (!ctx) {
    ERR_print_errors_fp(stderr);
    exit(EXIT_FAILURE);
  }
  return ctx;
}

bool ClientApp::init_serveraddr() {
  std::string ip = read_server_ip();

  p_server_addr.sin_family = AF_INET;
  p_server_addr.sin_port = htons(PORT);

  if (inet_pton(AF_INET, ip.c_str(), &p_server_addr.sin_addr) != 1) {
    // Invalid address
    return false;
  }

  return true;
}

bool ClientApp::handle_establish_connection_status(
    EstablishConnectionStatus status) {
  switch (status) {
  case EstablishConnectionStatus::ConnectionFailed: {
    return false;
    break;
  }
  case EstablishConnectionStatus::HandshakeFailed: {
    return false;
    break;
  }
  case EstablishConnectionStatus::Established: {
    return true;
  }
  }
}

DisconnectStatus ClientApp::disconnect() {

  auto &connection = p_manager.connection;

  if (connection.fd < 0 && connection.ssl == nullptr) {
    p_state = SessionState::Disconnected;
    return DisconnectStatus::AlreadyDisconnected;
  }

  p_manager.close_connection();

  p_state = SessionState::Disconnected;

  return DisconnectStatus::Disconnected;
}

LoginAction ClientApp::handle_login_result(LoginResult result) {

  switch (result.status) {

  case LoginStatus::AuthenticationRejected:
    return LoginAction::RetryLogin;
    break;
  case LoginStatus::ConnectionLost:
    return LoginAction::RetryLogin;
    break;
  case LoginStatus::ProtocolError:
    return LoginAction::Abort;
    break;
  case LoginStatus::Success:
    p_state = SessionState::Connected;
    p_manager.connection.status = ConnectionStatus::Authenticated;

    p_username = result.username;
    p_token = result.token;

    return LoginAction::EnterChat;
    break;
  }
}

bool ClientApp::perform_login_action(LoginAction action) {

  while (true) {

    switch (action) {

    case LoginAction::EnterChat:
      if (init_chat())
        return true;
      return false;

    case LoginAction::Abort:
      disconnect();
      return false;

    case LoginAction::RetryLogin: {
      disconnect();
      EstablishConnectionStatus status =
          p_manager.establish_connection(ssl_ctx_, p_server_addr);

      if (!handle_establish_connection_status(status))
        return false;

      LoginResult result = login_client(&p_manager.connection);
      action = handle_login_result(result);
      continue;
    }
    }
  }
}

bool ClientApp::register_connection_events() {

  auto &connection = p_manager.connection;

  if (p_kq < 0 || connection.fd < 0 || !connection.ssl)
    return false;

  struct kevent ev{};

  EV_SET(&ev, connection.fd, EVFILT_READ, EV_ADD | EV_ENABLE, 0, 0, nullptr);

  if (kevent(p_kq, &ev, 1, nullptr, 0, nullptr) < 0) {

    std::cerr << "[KQUEUE] Failed to register READ event: " << strerror(errno)
              << '\n';

    return false;
  }

  bool needs_write =
      connection.read_waiting_for_write ||
      (!connection.tx_queue.empty() && !connection.write_waiting_for_read);

  if (needs_write) {

    EV_SET(&ev, connection.fd, EVFILT_WRITE, EV_ADD | EV_ENABLE, 0, 0, nullptr);

    if (kevent(p_kq, &ev, 1, nullptr, 0, nullptr) < 0) {

      std::cerr << "[KQUEUE] Failed to register WRITE event: "
                << strerror(errno) << '\n';

      return false;
    }
  }

  return true;
}

void ClientApp::enable_write_event() {
  struct kevent ev{};
  EV_SET(&ev, p_manager.connection.fd, EVFILT_WRITE, EV_ADD | EV_ENABLE, 0, 0,
         nullptr);
  kevent(p_kq, &ev, 1, nullptr, 0, nullptr);
}

void ClientApp::disable_write_event() {
  struct kevent ev{};
  EV_SET(&ev, p_manager.connection.fd, EVFILT_WRITE, EV_DELETE, 0, 0, nullptr);
  kevent(p_kq, &ev, 1, nullptr, 0, nullptr);
}

bool ClientApp::init_chat() {

  auto &connection = p_manager.connection;

  if (connection.fd < 0 || !connection.ssl)
    return false;

  if (connection.status != ConnectionStatus::Authenticated)
    return false;

  connection.last_server_activity = ClientConnection::Clock::now();

  if (!set_nonblocking(connection.fd))
    return false;

  if (!set_nonblocking(STDIN_FILENO))
    return false;

  p_kq = kqueue();

  if (p_kq < 0)
    return false;

  nodelay(inputWin, true);

  if (!register_connection_events()) {
    close(p_kq);
    p_kq = -1;
    return false;
  }

  struct kevent evs[2]{};

  EV_SET(&evs[0], STDIN_FILENO, EVFILT_READ, EV_ADD | EV_ENABLE, 0, 0, nullptr);

  EV_SET(&evs[1], CLIENT_TIMER_IDENT, EVFILT_TIMER, EV_ADD | EV_ENABLE,
         NOTE_SECONDS, 5, nullptr);

  if (kevent(p_kq, evs, 2, nullptr, 0, nullptr) < 0) {
    close(p_kq);
    p_kq = -1;
    return false;
  }

  p_event_list.resize(MAX_EVENTS);

  p_running = true;

  return true;
}
bool ClientApp::handle_process_stream_result(ProcessStreamResult result) {
  switch (result.status) {

  case ProcessStreamStatus::BufferEmpty:
  case ProcessStreamStatus::IncompletePacket:
    return true;

  case ProcessStreamStatus::InvalidProtocolError:
    print_message("Invalid server packet", PrintKind::Error);
    disconnect();
    return false;

  case ProcessStreamStatus::ReceivedPong:
    p_manager.connection.last_server_activity = ClientConnection::Clock::now();
    return true;

  case ProcessStreamStatus::PrintMessage:
    if (result.sender == "SERVER") {
      print_message(result.message, PrintKind::Admin);
    } else {

      print_message(result.message, PrintKind::Client, result.sender);
    }
    if (p_typing_until != std::chrono::steady_clock::time_point{})
      p_typing_until = std::chrono::steady_clock::now();
    return true;

  case ProcessStreamStatus::Presence: {
    const bool typing = result.message.rfind("typing|", 0) == 0;
    WINDOW *border = typing ? inputBorder : chatBorder;
    std::string title;

    if (typing) {
      title = "[ " + result.message.substr(7) + " is typing... ]";
      p_typing_until =
          std::chrono::steady_clock::now() + std::chrono::seconds(2);
    } else {
      std::string names =
          result.message.size() > 7 ? result.message.substr(7) : "";
      std::replace(names.begin(), names.end(), '|', ' ');
      title = "[ CHAT ROOM ]-[ online: " + names + " ]";
    }

    mvwhline(border, 0, 1, ACS_HLINE, screenWidth - 2);
    mvwaddnstr(border, 0, 1, title.c_str(), screenWidth - 2);
    wnoutrefresh(border);
    wnoutrefresh(inputWin);
    doupdate();
    break;
  }

  case ProcessStreamStatus::Acknowledgement:
    print_message(result.message, PrintKind::Server);
    return true;

  case ProcessStreamStatus::ErrorAck:
    print_message(result.message, PrintKind::Error);
    return true;
  }

  return false;
}

void ClientApp::handle_read_result(ReadResult result) {

  auto &connection = p_manager.connection;

  switch (result) {
  case ReadResult::DataReceived: {
    process_received_data();
    break;
  }
  case ReadResult::FatalError: {
    std::string error_msg = "Connection read failed!.";
    print_message(error_msg, PrintKind::Error);
    disconnect();
    return;
  }
  case ReadResult::WantRead: {
    break;
  }
  case ReadResult::WantWrite: {
    connection.read_waiting_for_write = true;
    enable_write_event();

    break;
  }
  case ReadResult::ConnectionClosed: {

    print_message("Connection to server lost.", PrintKind::Error);

    if (connection.status == ConnectionStatus::Authenticated &&
        !p_username.empty() && !p_token.empty()) {

      p_reconnect_requested = true;

    } else {
      p_running = false;
    }

    return;
  }

  case ReadResult::Ignored:
    return;
  }
}

void ClientApp::process_received_data() {

  auto &connection = p_manager.connection;

  while (true) {

    ProcessStreamResult result = process_data_stream(connection.rx_buffer);

    if (!handle_process_stream_result(result)) {
      return;
    }

    if (result.status == ProcessStreamStatus::BufferEmpty ||
        result.status == ProcessStreamStatus::IncompletePacket) {
      return;
    }
  }
}

void ClientApp::handle_flush_result(FlushResult result) {

  auto &connection = p_manager.connection;

  switch (result) {

  case FlushResult::QueueEmpty:

    if (connection.status == ConnectionStatus::Closing) {
      disconnect();
      return;
    }

    if (!connection.read_waiting_for_write)
      disable_write_event();

    return;

  case FlushResult::ReadWait:

    connection.write_waiting_for_read = true;
    disable_write_event();
    return;

  case FlushResult::WriteWait:

    enable_write_event();
    return;

  case FlushResult::FatalError:

    disconnect();
    p_running = false;
    return;
  }
}

bool ClientApp::server_heartbeat_expired() {

  auto &connection = p_manager.connection;

  auto now = ClientConnection::Clock::now();

  if (now - connection.last_server_activity >= std::chrono::seconds(10)) {
    print_message("Server heartbeat timeout.", PrintKind::Error);
    p_reconnect_requested = true;
    return true;
  }

  return false;
}

bool ClientApp::attempt_reconnect() {

  if (p_manager.establish_connection(ssl_ctx_, p_server_addr) !=
      EstablishConnectionStatus::Established) {
    return false;
  }

  ReconnectStatus status =
      reconnect_client(&p_manager.connection, p_username, p_token);

  if (status != ReconnectStatus::Success) {
    return false;
  }

  if (!set_nonblocking(p_manager.connection.fd)) {
    return false;
  }

  if (!register_connection_events()) {
    return false;
  }

  p_manager.connection.last_server_activity = ClientConnection::Clock::now();

  return true;
}

bool ClientApp::begin_reconnect() {

  using Clock = std::chrono::steady_clock;

  constexpr auto RECONNECT_TIMEOUT = std::chrono::seconds(60);
  constexpr auto RETRY_INTERVAL = std::chrono::seconds(2);

  const auto deadline = Clock::now() + RECONNECT_TIMEOUT;

  int old_fd = p_manager.connection.fd;

  if (old_fd >= 0) {
    unregister_connection_events(old_fd);
  }

  p_manager.close_connection();

  while (Clock::now() < deadline) {

    if (attempt_reconnect()) {
      return true;
    }

    int failed_fd = p_manager.connection.fd;

    if (failed_fd >= 0) {
      unregister_connection_events(failed_fd);
    }

    p_manager.close_connection();

    auto remaining = deadline - Clock::now();

    auto retry_delay =
        std::chrono::duration_cast<Clock::duration>(RETRY_INTERVAL);

    if (remaining > Clock::duration::zero()) {
      std::this_thread::sleep_for(std::min(retry_delay, remaining));
    }
  }

  return false;
}

void ClientApp::unregister_connection_events(int fd) {

  if (p_kq < 0 || fd < 0)
    return;

  struct kevent ev{};

  EV_SET(&ev, fd, EVFILT_READ, EV_DELETE, 0, 0, nullptr);
  kevent(p_kq, &ev, 1, nullptr, 0, nullptr);

  EV_SET(&ev, fd, EVFILT_WRITE, EV_DELETE, 0, 0, nullptr);
  kevent(p_kq, &ev, 1, nullptr, 0, nullptr);
}

void ClientApp::handle_timer_event() {

  auto &connection = p_manager.connection;

  if (p_typing_until != std::chrono::steady_clock::time_point{} &&
      std::chrono::steady_clock::now() >= p_typing_until) {
    mvwhline(inputBorder, 0, 1, ACS_HLINE, screenWidth - 2);
    mvwaddstr(inputBorder, 0, 1, "[ MESSAGE ]");
    wnoutrefresh(inputBorder);
    wnoutrefresh(inputWin);
    doupdate();
    p_typing_until = {};
  }

  if (server_heartbeat_expired()) {
    return;
  }

  auto ping = create_packet_stream(PacketType::Ping, "");

  bool was_empty = connection.tx_queue.empty();

  queue_write(&connection, ping);

  if (was_empty)
    enable_write_event();
}

void ClientApp::read_event() {
  auto &connection = p_manager.connection;

  if (connection.read_waiting_for_write && connection.write_waiting_for_read) {
    // Invalid state: clean up or report the internal error.
    return;
  }

  if (connection.read_waiting_for_write) {
    return;
  }

  if (connection.write_waiting_for_read) {
    connection.write_waiting_for_read = false;

    FlushResult result = flush_write(&connection);
    handle_flush_result(result);
    return;
  }

  ReadResult result = handle_read(&connection);
  handle_read_result(result);
}

void ClientApp::write_event() {

  auto &connection = p_manager.connection;

  if (connection.read_waiting_for_write && connection.write_waiting_for_read) {
    // Invalid state: clean up or report the internal error.
    return;
  }

  if (connection.write_waiting_for_read) {
    return;
  }

  if (connection.read_waiting_for_write) {
    connection.read_waiting_for_write = false;

    ReadResult result = handle_read(&connection);
    handle_read_result(result);
    return;
  }

  FlushResult result = flush_write(&connection);
  handle_flush_result(result);
}

void ClientApp::handle_console_input_result(ConsoleInputResult result) {
  switch (result.status) {
  case ConsoleInputStatus::Message: {

    auto &connection = p_manager.connection;
    auto broad_pkt = create_packet_stream(PacketType::Message, result.buffer);

    bool was_empty = connection.tx_queue.empty();

    queue_write(&connection, broad_pkt);

    if (was_empty)
      enable_write_event();

    print_message(result.buffer, PrintKind::Self);

    return;
  }
  case ConsoleInputStatus::InvalidCommand: {
    std::string err_msg = "Invalid Command! : <" + result.buffer + ">";
    print_message(err_msg, PrintKind::Error);
    return;
  }
  case ConsoleInputStatus::Quit: {
    std::string quit_msg = "Quitting...";
    print_message(quit_msg, PrintKind::System);
    p_running = false;
    return;
  }
  case ConsoleInputStatus::NoInput: {
    const auto now = std::chrono::steady_clock::now();
    if (!result.buffer.empty() && result.buffer.front() != '/' &&
        now - p_last_typing_sent >= std::chrono::seconds(1)) {
      queue_write(&p_manager.connection,
                  create_packet_stream(PacketType::Presence, "typing"));
      enable_write_event();
      p_last_typing_sent = now;
    }
    return;
  }
  }
}

void ClientApp::console_write_event() {

  ConsoleInputResult result = read_console_input(console_input_buffer_);
  handle_console_input_result(result);
}

bool ClientApp::handle_register_status(RegisterStatus status) {

  switch (status) {

  case RegisterStatus::Registered:
    return true;

  case RegisterStatus::UserAlreadyExists:
    print_message("Username already exists.", PrintKind::Error);
    break;

  case RegisterStatus::SQLErr:
    print_message("Server database error.", PrintKind::Error);
    break;

  case RegisterStatus::ProtocolError:
    print_message("Invalid server response.", PrintKind::Error);
    break;

  case RegisterStatus::ConnectionLost:
    print_message("Connection lost during registration.", PrintKind::Error);
    break;
  }

  disconnect();
  return false;
}

bool ClientApp::initialize() {

  setupNcurses();

  signal(SIGPIPE, SIG_IGN);

  ssl_ctx_ = init_client_ssl_context();

  if (!ssl_ctx_) {
    return false;
  }

  if (!init_serveraddr()) {
    return false;
  }

  EstablishConnectionStatus status =
      p_manager.establish_connection(ssl_ctx_, p_server_addr);

  if (!handle_establish_connection_status(status)) {
    return false;
  }

  printw("REEGISTER OR LOGIN\n");
  printw("1 - REGISTER\n2 - LOGIN\n");

  refresh();

  int ch;
  ch = getch();

  if (ch == '1' || ch == 'r' || ch == 'R') {

    RegisterStatus status = register_client(&p_manager.connection);
    if (!handle_register_status(status)) {

      return false;
    }
  }

  LoginResult result = login_client(&p_manager.connection);

  cleanupNcurses();
  setupNcurses();

  LoginAction action = handle_login_result(result);

  return perform_login_action(action);
}

void ClientApp::run() {
  while (p_running) {
    const timespec tick{0, 200'000'000}; // 200 ms
    int nevents =
        kevent(p_kq, nullptr, 0, p_event_list.data(), MAX_EVENTS, &tick);
    if (nevents < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    for (int i = 0; i < nevents; ++i) {
      int current_fd = static_cast<int>(p_event_list[i].ident);

      if (p_event_list[i].filter == EVFILT_TIMER &&
          current_fd == CLIENT_TIMER_IDENT) {
        handle_timer_event();
      }
      if (current_fd == STDIN_FILENO) {
        console_write_event();
      } else if (p_event_list[i].filter == EVFILT_READ) {
        read_event();
      } else if (p_event_list[i].filter == EVFILT_WRITE) {
        write_event();
      }

      if (p_reconnect_requested)
        break;
    }

    if (p_reconnect_requested) {
      p_reconnect_requested = false;

      if (!begin_reconnect()) {
        print_message("Unable to reconnect to server.", PrintKind::Error);
        p_running = false;
      }
    }

    if (p_typing_until != std::chrono::steady_clock::time_point{} &&
        std::chrono::steady_clock::now() >= p_typing_until) {
      mvwhline(inputBorder, 0, 1, ACS_HLINE, screenWidth - 2);
      mvwaddstr(inputBorder, 0, 1, "[ MESSAGE ]");
      wnoutrefresh(inputBorder);
      wnoutrefresh(inputWin);
      doupdate();
      p_typing_until = {};
    }
  }
}

void ClientApp::end() {

  p_running = false;

  if (p_kq >= 0) {
    close(p_kq);
    p_kq = -1;
  }

  disconnect();

  if (ssl_ctx_) {
    SSL_CTX_free(ssl_ctx_);
    ssl_ctx_ = nullptr;
  }

  cleanupNcurses();
}

ClientApp::ClientApp() {}

ClientApp::~ClientApp() { end(); }
