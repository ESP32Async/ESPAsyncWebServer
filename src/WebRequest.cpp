// SPDX-License-Identifier: LGPL-3.0-or-later
// Copyright 2016-2026 Hristo Gochkov, Mathieu Carbou, Emil Muratov, Will Miles

#include "ESPAsyncWebServer.h"
#include "WebAuthentication.h"
#include "WebResponseImpl.h"
#include "AsyncWebServerLogging.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <utility>

#include "./literals.h"

static inline bool isParamChar(char c) {
  return ((c) && ((c) != '{') && ((c) != '[') && ((c) != '&') && ((c) != '='));
}

using namespace asyncsrv;

enum {
  PARSE_REQ_START = 0,
  PARSE_REQ_HEADERS = 1,
  PARSE_REQ_BODY = 2,
  PARSE_REQ_END = 3
};

// raw response for a request a hook already ended: sendRawResponse() sends nothing
static constexpr const char REQUEST_ENDED[] = "";

enum {
  CHUNK_NONE = 0,   // Body transfer encoding is not chunked
  CHUNK_LENGTH,     // Getting chunk length - HHHH[;...] CR LF
  CHUNK_EXTENSION,  // Getting chunk extension - ;... CR LF
  CHUNK_DATA,       // Handling chunk data
  CHUNK_ERROR,      // Invalid chunk header
  CHUNK_END,        // Getting chunk end marker  - CR LF
};

AsyncWebServerRequest::AsyncWebServerRequest(AsyncWebServer *s, AsyncClient *c)
  : _client(c), _server(s), _handler(NULL), _response(NULL), _onDisconnectfn(NULL), _temp(), _parseState(PARSE_REQ_START), _version(0),
    _method(AsyncWebRequestMethod::HTTP_UNKNOWN), _url(), _host(), _contentType(), _boundary(), _authorization(), _reqconntype(RCT_HTTP),
    _authMethod(AsyncAuthType::AUTH_NONE), _isMultipart(false), _isPlainPost(false), _expectingContinue(false), _contentLength(0), _parsedLength(0),
    _multiParseState(0), _boundaryPosition(0), _itemStartIndex(0), _itemSize(0), _itemName(), _itemFilename(), _itemType(), _itemValue(), _itemBuffer(0),
    _itemBufferIndex(0), _itemIsFile(false), _chunkStartIndex(0), _chunkOffset(0), _chunkSize(0), _chunkedParseState(CHUNK_NONE), _chunkedLastChar(0),
    _tempObject(NULL) {
  c->onError(
    [](void *r, AsyncClient *client, int8_t error) {
      (void)client;
      // async_ws_log_e("AsyncWebServerRequest::_onError");
      static_cast<AsyncWebServerRequest *>(r)->_onError(error);
    },
    this
  );
  c->onAck(
    [](void *r, AsyncClient *client, size_t len, uint32_t time) {
      (void)client;
      // async_ws_log_e("AsyncWebServerRequest::_onAck");
      static_cast<AsyncWebServerRequest *>(r)->_onAck(len, time);
    },
    this
  );
  c->onDisconnect(
    [](void *r, AsyncClient *client) {
      (void)client;
      // async_ws_log_e("AsyncWebServerRequest::_onDisconnect");
      static_cast<AsyncWebServerRequest *>(r)->_onDisconnect();
    },
    this
  );
  c->onTimeout(
    [](void *r, AsyncClient *client, uint32_t time) {
      (void)client;
      // async_ws_log_e("AsyncWebServerRequest::_onTimeout");
      static_cast<AsyncWebServerRequest *>(r)->_onTimeout(time);
    },
    this
  );
  c->onData(
    [](void *r, AsyncClient *client, void *buf, size_t len) {
      (void)client;
      // async_ws_log_e("AsyncWebServerRequest::_onData");
      static_cast<AsyncWebServerRequest *>(r)->_onData(buf, len);
    },
    this
  );
  c->onPoll(
    [](void *r, AsyncClient *client) {
      (void)client;
      // async_ws_log_e("AsyncWebServerRequest::_onPoll");
      static_cast<AsyncWebServerRequest *>(r)->_onPoll();
    },
    this
  );
}

AsyncWebServerRequest::~AsyncWebServerRequest() {
  if (_client) {
    // usually it is _client's disconnect triggers object destruct, but for completeness we define behavior
    // if for some reason *this will be destructed while client is still connected
    _client->onDisconnect(nullptr);
    delete _client;
    _client = nullptr;
  }

  if (_response) {
    delete _response;
    _response = nullptr;
  }

  if (_tempObject != NULL) {
    free(_tempObject);
  }

  if (_tempFile) {
    _tempFile.close();
  }

  if (_itemBuffer) {
    free(_itemBuffer);
  }
}

void AsyncWebServerRequest::_onData(void *buf, size_t len) {
  std::shared_ptr<AsyncWebServerRequest> self = _this;  // Ensure we stay in scope over the function

  // SSL/TLS handshake detection
#ifndef ASYNC_TCP_SSL_ENABLED
  if (_parseState == PARSE_REQ_START && len && ((uint8_t *)buf)[0] == 0x16) {  // 0x16 indicates a Handshake message (SSL/TLS).
    async_ws_log_d("SSL/TLS handshake detected: resetting connection");
    abort();
    return;
  }
#endif

  size_t i = 0;
  while (true) {

    if (_parseState < PARSE_REQ_BODY) {
      // Find new line in buf
      char *str = (char *)buf;
      for (i = 0; i < len; i++) {
        // Check for null characters in header
        if (!str[i]) {
          sendRawResponse(asyncsrv::T_HTTP_400_HEAD, true);
          return;
        }
        if (str[i] == '\n') {
          break;
        }
      }
      if (i == len) {  // No new line, just add the buffer in _temp
        char ch = str[len - 1];
        str[len - 1] = 0;
        if (!_temp.reserve(_temp.length() + len)) {
          async_ws_log_e("Failed to allocate");
          sendRawResponse(asyncsrv::T_HTTP_503_HEAD, true);
          return;
        }
        _temp.concat(str);
        _temp.concat(ch);
      } else {       // Found new line - extract it and parse
        str[i] = 0;  // Terminate the string at the end of the line.
        // concat() can fail to allocate; a failed _temp would silently
        // truncate the header line and desync the parser, so abort instead.
        if (!_temp.concat(str)) {
          async_ws_log_e("Failed to allocate");
          sendRawResponse(asyncsrv::T_HTTP_503_HEAD, true);
          return;
        }
        _temp.trim();
        if (const char *response = _parseLine()) {
          sendRawResponse(response, true);
          return;
        }
        if (_parseState == PARSE_REQ_END) {
          _runMiddlewareChain();
          _send();
          return;
        }
        if (++i < len) {
          // Still have more buffer to process
          buf = str + i;
          len -= i;
          continue;
        }
      }
    } else if (_parseState == PARSE_REQ_BODY) {
      if (_chunkedParseState != CHUNK_NONE) {
        _parseChunkedBytes((uint8_t *)buf, len);
        break;
      }
      // A handler should be already attached at this point in _parseLine function.
      // If handler does nothing (_onRequest is NULL), we don't need to really parse the body.
      const bool needParse = _handler && !_handler->isRequestHandlerTrivial();
      // Discard any bytes after content length; handlers may overrun their buffers
      len = std::min(len, _contentLength - _parsedLength);
      if (_isMultipart) {
        if (needParse) {
          size_t idx;
          for (idx = 0; idx < len; idx++) {
            if (const char *response = _parseMultipartPostByte(((uint8_t *)buf)[idx], idx == len - 1)) {
              sendRawResponse(response, true);
              return;
            }
            _parsedLength++;
          }
        } else {
          _parsedLength += len;
        }
      } else {
        if (_parsedLength == 0) {
          if (_contentType.startsWith(T_app_xform_urlencoded)) {
            _isPlainPost = true;
          } else if (_contentType == T_text_plain && isParamChar(((char *)buf)[0])) {
            size_t idx = 0;
            char ch;
            do {
              ch = ((char *)buf)[idx];
            } while (idx++ < len && isParamChar(ch));
            if (idx < len && ((char *)buf)[idx - 1] == '=') {
              _isPlainPost = true;
            }
          }
        }
        if (!_isPlainPost) {
          // ESP_LOGD("AsyncWebServer", "_isPlainPost: %d, _handler: %p", _isPlainPost, _handler);
          if (_handler) {
            _handler->handleBody(this, (uint8_t *)buf, len, _parsedLength, _contentLength);
            if (_sent) {
              // the handler ended the request
              return;
            }
          }
          _parsedLength += len;
        } else if (needParse) {
          size_t idx;
          for (idx = 0; idx < len; idx++) {
            _parsedLength++;
            if (const char *response = _parsePlainPostChar(((uint8_t *)buf)[idx])) {
              sendRawResponse(response, true);
              return;
            }
          }
        } else {
          _parsedLength += len;
        }
      }
      if (_parsedLength == _contentLength) {
        _parseState = PARSE_REQ_END;
        _runMiddlewareChain();
        _send();
      }
    }
    break;
  }
}

