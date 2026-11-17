#include "Online.h"
#include "Tags.h"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <future>
#include <map>
#include <mutex>
#include <regex>
#include <set>
#include <stdexcept>
#include <thread>

namespace xplayer {
namespace {
using Clock = std::chrono::steady_clock;

std::string trim(const std::string& value)
{
    const auto first = value.find_first_not_of(" \t\r\n\f\v");
    if (first == std::string::npos) return {};
    return value.substr(first, value.find_last_not_of(" \t\r\n\f\v") - first + 1);
}

std::size_t characters(const std::string& value) { return static_cast<std::size_t>(g_utf8_strlen(value.c_str(), static_cast<gssize>(value.size()))); }

std::u32string normalized(const std::string& value)
{
    std::u32string result;
    if (!g_utf8_validate(value.data(), static_cast<gssize>(value.size()), nullptr)) return result;
    gchar* text = g_utf8_normalize(value.data(), static_cast<gssize>(value.size()), G_NORMALIZE_NFKC);
    if (!text) return result;
    for (const gchar* p = text; *p; p = g_utf8_next_char(p)) {
        const gunichar c = g_utf8_get_char(p);
        if (g_unichar_isalnum(c)) result.push_back(static_cast<char32_t>(g_unichar_tolower(c)));
    }
    g_free(text);
    return result;
}

std::string utf8(const std::u32string& value)
{
    std::string result;
    for (const auto c : value) {
        char bytes[6];
        result.append(bytes, static_cast<std::size_t>(g_unichar_to_utf8(static_cast<gunichar>(c), bytes)));
    }
    return result;
}

bool separator(gunichar c)
{
    return c == U'、' || c == U'&' || c == U';' || c == U'/' || c == U',' || c == U'，' || c == U'；' || c == U'|';
}

std::string artists(const std::string& value)
{
    std::vector<std::string> parts;
    std::string current;
    const auto flush = [&] {
        auto part = normalizeSongText(current);
        if (!part.empty()) parts.push_back(std::move(part));
        current.clear();
    };
    if (g_utf8_validate(value.data(), static_cast<gssize>(value.size()), nullptr)) {
        for (const gchar* p = value.c_str(); *p; p = g_utf8_next_char(p)) {
            const gunichar c = g_utf8_get_char(p);
            if (separator(c)) flush();
            else current.append(p, static_cast<std::size_t>(g_utf8_next_char(p) - p));
        }
    }
    flush();
    std::sort(parts.begin(), parts.end());
    std::string result;
    for (const auto& part : parts) result += (result.empty() ? "" : "|") + part;
    return result;
}

double similarity(const std::u32string& left, const std::u32string& right)
{
    if (left == right) return 1;
    if (left.empty() || right.empty()) return 0;
    std::vector<std::size_t> row(right.size() + 1);
    for (std::size_t j = 0; j < row.size(); ++j) row[j] = j;
    for (std::size_t i = 1; i <= left.size(); ++i) {
        std::size_t previous = row[0];
        row[0] = i;
        for (std::size_t j = 1; j <= right.size(); ++j) {
            const std::size_t old = row[j];
            row[j] = std::min({row[j] + 1, row[j - 1] + 1, previous + (left[i - 1] == right[j - 1] ? 0 : 1)});
            previous = old;
        }
    }
    return 1 - static_cast<double>(row.back()) / static_cast<double>(std::max(left.size(), right.size()));
}

double similarity(const std::string& left, const std::string& right) { return similarity(normalized(left), normalized(right)); }

std::u32string codepoints(const std::string& value)
{
    std::u32string result;
    for (const gchar* p = value.c_str(); *p; p = g_utf8_next_char(p)) result.push_back(static_cast<char32_t>(g_utf8_get_char(p)));
    return result;
}

std::string jsonText(const nlohmann::json& item, const char* name)
{
    const auto found = item.find(name);
    return found != item.end() && found->is_string() ? found->get<std::string>() : std::string();
}

nlohmann::json parseJson(const std::string& bytes, const char* service)
{
    auto document = nlohmann::json::parse(bytes, nullptr, false);
    if (document.is_discarded()) throw std::runtime_error(std::string(service) + " returned an invalid response.");
    return document;
}

std::string escape(const std::string& value)
{
    gchar* text = g_uri_escape_string(value.c_str(), nullptr, FALSE);
    std::string result(text);
    g_free(text);
    return result;
}

void throwIfCancelled(const Cancellation& cancel)
{
    if (cancel.cancelled()) throw std::runtime_error("The online lookup was cancelled.");
}

void sleep(std::chrono::milliseconds delay, const Cancellation& cancel)
{
    const auto end = Clock::now() + delay;
    while (Clock::now() < end) {
        throwIfCancelled(cancel);
        std::this_thread::sleep_for(std::min<Clock::duration>(std::chrono::milliseconds(50), end - Clock::now()));
    }
    throwIfCancelled(cancel);
}

bool allowedHost(const std::string& host, bool artwork)
{
    if (host == "lrclib.net" || host == "www.lrclib.net" || host == "musicbrainz.org") return true;
    if (!artwork && host == "music.163.com") return true;
    const std::string suffix = ".archive.org";
    return artwork && (host == "coverartarchive.org" || host == "archive.org" ||
                       (host.size() > suffix.size() && host.compare(host.size() - suffix.size(), suffix.size(), suffix) == 0));
}

struct Target {
    std::string host, path;
};

Target allowed(const std::string& url, bool artwork)
{
    GError* error = nullptr;
    GUri* uri = g_uri_parse(url.c_str(), G_URI_FLAGS_ENCODED, &error);
    if (error) g_error_free(error);
    const char* untrusted = "The online service returned an untrusted download location.";
    if (!uri) throw std::runtime_error(untrusted);
    Target target;
    const char* scheme = g_uri_get_scheme(uri);
    const char* host = g_uri_get_host(uri);
    const int port = g_uri_get_port(uri);
    bool ok = scheme && g_ascii_strcasecmp(scheme, "https") == 0 && host && (port == -1 || port == 443) &&
              !g_uri_get_userinfo(uri);
    if (ok) {
        gchar* lower = g_ascii_strdown(host, -1);
        target.host = lower;
        g_free(lower);
        ok = allowedHost(target.host, artwork);
        target.path = g_uri_get_path(uri);
        if (target.path.empty()) target.path = "/";
        if (const char* query = g_uri_get_query(uri)) target.path += std::string("?") + query;
        ok = ok && target.path.find_first_of("\r\n ") == std::string::npos;
    }
    g_uri_unref(uri);
    if (!ok) throw std::runtime_error(untrusted);
    return target;
}

struct Response {
    int status = 0;
    std::map<std::string, std::string> headers;
    std::string body;
};

std::string lower(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return static_cast<char>(g_ascii_tolower(c)); });
    return value;
}

