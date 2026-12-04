#include "ESP32-RTSPServer.h"
#include <errno.h>

void RTSPServer::wrapInHTTP(const char* buffer, size_t len, char* response, size_t maxLen) {
  snprintf(response, maxLen,
           "HTTP/1.1 200 OK\r\n"
           "Content-Type: application/x-rtsp-tunnelled\r\n"
           "Content-Length: %u\r\n"
           "Pragma: no-cache\r\n"
           "Cache-Control: no-cache\r\n"
           "\r\n"
           "%s",
           static_cast<unsigned>(len), buffer);
}

void RTSPServer::handleOptions(char* request, RTSP_Session& session) {
  (void)request;
  char response[512];
  const int n = snprintf(
      response, sizeof(response),
      "RTSP/1.0 200 OK\r\n"
      "CSeq: %d\r\n"
      "%s\r\n"
      "Public: OPTIONS, DESCRIBE, SETUP, PLAY, PAUSE, TEARDOWN, GET_PARAMETER\r\n\r\n",
      session.cseq,
      dateHeader());
  if (n <= 0 || static_cast<size_t>(n) >= sizeof(response)) {
    return;
  }

  if (session.isHttp) {
    char httpResponse[1024];
    wrapInHTTP(response, static_cast<size_t>(n), httpResponse, sizeof(httpResponse));
    sendAllText(session.httpSock, httpResponse, strlen(httpResponse));
  } else {
    sendAllText(session.sock, response, static_cast<size_t>(n));
  }
}

void RTSPServer::handleDescribe(const RTSP_Session& session) {
  const String ipStr = WiFi.localIP().toString();
  char sdpDescription[512];
  int sdpLen = snprintf(
      sdpDescription, sizeof(sdpDescription),
      "v=0\r\n"
      "o=- %lu 1 IN IP4 %s\r\n"
      "s=ESP32-RTSPServer\r\n"
      "c=IN IP4 0.0.0.0\r\n"
      "t=0 0\r\n"
      "a=control:*\r\n",
      static_cast<unsigned long>(session.sessionID),
      ipStr.c_str());

  if (isVideo && sdpLen > 0 && static_cast<size_t>(sdpLen) < sizeof(sdpDescription)) {
    sdpLen += snprintf(
        sdpDescription + sdpLen, sizeof(sdpDescription) - static_cast<size_t>(sdpLen),
        "m=video 0 RTP/AVP 26\r\n"
        "a=rtpmap:26 JPEG/90000\r\n"
        "a=control:video\r\n");
  }

  if (isAudio && sdpLen > 0 && static_cast<size_t>(sdpLen) < sizeof(sdpDescription)) {
    sdpLen += snprintf(
        sdpDescription + sdpLen, sizeof(sdpDescription) - static_cast<size_t>(sdpLen),
        "m=audio 0 RTP/AVP 97\r\n"
        "a=rtpmap:97 L16/%lu/1\r\n"
        "a=control:audio\r\n"
        "a=sendrecv\r\n",
        static_cast<unsigned long>(sampleRate));
  }

  if (isSubtitles && sdpLen > 0 && static_cast<size_t>(sdpLen) < sizeof(sdpDescription)) {
    sdpLen += snprintf(
        sdpDescription + sdpLen, sizeof(sdpDescription) - static_cast<size_t>(sdpLen),
        "m=text 0 RTP/AVP 98\r\n"
        "a=rtpmap:98 t140/1000\r\n"
        "a=control:subtitles\r\n");
  }

  if (sdpLen <= 0 || static_cast<size_t>(sdpLen) >= sizeof(sdpDescription)) {
    return;
  }

  char response[1024];
  const int responseLen = snprintf(
      response, sizeof(response),
      "RTSP/1.0 200 OK\r\n"
      "CSeq: %d\r\n"
      "%s\r\n"
      "Content-Base: rtsp://%s:%d/\r\n"
      "Content-Type: application/sdp\r\n"
      "Content-Length: %d\r\n\r\n"
      "%s",
      session.cseq,
      dateHeader(),
      ipStr.c_str(),
      this->rtspPort,
      sdpLen,
      sdpDescription);

  if (responseLen > 0 && static_cast<size_t>(responseLen) < sizeof(response)) {
    sendAllText(session.isHttp ? session.httpSock : session.sock,
                response, static_cast<size_t>(responseLen));
  }
}