void AsyncWebServerRequest::_onPoll() {
  std::shared_ptr<AsyncWebServerRequest> self = _this;  // Ensure we stay in scope over the function
  // os_printf("p\n");
  if (_response && _client && _client->canSend()) {
    _response->_ack(this, 0, 0);
    if (_response->_finished()) {
      _completeRequest();
    }
  }
}

void AsyncWebServerRequest::_onAck(size_t len, uint32_t time) {
  // os_printf("a:%u:%u\n", len, time);
  if (!_response || _response->_finished()) {
    return;
  }

  std::shared_ptr<AsyncWebServerRequest> self = _this;  // Ensure we stay in scope over the function

  _response->_ack(this, len, time);
  if (_response->_finished()) {
    _completeRequest();
  }
}

// Responses write with ASYNC_WRITE_FLAG_COPY, so once one is finished lwIP
// holds all of it and the request and response can go before any ACK.
void AsyncWebServerRequest::_completeRequest() {
  if (_response->_failed()) {
    return;  // the failure already ended the connection
  }
  if (_response->_clientWillClose(_version)) {
    _leaveCloseToClient();
  } else {
    _client->close();  // the close ends the body
  }
}

// Leaves the connection for the client to close, so that the client, not us,
// holds TIME_WAIT: lwIP answers no SYN on a TIME_WAIT pcb, which stalls a
// client that reuses its port.  The client is freed when it disconnects; the
// rx timeout closes it if the client does not.  Incoming data is acked and
// dropped, as AsyncClient does with no onData handler.
void AsyncWebServerRequest::_leaveCloseToClient() {
  if (_onDisconnectfn) {
    _onDisconnectfn();  // the request ends here, not at the disconnect
  }
  uint32_t const timeout = _server->_httpRxTimeout;
  AsyncClient *c = clientRelease();  // may destroy this
  c->onDisconnect(
    [](void *, AsyncClient *c) {
      delete c;
    },
    nullptr
  );
  if (timeout) {
    c->setRxTimeout(timeout);
  } else {
    c->close();  // without a timeout a silent client would hold the slot for good
  }
}

void AsyncWebServerRequest::_onError(int8_t error) {
  (void)error;
}

void AsyncWebServerRequest::_onTimeout(uint32_t time) {
  (void)time;
  // os_printf("TIMEOUT: %u, state: %s\n", time, _client->stateToString());
  // We do not need to lock the shared pointer here as we do no work after closing the client
  _client->close();
}

void AsyncWebServerRequest::onDisconnect(ArDisconnectHandler fn) {
  _onDisconnectfn = fn;
}

void AsyncWebServerRequest::_onDisconnect() {
  async_ws_log_v("onDisconnect() cb for request: %s", _url.c_str());
  if (_onDisconnectfn) {
    _onDisconnectfn();
  }
  // Pull shared pointer on to this context
  // This will induce self-destruction if there are no other active handles
  // This is safe to call here as it is the last operation in this callback
  // We move to a stack local before destruction a simple reset would attempt to
  // write through the now-destroyed object.
  std::shared_ptr<AsyncWebServerRequest> self = std::move(_this);
}

void AsyncWebServerRequest::_addGetParams(const String &params) {
  size_t start = 0;
  while (start < params.length()) {
    int end = params.indexOf('&', start);
    if (end < 0) {
      end = params.length();
    }
    int equal = params.indexOf('=', start);
    if (equal < 0 || equal > end) {
      equal = end;
    }
    String name = urlDecode(params.substring(start, equal));
    String value = urlDecode(equal + 1 < end ? params.substring(equal + 1, end) : asyncsrv::emptyString);
    if (name.length()) {
      _params.emplace_back(name, value);
    }
    start = end + 1;
  }
}

bool AsyncWebServerRequest::_parseReqHead() {
  // Split the head into method, url and version
  int index = _temp.indexOf(' ');
  String m = _temp.substring(0, index);
  index = _temp.indexOf(' ', index + 1);
  String u = _temp.substring(m.length() + 1, index);
  _temp = _temp.substring(index + 1);

  _method = asyncsrv::stringToMethod(m);
  if (_method == AsyncWebRequestMethod::HTTP_INVALID) {
    return false;
  }

  String g;
  index = u.indexOf('?');
  if (index > 0) {
    g = u.substring(index + 1);
    u = u.substring(0, index);
  }
  _url = urlDecode(u);
  _addGetParams(g);

  if (!_url.length()) {
    return false;
  }

  if (!_temp.startsWith(T_HTTP_1_0)) {
    _version = 1;
  }

  _temp = asyncsrv::emptyString;
  return true;
}

void AsyncWebServerRequest::_parseChunkedBytes(uint8_t *buf, size_t len) {
  for (size_t i = 0; i < len;) {
    if (_chunkedParseState == CHUNK_DATA) {
      // In DATA state, we pass the bytes off to handleBody as a group

      // In order to avoid allocating an extra buffer, the data
      // blocks that we pass on do not necessarily correspond to
      // whole chunks.  We just send however much we already have,
      // anticipating that more will arrive later.  handleBody()
      // cannot assume that it receives entire chunks at once.
      // That should not be a problem because we do not attach
      // any semantic meaning to chunks.  That might change if
      // we were to support chunk extensions, but that seems
      // unlikely since RFC9112 suggests that they are only
      // useful for very specialized purposes.
      size_t curLen = std::min(_chunkSize - _chunkOffset, len - i);

      // When the client announced the body size (Content-Length or
      // X-Expected-Entity-Length), handlers size their buffers from it (the
      // `total` argument of handleBody).  The chunks must not deliver more
      // than that, or the handler would write past the end of its buffer.
      if (_contentLength && (curLen > _contentLength || _chunkStartIndex > _contentLength - curLen)) {
        async_ws_log_d("Chunked body exceeds the announced length, aborting");
        _chunkSize = 0;
        sendRawResponse(asyncsrv::T_HTTP_400_HEAD, true);
        return;
      }

      // On the final zero-length chunk, _chunkSize - _chunkOffset
      // will be zero, so we will call handleBody with a zero size,
      // marking the end of the data stream.

      if (_handler) {
        _handler->handleBody(this, buf + i, curLen, _chunkStartIndex, _contentLength);
        if (_sent) {
          // the handler ended the request
          return;
        }
      }
      _chunkOffset += curLen;
      _chunkStartIndex += curLen;
      i += curLen;
      if (_chunkOffset == _chunkSize) {
        _chunkedParseState = CHUNK_END;
      }
    } else {
      // In other states we process the bytes one by one
      uint8_t data = buf[i++];

      auto last_was_cr = _chunkedLastChar == '\r';
      _chunkedLastChar = data;

      if (_chunkedParseState == CHUNK_LENGTH) {
        // Incrementally decode a hex number
        if (data >= '0' && data <= '9') {
          if (_chunkSize >= 0x1000000) {
            _chunkedParseState = CHUNK_ERROR;
          } else {
            _chunkSize = (_chunkSize * 16) + (data - '0');
          }
        } else if (data >= 'A' && data <= 'F') {
          if (_chunkSize >= 0x1000000) {
            _chunkedParseState = CHUNK_ERROR;
          } else {
            _chunkSize = (_chunkSize * 16) + (data - 'A' + 10);
          }
        } else if (data >= 'a' && data <= 'f') {
          if (_chunkSize >= 0x1000000) {
            _chunkedParseState = CHUNK_ERROR;
          } else {
            _chunkSize = (_chunkSize * 16) + (data - 'a' + 10);
          }
        } else if (data == ';') {
          _chunkedParseState = CHUNK_EXTENSION;
        } else if (data == '\r') {
          // Wait for LF
        } else if (data == '\n') {
          if (last_was_cr) {
            _chunkOffset = 0;
            _chunkedParseState = CHUNK_DATA;

          } else {
            _chunkedParseState = CHUNK_ERROR;
          }
        } else {
          // Invalid hex character
          _chunkedParseState = CHUNK_ERROR;
        }
      } else if (_chunkedParseState == CHUNK_EXTENSION) {
        // Chunk extensions appear after a semicolon.
        // We ignore them because their use cases are
        // specialized and obscure.
        if (data == '\r') {
          // Wait for LF
        } else if (data == '\n') {
          if (last_was_cr) {
            _chunkOffset = 0;
            _chunkedParseState = CHUNK_DATA;
          } else {
            _chunkedParseState = CHUNK_ERROR;
          }
        }
      } else if (_chunkedParseState == CHUNK_END) {
        if (data == '\r') {
          // Wait for LF
        } else if (data == '\n') {
          if (last_was_cr) {
            // A zero length chunk marks the end of the chunk stream
            if (_chunkSize == 0) {
              // If we needed to support trailers, we would switch to
              // TRAILER state, but since we have no use case for them,
              // we just stop processing the body.
              _parseState = PARSE_REQ_END;
              _runMiddlewareChain();
              _send();
              return;
            }
            _chunkSize = 0;
            _chunkedParseState = CHUNK_LENGTH;
          } else {
            _chunkedParseState = CHUNK_ERROR;
          }
        }
      }

      if (_chunkedParseState == CHUNK_ERROR) {
        // If there was an error when parsing the chunk length, the
        // rest of the data stream is unreliable: reject the request.
        _chunkSize = 0;
        sendRawResponse(asyncsrv::T_HTTP_400_HEAD, true);
        return;
      }
    }
  }
}