std::string dechunk(const std::string& body, std::size_t maximum)
{
    std::string result;
    std::size_t at = 0;
    while (true) {
        const auto end = body.find("\r\n", at);
        if (end == std::string::npos) throw std::runtime_error("The online service returned a truncated response.");
        const auto size = std::strtoull(body.substr(at, end - at).c_str(), nullptr, 16);
        at = end + 2;
        if (size == 0) return result;
        if (size > maximum || result.size() + size > maximum) throw std::runtime_error("The online response exceeds the download size limit.");
        if (body.size() < at + size + 2) throw std::runtime_error("The online service returned a truncated response.");
        result.append(body, at, size);
        at += size + 2;
    }
}

struct Connection {
    GSocketClient* client = g_socket_client_new();
    GSocketConnection* stream = nullptr;
    ~Connection()
    {
        if (stream) {
            g_io_stream_close(G_IO_STREAM(stream), nullptr, nullptr);
            g_object_unref(stream);
        }
        g_object_unref(client);
    }
};

[[noreturn]] void fail(GError* error, const Cancellation& cancel)
{
    const std::string message = error ? error->message : "unknown error";
    if (error) g_error_free(error);
    throwIfCancelled(cancel);
    throw std::runtime_error("The online service could not be reached: " + message);
}

Response request(const Target& target, std::size_t maximum, const Cancellation& cancel, Clock::time_point deadline)
{
    Connection connection;
    g_socket_client_set_tls(connection.client, TRUE);
    g_socket_client_set_timeout(connection.client, 20);
    GError* error = nullptr;
    connection.stream = g_socket_client_connect_to_host(connection.client, target.host.c_str(), 443, cancel.get(), &error);
    if (!connection.stream) fail(error, cancel);
    const std::string head = "GET " + target.path + " HTTP/1.1\r\nHost: " + target.host +
                             "\r\nUser-Agent: XPlayer/1.0 (Linux; opt-in song metadata lookup)\r\n"
                             "Accept: application/json, image/*;q=0.9, */*;q=0.1\r\nAccept-Encoding: identity\r\n"
                             "Connection: close\r\n\r\n";
    GOutputStream* output = g_io_stream_get_output_stream(G_IO_STREAM(connection.stream));
    if (!g_output_stream_write_all(output, head.data(), head.size(), nullptr, cancel.get(), &error)) fail(error, cancel);
    GInputStream* input = g_io_stream_get_input_stream(G_IO_STREAM(connection.stream));
    std::string data;
    std::size_t bodyStart = std::string::npos;
    std::optional<std::size_t> length;
    char buffer[16384];
    while (true) {
        if (Clock::now() > deadline) throw std::runtime_error("The online service did not respond in time.");
        const auto count = g_input_stream_read(input, buffer, sizeof buffer, cancel.get(), &error);
        if (count < 0) {
            if (g_error_matches(error, G_TLS_ERROR, G_TLS_ERROR_EOF)) {
                g_clear_error(&error);
                break;
            }
            fail(error, cancel);
        }
        if (count == 0) break;
        data.append(buffer, static_cast<std::size_t>(count));
        if (bodyStart == std::string::npos) {
            const auto end = data.find("\r\n\r\n");
            if (end == std::string::npos) {
                if (data.size() > 65536) throw std::runtime_error("The online service returned an invalid response.");
                continue;
            }
            bodyStart = end + 4;
            const auto lowerHead = lower(data.substr(0, bodyStart));
            const auto found = lowerHead.find("\r\ncontent-length:");
            if (found != std::string::npos && lowerHead.find("\r\ntransfer-encoding:") == std::string::npos) {
                length = std::strtoull(lowerHead.c_str() + found + 17, nullptr, 10);
                // Redirect and error bodies are discarded, so only limit successful downloads by their length.
                if (*length > maximum && data.compare(9, 1, "2") == 0) {
                    throw std::runtime_error("The online response exceeds the download size limit.");
                }
            }
        }
        // Chunked encoding adds a little framing, so allow a small overhead beyond the limit.
        if (data.size() - bodyStart > maximum + maximum / 16 + 4096) throw std::runtime_error("The online response exceeds the download size limit.");
        if (length && data.size() - bodyStart >= *length) break;
    }
    if (bodyStart == std::string::npos) throw std::runtime_error("The online service returned an incomplete response.");
    Response response;
    std::size_t at = data.find("\r\n");
    const auto status = data.substr(0, at);
    if (status.rfind("HTTP/1.", 0) != 0 || status.size() < 12) throw std::runtime_error("The online service returned an invalid response.");
    response.status = std::atoi(status.c_str() + 9);
    while (at + 2 < bodyStart - 2) {
        const auto next = data.find("\r\n", at + 2);
        const auto line = data.substr(at + 2, next - at - 2);
        const auto colon = line.find(':');
        if (colon != std::string::npos) response.headers[lower(trim(line.substr(0, colon)))] = trim(line.substr(colon + 1));
        at = next;
    }
    response.body = data.substr(bodyStart);
    if (length && response.body.size() < *length) throw std::runtime_error("The online service returned a truncated response.");
    if (length) response.body.resize(*length);
    if (lower(response.headers["transfer-encoding"]).find("chunked") != std::string::npos) {
        response.body = dechunk(response.body, maximum);
    }
    const auto encoding = lower(response.headers["content-encoding"]);
    if (!encoding.empty() && encoding != "identity") throw std::runtime_error("The online service returned an unsupported encoding.");
    return response;
}

