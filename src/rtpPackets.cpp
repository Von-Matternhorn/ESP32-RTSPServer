#include "ESP32-RTSPServer.h"
#include <errno.h>

void RTSPServer::rtpVideoTaskWrapper(void* pvParameters) {
  RTSPServer* server = static_cast<RTSPServer*>(pvParameters);
  server->rtpVideoTask();
}

void RTSPServer::rtpVideoTask() {
  this->rtpVideoTaskRunning = true;
  while (!this->stopRequested) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    if (this->stopRequested) {
      break;
    }
    if (this->packedSliceCount > 0U) {
      FrameStats stats;
      transmitPackedSlices(stats);
      this->packedSliceCount = 0U;
    }
    this->rtpFrameSent = true;
  }
  this->rtpVideoTaskRunning = false;
  this->rtpVideoTaskHandle  = NULL;
  vTaskDelete(NULL);
}

uint32_t RTSPServer::currentRtpTimestamp() {
  const int64_t elapsedUs = esp_timer_get_time() - this->streamStartUs;
  const uint64_t safeUs   = (elapsedUs > 0) ? static_cast<uint64_t>(elapsedUs) : 0ULL;
  return static_cast<uint32_t>((safeUs * 9ULL) / 100ULL);
}

void RTSPServer::updateFpsCounter() {
  this->rtpFrameCount++;
  const uint32_t currentTime = millis();
  if (currentTime - this->lastRtpFPSUpdateTime >= 1000U) {
    this->rtpFps               = this->rtpFrameCount;
    this->rtpFrameCount        = 0U;
    this->lastRtpFPSUpdateTime = currentTime;
  }
}

void RTSPServer::recordFrameStats(const FrameStats& stats) {
  if (this->statsMutex && xSemaphoreTake(this->statsMutex, portMAX_DELAY) == pdTRUE) {
    this->lastFrameStats = stats;
    xSemaphoreGive(this->statsMutex);
  }
  if (this->frameStatsCb) {
    this->frameStatsCb(stats, this->frameStatsCtx);
  }
}

bool RTSPServer::packFrame(const uint8_t* data, size_t len) {
  if (!this->rtpFrameSent) {
    this->lastPackError = PackError::BUSY;
    return false;
  }
  if (!this->txBuf || !this->slices) {
    if (!allocateTxBuffer()) {
      this->lastPackError = PackError::NO_BUFFER;
      return false;
    }
  }

  rtsp_rfc2435::ParsedJpeg jpg;
  if (!rtsp_rfc2435::parseJpegFrame(data, len, jpg)) {
    this->lastPackError = PackError::INVALID_JPEG;
    return false;
  }

  const uint32_t rtpTs = currentRtpTimestamp();
  this->videoTimestamp = rtpTs;

  const rtsp_rfc2435::PackResult res = rtsp_rfc2435::packRfc2435Frame(
      jpg,
      rtpTs,
      this->videoSSRC,
      this->videoSequenceNumber,
      this->videoCh,
      RTSP_MAX_RTP_SIZE,
      this->txBuf,
      this->txBufCapacity,
      this->slices,
      this->maxSlices,
      this->packedSliceCount);

  switch (res) {
    case rtsp_rfc2435::PackResult::OK:
      this->lastPackError    = PackError::NONE;
      this->packedFrameBytes = static_cast<uint32_t>(len);
      return true;
    case rtsp_rfc2435::PackResult::BUFFER_OVERFLOW:
      this->lastPackError = PackError::BUFFER_OVERFLOW;
      return false;
    case rtsp_rfc2435::PackResult::NO_BUFFER:
      this->lastPackError = PackError::NO_BUFFER;
      return false;
    case rtsp_rfc2435::PackResult::INVALID_JPEG:
    default:
      this->lastPackError = PackError::INVALID_JPEG;
      return false;
  }
}

bool RTSPServer::sendUdpPacketWithRetry(int                       rtpSocket,
                                        const uint8_t*            pkt,
                                        size_t                    len,
                                        const struct sockaddr_in& dst,
                                        FrameStats&               stats) {
  ssize_t n = sendto(rtpSocket, pkt, len, 0,
                     reinterpret_cast<const struct sockaddr*>(&dst), sizeof(dst));
  if (n >= 0) {
    return true;
  }

  stats.congested = true;
  if (errno != EAGAIN && errno != ENOMEM) {
    return false;
  }

  for (uint8_t retry = 0; retry < this->udpMaxRetries; ++retry) {
    stats.backoffCount++;
    if (retry < this->udpFastRetries) {
      if (this->udpFastRetryDelayUs > 0U) {
        esp_rom_delay_us(this->udpFastRetryDelayUs);
      }
    } else {
      vTaskDelay(1);
    }

    n = sendto(rtpSocket, pkt, len, 0,
               reinterpret_cast<const struct sockaddr*>(&dst), sizeof(dst));
    if (n >= 0) {
      return true;
    }
    if (errno != EAGAIN && errno != ENOMEM) {
      break;
    }
  }
  return false;
}

