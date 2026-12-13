# Cpp_TChat

An encrypted chat system written in C++17: a non-blocking TLS server with a custom binary protocol, a terminal (ncurses) client and a web client.

![Terminal and web clients chatting](docs/demo.gif)

## Features

- TLS connections served by a single-threaded `kqueue` event loop
- Accounts with bcrypt password hashes in SQLite
- Sessions that survive a server restart (60 s window) with automatic client reconnect
- Token-bucket rate limiting against message floods
- Online list, typing indicators, join and leave notices
- Admin broadcast and kick from the server console
- Web client for desktop and mobile

## Architecture

```mermaid
flowchart LR
    T[Terminal client] -- "TLS, binary protocol :8080" --> S[C++ server]
    B[Browser] -- "WSS, JSON :3000" --> N[Node bridge]
    N -- "TLS, binary protocol :8080" --> S
    S --> D[(SQLite)]
```

Every packet has a 12-byte header (magic, version, type, sequence ID, payload length) followed by the payload.

## Getting started

Requires **macOS** (the server and client use `kqueue`), Xcode Command Line Tools, OpenSSL 3 and Node.js.

```bash
brew install openssl@3 node
git clone https://github.com/sethiritham/Cpp_TChat.git
cd Cpp_TChat
make

# self-signed certificate, needed once
openssl req -x509 -newkey rsa:2048 -nodes -days 365 -subj "/CN=localhost" \
  -keyout server.key -out server.crt
```

Run each of these from the project root, in separate terminals:

```bash
./build/server                          # server
./build/client                          # terminal client
cd web && npm install && npm start      # web client
```

The bridge prints the URL to open. Other devices on the same network can use it too; accept the certificate warning. Terminal clients on other machines enter the server's IP at the prompt.

| Command | Where | Action |
| --- | --- | --- |
| `/quit` | client or server | Exit |
| `/kick <user>` | server | Disconnect a user |

![Web client on a phone](docs/web.png)

## Session recovery

The server stores only a SHA-256 hash of each session token, with an expiry that is renewed while the client is connected. After a crash or restart, a client presents its token and resumes without logging in again.

![Client reconnecting after a server restart](docs/reconnect.gif)

## Engineering notes

- **Framing:** TCP is a byte stream, so each read may hold part of a packet or several. The server buffers input and processes every complete packet.
- **TLS buffering:** OpenSSL can hold decrypted bytes that `kqueue` cannot see, so reads check `SSL_pending`.
- **Partial writes:** each connection has a send queue and offset, and waits for read or write readiness as OpenSSL asks.

## Limitations

- The terminal client does not verify the server's certificate, so it is open to man-in-the-middle attacks.
- The TLS handshake is blocking: one stalled client can delay everyone.
- No message history or file transfer.
- Not ready for exposure to the public internet.

## License

[MIT](LICENSE)
