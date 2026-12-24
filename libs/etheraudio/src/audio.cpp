#include <ether/audio/audio.hpp>

#include <taglib/attachedpictureframe.h>
#include <taglib/audioproperties.h>
#include <taglib/fileref.h>
#include <taglib/flacfile.h>
#include <taglib/flacpicture.h>
#include <taglib/id3v2tag.h>
#include <taglib/mp4file.h>
#include <taglib/mp4tag.h>
#include <taglib/mpegfile.h>
#include <taglib/opusfile.h>
#include <taglib/tbytevectorstream.h>
#include <taglib/tpropertymap.h>
#include <taglib/tstringlist.h>
#include <taglib/vorbisfile.h>
#include <taglib/wavfile.h>
#include <taglib/xiphcomment.h>

namespace ether::audio {

namespace {

// Side-table rows clip like feeds do: a 10-minute screamer must not become a
// 10 MiB title.
std::string clip(std::string_view text, std::size_t limit) {
    return std::string{text.substr(0, limit)};
}

constexpr std::int64_t kMaxCoverBytes = 1024 * 1024;

// "7/12" (ID3) and "2024-03-01" (DATE) lead with the number we want.
int leading_int(const TagLib::String& text) {
    int out = 0;
    for (const char c : text.to8Bit(true)) {
        if (c < '0' || c > '9') {
            break;
        }
        out = out * 10 + (c - '0');
        if (out > 99999) {
            break;
        }
    }
    return out;
}

std::string sniff_mime(const TagLib::ByteVector& data) {
    if (data.size() >= 3 && static_cast<unsigned char>(data[0]) == 0xFF &&
        static_cast<unsigned char>(data[1]) == 0xD8) {
        return "image/jpeg";
    }
    if (data.size() >= 8 && static_cast<unsigned char>(data[0]) == 0x89 && data[1] == 'P') {
        return "image/png";
    }
    return "";
}

void store_cover(audio_meta_data& out, const TagLib::ByteVector& data, const std::string& mime) {
    if (data.isEmpty() || mime.empty() || !out.cover.empty()) {
        return;
    }
    if (static_cast<std::int64_t>(data.size()) > kMaxCoverBytes) {
        return;
    }
    out.cover.assign(reinterpret_cast<const std::byte*>(data.data()),
                     reinterpret_cast<const std::byte*>(data.data() + data.size()));
    out.cover_mime = mime;
}

// ID3v2 (mp3, wav): TPE2 is the album-artist frame; APIC carries covers.
void read_id3(TagLib::ID3v2::Tag* tags, audio_meta_data& out) {
    const auto band = tags->frameList("TPE2");
    if (!band.isEmpty()) {
        out.album_artist = clip(band.front()->toString().to8Bit(true), 300);
    }
    const TagLib::ID3v2::AttachedPictureFrame* chosen = nullptr;
    const TagLib::ID3v2::AttachedPictureFrame* fallback = nullptr;
    for (const auto frame : tags->frameList("APIC")) {
        const auto* picture = dynamic_cast<TagLib::ID3v2::AttachedPictureFrame*>(frame);
        if (picture == nullptr || picture->picture().isEmpty()) {
            continue;
        }
        if (fallback == nullptr) {
            fallback = picture;
        }
        if (picture->type() == TagLib::ID3v2::AttachedPictureFrame::FrontCover) {
            chosen = picture;
            break;
        }
    }
    if (chosen == nullptr) {
        chosen = fallback;
    }
    if (chosen != nullptr) {
        store_cover(out, chosen->picture(), chosen->mimeType().to8Bit(true));
    }
}

// FLAC PICTURE blocks and Opus/Vorbis METADATA_BLOCK_PICTURE share a shape.
void read_xiph(TagLib::Ogg::XiphComment* tags, audio_meta_data& out) {
    const TagLib::StringList album_artist = tags->fieldListMap()["ALBUMARTIST"];
    if (!album_artist.isEmpty()) {
        out.album_artist = clip(album_artist.front().to8Bit(true), 300);
    }
    const TagLib::FLAC::Picture* chosen = nullptr;
    const TagLib::FLAC::Picture* fallback = nullptr;
    for (const auto* picture : tags->pictureList()) {
        if (picture == nullptr || picture->data().isEmpty()) {
            continue;
        }
        if (fallback == nullptr) {
            fallback = picture;
        }
        if (picture->type() == TagLib::FLAC::Picture::FrontCover) {
            chosen = picture;
            break;
        }
    }
    if (chosen == nullptr) {
        chosen = fallback;
    }
    if (chosen != nullptr) {
        store_cover(out, chosen->data(), chosen->mimeType().to8Bit(true));
    }
}

} // namespace

std::optional<audio_meta_data> extract_meta(std::span<const std::byte> bytes) {
    if (bytes.empty()) {
        return std::nullopt;
    }
    // TagLib::File takes ownership of the stream and frees it with the ref.
    auto* stream = new TagLib::ByteVectorStream(TagLib::ByteVector(
        reinterpret_cast<const char*>(bytes.data()), static_cast<unsigned int>(bytes.size())));
    const TagLib::FileRef ref(stream);
    if (ref.isNull()) {
        return std::nullopt;
    }
    audio_meta_data out;
    if (const auto* props = ref.audioProperties()) {
        out.duration_ms = props->lengthInMilliseconds();
        out.bitrate_kbps = props->bitrate();
        out.sample_rate_hz = props->sampleRate();
        out.channels = props->channels();
    }
    // The side table keys its row on a real duration (see the upsert); a file
    // without one falls back to the browser's measurement instead.
    if (out.duration_ms <= 0) {
        return std::nullopt;
    }
    if (const auto* tags = ref.tag()) {
        // PropertyMap normalizes the per-format tag frames into one vocabulary
        // (TPE2 -> ALBUMARTIST, aART -> ALBUMARTIST, disk -> DISCNUMBER, ...).
        const TagLib::PropertyMap props = tags->properties();
        const auto first = [&props](const char* key, std::size_t limit) {
            return props.contains(key) && !props[key].isEmpty()
                       ? clip(props[key].front().to8Bit(true), limit)
                       : std::string{};
        };
        out.title = first("TITLE", 300);
        out.artist = first("ARTIST", 300);
        out.album = first("ALBUM", 300);
        out.album_artist = first("ALBUMARTIST", 300);
        out.genre = first("GENRE", 100);
        out.track_no = leading_int(props.contains("TRACKNUMBER") && !props["TRACKNUMBER"].isEmpty()
                                       ? props["TRACKNUMBER"].front()
                                       : TagLib::String{});
        out.disc_no = leading_int(props.contains("DISCNUMBER") && !props["DISCNUMBER"].isEmpty()
                                      ? props["DISCNUMBER"].front()
                                      : TagLib::String{});
        out.year =
            leading_int(props.contains("DATE") && !props["DATE"].isEmpty() ? props["DATE"].front()
                                                                           : TagLib::String{});
    }
    TagLib::File* file = ref.file();
    if (auto* mpeg = dynamic_cast<TagLib::MPEG::File*>(file)) {
        out.codec = "MP3";
        if (mpeg->ID3v2Tag() != nullptr) {
            read_id3(mpeg->ID3v2Tag(), out);
        }
    } else if (auto* mp4 = dynamic_cast<TagLib::MP4::File*>(file)) {
        out.codec = "MP4";
        auto* tags = dynamic_cast<TagLib::MP4::Tag*>(mp4->tag());
        if (tags != nullptr) {
            // covr entries carry no MIME: sniff the bytes like the web does.
            for (const auto& art : tags->item("covr").toCoverArtList()) {
                store_cover(out, art.data(), sniff_mime(art.data()));
            }
        }
    } else if (auto* flac = dynamic_cast<TagLib::FLAC::File*>(file)) {
        out.codec = "FLAC";
        read_xiph(flac->xiphComment(), out);
    } else if (auto* opus = dynamic_cast<TagLib::Ogg::Opus::File*>(file)) {
        out.codec = "Opus";
        read_xiph(opus->tag(), out);
    } else if (auto* vorbis = dynamic_cast<TagLib::Ogg::Vorbis::File*>(file)) {
        out.codec = "Vorbis";
        read_xiph(vorbis->tag(), out);
    } else if (auto* wav = dynamic_cast<TagLib::RIFF::WAV::File*>(file)) {
        out.codec = "WAV";
        if (wav->ID3v2Tag() != nullptr) {
            read_id3(wav->ID3v2Tag(), out);
        }
    }
    return out;
}

} // namespace ether::audio
