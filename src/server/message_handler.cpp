#include "server/message_handler.hpp"
#include "common/protocol.hpp"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

HandshakeResult process_handshake_packet(std::vector<uint8_t> &rx_buffer) {

  PacketHeader header{};
  HandshakeResult result{};
  result.request.kind = HandshakeKind::Error;

  if (rx_buffer.size() < sizeof(PacketHeader)) {
    result.status = HandshakeStreamStatus::IncompletePacket;
    return result;
  }

  std::memcpy(&header, rx_buffer.data(), sizeof(PacketHeader));

  const uint16_t magic = ntohs(header.magic);
  const uint8_t packet_type = static_cast<uint8_t>(header.type);
  const uint32_t payload_length = ntohl(header.payload_length);

  const size_t total_size = sizeof(PacketHeader) + payload_length;

  if (magic != PROTOCOL_KEY) {
    result.status = HandshakeStreamStatus::InvalidProtocolError;
    return result;
  }

  if (total_size > MAX_HANDSHAKE_PAYLOAD || payload_length == 0) {
    result.status = HandshakeStreamStatus::InvalidAuthPacket;
    return result;
  }

  if (rx_buffer.size() < total_size) {
    result.status = HandshakeStreamStatus::IncompletePacket;
    return result;
  }

  // Construct a length-aware string instead of using char[512].
  std::string message(
      reinterpret_cast<const char *>(rx_buffer.data() + sizeof(PacketHeader)),
      payload_length);

  rx_buffer.erase(rx_buffer.begin(), rx_buffer.begin() + total_size);

  size_t delimiter = message.find('|');

  if (delimiter == std::string::npos) {

    result.status = HandshakeStreamStatus::InvalidAuthPacket;
    return result;
  }

  std::string username = message.substr(0, delimiter);
  std::string password = message.substr(delimiter + 1);

  switch (static_cast<PacketType>(packet_type)) {

  case PacketType::Login:
    result.request.kind = HandshakeKind::Login;
    result.request.username = username;
    result.request.password = password;
    result.status = HandshakeStreamStatus::ValidAuthPacket;
    break;

  case PacketType::Reconnnect:
    result.request.kind = HandshakeKind::Reconnect;
    result.request.username = username;
    result.request.token = password;
    result.status = HandshakeStreamStatus::ValidAuthPacket;
    break;

  case PacketType::Register:
    result.request.kind = HandshakeKind::Register;
    result.request.username = username;
    result.request.password = password;
    result.status = HandshakeStreamStatus::ValidAuthPacket;
    break;

  default:
    result.request.kind = HandshakeKind::Error;
    result.status = HandshakeStreamStatus::InvalidAuthPacket;
    break;
  }

  return result;
}
/**
 * @brief Processes the receive buffer of the client session and broadcasts it
 * after packetizing it
 *
 * @param session session from whom server received the data
 */
ProcessStreamResult process_client_stream(std::vector<uint8_t> &rx_buffer,
                                          std::string &message) {

  while (rx_buffer.size() >= sizeof(PacketHeader)) {
    PacketHeader header;

    std::memcpy(&header, rx_buffer.data(), sizeof(PacketHeader));

    if (ntohs(header.magic) != PROTOCOL_KEY) {
      return ProcessStreamResult::InvalidProtocolError;
    }

    PacketType type = static_cast<PacketType>(header.type);
    uint32_t payload_len = ntohl(header.payload_length);
    size_t total_size = sizeof(PacketHeader) + payload_len;

    if (payload_len > MAX_MESSAGE_PAYLOAD_SIZE)
      return ProcessStreamResult::InvalidProtocolError;

    if (rx_buffer.size() < total_size) {
      return ProcessStreamResult::IncompletePacket;
    }

    std::string payload(rx_buffer.begin() + sizeof(PacketHeader),
                        rx_buffer.begin() + total_size);

    rx_buffer.erase(rx_buffer.begin(), rx_buffer.begin() + total_size);

    switch (type) {

    case PacketType::Message:
      message = payload;
      return ProcessStreamResult::PrintMessage;

    case PacketType::Command:
      if (payload == "/quit") {
        return ProcessStreamResult::DisconnectClient;
      }
      break;

    case PacketType::Presence:
      if (payload == "typing")
        return ProcessStreamResult::Typing;
      break;

    case PacketType::Ping:
      return ProcessStreamResult::SendPong;

    default:
      break;
    }
  }

  return ProcessStreamResult::ProcessComplete;
}