std::mutex musicBrainzGate;
Clock::time_point nextMusicBrainzRequest;

bool guid(const std::string& value)
{
    static const std::regex pattern("^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$");
    return std::regex_match(value, pattern);
}
} // namespace

SongQuery SongQuery::fromTrack(const Track& track)
{
    SongQuery query{trim(track.title), trim(track.artist), trim(track.album), track.duration};
    if (query.title.empty()) {
        static const std::regex prefix(R"(^\s*(?:\d{1,3}\s*[._-]\s*|0\d{1,2}\s+))");
        query.title = std::regex_replace(std::filesystem::path(track.path).stem().string(), prefix, "",
                                         std::regex_constants::format_first_only);
        const auto split = query.title.find(" - ");
        if (split != std::string::npos) {
            const auto first = trim(query.title.substr(0, split));
            const auto second = trim(query.title.substr(split + 3));
            if (query.artist.empty()) {
                query.artist = first;
                query.title = second;
            }
        }
    }
    return query;
}

std::string SongCandidate::description() const
{
    return title + "  /  " + artist + "  /  " + album + "  /  " + timeText(duration) +
           (!syncedLyrics.empty() ? "  [timed lyrics]" : !plainLyrics.empty() ? "  [plain lyrics]" : "  [no lyrics]") +
           (netEase ? "  [NetEase]" : "");
}