static inline const char *skip_ows(const char *p, const char *end) {
  while (p < end && (*p == ' ' || *p == '\t')) {
    p++;
  }
  return p;
}

static inline const char *rtrim_ows(const char *start, const char *end) {
  while (end > start && (*(end - 1) == ' ' || *(end - 1) == '\t')) {
    end--;
  }
  return end;
}

const char *AsyncWebServerRequest::_parseReqHeader() {
  AsyncWebHeader header = AsyncWebHeader::parse(_temp);

#if defined(TARGET_RP2040) || defined(TARGET_RP2350) || defined(PICO_RP2040) || defined(PICO_RP2350) || defined(LIBRETINY) || defined(HOST)
  // ArduinoCore-API does not have String::clear() method 8-()
  _temp = asyncsrv::emptyString;
#else
  _temp.clear();
#endif

  // oom ?
  if (header.parseError() == AsyncWebHeader::ParseError::ALLOC_FAIL) {
    return asyncsrv::T_HTTP_503_HEAD;
  }

  // header validity ?
  if (header) {
    const String &name = header.name();
    const String &value = header.value();
    // The copies below can fail to allocate; a member field left empty (its
    // c_str() is then null on ESP32) would mislead handlers, so abort instead.
    if (name.equalsIgnoreCase(T_Host)) {
      _host = value;
      if (value.length() && !_host.length()) {
        async_ws_log_e("Failed to allocate");
        return asyncsrv::T_HTTP_503_HEAD;
      }
    } else if (name.equalsIgnoreCase(T_Content_Type)) {
      _contentType = value.substring(0, value.indexOf(';'));
      // The media type slice is non-empty when the value does not start with
      // ';': an empty result then means the allocation failed.
      if (value.length() && value[0] != ';' && !_contentType.length()) {
        async_ws_log_e("Failed to allocate");
        return asyncsrv::T_HTTP_503_HEAD;
      }
      // Trim _contentType defensively; AsyncWebHeader::parse now strips all
      // leading OWS per RFC 7230, but trim() guards against any future change.
      _contentType.trim();
      if (strncasecmp(value.c_str(), T_MULTIPART_, sizeof(T_MULTIPART_) - 1) == 0) {
        // Delimiter-structured, quote-aware search for the boundary parameter.
        // We scan parameter by parameter (';'-delimited) so that 'boundary='
        // inside a quoted value (e.g. foo="x; boundary=y") is never mistaken
        // for the real parameter.  A ';' inside a quoted-string is not a
        // parameter separator per RFC 2045 §5.1.
        const char *p = value.c_str();
        const char *end = p + value.length();

        // Advance past the media-type to the first ';'
        while (p < end && *p != ';') {
          p++;
        }

        const char *bvdata = nullptr;
        while (p < end) {
          p++;  // consume ';'
          p = skip_ows(p, end);
          if ((size_t)(end - p) > T_BOUNDARY_LEN && strncasecmp(p, T_BOUNDARY, T_BOUNDARY_LEN) == 0) {
            bvdata = p + T_BOUNDARY_LEN;
            break;
          }
          // Advance to the next ';', skipping over any quoted-string value
          while (p < end && *p != ';') {
            if (*p++ == '"') {
              while (p < end && *p != '"') {
                if (*p == '\\' && p + 1 < end) {
                  p++;  // skip quoted-pair
                }
                p++;
              }
              if (p < end) {
                p++;  // skip closing '"'
              }
            }
          }
        }

        if (bvdata == nullptr) {
          // No valid boundary parameter found — cannot parse multipart body.
          async_ws_log_d("Missing multipart boundary parameter, aborting");
          return asyncsrv::T_HTTP_400_HEAD;
        }

        // Strip leading OWS after 'boundary=' — non-RFC but seen in the wild.
        bvdata = skip_ows(bvdata, end);

        // Clear any previous value — duplicate Content-Type headers must not
        // concatenate into the boundary string.
        _boundary = String();

        if (bvdata < end && *bvdata == '"') {
          // Quoted-string: unescape quoted-pairs into _boundary directly.
          bvdata++;  // skip opening '"'
          // Reserve at most 70 chars — the RFC 2046 §5.1 maximum — rather than
          // the full (attacker-controlled) remaining suffix length.
          if (!_boundary.reserve(70)) {
            async_ws_log_e("Failed to allocate");
            return asyncsrv::T_HTTP_503_HEAD;
          }
          bool closed = false;
          while (bvdata < end) {
            char c = *bvdata++;
            if (c == '\\' && bvdata < end) {
              _boundary += *bvdata++;  // quoted-pair: keep only the escaped char
            } else if (c == '"') {
              closed = true;
              break;
            } else {
              _boundary += c;
            }
            // CWE-190 / DoS fix: RFC 2046 §5.1 limits boundary strings to 70 characters.
            if (_boundary.length() > 70) {
              async_ws_log_d("Invalid multipart boundary length (%u), aborting", _boundary.length());
              return asyncsrv::T_HTTP_400_HEAD;
            }
          }
          if (!closed) {
            // Opening quote was never closed — malformed header.
            async_ws_log_d("Invalid multipart boundary (unterminated quote), aborting");
            return asyncsrv::T_HTTP_400_HEAD;
          }
        } else {
          // Token form: value ends at the next ';' or end of string.
          const char *tok_end = bvdata;
          while (tok_end < end && *tok_end != ';') {
            tok_end++;
          }
          tok_end = rtrim_ows(bvdata, tok_end);
          size_t bvlen = (size_t)(tok_end - bvdata);
          // CWE-190 / DoS fix: RFC 2046 §5.1 limits boundary strings to 70 characters.
          if (bvlen == 0 || bvlen > 70) {
            async_ws_log_d("Invalid multipart boundary length (%u), aborting", (unsigned)bvlen);
            return asyncsrv::T_HTTP_400_HEAD;
          }
#ifdef ESP8266
          {
            // ESP8266 Arduino String lacks String(const char*, size_t).
            // bvlen <= 70 is guaranteed above, so a stack buffer is safe.
            char buf[71];
            memcpy(buf, bvdata, bvlen);
            buf[bvlen] = '\0';
            _boundary = String(buf);
          }
#else
          _boundary = String(bvdata, (unsigned int)bvlen);
#endif
        }

        // CWE-190 / DoS fix: final safety net.  The per-branch checks above
        // cover the token path (bvlen == 0 || bvlen > 70) and the quoted-string
        // path (> 70 inside the loop), but an empty quoted-string (boundary="")
        // closes immediately with _boundary still empty and is not rejected
        // by either branch.  Reject it here before _isMultipart is set, so an
        // empty boundary never reaches the multipart body parser (where it
        // would cause --\r\n to be accepted as a delimiter).
        if (_boundary.length() == 0 || _boundary.length() > 70) {
          async_ws_log_d("Invalid multipart boundary length (%u), aborting", _boundary.length());
          return asyncsrv::T_HTTP_400_HEAD;
        }

        _isMultipart = true;
      }
    } else if (name.equalsIgnoreCase(T_Content_Length) || name.equalsIgnoreCase(T_X_Expected_Entity_Length)) {
      // MacOS WebDAVFS uses X-Expected-Entity-Length to indicate the
      // total length of a chunked request body.  It is useful to
      // determine if a PUT can possibly fit in the available space.
      _contentLength = atoi(value.c_str());
    } else if (name.equalsIgnoreCase(T_EXPECT) && value.equalsIgnoreCase(T_100_CONTINUE)) {
      _expectingContinue = true;
    } else if (name.equalsIgnoreCase(T_AUTH)) {
      int space = value.indexOf(' ');
      if (space == -1) {
        _authorization = value;
        // A copy of a non-empty value can only be empty when its allocation
        // failed; abort rather than authenticate against a corrupt token.
        if (value.length() && !_authorization.length()) {
          async_ws_log_e("Failed to allocate");
          return asyncsrv::T_HTTP_503_HEAD;
        }
        _authMethod = AsyncAuthType::AUTH_OTHER;
      } else {
        String method = value.substring(0, space);
        if (space && !method.length()) {
          async_ws_log_e("Failed to allocate");
          return asyncsrv::T_HTTP_503_HEAD;
        }
        if (method.equalsIgnoreCase(T_BASIC)) {
          _authMethod = AsyncAuthType::AUTH_BASIC;
        } else if (method.equalsIgnoreCase(T_DIGEST)) {
          _authMethod = AsyncAuthType::AUTH_DIGEST;
        } else if (method.equalsIgnoreCase(T_BEARER)) {
          _authMethod = AsyncAuthType::AUTH_BEARER;
        } else {
          _authMethod = AsyncAuthType::AUTH_OTHER;
        }
        _authorization = value.substring(space + 1);
        // The credentials slice is non-empty when the value has characters
        // after the space: an empty result then means the allocation failed.
        if (value.length() > (size_t)(space + 1) && !_authorization.length()) {
          async_ws_log_e("Failed to allocate");
          return asyncsrv::T_HTTP_503_HEAD;
        }
      }
    } else if (name.equalsIgnoreCase(T_UPGRADE) && value.equalsIgnoreCase(T_WS)) {
      // WebSocket request can be uniquely identified by header: [Upgrade: websocket]
      // Per RFC 6455 §4.1 the handshake is a GET.  Only classify when the
      // connection is still a plain HTTP connection so a previously detected
      // SSE request (or any other classified type) cannot be clobbered by
      // header ordering.
      if (_method == AsyncWebRequestMethod::HTTP_GET && _reqconntype == RCT_HTTP) {
        _reqconntype = RCT_WS;
      }
    } else if (name.equalsIgnoreCase(T_ACCEPT)) {
      // Scan the value in place instead of allocating a lowercased copy: a copy
      // that fails to allocate is empty with a null c_str() on ESP32, and
      // strstr() on it crashed the device (issue #500).  value.c_str() is valid
      // here because parse() rejects OOM copies before we get here.
      const char *v = value.c_str();
      const size_t vlen = value.length();
      const size_t nlen = sizeof(T_text_event_stream) - 1;
      bool isSSE = false;
      if (vlen >= nlen) {
        for (size_t i = 0; i <= vlen - nlen && !isSSE; i++) {
          isSSE = strncasecmp(v + i, T_text_event_stream, nlen) == 0;
        }
      }
      // Server-Sent Events (HTML §9.2) are GET-only connections negotiated via
      // Accept: text/event-stream.  Only classify when the connection is still
      // a plain HTTP connection so a previously detected WebSocket upgrade
      // cannot be clobbered by header ordering.
      if (isSSE && _method == AsyncWebRequestMethod::HTTP_GET && _reqconntype == RCT_HTTP) {
        // WebEvent request can be uniquely identified by header:  [Accept: text/event-stream]
        _reqconntype = RCT_EVENT;
      }
    } else if (name.equalsIgnoreCase(T_Transfer_Encoding)) {
      // Scan the value in place, token by token, instead of substring copies:
      // a copy that fails to allocate is empty (null c_str() on ESP32), which
      // silently dropped the "chunked" token and desynchronized the body parser
      // (issue #500).  value.c_str() is valid here because parse() rejects
      // OOM copies before we get here.
      const char *v = value.c_str();
      const size_t vlen = value.length();
      const size_t tlen = sizeof(T_chunked) - 1;
      size_t i = 0;
      while (i < vlen) {
        // skip OWS and list separators
        while (i < vlen && (v[i] == ' ' || v[i] == '\t' || v[i] == ',')) {
          i++;
        }
        size_t start = i;
        while (i < vlen && v[i] != ',' && v[i] != ' ' && v[i] != '\t') {
          i++;
        }
        if (i - start == tlen && strncasecmp(v + start, T_chunked, tlen) == 0) {
          _chunkSize = 0;
          _chunkStartIndex = 0;
          _chunkedParseState = CHUNK_LENGTH;
          break;
        }
      }
    }
    _headers.emplace_back(std::move(header));
  }
  return nullptr;
}

