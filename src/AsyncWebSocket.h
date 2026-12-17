// SPDX-License-Identifier: LGPL-3.0-or-later
// Copyright 2016-2026 Hristo Gochkov, Mathieu Carbou, Emil Muratov, Will Miles

#pragma once

#include <Arduino.h>

#if defined(ESP32) || defined(LIBRETINY) || defined(HOST)
#include <AsyncTCP.h>
#ifdef LIBRETINY
#ifdef round
#undef round
#endif
#endif
#include <mutex>
#ifndef WS_MAX_QUEUED_MESSAGES
#define WS_MAX_QUEUED_MESSAGES 32
#endif
#elif defined(ESP8266)
#include <ESPAsyncTCP.h>
#ifndef WS_MAX_QUEUED_MESSAGES
#define WS_MAX_QUEUED_MESSAGES 8
#endif
#elif defined(TARGET_RP2040) || defined(TARGET_RP2350) || defined(PICO_RP2040) || defined(PICO_RP2350)
#include <RPAsyncTCP.h>
#ifndef WS_MAX_QUEUED_MESSAGES
#define WS_MAX_QUEUED_MESSAGES 32
#endif
#endif

#include <ESPAsyncWebServer.h>
#include <AsyncWebServerLogging.h>

#include <cstdio>
#include <deque>
#include <functional>
#include <list>
#include <memory>
#include <new>

#if defined(ESP8266) || defined(TARGET_RP2040) || defined(TARGET_RP2350) || defined(PICO_RP2040) || defined(PICO_RP2350)
#include <Hash.h>
#ifdef CRYPTO_HASH_h  // include Hash.h from espressif framework if the first include was from the crypto library
#include <../src/Hash.h>
#endif
#endif

#ifndef DEFAULT_MAX_WS_CLIENTS
#if defined(ESP32) || defined(HOST)
#define DEFAULT_MAX_WS_CLIENTS 8
#else
#define DEFAULT_MAX_WS_CLIENTS 4
#endif
#endif

using AsyncWebSocketSharedBuffer = std::shared_ptr<std::vector<uint8_t>>;

class AsyncWebSocket;
class AsyncWebSocketResponse;
class AsyncWebSocketClient;

enum class AwsParseState : uint8_t;

typedef struct {
  /** Message type as defined by enum AwsFrameType.
     * Note: Applications will only see WS_TEXT and WS_BINARY.
     * All other types are handled by the library. */
  uint8_t message_opcode;
  /** Frame number of a fragmented message. */
  uint32_t num;
  /** Is this the last frame in a fragmented message ?*/
  uint8_t final;
  /** Is this frame masked? */
  uint8_t masked;
  /** Message type as defined by enum AwsFrameType.
     * This value is the same as message_opcode for non-fragmented
     * messages, but may also be WS_CONTINUATION in a fragmented message. */
  uint8_t opcode;
  /** Length of the current frame.
     * This equals the total length of the message if num == 0 && final == true */
  uint64_t len;
  /** Mask key */
  uint8_t mask[4];
  /** Offset of the data inside the current frame. */
  uint64_t index;
} AwsFrameInfo;

typedef enum {
  WS_DISCONNECTED,
  WS_CONNECTED,
  WS_DISCONNECTING
} AwsClientStatus;
typedef enum {  // RFC6455 frame types, section 5.2
  WS_CONTINUATION = 0x0,
  WS_TEXT = 0x1,
  WS_BINARY = 0x2,
  WS_DISCONNECT = 0x8,
  WS_PING = 0x9,
  WS_PONG = 0xA
} AwsFrameType;
typedef enum {  // RFC6455 close reason codes, section 7.4.1
  WS_CLOSE_NORMAL = 1000,
  WS_CLOSE_GOING_AWAY = 1001,
  WS_CLOSE_PROTOCOL_ERROR = 1002,
  WS_CLOSE_UNSUPPORTED_DATA = 1003,
  WS_CLOSE_NO_STATUS_RECEIVED = 1005,
  WS_CLOSE_ABNORMAL_CLOSURE = 1006,
  WS_CLOSE_INVALID_PAYLOAD = 1007,
  WS_CLOSE_POLICY_VIOLATION = 1008,
  WS_CLOSE_MESSAGE_TOO_BIG = 1009,
  WS_CLOSE_MANDATORY_EXTENSION = 1010,
  WS_CLOSE_INTERNAL_ERROR = 1011,
} AwsCloseCode;
typedef enum {
  WS_EVT_CONNECT,
  WS_EVT_DISCONNECT,
  WS_EVT_PING,
  WS_EVT_PONG,
  WS_EVT_ERROR,
  WS_EVT_DATA
} AwsEventType;