std::string SongMatch::description() const
{
    return std::to_string(static_cast<int>(std::lround(score * 100))) + "% match score  |  " + song.description();
}

std::string normalizeSongText(const std::string& value) { return utf8(normalized(value)); }

std::vector<SongMatch> rankSongs(const SongQuery& query, const std::vector<SongCandidate>& candidates)
{
    std::vector<SongMatch> matches;
    for (const auto& song : candidates) {
        double weight = 0.65, score = 0.65 * similarity(query.title, song.title);
        if (!query.artist.empty()) {
            weight += 0.2;
            score += 0.2 * similarity(codepoints(artists(query.artist)), codepoints(artists(song.artist)));
        }
        if (!query.album.empty()) {
            weight += 0.05;
            score += 0.05 * similarity(query.album, song.album);
        }
        if (query.duration > 0 && song.duration > 0) {
            weight += 0.1;
            score += 0.1 * std::max(0.0, 1 - std::abs(query.duration - song.duration) / 10);
        }
        matches.push_back({song, score / weight});
    }
    std::stable_sort(matches.begin(), matches.end(), [](const SongMatch& a, const SongMatch& b) {
        if (a.score != b.score) return a.score > b.score;
        return !a.song.syncedLyrics.empty() && b.song.syncedLyrics.empty();
    });
    return matches;
}

