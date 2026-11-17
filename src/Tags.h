#pragma once
#include <filesystem>
#include <optional>
#include <string>

namespace xplayer {
// Fields to change; unset fields are left alone (WPlayer's MetadataEdit). Artwork holds JPEG/PNG bytes.
struct MetadataEdit {
    std::optional<std::string> fileName, title, artist, album, lyrics, artwork;
    bool replaceLyrics = false;
    bool replaceArtwork = false;
    bool hasTags() const { return title || artist || album || artwork; }
    bool empty() const { return !fileName && !hasTags() && !lyrics; }
};

struct EmbeddedTags {
    std::string title, artist, album, lyrics;
    bool hasPicture = false;
};

constexpr std::size_t MaximumArtworkBytes = 8 * 1024 * 1024;
constexpr int MaximumArtworkPixels = 4096;

// All functions throw std::runtime_error on unreadable or unsupported files.
EmbeddedTags readTags(const std::filesystem::path& path);
// Front cover, else the first embedded picture; empty when the file has none or is raw PCM.
std::string readArtwork(const std::filesystem::path& path);
// Embedded lyrics text (ID3 USLT, Vorbis LYRICS, MP4 ©lyr, ASF WM/Lyrics); empty when none.
std::string readEmbeddedLyrics(const std::filesystem::path& path);
struct ArtworkImage {
    int width = 0, height = 0, stride = 0;
    bool alpha = false;
    std::string pixels; // Unpremultiplied RGB(A) rows.
};
// Decodes embedded artwork for display as a centre-cropped square of at most side pixels. Any image format
// gdk-pixbuf reads is accepted, within the 8 MiB / 4096-pixel limits. Safe to call from a worker thread.
ArtworkImage decodeArtwork(const std::string& bytes, int side);
// Requires a single JPEG or PNG image up to 8 MiB and 4096 x 4096 pixels that decodes completely.
void validateArtwork(const std::string& bytes);
// Writes title/artist/album/artwork tags in place, then rereads the file to verify them.
void writeTags(const std::filesystem::path& path, const MetadataEdit& edit);
} // namespace xplayer
