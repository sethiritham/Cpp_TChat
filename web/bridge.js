// Browser <-- WebSocket + JSON --> this bridge <-- TLS + binary packets --> C++ server
const https = require("https");
const os = require("os");
const fs = require("fs");
const path = require("path");
const tls = require("tls");
const { isIPv4 } = require("net");
const { WebSocketServer } = require("ws");

const HOST = process.env.HOST || "0.0.0.0"; // all interfaces, so other devices can connect
const ca = fs.readFileSync(path.join(__dirname, "..", "server.crt"));
// HTTPS for browsers, so passwords are not sent in plaintext over the network
const web = {
  cert: fs.readFileSync(process.env.WEB_CERT || path.join(__dirname, "..", "server.crt")),
  key: fs.readFileSync(process.env.WEB_KEY || path.join(__dirname, "..", "server.key")),
};

// Mirrors PacketType and PacketHeader in common/protocol.hpp
const T = { message: 0x02, ack: 0x04, presence: 0x05, ping: 0x07,
            login: 0x08, register: 0x09, reconnect: 0x0a };

function packet(type, payload = "") {
  const body = Buffer.from(payload);
  const head = Buffer.alloc(12);
  head.writeUInt16BE(0x4354, 0); // magic; byte 2 (version) stays 0
  head.writeUInt8(type, 3);
  head.writeUInt32BE(1, 4);
  head.writeUInt32BE(body.length, 8);
  return Buffer.concat([head, body]);
}

const server = https.createServer(web, (req, res) => {
  if (req.url !== "/") return res.writeHead(404).end();
  res.writeHead(200, { "Content-Type": "text/html; charset=utf-8" });
  fs.createReadStream(path.join(__dirname, "index.html")).pipe(res);
});

const wss = new WebSocketServer({
  server,
  maxPayload: 4096,
  verifyClient: ({ origin, req }) => origin === `https://${req.headers.host}`,
});

wss.on("connection", (ws) => {
  let chat = null, ping = null, auth = null, authed = false;
  let rx = Buffer.alloc(0);
  const send = (msg) => ws.readyState === ws.OPEN && ws.send(JSON.stringify(msg));

  ws.on("message", (raw) => {
    let m;
    try { m = JSON.parse(raw); } catch { return ws.close(); }
    if (!m) return ws.close();

    if (!chat) {
      const type = { login: T.login, register: T.register, resume: T.reconnect }[m.type];
      const secret = m.type === "resume" ? m.token : m.password;
      if (!type || typeof m.user !== "string" || !m.user || m.user.includes("|") || !secret)
        return ws.close();
      const host = m.host || "127.0.0.1";
      if (!isIPv4(host)) return ws.close();

      auth = m;
      // Only server.crt is trusted; the hostname check is skipped for the self-signed cert
      chat = tls.connect(
        { host, port: 8080, ca, checkServerIdentity: () => undefined },
        () => {
          chat.setTimeout(0);
          chat.write(packet(type, `${m.user}|${secret}`));
        });
      chat.setTimeout(5000, () => chat.destroy()); // give up on an unreachable IP
      chat.on("data", onData);
      chat.on("error", (e) => console.error("chat server:", e.message));
      chat.on("close", () => ws.close());
      return;
    }

    if (!authed) return;
    if (m.type === "message" && typeof m.text === "string" && m.text &&
        Buffer.byteLength(m.text) <= 1000)
      chat.write(packet(T.message, m.text));
    if (m.type === "typing") chat.write(packet(T.presence, "typing"));
  });

  ws.on("close", () => {
    clearInterval(ping);
    chat?.destroy();
  });

  function onData(chunk) {
    rx = Buffer.concat([rx, chunk]);
    while (rx.length >= 12) {
      const len = rx.readUInt32BE(8);
      if (rx.readUInt16BE(0) !== 0x4354 || len > 8192) return chat.destroy();
      if (rx.length < 12 + len) return;
      const type = rx[3];
      const text = rx.toString("utf8", 12, 12 + len);
      rx = rx.subarray(12 + len);

      if (type === T.ack && !authed) {
        if (text === "NO") {
          send({ type: "rejected" });
        } else if (auth.type === "register") {
          auth = { ...auth, type: "login" }; // registered, now log in
          chat.write(packet(T.login, `${auth.user}|${auth.password}`));
        } else {
          authed = true;
          // The server drops clients that are silent for 10s
          ping = setInterval(() => chat.write(packet(T.ping)), 3000);
          const token = auth.type === "resume" ? auth.token : text.slice(3);
          send({ type: "auth", user: auth.user, token });
        }
      } else if (type === T.message) {
        const i = text.indexOf("|", 2);
        if (text.startsWith("S|")) send({ type: "system", text: text.slice(2) });
        else if (text.startsWith("A|")) send({ type: "admin", text: text.slice(2) });
        else if (text.startsWith("U|"))
          send({ type: "chat", from: text.slice(2, i), text: text.slice(i + 1) });
      } else if (type === T.presence) {
        const [kind, ...names] = text.split("|"); // "online" or "typing"
        send({ type: kind, names });
      }
    }
  }
});

server.listen(3000, HOST, () => {
  console.log("This machine:  https://localhost:3000");
  for (const net of Object.values(os.networkInterfaces()).flat())
    if (net.family === "IPv4" && !net.internal)
      console.log(`Other devices: https://${net.address}:3000`);
});