std::optional<SongCandidate> automaticMatch(const SongQuery& query, const std::vector<SongMatch>& matches)
{
    const auto title = normalizeSongText(query.title);
    if (query.artist.empty() || query.duration <= 0 || g_utf8_strlen(title.c_str(), -1) < 2) return std::nullopt;
    const auto artist = artists(query.artist);
    const auto album = normalizeSongText(query.album);
    const auto same = [&](const SongCandidate& song) {
        return normalizeSongText(song.title) == title && artists(song.artist) == artist && song.duration > 0 &&
               std::abs(query.duration - song.duration) <= 3 && (query.album.empty() || album == normalizeSongText(song.album));
    };
    // LRCLIB decides when it has an exact match; NetEase albums are often
    // compilations, so they are only consulted when LRCLIB has none.
    for (const bool netEase : {false, true}) {
        std::map<std::string, std::vector<const SongMatch*>> groups;
        for (const auto& match : matches) {
            if (match.song.netEase == netEase && same(match.song)) groups[normalizeSongText(match.song.album)].push_back(&match);
        }
        if (groups.empty()) continue;
        if (groups.size() != 1) return std::nullopt;
        const auto& group = groups.begin()->second;
        const auto best = std::min_element(group.begin(), group.end(), [&](const SongMatch* a, const SongMatch* b) {
            const auto da = std::abs(query.duration - a->song.duration), db = std::abs(query.duration - b->song.duration);
            if (da != db) return da < db;
            return !a->song.syncedLyrics.empty() && b->song.syncedLyrics.empty();
        });
        auto chosen = (*best)->song;
        if (chosen.lyricsText().empty() && !chosen.instrumental) {
            // NetEase lyrics for another exact match of the same song: timed first, then the closest duration.
            const SongCandidate* donor = nullptr;
            for (const auto& match : matches) {
                const auto& song = match.song;
                if (!song.netEase || !same(song) || song.lyricsText().empty()) continue;
                const bool better = !donor || (song.syncedLyrics.empty() != donor->syncedLyrics.empty()
                                                   ? !song.syncedLyrics.empty()
                                                   : std::abs(query.duration - song.duration) < std::abs(query.duration - donor->duration));
                if (better) donor = &song;
            }
            if (donor) {
                chosen.syncedLyrics = donor->syncedLyrics;
                chosen.plainLyrics = donor->plainLyrics;
            }
        }
        return chosen;
    }
    return std::nullopt;
}

std::vector<SongCandidate> parseLrclib(const std::string& json)
{
    const auto document = parseJson(json, "LRCLIB");
    if (!document.is_array()) throw std::runtime_error("LRCLIB returned an invalid search response.");
    std::vector<SongCandidate> songs;
    std::set<long long> ids;
    std::size_t taken = 0;
    for (const auto& item : document) {
        if (taken++ == 50) break;
        if (!item.is_object()) throw std::runtime_error("LRCLIB returned an invalid candidate.");
        SongCandidate song;
        song.title = jsonText(item, "trackName");
        song.artist = jsonText(item, "artistName");
        song.album = jsonText(item, "albumName");
        song.syncedLyrics = jsonText(item, "syncedLyrics");
        song.plainLyrics = jsonText(item, "plainLyrics");
        const auto id = item.find("id");
        if (song.title.empty() || characters(song.title) > 256 || characters(song.artist) > 256 || characters(song.album) > 256 ||
            song.syncedLyrics.size() > 2 * 1024 * 1024 || song.plainLyrics.size() > 2 * 1024 * 1024 ||
            id == item.end() || !id->is_number_integer() || (id->is_number_unsigned() && id->get<unsigned long long>() > 9223372036854775807ULL) ||
            id->get<long long>() <= 0) {
            continue;
        }
        song.id = id->get<long long>();
        const auto duration = item.find("duration");
        if (duration != item.end() && duration->is_number()) {
            const double value = duration->get<double>();
            if (std::isfinite(value) && value >= 0) song.duration = value;
        }
        const auto instrumental = item.find("instrumental");
        song.instrumental = instrumental != item.end() && instrumental->is_boolean() && instrumental->get<bool>();
        if (ids.insert(song.id).second) songs.push_back(std::move(song));
    }
    if (!document.empty() && songs.empty()) throw std::runtime_error("LRCLIB returned no valid candidates.");
    return songs;
}

std::string netEaseSearchUrl(const SongQuery& query)
{
    std::string keywords = trim(query.title);
    if (!trim(query.artist).empty()) keywords += " " + trim(query.artist);
    return "https://music.163.com/api/cloudsearch/pc?type=1&offset=0&limit=20&s=" + escape(keywords);
}