class AsyncWebSocketMessageBuffer {
  friend AsyncWebSocket;
  friend AsyncWebSocketClient;

private:
  AsyncWebSocketSharedBuffer _buffer;

public:
  AsyncWebSocketMessageBuffer() {}
  explicit AsyncWebSocketMessageBuffer(size_t size);
  AsyncWebSocketMessageBuffer(const uint8_t *data, size_t size);
  //~AsyncWebSocketMessageBuffer();
  bool reserve(size_t size);
  uint8_t *get() {
    return _buffer->data();
  }
  size_t length() const {
    return _buffer->size();
  }
};

// Pure payload holder -- no send-progress state. Lives only in
// AsyncWebSocketClient's _controlQueue/_messageQueue; all in-flight frame
// tracking lives on the client, since only one frame may be outstanding
// (added to TCP but not yet acked) across both queues at a time.
class AsyncWebSocketMessage {
private:
  AsyncWebSocketSharedBuffer _WSbuffer;
  uint8_t _opcode{WS_TEXT};
  bool _mask{false};

public:
  AsyncWebSocketMessage(AsyncWebSocketSharedBuffer buffer, uint8_t opcode = WS_TEXT, bool mask = false)
    : _WSbuffer{buffer}, _opcode(opcode & 0x0F), _mask{mask} {}

  bool isControl() const {
    return _opcode >= WS_DISCONNECT;
  }
  uint8_t opcode() const {
    return _opcode;
  }
  bool mask() const {
    return _mask;
  }
  size_t size() const {
    return _WSbuffer ? _WSbuffer->size() : 0U;
  }
  uint8_t *data() const {
    return _WSbuffer ? _WSbuffer->data() : nullptr;
  }
};

class AsyncWebSocketClientState;

// A client of an AsyncWebSocket.  Copies share the one client, and keep it alive: once it has
// disconnected, it sends nothing, status() is never WS_CONNECTED, and, after its disconnect
// event, server() is null.  A copy may be kept and used from any task for sending, close(),
// status() and id().  _tempObject and pinfo() are not synchronized.  The pointer client()
// returns is good as long as this client, and server()'s until the disconnect event ends.
class AsyncWebSocketClient {
private:
  friend class AsyncWebSocket;
  friend class AsyncWebSocketClientPtr;
  std::shared_ptr<AsyncWebSocketClientState> _state;

public:
  // Only an AsyncWebSocket makes clients
  class Key {
    friend class AsyncWebSocket;
    Key() {}
  };
  AsyncWebSocketClient(Key, std::shared_ptr<AsyncWebSocketClientState> state);
  AsyncWebSocketClient(const AsyncWebSocketClient &) = default;
  // _tempObject is a reference, so a client cannot be assigned
  AsyncWebSocketClient &operator=(const AsyncWebSocketClient &) = delete;

  // Two are equal when they are the same client: every copy of a client equals the others
  friend bool operator==(const AsyncWebSocketClient &a, const AsyncWebSocketClient &b) {
    return a._state == b._state;
  }
  friend bool operator!=(const AsyncWebSocketClient &a, const AsyncWebSocketClient &b) {
    return a._state != b._state;
  }

  // The same for every copy
  void *&_tempObject;

  // client id increments for the given server
  uint32_t id() const;
  AwsClientStatus status() const;
  AsyncClient *client();
  const AsyncClient *client() const;
  AsyncWebSocket *server();
  const AsyncWebSocket *server() const;
  AwsFrameInfo const &pinfo() const;

