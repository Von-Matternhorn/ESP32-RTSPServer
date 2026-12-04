#include "ESP32-RTSPServer.h"
#include <errno.h>

const char* RTSPServer::LOG_TAG = "RTSPServer";

RTSPServer::RTSPServer()
  : rtpFps(0),
    transport(VIDEO_AND_SUBTITLES),
    sampleRate(0),
    rtspPort(554),
    rtpIp(IPAddress(239, 255, 0, 1)),
    rtpTTL(64),
    rtpVideoPort(5430),
    rtpAudioPort(5432),
    rtpSubtitlesPort(5434),
    maxRTSPClients(3),
    rtspSocket(-1),
    videoUnicastSocket(-1),
    audioUnicastSocket(-1),
    subtitlesUnicastSocket(-1),
    videoMulticastSocket(-1),
    audioMulticastSocket(-1),
    subtitlesMulticastSocket(-1),
    activeRTSPClients(0),
    maxClients(1),
    rtpVideoTaskHandle(NULL),
    rtspTaskHandle(NULL),
    rtspStreamBuffer(NULL),
    rtspStreamBufferSize(0),
    rtpFrameSent(true),
    rtpAudioSent(true),
    rtpSubtitlesSent(true),
    vQuality(0),
    vWidth(0),
    vHeight(0),
    videoSequenceNumber(0),
    videoTimestamp(0),
    videoSSRC(0),
    audioSequenceNumber(0),
    audioTimestamp(0),
    audioSSRC(0),
    subtitlesSequenceNumber(0),
    subtitlesTimestamp(0),
    subtitlesSSRC(0),
    rtpFrameCount(0),
    lastRtpFPSUpdateTime(0),
    videoCh(0),
    audioCh(0),
    subtitlesCh(0),
    isVideo(false),
    isAudio(false),
    isSubtitles(false),
    isPlaying(false),
    firstClientConnected(false),
    firstClientIsMulticast(false),
    firstClientIsTCP(false),
    authEnabled(false),
    sendSubtitlesTimer(NULL),
    txBuf(NULL),
    txBufCapacity(0),
    txBufRequestedSize(RTSP_TX_BUFFER_SIZE),
    txPreferInternalDram(true),
    dropOversizedFrames(false),
    slices(NULL),
    maxSlices(0),
    packedSliceCount(0),
    packedFrameBytes(0),
#ifdef RTSP_UDP_ONLY
    allowedTransportMask(ALLOW_UDP_UNICAST),
#else
    allowedTransportMask(ALLOW_ALL),
#endif
    udpTos(0xA0),
    udpBurstPackets(4),
    udpBurstDelayUs(150),
    udpMaxRetries(5),
    udpFastRetries(2),
    udpFastRetryDelayUs(350),
    abortFrameOnUdpError(true),
#ifdef RTSP_REPLACE_PLAYING_CLIENT
    replacePlayingClient(true),
#else
    replacePlayingClient(false),
#endif
    idleClientTimeoutMs(30000U),
    streamStartUs(0),
    multicastAddr(0),
    lastPackError(PackError::NONE),
    frameStatsCb(NULL),
    frameStatsCtx(NULL),
    stopRequested(false),
    rtspTaskRunning(false),
    rtpVideoTaskRunning(false),
    disconnectAllRequested(false)
{
  memset(base64Credentials, 0, sizeof(base64Credentials));
  isPlayingMutex  = xSemaphoreCreateMutex();
  sendTcpMutex    = xSemaphoreCreateMutex();
  maxClientsMutex = xSemaphoreCreateMutex();
  sessionsMutex   = xSemaphoreCreateMutex();
  statsMutex      = xSemaphoreCreateMutex();
#ifdef RTSP_LOGGING_ENABLED
  esp_log_level_set(LOG_TAG, ESP_LOG_DEBUG);
#endif
}