void RTSPServer::transmitPackedSlices(FrameStats& stats) {
  stats              = FrameStats{};
  stats.packetsTotal = static_cast<uint16_t>(this->packedSliceCount);
  stats.frameBytes   = this->packedFrameBytes;

  ActiveTarget targets[MAX_CLIENTS];
  const size_t targetCount = snapshotPlayingTargets(targets, MAX_CLIENTS, 0);
  if (targetCount == 0U || this->packedSliceCount == 0U) {
    recordFrameStats(stats);
    return;
  }

  const int64_t txStartUs   = esp_timer_get_time();
  bool          multicastTx = false;
  bool          anyFailed   = false;
  uint16_t      maxSent     = 0U;

  for (size_t t = 0; t < targetCount; ++t) {
    const ActiveTarget& target = targets[t];
    if (target.isMulticast) {
      if (multicastTx) {
        continue;
      }
      multicastTx = true;
    }

    if (target.isTCP) {
      for (size_t i = 0; i < this->packedSliceCount; ++i) {
        const rtsp_rfc2435::RtpSlice& s = this->slices[i];
        sendTcpPacket(this->txBuf + s.offset, static_cast<size_t>(s.rtpLen) + 4U, target.sock);
      }
      maxSent = static_cast<uint16_t>(this->packedSliceCount);
      continue;
    }

    const int rtpSocket = target.isMulticast ? this->videoMulticastSocket : this->videoUnicastSocket;
    if (rtpSocket < 0) {
      anyFailed = true;
      continue;
    }

    struct sockaddr_in dst = {};
    dst.sin_family      = AF_INET;
    dst.sin_addr.s_addr = target.isMulticast ? this->multicastAddr : target.peerIp;
    dst.sin_port        = htons(target.isMulticast ? this->rtpVideoPort : target.port);

    uint16_t sentCount = 0U;
    for (size_t i = 0; i < this->packedSliceCount; ++i) {
      const rtsp_rfc2435::RtpSlice& s = this->slices[i];
      if (!sendUdpPacketWithRetry(rtpSocket, this->txBuf + s.offset + 4U, s.rtpLen, dst, stats)) {
        anyFailed = true;
        if (this->abortFrameOnUdpError) {
          stats.dropped = true;
          break;
        }
      } else {
        sentCount++;
      }

      if (this->udpBurstPackets > 0U &&
          this->udpBurstDelayUs > 0U &&
          this->packedSliceCount > this->udpBurstPackets &&
          ((i + 1U) % this->udpBurstPackets) == 0U &&
          (i + 1U) < this->packedSliceCount) {
        esp_rom_delay_us(this->udpBurstDelayUs);
      }
    }
    if (sentCount > maxSent) {
      maxSent = sentCount;
    }
  }

  stats.packetsSent  = maxSent;
  stats.txDurationUs = esp_timer_get_time() - txStartUs;
  stats.dropped      = anyFailed && this->abortFrameOnUdpError;
  stats.sent         = !anyFailed;

  if (stats.sent) {
    updateFpsCounter();
  }
  recordFrameStats(stats);
}

