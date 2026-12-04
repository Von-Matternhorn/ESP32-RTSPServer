#ifndef ESP32_RTSP_SERVER_H
#define ESP32_RTSP_SERVER_H

#include <WiFi.h>
#include "lwip/sockets.h"
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <esp_rom_sys.h>
#include <map>

#include "rfc2435.h"

// Include user RTSPConfig.h BEFORE macro defaults so overrides take effect cleanly.
#ifdef __has_include
  #if __has_include("RTSPConfig.h")
    #include "RTSPConfig.h"
  #endif
#endif

#ifndef RTSP_TX_BUFFER_SIZE
  #define RTSP_TX_BUFFER_SIZE (48U * 1024U)
#endif

#ifndef RTSP_MAX_RTP_SIZE
  #define RTSP_MAX_RTP_SIZE 1400U
#endif

#ifndef MAX_RTSP_BUFFER
  #define MAX_RTSP_BUFFER (512U * 1024U)
#endif

#ifndef RTP_STACK_SIZE
  #define RTP_STACK_SIZE (1024 * 8)
#endif

#ifndef RTP_PRI
  #define RTP_PRI 10
#endif

#ifndef RTSP_STACK_SIZE
  #define RTSP_STACK_SIZE (1024 * 8)
#endif

#ifndef RTSP_PRI
  #define RTSP_PRI 10
#endif

#ifndef MAX_CLIENTS
  #define MAX_CLIENTS 10
#endif

#ifndef RTSP_BUFFER_SIZE
  #define RTSP_BUFFER_SIZE 4096
#endif

#ifdef RTSP_LOGGING_ENABLED
  #define RTSP_LOGI(tag, format, ...) ESP_LOGI(tag, format, ##__VA_ARGS__)
  #define RTSP_LOGW(tag, format, ...) ESP_LOGW(tag, format, ##__VA_ARGS__)
  #define RTSP_LOGE(tag, format, ...) ESP_LOGE(tag, format, ##__VA_ARGS__)
  #define RTSP_LOGD(tag, format, ...) ESP_LOGD(tag, format, ##__VA_ARGS__)
#else
  #define RTSP_LOGI(tag, format, ...)
  #define RTSP_LOGW(tag, format, ...)
  #define RTSP_LOGE(tag, format, ...)
  #define RTSP_LOGD(tag, format, ...)
#endif

#define MAX_COOKIE_LENGTH 128 // max length of session cookie

struct RTSP_Session {
  uint32_t sessionID;
  int sock;
  int cseq;
  uint16_t cVideoPort;
  uint16_t cAudioPort;
  uint16_t cSrtPort;
  bool isMulticast;
  bool isPlaying;
  bool isTCP;
  bool isHttp;
  int httpSock;
  char sessionCookie[MAX_COOKIE_LENGTH];
  uint32_t peerIp;
  uint32_t lastActivityMs;
  bool pendingClose;
};

class RTSPServer {
public:
  enum TransportType {
    VIDEO_ONLY,
    AUDIO_ONLY,
    SUBTITLES_ONLY,
    VIDEO_AND_AUDIO,
    VIDEO_AND_SUBTITLES,
    AUDIO_AND_SUBTITLES,
    VIDEO_AUDIO_SUBTITLES,
    NONE,
  };

  /// Bitmask controlling allowed client transport modes in RTSP SETUP.
  enum AllowedTransport : uint8_t {
    ALLOW_UDP_UNICAST   = 0x01,
    ALLOW_UDP_MULTICAST = 0x02,
    ALLOW_TCP           = 0x04,
    ALLOW_UDP_ONLY      = ALLOW_UDP_UNICAST | ALLOW_UDP_MULTICAST,
    ALLOW_ALL           = ALLOW_UDP_UNICAST | ALLOW_UDP_MULTICAST | ALLOW_TCP
  };

  /// Diagnostic error code from the most recent packFrame() / sendRTSPFrame().
  enum class PackError : uint8_t {
    NONE = 0,
    INVALID_JPEG,
    BUFFER_OVERFLOW,
    BUSY,
    NO_BUFFER
  };

  /// Per-frame transmission telemetry for ABR / congestion feedback.
  struct FrameStats {
    bool     sent         = false;
    bool     dropped      = false;
    bool     congested    = false;
    uint16_t backoffCount = 0;
    uint16_t packetsSent  = 0;
    uint16_t packetsTotal = 0;
    int64_t  txDurationUs = 0;
    uint32_t frameBytes   = 0;
  };

  typedef void (*FrameReleaseCallback)(void* ctx);
  typedef void (*FrameStatsCallback)(const FrameStats& stats, void* userCtx);

  RTSPServer();
  ~RTSPServer();

  bool init(TransportType transport = NONE, uint16_t rtspPort = 0, uint32_t sampleRate = 0, uint16_t port1 = 0, uint16_t port2 = 0, uint16_t port3 = 0, IPAddress rtpIp = IPAddress(), uint8_t rtpTTL = 255);

