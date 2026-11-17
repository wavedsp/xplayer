#include "Library.h"

#include <glib.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <set>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <unistd.h>

namespace xplayer {
namespace {
using Json = nlohmann::json;

std::string extension(const std::filesystem::path& path)
{
    auto value = path.extension().string();
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(g_ascii_tolower(c)); });
    return value;
}

bool validId(const std::string& id)
{
    return g_uuid_string_is_valid(id.c_str());
}

std::filesystem::path playlistPath(const std::filesystem::path& root, std::string id)
{
    if (!validId(id)) throw std::runtime_error("Invalid playlist ID.");
    id.erase(std::remove(id.begin(), id.end(), '-'), id.end());
    return root / (id + ".playlist.json");
}

Json readJson(const std::filesystem::path& path)
{
    std::ifstream input(path);
    if (!input) throw std::runtime_error("Cannot read " + path.string());
    return Json::parse(input);
}

void writeAtomic(const std::filesystem::path& path, const Json& value)
{
    std::string temporary = path.string() + ".XXXXXX";
    int fd = ::mkstemp(temporary.data());
    if (fd < 0) throw std::system_error(errno, std::generic_category(), "Create " + path.string());
    try {
        const auto data = value.dump(2) + "\n";
        std::size_t offset = 0;
        while (offset < data.size()) {
            const auto count = ::write(fd, data.data() + offset, data.size() - offset);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) throw std::system_error(errno, std::generic_category(), "Write " + path.string());
            offset += static_cast<std::size_t>(count);
        }
        if (::fsync(fd) != 0) throw std::system_error(errno, std::generic_category(), "Sync " + path.string());
        const int result = ::close(fd);
        fd = -1;
        if (result != 0) throw std::system_error(errno, std::generic_category(), "Close " + path.string());
        std::filesystem::rename(temporary, path);
    } catch (...) {
        if (fd >= 0) ::close(fd);
        ::unlink(temporary.c_str());
        throw;
    }
}

void validate(const Playlist& playlist)
{
    if (!validId(playlist.id) || playlist.name.empty() ||
        playlist.name.find_first_not_of(" \t\r\n") == std::string::npos) {
        throw std::runtime_error("Invalid playlist identity or name.");
    }
    std::set<std::string> ids;
    std::set<std::string> paths;
    for (const auto& track : playlist.tracks) {
        if (!validId(track.id) || !ids.insert(track.id).second ||
            !paths.insert(track.path).second || !std::filesystem::path(track.path).is_absolute() ||
            !isSupported(track.path) || !std::isfinite(track.duration) || track.duration < 0) {
            throw std::runtime_error("Invalid or duplicate playlist track.");
        }
    }
}
} // namespace

std::string newId()
{
    char* text = g_uuid_string_random();
    std::string id(text);
    g_free(text);
    return id;
}

bool isRaw(const std::filesystem::path& path)
{
    const auto ext = extension(path);
    return ext == ".raw" || ext == ".pcm";
}

bool isSupported(const std::filesystem::path& path)
{
    const auto ext = extension(path);
    const auto& baseline = baselineAudioExtensions();
    const auto& candidates = candidateAudioExtensions();
    return std::find(baseline.begin(), baseline.end(), ext) != baseline.end() ||
           std::find(candidates.begin(), candidates.end(), ext) != candidates.end();
}

void RawFormat::validate() const
{
    if (rate < 8000 || rate > 192000 || channels < 1 || channels > 2 ||
        (bits != 8 && bits != 16 && bits != 24 && bits != 32)) {
        throw std::runtime_error("Raw PCM requires 8000-192000 Hz, 1-2 channels and 8/16/24/32 bits.");
    }
}

void Settings::validate() const
{
    raw.validate();
    if (!std::isfinite(volume) || volume < 0 || volume > 1 ||
        static_cast<int>(mode) < 0 || static_cast<int>(mode) > 5 ||
        width < 760 || width > 16384 || height < 500 || height > 16384 ||
        theme < 0 || theme > 2 || accent < 0 || accent > 4 ||
        playlistWidth < 170 || playlistWidth > 440 ||
        !std::isfinite(filePanelFraction) || filePanelFraction < 0.1 || filePanelFraction > 0.9) {
        throw std::runtime_error("Invalid player settings.");
    }
    std::set<std::string> ids;
    for (const auto& id : order) {
        if (!validId(id) || !ids.insert(id).second) throw std::runtime_error("Invalid playlist order.");
    }
    for (const auto* id : {&selected, &lastPlaylist, &lastTrack}) {
        if (!id->empty() && !validId(*id)) throw std::runtime_error("Invalid saved selection.");
    }
    std::set<std::string> remembered;
    if (playlistMemory.size() > maxPlaylistMemory) throw std::runtime_error("Too many remembered playlists.");
    for (const auto& entry : playlistMemory) {
        if (!validId(entry.playlist) || !validId(entry.track) || !std::isfinite(entry.position) || entry.position < 0 ||
            !remembered.insert(entry.playlist).second) throw std::runtime_error("Invalid playlist memory.");
    }
}