const char *AsyncWebServerRequest::_parsePlainPostChar(uint8_t data) {
  if (data && (char)data != '&') {
    // concat() can fail to allocate; a truncated value would silently corrupt
    // the parameter being parsed, so abort the request instead.
    if (!_temp.concat((char)data)) {
      async_ws_log_e("Failed to allocate");
      return asyncsrv::T_HTTP_503_HEAD;
    }
  }
  if (!data || (char)data == '&' || _parsedLength == _contentLength) {
    String name(T_BODY);
    String value(_temp);
    // A copy of a non-empty _temp can only be empty when its allocation
    // failed (c_str() is then null on ESP32); abort instead of storing a
    // corrupt parameter (see issue #500).
    if (_temp.length() && !value.length()) {
      async_ws_log_e("Failed to allocate");
      return asyncsrv::T_HTTP_503_HEAD;
    }
    if (!(_temp.charAt(0) == '{') && !(_temp.charAt(0) == '[') && _temp.indexOf('=') > 0) {
      name = _temp.substring(0, _temp.indexOf('='));
      value = _temp.substring(_temp.indexOf('=') + 1);
      // substring() can fail to allocate: a non-empty slice can never come
      // back empty.  Abort the request instead of storing a corrupt pair.
      if ((_temp.indexOf('=') && !name.length()) || (_temp.length() > (size_t)(_temp.indexOf('=') + 1) && !value.length())) {
        async_ws_log_e("Failed to allocate");
        return asyncsrv::T_HTTP_503_HEAD;
      }
    }
    name = urlDecode(name);
    if (name.length()) {
      _params.emplace_back(name, urlDecode(value), true);
    }

#if defined(TARGET_RP2040) || defined(TARGET_RP2350) || defined(PICO_RP2040) || defined(PICO_RP2350) || defined(LIBRETINY) || defined(HOST)
    // ArduinoCore-API does not have String::clear() method 8-()
    _temp = asyncsrv::emptyString;
#else
    _temp.clear();
#endif
  }
  return nullptr;
}

bool AsyncWebServerRequest::_handleUploadByte(uint8_t data, bool last) {
  // CWE-476 defense-in-depth: never write through a NULL buffer pointer.
  // The primary fix resets _itemIsFile when the buffer is freed, but this guard
  // protects against any future code path that might reach here without one.
  if (_itemBuffer == NULL) {
    return true;
  }

  _itemBuffer[_itemBufferIndex++] = data;

  if (last || _itemBufferIndex == RESPONSE_STREAM_BUFFER_SIZE) {
    // check if authenticated before calling the upload
    if (_handler) {
      _handler->handleUpload(this, _itemFilename, _itemSize - _itemBufferIndex, _itemBuffer, _itemBufferIndex, false);
      if (_sent) {
        // the handler ended the request
        return false;
      }
    }
    _itemBufferIndex = 0;
  }
  return true;
}

enum {
  EXPECT_BOUNDARY,
  PARSE_HEADERS,
  WAIT_FOR_RETURN1,
  EXPECT_FEED1,
  EXPECT_DASH1,
  EXPECT_DASH2,
  BOUNDARY_OR_DATA,
  DASH3_OR_RETURN2,
  EXPECT_FEED2,
  PARSING_FINISHED,
  PARSE_ERROR
};

// Reads the name and filename parameters of a multipart part's
// Content-Disposition header line, e.g.
//   Content-Disposition: form-data; name="file"; filename="a;b.bin"
// Returns false if an allocation failed.
bool AsyncWebServerRequest::_parseDispositionParams(const String &line) {
  const char *p = line.c_str();
  const char *end = p + line.length();

  // skip the header name and the disposition type
  while (p < end && *p != ';') {
    p++;
  }

  while (p < end) {
    p++;  // consume ';'
    p = skip_ows(p, end);
    const char *key = p;
    while (p < end && *p != '=' && *p != ';') {
      p++;
    }
    const size_t keyLen = (size_t)(rtrim_ows(key, p) - key);
    if (p >= end || *p == ';') {
      continue;  // parameter without a value
    }
    p++;  // consume '='
    p = skip_ows(p, end);

    String value;
    if (p < end && *p == '"') {
      p++;  // opening quote
      while (p < end && *p != '"') {
        // Browsers and curl send backslashes literally (e.g. a Windows path
        // or a name ending in a backslash), while older clients escape quotes
        // as \". So a backslash only escapes a quote that does not end the
        // value, i.e. one that is not followed by OWS and ';' or the line end.
        if (*p == '\\' && p + 1 < end && p[1] == '"') {
          const char *after = skip_ows(p + 2, end);
          if (after < end && *after != ';') {
            p++;
          }
        }
        if (!value.concat(*p)) {
          return false;
        }
        p++;
      }
      if (p < end) {
        p++;  // closing quote
      }
      while (p < end && *p != ';') {
        p++;
      }
    } else {
      const char *start = p;
      while (p < end && *p != ';') {
        p++;
      }
      const char *stop = rtrim_ows(start, p);
      for (const char *c = start; c < stop; c++) {
        if (!value.concat(*c)) {
          return false;
        }
      }
    }

    if (keyLen == sizeof(T_name) - 1 && strncasecmp(key, T_name, keyLen) == 0) {
      _itemName = value;
      if (value.length() && !_itemName.length()) {
        return false;
      }
    } else if (keyLen == sizeof(T_filename) - 1 && strncasecmp(key, T_filename, keyLen) == 0) {
      _itemFilename = value;
      if (value.length() && !_itemFilename.length()) {
        return false;
      }
      _itemIsFile = true;
    }
  }
  return true;
}