bool RTSPServer::streamOversizedJpeg(const uint8_t* data, size_t len, FrameStats& stats) {
  stats            = FrameStats{};
  stats.frameBytes = static_cast<uint32_t>(len);

  rtsp_rfc2435::ParsedJpeg jpg;
  if (!rtsp_rfc2435::parseJpegFrame(data, len, jpg)) {
    this->lastPackError = PackError::INVALID_JPEG;
    recordFrameStats(stats);
    return false;
  }

  ActiveTarget targets[MAX_CLIENTS];
  const size_t targetCount = snapshotPlayingTargets(targets, MAX_CLIENTS, 0);
  if (targetCount == 0U) {
    recordFrameStats(stats);
    return false;
  }

  const uint32_t rtpTs  = currentRtpTimestamp();
  this->videoTimestamp  = rtpTs;
  const bool     hasDri = (jpg.dri > 0U);

  // Count total slices first for pacing and telemetry.
  size_t totalSlices = 0U;
  {
    size_t scanOff = 0U;
    while (scanOff < jpg.scanLen) {
      const size_t hdrLen     = rtsp_rfc2435::rfc2435PacketHeaderLen(scanOff == 0U, hasDri);
      size_t       payloadLen = RTSP_MAX_RTP_SIZE - hdrLen;
      if (scanOff + payloadLen > jpg.scanLen) {
        payloadLen = jpg.scanLen - scanOff;
      }
      scanOff += payloadLen;
      totalSlices++;
    }
  }
  stats.packetsTotal = static_cast<uint16_t>(totalSlices);

  const int64_t txStartUs   = esp_timer_get_time();
  uint8_t       pktBuf[RTSP_MAX_RTP_SIZE + 4U];
  uint16_t      nextSeq     = this->videoSequenceNumber;
  bool          multicastTx = false;
  bool          anyFailed   = false;
  uint16_t      maxSent     = 0U;

  for (size_t t = 0; t < targetCount; ++t) {
    const ActiveTarget& target = targets[t];
    if (target.isMulticast) {
      if (multicastTx) {
        continue;
      }
      multicastTx = true;
    }

    const int rtpSocket = target.isMulticast ? this->videoMulticastSocket : this->videoUnicastSocket;
    struct sockaddr_in dst = {};
    dst.sin_family      = AF_INET;
    dst.sin_addr.s_addr = target.isMulticast ? this->multicastAddr : target.peerIp;
    dst.sin_port        = htons(target.isMulticast ? this->rtpVideoPort : target.port);

    uint16_t seq        = this->videoSequenceNumber;
    size_t   scanOffset = 0U;
    size_t   sliceIdx   = 0U;
    uint16_t sentCount  = 0U;

    while (scanOffset < jpg.scanLen) {
      const bool   isFirst    = (scanOffset == 0U);
      const size_t hdrLen     = rtsp_rfc2435::rfc2435PacketHeaderLen(isFirst, hasDri);
      size_t       payloadLen = RTSP_MAX_RTP_SIZE - hdrLen;
      if (scanOffset + payloadLen > jpg.scanLen) {
        payloadLen = jpg.scanLen - scanOffset;
      }
      const bool   isLast  = (scanOffset + payloadLen == jpg.scanLen);
      const size_t pktSize = rtsp_rfc2435::buildRfc2435Packet(
          jpg, scanOffset, payloadLen, isLast,
          seq++, rtpTs, this->videoSSRC, this->videoCh,
          pktBuf, sizeof(pktBuf));
      if (pktSize == 0U) {
        anyFailed = true;
        break;
      }

      if (target.isTCP) {
        sendTcpPacket(pktBuf, pktSize, target.sock);
        sentCount++;
      } else if (rtpSocket < 0 ||
                 !sendUdpPacketWithRetry(rtpSocket, pktBuf + 4U, pktSize - 4U, dst, stats)) {
        anyFailed = true;
        if (this->abortFrameOnUdpError) {
          stats.dropped = true;
          break;
        }
      } else {
        sentCount++;
      }

      if (!target.isTCP &&
          this->udpBurstPackets > 0U &&
          this->udpBurstDelayUs > 0U &&
          totalSlices > this->udpBurstPackets &&
          ((sliceIdx + 1U) % this->udpBurstPackets) == 0U &&
          (sliceIdx + 1U) < totalSlices) {
        esp_rom_delay_us(this->udpBurstDelayUs);
      }

      scanOffset += payloadLen;
      sliceIdx++;
    }

    nextSeq = seq;
    if (sentCount > maxSent) {
      maxSent = sentCount;
    }
  }

  this->videoSequenceNumber = nextSeq;
  stats.packetsSent         = maxSent;
  stats.txDurationUs        = esp_timer_get_time() - txStartUs;
  stats.dropped             = anyFailed && this->abortFrameOnUdpError;
  stats.sent                = !anyFailed;

  if (stats.sent) {
    updateFpsCounter();
  }
  recordFrameStats(stats);
  return stats.sent;
}

bool RTSPServer::sendPackedFrame(FrameStats* outStats) {
  if (this->packedSliceCount == 0U || !this->rtpFrameSent) {
    return false;
  }

#ifdef RTSP_VIDEO_NONBLOCK
  if (this->rtpVideoTaskHandle != NULL) {
    this->rtpFrameSent = false;
    xTaskNotifyGive(this->rtpVideoTaskHandle);
    if (outStats) {
      *outStats = getLastFrameStats();
    }
    return true;
  }
#endif

  this->rtpFrameSent = false;
  FrameStats stats;
  transmitPackedSlices(stats);
  this->packedSliceCount = 0U;
  this->rtpFrameSent     = true;
  if (outStats) {
    *outStats = stats;
  }
  return stats.sent;
}