  void deinit();

  bool reinit();

  /// Parse JPEG + pack all RFC 2435 Q=255 slices into DRAM txBuf before network I/O.
  bool packFrame(const uint8_t* data, size_t len);

  /// Transmit the pre-packed DRAM slices from packFrame().
  bool sendPackedFrame(FrameStats* outStats = nullptr);

  /// Pack and send a JPEG frame (compatible with upstream signature, plus optional
  /// stats and early buffer release callback invoked right after packing).
  bool sendRTSPFrame(const uint8_t*       data,
                     size_t               len,
                     int                  quality,
                     int                  width,
                     int                  height,
                     FrameStats*          outStats         = nullptr,
                     FrameReleaseCallback onBufferConsumed = nullptr,
                     void*                releaseCtx       = nullptr);

  /// Convenience overload omitting unused quality/width/height (parsed from JPEG).
  bool sendRTSPFrame(const uint8_t*       data,
                     size_t               len,
                     FrameStats*          outStats         = nullptr,
                     FrameReleaseCallback onBufferConsumed = nullptr,
                     void*                releaseCtx       = nullptr);

  void sendRTSPAudio(int16_t* data, size_t len);

  void sendRTSPSubtitles(char* data, size_t len);

  void startSubtitlesTimer(esp_timer_cb_t userCallback);

  bool readyToSendFrame() const;

  bool readyToSendAudio() const;

  bool readyToSendSubtitles() const;

  bool setCredentials(const char* username, const char* password);

  // --- Low-latency & congestion-control configuration ---
  FrameStats getLastFrameStats() const;
  PackError getLastPackError() const;
  void setFrameStatsCallback(FrameStatsCallback cb, void* userCtx = nullptr);

  /// Enforce UDP-only transport (reject TCP/interleaved with RTSP 461).
  void setUdpOnly(bool udpOnly, bool allowMulticast = false);
  void setAllowedTransport(uint8_t mask);

  /// Set IP_TOS on UDP RTP sockets (default 0xA0 = DSCP CS5 / WMM AC_VI; -1 disables).
  void setUdpTos(int tos);

  /// Pace UDP bursts by delaying @p burstDelayUs after every @p burstPackets packets (0 disables).
  void setUdpPacing(uint8_t burstPackets, uint32_t burstDelayUs);

  /// Configure UDP ENOMEM/EAGAIN retry backoff and atomic frame abort on TX failure.
  void setUdpRetryPolicy(uint8_t maxRetries, uint8_t fastRetries, uint32_t fastRetryDelayUs, bool abortFrameOnError);

  /// Configure the contiguous TX slice buffer (default 48 KB in internal DRAM).
  void setTxBufferSize(size_t bytes, bool preferInternalDram = true, bool dropOversizedFrames = false);

  /// When enabled, a newly PLAYing unicast client replaces any stale playing client.
  void setReplacePlayingClient(bool enable);

  /// Close non-playing idle TCP clients after @p timeoutMs (0 disables; default 30000 ms).
  void setIdleClientTimeoutMs(uint32_t timeoutMs);

  bool hasPlayingClient() const;
  void disconnectAllClients();

  uint32_t rtpFps;
  TransportType transport;
  uint32_t sampleRate;
  int rtspPort;
  IPAddress rtpIp;
  uint8_t rtpTTL;
  uint16_t rtpVideoPort;
  uint16_t rtpAudioPort;
  uint16_t rtpSubtitlesPort;
  uint8_t maxRTSPClients;

private:
  struct ActiveTarget {
    int      sock;
    uint32_t peerIp;
    uint16_t port;
    bool     isTCP;
    bool     isMulticast;
  };

  int rtspSocket;
  int videoUnicastSocket;
  int audioUnicastSocket;
  int subtitlesUnicastSocket;
  int videoMulticastSocket;
  int audioMulticastSocket;
  int subtitlesMulticastSocket;
  uint8_t activeRTSPClients;
  uint8_t maxClients;
  TaskHandle_t rtpVideoTaskHandle;
  TaskHandle_t rtspTaskHandle;
  std::map<uint32_t, RTSP_Session> sessions;
  byte* rtspStreamBuffer;
  size_t rtspStreamBufferSize;
  volatile bool rtpFrameSent;
  bool rtpAudioSent;
  bool rtpSubtitlesSent;
  uint8_t vQuality;
  uint16_t vWidth;
  uint16_t vHeight;
  uint16_t videoSequenceNumber;
  uint32_t videoTimestamp;
  uint32_t videoSSRC;
  uint16_t audioSequenceNumber;
  uint32_t audioTimestamp;
  uint32_t audioSSRC;
  uint16_t subtitlesSequenceNumber;
  uint32_t subtitlesTimestamp;
  uint32_t subtitlesSSRC;
  uint32_t rtpFrameCount;
  uint32_t lastRtpFPSUpdateTime;
  uint8_t videoCh;
  uint8_t audioCh;
  uint8_t subtitlesCh;
  bool isVideo;
  bool isAudio;
  bool isSubtitles;
  bool isPlaying;
  bool firstClientConnected;
  bool firstClientIsMulticast;
  bool firstClientIsTCP;
  bool authEnabled;
  char base64Credentials[128];
  esp_timer_handle_t sendSubtitlesTimer;
  SemaphoreHandle_t isPlayingMutex;
  SemaphoreHandle_t sendTcpMutex;
  SemaphoreHandle_t maxClientsMutex;
  SemaphoreHandle_t sessionsMutex;
  SemaphoreHandle_t statsMutex;