const char *AsyncWebServerRequest::_parseMultipartPostByte(uint8_t data, bool last) {
#define itemWriteByte(b)                        \
  do {                                          \
    _itemSize++;                                \
    if (_itemIsFile) {                          \
      if (!_handleUploadByte(b, last))          \
        return REQUEST_ENDED;                   \
    } else if (!_itemValue.concat((char)(b))) { \
      /* truncated item value: abort */         \
      async_ws_log_e("Failed to allocate");     \
      return asyncsrv::T_HTTP_503_HEAD;         \
    }                                           \
  } while (0)

  if (!_parsedLength) {
    _multiParseState = EXPECT_BOUNDARY;
    _temp = asyncsrv::emptyString;
    _itemName = asyncsrv::emptyString;
    _itemFilename = asyncsrv::emptyString;
    _itemType = asyncsrv::emptyString;
  }

  if (_multiParseState == WAIT_FOR_RETURN1) {
    if (data != '\r') {
      itemWriteByte(data);
    } else {
      _multiParseState = EXPECT_FEED1;
    }
  } else if (_multiParseState == EXPECT_BOUNDARY) {
    // Note: when _parsedLength < 2, the subtractions below (_parsedLength - 2
    // and _parsedLength - 3) wrap around to very large size_t values.  This is
    // intentional: the wrapped values are always greater than _boundary.length()
    // (which is at most 70), so those comparisons evaluate to false and the
    // first two bytes (the '--' prefix) are consumed without error.
    if (_parsedLength < 2 && data != '-') {
      _multiParseState = PARSE_ERROR;
      return nullptr;
    } else if (_parsedLength - 2 < _boundary.length() && _boundary.c_str()[_parsedLength - 2] != data) {
      _multiParseState = PARSE_ERROR;
      return nullptr;
    } else if (_parsedLength - 2 == _boundary.length() && data != '\r') {
      _multiParseState = PARSE_ERROR;
      return nullptr;
    } else if (_parsedLength - 3 == _boundary.length()) {
      if (data != '\n') {
        _multiParseState = PARSE_ERROR;
        return nullptr;
      }
      _multiParseState = PARSE_HEADERS;
      _itemIsFile = false;
    }
  } else if (_multiParseState == PARSE_HEADERS) {
    if ((char)data != '\r' && (char)data != '\n') {
      // A truncated item header line would misidentify the part; abort on
      // allocation failure rather than continue with a corrupt line.
      if (!_temp.concat((char)data)) {
        async_ws_log_e("Failed to allocate");
        return asyncsrv::T_HTTP_503_HEAD;
      }
    }
    if ((char)data == '\n') {
      if (_temp.length()) {
        if (_temp.length() > 12 && _temp.substring(0, 12).equalsIgnoreCase(T_Content_Type)) {
          _itemType = _temp.substring(14);
          _itemIsFile = true;
        } else if (_temp.length() > 19 && _temp.substring(0, 19).equalsIgnoreCase(T_Content_Disposition)) {
          // Parameters are separated by ';' outside quoted strings, values
          // are tokens or quoted strings (RFC 7578 §4.2, RFC 6266 §4.1).
          // Browsers send ';' inside quoted filenames unescaped.
          if (!_parseDispositionParams(_temp)) {
            async_ws_log_e("Failed to allocate");
            return asyncsrv::T_HTTP_503_HEAD;
          }
          // Add the parameters from the content-disposition header to the param list, flagged as POST and File,
          // so that they can be retrieved using getParam(name, isPost=true, isFile=true)
          // in the upload handler to correctly handle multiple file uploads within the same request.
          // Example: Content-Disposition: form-data; name="fw"; filename="firmware.bin"
          // See: https://github.com/ESP32Async/ESPAsyncWebServer/discussions/328
          if (_itemIsFile && _itemName.length() && _itemFilename.length()) {
            // add new parameters for this content-disposition
            _params.emplace_back(T_name, _itemName, true, true);
            _params.emplace_back(T_filename, _itemFilename, true, true);
          }
        }
        _temp = asyncsrv::emptyString;
      } else {
        _multiParseState = WAIT_FOR_RETURN1;
        // value starts from here
        _itemSize = 0;
        _itemStartIndex = _parsedLength;
        _itemValue = asyncsrv::emptyString;
        if (_itemIsFile) {
          if (_itemBuffer) {
            free(_itemBuffer);
          }
          _itemBuffer = (uint8_t *)malloc(RESPONSE_STREAM_BUFFER_SIZE);
          if (_itemBuffer == NULL) {
            async_ws_log_e("Failed to allocate");
            return asyncsrv::T_HTTP_503_HEAD;
          }
          _itemBufferIndex = 0;
        }
      }
    }
  } else if (_multiParseState == EXPECT_FEED1) {
    if (data != '\n') {
      _multiParseState = WAIT_FOR_RETURN1;
      itemWriteByte('\r');
      return _parseMultipartPostByte(data, last);
    } else {
      _multiParseState = EXPECT_DASH1;
    }
  } else if (_multiParseState == EXPECT_DASH1) {
    if (data != '-') {
      _multiParseState = WAIT_FOR_RETURN1;
      itemWriteByte('\r');
      itemWriteByte('\n');
      return _parseMultipartPostByte(data, last);
    } else {
      _multiParseState = EXPECT_DASH2;
    }
  } else if (_multiParseState == EXPECT_DASH2) {
    if (data != '-') {
      _multiParseState = WAIT_FOR_RETURN1;
      itemWriteByte('\r');
      itemWriteByte('\n');
      itemWriteByte('-');
      return _parseMultipartPostByte(data, last);
    } else {
      _multiParseState = BOUNDARY_OR_DATA;
      _boundaryPosition = 0;
    }
  } else if (_multiParseState == BOUNDARY_OR_DATA) {
    if (_boundaryPosition < _boundary.length() && _boundary.c_str()[_boundaryPosition] != data) {
      _multiParseState = WAIT_FOR_RETURN1;
      itemWriteByte('\r');
      itemWriteByte('\n');
      itemWriteByte('-');
      itemWriteByte('-');
      // CWE-190 fix: loop variable was uint8_t, matching the old type of
      // _boundaryPosition.  Changed to size_t for consistency.
      for (size_t i = 0; i < _boundaryPosition; i++) {
        itemWriteByte(_boundary.c_str()[i]);
      }
      return _parseMultipartPostByte(data, last);
    } else if (_boundaryPosition == _boundary.length() - 1) {
      _multiParseState = DASH3_OR_RETURN2;
      if (!_itemIsFile) {
        _params.emplace_back(_itemName, _itemValue, true);
      } else {
        if (_handler) {
          _handler->handleUpload(this, _itemFilename, _itemSize - _itemBufferIndex, _itemBuffer, _itemBufferIndex, true);
          if (_sent) {
            return REQUEST_ENDED;
          }
        }
        _itemBufferIndex = 0;
        _params.emplace_back(_itemName, _itemFilename, true, true, _itemSize);
        // remove previous occurrence(s) of content-disposition parameters for this upload
        _params.remove_if([this](const AsyncWebParameter &p) {
          return p.isPost() && p.isFile() && (p.name() == T_name || p.name() == T_filename);
        });
        free(_itemBuffer);
        _itemBuffer = nullptr;
        // CWE-476 fix: _itemIsFile must be cleared when the buffer is freed.
        // Otherwise, if the next byte does not confirm a clean boundary close
        // (e.g. '--<boundary>' appeared in the file data by coincidence), the
        // rewind logic in DASH3_OR_RETURN2 / EXPECT_FEED2 calls itemWriteByte()
        // which dereferences the now-NULL _itemBuffer and crashes (DoS).
        _itemIsFile = false;
      }

    } else {
      _boundaryPosition++;
    }
  } else if (_multiParseState == DASH3_OR_RETURN2) {
    if (data == '-' && (_contentLength - _parsedLength - 4) != 0) {
      // os_printf("ERROR: The parser got to the end of the POST but is expecting %u bytes more!\nDrop an issue so we can have more info on the matter!\n", _contentLength - _parsedLength - 4);
      _contentLength = _parsedLength + 4;  // lets close the request gracefully
    }
    if (data == '\r') {
      _multiParseState = EXPECT_FEED2;
    } else if (data == '-' && _contentLength == (_parsedLength + 4)) {
      _multiParseState = PARSING_FINISHED;
    } else {
      _multiParseState = WAIT_FOR_RETURN1;
      itemWriteByte('\r');
      itemWriteByte('\n');
      itemWriteByte('-');
      itemWriteByte('-');
      for (size_t i = 0; i < _boundary.length(); i++) {
        itemWriteByte(_boundary.c_str()[i]);
      }
      return _parseMultipartPostByte(data, last);
    }
  } else if (_multiParseState == EXPECT_FEED2) {
    if (data == '\n') {
      _multiParseState = PARSE_HEADERS;
      _itemIsFile = false;
    } else {
      _multiParseState = WAIT_FOR_RETURN1;
      itemWriteByte('\r');
      itemWriteByte('\n');
      itemWriteByte('-');
      itemWriteByte('-');
      for (size_t i = 0; i < _boundary.length(); i++) {
        itemWriteByte(_boundary.c_str()[i]);
      }
      itemWriteByte('\r');
      return _parseMultipartPostByte(data, last);
    }
  }
  return nullptr;
}