RTSPServer::~RTSPServer() {
  deinit();
  if (this->isPlayingMutex)  vSemaphoreDelete(this->isPlayingMutex);
  if (this->sendTcpMutex)    vSemaphoreDelete(this->sendTcpMutex);
  if (this->maxClientsMutex) vSemaphoreDelete(this->maxClientsMutex);
  if (this->sessionsMutex)   vSemaphoreDelete(this->sessionsMutex);
  if (this->statsMutex)      vSemaphoreDelete(this->statsMutex);
}

bool RTSPServer::allocateTxBuffer() {
  freeTxBuffer();
  const size_t reqBytes = (this->txBufRequestedSize > 0U)
                              ? this->txBufRequestedSize
                              : RTSP_TX_BUFFER_SIZE;
  const size_t sliceCnt = (reqBytes / RTSP_MAX_RTP_SIZE) + 4U;

  if (this->txPreferInternalDram) {
    this->txBuf = static_cast<uint8_t*>(
        heap_caps_malloc(reqBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  }
  if (!this->txBuf) {
    this->txBuf = static_cast<uint8_t*>(
        heap_caps_malloc(reqBytes, MALLOC_CAP_8BIT));
  }
  if (!this->txBuf) {
    this->txBuf = static_cast<uint8_t*>(malloc(reqBytes));
  }
  if (!this->txBuf) {
    RTSP_LOGE(LOG_TAG, "Failed to allocate %u-byte TX buffer", static_cast<unsigned>(reqBytes));
    return false;
  }

  this->slices = static_cast<rtsp_rfc2435::RtpSlice*>(
      calloc(sliceCnt, sizeof(rtsp_rfc2435::RtpSlice)));
  if (!this->slices) {
    free(this->txBuf);
    this->txBuf = NULL;
    RTSP_LOGE(LOG_TAG, "Failed to allocate slice descriptor table");
    return false;
  }

  this->txBufCapacity    = reqBytes;
  this->maxSlices        = sliceCnt;
  this->packedSliceCount = 0U;
  this->packedFrameBytes = 0U;
  return true;
}

void RTSPServer::freeTxBuffer() {
  if (this->txBuf) {
    free(this->txBuf);
    this->txBuf = NULL;
  }
  if (this->slices) {
    free(this->slices);
    this->slices = NULL;
  }
  this->txBufCapacity    = 0U;
  this->maxSlices        = 0U;
  this->packedSliceCount = 0U;
  this->packedFrameBytes = 0U;
}

bool RTSPServer::init(TransportType transport, uint16_t rtspPort, uint32_t sampleRate, uint16_t port1, uint16_t port2, uint16_t port3, IPAddress rtpIp, uint8_t rtpTTL) {
  this->transport = (transport != NONE) ? transport : this->transport;
  this->rtspPort  = (rtspPort != 0) ? rtspPort : this->rtspPort;
  this->rtpIp     = (rtpIp != IPAddress()) ? rtpIp : this->rtpIp;
  this->rtpTTL    = (rtpTTL != 255) ? rtpTTL : this->rtpTTL;

  this->isVideo     = false;
  this->isAudio     = false;
  this->isSubtitles = false;

  if (this->transport == AUDIO_ONLY || this->transport == VIDEO_AND_AUDIO ||
      this->transport == AUDIO_AND_SUBTITLES || this->transport == VIDEO_AUDIO_SUBTITLES) {
    if (this->sampleRate == 0 && sampleRate == 0) {
      if (Serial) {
        Serial.printf("RTSP Server Error: Sample rate must be set to use audio\n");
      }
      return false;
    }
    if (sampleRate != 0) {
      this->sampleRate = sampleRate;
    }
  }

  switch (this->transport) {
    case VIDEO_ONLY:
      this->rtpVideoPort = (port1 != 0) ? port1 : this->rtpVideoPort;
      this->isVideo      = true;
      break;
    case AUDIO_ONLY:
      this->rtpAudioPort = (port1 != 0) ? port1 : this->rtpAudioPort;
      this->isAudio      = true;
      break;
    case SUBTITLES_ONLY:
      this->rtpSubtitlesPort = (port1 != 0) ? port1 : this->rtpSubtitlesPort;
      this->isSubtitles      = true;
      break;
    case VIDEO_AND_AUDIO:
      this->rtpVideoPort = (port1 != 0) ? port1 : this->rtpVideoPort;
      this->rtpAudioPort = (port2 != 0) ? port2 : this->rtpAudioPort;
      this->isVideo      = true;
      this->isAudio      = true;
      break;
    case VIDEO_AND_SUBTITLES:
      this->rtpVideoPort     = (port1 != 0) ? port1 : this->rtpVideoPort;
      this->rtpSubtitlesPort = (port2 != 0) ? port2 : this->rtpSubtitlesPort;
      this->isVideo          = true;
      this->isSubtitles      = true;
      break;
    case AUDIO_AND_SUBTITLES:
      this->rtpAudioPort     = (port1 != 0) ? port1 : this->rtpAudioPort;
      this->rtpSubtitlesPort = (port2 != 0) ? port2 : this->rtpSubtitlesPort;
      this->isAudio          = true;
      this->isSubtitles      = true;
      break;
    case VIDEO_AUDIO_SUBTITLES:
      this->rtpVideoPort     = (port1 != 0) ? port1 : this->rtpVideoPort;
      this->rtpAudioPort     = (port2 != 0) ? port2 : this->rtpAudioPort;
      this->rtpSubtitlesPort = (port3 != 0) ? port3 : this->rtpSubtitlesPort;
      this->isVideo          = true;
      this->isAudio          = true;
      this->isSubtitles      = true;
      break;
    case NONE:
      RTSP_LOGE(LOG_TAG, "Transport type can not be NONE");
      return false;
    default:
      RTSP_LOGE(LOG_TAG, "Invalid transport type for this init method");
      return false;
  }

  return prepRTSP();
}

void RTSPServer::deinit() {
  this->stopRequested = true;

  if (this->rtpVideoTaskHandle != NULL) {
    xTaskNotifyGive(this->rtpVideoTaskHandle);
    for (int i = 0; i < 50 && this->rtpVideoTaskRunning; ++i) {
      vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (this->rtpVideoTaskRunning) {
      vTaskDelete(this->rtpVideoTaskHandle);
      this->rtpVideoTaskRunning = false;
    }
    this->rtpVideoTaskHandle = NULL;
  }

  if (this->rtspTaskHandle != NULL) {
    for (int i = 0; i < 50 && this->rtspTaskRunning; ++i) {
      vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (this->rtspTaskRunning) {
      vTaskDelete(this->rtspTaskHandle);
      this->rtspTaskRunning = false;
    }
    this->rtspTaskHandle = NULL;
  }

  if (this->sendSubtitlesTimer != NULL) {
    esp_timer_stop(this->sendSubtitlesTimer);
    esp_timer_delete(this->sendSubtitlesTimer);
    this->sendSubtitlesTimer = NULL;
  }

  if (this->sessionsMutex && xSemaphoreTake(this->sessionsMutex, portMAX_DELAY) == pdTRUE) {
    for (auto& pair : this->sessions) {
      if (pair.second.sock >= 0) {
        close(pair.second.sock);
        pair.second.sock = -1;
      }
    }
    this->sessions.clear();
    xSemaphoreGive(this->sessionsMutex);
  }

  if (this->rtspSocket >= 0) {
    close(this->rtspSocket);
    this->rtspSocket = -1;
  }

  closeSockets();
  freeTxBuffer();

  if (this->rtspStreamBuffer) {
    free(this->rtspStreamBuffer);
    this->rtspStreamBuffer     = NULL;
    this->rtspStreamBufferSize = 0U;
  }

  this->activeRTSPClients      = 0;
  this->firstClientConnected   = false;
  this->firstClientIsMulticast = false;
  this->firstClientIsTCP       = false;
  this->rtpFrameSent           = true;
  this->stopRequested          = false;
  this->disconnectAllRequested = false;
  setIsPlaying(false);

  RTSP_LOGI(LOG_TAG, "RTSP server deinitialized.");
}

bool RTSPServer::reinit() {
  deinit();
  return init();
}

void RTSPServer::closeSockets() {
  if (videoUnicastSocket != -1) {
    close(videoUnicastSocket);
    videoUnicastSocket = -1;
  }
  if (audioUnicastSocket != -1) {
    close(audioUnicastSocket);
    audioUnicastSocket = -1;
  }
  if (subtitlesUnicastSocket != -1) {
    close(subtitlesUnicastSocket);
    subtitlesUnicastSocket = -1;
  }
  if (videoMulticastSocket != -1) {
    close(videoMulticastSocket);
    videoMulticastSocket = -1;
  }
  if (audioMulticastSocket != -1) {
    close(audioMulticastSocket);
    audioMulticastSocket = -1;
  }
  if (subtitlesMulticastSocket != -1) {
    close(subtitlesMulticastSocket);
    subtitlesMulticastSocket = -1;
  }
}

bool RTSPServer::prepRTSP() {
  this->stopRequested          = false;
  this->disconnectAllRequested = false;
  this->activeRTSPClients      = 0;
  this->firstClientConnected   = false;
  this->firstClientIsMulticast = false;
  this->firstClientIsTCP       = false;
  this->rtpFrameSent           = true;
  this->packedSliceCount       = 0U;
  setIsPlaying(false);
  setMaxClients(this->maxRTSPClients);

  const uint64_t mac  = ESP.getEfuseMac();
  this->videoSSRC     = static_cast<uint32_t>(mac & 0xFFFFFFFFU);
  this->audioSSRC     = static_cast<uint32_t>((mac >> 32) & 0xFFFFFFFFU);
  this->subtitlesSSRC = static_cast<uint32_t>((mac >> 48) & 0xFFFFFFFFU);
  this->multicastAddr = static_cast<uint32_t>(this->rtpIp);
  this->streamStartUs = esp_timer_get_time();

  if (this->isVideo && !allocateTxBuffer()) {
    return false;
  }

  this->rtspSocket = socket(AF_INET, SOCK_STREAM, 0);
  if (this->rtspSocket < 0) {
    RTSP_LOGE(LOG_TAG, "Failed to create RTSP socket.");
    freeTxBuffer();
    return false;
  }

  int one = 1;
  setsockopt(this->rtspSocket, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

  if (!setNonBlocking(this->rtspSocket)) {
    RTSP_LOGE(LOG_TAG, "Failed to set RTSP socket to non-blocking mode.");
    close(this->rtspSocket);
    this->rtspSocket = -1;
    freeTxBuffer();
    return false;
  }

  struct sockaddr_in serverAddr;
  memset(&serverAddr, 0, sizeof(serverAddr));
  serverAddr.sin_family      = AF_INET;
  serverAddr.sin_addr.s_addr = INADDR_ANY;
  serverAddr.sin_port        = htons(this->rtspPort);

  if (bind(this->rtspSocket, (struct sockaddr*)&serverAddr, sizeof(serverAddr)) < 0) {
    RTSP_LOGE(LOG_TAG, "Failed to bind RTSP socket: %d (errno=%d)", this->rtspSocket, errno);
    close(this->rtspSocket);
    this->rtspSocket = -1;
    freeTxBuffer();
    return false;
  }

  if (listen(this->rtspSocket, 5) < 0) {
    RTSP_LOGE(LOG_TAG, "Failed to listen on RTSP socket.");
    close(this->rtspSocket);
    this->rtspSocket = -1;
    freeTxBuffer();
    return false;
  }

#ifdef RTSP_VIDEO_NONBLOCK
  if (this->isVideo && this->rtpVideoTaskHandle == NULL) {
    if (xTaskCreate(rtpVideoTaskWrapper, "rtpVideoTask", RTP_STACK_SIZE, this, RTP_PRI, &this->rtpVideoTaskHandle) != pdPASS) {
      RTSP_LOGE(LOG_TAG, "Failed to create RTP video task.");
      close(this->rtspSocket);
      this->rtspSocket = -1;
      freeTxBuffer();
      return false;
    }
  }
#endif

  if (this->rtspTaskHandle == NULL) {
    if (xTaskCreate(rtspTaskWrapper, "rtspTask", RTSP_STACK_SIZE, this, RTSP_PRI, &this->rtspTaskHandle) != pdPASS) {
      RTSP_LOGE(LOG_TAG, "Failed to create RTSP task.");
      close(this->rtspSocket);
      this->rtspSocket = -1;
      freeTxBuffer();
      return false;
    }
  }

  RTSP_LOGI(LOG_TAG, "RTSP server setup completed, listening on port: %d", this->rtspPort);
  return true;
}

void RTSPServer::rtspTaskWrapper(void* pvParameters) {
  RTSPServer* server = static_cast<RTSPServer*>(pvParameters);
  server->rtspTask();
}

void RTSPServer::rtspTask() {
  this->rtspTaskRunning = true;

  struct sockaddr_in clientAddr;
  socklen_t addr_len = sizeof(clientAddr);
  fd_set read_fds;
  int client_sockets[MAX_CLIENTS] = {0};

  auto closeSlot = [&](int slotIdx, RTSP_Session* session) {
    const int sd = client_sockets[slotIdx];
    if (sd > 0) {
      close(sd);
      client_sockets[slotIdx] = 0;
    }
    if (session && xSemaphoreTake(this->sessionsMutex, portMAX_DELAY) == pdTRUE) {
      this->sessions.erase(session->sessionID);
      xSemaphoreGive(this->sessionsMutex);
    }
    decrementActiveRTSPClients();
    updateIsPlayingStatus();
    if (getActiveRTSPClients() == 0) {
      setIsPlaying(false);
      closeSockets();
      this->firstClientConnected   = false;
      this->firstClientIsMulticast = false;
      this->firstClientIsTCP       = false;
    }
  };

  while (!this->stopRequested) {
    if (this->disconnectAllRequested) {
      for (int i = 0; i < MAX_CLIENTS; ++i) {
        if (client_sockets[i] > 0) {
          close(client_sockets[i]);
          client_sockets[i] = 0;
        }
      }
      if (xSemaphoreTake(this->sessionsMutex, portMAX_DELAY) == pdTRUE) {
        this->sessions.clear();
        xSemaphoreGive(this->sessionsMutex);
      }
      this->activeRTSPClients      = 0;
      setIsPlaying(false);
      closeSockets();
      this->firstClientConnected   = false;
      this->firstClientIsMulticast = false;
      this->firstClientIsTCP       = false;
      this->disconnectAllRequested = false;
    }

    FD_ZERO(&read_fds);
    FD_SET(this->rtspSocket, &read_fds);
    int max_sd = this->rtspSocket;

    for (int i = 0; i < MAX_CLIENTS; ++i) {
      const int sd = client_sockets[i];
      if (sd > 0) {
        FD_SET(sd, &read_fds);
        if (sd > max_sd) {
          max_sd = sd;
        }
      }
    }

    struct timeval tv = {0, 50000};  // 50 ms wake interval for clean shutdown/idle sweep
    const int activity = select(max_sd + 1, &read_fds, NULL, NULL, &tv);

    if (this->stopRequested) {
      break;
    }

    if (activity < 0 && errno != EINTR) {
      RTSP_LOGE(LOG_TAG, "Select error (errno=%d)", errno);
      vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }

    if (activity > 0 && FD_ISSET(this->rtspSocket, &read_fds)) {
      const uint8_t currentMaxClients = getMaxClients();
      if (getActiveRTSPClients() >= currentMaxClients) {
        const int rejectedSock = accept(this->rtspSocket, (struct sockaddr*)&clientAddr, &addr_len);
        if (rejectedSock >= 0) {
          static constexpr char kBusy[] = "RTSP/1.0 503 Service Unavailable\r\n\r\n";
          send(rejectedSock, kBusy, sizeof(kBusy) - 1U, 0);
          close(rejectedSock);
          RTSP_LOGE(LOG_TAG, "Max clients reached. Sent 503 error to new client.");
        }
      } else {
        const int client_sock = accept(this->rtspSocket, (struct sockaddr*)&clientAddr, &addr_len);
        if (client_sock >= 0) {
          if (!setNonBlocking(client_sock)) {
            RTSP_LOGE(LOG_TAG, "Failed to set client socket to non-blocking mode.");
            close(client_sock);
          } else {
            configureClientSocket(client_sock);

            int freeSlot = -1;
            for (int i = 0; i < MAX_CLIENTS; ++i) {
              if (client_sockets[i] == 0) {
                freeSlot = i;
                break;
              }
            }

            if (freeSlot < 0) {
              close(client_sock);
            } else {
              RTSP_Session session = {};
              session.sessionID      = generateSessionID();
              session.sock           = client_sock;
              session.cseq           = 0;
              session.cVideoPort     = 0;
              session.cAudioPort     = 0;
              session.cSrtPort       = 0;
              session.isMulticast    = false;
              session.isPlaying      = false;
              session.isTCP          = false;
              session.isHttp         = false;
              session.httpSock       = -1;
              session.peerIp         = clientAddr.sin_addr.s_addr;
              session.lastActivityMs = millis();
              session.pendingClose   = false;

              if (xSemaphoreTake(this->sessionsMutex, portMAX_DELAY) == pdTRUE) {
                this->sessions[session.sessionID] = session;
                xSemaphoreGive(this->sessionsMutex);
              }
              client_sockets[freeSlot] = client_sock;
              incrementActiveRTSPClients();
              RTSP_LOGI(LOG_TAG, "New client connected on slot %d", freeSlot);
            }
          }
        }
      }
    }

    if (activity > 0) {
      for (int i = 0; i < MAX_CLIENTS; ++i) {
        const int sd = client_sockets[i];
        if (sd <= 0 || !FD_ISSET(sd, &read_fds)) {
          continue;
        }
        RTSP_Session* session = nullptr;
        if (xSemaphoreTake(this->sessionsMutex, portMAX_DELAY) == pdTRUE) {
          for (auto& sess : this->sessions) {
            if (sess.second.sock == sd) {
              session = &sess.second;
              break;
            }
          }
          xSemaphoreGive(this->sessionsMutex);
        }
        if (session) {
          const bool keepConnection = handleRTSPRequest(*session);
          if (!keepConnection) {
            closeSlot(i, session);
          }
        }
      }
    }

    // Sweep preempted (pendingClose) or idle non-playing clients.
    const uint32_t nowMs = millis();
    for (int i = 0; i < MAX_CLIENTS; ++i) {
      const int sd = client_sockets[i];
      if (sd <= 0) {
        continue;
      }
      RTSP_Session* session = nullptr;
      if (xSemaphoreTake(this->sessionsMutex, portMAX_DELAY) == pdTRUE) {
        for (auto& sess : this->sessions) {
          if (sess.second.sock == sd) {
            session = &sess.second;
            break;
          }
        }
        xSemaphoreGive(this->sessionsMutex);
      }
      if (!session) {
        continue;
      }
      const bool idleExpired = (!session->isPlaying &&
                                this->idleClientTimeoutMs > 0U &&
                                (nowMs - session->lastActivityMs >= this->idleClientTimeoutMs));
      if (session->pendingClose || idleExpired) {
        closeSlot(i, session);
      }
    }

    // Drain any incoming NAT-pinhole / symmetric-RTP packets so lwIP UDP_RECVMBOX stays empty.
    if (this->videoUnicastSocket >= 0) {
      uint8_t discard[64];
      for (int n = 0; n < 8; ++n) {
        if (recvfrom(this->videoUnicastSocket, discard, sizeof(discard), MSG_DONTWAIT, nullptr, nullptr) <= 0) {
          break;
        }
      }
    }
  }

  for (int i = 0; i < MAX_CLIENTS; ++i) {
    if (client_sockets[i] > 0) {
      close(client_sockets[i]);
      client_sockets[i] = 0;
    }
  }
  if (xSemaphoreTake(this->sessionsMutex, portMAX_DELAY) == pdTRUE) {
    this->sessions.clear();
    xSemaphoreGive(this->sessionsMutex);
  }
  setIsPlaying(false);
  this->rtspTaskRunning = false;
  this->rtspTaskHandle  = NULL;
  vTaskDelete(NULL);
}
