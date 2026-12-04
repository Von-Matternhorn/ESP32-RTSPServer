#include "ESP32-RTSPServer.h"
#include "libb64/cencode.h"
#include "libb64/cdecode.h"
#include <ctype.h>
#include <errno.h>

void RTSPServer::startSubtitlesTimer(esp_timer_cb_t userCallback) {
  if (this->sendSubtitlesTimer != nullptr) {
    esp_timer_stop(this->sendSubtitlesTimer);
    esp_timer_delete(this->sendSubtitlesTimer);
    this->sendSubtitlesTimer = nullptr;
  }
  const esp_timer_create_args_t timerConfig = {
    .callback              = userCallback,
    .arg                   = nullptr,
    .dispatch_method       = ESP_TIMER_TASK,
    .name                  = "periodic_timer",
    .skip_unhandled_events = false
  };
  if (esp_timer_create(&timerConfig, &sendSubtitlesTimer) == ESP_OK) {
    esp_timer_start_periodic(sendSubtitlesTimer, 1000000);
  }
}

void RTSPServer::setMaxClients(uint8_t newMaxClients) {
  if (xSemaphoreTake(maxClientsMutex, portMAX_DELAY) == pdTRUE) {
    if (newMaxClients <= MAX_CLIENTS) {
      this->maxClients = newMaxClients;
      RTSP_LOGI(LOG_TAG, "Max clients updated to: %d", this->maxClients);
    } else {
      RTSP_LOGW(LOG_TAG, "Requested max clients (%d) exceeds limit (%d). Clamped.", newMaxClients, MAX_CLIENTS);
      this->maxClients = MAX_CLIENTS;
    }
    xSemaphoreGive(maxClientsMutex);
  } else {
    RTSP_LOGE(LOG_TAG, "Failed to acquire maxClients mutex");
  }
}

uint8_t RTSPServer::getMaxClients() {
  uint8_t clients = 0;
  if (xSemaphoreTake(maxClientsMutex, portMAX_DELAY) == pdTRUE) {
    clients = this->maxClients;
    xSemaphoreGive(maxClientsMutex);
  } else {
    RTSP_LOGE(LOG_TAG, "Failed to acquire maxClients mutex");
  }
  return clients;
}

void RTSPServer::incrementActiveRTSPClients() {
  if (this->activeRTSPClients < 255) {
    this->activeRTSPClients++;
    RTSP_LOGI(LOG_TAG, "Active RTSP clients count incremented: %d", this->activeRTSPClients);
  } else {
    RTSP_LOGW(LOG_TAG, "Max RTSP clients reached: %d", 255);
  }
}

void RTSPServer::decrementActiveRTSPClients() {
  if (this->activeRTSPClients > 0) {
    this->activeRTSPClients--;
    RTSP_LOGI(LOG_TAG, "Active RTSP clients count decremented: %d", this->activeRTSPClients);
  } else {
    RTSP_LOGW(LOG_TAG, "Min RTSP clients already: %d", 0);
  }
}

uint8_t RTSPServer::getActiveRTSPClients() {
  return this->activeRTSPClients;
}

void RTSPServer::updateIsPlayingStatus() {
  bool anyClientStreaming = false;
  if (xSemaphoreTake(sessionsMutex, portMAX_DELAY) == pdTRUE) {
    for (const auto& sessionPair : sessions) {
      if (sessionPair.second.isPlaying && !sessionPair.second.pendingClose) {
        anyClientStreaming = true;
        break;
      }
    }
    xSemaphoreGive(sessionsMutex);
  }
  setIsPlaying(anyClientStreaming);
}

void RTSPServer::setIsPlaying(bool playing) {
  xSemaphoreTake(isPlayingMutex, portMAX_DELAY);
  this->isPlaying = playing;
  xSemaphoreGive(isPlayingMutex);
}

bool RTSPServer::getIsPlaying() const {
  bool playing = false;
  xSemaphoreTake(isPlayingMutex, portMAX_DELAY);
  playing = this->isPlaying;
  xSemaphoreGive(isPlayingMutex);
  return playing;
}

bool RTSPServer::hasPlayingClient() const {
  return getIsPlaying();
}

void RTSPServer::disconnectAllClients() {
  this->disconnectAllRequested = true;
}

bool RTSPServer::readyToSendFrame() const {
  return getIsPlaying() && this->rtpFrameSent;
}

bool RTSPServer::readyToSendAudio() const {
  return getIsPlaying() && this->rtpAudioSent;
}

bool RTSPServer::readyToSendSubtitles() const {
  return getIsPlaying() && this->rtpSubtitlesSent;
}

int RTSPServer::captureCSeq(const char* request) {
  char val[24];
  if (!rtsp_rfc2435::extractHeaderLine(request, "CSeq:", val, sizeof(val))) {
    return -1;
  }
  if (val[0] < '0' || val[0] > '9') {
    return -1;
  }
  errno = 0;
  char* end = nullptr;
  const unsigned long cseq = strtoul(val, &end, 10);
  if (errno != 0 || end == val || *end != '\0' || cseq > 2147483647UL) {
    return -1;
  }
  return static_cast<int>(cseq);
}

uint32_t RTSPServer::generateSessionID() {
  return esp_random() | 1U;
}

