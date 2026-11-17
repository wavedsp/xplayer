#pragma once
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace xplayer {
struct LyricLine {
    std::optional<double> seconds;
    std::string text;
};

struct Lyrics {
    std::vector<LyricLine> lines;
    std::string source;
    std::string warning;
    bool timed() const;
    // Index of the last timed line starting at or before seconds, or -1.
    int find(double seconds) const;
};

// Parses LRC text with WPlayer's rules; throws std::runtime_error on malformed timing.
Lyrics parseLyrics(const std::string& text, const std::string& source = {});
// Loads the sidecar .lrc beside an audio file, else embedded lyrics. Missing lyrics are empty; errors give a warning.
Lyrics loadLyrics(const std::filesystem::path& audio);
} // namespace xplayer