void RTSPServer::handleSetup(char* request, RTSP_Session& session) {
  auto send461 = [&]() {
    char rejectResp[256];
    const int rLen = snprintf(
        rejectResp, sizeof(rejectResp),
        "RTSP/1.0 461 Unsupported Transport\r\n"
        "CSeq: %d\r\n"
        "%s\r\n\r\n",
        session.cseq, dateHeader());
    if (rLen > 0 && static_cast<size_t>(rLen) < sizeof(rejectResp)) {
      sendAllText(session.isHttp ? session.httpSock : session.sock,
                  rejectResp, static_cast<size_t>(rLen));
    }
  };

  char transportHdr[256] = {};
  if (!rtsp_rfc2435::extractHeaderLine(request, "Transport:", transportHdr, sizeof(transportHdr))) {
    RTSP_LOGW(LOG_TAG, "SETUP missing Transport header");
    send461();
    return;
  }

  const bool reqTcp = (strcasestr(transportHdr, "/TCP") != NULL ||
                       strcasestr(transportHdr, "interleaved=") != NULL);
  const bool reqMulticast = (strcasestr(transportHdr, "multicast") != NULL &&
                             strcasestr(transportHdr, "unicast") == NULL);
  const bool reqUnicastUdp = (!reqTcp && !reqMulticast);

  if ((reqTcp && !(this->allowedTransportMask & ALLOW_TCP)) ||
      (reqMulticast && !(this->allowedTransportMask & ALLOW_UDP_MULTICAST)) ||
      (reqUnicastUdp && !(this->allowedTransportMask & ALLOW_UDP_UNICAST))) {
    RTSP_LOGW(LOG_TAG, "Rejecting disallowed transport: %s", transportHdr);
    send461();
    return;
  }

  uint16_t clientPort = 0;
  uint16_t clientRtcpPort = 0;
  uint8_t  rtpChannel = 0;

  if (reqTcp) {
    const char* interleaveStart = strcasestr(transportHdr, "interleaved=");
    if (!interleaveStart) {
      send461();
      return;
    }
    unsigned int ch0 = 0;
    if (sscanf(interleaveStart + 12, "%u", &ch0) != 1 || ch0 > 254U) {
      send461();
      return;
    }
    rtpChannel = static_cast<uint8_t>(ch0);
  } else if (reqUnicastUdp) {
    if (!rtsp_rfc2435::parseUdpClientPorts(transportHdr, clientPort, clientRtcpPort)) {
      RTSP_LOGW(LOG_TAG, "Rejecting UDP SETUP without valid client_port: %s", transportHdr);
      send461();
      return;
    }
  }

#ifndef OVERRIDE_RTSP_SINGLE_CLIENT_MODE
  if (!this->replacePlayingClient) {
    if (!firstClientConnected) {
      firstClientConnected   = true;
      firstClientIsMulticast = reqMulticast;
      firstClientIsTCP       = reqTcp;

      if (!session.isHttp) {
        setMaxClients(firstClientIsMulticast ? this->maxRTSPClients : 1);
      }
    } else {
      const bool rejectConnection =
          (firstClientIsMulticast && !reqMulticast) ||
          (!firstClientIsMulticast && (reqMulticast || reqTcp != firstClientIsTCP));
      if (rejectConnection) {
        RTSP_LOGW(LOG_TAG, "Rejecting connection: transport does not match first client");
        send461();
        return;
      }
    }
  } else {
    setMaxClients(this->maxRTSPClients);
  }
#else
  setMaxClients(this->maxRTSPClients);
#endif

  session.isMulticast = reqMulticast;
  session.isTCP       = reqTcp;

  // Match track from first request line (before headers) to avoid false matches in User-Agent.
  char reqLine[256] = {};
  const char* lineEnd = strstr(request, "\r\n");
  size_t lineLen = lineEnd ? static_cast<size_t>(lineEnd - request) : strlen(request);
  if (lineLen >= sizeof(reqLine)) {
    lineLen = sizeof(reqLine) - 1U;
  }
  memcpy(reqLine, request, lineLen);
  reqLine[lineLen] = '\0';

  bool setVideo     = (strcasestr(reqLine, "video") != NULL || strcasestr(reqLine, "trackID=0") != NULL);
  bool setAudio     = (strcasestr(reqLine, "audio") != NULL || strcasestr(reqLine, "trackID=1") != NULL);
  bool setSubtitles = (strcasestr(reqLine, "subtitles") != NULL || strcasestr(reqLine, "trackID=2") != NULL);

  if (!setVideo && !setAudio && !setSubtitles) {
    if (this->isVideo && !this->isAudio && !this->isSubtitles) {
      setVideo = true;
    } else if (!this->isVideo && this->isAudio && !this->isSubtitles) {
      setAudio = true;
    } else if (!this->isVideo && !this->isAudio && this->isSubtitles) {
      setSubtitles = true;
    }
  }

  uint16_t serverPort = 0;

  if (setVideo) {
    session.cVideoPort = clientPort;
    serverPort         = this->rtpVideoPort;
    this->videoCh      = rtpChannel;
    if (!session.isTCP) {
      if (session.isMulticast) {
        this->checkAndSetupUDP(this->videoMulticastSocket, true, serverPort, this->rtpIp);
      } else {
        this->checkAndSetupUDP(this->videoUnicastSocket, false, serverPort, this->rtpIp);
      }
    }
  }

  if (setAudio) {
    session.cAudioPort = clientPort;
    serverPort         = this->rtpAudioPort;
    this->audioCh      = rtpChannel;
    if (!session.isTCP) {
      if (session.isMulticast) {
        this->checkAndSetupUDP(this->audioMulticastSocket, true, serverPort, this->rtpIp);
      } else {
        this->checkAndSetupUDP(this->audioUnicastSocket, false, serverPort, this->rtpIp);
      }
    }
  }

  if (setSubtitles) {
    session.cSrtPort = clientPort;
    serverPort       = this->rtpSubtitlesPort;
    this->subtitlesCh = rtpChannel;
    if (!session.isTCP) {
      if (session.isMulticast) {
        this->checkAndSetupUDP(this->subtitlesMulticastSocket, true, serverPort, this->rtpIp);
      } else {
        this->checkAndSetupUDP(this->subtitlesUnicastSocket, false, serverPort, this->rtpIp);
      }
    }
  }

  if (xSemaphoreTake(this->sessionsMutex, portMAX_DELAY) == pdTRUE) {
    this->sessions[session.sessionID] = session;
    xSemaphoreGive(this->sessionsMutex);
  }

  char response[512];
  int respLen = 0;
  if (session.isTCP) {
    respLen = snprintf(
        response, sizeof(response),
        "RTSP/1.0 200 OK\r\n"
        "CSeq: %d\r\n"
        "%s\r\n"
        "Transport: RTP/AVP/TCP;unicast;interleaved=%u-%u\r\n"
        "Session: %lu;timeout=60\r\n\r\n",
        session.cseq, dateHeader(), rtpChannel, rtpChannel + 1U,
        static_cast<unsigned long>(session.sessionID));
  } else if (session.isMulticast) {
    respLen = snprintf(
        response, sizeof(response),
        "RTSP/1.0 200 OK\r\n"
        "CSeq: %d\r\n"
        "%s\r\n"
        "Transport: RTP/AVP;multicast;destination=%s;port=%u-%u;ttl=%u\r\n"
        "Session: %lu;timeout=60\r\n\r\n",
        session.cseq, dateHeader(),
        this->rtpIp.toString().c_str(),
        serverPort, serverPort + 1U, this->rtpTTL,
        static_cast<unsigned long>(session.sessionID));
  } else {
    respLen = snprintf(
        response, sizeof(response),
        "RTSP/1.0 200 OK\r\n"
        "CSeq: %d\r\n"
        "%s\r\n"
        "Transport: RTP/AVP;unicast;client_port=%u-%u;server_port=%u-%u\r\n"
        "Session: %lu;timeout=60\r\n\r\n",
        session.cseq, dateHeader(),
        clientPort, clientRtcpPort,
        serverPort, serverPort + 1U,
        static_cast<unsigned long>(session.sessionID));
  }

  if (respLen > 0 && static_cast<size_t>(respLen) < sizeof(response)) {
    sendAllText(session.isHttp ? session.httpSock : session.sock,
                response, static_cast<size_t>(respLen));
  }
}

