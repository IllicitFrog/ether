#pragma once

// VP8 video over libvpx plus the YUV conversions the Qt pipeline needs:
// QImage RGBA feeds the encoder as I420, decoded I420 feeds the labels.
// Frames arrive as one VP8 frame (first partition + partitions concatenated).

#include <QImage>

#include <vpx/vp8.h>
#include <vpx/vp8cx.h>
#include <vpx/vp8dx.h>
#include <vpx/vpx_decoder.h>
#include <vpx/vpx_encoder.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace ether_call {

// Remote peers control frame bytes and decoded dimensions; these caps keep a
// malicious stream from allocating unbounded memory or a null QImage.
constexpr std::size_t kMaxFrameBytes = 2u * 1024 * 1024;
constexpr std::uint64_t kMaxPixels = 1920ull * 1080ull;

// RGBA (QImage::Format_RGBA8888 byte order: R,G,B,A in memory) → I420
// (BT.601 full-range, the libvpx default assumption).
inline std::vector<uint8_t> rgba_to_i420(const uint8_t* rgba, int width, int height) {
    const int y_size = width * height;
    const int c_width = (width + 1) / 2;
    const int c_height = (height + 1) / 2;
    std::vector<uint8_t> i420(static_cast<std::size_t>(y_size + 2 * c_width * c_height));
    uint8_t* y = i420.data();
    uint8_t* u = y + y_size;
    uint8_t* v = u + c_width * c_height;
    for (int row = 0; row < height; row += 1) {
        const uint8_t* line =
            rgba + static_cast<std::size_t>(row) * static_cast<std::size_t>(width) * 4;
        uint8_t* y_line = y + static_cast<std::size_t>(row) * static_cast<std::size_t>(width);
        for (int col = 0; col < width; col += 1) {
            const int r = line[col * 4];
            const int g = line[col * 4 + 1];
            const int b = line[col * 4 + 2];
            y_line[col] = static_cast<uint8_t>((77 * r + 150 * g + 29 * b + 128) >> 8);
            if (row % 2 == 0 && col % 2 == 0) {
                const std::size_t at =
                    static_cast<std::size_t>(row / 2) * static_cast<std::size_t>(c_width) +
                    static_cast<std::size_t>(col / 2);
                // Chroma centers at 128; the shifted sums clamp at the extremes.
                const int cb = ((-43 * r - 85 * g + 128 * b + 128) >> 8) + 128;
                const int cr = ((128 * r - 107 * g - 21 * b + 128) >> 8) + 128;
                u[at] = static_cast<uint8_t>(std::clamp(cb, 0, 255));
                v[at] = static_cast<uint8_t>(std::clamp(cr, 0, 255));
            }
        }
    }
    return i420;
}

// I420 → RGBA (strides per plane, as libvpx reports them).
inline QImage i420_to_qimage(const uint8_t* y, const uint8_t* u, const uint8_t* v, int y_stride,
                             int c_stride, int width, int height) {
    QImage image(width, height, QImage::Format_RGB32);
    for (int row = 0; row < height; row += 1) {
        auto* out = reinterpret_cast<uint32_t*>(image.scanLine(row));
        const uint8_t* y_line =
            y + static_cast<std::size_t>(row) * static_cast<std::size_t>(y_stride);
        const uint8_t* u_line =
            u + static_cast<std::size_t>(row / 2) * static_cast<std::size_t>(c_stride);
        const uint8_t* v_line =
            v + static_cast<std::size_t>(row / 2) * static_cast<std::size_t>(c_stride);
        for (int col = 0; col < width; col += 1) {
            const int luma = y_line[col];
            const int cb = u_line[col / 2] - 128;
            const int cr = v_line[col / 2] - 128;
            int r = luma + (91881 * cr >> 16);
            int g = luma - ((22554 * cb + 46802 * cr) >> 16);
            int b = luma + (116130 * cb >> 16);
            out[col] = 0xff000000u | static_cast<uint32_t>(std::clamp(r, 0, 255) << 16) |
                       static_cast<uint32_t>(std::clamp(g, 0, 255) << 8) |
                       static_cast<uint32_t>(std::clamp(b, 0, 255));
        }
    }
    return image;
}

