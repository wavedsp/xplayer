#include "Lyrics.h"
#include "Tags.h"
#include "Library.h"
#include <glib.h>
#include <algorithm>
#include <cmath>
#include <fstream>
#include <iterator>
#include <regex>
#include <sstream>
#include <stdexcept>

namespace xplayer {
namespace {
constexpr std::size_t MaximumBytes = 2 * 1024 * 1024;
constexpr std::size_t MaximumLines = 10000;

std::string trim(const std::string& value)
{
    const auto begin = value.find_first_not_of(" \t\f\v");
    if (begin == std::string::npos) return {};
    return value.substr(begin, value.find_last_not_of(" \t\f\v") - begin + 1);
}

std::string lower(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(g_ascii_tolower(c)); });
    return value;
}

std::string toUtf8(const std::string& bytes)
{
    const auto starts = [&](std::initializer_list<unsigned char> prefix) {
        return bytes.size() >= prefix.size() && std::equal(prefix.begin(), prefix.end(), bytes.begin(),
            [](unsigned char a, char b) { return a == static_cast<unsigned char>(b); });
    };
    const char* encoding = starts({0xFF, 0xFE}) ? "UTF-16LE" : starts({0xFE, 0xFF}) ? "UTF-16BE" : nullptr;
    if (!encoding) {
        const auto text = starts({0xEF, 0xBB, 0xBF}) ? bytes.substr(3) : bytes;
        if (!g_utf8_validate(text.data(), static_cast<gssize>(text.size()), nullptr)) {
            throw std::runtime_error("The lyrics file is not valid UTF-8 or UTF-16 text.");
        }
        return text;
    }
    GError* error = nullptr;
    gsize written = 0;
    char* converted = g_convert(bytes.data() + 2, static_cast<gssize>(bytes.size() - 2), "UTF-8", encoding,
                                nullptr, &written, &error);
    if (!converted) {
        const std::string message = error ? error->message : "conversion failed";
        if (error) g_error_free(error);
        throw std::runtime_error("The lyrics file could not be decoded: " + message);
    }
    std::string result(converted, written);
    g_free(converted);
    return result;
}
} // namespace

bool Lyrics::timed() const
{
    return std::any_of(lines.begin(), lines.end(), [](const auto& line) { return line.seconds.has_value(); });
}

int Lyrics::find(double seconds) const
{
    int low = 0, high = static_cast<int>(lines.size()) - 1, found = -1;
    while (low <= high) {
        const int middle = low + (high - low) / 2;
        const auto& start = lines[static_cast<std::size_t>(middle)].seconds;
        if (start && *start <= seconds) {
            found = middle;
            low = middle + 1;
        } else high = middle - 1;
    }
    return found;
}

Lyrics parseLyrics(const std::string& input, const std::string& source)
{
    if (input.size() > MaximumBytes) throw std::runtime_error("The lyrics exceed the text limit.");
    static const std::regex timeTag(R"(\[([0-9]{1,5}):([0-5][0-9])(?:[.:]([0-9]{1,3}))?\])");
    static const std::regex metadataTag(R"(^\[(?:ar|al|ti|au|by|re|ve|length|offset):.*\]\s*$)", std::regex::icase);
    static const std::regex wordTag(R"(<[0-9]{1,5}:[0-5][0-9](?:[.:][0-9]{1,3})?>)");
    std::vector<LyricLine> timed, plain;
    double offset = 0;
    std::string text = input;
    std::replace(text.begin(), text.end(), '\r', '\n');
    std::istringstream stream(text);
    std::string raw;
    while (std::getline(stream, raw)) {
        auto line = trim(raw);
        if (line.rfind("\xEF\xBB\xBF", 0) == 0) line = trim(line.substr(3));
        if (lower(line).rfind("[offset:", 0) == 0 && line.back() == ']') {
            const auto number = line.substr(8, line.size() - 9);
            char* end = nullptr;
            const double milliseconds = g_ascii_strtod(number.c_str(), &end);
            if (number.empty() || number.find_first_of(".eE") != std::string::npos || *end != '\0' || !std::isfinite(milliseconds)) {
                throw std::runtime_error("Invalid LRC timing offset.");
            }
            offset = milliseconds / 1000;
            continue;
        }
        std::smatch tag;
        auto cursor = line.cbegin();
        std::vector<double> times;
        while (std::regex_search(cursor, line.cend(), tag, timeTag, std::regex_constants::match_continuous)) {
            double start = std::stoi(tag[1].str()) * 60 + std::stoi(tag[2].str());
            if (tag[3].matched) start += g_ascii_strtod(("0." + tag[3].str()).c_str(), nullptr);
            times.push_back(start);
            cursor = tag[0].second;
        }
        if (!times.empty()) {
            const auto words = std::regex_replace(std::string(cursor, line.cend()), wordTag, "");
            for (const auto time : times) timed.push_back({time, words});
        } else if (!line.empty() && !std::regex_match(line, metadataTag)) {
            if (line[0] == '[' && line.size() > 1 && g_ascii_isdigit(line[1])) throw std::runtime_error("Invalid LRC timestamp.");
            plain.push_back({std::nullopt, line});
        }
        if (timed.size() + plain.size() > MaximumLines) throw std::runtime_error("The lyrics contain too many lines.");
    }
    if (!timed.empty()) {
        for (auto& line : timed) line.seconds = std::max(0.0, *line.seconds - offset);
        std::stable_sort(timed.begin(), timed.end(), [](const auto& a, const auto& b) { return *a.seconds < *b.seconds; });
        return {std::move(timed), source, {}};
    }
    return {std::move(plain), source, {}};
}

Lyrics loadLyrics(const std::filesystem::path& audio)
{
    if (!isSupported(audio)) return {};
    auto sidecar = audio;
    sidecar.replace_extension(".lrc");
    std::error_code error;
    if (!std::filesystem::is_regular_file(sidecar, error)) {
        // Linux file systems are case-sensitive; accept the common uppercase extension too.
        sidecar.replace_extension(".LRC");
        if (!std::filesystem::is_regular_file(sidecar, error)) {
            try {
                const auto embedded = readEmbeddedLyrics(audio);
                if (embedded.empty() || embedded.size() > MaximumBytes ||
                    embedded.find_first_not_of(" \t\r\n") == std::string::npos) return {};
                return parseLyrics(embedded, "Embedded lyrics");
            } catch (const std::exception& failure) {
                return {{}, "Embedded lyrics", std::string("Embedded lyrics could not be loaded: ") + failure.what()};
            }
        }
    }
    try {
        if (std::filesystem::file_size(sidecar) > MaximumBytes) throw std::runtime_error("The lyrics file exceeds the 2 MiB limit.");
        std::ifstream file(sidecar, std::ios::binary);
        if (!file) throw std::runtime_error("The lyrics file could not be opened.");
        const std::string bytes{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
        return parseLyrics(toUtf8(bytes), sidecar.string());
    } catch (const std::exception& failure) {
        return {{}, sidecar.string(), std::string("Lyrics could not be loaded: ") + failure.what()};
    }
}
} // namespace xplayer
