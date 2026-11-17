#include "Probe.h"
#include "Tags.h"
#include <gst/gst.h>
#include <gst/pbutils/pbutils.h>

namespace xplayer {
namespace {
void readTag(const GstTagList* tags, const char* name, std::string& target)
{
    gchar* text = nullptr;
    if (tags && gst_tag_list_get_string(tags, name, &text) && text && *text) target = text;
    g_free(text);
}
} // namespace

bool probeTrack(Track& track, const RawFormat& raw, double timeoutSeconds)
{
    refreshLocalMetadata(track, raw);
    if (!track.issue.empty()) return false;
    if (isRaw(track.path)) return true;
    if (!gst_is_initialized()) gst_init(nullptr, nullptr);
    GError* error = nullptr;
    GstDiscoverer* discoverer = gst_discoverer_new(static_cast<GstClockTime>(timeoutSeconds * GST_SECOND), &error);
    if (!discoverer) {
        track.issue = std::string("Metadata could not be read: ") + (error ? error->message : "GStreamer discoverer unavailable");
        if (error) g_error_free(error);
        return false;
    }
    gchar* uri = gst_filename_to_uri(track.path.c_str(), nullptr);
    GstDiscovererInfo* info = uri ? gst_discoverer_discover_uri(discoverer, uri, &error) : nullptr;
    g_free(uri);
    bool ok = info && gst_discoverer_info_get_result(info) == GST_DISCOVERER_OK;
    if (ok) {
        const auto duration = gst_discoverer_info_get_duration(info);
        if (GST_CLOCK_TIME_IS_VALID(duration)) track.duration = static_cast<double>(duration) / GST_SECOND;
        const GstTagList* tags = gst_discoverer_info_get_tags(info);
        readTag(tags, GST_TAG_TITLE, track.title);
        readTag(tags, GST_TAG_ARTIST, track.artist);
        readTag(tags, GST_TAG_ALBUM, track.album);
        // GStreamer reads only ID3 in AIFF; readTags also falls back to the AIFF NAME/AUTH chunks.
        const auto ext = formatText(track.path);
        if ((ext == "AIFF" || ext == "AIF") && (track.title.empty() || track.artist.empty())) {
            try {
                const auto embedded = readTags(track.path);
                if (track.title.empty()) track.title = embedded.title;
                if (track.artist.empty()) track.artist = embedded.artist;
            } catch (const std::exception&) {
            }
        }
        GList* streams = gst_discoverer_info_get_audio_streams(info);
        if (streams) {
            auto* audio = GST_DISCOVERER_AUDIO_INFO(streams->data);
            track.sampleRate = static_cast<int>(gst_discoverer_audio_info_get_sample_rate(audio));
            track.channels = static_cast<int>(gst_discoverer_audio_info_get_channels(audio));
            track.bits = static_cast<int>(gst_discoverer_audio_info_get_depth(audio));
        } else ok = false;
        gst_discoverer_stream_info_list_free(streams);
    }
    if (!ok) track.issue = "The file could not be decoded" + std::string(error ? ": " + std::string(error->message) : ".");
    if (error) g_error_free(error);
    if (info) gst_discoverer_info_unref(info);
    g_object_unref(discoverer);
    return ok;
}
} // namespace xplayer