uint32_t RTSPServer::extractSessionID(const char* request) {
  char val[48];
  if (!rtsp_rfc2435::extractHeaderLine(request, "Session:", val, sizeof(val))) {
    return 0;
  }
  if (val[0] < '0' || val[0] > '9') {
    return 0;
  }
  errno = 0;
  char* end = nullptr;
  const unsigned long sessionID = strtoul(val, &end, 10);
  if (errno != 0 || end == val) {
    return 0;
  }
  if (*end != '\0' && *end != ';' && !isspace(static_cast<unsigned char>(*end))) {
    return 0;
  }
  return static_cast<uint32_t>(sessionID);
}

const char* RTSPServer::dateHeader() {
  static char buffer[50];
  time_t      now = time(NULL);
  struct tm   utc;
  gmtime_r(&now, &utc);
  strftime(buffer, sizeof(buffer), "Date: %a, %d %b %Y %H:%M:%S GMT", &utc);
  return buffer;
}

bool RTSPServer::setCredentials(const char* username, const char* password) {
  if (username && password && strlen(username) > 0 && strlen(password) > 0) {
    char credentials[128];
    snprintf(credentials, sizeof(credentials), "%s:%s", username, password);

    base64_encodestate state;
    base64_init_encodestate(&state);
    int encodedLen = base64_encode_chars(credentials, strlen(credentials), base64Credentials);
    base64Credentials[encodedLen] = '\0';

    authEnabled = true;
    RTSP_LOGI(LOG_TAG, "Authentication enabled with provided credentials.");
    return true;
  } else {
    authEnabled = false;
    RTSP_LOGI(LOG_TAG, "Authentication disabled.");
    return false;
  }
}

bool RTSPServer::decodeBase64(const char* input, size_t inputLen, char* output, size_t* outputLen) {
  base64_decodestate state;
  base64_init_decodestate(&state);
  int len = base64_decode_block(input, inputLen, output, &state);
  if (len >= 0) {
    *outputLen = static_cast<size_t>(len);
    output[len] = '\0';
    return true;
  }
  return false;
}

size_t RTSPServer::snapshotPlayingTargets(ActiveTarget* out, size_t maxOut, int mediaType) {
  if (!out || maxOut == 0) {
    return 0;
  }
  size_t count = 0;
  if (xSemaphoreTake(sessionsMutex, portMAX_DELAY) == pdTRUE) {
    for (const auto& pair : this->sessions) {
      const RTSP_Session& s = pair.second;
      if (!s.isPlaying || s.pendingClose) {
        continue;
      }
      if (count >= maxOut) {
        break;
      }
      uint16_t port = 0;
      if (mediaType == 0) {
        port = s.cVideoPort;
      } else if (mediaType == 1) {
        port = s.cAudioPort;
      } else {
        port = s.cSrtPort;
      }
      out[count++] = {
        s.isHttp ? s.httpSock : s.sock,
        s.peerIp,
        port,
        s.isTCP,
        s.isMulticast
      };
    }
    xSemaphoreGive(sessionsMutex);
  }
  return count;
}

RTSPServer::FrameStats RTSPServer::getLastFrameStats() const {
  FrameStats stats;
  if (xSemaphoreTake(statsMutex, portMAX_DELAY) == pdTRUE) {
    stats = this->lastFrameStats;
    xSemaphoreGive(statsMutex);
  }
  return stats;
}

RTSPServer::PackError RTSPServer::getLastPackError() const {
  return this->lastPackError;
}

void RTSPServer::setFrameStatsCallback(FrameStatsCallback cb, void* userCtx) {
  this->frameStatsCb  = cb;
  this->frameStatsCtx = userCtx;
}

void RTSPServer::setUdpOnly(bool udpOnly, bool allowMulticast) {
  if (udpOnly) {
    this->allowedTransportMask = allowMulticast ? ALLOW_UDP_ONLY : ALLOW_UDP_UNICAST;
  } else {
    this->allowedTransportMask = ALLOW_ALL;
  }
}

void RTSPServer::setAllowedTransport(uint8_t mask) {
  this->allowedTransportMask = mask;
}

void RTSPServer::setUdpTos(int tos) {
  this->udpTos = tos;
}

void RTSPServer::setUdpPacing(uint8_t burstPackets, uint32_t burstDelayUs) {
  this->udpBurstPackets = burstPackets;
  this->udpBurstDelayUs = burstDelayUs;
}

void RTSPServer::setUdpRetryPolicy(uint8_t  maxRetries,
                                   uint8_t  fastRetries,
                                   uint32_t fastRetryDelayUs,
                                   bool     abortFrameOnError) {
  this->udpMaxRetries        = maxRetries;
  this->udpFastRetries       = fastRetries;
  this->udpFastRetryDelayUs  = fastRetryDelayUs;
  this->abortFrameOnUdpError = abortFrameOnError;
}

void RTSPServer::setTxBufferSize(size_t bytes, bool preferInternalDram, bool dropOversizedFrames) {
  this->txBufRequestedSize   = (bytes > 0) ? bytes : RTSP_TX_BUFFER_SIZE;
  this->txPreferInternalDram = preferInternalDram;
  this->dropOversizedFrames  = dropOversizedFrames;
}

void RTSPServer::setReplacePlayingClient(bool enable) {
  this->replacePlayingClient = enable;
}

void RTSPServer::setIdleClientTimeoutMs(uint32_t timeoutMs) {
  this->idleClientTimeoutMs = timeoutMs;
}