const char *AsyncWebServerRequest::_parseLine() {
  if (_parseState == PARSE_REQ_START) {
    if (!_temp.length() || !_parseReqHead()) {
      return asyncsrv::T_HTTP_400_HEAD;
    }
    _parseState = PARSE_REQ_HEADERS;
    return nullptr;
  }

  if (_parseState == PARSE_REQ_HEADERS) {
    if (!_temp.length()) {
      // end of headers
      _server->_rewriteRequest(this);
      if (!_server->_attachHandler(this)) {
        return REQUEST_ENDED;
      }
      if (_expectingContinue) {
        // Write the literal directly: wrapping it in a String allocates (it
        // exceeds String's small-buffer optimization), and an OOM'd String
        // would be empty and silently swallow the 100 Continue (the client
        // would then stall until its own continue timeout).  A failed write
        // here is harmless for the same reason: the client recovers on its
        // own, and the request can still be processed normally.
        _client->write(T_HTTP_100_CONT, sizeof(T_HTTP_100_CONT) - 1);
      }
      if (_contentLength || _chunkedParseState != CHUNK_NONE) {
        _parseState = PARSE_REQ_BODY;
      } else {
        _parseState = PARSE_REQ_END;
      }
    } else {
      return _parseReqHeader();
    }
  }
  return nullptr;
}

void AsyncWebServerRequest::_runMiddlewareChain() {
  if (_handler && _handler->mustSkipServerMiddlewares()) {
    _handler->_runChain(this, [this]() {
      _handler->handleRequest(this);
    });
  } else {
    _server->_runChain(this, [this]() {
      if (_handler) {
        _handler->_runChain(this, [this]() {
          _handler->handleRequest(this);
        });
      }
    });
  }
}

void AsyncWebServerRequest::_send() {
  if (!_sent && !_paused) {
    // async_ws_log_d("AsyncWebServerRequest::_send()");

    // user did not create a response ?
    if (!_response) {
      send(501, T_text_plain, "Handler did not handle the request");
    }

    // response is not valid ?
    if (_response && !_response->_sourceValid()) {
      send(500, T_text_plain, "Invalid data in handler");
    }

    // no response could be built at all (out of memory): give up on this
    // connection instead of dereferencing a null response
    if (!_response) {
      async_ws_log_e("Failed to allocate");
      sendRawResponse(asyncsrv::T_HTTP_503_HEAD, true);
      return;
    }

    // here, we either have a response given from user or one of the two above
    _client->setRxTimeout(0);
    _response->_respond(this);
    _sent = true;
    if (_response->_finished()) {
      _completeRequest();
    }
  }
}

AsyncWebServerRequestPtr AsyncWebServerRequest::pause() {
  if (_paused) {
    return _this;
  }
  client()->setRxTimeout(0);
  _paused = true;
  return _this;
}

void AsyncWebServerRequest::abort() {
  if (!_sent) {
    _sent = true;
    _paused = false;
    _parseState = PARSE_REQ_END;
    async_ws_log_v("Abort request: %s", _url.c_str());
    _client->abort();
  }
}

void AsyncWebServerRequest::sendRawResponse(const char *response, bool addContentLength) {
  // write() queues the head and flushes; the head outlives the request, so
  // nothing need wait for its ACK
  if (!_sent && _client) {
    _sent = true;
    _paused = false;
    _parseState = PARSE_REQ_END;
    size_t len = strlen(response);
    if (!addContentLength) {
      _client->write(response, len);
      _client->close();  // the close may be all that ends the response
      return;
    }
    _client->add(response, len - 2);  // up to the head's blank line
    _client->write(asyncsrv::T_CONTENT_LENGTH_0, sizeof(asyncsrv::T_CONTENT_LENGTH_0) - 1);
    _leaveCloseToClient();
  }
}

size_t AsyncWebServerRequest::headers() const {
  return _headers.size();
}

bool AsyncWebServerRequest::hasHeader(const char *name) const {
  for (const auto &h : _headers) {
    if (h.name().equalsIgnoreCase(name)) {
      return true;
    }
  }
  return false;
}

#ifdef ESP8266
bool AsyncWebServerRequest::hasHeader(const __FlashStringHelper *data) const {
  return hasHeader(String(data));
}
#endif

const AsyncWebHeader *AsyncWebServerRequest::getHeader(const char *name) const {
  auto iter = std::find_if(std::begin(_headers), std::end(_headers), [&name](const AsyncWebHeader &header) {
    return header.name().equalsIgnoreCase(name);
  });
  return (iter == std::end(_headers)) ? nullptr : &(*iter);
}

#ifdef ESP8266
const AsyncWebHeader *AsyncWebServerRequest::getHeader(const __FlashStringHelper *data) const {
  PGM_P p = reinterpret_cast<PGM_P>(data);
  size_t n = strlen_P(p);
  char *name = (char *)malloc(n + 1);
  if (name) {
    strcpy_P(name, p);
    const AsyncWebHeader *result = getHeader(String(name));
    free(name);
    return result;
  } else {
    return nullptr;
  }
}
#endif

const AsyncWebHeader *AsyncWebServerRequest::getHeader(size_t num) const {
  if (num >= _headers.size()) {
    return nullptr;
  }
  return &(*std::next(_headers.cbegin(), num));
}

size_t AsyncWebServerRequest::getHeaderNames(std::vector<const char *> &names) const {
  const size_t size = names.size();
  for (const auto &h : _headers) {
    names.push_back(h.name().c_str());
  }
  return names.size() - size;
}

bool AsyncWebServerRequest::removeHeader(const char *name) {
  const size_t size = _headers.size();
  _headers.remove_if([name](const AsyncWebHeader &header) {
    return header.name().equalsIgnoreCase(name);
  });
  return size != _headers.size();
}

size_t AsyncWebServerRequest::params() const {
  return _params.size();
}

bool AsyncWebServerRequest::hasParam(const char *name, bool post, bool file) const {
  for (const auto &p : _params) {
    if (p.name().equals(name) && p.isPost() == post && p.isFile() == file) {
      return true;
    }
  }
  return false;
}

const AsyncWebParameter *AsyncWebServerRequest::getParam(const char *name, bool post, bool file) const {
  for (const auto &p : _params) {
    if (p.name() == name && p.isPost() == post && p.isFile() == file) {
      return &p;
    }
  }
  return nullptr;
}

#ifdef ESP8266
const AsyncWebParameter *AsyncWebServerRequest::getParam(const __FlashStringHelper *data, bool post, bool file) const {
  return getParam(String(data), post, file);
}
#endif

const AsyncWebParameter *AsyncWebServerRequest::getParam(size_t num) const {
  if (num >= _params.size()) {
    return nullptr;
  }
  return &(*std::next(_params.cbegin(), num));
}

const String &AsyncWebServerRequest::getAttribute(const char *name, const String &defaultValue) const {
  auto it = _attributes.find(name);
  return it != _attributes.end() ? it->second : defaultValue;
}
bool AsyncWebServerRequest::getAttribute(const char *name, bool defaultValue) const {
  auto it = _attributes.find(name);
  return it != _attributes.end() ? it->second == "1" : defaultValue;
}
long AsyncWebServerRequest::getAttribute(const char *name, long defaultValue) const {
  auto it = _attributes.find(name);
  return it != _attributes.end() ? it->second.toInt() : defaultValue;
}
float AsyncWebServerRequest::getAttribute(const char *name, float defaultValue) const {
  auto it = _attributes.find(name);
  return it != _attributes.end() ? it->second.toFloat() : defaultValue;
}
double AsyncWebServerRequest::getAttribute(const char *name, double defaultValue) const {
  auto it = _attributes.find(name);
  return it != _attributes.end() ? it->second.toDouble() : defaultValue;
}

AsyncWebServerResponse *AsyncWebServerRequest::beginResponse(int code, const char *contentType, const char *content, AwsTemplateProcessor callback) {
  if (callback) {
    return new (std::nothrow) AsyncProgmemResponse(code, contentType, (const uint8_t *)content, strlen(content), callback);
  }
  return new (std::nothrow) AsyncBasicResponse(code, contentType, content);
}

AsyncWebServerResponse *
  AsyncWebServerRequest::beginResponse(int code, const char *contentType, const uint8_t *content, size_t len, AwsTemplateProcessor callback) {
  return new (std::nothrow) AsyncProgmemResponse(code, contentType, content, len, callback);
}