std::string netEaseLyricUrl(long long id) { return "https://music.163.com/api/song/lyric?id=" + std::to_string(id) + "&lv=1"; }

namespace {
bool netEaseOk(const nlohmann::json& document)
{
    if (!document.is_object()) return false;
    const auto code = document.find("code");
    return code != document.end() && code->is_number() && code->get<double>() == 200;
}
} // namespace

// {"code":200,"result":{"songs":[{"id","name","ar":[{"name"}],"al":{"name"},"dt":milliseconds}]}}.
// A missing song list means no results; lyrics are fetched separately.
std::vector<SongCandidate> parseNetEaseSearch(const std::string& json)
{
    const auto document = parseJson(json, "NetEase Cloud Music");
    if (!netEaseOk(document)) throw std::runtime_error("NetEase Cloud Music returned an invalid search response.");
    std::vector<SongCandidate> songs;
    const auto result = document.find("result");
    if (result == document.end() || !result->is_object()) return songs;
    const auto list = result->find("songs");
    if (list == result->end() || !list->is_array()) return songs;
    std::set<long long> ids;
    std::size_t taken = 0;
    for (const auto& item : *list) {
        if (taken++ == 20) break;
        if (!item.is_object()) continue;
        SongCandidate song;
        song.netEase = true;
        song.title = trim(jsonText(item, "name"));
        if (const auto names = item.find("ar"); names != item.end() && names->is_array()) {
            for (const auto& artist : *names) {
                const auto name = artist.is_object() ? trim(jsonText(artist, "name")) : std::string();
                if (!name.empty()) song.artist += (song.artist.empty() ? "" : " / ") + name;
            }
        }
        if (const auto album = item.find("al"); album != item.end() && album->is_object()) song.album = trim(jsonText(*album, "name"));
        const auto id = item.find("id");
        if (song.title.empty() || characters(song.title) > 256 || characters(song.artist) > 256 || characters(song.album) > 256 ||
            id == item.end() || !id->is_number_integer() || (id->is_number_unsigned() && id->get<unsigned long long>() > 9223372036854775807ULL) ||
            id->get<long long>() <= 0) {
            continue;
        }
        song.id = id->get<long long>();
        if (const auto duration = item.find("dt"); duration != item.end() && duration->is_number()) {
            const double value = duration->get<double>();
            if (std::isfinite(value) && value > 0) song.duration = value / 1000;
        }
        if (ids.insert(song.id).second) songs.push_back(std::move(song));
    }
    return songs;
}