const PlaylistMemory* Settings::recall(const std::string& playlist) const
{
    const auto found = std::find_if(playlistMemory.begin(), playlistMemory.end(),
                                    [&](const auto& entry) { return entry.playlist == playlist; });
    return found == playlistMemory.end() ? nullptr : &*found;
}

void Settings::remember(const std::string& playlist, const std::string& track, double position)
{
    if (playlist.empty() || track.empty()) return;
    forget(playlist);
    playlistMemory.insert(playlistMemory.begin(), {playlist, track, std::isfinite(position) ? std::max(0.0, position) : 0});
    if (playlistMemory.size() > maxPlaylistMemory) playlistMemory.resize(maxPlaylistMemory);
}

void Settings::forget(const std::string& playlist)
{
    playlistMemory.erase(std::remove_if(playlistMemory.begin(), playlistMemory.end(),
                                        [&](const auto& entry) { return entry.playlist == playlist; }), playlistMemory.end());
}

std::string timeText(double seconds)
{
    const auto total = static_cast<long long>(std::isfinite(seconds) ? std::max(0.0, seconds) : 0);
    std::ostringstream out;
    if (total >= 3600) out << total / 3600 << ':' << std::setfill('0') << std::setw(2);
    out << total / 60 % 60 << ':' << std::setfill('0') << std::setw(2) << total % 60;
    return out.str();
}

std::string formatText(const std::filesystem::path& path)
{
    auto value = extension(path);
    if (!value.empty()) value.erase(0, 1);
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(g_ascii_toupper(c)); });
    return value;
}

std::string playlistSummary(const Playlist& playlist)
{
    const auto count = playlist.tracks.size();
    return std::to_string(count) + (count == 1 ? " file" : " files");
}

void refreshLocalMetadata(Track& track, const RawFormat& raw)
{
    std::error_code error;
    const auto size = std::filesystem::file_size(track.path, error);
    if (error) {
        track.issue = "File not found. Remove it from the playlist or restore the original file.";
        return;
    }
    track.issue.clear();
    track.size = size;
    if (isRaw(track.path)) {
        track.sampleRate = raw.rate;
        track.channels = raw.channels;
        track.bits = raw.bits;
        track.duration = static_cast<double>(size / static_cast<std::uintmax_t>(raw.channels * (raw.bits / 8))) / raw.rate;
    }
}

bool addTrack(Playlist& playlist, const std::filesystem::path& path)
{
    const auto absolute = std::filesystem::absolute(path).lexically_normal();
    if (!isImportable(absolute)) throw std::runtime_error("Unsupported audio extension: " + absolute.string());
    if (!std::filesystem::is_regular_file(absolute)) throw std::runtime_error("Audio file is missing: " + absolute.string());
    if (std::any_of(playlist.tracks.begin(), playlist.tracks.end(),
                    [&](const Track& track) { return track.path == absolute; })) return false;
    Track track;
    track.id = newId();
    track.path = absolute.string();
    playlist.tracks.push_back(std::move(track));
    return true;
}

Library::Library(std::filesystem::path root) : root_(std::filesystem::absolute(std::move(root)))
{
    std::filesystem::create_directories(root_);
}

std::filesystem::path Library::defaultRoot()
{
    return std::filesystem::path(g_get_user_data_dir()) / "xplayer";
}

Settings Library::loadSettings() const
{
    const auto path = root_ / "settings.json";
    if (!std::filesystem::exists(path)) return {};
    const auto json = readJson(path);
    Settings settings;
    settings.raw = {json.value("RawSampleRate", 16000), json.value("RawChannels", 1), json.value("RawBitsPerSample", 16)};
    settings.volume = json.value("Volume", 0.75);
    settings.mode = static_cast<Mode>(json.value("Mode", 0));
    settings.xsap = json.value("XsapPath", std::string{});
    settings.selected = json.value("SelectedPlaylist", std::string{});
    settings.lastPlaylist = json.value("LastPlayedPlaylist", std::string{});
    settings.lastTrack = json.value("LastPlayedTrack", std::string{});
    for (const auto& entry : json.value("PlaylistMemory", Json::array())) {
        if (settings.playlistMemory.size() == Settings::maxPlaylistMemory) break;
        settings.playlistMemory.push_back({entry.at("Playlist").get<std::string>(), entry.at("Track").get<std::string>(),
                                           entry.value("Position", 0.0)});
    }
    settings.order = json.value("PlaylistOrder", std::vector<std::string>{});
    settings.width = json.value("Width", 1180);
    settings.height = json.value("Height", 780);
    settings.theme = json.value("Theme", 0);
    settings.accent = json.value("Accent", 0);
    settings.infoExpanded = json.value("InfoExpanded", true);
    settings.showLyrics = json.value("ShowLyrics", true);
    settings.netEaseLyrics = json.value("NetEaseLyrics", false);
    settings.playlistWidth = json.value("PlaylistWidth", 235);
    settings.filePanelFraction = json.value("FilePanelFraction", 0.6);
    // A missing or malformed capability object only triggers a fresh format probe.
    if (const auto formats = json.find("FormatCapabilities"); formats != json.end() && formats->is_object()) {
        try {
            settings.formats.probeVersion = formats->value("ProbeVersion", 0);
            settings.formats.appVersion = formats->value("AppVersion", std::string{});
            settings.formats.audioExtensions = formats->value("AudioExtensions", std::vector<std::string>{});
        } catch (const Json::exception&) {
            settings.formats = {};
        }
    }
    settings.validate();
    return settings;
}