  // CloseClientOnQueueFull:
  //
  // - If "true", the client will be closed if the message queue becomes full.
  // This is the default behavior in yubox-node-org, which is not silently discarding messages but instead closes the connection.
  // The big issue with this behavior is  that is can cause the UI to automatically re-create a new WS connection, which can be filled again,
  // and so on, causing a resource exhaustion.
  // Also this can lead to a crash as explained in this issue: https://github.com/ESP32Async/ESPAsyncWebServer/issues/433
  //
  // - If "false" (default in this library), the incoming message will be discarded if the queue is full.
  // This is the default behavior in the original ESPAsyncWebServer library from me-no-dev.
  // This behavior allows the best performance at the expense of unreliable message delivery in case the queue is full (some messages may be lost).
  //
  // With recent refactorings of the library, the queue is barely used and the library supports a fast sending rate of messages. So if the queue is growing:
  //  - either the server is sending messages at an insane fast rate, faster than what the client can acknowledge, which can be the case if the client is slow or if the messages are big and the network is slow,
  //  - or there is a network issue causing the client to not receive messages, or network is broken. In that case, if the network is broken, the queue will fill temporarily until the connection is closed and client removed.
  //
  // In case your application requires a fast and high frequency message sending and you foresee some queue usage, you can:
  //  - increase the queue side to allow some room
  //  - check some functions status before or when sending in order to decrease your sending rate to let the queue drain, or take action by closing this client if necessary.
  //
  // This has to be an application-specific deicison that the library cannot take for you.
  // Here are a list of some functions that you can use and check the boolean value returned:
  // - the send methods
  // - queueIsFull()
  // - availableForWriteAll()
  // - availableForWrite(clientId)
  //
  // When the queue is full, a message is logged in case it is discarded.
  void setCloseClientOnQueueFull(bool close);
  bool willCloseClientOnQueueFull() const;

  IPAddress remoteIP() const;
  uint16_t remotePort() const;

  [[deprecated("Disconnected clients leave the list by themselves; use status() instead")]]
  bool shouldBeDeleted() const;

  // control frames
  // After close(), the only event for this client is WS_EVT_DISCONNECT
  void close(uint16_t code = 0, const char *message = nullptr);
  bool ping(const uint8_t *data = nullptr, size_t len = 0);

  // set auto-ping period in seconds. disabled if zero (default)
  void keepAlivePeriod(uint16_t seconds);
  uint16_t keepAlivePeriod();

  // data packets
  bool message(AsyncWebSocketSharedBuffer buffer, uint8_t opcode = WS_TEXT, bool mask = false);
  bool queueIsFull() const;
  size_t queueLen() const;

  size_t printf(const char *format, ...) __attribute__((format(printf, 2, 3)));

  bool text(AsyncWebSocketSharedBuffer buffer);
  bool text(const uint8_t *message, size_t len);
  bool text(const char *message, size_t len);
  bool text(const char *message);
  bool text(const String &message);
  bool text(AsyncWebSocketMessageBuffer *buffer);

  bool binary(AsyncWebSocketSharedBuffer buffer);
  bool binary(const uint8_t *message, size_t len);
  bool binary(const char *message, size_t len);
  bool binary(const char *message);
  bool binary(const String &message);
  bool binary(AsyncWebSocketMessageBuffer *buffer);

  bool canSend() const;

#ifdef ESP8266
  size_t printf_P(PGM_P formatP, ...) __attribute__((format(printf, 2, 3)));
  bool text(const __FlashStringHelper *message);
  bool binary(const __FlashStringHelper *message, size_t len);
#endif
};

// AsyncWebSocket::client(id) must return a reference that keeps its client in scope while it is
// held, so that no call through it can use a freed client.  AsyncWebSocketClient itself is
// such a handle, i.e. a shared_ptr to the client state, but the original client(id) API
// returned an AsyncWebSocketClient *.  This class shims that interface: it wraps a copy of
// the AsyncWebSocketClient, storing it internally, and provides a pointer-like facade that
// works as close as possible to a drop-in replacement.
// Note this does not decay to an AsyncWebSocketClient *, as that would release the reference;
// so user code that explicitly named that type will need to update.
class AsyncWebSocketClientPtr {
public:
  AsyncWebSocketClientPtr() {}
  explicit AsyncWebSocketClientPtr(const AsyncWebSocketClient &client) : _client(new(_storage) AsyncWebSocketClient(client)) {}
  // From a pointer to a client, such as a callback's, or none
  AsyncWebSocketClientPtr(const AsyncWebSocketClient *client) : _client(client ? new(_storage) AsyncWebSocketClient(*client) : nullptr) {}
  AsyncWebSocketClientPtr(const AsyncWebSocketClientPtr &other) : _client(other._client ? new(_storage) AsyncWebSocketClient(*other) : nullptr) {}
  AsyncWebSocketClientPtr &operator=(const AsyncWebSocketClientPtr &other) {
    if (this != &other) {
      reset();
      if (other._client) {
        _client = new (_storage) AsyncWebSocketClient(*other);
      }
    }
    return *this;
  }
  ~AsyncWebSocketClientPtr() {
    reset();
  }