// {"code":200,"lrc":{"lyric":"..."},"nolyric":true?}. NetEase puts JSON credit lines
// ({"t":0,"c":[...]}) among the LRC lines; they are dropped. Text with at least one
// [mm:ss] line is timed, anything else is plain.
void parseNetEaseLyric(const std::string& json, SongCandidate& song)
{
    const auto document = parseJson(json, "NetEase Cloud Music");
    if (!netEaseOk(document)) throw std::runtime_error("NetEase Cloud Music returned an invalid lyric response.");
    if (const auto none = document.find("nolyric"); none != document.end() && none->is_boolean() && none->get<bool>()) {
        song.instrumental = true;
        return;
    }
    std::string raw;
    if (const auto lrc = document.find("lrc"); lrc != document.end() && lrc->is_object()) raw = jsonText(*lrc, "lyric");
    std::string text;
    std::size_t start = 0;
    while (start <= raw.size()) {
        auto end = raw.find('\n', start);
        if (end == std::string::npos) end = raw.size();
        auto line = raw.substr(start, end - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (trim(line).rfind('{', 0) != 0) text += (text.empty() ? "" : "\n") + line;
        start = end + 1;
    }
    text = trim(text);
    if (text.empty() || text.size() > 2 * 1024 * 1024) return;
    static const std::regex timed(R"((^|\n)\s*\[\d{1,3}:\d{1,2}(?:[.:]\d{1,3})?\])");
    if (std::regex_search(text, timed)) song.syncedLyrics = std::move(text);
    else song.plainLyrics = std::move(text);
}

std::optional<std::string> httpsGet(const std::string& url, std::size_t maximum, bool artwork, const Cancellation& cancel)
{
    const auto deadline = Clock::now() + std::chrono::seconds(20);
    std::string current = url;
    int redirects = 0, retries = 0;
    while (true) {
        throwIfCancelled(cancel);
        const auto target = allowed(current, artwork);
        auto response = request(target, maximum, cancel, deadline);
        const int status = response.status;
        if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
            if (++redirects > 5) throw std::runtime_error("The online service returned too many redirects.");
            const auto location = response.headers.find("location");
            if (location == response.headers.end() || location->second.empty()) {
                throw std::runtime_error("The service returned a redirect without a destination.");
            }
            GError* error = nullptr;
            gchar* resolved = g_uri_resolve_relative(current.c_str(), location->second.c_str(), G_URI_FLAGS_ENCODED, &error);
            if (!resolved) {
                if (error) g_error_free(error);
                throw std::runtime_error("The online service returned an untrusted download location.");
            }
            current = resolved;
            g_free(resolved);
            continue;
        }
        if ((status == 429 || status == 503) && retries < 2) {
            auto delay = std::chrono::milliseconds(1100 * ++retries);
            const auto retry = response.headers.find("retry-after");
            if (retry != response.headers.end() && !retry->second.empty() &&
                retry->second.find_first_not_of("0123456789") == std::string::npos && retry->second.size() < 6) {
                delay = std::max(delay, std::chrono::milliseconds(std::stoll(retry->second) * 1000));
            }
            if (delay > std::chrono::seconds(8) || Clock::now() + delay > deadline) {
                throw std::runtime_error("The online service is busy (HTTP " + std::to_string(status) + "). Please try again later.");
            }
            sleep(delay, cancel);
            continue;
        }
        if (artwork && status == 404) return std::nullopt;
        if (status < 200 || status > 299) throw std::runtime_error("The online service returned HTTP " + std::to_string(status) + ".");
        if (response.body.size() > maximum) throw std::runtime_error("The online response exceeds the download size limit.");
        return std::move(response.body);
    }
}

std::vector<SongMatch> OnlineSongLookup::search(const SongQuery& query, const Cancellation& cancel)
{
    if (trim(query.title).empty() || characters(query.title) > 256 || characters(query.artist) > 256 || characters(query.album) > 256) {
        throw std::runtime_error("Enter a song title; search fields must be at most 256 characters.");
    }
    std::string url = "https://lrclib.net/api/search?track_name=" + escape(query.title);
    if (!query.artist.empty()) url += "&artist_name=" + escape(query.artist);
    if (!query.album.empty()) url += "&album_name=" + escape(query.album);
    const auto lrclib = [&] { return parseLrclib(*httpsGet(url, 6 * 1024 * 1024, false, cancel)); };
    if (!netEase_) return rankSongs(query, lrclib());

    // Both services in parallel; either one failing still leaves the other's results.
    auto other = std::async(std::launch::async, [&] { return searchNetEase(query, cancel); });
    std::vector<SongCandidate> songs;
    std::exception_ptr failure;
    try {
        songs = lrclib();
    } catch (...) {
        failure = std::current_exception();
    }
    if (failure && cancel.cancelled()) {
        other.wait();
        std::rethrow_exception(failure);
    }
    try {
        auto found = other.get();
        songs.insert(songs.end(), std::make_move_iterator(found.begin()), std::make_move_iterator(found.end()));
    } catch (...) {
        if (cancel.cancelled()) throw;
        if (failure) std::rethrow_exception(failure);
        return rankSongs(query, songs);
    }
    if (failure && songs.empty()) std::rethrow_exception(failure);
    return rankSongs(query, songs);
}