void RTSPServer::handlePlay(RTSP_Session& session) {
  if (xSemaphoreTake(this->sessionsMutex, portMAX_DELAY) == pdTRUE) {
    if (this->replacePlayingClient && !session.isMulticast) {
      for (auto& pair : this->sessions) {
        if (pair.first != session.sessionID && pair.second.isPlaying) {
          pair.second.isPlaying    = false;
          pair.second.pendingClose = true;
        }
      }
    }
    session.isPlaying = true;
    this->sessions[session.sessionID] = session;
    xSemaphoreGive(this->sessionsMutex);
  }
  setIsPlaying(true);

  const String ipStr = WiFi.localIP().toString();
  char response[320];
  const int n = snprintf(
      response, sizeof(response),
      "RTSP/1.0 200 OK\r\n"
      "CSeq: %d\r\n"
      "%s\r\n"
      "Range: npt=0.000-\r\n"
      "Session: %lu;timeout=60\r\n"
      "RTP-Info: url=rtsp://%s:%d/\r\n\r\n",
      session.cseq,
      dateHeader(),
      static_cast<unsigned long>(session.sessionID),
      ipStr.c_str(),
      this->rtspPort);

  if (n > 0 && static_cast<size_t>(n) < sizeof(response)) {
    sendAllText(session.isHttp ? session.httpSock : session.sock,
                response, static_cast<size_t>(n));
  }
}