  AsyncWebSocketClient *operator->() const {
    return _client;
  }
  AsyncWebSocketClient &operator*() const {
    return *_client;
  }
  explicit operator bool() const {
    return _client;
  }

  // Two compare equal when they hold the same client, as its pointers did.  A pointer to a client,
  // or a null pointer, converts for the comparison.
  friend bool operator==(const AsyncWebSocketClientPtr &a, const AsyncWebSocketClientPtr &b) {
    return a.key() == b.key();
  }
  friend bool operator!=(const AsyncWebSocketClientPtr &a, const AsyncWebSocketClientPtr &b) {
    return a.key() != b.key();
  }
  friend bool operator<(const AsyncWebSocketClientPtr &a, const AsyncWebSocketClientPtr &b) {
    return std::less<const void *>()(a.key(), b.key());
  }
  friend bool operator>(const AsyncWebSocketClientPtr &a, const AsyncWebSocketClientPtr &b) {
    return b < a;
  }
  friend bool operator<=(const AsyncWebSocketClientPtr &a, const AsyncWebSocketClientPtr &b) {
    return !(b < a);
  }
  friend bool operator>=(const AsyncWebSocketClientPtr &a, const AsyncWebSocketClientPtr &b) {
    return !(a < b);
  }

private:
  friend struct std::hash<AsyncWebSocketClientPtr>;

  // The same for every copy of a client, and distinct between clients
  const void *key() const {
    return _client ? _client->_state.get() : nullptr;
  }
  void reset() {
    if (_client) {
      _client->~AsyncWebSocketClient();
      _client = nullptr;
    }
  }

  alignas(AsyncWebSocketClient) unsigned char _storage[sizeof(AsyncWebSocketClient)];
  AsyncWebSocketClient *_client = nullptr;  // in _storage, or null for none
};

namespace std {
template<> struct hash<AsyncWebSocketClientPtr> {
  size_t operator()(const AsyncWebSocketClientPtr &client) const noexcept {
    return hash<const void *>()(client.key());
  }
};
}  // namespace std

using AwsHandshakeHandler = std::function<bool(AsyncWebServerRequest *request)>;
using AwsEventHandler = std::function<void(AsyncWebSocket *server, AsyncWebSocketClient *client, AwsEventType type, void *arg, uint8_t *data, size_t len)>;

// WebServer Handler implementation that plays the role of a socket server
class AsyncWebSocket : public AsyncWebHandler {
private:
  friend class AsyncWebSocketClientState;
  friend class AsyncWebSocketResponse;
  String _url;
  std::list<AsyncWebSocketClient> _clients;
  uint32_t _cNextId;
  AwsEventHandler _eventHandler;
  AwsHandshakeHandler _handshakeHandler;
  bool _enabled;
  mutable asyncsrv::mutex_type _ws_clients_lock;
  // The client whose callback is running: its disconnect is delivered when the callback returns.
  // One slot is enough because no transport runs one client's callback during another's.
  // Guarded by _ws_clients_lock.
  AsyncWebSocketClientState *_inService{nullptr};

  // Put client in service
  void _beginService(AsyncWebSocketClientState *client);
  // Take client out of service, and deliver its disconnect if one came meanwhile.
  // Returns true if it did, so client is no longer listed.
  bool _endService(AsyncWebSocketClientState *client);
  // Delivering a disconnect: _unlist() moves the client into gone, under _ws_clients_lock, and
  // _deliverDisconnect() then reports WS_EVT_DISCONNECT, outside it.
  void _unlist(AsyncWebSocketClientState *client, std::list<AsyncWebSocketClient> &gone);
  void _deliverDisconnect(AsyncWebSocketClientState *client, std::list<AsyncWebSocketClient> &gone);
  uint32_t _getNextId() {
    return _cNextId++;
  }
  AsyncWebSocketClient *_newClient(AsyncWebServerRequest *request);
  void _handleDisconnect(AsyncWebSocketClientState *client);
  void _handleEvent(AsyncWebSocketClient *client, AwsEventType type, void *arg, uint8_t *data, size_t len);
  // Calls f once on each listed client, outside _ws_clients_lock.  f may close any client.
  template<typename F> void _forEachClient(F f);

public:
  typedef enum {
    DISCARDED = 0,
    ENQUEUED = 1,
    PARTIALLY_ENQUEUED = 2,
  } SendStatus;