std::string OnlineSongLookup::providers() const { return netEase_ ? "LRCLIB and NetEase Cloud Music" : "LRCLIB"; }

std::string sentTo(const SongLookup& lookup)
{
    return lookup.providers() == "LRCLIB" ? "LRCLIB" : "LRCLIB (title and artist also to NetEase Cloud Music)";
}

// Lyrics are a request per song, so only the five best-ranked candidates get them,
// fetched in parallel. A missing lyric leaves the candidate without lyrics.
std::vector<SongCandidate> OnlineSongLookup::searchNetEase(const SongQuery& query, const Cancellation& cancel)
{
    auto songs = parseNetEaseSearch(*httpsGet(netEaseSearchUrl(query), 4 * 1024 * 1024, false, cancel));
    std::vector<long long> wanted;
    for (const auto& match : rankSongs(query, songs)) {
        if (wanted.size() == 5 || match.score < 0.5) break;
        wanted.push_back(match.song.id);
    }
    std::vector<std::pair<SongCandidate*, std::future<std::optional<std::string>>>> lyrics;
    for (auto& song : songs) {
        if (std::find(wanted.begin(), wanted.end(), song.id) == wanted.end()) continue;
        const long long id = song.id;
        lyrics.emplace_back(&song, std::async(std::launch::async, [id, &cancel] {
            return httpsGet(netEaseLyricUrl(id), 2 * 1024 * 1024 + 65536, false, cancel);
        }));
    }
    for (auto& [song, pending] : lyrics) {
        try {
            const auto lyric = pending.get();
            parseNetEaseLyric(lyric.value_or(""), *song);
        } catch (const std::exception&) {
        }
    }
    throwIfCancelled(cancel);
    return songs;
}

std::string OnlineSongLookup::cover(const SongCandidate& song, const Cancellation& cancel)
{
    if (song.artist.empty() || song.album.empty()) return {};
    const auto quote = [](const std::string& value) {
        std::string result = "\"";
        for (const char c : value) {
            if (c == '\\' || c == '"') result += '\\';
            result += c;
        }
        return result + "\"";
    };
    const std::string query = "release:" + quote(song.album) + " AND artist:" + quote(song.artist);
    std::string bytes;
    {
        std::unique_lock<std::mutex> lock(musicBrainzGate);
        struct Next {
            ~Next() { nextMusicBrainzRequest = Clock::now() + std::chrono::milliseconds(1100); }
        } next;
        const auto now = Clock::now();
        if (nextMusicBrainzRequest > now) sleep(std::chrono::duration_cast<std::chrono::milliseconds>(nextMusicBrainzRequest - now), cancel);
        bytes = *httpsGet("https://musicbrainz.org/ws/2/release/?fmt=json&limit=5&query=" + escape(query), 1024 * 1024, false, cancel);
    }
    const auto document = parseJson(bytes, "MusicBrainz");
    const auto releases = document.is_object() ? document.find("releases") : document.end();
    if (!document.is_object() || releases == document.end() || !releases->is_array()) {
        throw std::runtime_error("MusicBrainz returned an invalid release response.");
    }
    const auto album = normalizeSongText(song.album);
    const auto artist = normalizeSongText(song.artist);
    for (const auto& release : *releases) {
        if (!release.is_object() || normalizeSongText(jsonText(release, "title")) != album) continue;
        const auto id = jsonText(release, "id");
        const auto credits = release.find("artist-credit");
        if (!guid(id) || credits == release.end() || !credits->is_array()) continue;
        std::string names;
        bool first = true;
        for (const auto& credit : *credits) {
            names += (first ? "" : "; ") + (credit.is_object() ? jsonText(credit, "name") : std::string());
            first = false;
        }
        if (normalizeSongText(names) != artist) continue;
        const auto image = httpsGet("https://coverartarchive.org/release/" + id + "/front-250", 8 * 1024 * 1024, true, cancel);
        if (image) {
            validateArtwork(*image);
            return *image;
        }
    }
    return {};
}
} // namespace xplayer