void RTSPServer::handlePause(RTSP_Session& session) {
  session.isPlaying = false;
  if (xSemaphoreTake(this->sessionsMutex, portMAX_DELAY) == pdTRUE) {
    this->sessions[session.sessionID] = session;
    xSemaphoreGive(this->sessionsMutex);
  }
  updateIsPlayingStatus();

  char response[160];
  const int len = snprintf(
      response, sizeof(response),
      "RTSP/1.0 200 OK\r\nCSeq: %d\r\nSession: %lu;timeout=60\r\n\r\n",
      session.cseq, static_cast<unsigned long>(session.sessionID));
  if (len > 0 && static_cast<size_t>(len) < sizeof(response)) {
    sendAllText(session.isHttp ? session.httpSock : session.sock,
                response, static_cast<size_t>(len));
  }
  RTSP_LOGD(LOG_TAG, "Session %lu is now paused.", static_cast<unsigned long>(session.sessionID));
}

void RTSPServer::handleTeardown(RTSP_Session& session) {
  session.isPlaying = false;
  if (xSemaphoreTake(this->sessionsMutex, portMAX_DELAY) == pdTRUE) {
    this->sessions[session.sessionID] = session;
    xSemaphoreGive(this->sessionsMutex);
  }
  updateIsPlayingStatus();

  char response[160];
  const int len = snprintf(
      response, sizeof(response),
      "RTSP/1.0 200 OK\r\nCSeq: %d\r\nSession: %lu;timeout=60\r\n\r\n",
      session.cseq, static_cast<unsigned long>(session.sessionID));
  if (len > 0 && static_cast<size_t>(len) < sizeof(response)) {
    sendAllText(session.isHttp ? session.httpSock : session.sock,
                response, static_cast<size_t>(len));
  }
  RTSP_LOGD(LOG_TAG, "RTSP Session %lu has been torn down.", static_cast<unsigned long>(session.sessionID));
}

void RTSPServer::handleGetParameter(RTSP_Session& session) {
  char response[192];
  const int len = snprintf(
      response, sizeof(response),
      "RTSP/1.0 200 OK\r\nCSeq: %d\r\n%s\r\nSession: %lu;timeout=60\r\n\r\n",
      session.cseq, dateHeader(), static_cast<unsigned long>(session.sessionID));
  if (len > 0 && static_cast<size_t>(len) < sizeof(response)) {
    sendAllText(session.isHttp ? session.httpSock : session.sock,
                response, static_cast<size_t>(len));
  }
}

