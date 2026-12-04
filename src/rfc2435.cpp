#include "rfc2435.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>

namespace rtsp_rfc2435 {

namespace {

inline uint16_t readBe16(const uint8_t* p) {
  return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

inline void writeBe16(uint8_t* p, uint16_t v) {
  p[0] = static_cast<uint8_t>((v >> 8) & 0xFFU);
  p[1] = static_cast<uint8_t>(v & 0xFFU);
}

inline void writeBe32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>((v >> 24) & 0xFFU);
  p[1] = static_cast<uint8_t>((v >> 16) & 0xFFU);
  p[2] = static_cast<uint8_t>((v >> 8) & 0xFFU);
  p[3] = static_cast<uint8_t>(v & 0xFFU);
}

const char* findSubstringCaseInsensitive(const char* haystack, const char* needle) {
  if (!haystack || !needle || !*needle) {
    return nullptr;
  }
  const size_t nLen = strlen(needle);
  for (const char* p = haystack; *p != '\0'; ++p) {
    if (strncasecmp(p, needle, nLen) == 0) {
      return p;
    }
  }
  return nullptr;
}

}  // namespace

size_t rfc2435PacketHeaderLen(bool isFirst, bool hasDri) {
  return 12U + 8U + (hasDri ? 4U : 0U) + (isFirst ? 132U : 0U);
}

bool parseJpegFrame(const uint8_t* buf, size_t len, ParsedJpeg& out) {
  out = ParsedJpeg{};
  if (!buf || len < 32U || buf[0] != 0xFFU || buf[1] != 0xD8U) {
    return false;
  }

  bool    hasQ0     = false;
  bool    hasQ1     = false;
  bool    hasSof    = false;
  bool    chromaUseQ0 = false;
  uint8_t baseType  = 0;
  size_t  scanStart = 0;

  size_t pos = 2U;
  while (pos + 1U < len) {
    if (buf[pos] != 0xFFU) {
      return false;
    }
    while (pos + 1U < len && buf[pos + 1U] == 0xFFU) {
      ++pos;
    }
    if (pos + 1U >= len) {
      break;
    }
    const uint8_t marker = buf[pos + 1U];
    pos += 2U;

    // Standalone markers without length payload (stuffing, TEM, RST0..RST7, SOI, EOI).
    if (marker == 0x00U || marker == 0x01U ||
        (marker >= 0xD0U && marker <= 0xD8U)) {
      continue;
    }
    if (marker == 0xD9U) {
      break;
    }
    if (pos + 2U > len) {
      return false;
    }
    const uint16_t segLen = readBe16(buf + pos);
    if (segLen < 2U || pos + segLen > len) {
      return false;
    }
    const uint8_t* segData = buf + pos + 2U;
    const size_t   dataLen = segLen - 2U;

    if (marker == 0xDBU) {  // DQT
      size_t off = 0U;
      while (off < dataLen) {
        const uint8_t pqTq = segData[off++];
        const uint8_t pq   = (pqTq >> 4) & 0x0FU;
        const uint8_t tq   = pqTq & 0x0FU;
        if (pq != 0U || off + 64U > dataLen) {
          return false;
        }
        if (tq == 0U) {
          memcpy(out.qtable0, segData + off, 64U);
          hasQ0 = true;
        } else if (tq == 1U) {
          memcpy(out.qtable1, segData + off, 64U);
          hasQ1 = true;
        }
        off += 64U;
      }
    } else if (marker == 0xDDU) {  // DRI
      if (dataLen != 2U) {
        return false;
      }
      out.dri = readBe16(segData);
    } else if (marker == 0xC0U) {  // SOF0 (Baseline DCT)
      if (dataLen >= 9U) {
        out.height = readBe16(segData + 1U);
        out.width  = readBe16(segData + 3U);
        const uint8_t numComp = segData[5U];
        const uint8_t ySampling = segData[7U];
        // RFC 2435 §4.1: Type 0 = 4:2:2 (0x21), Type 1 = 4:2:0 (0x22).
        baseType = (ySampling == 0x22U) ? 1U : 0U;
        if (numComp >= 3U && dataLen >= static_cast<size_t>(6U + numComp * 3U)) {
          const uint8_t cbTq = segData[6U + 3U + 2U];
          const uint8_t crTq = segData[6U + 6U + 2U];
          chromaUseQ0 = (cbTq == 0U && crTq == 0U);
        } else if (numComp == 1U) {
          chromaUseQ0 = true;
        }
        hasSof = true;
      }
    } else if (marker == 0xDAU) {  // SOS
      pos += segLen;
      scanStart = pos;
      break;
    }

    pos += segLen;
  }

  if (hasQ0 && !hasQ1 && chromaUseQ0) {
    memcpy(out.qtable1, out.qtable0, 64U);
    hasQ1 = true;
  }

  if (scanStart == 0U || scanStart >= len || !hasQ0 || !hasQ1 || !hasSof ||
      out.width < 8U || out.height < 8U || out.width > 2040U || out.height > 2040U) {
    return false;
  }

  size_t eoiPos = 0U;
  for (size_t i = len - 2U; i >= scanStart; --i) {
    if (buf[i] == 0xFFU && buf[i + 1U] == 0xD9U) {
      eoiPos = i;
      break;
    }
    if (i == scanStart) {
      break;
    }
  }
  if (eoiPos <= scanStart) {
    return false;
  }

  out.scanData = buf + scanStart;
  out.scanLen  = eoiPos - scanStart;
  out.rfcType  = static_cast<uint8_t>(baseType | (out.dri > 0U ? 0x40U : 0x00U));
  return out.scanLen > 0U;
}

size_t buildRfc2435Packet(const ParsedJpeg& jpg,
                          size_t            scanOffset,
                          size_t            payloadLen,
                          bool              isLast,
                          uint16_t          seq,
                          uint32_t          rtpTs,
                          uint32_t          ssrc,
                          uint8_t           tcpChannel,
                          uint8_t*          outBuf,
                          size_t            outBufCapacity) {
  if (!outBuf || !jpg.scanData || payloadLen == 0U || scanOffset + payloadLen > jpg.scanLen) {
    return 0U;
  }

  const bool   isFirst = (scanOffset == 0U);
  const bool   hasDri  = (jpg.dri > 0U);
  const size_t hdrLen  = rfc2435PacketHeaderLen(isFirst, hasDri);
  const size_t rtpLen  = hdrLen + payloadLen;
  const size_t total   = 4U + rtpLen;

  if (total > outBufCapacity || rtpLen > 0xFFFFU) {
    return 0U;
  }

  // 4-byte RFC 2326 §10.12 TCP interleaved framing prefix ('$' + channel + BE16 length).
  // UDP callers send starting at outBuf + 4.
  outBuf[0] = '$';
  outBuf[1] = tcpChannel;
  writeBe16(outBuf + 2U, static_cast<uint16_t>(rtpLen));

  uint8_t* p = outBuf + 4U;

  // 12-byte RTP header (PT=26 JPEG).
  p[0] = 0x80U;
  p[1] = static_cast<uint8_t>(26U | (isLast ? 0x80U : 0x00U));
  writeBe16(p + 2U, seq);
  writeBe32(p + 4U, rtpTs);
  writeBe32(p + 8U, ssrc);

  // 8-byte RFC 2435 Main JPEG header (type-specific=0 + 24-bit fragment offset).
  writeBe32(p + 12U, static_cast<uint32_t>(scanOffset) & 0x00FFFFFFU);
  p[16] = jpg.rfcType;
  p[17] = 255U;  // Dynamic DQT included in first packet (RFC 2435 §4.2: Q=255 disables caching).
  p[18] = static_cast<uint8_t>(jpg.width / 8U);
  p[19] = static_cast<uint8_t>(jpg.height / 8U);

  size_t cursor = 20U;

  if (hasDri) {
    writeBe16(p + cursor, jpg.dri);
    p[cursor + 2U] = 0xFFU;  // F=1, L=1, Restart Count = 0x3FFF (first/last uncounted).
    p[cursor + 3U] = 0xFFU;
    cursor += 4U;
  }

  if (isFirst) {
    writeBe32(p + cursor, 0x00000080U);  // MBZ=0, 8-bit precision=0, DQT length=128 bytes.
    cursor += 4U;
    memcpy(p + cursor, jpg.qtable0, 64U);
    cursor += 64U;
    memcpy(p + cursor, jpg.qtable1, 64U);
    cursor += 64U;
  }

  memcpy(p + cursor, jpg.scanData + scanOffset, payloadLen);
  return total;
}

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
                            size_t&           outSliceCount) {
  outSliceCount = 0U;
  if (!txBuf || !slices || maxSlices == 0U || txBufBytes < 4U) {
    return PackResult::NO_BUFFER;
  }
  if (!jpg.scanData || jpg.scanLen == 0U ||
      maxRtpSize <= rfc2435PacketHeaderLen(true, true)) {
    return PackResult::INVALID_JPEG;
  }

  const bool hasDri     = (jpg.dri > 0U);
  uint16_t   nextSeq    = inOutSeq;
  size_t     txOffset   = 0U;
  size_t     scanOffset = 0U;
  size_t     sliceCount = 0U;

  while (scanOffset < jpg.scanLen) {
    if (sliceCount >= maxSlices) {
      return PackResult::BUFFER_OVERFLOW;
    }

    const bool   isFirst = (scanOffset == 0U);
    const size_t hdrLen  = rfc2435PacketHeaderLen(isFirst, hasDri);

    size_t payloadLen = maxRtpSize - hdrLen;
    if (scanOffset + payloadLen > jpg.scanLen) {
      payloadLen = jpg.scanLen - scanOffset;
    }
    const bool   isLast = (scanOffset + payloadLen == jpg.scanLen);
    const size_t rtpLen = hdrLen + payloadLen;
    const size_t total  = 4U + rtpLen;

    if (txOffset + total > txBufBytes) {
      return PackResult::BUFFER_OVERFLOW;
    }

    const size_t written = buildRfc2435Packet(
        jpg, scanOffset, payloadLen, isLast,
        nextSeq++, rtpTs, ssrc, tcpChannel,
        txBuf + txOffset, txBufBytes - txOffset);
    if (written == 0U) {
      return PackResult::INVALID_JPEG;
    }

    slices[sliceCount++] = {txOffset, static_cast<uint16_t>(rtpLen)};
    txOffset += written;
    scanOffset += payloadLen;
  }

  inOutSeq      = nextSeq;
  outSliceCount = sliceCount;
  return PackResult::OK;
}

