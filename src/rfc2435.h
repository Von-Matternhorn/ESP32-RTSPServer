#pragma once

#include <cstddef>
#include <cstdint>

namespace rtsp_rfc2435 {

/// Parsed baseline JPEG metadata and scan payload slice.
struct ParsedJpeg {
  const uint8_t* scanData    = nullptr;
  size_t         scanLen     = 0;
  uint16_t       width       = 0;
  uint16_t       height      = 0;
  uint16_t       dri         = 0;  ///< Restart interval from 0xDD DRI marker (0 if absent).
  uint8_t        rfcType     = 0;  ///< 0 = 4:2:2, 1 = 4:2:0, OR'd with 0x40 when dri > 0.
  uint8_t        qtable0[64] = {};
  uint8_t        qtable1[64] = {};
};

/// Descriptor of one RTP packet inside the contiguous TX buffer.
struct RtpSlice {
  size_t   offset = 0;  ///< Offset of 4-byte TCP '$' prefix (UDP RTP starts at offset + 4).
  uint16_t rtpLen = 0;  ///< RTP packet length excluding the 4-byte TCP prefix.
};

/// Result of packing a parsed JPEG frame into RTP/JPEG slices.
enum class PackResult : uint8_t {
  OK = 0,
  INVALID_JPEG,
  BUFFER_OVERFLOW,
  NO_BUFFER
};

/// Parse a baseline JPEG frame (SOF0/DQT/DRI/SOS/EOI) without copying scan data.
bool parseJpegFrame(const uint8_t* buf, size_t len, ParsedJpeg& out);

/// Compute the RFC 2435 header + RTP header length for a packet at @p scanOffset.
size_t rfc2435PacketHeaderLen(bool isFirst, bool hasDri);

/// Build a single RFC 2435 RTP/JPEG packet with 4-byte TCP interleaved prefix at @p outBuf.
/// Returns total bytes written (4 + rtpLen), or 0 if arguments are invalid.
size_t buildRfc2435Packet(const ParsedJpeg& jpg,
                          size_t            scanOffset,
                          size_t            payloadLen,
                          bool              isLast,
                          uint16_t          seq,
                          uint32_t          rtpTs,
                          uint32_t          ssrc,
                          uint8_t           tcpChannel,
                          uint8_t*          outBuf,
                          size_t            outBufCapacity);

/// Pack all RFC 2435 slices (with Q=255 dynamic DQT on slice 0) into @p txBuf.
PackResult packRfc2435Frame(const ParsedJpeg& jpg,
                            uint32_t          rtpTs,
                            uint32_t          ssrc,
                            uint16_t&         inOutSeq,
                            uint8_t           tcpChannel,
                            size_t            maxRtpSize,
                            uint8_t*          txBuf,
                            size_t            txBufBytes,
                            RtpSlice*         slices,
                            size_t            maxSlices,
                            size_t&           outSliceCount);

/// Case-insensitive extraction of an RTSP header value (trimmed of OWS).
bool extractHeaderLine(const char* req, const char* headerName, char* out, size_t outSize);

/// Parse unicast UDP client_port=RTP[-RTCP], rejecting TCP interleaved or multicast.
bool parseUdpClientPorts(const char* transportHeader, uint16_t& outRtpPort, uint16_t& outRtcpPort);

}  // namespace rtsp_rfc2435