  // A copy would share the clients, and close them when it went
  AsyncWebSocket(const AsyncWebSocket &) = delete;
  AsyncWebSocket &operator=(const AsyncWebSocket &) = delete;
  explicit AsyncWebSocket(const char *url, AwsEventHandler handler = nullptr) : _url(url), _cNextId(1), _eventHandler(handler), _enabled(true) {}
  AsyncWebSocket(const String &url, AwsEventHandler handler = nullptr) : _url(url), _cNextId(1), _eventHandler(handler), _enabled(true) {}
  ~AsyncWebSocket();
  const char *url() const {
    return _url.c_str();
  }
  void enable(bool e) {
    _enabled = e;
  }
  bool enabled() const {
    return _enabled;
  }
  // Ignores closing clients, as the *All() sends do
  bool availableForWriteAll();
  bool availableForWrite(uint32_t id);

  size_t count() const;
  // The client with this id, if it is connected
  AsyncWebSocketClientPtr client(uint32_t id);
  bool hasClient(uint32_t id) {
    return client(id) != nullptr;
  }

  void close(uint32_t id, uint16_t code = 0, const char *message = nullptr);
  void closeAll(uint16_t code = 0, const char *message = nullptr);
  void cleanupClients(uint16_t maxClients = DEFAULT_MAX_WS_CLIENTS);

  bool ping(uint32_t id, const uint8_t *data = nullptr, size_t len = 0);
  SendStatus pingAll(const uint8_t *data = nullptr, size_t len = 0);  //  done

  bool text(uint32_t id, const uint8_t *message, size_t len);
  bool text(uint32_t id, const char *message, size_t len);
  bool text(uint32_t id, const char *message);
  bool text(uint32_t id, const String &message);
  bool text(uint32_t id, AsyncWebSocketMessageBuffer *buffer);
  bool text(uint32_t id, AsyncWebSocketSharedBuffer buffer);

  SendStatus textAll(const uint8_t *message, size_t len);
  SendStatus textAll(const char *message, size_t len);
  SendStatus textAll(const char *message);
  SendStatus textAll(const String &message);
  SendStatus textAll(AsyncWebSocketMessageBuffer *buffer);
  SendStatus textAll(AsyncWebSocketSharedBuffer buffer);

  bool binary(uint32_t id, const uint8_t *message, size_t len);
  bool binary(uint32_t id, const char *message, size_t len);
  bool binary(uint32_t id, const char *message);
  bool binary(uint32_t id, const String &message);
  bool binary(uint32_t id, AsyncWebSocketMessageBuffer *buffer);
  bool binary(uint32_t id, AsyncWebSocketSharedBuffer buffer);

  SendStatus binaryAll(const uint8_t *message, size_t len);
  SendStatus binaryAll(const char *message, size_t len);
  SendStatus binaryAll(const char *message);
  SendStatus binaryAll(const String &message);
  SendStatus binaryAll(AsyncWebSocketMessageBuffer *buffer);
  SendStatus binaryAll(AsyncWebSocketSharedBuffer buffer);

  size_t printf(uint32_t id, const char *format, ...) __attribute__((format(printf, 3, 4)));
  size_t printfAll(const char *format, ...) __attribute__((format(printf, 2, 3)));

#ifdef ESP8266
  bool text(uint32_t id, const __FlashStringHelper *message);
  SendStatus textAll(const __FlashStringHelper *message);
  bool binary(uint32_t id, const __FlashStringHelper *message, size_t len);
  SendStatus binaryAll(const __FlashStringHelper *message, size_t len);
  size_t printf_P(uint32_t id, PGM_P formatP, ...) __attribute__((format(printf, 3, 4)));
  size_t printfAll_P(PGM_P formatP, ...) __attribute__((format(printf, 2, 3)));
#endif

  void onEvent(AwsEventHandler handler) {
    _eventHandler = handler;
  }
  void handleHandshake(AwsHandshakeHandler handler) {
    _handshakeHandler = handler;
  }

  bool canHandle(AsyncWebServerRequest *request) const final;
  void handleRequest(AsyncWebServerRequest *request) final;