bool RTSPServer::handleRTSPRequest(RTSP_Session& session) {
  char* buffer = static_cast<char*>(malloc(RTSP_BUFFER_SIZE));
  if (!buffer) {
    RTSP_LOGE(LOG_TAG, "Failed to allocate RTSP request buffer");
    return false;
  }

  int totalLen = 0;
  int len = 0;
  bool peerClosed = false;

  while (totalLen < RTSP_BUFFER_SIZE - 1) {
    len = recv(session.sock, buffer + totalLen, RTSP_BUFFER_SIZE - totalLen - 1, 0);
    if (len > 0) {
      totalLen += len;
      buffer[totalLen] = '\0';
      if (strstr(buffer, "\r\n\r\n")) {
        break;
      }
    } else if (len == 0) {
      peerClosed = true;
      break;
    } else {
      break;
    }
  }

  if (peerClosed) {
    free(buffer);
    if (session.isPlaying) {
      session.isPlaying = false;
      updateIsPlayingStatus();
    }
    return false;
  }

  if (totalLen <= 0) {
    const int err = errno;
    free(buffer);
    if (err == EWOULDBLOCK || err == EAGAIN) {
      return true;
    }
    if (err == ECONNRESET || err == ENOTCONN) {
      RTSP_LOGD(LOG_TAG, "Connection reset/closed - HandleTeardown");
      this->handleTeardown(session);
      if (session.isHttp && session.sessionCookie[0] != '\0') {
        RTSP_Session* pairedSession = findSessionByCookie(session.sessionCookie);
        if (pairedSession && pairedSession != &session) {
          this->handleTeardown(*pairedSession);
        }
      }
      return false;
    }
    RTSP_LOGE(LOG_TAG, "Error reading from socket, error: %d", err);
    return false;
  }

  session.lastActivityMs = millis();
  buffer[totalLen] = '\0';

  if (buffer[0] == '$') {
    free(buffer);
    return true;
  }

  const uint8_t firstByte = static_cast<uint8_t>(buffer[0]);
  const uint8_t version   = (firstByte >> 6) & 0x03U;
  if (version == 2U) {
    free(buffer);
    return true;
  }

  if (isBase64Encoded(buffer, static_cast<size_t>(totalLen))) {
    char* decodedBuffer = static_cast<char*>(malloc(RTSP_BUFFER_SIZE));
    if (!decodedBuffer) {
      free(buffer);
      return false;
    }
    size_t decodedLen = 0;
    if (decodeBase64(buffer, static_cast<size_t>(totalLen), decodedBuffer, &decodedLen)) {
      free(buffer);
      buffer   = decodedBuffer;
      totalLen = static_cast<int>(decodedLen);
    } else {
      free(decodedBuffer);
      free(buffer);
      return false;
    }
  }

  const int cseq = captureCSeq(buffer);
  if (cseq == -1) {
    // Allow HTTP GET/POST tunneling initiation without CSeq when TCP is allowed.
    const bool isHttpTunnel =
        (strncmp(buffer, "GET ", 4) == 0 || strncmp(buffer, "POST ", 5) == 0) &&
        strstr(buffer, "x-rtsp-tunnelled") != NULL;
    if (!isHttpTunnel) {
      static constexpr char kBadReq[] = "RTSP/1.0 400 Bad Request\r\n\r\n";
      sendAllText(session.sock, kBadReq, sizeof(kBadReq) - 1U);
      free(buffer);
      return true;
    }
  } else {
    session.cseq = cseq;
  }

  const uint32_t sessionID = extractSessionID(buffer);
  if (sessionID != 0) {
    bool found = false;
    if (xSemaphoreTake(this->sessionsMutex, portMAX_DELAY) == pdTRUE) {
      found = (this->sessions.find(sessionID) != this->sessions.end());
      xSemaphoreGive(this->sessionsMutex);
    }
    if (found) {
      session.sessionID = sessionID;
    }
  }

  if (authEnabled) {
    char* authHeader = strstr(buffer, "Authorization: Basic ");
    if (!authHeader) {
      sendUnauthorizedResponse(session);
      free(buffer);
      return true;
    }
    authHeader += 21;
    char* authEnd = strstr(authHeader, "\r\n");
    if (!authEnd) {
      sendUnauthorizedResponse(session);
      free(buffer);
      return true;
    }
    *authEnd = '\0';
    if (strcmp(authHeader, base64Credentials) != 0) {
      sendUnauthorizedResponse(session);
      free(buffer);
      return true;
    }
    memmove(authHeader - 21, authEnd + 2, strlen(authEnd + 2) + 1);
  }

  bool keep = true;
  if (strncmp(buffer, "GET / HTTP/", 11) == 0 && strstr(buffer, "Accept: application/x-rtsp-tunnelled")) {
    if (!(this->allowedTransportMask & ALLOW_TCP)) {
      static constexpr char kForbidden[] = "HTTP/1.1 403 Forbidden\r\n\r\n";
      sendAllText(session.sock, kForbidden, sizeof(kForbidden) - 1U);
      free(buffer);
      return false;
    }
    const uint8_t currentMaxClients = getMaxClients();
    setMaxClients(currentMaxClients + 1);
    session.isHttp = true;
    char sessionCookie[MAX_COOKIE_LENGTH];
    extractSessionCookie(buffer, sessionCookie, sizeof(sessionCookie));
    strncpy(session.sessionCookie, sessionCookie, MAX_COOKIE_LENGTH - 1);
    session.sessionCookie[MAX_COOKIE_LENGTH - 1] = '\0';

    char response[512];
    const int n = snprintf(
        response, sizeof(response),
        "HTTP/1.1 200 OK\r\n"
        "Server: ESP32\r\n"
        "Connection: keep-alive\r\n"
        "%s\r\n"
        "Cache-Control: no-store\r\n"
        "Pragma: no-cache\r\n"
        "Content-Type: application/x-rtsp-tunnelled\r\n\r\n",
        dateHeader());
    if (n > 0) {
      sendAllText(session.sock, response, static_cast<size_t>(n));
    }
  } else if (strncmp(buffer, "POST / HTTP/", 12) == 0 && strstr(buffer, "Content-Type: application/x-rtsp-tunnelled")) {
    if (!(this->allowedTransportMask & ALLOW_TCP)) {
      static constexpr char kForbidden[] = "HTTP/1.1 403 Forbidden\r\n\r\n";
      sendAllText(session.sock, kForbidden, sizeof(kForbidden) - 1U);
      free(buffer);
      return false;
    }
    char sessionCookie[MAX_COOKIE_LENGTH];
    extractSessionCookie(buffer, sessionCookie, sizeof(sessionCookie));
    RTSP_Session* getSession = findSessionByCookie(sessionCookie);
    if (getSession) {
      session.httpSock = getSession->sock;
      session.isHttp   = true;
      strncpy(session.sessionCookie, sessionCookie, MAX_COOKIE_LENGTH - 1);
      session.sessionCookie[MAX_COOKIE_LENGTH - 1] = '\0';
    }
  } else {
    keep = handleRTSPCommand(buffer, session);
  }

  free(buffer);
  return keep;
}