  // Low-latency TX & congestion control state
  uint8_t* txBuf;
  size_t txBufCapacity;
  size_t txBufRequestedSize;
  bool txPreferInternalDram;
  bool dropOversizedFrames;
  rtsp_rfc2435::RtpSlice* slices;
  size_t maxSlices;
  size_t packedSliceCount;
  uint32_t packedFrameBytes;
  uint8_t allowedTransportMask;
  int udpTos;
  uint8_t udpBurstPackets;
  uint32_t udpBurstDelayUs;
  uint8_t udpMaxRetries;
  uint8_t udpFastRetries;
  uint32_t udpFastRetryDelayUs;
  bool abortFrameOnUdpError;
  bool replacePlayingClient;
  uint32_t idleClientTimeoutMs;
  int64_t streamStartUs;
  uint32_t multicastAddr;
  FrameStats lastFrameStats;
  PackError lastPackError;
  FrameStatsCallback frameStatsCb;
  void* frameStatsCtx;
  volatile bool stopRequested;
  volatile bool rtspTaskRunning;
  volatile bool rtpVideoTaskRunning;
  volatile bool disconnectAllRequested;

  bool allocateTxBuffer();
  void freeTxBuffer();
  size_t snapshotPlayingTargets(ActiveTarget* out, size_t maxOut, int mediaType);
  uint32_t currentRtpTimestamp();
  void updateFpsCounter();
  void recordFrameStats(const FrameStats& stats);
  bool sendUdpPacketWithRetry(int rtpSocket, const uint8_t* pkt, size_t len, const struct sockaddr_in& dst, FrameStats& stats);
  void transmitPackedSlices(FrameStats& stats);
  bool streamOversizedJpeg(const uint8_t* data, size_t len, FrameStats& stats);

  void closeSockets();

  void sendTcpPacket(const uint8_t* packet, size_t packetSize, int sock);

  bool sendAllText(int sock, const char* buf, size_t len);

  void configureClientSocket(int sock);

  void checkAndSetupUDP(int& rtpSocket, bool isMulticast, uint16_t rtpPort, IPAddress rtpIp = IPAddress());

  void sendRtpSubtitles(const char* data, size_t len, const ActiveTarget& target);

  void sendRtpAudio(const int16_t* data, size_t len, const ActiveTarget& target);

  static void rtpVideoTaskWrapper(void* pvParameters);

  void rtpVideoTask();

  void setMaxClients(uint8_t newMaxClients);

  uint8_t getMaxClients();

  void incrementActiveRTSPClients();

  void decrementActiveRTSPClients();

  uint8_t getActiveRTSPClients();

  void updateIsPlayingStatus();

  void setIsPlaying(bool playing);

  bool getIsPlaying() const;

  int captureCSeq(const char* request);

  uint32_t generateSessionID();

  uint32_t extractSessionID(const char* request);

  const char* dateHeader();

  void handleOptions(char* request, RTSP_Session& session);

  void handleDescribe(const RTSP_Session& session);

  void handleSetup(char* request, RTSP_Session& session);

  void handlePlay(RTSP_Session& session);

  void handlePause(RTSP_Session& session);

  void handleTeardown(RTSP_Session& session);

  void handleGetParameter(RTSP_Session& session);

  bool handleRTSPRequest(RTSP_Session& session);

  bool setNonBlocking(int sockfd);

  bool prepRTSP();

  static void rtspTaskWrapper(void* pvParameters);

  void rtspTask();

  static const char* LOG_TAG;

  void sendUnauthorizedResponse(RTSP_Session& session);
  void extractSessionCookie(const char* buffer, char* sessionCookie, size_t maxLen);
  bool isBase64Encoded(const char* buffer, size_t length);
  bool handleRTSPCommand(char* command, RTSP_Session& session);
  bool decodeBase64(const char* input, size_t inputLen, char* output, size_t* outputLen);
  void wrapInHTTP(const char* buffer, size_t len, char* response, size_t maxLen);
  RTSP_Session* findSessionByCookie(const char* cookie);
};

#endif // ESP32_RTSP_SERVER_H
