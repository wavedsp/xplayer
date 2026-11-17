#include "FormatProbe.h"
#include <glib.h>
#include <gst/gst.h>
#include <fileref.h>
#include <algorithm>
#include <iostream>
#include <set>
#include <stdexcept>

namespace xplayer {
namespace {
// Each route is one way GStreamer's decodebin can play the file: a demuxer/parser for the container
// caps (skipped when null) and a decoder for the codec caps (skipped when null, e.g. PCM in AIFF).
// Caps strings may list alternatives separated by ';'.
struct Route {
    const char* container;
    const char* decoder;
};

struct Candidate {
    const char* extension;
    const char* typefind; // Caps a typefinder must recognise (or the typefinder lists the extension).
    std::vector<Route> routes;
};

// Raw ADTS .aac, .ac3 and .amr are not candidates: TagLib cannot open them, so tag reading, artwork,
// embedded lyrics and file editing would fail. .mka is not one either: tools store its title as the
// Matroska segment title, which TagLib cannot read or replace, so edits leave two titles in GStreamer.
// TagLib support is also re-checked at runtime below.
const std::vector<Candidate>& candidates()
{
    static const std::vector<Candidate> list{
        {".mp3", "audio/mpeg, mpegversion=(int)1",
         {{"audio/mpeg, mpegversion=(int)1", "audio/mpeg, mpegversion=(int)1, layer=(int)3"}}},
        {".wma", "video/x-ms-asf", {{"video/x-ms-asf", "audio/x-wma"}}},
        {".flac", "audio/x-flac", {{"audio/x-flac", "audio/x-flac"}}},
        {".ogg", "application/ogg", {{"application/ogg", "audio/x-vorbis"}}},
        {".oga", "application/ogg", {{"application/ogg", "audio/x-vorbis; audio/x-opus; audio/x-flac"}}},
        {".opus", "application/ogg", {{"application/ogg", "audio/x-opus"}}},
        {".m4a", "audio/x-m4a; video/quicktime", {{"audio/x-m4a; video/quicktime", "audio/mpeg, mpegversion=(int)4"}}},
        {".aiff", "audio/x-aiff", {{"audio/x-aiff", nullptr}}},
        {".aif", "audio/x-aiff", {{"audio/x-aiff", nullptr}}},
        {".ape", "application/x-ape", {{"application/x-ape", "audio/x-ffmpeg-parsed-ape; audio/x-ape"}}},
        {".wv", "audio/x-wavpack", {{"audio/x-wavpack", "audio/x-wavpack"}}},
        {".mpc", "audio/x-musepack",
         {{"audio/x-musepack", "audio/x-ffmpeg-parsed-musepack"}, {nullptr, "audio/x-musepack"}}},
    };
    return list;
}

std::string normalized(std::string value)
{
    if (!value.empty() && value[0] != '.') value.insert(0, ".");
    if (value.size() < 2) return {};
    for (std::size_t i = 1; i < value.size(); ++i) {
        if (!g_ascii_isalnum(value[i])) return {};
        value[i] = static_cast<char>(g_ascii_tolower(value[i]));
    }
    return value;
}

bool contains(const std::vector<std::string>& list, const std::string& value)
{
    return std::find(list.begin(), list.end(), value) != list.end();
}

bool accepts(GList* factories, const char* caps)
{
    if (!caps) return true;
    GstCaps* wanted = gst_caps_from_string(caps);
    if (!wanted) return false;
    GList* found = gst_element_factory_list_filter(factories, wanted, GST_PAD_SINK, FALSE);
    gst_caps_unref(wanted);
    const bool ok = found != nullptr;
    gst_plugin_feature_list_free(found);
    return ok;
}

bool typefinds(GList* finders, const Candidate& candidate)
{
    GstCaps* wanted = gst_caps_from_string(candidate.typefind);
    if (!wanted) return false;
    bool ok = false;
    for (GList* item = finders; item && !ok; item = item->next) {
        auto* finder = GST_TYPE_FIND_FACTORY(item->data);
        if (GstCaps* caps = gst_type_find_factory_get_caps(finder)) ok = gst_caps_can_intersect(caps, wanted);
        if (const gchar* const* extensions = gst_type_find_factory_get_extensions(finder)) {
            for (; !ok && *extensions; ++extensions) ok = candidate.extension + 1 == std::string(*extensions);
        }
    }
    gst_caps_unref(wanted);
    return ok;
}

std::vector<std::string>& gate()
{
    static std::vector<std::string> extensions = staticAudioExtensions();
    return extensions;
}
} // namespace

const std::vector<std::string>& baselineAudioExtensions()
{
    static const std::vector<std::string> list = normalizeExtensions({".raw", ".pcm", ".wav"});
    return list;
}

const std::vector<std::string>& staticAudioExtensions()
{
    static const std::vector<std::string> list =
        normalizeExtensions({".raw", ".pcm", ".wav", ".mp3", ".wma", ".flac", ".ogg", ".m4a"});
    return list;
}

const std::vector<std::string>& candidateAudioExtensions()
{
    static const std::vector<std::string> list = [] {
        std::vector<std::string> extensions;
        for (const auto& candidate : candidates()) extensions.push_back(candidate.extension);
        return normalizeExtensions(extensions);
    }();
    return list;
}

std::vector<std::string> normalizeExtensions(const std::vector<std::string>& extensions)
{
    std::set<std::string> unique;
    for (const auto& extension : extensions) {
        if (auto value = normalized(extension); !value.empty()) unique.insert(std::move(value));
    }
    return {unique.begin(), unique.end()};
}

std::vector<std::string> mergeExtensions(const std::vector<std::string>& first, const std::vector<std::string>& second)
{
    auto all = first;
    all.insert(all.end(), second.begin(), second.end());
    return normalizeExtensions(all);
}

bool needsFormatProbe(const FormatCapabilities& saved, const std::string& appVersion)
{
    if (saved.probeVersion != FormatProbeVersion || saved.appVersion != appVersion ||
        normalizeExtensions(saved.audioExtensions) != saved.audioExtensions) return true;
    for (const auto& extension : baselineAudioExtensions()) if (!contains(saved.audioExtensions, extension)) return true;
    for (const auto& extension : saved.audioExtensions) {
        if (!contains(baselineAudioExtensions(), extension) && !contains(candidateAudioExtensions(), extension)) return true;
    }
    return false;
}

std::vector<std::string> probeAudioExtensions()
{
    try {
        GError* error = nullptr;
        if (!gst_is_initialized() && !gst_init_check(nullptr, nullptr, &error)) {
            const std::string text = error ? error->message : "GStreamer initialization failed";
            g_clear_error(&error);
            throw std::runtime_error(text);
        }
        GList* containers = gst_element_factory_list_get_elements(
            GST_ELEMENT_FACTORY_TYPE_DEMUXER | GST_ELEMENT_FACTORY_TYPE_PARSER, GST_RANK_MARGINAL);
        GList* decoders = gst_element_factory_list_get_elements(GST_ELEMENT_FACTORY_TYPE_DECODER, GST_RANK_MARGINAL);
        GList* finders = gst_type_find_factory_get_list();
        std::vector<std::string> detected;
        try {
            const auto tagged = TagLib::FileRef::defaultFileExtensions();
            for (const auto& candidate : candidates()) {
                if (!tagged.contains(candidate.extension + 1) || !typefinds(finders, candidate)) continue;
                const bool playable = std::any_of(candidate.routes.begin(), candidate.routes.end(), [&](const Route& route) {
                    return accepts(containers, route.container) && accepts(decoders, route.decoder);
                });
                if (playable) detected.push_back(candidate.extension);
            }
        } catch (...) {
            gst_plugin_feature_list_free(containers);
            gst_plugin_feature_list_free(decoders);
            gst_plugin_feature_list_free(finders);
            throw;
        }
        gst_plugin_feature_list_free(containers);
        gst_plugin_feature_list_free(decoders);
        gst_plugin_feature_list_free(finders);
        return mergeExtensions(baselineAudioExtensions(), detected);
    } catch (const std::exception& failure) {
        std::cerr << "xplayer: format detection failed, using the default list: " << failure.what() << '\n';
    } catch (...) {
        std::cerr << "xplayer: format detection failed, using the default list\n";
    }
    return staticAudioExtensions();
}

void setAudioExtensions(const std::vector<std::string>& extensions)
{
    std::vector<std::string> allowed;
    for (const auto& extension : normalizeExtensions(extensions)) {
        if (contains(candidateAudioExtensions(), extension)) allowed.push_back(extension);
    }
    gate() = mergeExtensions(baselineAudioExtensions(), allowed);
}

const std::vector<std::string>& audioExtensions() { return gate(); }

bool isImportable(const std::filesystem::path& path)
{
    return contains(gate(), normalized(path.extension().string()));
}

} // namespace xplayer
