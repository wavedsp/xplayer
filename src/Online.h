#pragma once
#include "Cancellation.h"
#include "Library.h"
#include <optional>
#include <string>
#include <vector>

namespace xplayer {
struct SongQuery {
    std::string title, artist, album;
    double duration = 0;
    static SongQuery fromTrack(const Track& track);
};

struct SongCandidate {
    long long id = 0;
    std::string title, artist, album;
    double duration = 0;
    std::string syncedLyrics, plainLyrics;
    bool instrumental = false;
    // Found through the optional NetEase Cloud Music search instead of LRCLIB.
    bool netEase = false;
    std::string description() const;
    const std::string& lyricsText() const { return syncedLyrics.empty() ? plainLyrics : syncedLyrics; }
};

struct SongMatch {
    SongCandidate song;
    double score = 0;
    std::string description() const;
};

// Matching rules ported from WPlayer's SongMatching.
std::string normalizeSongText(const std::string& value);
std::vector<SongMatch> rankSongs(const SongQuery& query, const std::vector<SongCandidate>& candidates);
// Only a single unambiguous candidate with equal title/artist, a close duration and one album is accepted.
std::optional<SongCandidate> automaticMatch(const SongQuery& query, const std::vector<SongMatch>& matches);
// Parses an LRCLIB /api/search response; throws std::runtime_error on invalid data.
std::vector<SongCandidate> parseLrclib(const std::string& json);
// NetEase's unofficial, undocumented web endpoints; they may change at any time.
std::string netEaseSearchUrl(const SongQuery& query);
std::string netEaseLyricUrl(long long id);
// Parses a NetEase cloudsearch response; throws std::runtime_error on invalid data.
std::vector<SongCandidate> parseNetEaseSearch(const std::string& json);
// Fills the lyrics of a NetEase candidate from its lyric response.
void parseNetEaseLyric(const std::string& json, SongCandidate& song);

class SongLookup {
public:
    virtual ~SongLookup() = default;
    virtual std::vector<SongMatch> search(const SongQuery& query, const Cancellation& cancel) = 0;
    // Validated JPEG/PNG front cover bytes, or empty when no confident release has artwork.
    virtual std::string cover(const SongCandidate& song, const Cancellation& cancel) = 0;
    // The services that receive the song names, for the privacy notes.
    virtual std::string providers() const { return "LRCLIB"; }
};

// LRCLIB lyrics and MusicBrainz/Cover Art Archive covers over HTTPS. Blocking; call from a worker thread.
// NetEase Cloud Music is searched alongside LRCLIB only when enabled.
class OnlineSongLookup : public SongLookup {
public:
    explicit OnlineSongLookup(bool netEase = false) : netEase_(netEase) {}
    std::vector<SongMatch> search(const SongQuery& query, const Cancellation& cancel) override;
    std::string cover(const SongCandidate& song, const Cancellation& cancel) override;
    std::string providers() const override;

private:
    std::vector<SongCandidate> searchNetEase(const SongQuery& query, const Cancellation& cancel);

    bool netEase_ = false;
};

// The services named in the privacy notes; NetEase never receives the album.
std::string sentTo(const SongLookup& lookup);

// HTTPS GET restricted to the lookup services. Returns nullopt for a 404 when artwork is true.
std::optional<std::string> httpsGet(const std::string& url, std::size_t maximum, bool artwork, const Cancellation& cancel);
} // namespace xplayer
