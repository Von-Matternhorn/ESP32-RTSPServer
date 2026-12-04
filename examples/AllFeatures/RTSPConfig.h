// RTSPConfig.h
#ifndef RTSP_CONFIG_H
#define RTSP_CONFIG_H

// Define RTSP_LOGGING_ENABLED to enable logging
//#define RTSP_LOGGING_ENABLED // save 7.7kb of flash

// User defined options in sketch
//#define OVERRIDE_RTSP_SINGLE_CLIENT_MODE // Allow multiple clients for unicast or TCP
//#define RTSP_VIDEO_NONBLOCK // Stream video asynchronously from rtpVideoTask after packing into DRAM
//#define RTSP_UDP_ONLY // Reject TCP/interleaved and multicast clients with RTSP 461 Unsupported Transport
//#define RTSP_REPLACE_PLAYING_CLIENT // Allow a new PLAYing unicast client to replace a stale playing session
//#define RTSP_TX_BUFFER_SIZE (48U * 1024U) // Pre-packed DRAM RTP slice buffer size
//#define RTSP_MAX_RTP_SIZE 1400U // Maximum RTP packet payload+header size (bytes)

#endif // RTSP_CONFIG_H