AsyncWebServerResponse *
  AsyncWebServerRequest::beginResponse(FS &fs, const String &path, const char *contentType, bool download, AwsTemplateProcessor callback) {
  if (fs.exists(path) || (!download && fs.exists(path + T__gz))) {
    return new (std::nothrow) AsyncFileResponse(fs, path, contentType, download, callback);
  }
  return NULL;
}

AsyncWebServerResponse *
  AsyncWebServerRequest::beginResponse(File content, const String &path, const char *contentType, bool download, AwsTemplateProcessor callback) {
  if (content == true) {
    return new (std::nothrow) AsyncFileResponse(content, path, contentType, download, callback);
  }
  return NULL;
}

AsyncWebServerResponse *AsyncWebServerRequest::beginResponse(Stream &stream, const char *contentType, size_t len, AwsTemplateProcessor callback) {
  return new (std::nothrow) AsyncStreamResponse(stream, contentType, len, callback);
}

AsyncWebServerResponse *
  AsyncWebServerRequest::beginResponse(const char *contentType, size_t len, AwsResponseFiller callback, AwsTemplateProcessor templateCallback) {
  return new (std::nothrow) AsyncCallbackResponse(contentType, len, callback, templateCallback);
}

AsyncWebServerResponse *
  AsyncWebServerRequest::beginChunkedResponse(const char *contentType, AwsResponseFiller callback, AwsTemplateProcessor templateCallback) {
  if (_version) {
    return new (std::nothrow) AsyncChunkedResponse(contentType, callback, templateCallback);
  }
  return new (std::nothrow) AsyncCallbackResponse(contentType, 0, callback, templateCallback);
}

AsyncResponseStream *AsyncWebServerRequest::beginResponseStream(const char *contentType, size_t bufferSize) {
  return new (std::nothrow) AsyncResponseStream(contentType, bufferSize);
}

AsyncWebServerResponse *AsyncWebServerRequest::beginResponse_P(int code, const String &contentType, PGM_P content, AwsTemplateProcessor callback) {
  return new (std::nothrow) AsyncProgmemResponse(code, contentType, (const uint8_t *)content, strlen_P(content), callback);
}

void AsyncWebServerRequest::send(AsyncWebServerResponse *response) {
  // request is already sent on the wire ?
  if (_sent) {
    delete response;
    return;
  }

  // if we already had a response, delete it and replace it with the new one
  if (_response) {
    delete _response;
  }
  _response = response;

  // a null response means the caller could not allocate it: fall back to a
  // plain 500 so _send() never dereferences a null _response
  if (_response == NULL && !_paused) {
    _response = new (std::nothrow) AsyncBasicResponse(500, T_text_plain, "Insufficient memory");
    if (_response == NULL) {
      // not even the fallback could be allocated: give up on this connection
      async_ws_log_e("Failed to allocate");
      sendRawResponse(asyncsrv::T_HTTP_503_HEAD, true);
      return;
    }
  }

  // if request was paused, we need to send the response now
  if (_paused) {
    _paused = false;
    _send();
  }
}

void AsyncWebServerRequest::redirect(const char *url, int code) {
  AsyncWebServerResponse *response = beginResponse(code);
  if (!response) {
    // beginResponse could not allocate: send() would dereference a null
    // response, so abort the request instead.
    async_ws_log_e("Failed to allocate");
    sendRawResponse(asyncsrv::T_HTTP_503_HEAD, true);
    return;
  }
  response->addHeader(T_LOCATION, url);
  send(response);
}

bool AsyncWebServerRequest::authenticate(
  const char *username, const char *password, const char *realm, bool passwordIsHash, const char *nonce, const char *opaque, const char *uri
) const {
  if (_authorization.length()) {
    if (_authMethod == AsyncAuthType::AUTH_DIGEST) {
      return _authenticateDigest(username, password, realm, passwordIsHash, nonce, opaque, uri);
    } else if (!passwordIsHash) {
      return checkBasicAuthentication(_authorization.c_str(), username, password);
    } else {
      return _authorization.equals(password);
    }
  }
  return false;
}

bool AsyncWebServerRequest::_authenticateDigest(
  const char *username, const char *password, const char *realm, bool passwordIsHash, const char *nonce, const char *opaque, const char *uri
) const {
  _reAuthRequired = false;
  if (!_authorization.length()) {
    return false;
  }

  // stateless anti-replay validation; nonce/opaque/uri are caller overrides,
  // so when any of them is set the caller takes that specific check over
  const AsyncWebServer::DigestAuthContext *digest = _server->_digestAuthContext();
  if (digest == nullptr) {
    return false;
  }
  DigestAuthStatus status = checkDigestAuthentication(
    _authorization.c_str(), methodToString(), username, password, realm, passwordIsHash, digest->secret, digest->nonceTtl, nonce, opaque, uri
  );
  // stale ?
  if (status == DigestAuthStatus::DIGEST_AUTH_STALE_NONCE) {
    _reAuthRequired = true;
  }
  return status == DigestAuthStatus::DIGEST_AUTH_SUCCESS;
}

bool AsyncWebServerRequest::authenticate(const char *hash) const {
  if (!_authorization.length() || hash == NULL) {
    return false;
  }

  if (_authMethod == AsyncAuthType::AUTH_DIGEST) {
    String hStr = String(hash);
    int separator = hStr.indexOf(':');
    if (separator <= 0) {
      return false;
    }
    String username = hStr.substring(0, separator);
    hStr = hStr.substring(separator + 1);
    separator = hStr.indexOf(':');
    if (separator <= 0) {
      return false;
    }
    String realm = hStr.substring(0, separator);
    hStr = hStr.substring(separator + 1);
    return _authenticateDigest(username.c_str(), hStr.c_str(), realm.c_str(), true, NULL, NULL, NULL);
  }

  // Basic Auth, Bearer Auth, or other
  return (_authorization.equals(hash));
}

void AsyncWebServerRequest::requestAuthentication(AsyncAuthType method, const char *realm, const char *_authFailMsg) {
  if (!realm) {
    realm = T_LOGIN_REQ;
  }

  AsyncWebServerResponse *r = _authFailMsg ? beginResponse(401, T_text_html, _authFailMsg) : beginResponse(401);
  if (!r) {
    // beginResponse could not allocate: the switch below would dereference
    // a null response, so abort the request instead.
    async_ws_log_e("Failed to allocate");
    sendRawResponse(asyncsrv::T_HTTP_503_HEAD, true);
    return;
  }

  switch (method) {
    case AsyncAuthType::AUTH_BASIC:
    {
      String header;
      if (header.reserve(sizeof(T_BASIC_REALM) - 1 + strlen(realm) + 1)) {
        header.concat(T_BASIC_REALM);
        header.concat(realm);
        header.concat('"');
        r->addHeader(T_WWW_AUTH, header.c_str());
      } else {
        async_ws_log_e("Failed to allocate");
        delete r;
        sendRawResponse(asyncsrv::T_HTTP_503_HEAD, true);
        return;
      }

      break;
    }
    case AsyncAuthType::AUTH_DIGEST:
    {
      // stateless anti-replay scheme: the nonce embeds its
      // issuing time, signed with the per-instance secret, so it can be validated
      // later without any server-side storage. The opaque is derived from the
      // same secret and identifies this server instance.
      const AsyncWebServer::DigestAuthContext *digest = _server->_digestAuthContext();
      if (digest == nullptr) {
        delete r;
        sendRawResponse(asyncsrv::T_HTTP_503_HEAD, true);
        return;
      }
      const String nonce = generateDigestNonce(digest->secret, millis());
      const String &opaque = digest->opaque;
      if (nonce.length() && opaque.length()) {
        // Digest realm="<realm>", qop="auth", nonce="<nonce>", opaque="<opaque>"[, stale=true]
        size_t len = sizeof(T_DIGEST_) - 1 + sizeof(T_realm__) - 1 + strlen(realm) + sizeof(T_auth_nonce) - 1 + nonce.length() + sizeof(T__opaque) - 1
                     + opaque.length() + 1;
        if (_reAuthRequired) {
          len += sizeof(T_stale_true) - 1;
        }
        String header;
        if (!header.reserve(len)) {
          async_ws_log_e("Failed to allocate");
          delete r;
          sendRawResponse(asyncsrv::T_HTTP_503_HEAD, true);
          return;
        }
        header.concat(T_DIGEST_);
        header.concat(T_realm__);
        header.concat(realm);
        header.concat(T_auth_nonce);  // ends with an opening quote for the nonce
        header.concat(nonce);
        header.concat(T__opaque);  // starts with a closing quote for the nonce
        header.concat(opaque);
        header.concat((char)0x22);  // '"'
        if (_reAuthRequired) {
          header.concat(T_stale_true);
        }
        r->addHeader(T_WWW_AUTH, header.c_str());
      } else {
        async_ws_log_e("Failed to allocate");
        delete r;
        sendRawResponse(asyncsrv::T_HTTP_503_HEAD, true);
        return;
      }
      break;
    }
    default: break;
  }

  send(r);
}

bool AsyncWebServerRequest::hasArg(const char *name) const {
  for (const auto &arg : _params) {
    if (arg.name() == name) {
      return true;
    }
  }
  return false;
}