void RTSPServer::sendUnauthorizedResponse(RTSP_Session& session) {
  char response[256];
  const int n = snprintf(
      response, sizeof(response),
      "RTSP/1.0 401 Unauthorized\r\n"
      "CSeq: %d\r\n"
      "WWW-Authenticate: Basic realm=\"ESP32\"\r\n\r\n",
      session.cseq);
  if (n > 0) {
    sendAllText(session.isHttp ? session.httpSock : session.sock,
                response, static_cast<size_t>(n));
  }
}

bool RTSPServer::handleRTSPCommand(char* command, RTSP_Session& session) {
  if (strncmp(command, "OPTIONS", 7) == 0) {
    handleOptions(command, session);
  } else if (strncmp(command, "DESCRIBE", 8) == 0) {
    handleDescribe(session);
  } else if (strncmp(command, "SETUP", 5) == 0) {
    handleSetup(command, session);
  } else if (strncmp(command, "PLAY", 4) == 0) {
    handlePlay(session);
  } else if (strncmp(command, "PAUSE", 5) == 0) {
    handlePause(session);
  } else if (strncmp(command, "GET_PARAMETER", 13) == 0) {
    handleGetParameter(session);
  } else if (strncmp(command, "TEARDOWN", 8) == 0) {
    handleTeardown(session);
    return false;
  } else {
    char response[160];
    const int n = snprintf(
        response, sizeof(response),
        "RTSP/1.0 501 Not Implemented\r\nCSeq: %d\r\n\r\n",
        session.cseq);
    if (n > 0) {
      sendAllText(session.isHttp ? session.httpSock : session.sock,
                  response, static_cast<size_t>(n));
    }
  }
  return true;
}

bool RTSPServer::isBase64Encoded(const char* buffer, size_t length) {
  if (length == 0 || (length % 4U) != 0U) {
    return false;
  }
  for (size_t i = 0; i < length; ++i) {
    const unsigned char c = static_cast<unsigned char>(buffer[i]);
    if (isspace(c)) {
      return false;
    }
    if (!isalnum(c) && c != '+' && c != '/' && c != '=') {
      return false;
    }
  }
  return true;
}

void RTSPServer::extractSessionCookie(const char* buffer, char* sessionCookie, size_t maxLen) {
  if (!rtsp_rfc2435::extractHeaderLine(buffer, "x-sessioncookie:", sessionCookie, maxLen)) {
    sessionCookie[0] = '\0';
  }
}

RTSP_Session* RTSPServer::findSessionByCookie(const char* cookie) {
  RTSP_Session* found = nullptr;
  if (xSemaphoreTake(this->sessionsMutex, portMAX_DELAY) == pdTRUE) {
    for (auto& pair : sessions) {
      if (strcmp(pair.second.sessionCookie, cookie) == 0) {
        found = &pair.second;
        break;
      }
    }
    xSemaphoreGive(this->sessionsMutex);
  }
  return found;
}