bool extractHeaderLine(const char* req, const char* headerName, char* out, size_t outSize) {
  if (!req || !headerName || !*headerName || !out || outSize == 0U) {
    return false;
  }
  const size_t hLen = strlen(headerName);
  const char*  line = nullptr;
  for (const char* p = req; *p != '\0'; ++p) {
    if ((p == req || p[-1] == '\n') && strncasecmp(p, headerName, hLen) == 0) {
      line = p + hLen;
      break;
    }
  }
  if (!line) {
    return false;
  }
  while (*line == ' ' || *line == '\t') {
    ++line;
  }
  const char* eol = strstr(line, "\r\n");
  if (!eol) {
    eol = strchr(line, '\n');
  }
  size_t len = eol ? static_cast<size_t>(eol - line) : strlen(line);
  while (len > 0U && (line[len - 1U] == ' ' || line[len - 1U] == '\t' || line[len - 1U] == '\r')) {
    --len;
  }
  if (len >= outSize) {
    len = outSize - 1U;
  }
  memcpy(out, line, len);
  out[len] = '\0';
  return true;
}

bool parseUdpClientPorts(const char* transportHeader, uint16_t& outRtpPort, uint16_t& outRtcpPort) {
  if (!transportHeader) {
    return false;
  }
  if (findSubstringCaseInsensitive(transportHeader, "/TCP") != nullptr ||
      findSubstringCaseInsensitive(transportHeader, "interleaved=") != nullptr) {
    return false;
  }
  if (findSubstringCaseInsensitive(transportHeader, "multicast") != nullptr &&
      findSubstringCaseInsensitive(transportHeader, "unicast") == nullptr) {
    return false;
  }

  static constexpr char kKey[] = "client_port=";
  const char* p = findSubstringCaseInsensitive(transportHeader, kKey);
  if (!p) {
    return false;
  }

  const char* val = p + (sizeof(kKey) - 1U);
  unsigned int v0 = 0U;
  unsigned int v1 = 0U;
  const int parsed = sscanf(val, "%u-%u", &v0, &v1);
  if (parsed < 1) {
    return false;
  }
  if (parsed == 1 || v1 == 0U) {
    v1 = v0 + 1U;
  }
  if (v0 < 1U || v0 > 65535U || v1 < 1U || v1 > 65535U) {
    return false;
  }
  outRtpPort  = static_cast<uint16_t>(v0);
  outRtcpPort = static_cast<uint16_t>(v1);
  return true;
}

}  // namespace rtsp_rfc2435