bool RTSPServer::sendRTSPFrame(const uint8_t*       data,
                               size_t               len,
                               int                  quality,
                               int                  width,
                               int                  height,
                               FrameStats*          outStats,
                               FrameReleaseCallback onBufferConsumed,
                               void*                releaseCtx) {
  (void)quality;
  (void)width;
  (void)height;

  if (packFrame(data, len)) {
    // Release camera_fb_t / GDMA buffer BEFORE any network TX begins.
    if (onBufferConsumed) {
      onBufferConsumed(releaseCtx);
    }
    return sendPackedFrame(outStats);
  }

  const PackError err = this->lastPackError;

#ifndef RTSP_VIDEO_NONBLOCK
  if (err == PackError::BUFFER_OVERFLOW && !this->dropOversizedFrames) {
    this->rtpFrameSent = false;
    FrameStats stats;
    const bool ok = streamOversizedJpeg(data, len, stats);
    this->rtpFrameSent = true;
    if (onBufferConsumed) {
      onBufferConsumed(releaseCtx);
    }
    if (outStats) {
      *outStats = stats;
    }
    return ok;
  }
#endif

  if (onBufferConsumed) {
    onBufferConsumed(releaseCtx);
  }

  FrameStats stats;
  stats.frameBytes = static_cast<uint32_t>(len);
  if (err == PackError::BUFFER_OVERFLOW) {
    stats.dropped   = true;
    stats.congested = true;
  }
  recordFrameStats(stats);
  if (outStats) {
    *outStats = stats;
  }
  return false;
}

bool RTSPServer::sendRTSPFrame(const uint8_t*       data,
                               size_t               len,
                               FrameStats*          outStats,
                               FrameReleaseCallback onBufferConsumed,
                               void*                releaseCtx) {
  return sendRTSPFrame(data, len, 0, 0, 0, outStats, onBufferConsumed, releaseCtx);
}

void RTSPServer::sendRTSPAudio(int16_t* data, size_t len) {
  this->rtpAudioSent = false;
  ActiveTarget targets[MAX_CLIENTS];
  const size_t count = snapshotPlayingTargets(targets, MAX_CLIENTS, 1);
  bool multicastSent = false;
  for (size_t i = 0; i < count; ++i) {
    if (targets[i].isMulticast) {
      if (multicastSent) continue;
      multicastSent = true;
    }
    sendRtpAudio(data, len, targets[i]);
  }
  this->rtpAudioSent = true;
}

void RTSPServer::sendRTSPSubtitles(char* data, size_t len) {
  this->rtpSubtitlesSent = false;
  ActiveTarget targets[MAX_CLIENTS];
  const size_t count = snapshotPlayingTargets(targets, MAX_CLIENTS, 2);
  bool multicastSent = false;
  for (size_t i = 0; i < count; ++i) {
    if (targets[i].isMulticast) {
      if (multicastSent) continue;
      multicastSent = true;
    }
    sendRtpSubtitles(data, len, targets[i]);
  }
  this->rtpSubtitlesSent = true;
}

