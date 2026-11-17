#pragma once
#include "Library.h"
#include <gst/gst.h>

namespace xplayer {
class Player {
public:
    enum class State { Closed, Opening, Playing, Paused, Stopped, Ended, Failed };
    explicit Player(std::string sinkFactory = "autoaudiosink");
    ~Player();
    Player(const Player&) = delete;
    Player& operator=(const Player&) = delete;
    void open(const std::string& path, const RawFormat& raw, bool play = true);
    void close();
    void play();
    void pause();
    void stop();
    void seek(double seconds);
    void setVolume(double volume);
    void poll();
    State state() const { return state_; }
    double position() const;
    double duration() const;
    const std::string& error() const { return error_; }
    const std::string& title() const { return title_; }
    const std::string& artist() const { return artist_; }
    const std::string& album() const { return album_; }

private:
    void setState(GstState state);
    GstElement* pipeline_ = nullptr;
    GstElement* volume_ = nullptr;
    GstBus* bus_ = nullptr;
    State state_ = State::Closed;
    bool wantPlay_ = false;
    bool stopped_ = false;
    double volumeValue_ = 0.75;
    double rawDuration_ = 0;
    std::string sinkFactory_;
    std::string error_;
    std::string title_, artist_, album_;
};
} // namespace xplayer