#ifdef ESP8266
bool AsyncWebServerRequest::hasArg(const __FlashStringHelper *data) const {
  return hasArg(String(data).c_str());
}
#endif

const String &AsyncWebServerRequest::arg(const char *name) const {
  for (const auto &arg : _params) {
    if (arg.name() == name) {
      return arg.value();
    }
  }
  return asyncsrv::emptyString;
}

#ifdef ESP8266
const String &AsyncWebServerRequest::arg(const __FlashStringHelper *data) const {
  return arg(String(data).c_str());
}
#endif

const String &AsyncWebServerRequest::arg(size_t i) const {
  const AsyncWebParameter *p = getParam(i);
  return p ? p->value() : asyncsrv::emptyString;
}

const String &AsyncWebServerRequest::argName(size_t i) const {
  const AsyncWebParameter *p = getParam(i);
  return p ? p->name() : asyncsrv::emptyString;
}

const String &AsyncWebServerRequest::header(const char *name) const {
  const AsyncWebHeader *h = getHeader(name);
  return h ? h->value() : asyncsrv::emptyString;
}

#ifdef ESP8266
const String &AsyncWebServerRequest::header(const __FlashStringHelper *data) const {
  return header(String(data).c_str());
};
#endif

const String &AsyncWebServerRequest::header(size_t i) const {
  const AsyncWebHeader *h = getHeader(i);
  return h ? h->value() : asyncsrv::emptyString;
}

const String &AsyncWebServerRequest::headerName(size_t i) const {
  const AsyncWebHeader *h = getHeader(i);
  return h ? h->name() : asyncsrv::emptyString;
}

String AsyncWebServerRequest::urlDecode(const String &text) const {
  char temp[] = "0x00";
  unsigned int len = text.length();
  unsigned int i = 0;
  String decoded;
  // Allocate the string internal buffer - never longer from source text
  if (!decoded.reserve(len)) {
    async_ws_log_e("Failed to allocate");
    return asyncsrv::emptyString;
  }
  while (i < len) {
    char decodedChar;
    char encodedChar = text.charAt(i++);
    if ((encodedChar == '%') && (i + 1 < len)) {
      temp[2] = text.charAt(i++);
      temp[3] = text.charAt(i++);
      decodedChar = strtol(temp, NULL, 16);
    } else if (encodedChar == '+') {
      decodedChar = ' ';
    } else {
      decodedChar = encodedChar;  // normal ascii char
    }
    decoded.concat(decodedChar);
  }
  return decoded;
}

const char *AsyncWebServerRequest::requestedConnTypeToString() const {
  switch (_reqconntype) {
    case RCT_HTTP:  return T_RCT_HTTP;
    case RCT_WS:    return T_RCT_WS;
    case RCT_EVENT: return T_RCT_EVENT;
    default:        return T_ERROR;
  }
}

AsyncClient *AsyncWebServerRequest::clientRelease() {
  AsyncClient *c = _client;
  _client = nullptr;
  // Ensure the client object no longer refers to us
  c->onError({}, nullptr);
  c->onAck({}, nullptr);
  c->onDisconnect({}, nullptr);
  c->onTimeout({}, nullptr);
  c->onData({}, nullptr);
  c->onPoll({}, nullptr);
  // Now that we are no longer bound to the client, self-destruct at the earliest opportunity by moving the shared pointer to a local.
  // This will decrement the reference count and delete the object when this function ends if there are no other references.
  // If this function is called by an _onAck handler or the like, the local lock will keep the request object in scope until the handler returns, preventing a use-after-free.
  std::shared_ptr<AsyncWebServerRequest> destroy_self = std::move(_this);
  return c;
}

namespace asyncsrv {
// WebRequestMethod conversions
WebRequestMethod stringToMethod(const String &m) {
  if (m == T_GET) {
    return AsyncWebRequestMethod::HTTP_GET;
  } else if (m == T_POST) {
    return AsyncWebRequestMethod::HTTP_POST;
  } else if (m == T_DELETE) {
    return AsyncWebRequestMethod::HTTP_DELETE;
  } else if (m == T_PUT) {
    return AsyncWebRequestMethod::HTTP_PUT;
  } else if (m == T_PATCH) {
    return AsyncWebRequestMethod::HTTP_PATCH;
  } else if (m == T_HEAD) {
    return AsyncWebRequestMethod::HTTP_HEAD;
  } else if (m == T_OPTIONS) {
    return AsyncWebRequestMethod::HTTP_OPTIONS;
  } else if (m == T_TRACE) {
    return AsyncWebRequestMethod::HTTP_TRACE;
  } else if (m == T_CONNECT) {
    return AsyncWebRequestMethod::HTTP_CONNECT;
  } else if (m == T_PURGE) {
    return AsyncWebRequestMethod::HTTP_PURGE;
  } else if (m == T_LINK) {
    return AsyncWebRequestMethod::HTTP_LINK;
  } else if (m == T_UNLINK) {
    return AsyncWebRequestMethod::HTTP_UNLINK;
  } else if (m == T_PROPFIND) {
    return AsyncWebRequestMethod::HTTP_PROPFIND;
  } else if (m == T_LOCK) {
    return AsyncWebRequestMethod::HTTP_LOCK;
  } else if (m == T_UNLOCK) {
    return AsyncWebRequestMethod::HTTP_UNLOCK;
  } else if (m == T_PROPPATCH) {
    return AsyncWebRequestMethod::HTTP_PROPPATCH;
  } else if (m == T_MKCOL) {
    return AsyncWebRequestMethod::HTTP_MKCOL;
  } else if (m == T_MOVE) {
    return AsyncWebRequestMethod::HTTP_MOVE;
  } else if (m == T_COPY) {
    return AsyncWebRequestMethod::HTTP_COPY;
  } else if (m == T_SEARCH) {
    return AsyncWebRequestMethod::HTTP_SEARCH;
  } else if (m == T_BIND) {
    return AsyncWebRequestMethod::HTTP_BIND;
  } else if (m == T_REBIND) {
    return AsyncWebRequestMethod::HTTP_REBIND;
  } else if (m == T_UNBIND) {
    return AsyncWebRequestMethod::HTTP_UNBIND;
  } else if (m == T_ACL) {
    return AsyncWebRequestMethod::HTTP_ACL;
  } else if (m == T_QUERY) {
    return AsyncWebRequestMethod::HTTP_QUERY;
  } else {
    return AsyncWebRequestMethod::HTTP_INVALID;
  }
}

const char *methodToString(WebRequestMethod method) {
  switch (method) {
    case AsyncWebRequestMethod::HTTP_DELETE: return T_DELETE;
    case AsyncWebRequestMethod::HTTP_GET:    return T_GET;
    case AsyncWebRequestMethod::HTTP_HEAD:   return T_HEAD;
    case AsyncWebRequestMethod::HTTP_POST:   return T_POST;
    case AsyncWebRequestMethod::HTTP_PUT:    return T_PUT;
    /* pathological */
    case AsyncWebRequestMethod::HTTP_CONNECT: return T_CONNECT;
    case AsyncWebRequestMethod::HTTP_OPTIONS: return T_OPTIONS;
    case AsyncWebRequestMethod::HTTP_TRACE:   return T_TRACE;
    /* WebDAV */
    case AsyncWebRequestMethod::HTTP_COPY:      return T_COPY;
    case AsyncWebRequestMethod::HTTP_LOCK:      return T_LOCK;
    case AsyncWebRequestMethod::HTTP_MKCOL:     return T_MKCOL;
    case AsyncWebRequestMethod::HTTP_MOVE:      return T_MOVE;
    case AsyncWebRequestMethod::HTTP_PROPFIND:  return T_PROPFIND;
    case AsyncWebRequestMethod::HTTP_PROPPATCH: return T_PROPPATCH;
    case AsyncWebRequestMethod::HTTP_SEARCH:    return T_SEARCH;
    case AsyncWebRequestMethod::HTTP_UNLOCK:    return T_UNLOCK;
    case AsyncWebRequestMethod::HTTP_BIND:      return T_BIND;
    case AsyncWebRequestMethod::HTTP_REBIND:    return T_REBIND;
    case AsyncWebRequestMethod::HTTP_UNBIND:    return T_UNBIND;
    case AsyncWebRequestMethod::HTTP_ACL:       return T_ACL;
    /* RFC-5789 */
    case AsyncWebRequestMethod::HTTP_PATCH: return T_PATCH;
    case AsyncWebRequestMethod::HTTP_PURGE: return T_PURGE;
    /* RFC-2068, section 19.6.1.2 */
    case AsyncWebRequestMethod::HTTP_LINK:   return T_LINK;
    case AsyncWebRequestMethod::HTTP_UNLINK: return T_UNLINK;
    /* RFC 10008 */
    case AsyncWebRequestMethod::HTTP_QUERY: return T_QUERY;
    // Unsupported
    default: return T_UNKNOWN;
  }
}
}  // namespace asyncsrv