void RTSPServer::sendRtpAudio(const int16_t* data, size_t len, const ActiveTarget& target) {
  const int    RtpHeaderSize     = 12;
  const int    MAX_FRAGMENT_SIZE = 1446;
  const size_t audioLen          = len;

  size_t fragmentOffset = 0;
  while (fragmentOffset < audioLen) {
    int fragmentLen = MAX_FRAGMENT_SIZE;
    if (fragmentOffset + static_cast<size_t>(fragmentLen) > audioLen) {
      fragmentLen = static_cast<int>(audioLen - fragmentOffset);
    }

    const int RtpPacketSize = fragmentLen + RtpHeaderSize;
    uint8_t packet[2048];
    memset(packet, 0x00, sizeof(packet));

    packet[0]  = '$';
    packet[1]  = this->audioCh;
    packet[2]  = (RtpPacketSize >> 8) & 0xFF;
    packet[3]  = RtpPacketSize & 0xFF;
    packet[4]  = 0x80;
    packet[5]  = 0x61 | 0x80;
    packet[6]  = (this->audioSequenceNumber >> 8) & 0xFF;
    packet[7]  = this->audioSequenceNumber & 0xFF;
    packet[8]  = (this->audioTimestamp >> 24) & 0xFF;
    packet[9]  = (this->audioTimestamp >> 16) & 0xFF;
    packet[10] = (this->audioTimestamp >> 8) & 0xFF;
    packet[11] = this->audioTimestamp & 0xFF;
    packet[12] = (this->audioSSRC >> 24) & 0xFF;
    packet[13] = (this->audioSSRC >> 16) & 0xFF;
    packet[14] = (this->audioSSRC >> 8) & 0xFF;
    packet[15] = this->audioSSRC & 0xFF;

    int packetOffset = RtpHeaderSize + 4;
    for (int i = 0; i < fragmentLen / 2; i++) {
      packet[packetOffset++] = (data[fragmentOffset / 2 + i] >> 8) & 0xFF;
      packet[packetOffset++] = data[fragmentOffset / 2 + i] & 0xFF;
    }

    if (target.isTCP) {
      sendTcpPacket(packet, static_cast<size_t>(packetOffset), target.sock);
    } else {
      const int rtpSocket = target.isMulticast ? this->audioMulticastSocket : this->audioUnicastSocket;
      if (rtpSocket >= 0) {
        struct sockaddr_in client_addr = {};
        client_addr.sin_family      = AF_INET;
        client_addr.sin_addr.s_addr = target.isMulticast ? this->multicastAddr : target.peerIp;
        client_addr.sin_port        = htons(target.isMulticast ? this->rtpAudioPort : target.port);
        sendto(rtpSocket, packet + 4, static_cast<size_t>(packetOffset - 4), 0,
               reinterpret_cast<const struct sockaddr*>(&client_addr), sizeof(client_addr));
      }
    }
    fragmentOffset += static_cast<size_t>(fragmentLen);
    this->audioSequenceNumber++;
    this->audioTimestamp += static_cast<uint32_t>(fragmentLen / 2);
  }
}

void RTSPServer::sendRtpSubtitles(const char* data, size_t len, const ActiveTarget& target) {
  const int RtpHeaderSize = 12;
  if (len + static_cast<size_t>(RtpHeaderSize) + 4U > 512U) {
    return;
  }
  const int RtpPacketSize = static_cast<int>(len) + RtpHeaderSize;

  uint8_t packet[512];
  memset(packet, 0x00, sizeof(packet));

  packet[0]  = '$';
  packet[1]  = this->subtitlesCh;
  packet[2]  = (RtpPacketSize >> 8) & 0xFF;
  packet[3]  = RtpPacketSize & 0xFF;
  packet[4]  = 0x80;
  packet[5]  = 0x80 | 0x62;
  packet[6]  = (this->subtitlesSequenceNumber >> 8) & 0xFF;
  packet[7]  = this->subtitlesSequenceNumber & 0xFF;
  packet[8]  = (this->subtitlesTimestamp >> 24) & 0xFF;
  packet[9]  = (this->subtitlesTimestamp >> 16) & 0xFF;
  packet[10] = (this->subtitlesTimestamp >> 8) & 0xFF;
  packet[11] = this->subtitlesTimestamp & 0xFF;
  packet[12] = (this->subtitlesSSRC >> 24) & 0xFF;
  packet[13] = (this->subtitlesSSRC >> 16) & 0xFF;
  packet[14] = (this->subtitlesSSRC >> 8) & 0xFF;
  packet[15] = this->subtitlesSSRC & 0xFF;

  int packetOffset = RtpHeaderSize + 4;
  memcpy(packet + packetOffset, data, len);
  packetOffset += static_cast<int>(len);

  if (target.isTCP) {
    sendTcpPacket(packet, static_cast<size_t>(packetOffset), target.sock);
  } else {
    const int rtpSocket = target.isMulticast ? this->subtitlesMulticastSocket : this->subtitlesUnicastSocket;
    if (rtpSocket >= 0) {
      struct sockaddr_in client_addr = {};
      client_addr.sin_family      = AF_INET;
      client_addr.sin_addr.s_addr = target.isMulticast ? this->multicastAddr : target.peerIp;
      client_addr.sin_port        = htons(target.isMulticast ? this->rtpSubtitlesPort : target.port);
      sendto(rtpSocket, packet + 4, static_cast<size_t>(packetOffset - 4), 0,
             reinterpret_cast<const struct sockaddr*>(&client_addr), sizeof(client_addr));
    }
  }
  this->subtitlesSequenceNumber++;
  this->subtitlesTimestamp += 1000U;
}
