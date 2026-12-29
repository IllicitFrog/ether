#pragma once

// Opus voice codec: 48 kHz mono, 20 ms frames, VOIP tuning with in-band FEC
// (browser peers that negotiate useinbandfec decode it; the tray's own decode
// leans on PLC) — the codec every browser negotiates, so tray and web peers
// interop directly.

#include <opus/opus.h>

#include <cstdint>
#include <vector>

namespace ether_call {

constexpr int kSampleRate = 48000;
constexpr int kFrameMs = 20;
constexpr int kFrameSamples = kSampleRate / 1000 * kFrameMs; // 960 per frame

class OpusCodec {
  public:
    OpusCodec() {
        encoder_ = opus_encoder_create(kSampleRate, 1, OPUS_APPLICATION_VOIP, nullptr);
        opus_encoder_ctl(encoder_, OPUS_SET_BITRATE(48000));
        opus_encoder_ctl(encoder_, OPUS_SET_INBAND_FEC(1));
        opus_encoder_ctl(encoder_, OPUS_SET_PACKET_LOSS_PERC(10));
        decoder_ = opus_decoder_create(kSampleRate, 1, nullptr);
    }

    ~OpusCodec() {
        opus_encoder_destroy(encoder_);
        opus_decoder_destroy(decoder_);
    }

    OpusCodec(const OpusCodec&) = delete;
    OpusCodec& operator=(const OpusCodec&) = delete;

    // Encodes one 20 ms frame of int16 mono PCM; empty on encoder failure.
    std::vector<uint8_t> encode(const int16_t* pcm) {
        std::vector<uint8_t> out(1024); // ample for 48 kbps / 20 ms
        const int size = opus_encode(encoder_, pcm, kFrameSamples, out.data(),
                                     static_cast<opus_int32>(out.size()));
        if (size < 0) {
            return {};
        }
        out.resize(static_cast<std::size_t>(size));
        return out;
    }

    // Decodes one frame; null input invokes packet-loss concealment.
    std::vector<int16_t> decode(const uint8_t* data, std::size_t size) {
        std::vector<int16_t> pcm(kFrameSamples);
        const int n = opus_decode(decoder_, size > 0 ? data : nullptr,
                                  static_cast<opus_int32>(size), pcm.data(), kFrameSamples, 0);
        if (n < 0) {
            pcm.assign(kFrameSamples, 0);
        } else if (n < kFrameSamples) {
            pcm.resize(static_cast<std::size_t>(n)); // shorter frames are legal
        }
        return pcm;
    }

  private:
    OpusEncoder* encoder_{nullptr};
    OpusDecoder* decoder_{nullptr};
};

} // namespace ether_call
