#include "Player.h"
#include <gst/audio/audio.h>
#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <utility>

namespace xplayer {
namespace {
GstElement* make(const char* factory)
{
    auto* element = gst_element_factory_make(factory, nullptr);
    if (!element) throw std::runtime_error(std::string("Missing GStreamer plugin: ") + factory);
    return element;
}
}

Player::Player(std::string sinkFactory) : sinkFactory_(std::move(sinkFactory))
{
    GError* error = nullptr;
    if (!gst_init_check(nullptr, nullptr, &error)) {
        const std::string text = error ? error->message : "GStreamer initialization failed.";
        g_clear_error(&error);
        throw std::runtime_error(text);
    }
}

Player::~Player() { close(); }

void Player::close()
{
    if (pipeline_) {
        gst_element_set_state(pipeline_, GST_STATE_NULL);
        gst_object_unref(pipeline_);
    }
    if (bus_) gst_object_unref(bus_);
    pipeline_ = volume_ = nullptr;
    bus_ = nullptr;
    state_ = State::Closed;
    rawDuration_ = 0;
    error_.clear();
    title_.clear();
    artist_.clear();
    album_.clear();
    stopped_ = false;
}

void Player::open(const std::string& path, const RawFormat& raw, bool startPlaying)
{
    close();
    raw.validate();
    const auto absolute = std::filesystem::absolute(path);
    if (!std::filesystem::is_regular_file(absolute)) throw std::runtime_error("Audio file is missing: " + absolute.string());
    try {
        if (isRaw(absolute)) {
            const auto frameBytes = raw.channels * (raw.bits / 8);
            const auto size = std::filesystem::file_size(absolute);
            if (size == 0 || size % frameBytes != 0) throw std::runtime_error("Raw file is empty or contains an incomplete PCM frame.");
            rawDuration_ = static_cast<double>(size / frameBytes) / raw.rate;
            pipeline_ = gst_pipeline_new(nullptr);
            auto add = [&](const char* name) {
                auto* element = make(name);
                gst_bin_add(GST_BIN(pipeline_), element);
                return element;
            };
            auto* source = add("filesrc");
            auto* parse = add("rawaudioparse");
            auto* convert = add("audioconvert");
            auto* resample = add("audioresample");
            volume_ = add("volume");
            auto* sink = add(sinkFactory_.c_str());
            if (sinkFactory_ == "fakesink") g_object_set(sink, "sync", TRUE, nullptr);
            const auto format = raw.bits == 8 ? GST_AUDIO_FORMAT_U8 : raw.bits == 16 ? GST_AUDIO_FORMAT_S16LE :
                                raw.bits == 24 ? GST_AUDIO_FORMAT_S24LE : GST_AUDIO_FORMAT_S32LE;
            g_object_set(source, "location", absolute.c_str(), nullptr);
            g_object_set(parse, "format", 0, "pcm-format", format, "sample-rate", raw.rate,
                         "num-channels", raw.channels, "interleaved", TRUE, nullptr);
            if (!gst_element_link_many(source, parse, convert, resample, volume_, sink, nullptr)) {
                throw std::runtime_error("Cannot link the raw audio pipeline.");
            }
        } else {
            pipeline_ = make("playbin");
            gchar* uri = gst_filename_to_uri(absolute.c_str(), nullptr);
            if (!uri) throw std::runtime_error("Cannot create audio file URI.");
            g_object_set(pipeline_, "uri", uri, nullptr);
            g_free(uri);
            auto* sink = make(sinkFactory_.c_str());
            if (sinkFactory_ == "fakesink") g_object_set(sink, "sync", TRUE, nullptr);
            g_object_set(pipeline_, "audio-sink", sink, "flags", 2, nullptr);
            volume_ = pipeline_;
        }
        g_object_set(volume_, "volume", volumeValue_, nullptr);
        bus_ = gst_element_get_bus(pipeline_);
        state_ = State::Opening;
        wantPlay_ = startPlaying;
        setState(startPlaying ? GST_STATE_PLAYING : GST_STATE_PAUSED);
    } catch (...) {
        close();
        throw;
    }
}

void Player::setState(GstState state)
{
    if (!pipeline_) throw std::runtime_error("No audio file is open.");
    if (gst_element_set_state(pipeline_, state) == GST_STATE_CHANGE_FAILURE) {
        poll();
        throw std::runtime_error(error_.empty() ? "Audio state change failed." : error_);
    }
}

void Player::play()
{
    if (state_ == State::Ended) seek(0);
    wantPlay_ = true;
    stopped_ = false;
    setState(GST_STATE_PLAYING);
}

void Player::pause()
{
    wantPlay_ = false;
    setState(GST_STATE_PAUSED);
}

void Player::stop()
{
    if (!pipeline_) return;
    wantPlay_ = false;
    stopped_ = true;
    setState(GST_STATE_PAUSED);
    seek(0);
    state_ = State::Stopped;
}

void Player::seek(double seconds)
{
    if (!pipeline_ || !std::isfinite(seconds)) throw std::runtime_error("Cannot seek without an open file and a finite position.");
    const auto length = duration();
    const auto target = std::max(0.0, length > 0 ? std::min(seconds, std::max(0.0, length - 0.001)) : seconds);
    if (!gst_element_seek_simple(pipeline_, GST_FORMAT_TIME,
        static_cast<GstSeekFlags>(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE),
        static_cast<gint64>(target * GST_SECOND))) throw std::runtime_error("This audio stream cannot seek.");
    if (state_ == State::Ended) state_ = State::Opening;
}

void Player::setVolume(double volume)
{
    if (!std::isfinite(volume) || volume < 0 || volume > 1) throw std::runtime_error("Volume must be between zero and one.");
    volumeValue_ = volume;
    if (volume_) g_object_set(volume_, "volume", volumeValue_, nullptr);
}

double Player::position() const
{
    gint64 position = 0;
    return pipeline_ && gst_element_query_position(pipeline_, GST_FORMAT_TIME, &position) ?
        static_cast<double>(position) / GST_SECOND : 0;
}

double Player::duration() const
{
    gint64 duration = 0;
    return pipeline_ && gst_element_query_duration(pipeline_, GST_FORMAT_TIME, &duration) && duration >= 0 ?
        static_cast<double>(duration) / GST_SECOND : rawDuration_;
}

void Player::poll()
{
    if (!bus_) return;
    while (auto* message = gst_bus_pop(bus_)) {
        switch (GST_MESSAGE_TYPE(message)) {
        case GST_MESSAGE_ERROR: {
            GError* error = nullptr;
            gchar* debug = nullptr;
            gst_message_parse_error(message, &error, &debug);
            error_ = error ? error->message : "Unknown playback error.";
            g_clear_error(&error);
            g_free(debug);
            state_ = State::Failed;
            gst_element_set_state(pipeline_, GST_STATE_NULL);
            break;
        }
        case GST_MESSAGE_EOS:
            if (state_ != State::Failed) state_ = State::Ended;
            break;
        case GST_MESSAGE_STATE_CHANGED:
            if (GST_MESSAGE_SRC(message) == GST_OBJECT(pipeline_) &&
                state_ != State::Failed && state_ != State::Ended) {
                GstState oldState, newState, pending;
                gst_message_parse_state_changed(message, &oldState, &newState, &pending);
                if (newState == GST_STATE_PLAYING) state_ = State::Playing;
                if (newState == GST_STATE_PAUSED && !wantPlay_) state_ = stopped_ ? State::Stopped : State::Paused;
            }
            break;
        case GST_MESSAGE_TAG: {
            GstTagList* tags = nullptr;
            gst_message_parse_tag(message, &tags);
            const std::pair<const char*, std::string*> fields[] = {
                {GST_TAG_TITLE, &title_}, {GST_TAG_ARTIST, &artist_}, {GST_TAG_ALBUM, &album_}};
            for (const auto& [tag, target] : fields) {
                gchar* text = nullptr;
                if (gst_tag_list_get_string(tags, tag, &text)) {
                    *target = text;
                    g_free(text);
                }
            }
            gst_tag_list_unref(tags);
            break;
        }
        default: break;
        }
        gst_message_unref(message);
    }
}
} // namespace xplayer
