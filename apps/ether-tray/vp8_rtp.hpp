#pragma once

// Minimal RFC 7741 VP8 RTP transport, both directions on one track:
// outgoing fragments a VP8 frame into descriptor-prefixed payloads (the base
// packetizer handles sequence numbers and the per-frame timestamp); incoming
// reassembles frames by the RTP marker bit after stripping the full payload
// descriptor, then swaps them into messages — the track delivers whatever is
// left there to onMessage. RTCP feedback is dropped — the encoder's short
// keyframe interval covers loss on a LAN call.

#include <rtc/mediahandler.hpp>
#include <rtc/rtp.hpp>
#include <rtc/rtppacketizer.hpp>

#include <cstddef>
#include <cstdint>

namespace ether_call {

// Matches the decoder's kMaxFrameBytes (video_codec.hpp): anything larger is
// corruption or abuse, and a markerless stream must not grow memory forever.
constexpr std::size_t kMaxReassemblyBytes = 2u * 1024 * 1024;

class Vp8RtpHandler final : public rtc::RtpPacketizer {
  public:
    explicit Vp8RtpHandler(std::shared_ptr<rtc::RtpPacketizationConfig> config)
        : rtc::RtpPacketizer(std::move(config)) {}

  protected:
    std::vector<rtc::binary> fragment(rtc::binary data) override {
        std::vector<rtc::binary> out;
        if (data.empty()) {
            return out;
        }
        constexpr std::size_t kChunk = 1000; // well under a LAN MTU with headers
        for (std::size_t offset = 0; offset < data.size(); offset += kChunk) {
            const std::size_t size = std::min(kChunk, data.size() - offset);
            rtc::binary piece;
            piece.reserve(size + 1);
            // Payload descriptor: X=0 R=0 N=0 S=first PID=0.
            piece.push_back(std::byte{offset == 0 ? uint8_t{0x10} : uint8_t{0x00}});
            piece.insert(piece.end(), data.begin() + static_cast<long>(offset),
                         data.begin() + static_cast<long>(offset + size));
            out.push_back(std::move(piece));
        }
        return out;
    }

  public:
    void incoming(rtc::message_vector& messages,
                  [[maybe_unused]] const rtc::message_callback& send) override {
        rtc::message_vector out;
        for (auto& message : messages) {
            const auto& packet = *message;
            if (rtc::IsRtcp(packet) || packet.size() < 12) {
                continue;
            }
            const auto* b = packet.data();
            const std::size_t csrc = std::to_integer<std::size_t>(b[0]) & 0x0f;
            std::size_t header = 12 + csrc * 4;
            if ((std::to_integer<std::size_t>(b[0]) & 0x10) != 0 && packet.size() >= header + 4) {
                const std::size_t words = (std::to_integer<std::size_t>(b[header + 2]) << 8) |
                                          std::to_integer<std::size_t>(b[header + 3]);
                header += 4 + words * 4;
            }
            if (packet.size() <= header) {
                continue;
            }
            // VP8 payload descriptor (RFC 7741 §4.2): X R N S PID. With X set,
            // the extension byte is a bitmap naming the optional fields that
            // follow: PictureID (1-2 bytes), TL0PICIDX (1), TID/KEYIDX (1).
            // Browsers set I and L, so every flagged field must be skipped —
            // one stray byte and each frame decodes to noise.
            std::size_t pos = header;
            const int descriptor = std::to_integer<int>(b[pos]);
            std::size_t payload = pos + 1;
            if ((descriptor & 0x80) != 0) { // X
                if (payload >= packet.size()) {
                    continue;
                }
                const int extensions = std::to_integer<int>(b[payload]);
                payload += 1;
                if ((extensions & 0x80) != 0) { // I: PictureID
                    if (payload >= packet.size()) {
                        continue;
                    }
                    payload += (std::to_integer<int>(b[payload]) & 0x80) != 0 ? std::size_t{2}
                                                                              : std::size_t{1};
                }
                if ((extensions & 0x40) != 0) { // L: TL0PICIDX
                    payload += 1;
                }
                if ((extensions & 0x30) != 0) { // T/K: TID/KEYIDX
                    payload += 1;
                }
            }
            if (payload >= packet.size()) {
                continue;
            }
            // RTP padding rides at the payload's tail when P is set: the last
            // byte counts the pad bytes, themselves included.
            std::size_t end = packet.size();
            if ((std::to_integer<int>(b[0]) & 0x20) != 0) {
                const std::size_t pad = std::to_integer<std::size_t>(packet.back());
                if (pad == 0 || pad > end - header) {
                    continue;
                }
                end -= pad;
            }
            if (end <= payload) {
                continue;
            }
            // S bit or a new RTP timestamp starts a frame; a markerless flood
            // of a stale timestamp would otherwise reassemble forever.
            const auto timestamp = (std::to_integer<std::uint32_t>(b[4]) << 24) |
                                   (std::to_integer<std::uint32_t>(b[5]) << 16) |
                                   (std::to_integer<std::uint32_t>(b[6]) << 8) |
                                   std::to_integer<std::uint32_t>(b[7]);
            if ((descriptor & 0x10) != 0 || timestamp != reassembly_ts_) {
                reassembly_.clear();
            }
            reassembly_ts_ = timestamp;
            // Peer-chosen packet count is unbounded: cap the frame rather
            // than let a markerless stream grow memory without limit.
            if (reassembly_.size() + (end - payload) > kMaxReassemblyBytes) {
                reassembly_.clear();
                continue;
            }
            reassembly_.insert(reassembly_.end(), packet.begin() + static_cast<long>(payload),
                               packet.begin() + static_cast<long>(end));
            const bool marker = (std::to_integer<std::size_t>(b[1]) & 0x80) != 0;
            if (marker && !reassembly_.empty()) {
                out.push_back(rtc::make_message(reassembly_.begin(), reassembly_.end()));
                reassembly_.clear();
            }
        }
        messages = std::move(out);
    }

  private:
    rtc::binary reassembly_;
    std::uint32_t reassembly_ts_{0};
};

} // namespace ether_call