std::vector<Playlist> Library::load(const Settings& settings)
{
    warnings_.clear();
    std::vector<Playlist> lists;
    std::set<std::string> ids;
    for (const auto& entry : std::filesystem::directory_iterator(root_)) {
        const auto filename = entry.path().filename().string();
        if (filename.size() < 14 || filename.compare(filename.size() - 14, 14, ".playlist.json") != 0) continue;
        try {
            const auto json = readJson(entry.path());
            Playlist playlist{json.at("Id").get<std::string>(), json.at("Name").get<std::string>(), {}};
            for (const auto& item : json.at("Tracks")) {
                Track track;
                track.id = item.at("Id").get<std::string>();
                track.path = item.at("FilePath").get<std::string>();
                track.title = item.value("Title", std::string{});
                track.artist = item.value("Artist", std::string{});
                track.album = item.value("Album", std::string{});
                track.duration = item.value("DurationSeconds", 0.0);
                track.sampleRate = item.value("SampleRate", 0);
                track.channels = item.value("Channels", 0);
                track.bits = item.value("BitsPerSample", 0);
                track.size = item.value("Size", std::uintmax_t{0});
                playlist.tracks.push_back(std::move(track));
            }
            validate(playlist);
            if (playlistPath(root_, playlist.id).filename() != entry.path().filename() || !ids.insert(playlist.id).second) {
                throw std::runtime_error("Playlist filename or identity mismatch.");
            }
            lists.push_back(std::move(playlist));
        } catch (const std::exception& error) {
            warnings_.push_back(filename + ": " + error.what() + " (original file preserved)");
        }
    }
    std::sort(lists.begin(), lists.end(), [&](const Playlist& a, const Playlist& b) {
        const auto ai = std::find(settings.order.begin(), settings.order.end(), a.id);
        const auto bi = std::find(settings.order.begin(), settings.order.end(), b.id);
        return ai == bi ? a.name < b.name : ai < bi;
    });
    return lists;
}

void Library::save(const Playlist& playlist) const
{
    validate(playlist);
    Json tracks = Json::array();
    for (const auto& track : playlist.tracks) {
        tracks.push_back({{"Id", track.id}, {"FilePath", track.path}, {"Title", track.title},
                          {"Artist", track.artist}, {"Album", track.album}, {"DurationSeconds", track.duration},
                          {"SampleRate", track.sampleRate}, {"Channels", track.channels},
                          {"BitsPerSample", track.bits}, {"Size", track.size}});
    }
    writeAtomic(playlistPath(root_, playlist.id), {{"Id", playlist.id}, {"Name", playlist.name}, {"Tracks", tracks}});
}

void Library::save(const Settings& settings) const
{
    settings.validate();
    Json memory = Json::array();
    for (const auto& entry : settings.playlistMemory) {
        memory.push_back({{"Playlist", entry.playlist}, {"Track", entry.track}, {"Position", entry.position}});
    }
    Json json = {
        {"RawSampleRate", settings.raw.rate}, {"RawChannels", settings.raw.channels}, {"RawBitsPerSample", settings.raw.bits},
        {"Volume", settings.volume}, {"Mode", static_cast<int>(settings.mode)}, {"XsapPath", settings.xsap},
        {"SelectedPlaylist", settings.selected}, {"LastPlayedPlaylist", settings.lastPlaylist},
        {"LastPlayedTrack", settings.lastTrack}, {"PlaylistMemory", memory}, {"PlaylistOrder", settings.order},
        {"Width", settings.width}, {"Height", settings.height}, {"Theme", settings.theme},
        {"Accent", settings.accent}, {"InfoExpanded", settings.infoExpanded}, {"ShowLyrics", settings.showLyrics},
        {"NetEaseLyrics", settings.netEaseLyrics}, {"PlaylistWidth", settings.playlistWidth}, {"FilePanelFraction", settings.filePanelFraction}};
    if (settings.formats.probeVersion > 0) {
        json["FormatCapabilities"] = {{"ProbeVersion", settings.formats.probeVersion},
                                      {"AppVersion", settings.formats.appVersion},
                                      {"AudioExtensions", settings.formats.audioExtensions}};
    }
    writeAtomic(root_ / "settings.json", json);
}

void Library::remove(const Playlist& playlist) const
{
    std::filesystem::remove(playlistPath(root_, playlist.id));
}
} // namespace xplayer
