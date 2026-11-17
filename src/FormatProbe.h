#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace xplayer {

// Bump when the candidates or detection rules change so saved lists are re-probed.
constexpr int FormatProbeVersion = 2;

struct FormatCapabilities {
    int probeVersion = 0;
    std::string appVersion;
    std::vector<std::string> audioExtensions; // Normalised: lowercase, leading dot, unique, sorted.
};

// Formats XPlayer always handles (raw PCM itself, WAV through GStreamer's core plugins).
const std::vector<std::string>& baselineAudioExtensions();
// The former hard-coded gate; used when probing fails.
const std::vector<std::string>& staticAudioExtensions();
// Every extension the probe may report (also accepted when loading saved playlists).
const std::vector<std::string>& candidateAudioExtensions();

std::vector<std::string> normalizeExtensions(const std::vector<std::string>& extensions);
std::vector<std::string> mergeExtensions(const std::vector<std::string>& first, const std::vector<std::string>& second);
// Missing, malformed, older-probe or other-version capabilities need a fresh probe.
bool needsFormatProbe(const FormatCapabilities& saved, const std::string& appVersion);
// Baseline plus candidates whose GStreamer demuxer/parser, decoder and TagLib support are present.
// Never throws; returns the static list if detection fails.
std::vector<std::string> probeAudioExtensions();

// Runtime gate for new files (dialogs, drop, command line); defaults to the static list.
void setAudioExtensions(const std::vector<std::string>& extensions);
const std::vector<std::string>& audioExtensions();
bool isImportable(const std::filesystem::path& path);

} // namespace xplayer