  //  messagebuffer functions/objects.
  AsyncWebSocketMessageBuffer *makeBuffer(size_t size = 0);
  AsyncWebSocketMessageBuffer *makeBuffer(const uint8_t *data, size_t size);

  // A copy of the list: the clients in it stay usable from any task, and say so once they
  // disconnect.
  std::list<AsyncWebSocketClient> getClients() const;
};

// WebServer response to authenticate the socket and detach the tcp client from the web server request
class AsyncWebSocketResponse : public AsyncWebServerResponse {
private:
  friend class AsyncWebSocket;
  String _content;
  AsyncWebSocket *_server;
  AsyncWebServerRequest *_request;
  // this call back will switch AsyncTCP client to WebSocket
  void _switchClient();
  AsyncWebSocketResponse(const String &key, AsyncWebSocket *server);

public:
  void _respond(AsyncWebServerRequest *request) override;
  size_t _ack(AsyncWebServerRequest *request, size_t len, uint32_t time) override {
    return 0;
  };
  bool _sourceValid() const override {
    // _state is RESPONSE_FAILED when the Sec-WebSocket-Accept computation
    // could not allocate (see the constructor).
    return _state != RESPONSE_FAILED;
  }
};

class AsyncWebSocketMessageHandler {
public:
  AwsEventHandler eventHandler() const {
    return _handler;
  }

  void onConnect(std::function<void(AsyncWebSocket *server, AsyncWebSocketClient *client)> onConnect) {
    _onConnect = onConnect;
  }

  void onDisconnect(std::function<void(AsyncWebSocket *server, uint32_t clientId)> onDisconnect) {
    _onDisconnect = onDisconnect;
  }

  /**
   * Error callback
   * @param reason null-terminated string
   * @param len length of the string
   */
  void onError(std::function<void(AsyncWebSocket *server, AsyncWebSocketClient *client, uint16_t errorCode, const char *reason, size_t len)> onError) {
    _onError = onError;
  }

  /**
   * Complete message callback
   * @param data pointer to the data (binary or null-terminated string). This handler expects the user to know which data type he uses.
   */
  void onMessage(std::function<void(AsyncWebSocket *server, AsyncWebSocketClient *client, const uint8_t *data, size_t len)> onMessage) {
    _onMessage = onMessage;
  }

  /**
   * Fragmented message callback
   * @param data pointer to the data (binary or null-terminated string), will be null-terminated. This handler expects the user to know which data type he uses.
   */
  // clang-format off
  void onFragment(std::function<void(AsyncWebSocket *server, AsyncWebSocketClient *client, const AwsFrameInfo *frameInfo, const uint8_t *data, size_t len)> onFragment) {
    _onFragment = onFragment;
  }
  // clang-format on

private:
  // clang-format off
  std::function<void(AsyncWebSocket *server, AsyncWebSocketClient *client)> _onConnect;
  std::function<void(AsyncWebSocket *server, AsyncWebSocketClient *client, uint16_t errorCode, const char *reason, size_t len)> _onError;
  std::function<void(AsyncWebSocket *server, AsyncWebSocketClient *client, const uint8_t *data, size_t len)> _onMessage;
  std::function<void(AsyncWebSocket *server, AsyncWebSocketClient *client, const AwsFrameInfo *frameInfo, const uint8_t *data, size_t len)> _onFragment;
  std::function<void(AsyncWebSocket *server, uint32_t clientId)> _onDisconnect;
  // clang-format on

  // this handler is meant to only support 1-frame messages (== unfragmented messages)
  AwsEventHandler _handler = [this](AsyncWebSocket *server, AsyncWebSocketClient *client, AwsEventType type, void *arg, uint8_t *data, size_t len) {
    if (type == WS_EVT_CONNECT) {
      if (_onConnect) {
        _onConnect(server, client);
      }
    } else if (type == WS_EVT_DISCONNECT) {
      if (_onDisconnect) {
        _onDisconnect(server, client->id());
      }
    } else if (type == WS_EVT_ERROR) {
      if (_onError) {
        _onError(server, client, *((uint16_t *)arg), (const char *)data, len);
      }
    } else if (type == WS_EVT_DATA) {
      AwsFrameInfo *info = (AwsFrameInfo *)arg;
      if (info->final && info->index == 0 && info->len == len) {
        if (_onMessage) {
          _onMessage(server, client, data, len);
        }
      } else {
        if (_onFragment) {
          _onFragment(server, client, info, data, len);
        }
      }
    }
  };
};
