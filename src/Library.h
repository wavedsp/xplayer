#pragma once

#include "FormatProbe.h"
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace xplayer {

enum class Mode { InOrder, ListLoop, Shuffle, Random, RepeatOne, SingleFile };

struct RawFormat {
    int rate = 16000;
    int channels = 1;
    int bits = 16;
    void validate() const;
};

struct Track {
    std::string id;
    std::string path;
    std::string title;
    std::string artist;
    std::string album;
    double duration = 0;
    int sampleRate = 0;
    int channels = 0;
    int bits = 0;
    std::uintmax_t size = 0;
    std::string issue; // Runtime only, not persisted.
};

struct Playlist {
    std::string id;
    std::string name;
    std::vector<Track> tracks;
};

struct PlaylistMemory {
    std::string playlist;
    std::string track;
    double position = 0;
};

struct Settings {
    static constexpr std::size_t maxPlaylistMemory = 200;
    RawFormat raw;
    double volume = 0.75;
    Mode mode = Mode::InOrder;
    std::string xsap;
    std::string selected;
    std::string lastPlaylist;
    std::string lastTrack;
    // Each playlist's selected file and position, most recently used first (like WVista's folder memory).
    std::vector<PlaylistMemory> playlistMemory;
    std::vector<std::string> order;
    int width = 1180;
    int height = 780;
    int theme = 0;  // 0 follow system, 1 light, 2 dark.
    int accent = 0; // Blue, Green, Red, Purple, Grey.
    bool infoExpanded = true;
    bool showLyrics = true;
    bool netEaseLyrics = false; // Also search NetEase Cloud Music for lyrics.
    int playlistWidth = 235;
    double filePanelFraction = 0.6;
    FormatCapabilities formats;
    void validate() const;
    const PlaylistMemory* recall(const std::string& playlist) const;
    void remember(const std::string& playlist, const std::string& track, double position = 0);
    void forget(const std::string& playlist);
};

std::string newId();
bool isRaw(const std::filesystem::path& path);
// Any extension XPlayer may keep in a playlist; new files are gated by isImportable() instead.
bool isSupported(const std::filesystem::path& path);
std::string timeText(double seconds);
std::string formatText(const std::filesystem::path& path);
std::string playlistSummary(const Playlist& playlist);
// Fills size and, for raw PCM, the format and duration implied by the raw settings.
void refreshLocalMetadata(Track& track, const RawFormat& raw);
bool addTrack(Playlist& playlist, const std::filesystem::path& path);

class Library {
public:
    explicit Library(std::filesystem::path root);
    static std::filesystem::path defaultRoot();
    Settings loadSettings() const;
    std::vector<Playlist> load(const Settings& settings);
    void save(const Playlist& playlist) const;
    void save(const Settings& settings) const;
    void remove(const Playlist& playlist) const;
    const std::vector<std::string>& warnings() const { return warnings_; }
    const std::filesystem::path& root() const { return root_; }

private:
    std::filesystem::path root_;
    std::vector<std::string> warnings_;
};

} // namespace xplayer
