#include "Tags.h"
#include "Library.h"
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <fileref.h>
#include <infotag.h>
#include <tfile.h>
#include <tpropertymap.h>
#include <tag.h>
#include <tvariant.h>
#include <algorithm>
#include <cstdint>
#include <fstream>
#include <stdexcept>

namespace xplayer {
namespace {
TagLib::String text(const std::string& value) { return TagLib::String(value, TagLib::String::UTF8); }
std::string utf8(const TagLib::String& value) { return value.to8Bit(true); }

// TagLib parses and renders RIFF INFO chunks as Latin-1, which loses non-ASCII WAV titles. Write UTF-8 and
// read it back when valid; older Latin-1 chunks still read as before.
class InfoText : public TagLib::RIFF::Info::StringHandler {
public:
    TagLib::String parse(const TagLib::ByteVector& data) const override
    {
        auto end = data.find('\0');
        const auto bytes = end < 0 ? data : data.mid(0, static_cast<unsigned>(end));
        if (g_utf8_validate(bytes.data(), static_cast<gssize>(bytes.size()), nullptr)) {
            return TagLib::String(bytes, TagLib::String::UTF8);
        }
        return TagLib::String(bytes, TagLib::String::Latin1);
    }
    TagLib::ByteVector render(const TagLib::String& value) const override { return value.data(TagLib::String::UTF8); }
};

void useInfoText()
{
    static InfoText handler;
    static const bool installed = (TagLib::RIFF::Info::Tag::setStringHandler(&handler), true);
    (void)installed;
}

TagLib::FileRef open(const std::filesystem::path& path)
{
    useInfoText();
    if (!std::filesystem::is_regular_file(path)) throw std::runtime_error("File not found: " + path.string());
    TagLib::FileRef file(path.c_str(), false);
    if (file.isNull() || !file.tag()) throw std::runtime_error("Tags are not supported for this file: " + path.filename().string());
    return file;
}

TagLib::List<TagLib::VariantMap> pictures(const TagLib::FileRef& file) { return file.file()->complexProperties("PICTURE"); }

std::string pictureData(const TagLib::VariantMap& picture)
{
    const auto found = picture.find("data");
    if (found == picture.end()) return {};
    const auto bytes = found->second.toByteVector();
    return std::string(bytes.data(), bytes.size());
}

bool frontCover(const TagLib::VariantMap& picture)
{
    const auto found = picture.find("pictureType");
    return found != picture.end() && found->second.toString() == "Front Cover";
}

bool startsWith(const std::string& bytes, std::initializer_list<unsigned char> prefix)
{
    if (bytes.size() < prefix.size()) return false;
    std::size_t i = 0;
    for (const auto byte : prefix) if (static_cast<unsigned char>(bytes[i++]) != byte) return false;
    return true;
}

bool isPng(const std::string& bytes) { return startsWith(bytes, {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A}); }
bool isJpeg(const std::string& bytes) { return startsWith(bytes, {0xFF, 0xD8, 0xFF}); }

// TagLib (and GStreamer's aiffparse) read only the ID3 chunk of AIFF files, but many tools (FFmpeg, SoX)
// store the title and artist in the AIFF NAME and AUTH text chunks. Used as a fallback when ID3 has none.
void readAiffText(const std::filesystem::path& path, EmbeddedTags& tags)
{
    auto ext = path.extension().string();
    for (auto& c : ext) c = static_cast<char>(g_ascii_tolower(c));
    if (ext != ".aif" && ext != ".aiff") return;
    std::ifstream file(path, std::ios::binary);
    char header[12];
    if (!file.read(header, 12) || std::string(header, 4) != "FORM" ||
        (std::string(header + 8, 4) != "AIFF" && std::string(header + 8, 4) != "AIFC")) return;
    char chunk[8];
    while (file.read(chunk, 8)) {
        const std::uint32_t size = static_cast<std::uint32_t>(static_cast<unsigned char>(chunk[4])) << 24 |
                                   static_cast<std::uint32_t>(static_cast<unsigned char>(chunk[5])) << 16 |
                                   static_cast<std::uint32_t>(static_cast<unsigned char>(chunk[6])) << 8 |
                                   static_cast<unsigned char>(chunk[7]);
        const std::string id(chunk, 4);
        auto* target = id == "NAME" ? &tags.title : id == "AUTH" ? &tags.artist : nullptr;
        if (target && target->empty() && size <= 64 * 1024) {
            std::string value(size, '\0');
            if (!file.read(value.data(), size)) return;
            value.erase(std::find(value.begin(), value.end(), '\0'), value.end());
            *target = g_utf8_validate(value.data(), static_cast<gssize>(value.size()), nullptr) ? value :
                      utf8(TagLib::String(value, TagLib::String::Latin1));
            if (size % 2) file.seekg(1, std::ios::cur);
        } else {
            file.seekg(static_cast<std::streamoff>(size) + size % 2, std::ios::cur);
        }
    }
}
} // namespace

EmbeddedTags readTags(const std::filesystem::path& path)
{
    EmbeddedTags tags;
    if (isRaw(path)) return tags;
    const auto file = open(path);
    tags.title = utf8(file.tag()->title());
    tags.artist = utf8(file.tag()->artist());
    tags.album = utf8(file.tag()->album());
    tags.lyrics = utf8(file.file()->properties()["LYRICS"].toString("\n"));
    tags.hasPicture = !pictures(file).isEmpty();
    readAiffText(path, tags);
    return tags;
}

std::string readArtwork(const std::filesystem::path& path)
{
    if (isRaw(path)) return {};
    const auto file = open(path);
    const auto list = pictures(file);
    std::string bytes;
    for (const auto& picture : list) if (frontCover(picture)) { bytes = pictureData(picture); break; }
    if (bytes.empty() && !list.isEmpty()) bytes = pictureData(list.front());
    if (bytes.size() > MaximumArtworkBytes) throw std::runtime_error("Embedded artwork exceeds the 8 MiB limit.");
    return bytes;
}

std::string readEmbeddedLyrics(const std::filesystem::path& path)
{
    if (isRaw(path)) return {};
    return readTags(path).lyrics;
}

void validateArtwork(const std::string& bytes)
{
    if (bytes.empty() || bytes.size() > MaximumArtworkBytes) throw std::runtime_error("Artwork exceeds the 8 MiB limit or is empty.");
    const char* invalid = "Artwork must be a single JPEG or PNG image, at most 4096 by 4096 pixels.";
    if (!isPng(bytes) && !isJpeg(bytes)) throw std::runtime_error(invalid);
    struct Size { int width = 0, height = 0; } size;
    GdkPixbufLoader* loader = gdk_pixbuf_loader_new();
    g_signal_connect(loader, "size-prepared", G_CALLBACK(+[](GdkPixbufLoader* self, int width, int height, gpointer data) {
        auto* found = static_cast<Size*>(data);
        found->width = width;
        found->height = height;
        // Do not allocate oversized images; they are rejected below.
        if (width > MaximumArtworkPixels || height > MaximumArtworkPixels) gdk_pixbuf_loader_set_size(self, 1, 1);
    }), &size);
    GError* error = nullptr;
    bool ok = gdk_pixbuf_loader_write(loader, reinterpret_cast<const guchar*>(bytes.data()), bytes.size(), &error);
    if (error) { g_error_free(error); error = nullptr; }
    ok = gdk_pixbuf_loader_close(loader, &error) && ok;
    if (error) g_error_free(error);
    std::string format;
    if (GdkPixbufFormat* found = gdk_pixbuf_loader_get_format(loader)) {
        gchar* name = gdk_pixbuf_format_get_name(found);
        format = name ? name : "";
        g_free(name);
    }
    ok = ok && gdk_pixbuf_loader_get_pixbuf(loader) && (format == "png" || format == "jpeg") &&
         size.width > 0 && size.height > 0 && size.width <= MaximumArtworkPixels && size.height <= MaximumArtworkPixels;
    g_object_unref(loader);
    if (!ok) throw std::runtime_error(invalid);
}

ArtworkImage decodeArtwork(const std::string& bytes, int side)
{
    if (bytes.size() > MaximumArtworkBytes) throw std::runtime_error("Embedded artwork exceeds the 8 MiB limit.");
    struct Request { int side; bool oversized = false; } request{std::max(1, side)};
    GdkPixbufLoader* loader = gdk_pixbuf_loader_new();
    g_signal_connect(loader, "size-prepared", G_CALLBACK(+[](GdkPixbufLoader* self, int width, int height, gpointer data) {
        auto* found = static_cast<Request*>(data);
        if (width > MaximumArtworkPixels || height > MaximumArtworkPixels) {
            found->oversized = true;
            gdk_pixbuf_loader_set_size(self, 1, 1);
        } else if (std::min(width, height) > found->side) {
            const double scale = static_cast<double>(found->side) / std::min(width, height);
            gdk_pixbuf_loader_set_size(self, std::max(1, static_cast<int>(width * scale + .5)), std::max(1, static_cast<int>(height * scale + .5)));
        }
    }), &request);
    GError* error = nullptr;
    bool ok = gdk_pixbuf_loader_write(loader, reinterpret_cast<const guchar*>(bytes.data()), bytes.size(), &error);
    std::string message = error ? error->message : "";
    g_clear_error(&error);
    ok = gdk_pixbuf_loader_close(loader, &error) && ok;
    if (error && message.empty()) message = error->message;
    g_clear_error(&error);
    ArtworkImage image;
    GdkPixbuf* pixbuf = ok ? gdk_pixbuf_loader_get_pixbuf(loader) : nullptr;
    const int channels = pixbuf ? gdk_pixbuf_get_n_channels(pixbuf) : 0;
    if (pixbuf && !request.oversized && gdk_pixbuf_get_bits_per_sample(pixbuf) == 8 &&
        channels == (gdk_pixbuf_get_has_alpha(pixbuf) ? 4 : 3)) {
        // Centre-crop to a square, like WPlayer's UniformToFill cover.
        const int width = gdk_pixbuf_get_width(pixbuf), height = gdk_pixbuf_get_height(pixbuf);
        const int edge = std::min(width, height), left = (width - edge) / 2, top = (height - edge) / 2;
        const int stride = gdk_pixbuf_get_rowstride(pixbuf);
        const auto* pixels = gdk_pixbuf_read_pixels(pixbuf);
        image.width = image.height = edge;
        image.alpha = channels == 4;
        image.stride = edge * channels;
        image.pixels.reserve(static_cast<std::size_t>(image.stride) * edge);
        for (int y = 0; y < edge; ++y)
            image.pixels.append(reinterpret_cast<const char*>(pixels + static_cast<std::size_t>(top + y) * stride + left * channels), image.stride);
    }
    g_object_unref(loader);
    if (request.oversized) throw std::runtime_error("Embedded artwork exceeds the 4096-pixel dimension limit.");
    if (image.pixels.empty()) throw std::runtime_error(message.empty() ? "The embedded image could not be decoded." : message);
    return image;
}

void writeTags(const std::filesystem::path& path, const MetadataEdit& edit)
{
    if (!edit.hasTags()) return;
    if (isRaw(path)) throw std::runtime_error("RAW/PCM files have no embedded Title, Artist or Album tags. Only their file name can be edited.");
    {
        auto file = open(path);
        if (file.file()->readOnly()) throw std::runtime_error("The file is read-only: " + path.string());
        auto* tag = file.tag();
        if (edit.title) tag->setTitle(text(*edit.title));
        if (edit.artist) tag->setArtist(text(*edit.artist));
        if (edit.album) tag->setAlbum(text(*edit.album));
        if (edit.artwork) {
            validateArtwork(*edit.artwork);
            const auto existing = pictures(file);
            if (!edit.replaceArtwork && !existing.isEmpty()) {
                throw std::runtime_error("Artwork already exists. Select explicit replacement to overwrite it.");
            }
            TagLib::VariantMap cover;
            cover["data"] = TagLib::ByteVector(edit.artwork->data(), static_cast<unsigned>(edit.artwork->size()));
            cover["mimeType"] = TagLib::String(isPng(*edit.artwork) ? "image/png" : "image/jpeg");
            cover["description"] = TagLib::String();
            cover["pictureType"] = TagLib::String("Front Cover");
            TagLib::List<TagLib::VariantMap> updated;
            updated.append(cover);
            for (const auto& picture : existing) if (!frontCover(picture)) updated.append(picture);
            if (!file.file()->setComplexProperties("PICTURE", updated)) {
                throw std::runtime_error("This file format cannot store artwork: " + path.filename().string());
            }
        }
        if (!file.save()) throw std::runtime_error("The tags could not be saved: " + path.string());
    }
    const auto check = open(path);
    bool verified = (!edit.title || utf8(check.tag()->title()) == *edit.title) &&
                    (!edit.artist || utf8(check.tag()->artist()) == *edit.artist) &&
                    (!edit.album || utf8(check.tag()->album()) == *edit.album);
    if (verified && edit.artwork) {
        verified = false;
        for (const auto& picture : pictures(check)) if (pictureData(picture) == *edit.artwork) { verified = true; break; }
    }
    if (!verified) throw std::runtime_error("The requested tags could not be verified: " + path.string());
}
} // namespace xplayer
