#include "ESP32-RTSPServer.h"
#include <errno.h>
#include <fcntl.h>

void RTSPServer::checkAndSetupUDP(int& rtpSocket, bool isMulticast, uint16_t rtpPort, IPAddress rtpIp) {
  if (rtpSocket != -1) {
    return;
  }

  rtpSocket = socket(AF_INET, SOCK_DGRAM, 0);
  if (rtpSocket < 0) {
    RTSP_LOGE(LOG_TAG, "Failed to create RTP socket");
    rtpSocket = -1;
    return;
  }

  int one = 1;
  setsockopt(rtpSocket, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

  if (!setNonBlocking(rtpSocket)) {
    RTSP_LOGE(LOG_TAG, "Failed to set RTP socket to non-blocking mode.");
    close(rtpSocket);
    rtpSocket = -1;
    return;
  }

  if (this->udpTos >= 0) {
    int tos = this->udpTos;
    setsockopt(rtpSocket, IPPROTO_IP, IP_TOS, &tos, sizeof(tos));
  }

  if (isMulticast) {
    setsockopt(rtpSocket, IPPROTO_IP, IP_MULTICAST_TTL, &this->rtpTTL, sizeof(this->rtpTTL));
  } else {
    struct sockaddr_in rtpAddr;
    memset(&rtpAddr, 0, sizeof(rtpAddr));
    rtpAddr.sin_family      = AF_INET;
    rtpAddr.sin_addr.s_addr = INADDR_ANY;
    rtpAddr.sin_port        = htons(rtpPort);
    if (bind(rtpSocket, (struct sockaddr*)&rtpAddr, sizeof(rtpAddr)) < 0) {
      RTSP_LOGE(LOG_TAG, "Failed to bind RTP socket on port %d (errno=%d)", rtpPort, errno);
      close(rtpSocket);
      rtpSocket = -1;
      return;
    }
  }
}

void RTSPServer::configureClientSocket(int sock) {
  if (sock < 0) {
    return;
  }
  int one = 1;
  setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  setsockopt(sock, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
#ifdef TCP_KEEPIDLE
  int keepIdle = 10;
  setsockopt(sock, IPPROTO_TCP, TCP_KEEPIDLE, &keepIdle, sizeof(keepIdle));
#endif
#ifdef TCP_KEEPINTVL
  int keepIntvl = 3;
  setsockopt(sock, IPPROTO_TCP, TCP_KEEPINTVL, &keepIntvl, sizeof(keepIntvl));
#endif
#ifdef TCP_KEEPCNT
  int keepCnt = 3;
  setsockopt(sock, IPPROTO_TCP, TCP_KEEPCNT, &keepCnt, sizeof(keepCnt));
#endif
}

bool RTSPServer::sendAllText(int sock, const char* buf, size_t len) {
  if (sock < 0 || !buf) {
    return false;
  }
  size_t         sent    = 0;
  const uint32_t startMs = millis();
  while (sent < len) {
    const ssize_t n = send(sock, buf + sent, len - sent, 0);
    if (n > 0) {
      sent += static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (millis() - startMs > 500U) {
        return false;
      }
      fd_set wfds;
      FD_ZERO(&wfds);
      FD_SET(sock, &wfds);
      struct timeval tv = {0, 20000};
      if (select(sock + 1, nullptr, &wfds, nullptr, &tv) <= 0) {
        return false;
      }
      continue;
    }
    return false;
  }
  return true;
}

void RTSPServer::sendTcpPacket(const uint8_t* packet, size_t packetSize, int sock) {
  if (sock < 0 || !packet || packetSize == 0) {
    return;
  }
  if (xSemaphoreTake(sendTcpMutex, portMAX_DELAY) == pdTRUE) {
    size_t         sent    = 0;
    const uint32_t startMs = millis();
    while (sent < packetSize) {
      const ssize_t result = send(sock, packet + sent, packetSize - sent, 0);
      if (result < 0) {
        const int err = errno;
        if (err == EAGAIN || err == EWOULDBLOCK) {
          if (millis() - startMs > 500U) {
            RTSP_LOGE(LOG_TAG, "TCP packet send timed out");
            break;
          }
          fd_set write_fds;
          FD_ZERO(&write_fds);
          FD_SET(sock, &write_fds);
          struct timeval tv = {0, 50000};
          const int ret = select(sock + 1, NULL, &write_fds, NULL, &tv);
          if (ret <= 0) {
            RTSP_LOGE(LOG_TAG, "Failed to send TCP packet, select timeout or error");
            break;
          }
          continue;
        } else if (err != EPIPE && err != ECONNRESET && err != ENOTCONN && err != EBADF) {
          RTSP_LOGE(LOG_TAG, "Failed to send TCP packet, errno: %d", err);
          break;
        } else {
          break;
        }
      } else {
        sent += static_cast<size_t>(result);
      }
    }
    xSemaphoreGive(sendTcpMutex);
  } else {
    RTSP_LOGE(LOG_TAG, "Failed to acquire mutex");
  }
}

bool RTSPServer::setNonBlocking(int sock) {
  const int flags = fcntl(sock, F_GETFL, 0);
  if (flags == -1) {
    RTSP_LOGE(LOG_TAG, "Failed to get socket flags");
    return false;
  }
  if (fcntl(sock, F_SETFL, flags | O_NONBLOCK) == -1) {
    RTSP_LOGE(LOG_TAG, "Failed to set socket to non-blocking mode");
    return false;
  }
  RTSP_LOGI(LOG_TAG, "Socket set to non-blocking mode");
  return true;
}
