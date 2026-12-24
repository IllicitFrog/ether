// Minimal audio tag reader over TagLib 2: what the audio library needs,
// pulled from in-memory file content at commit time (see index_audio_meta).
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace ether::audio {

struct audio_meta_data {
    std::string title;
    std::string artist;
    std::string album;
    std::string album_artist;
    std::string genre;
    std::string codec;
    int track_no{0};
    int disc_no{0};
    int year{0};
    std::int64_t duration_ms{0};
    int bitrate_kbps{0};
    int sample_rate_hz{0};
    int channels{0};
    // Embedded front cover (first picture when none is typed as one).
    std::vector<std::byte> cover;
    std::string cover_mime;
};

// Parses the buffer as a supported audio file; nullopt when the content does
// not look like one, or carries no usable duration.
std::optional<audio_meta_data> extract_meta(std::span<const std::byte> bytes);

} // namespace ether::audio