class Vp8Encoder {
  public:
    Vp8Encoder(int width, int height, int bitrate_kbps) : width_(width), height_(height) {
        vpx_codec_enc_config_default(vpx_codec_vp8_cx(), &config_, 0);
        config_.g_w = static_cast<unsigned int>(width);
        config_.g_h = static_cast<unsigned int>(height);
        config_.rc_target_bitrate = static_cast<unsigned int>(bitrate_kbps);
        config_.g_timebase = {1, 30};
        config_.g_error_resilient = 1;
        config_.kf_max_dist = 60; // a keyframe every ~2s: loss recovery without PLI
        initialized_ = vpx_codec_enc_init(&ctx_, vpx_codec_vp8_cx(), &config_, 0) == VPX_CODEC_OK;
        if (initialized_) {
            int cpu_used = 12; // realtime preset: trade size for speed
            vpx_codec_control(&ctx_, VP8E_SET_CPUUSED, cpu_used);
            vpx_codec_control(&ctx_, VP8E_SET_NOISE_SENSITIVITY, 0);
        }
    }

    ~Vp8Encoder() {
        if (initialized_) {
            vpx_codec_destroy(&ctx_);
        }
    }

    Vp8Encoder(const Vp8Encoder&) = delete;
    Vp8Encoder& operator=(const Vp8Encoder&) = delete;

    [[nodiscard]] bool ok() const { return initialized_; }

    // Encodes one I420 frame; returns the concatenated VP8 frame. force_key
    // starts a fresh keyframe (used when a peer joins mid-stream).
    std::vector<uint8_t> encode(const std::vector<uint8_t>& i420, bool force_key) {
        if (!initialized_ || i420.size() < static_cast<std::size_t>(width_ * height_ * 3 / 2)) {
            return {};
        }
        vpx_image_t image;
        vpx_img_wrap(&image, VPX_IMG_FMT_I420, static_cast<unsigned int>(width_),
                     static_cast<unsigned int>(height_), 1, const_cast<uint8_t*>(i420.data()));
        const vpx_codec_err_t status = vpx_codec_encode(
            &ctx_, &image, timestamp_, 1, force_key ? VPX_EFLAG_FORCE_KF : 0, VPX_DL_REALTIME);
        timestamp_ += 1;
        if (status != VPX_CODEC_OK) {
            return {};
        }
        std::vector<uint8_t> frame;
        vpx_codec_iter_t iter = nullptr;
        const void* chunk = nullptr;
        while ((chunk = vpx_codec_get_cx_data(&ctx_, &iter)) != nullptr) {
            const auto* packet = static_cast<const vpx_codec_cx_pkt_t*>(chunk);
            if (packet->kind == VPX_CODEC_CX_FRAME_PKT) {
                const auto* bytes = static_cast<const uint8_t*>(packet->data.frame.buf);
                frame.insert(frame.end(), bytes, bytes + packet->data.frame.sz);
            }
        }
        return frame;
    }

  private:
    int width_;
    int height_;
    bool initialized_{false};
    vpx_codec_ctx_t ctx_{};
    vpx_codec_enc_cfg_t config_{};
    int64_t timestamp_{0};
};

class Vp8Decoder {
  public:
    Vp8Decoder() {
        initialized_ = vpx_codec_dec_init(&ctx_, vpx_codec_vp8_dx(), nullptr, 0) == VPX_CODEC_OK;
    }

    ~Vp8Decoder() {
        if (initialized_) {
            vpx_codec_destroy(&ctx_);
        }
    }

    Vp8Decoder(const Vp8Decoder&) = delete;
    Vp8Decoder& operator=(const Vp8Decoder&) = delete;

    // Decodes one VP8 frame into an RGB32 QImage; null on failure. Frame size
    // and decoded dimensions are peer-chosen: refuse absurd inputs before
    // libvpx, and cap the output allocation it could force.
    QImage decode(const uint8_t* data, std::size_t size) {
        if (!initialized_ || size == 0 || size > kMaxFrameBytes) {
            return {};
        }
        if (vpx_codec_decode(&ctx_, data, static_cast<unsigned int>(size), nullptr, 0) !=
            VPX_CODEC_OK) {
            return {};
        }
        vpx_codec_iter_t iter = nullptr;
        vpx_image_t* image = vpx_codec_get_frame(&ctx_, &iter);
        if (image == nullptr || image->fmt != VPX_IMG_FMT_I420 || image->d_w == 0 ||
            image->d_h == 0 || static_cast<std::uint64_t>(image->d_w) * image->d_h > kMaxPixels) {
            return {};
        }
        const QImage out = i420_to_qimage(
            image->planes[0], image->planes[1], image->planes[2], image->stride[0],
            image->stride[1], static_cast<int>(image->d_w), static_cast<int>(image->d_h));
        return out.isNull() ? QImage{} : out;
    }

  private:
    bool initialized_{false};
    vpx_codec_ctx_t ctx_{};
};

} // namespace ether_call
