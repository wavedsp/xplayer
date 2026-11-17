#include "FileEditor.h"
#include "Library.h"
#include "Lyrics.h"
#include "Online.h"
#include "PlaybackOrder.h"
#include "Player.h"
#include "Probe.h"
#include "Tags.h"
#include "XsapLauncher.h"
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <nlohmann/json.hpp>
#include <fileref.h>
#include <tpropertymap.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iostream>
#include <set>
#include <sys/stat.h>
#include <thread>

namespace {
using namespace xplayer;
using namespace std::chrono_literals;
int assertions = 0;

void require(bool condition, const std::string& message)
{
    ++assertions;
    if (!condition) throw std::runtime_error(message);
}

template<class F> void rejects(F action, const std::string& message)
{
    bool rejected = false;
    try { action(); } catch (const std::exception&) { rejected = true; }
    require(rejected, message);
}

template<class F> void waitFor(F condition, const std::string& message, int milliseconds = 5000)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
    while (std::chrono::steady_clock::now() < deadline) {
        if (condition()) return;
        std::this_thread::sleep_for(10ms);
    }
    throw std::runtime_error(message);
}

void le(std::ostream& out, unsigned value, int bytes)
{
    for (int i = 0; i < bytes; ++i) out.put(static_cast<char>((value >> (8 * i)) & 255));
}

void fixture(const std::filesystem::path& path, int rate, int channels, int bits, bool wav, double seconds = 2)
{
    std::ofstream out(path, std::ios::binary);
    const int frames = static_cast<int>(rate * seconds);
    const unsigned size = frames * channels * (bits / 8);
    if (wav) {
        out.write("RIFF", 4); le(out, 36 + size, 4); out.write("WAVEfmt ", 8); le(out, 16, 4);
        le(out, 1, 2); le(out, channels, 2); le(out, rate, 4); le(out, rate * channels * bits / 8, 4);
        le(out, channels * bits / 8, 2); le(out, bits, 2); out.write("data", 4); le(out, size, 4);
    }
    for (int i = 0; i < frames; ++i) {
        for (int channel = 0; channel < channels; ++channel) {
            const double tone = std::sin(2 * 3.141592653589793 * (channel == 0 ? 440 : 880) * i / rate);
            const auto sample = bits == 8 ? static_cast<unsigned>(128 + tone * 80) :
                static_cast<unsigned>(static_cast<int>(tone * std::pow(2.0, bits - 2)));
            le(out, sample, bits / 8);
        }
    }
    require(out.good(), "Fixture write");
}

void libraryTests(const std::filesystem::path& root)
{
    Library library(root / "library");
    Settings settings = library.loadSettings();
    require(settings.raw.rate == 16000 && settings.raw.channels == 1 && settings.raw.bits == 16, "Raw defaults match XSap");
    Playlist list{newId(), "Listening tests", {}};
    const auto audio = root / "tone \xce\xa9 ; $(never-run).wav";
    fixture(audio, 16000, 1, 16, true);
    require(addTrack(list, audio), "Add original audio");
    require(!addTrack(list, audio.parent_path() / "." / audio.filename()), "Ignore normalized duplicate");
    rejects([&] { addTrack(list, root / "missing.wav"); }, "Missing source rejected");
    rejects([&] { addTrack(list, root / "file.exe"); }, "Unsupported extension rejected");
    list.tracks[0].title = "A title";
    library.save(list);
    settings.selected = list.id;
    settings.lastPlaylist = list.id;
    settings.lastTrack = list.tracks[0].id;
    settings.order = {list.id};
    settings.mode = Mode::Shuffle;
    settings.volume = 0.42;
    library.save(settings);
    const auto loaded = library.load(library.loadSettings());
    require(loaded.size() == 1 && loaded[0].tracks.size() == 1, "Round-trip playlists");
    require(loaded[0].tracks[0].path == audio && loaded[0].tracks[0].title == "A title", "Round-trip original path and metadata");
    require(library.loadSettings().lastTrack == settings.lastTrack && library.loadSettings().volume == 0.42, "Round-trip settings");
    auto memory = settings;
    std::string newest;
    for (std::size_t i = 0; i < Settings::maxPlaylistMemory + 5; ++i) memory.remember(newest = newId(), newId(), 1.5);
    memory.remember(list.id, list.tracks[0].id, 12.25);
    memory.remember(newest, list.tracks[0].id, -3);
    require(memory.playlistMemory.size() == Settings::maxPlaylistMemory && memory.playlistMemory[0].playlist == newest &&
            memory.playlistMemory[0].position == 0, "Playlist memory keeps 200 most recent lists and clamps positions");
    library.save(memory);
    const auto remembered = library.loadSettings();
    require(remembered.recall(list.id) && remembered.recall(list.id)->track == list.tracks[0].id &&
            remembered.recall(list.id)->position == 12.25 && remembered.playlistMemory.size() == Settings::maxPlaylistMemory,
            "Round-trip each playlist's selected file and position");
    memory.forget(list.id);
    require(!memory.recall(list.id), "Deleted playlists are forgotten");
    memory.playlistMemory[1].playlist = newest;
    rejects([&] { library.save(memory); }, "Duplicate playlist memory rejected");
    library.save(settings);
    auto invalid = settings;
    invalid.raw.bits = 20;
    rejects([&] { library.save(invalid); }, "Invalid PCM settings rejected");
    require(library.loadSettings().raw.bits == 16, "Invalid save preserves old settings");
    auto invalidList = list;
    invalidList.tracks.push_back(list.tracks[0]);
    rejects([&] { library.save(invalidList); }, "Duplicate IDs rejected");
    require(library.load(settings)[0].tracks.size() == 1, "Invalid save preserves playlist");
    const auto corrupt = library.root() / "corrupt.playlist.json";
    { std::ofstream out(corrupt); out << "{ broken"; }
    require(library.load(settings).size() == 1 && library.warnings().size() == 1, "Malformed playlist visibly reported");
    require(std::filesystem::exists(corrupt), "Malformed file preserved");
    for (int i = 0; i < 10; ++i) library.save(list);
    for (const auto& entry : std::filesystem::directory_iterator(library.root())) {
        require(entry.path().extension() == ".json", "No abandoned temporary files");
    }
    auto metadata = list;
    metadata.tracks[0].sampleRate = 16000;
    metadata.tracks[0].channels = 1;
    metadata.tracks[0].bits = 16;
    metadata.tracks[0].size = 64044;
    metadata.tracks[0].issue = "runtime only";
    library.save(metadata);
    auto viewSettings = settings;
    viewSettings.theme = 2;
    viewSettings.accent = 3;
    viewSettings.infoExpanded = false;
    viewSettings.showLyrics = false;
    viewSettings.netEaseLyrics = true;
    viewSettings.playlistWidth = 300;
    viewSettings.filePanelFraction = 0.4;
    library.save(viewSettings);
    const auto view = library.loadSettings();
    require(view.theme == 2 && view.accent == 3 && !view.infoExpanded && !view.showLyrics && view.netEaseLyrics &&
            view.playlistWidth == 300 && view.filePanelFraction == 0.4, "Round-trip appearance and layout settings");
    const auto stored = library.load(view)[0].tracks[0];
    require(stored.sampleRate == 16000 && stored.channels == 1 && stored.bits == 16 && stored.size == 64044 &&
            stored.issue.empty(), "Round-trip audio details without runtime issues");
    viewSettings.accent = 5;
    rejects([&] { library.save(viewSettings); }, "Invalid color scheme rejected");
    require(formatText("/a/b/song.flac") == "FLAC" && formatText("/a/b/noext").empty(), "Type column text");
    require(playlistSummary(list) == "1 file" && playlistSummary(Playlist{}) == "0 files", "Playlist summary text");
    Track rawTrack;
    rawTrack.path = (root / "tone.raw").string();
    { std::ofstream out(rawTrack.path, std::ios::binary); out << std::string(32000, '\0'); }
    refreshLocalMetadata(rawTrack, {16000, 1, 16});
    require(rawTrack.size == 32000 && rawTrack.sampleRate == 16000 && std::abs(rawTrack.duration - 1) < 1e-9 &&
            rawTrack.issue.empty(), "Raw details come from raw settings");
    Track probed;
    probed.path = audio.string();
    require(probeTrack(probed, settings.raw) && probed.sampleRate == 16000 && probed.channels == 1 &&
            probed.bits == 16 && std::abs(probed.duration - 2) < 0.05, "Probe reads WAV details");
    Track missing;
    missing.path = (root / "gone.wav").string();
    require(!probeTrack(missing, settings.raw) && !missing.issue.empty(), "Missing files report an issue");
    library.remove(list);
    require(std::filesystem::exists(audio), "Removing playlist never removes audio");
    { std::ofstream out(library.root() / "settings.json"); out << "{\"Volume\":2}"; }
    rejects([&] { library.loadSettings(); }, "Malformed settings are not silently replaced");
}

void formatTests(const std::filesystem::path& root)
{
    using List = std::vector<std::string>;
    require(normalizeExtensions({"MP3", ".Flac", "mp3", "", ".", "a b", "..x", ".wav"}) == List{".flac", ".mp3", ".wav"},
            "Extensions are lowercased, dotted, deduplicated, sorted and invalid ones dropped");
    require(mergeExtensions({".wav", ".mp3"}, {".MP3", "ogg"}) == List{".mp3", ".ogg", ".wav"}, "Extension lists merge");

    const FormatCapabilities current{FormatProbeVersion, "1.2.3", {".mp3", ".pcm", ".raw", ".wav"}};
    require(!needsFormatProbe(current, "1.2.3"), "Valid saved capabilities are reused");
    require(needsFormatProbe({}, "1.2.3"), "Missing capabilities are probed");
    require(needsFormatProbe({FormatProbeVersion + 1, "1.2.3", current.audioExtensions}, "1.2.3"), "Probe version change re-probes");
    require(needsFormatProbe(current, "1.2.4"), "App upgrade re-probes");
    require(needsFormatProbe({FormatProbeVersion, "1.2.3", {".mp3", ".wav"}}, "1.2.3"), "Lists without the baseline re-probe");
    require(needsFormatProbe({FormatProbeVersion, "1.2.3", {".exe", ".pcm", ".raw", ".wav"}}, "1.2.3"),
            "Extensions outside the candidates re-probe");
    require(needsFormatProbe({FormatProbeVersion, "1.2.3", {".wav", ".raw", ".pcm"}}, "1.2.3"), "Unsorted lists re-probe");

    Library library(root / "formats");
    require(library.loadSettings().formats.probeVersion == 0, "Missing settings have no capabilities");
    { std::ofstream out(library.root() / "settings.json"); out << "{\"Volume\":0.5}"; }
    require(library.loadSettings().volume == 0.5 && needsFormatProbe(library.loadSettings().formats, "1.2.3"),
            "Old settings without capabilities load and re-probe");
    { std::ofstream out(library.root() / "settings.json"); out << "{\"Volume\":0.5,\"FormatCapabilities\":{\"AudioExtensions\":5}}"; }
    require(library.loadSettings().volume == 0.5 && needsFormatProbe(library.loadSettings().formats, "1.2.3"),
            "Malformed capabilities load and re-probe");
    Settings settings;
    settings.formats = current;
    library.save(settings);
    const auto saved = library.loadSettings().formats;
    require(saved.probeVersion == current.probeVersion && saved.appVersion == current.appVersion &&
            saved.audioExtensions == current.audioExtensions && !needsFormatProbe(saved, "1.2.3"), "Capabilities round-trip");

    // The runtime list gates new files only; saved playlists with other known formats still load.
    setAudioExtensions({".mp3", ".exe"});
    require(audioExtensions() == List{".mp3", ".pcm", ".raw", ".wav"}, "Gate keeps the baseline and drops non-candidates");
    const auto opus = root / "kept.opus";
    const auto flac = root / "new.flac";
    { std::ofstream(opus) << "x"; std::ofstream(flac) << "x"; }
    Playlist list{newId(), "Formats", {}};
    rejects([&] { addTrack(list, flac); }, "Undetected extension rejected for new files");
    Track kept;
    kept.id = newId();
    kept.path = opus.string();
    list.tracks.push_back(kept);
    library.save(list);
    const auto loaded = library.load(library.loadSettings());
    require(loaded.size() == 1 && loaded[0].tracks.size() == 1 && library.warnings().empty(), "Saved tracks ignore the gate");

    // AIFF written by FFmpeg/SoX keeps its title in a NAME chunk that TagLib and GStreamer ignore.
    const auto aiff = root / "named.aiff";
    {
        std::ofstream out(aiff, std::ios::binary);
        const auto be = [&](unsigned value, int bytes) { for (int i = bytes - 1; i >= 0; --i) out.put(static_cast<char>(value >> (8 * i))); };
        const unsigned frames = 8000;
        out.write("FORM", 4); be(4 + 8 + 18 + 8 + 10 + 8 + 8 + frames * 2, 4); out.write("AIFF", 4);
        out.write("COMM", 4); be(18, 4); be(1, 2); be(frames, 4); be(16, 2);
        out.write("\x40\x0B\xFA\0\0\0\0\0\0\0", 10); // 8000 Hz as an 80-bit float.
        out.write("NAME", 4); be(9, 4); out.write("Aiff name\0", 10);
        out.write("SSND", 4); be(8 + frames * 2, 4); be(0, 4); be(0, 4);
        out << std::string(frames * 2, '\0');
    }
    require(readTags(aiff).title == "Aiff name", "AIFF NAME chunk title is read");
    Track named;
    named.path = aiff.string();
    require(probeTrack(named, {}) && named.title == "Aiff name" && std::abs(named.duration - 1) < 0.05, "AIFF probe uses the NAME title");

    const auto start = std::chrono::steady_clock::now();
    const auto detected = probeAudioExtensions();
    const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    for (const auto& ext : baselineAudioExtensions()) require(std::count(detected.begin(), detected.end(), ext) == 1, "Probe keeps " + ext);
    require(normalizeExtensions(detected) == detected, "Probe result is normalised");
    setAudioExtensions(detected);
    require(audioExtensions() == detected && isImportable(root / "X.WAV"), "Detected list is accepted as the gate");
    std::cout << "Detected audio extensions (" << detected.size() << ", " << static_cast<int>(elapsed * 1000) << " ms):";
    for (const auto& ext : detected) std::cout << ' ' << ext;
    std::cout << '\n';
    setAudioExtensions(staticAudioExtensions());
}

void lyricsTests(const std::filesystem::path& root)
{
    const auto timed = parseLyrics("[ti:Song]\n[00:02.50]Second\n[00:01.00][00:03]<00:01.20>Fir<00:01.50>st\n\n[offset:500]\n");
    require(timed.timed() && timed.lines.size() == 3, "Timed lines with repeated tags");
    require(timed.lines[0].text == "First" && std::abs(*timed.lines[0].seconds - 0.5) < 1e-9, "Offset and word tags applied");
    require(timed.lines[1].text == "Second" && timed.lines[2].text == "First", "Timed lines sorted");
    require(timed.find(0.1) == -1 && timed.find(0.5) == 0 && timed.find(2.2) == 1 && timed.find(99) == 2, "Current line lookup");
    const auto plain = parseLyrics("one\n[ar:Artist]\ntwo\n");
    require(!plain.timed() && plain.lines.size() == 2 && plain.lines[1].text == "two", "Plain lyrics fall back to text");
    rejects([] { parseLyrics("[00:99.00]bad"); }, "Invalid timestamp rejected");
    rejects([] { parseLyrics("[offset:abc]\n[00:01]x"); }, "Invalid offset rejected");
    const auto audio = root / "sung.wav";
    { std::ofstream out(root / "sung.lrc", std::ios::binary); out << "\xEF\xBB\xBF[00:01.00]Hello"; }
    const auto loaded = loadLyrics(audio);
    require(loaded.lines.size() == 1 && loaded.lines[0].text == "Hello" && loaded.warning.empty(), "UTF-8 BOM sidecar");
    { std::ofstream out(root / "sung.lrc", std::ios::binary); out << std::string("\xFF\xFE[\0" "0\0" "0\0" ":\0" "0\0" "2\0" "]\0" "H\0" "i\0", 20); }
    const auto utf16 = loadLyrics(audio);
    require(utf16.lines.size() == 1 && utf16.lines[0].text == "Hi" && *utf16.lines[0].seconds == 2, "UTF-16 sidecar");
    { std::ofstream out(root / "sung.lrc", std::ios::binary); out << "[00:aa]x"; }
    require(!loadLyrics(audio).warning.empty(), "Broken sidecar becomes a warning");
    require(loadLyrics(root / "none.wav").lines.empty(), "Missing sidecar is empty");
}

void orderTests()
{
    const std::vector<std::string> ids{"a", "b", "c", "d"};
    PlaybackOrder order(17);
    order.select("a");
    require(order.next(ids, "a", Mode::InOrder, true) == "b", "In order advances");
    require(!order.next(ids, "d", Mode::InOrder, true), "In order stops at end");
    require(order.next(ids, "d", Mode::ListLoop, true) == "a", "List loop wraps");
    require(order.next(ids, "b", Mode::RepeatOne, true) == "b", "Repeat one");
    require(!order.next(ids, "a", Mode::SingleFile, true), "Single file stops");
    require(order.next(ids, "a", Mode::SingleFile, false) == "b", "Manual next leaves single file");
    require(order.previous(ids, "a", Mode::InOrder) == "d", "Previous wraps");
    order.reset();
    order.select("a");
    std::string current = "a";
    std::set<std::string> cycle{current};
    for (int i = 0; i < 3; ++i) {
        const auto next = order.next(ids, current, Mode::Shuffle);
        require(next.has_value() && *next != current, "Shuffle does not repeat immediately");
        cycle.insert(*next);
        current = *next;
    }
    require(cycle.size() == 4, "Shuffle visits every file once");
    const auto last = current;
    const auto previous = order.previous(ids, current, Mode::Shuffle);
    require(previous && *previous != last, "Shuffle previous uses history");
    require(order.next(ids, *previous, Mode::Shuffle) == last, "Shuffle next retraces history");
    for (int i = 0; i < 40; ++i) {
        const auto next = order.next(ids, current, Mode::Random);
        require(next && *next != current, "Random avoids immediate repeat");
        current = *next;
    }
    require(!order.next({}, "", Mode::InOrder), "Empty playlist");
    require(order.next({"a"}, "a", Mode::Shuffle) == "a", "Single-entry shuffle");
}

void launcherTests(const std::filesystem::path& root)
{
    const auto audio = root / "tone \xce\xa9 ; $(never-run).wav";
    const auto script = root / "fake xsap";
    const auto capture = root / "arguments.txt";
    { std::ofstream out(script); out << "#!/bin/sh\nprintf '%s\\n' \"$@\" > '" << capture.string() << "'\n"; }
    ::chmod(script.c_str(), 0700);
    require(findXsap(script.string(), root / "xplayer") == script, "Configured executable");
    const auto args = xsapArguments(script.string(), audio);
    require(args.size() == 3 && args[1] == "--" && args[2] == audio, "Original path is one argument after option terminator");
    launchXsap(script.string(), audio);
    waitFor([&] { return std::filesystem::exists(capture) && std::filesystem::file_size(capture) > 0; }, "Launcher did not execute");
    std::ifstream input(capture);
    std::string terminator, captured;
    std::getline(input, terminator);
    std::getline(input, captured);
    require(terminator == "--" && captured == audio, "Unicode, spaces and shell metacharacters preserved");
    rejects([&] { findXsap((root / "missing-xsap").string(), root / "xplayer"); }, "Configured missing XSap rejected");
    rejects([&] { xsapArguments(script.string(), root / "missing.wav"); }, "Missing analysis file rejected");
    const auto sibling = root / "development" / "xsap" / "build" / "xsap";
    std::filesystem::create_directories(sibling.parent_path());
    std::filesystem::copy_file(script, sibling);
    ::chmod(sibling.c_str(), 0700);
    const auto app = root / "development" / "xplayer" / "build" / "xplayer";
    const std::string oldPath = g_getenv("PATH") ? g_getenv("PATH") : "";
    g_setenv("PATH", "/nonexistent", TRUE);
    const auto discovered = findXsap("", app);
    g_setenv("PATH", oldPath.c_str(), TRUE);
    require(discovered == sibling, "Sibling development executable discovery");
}

void mediaTests(const std::filesystem::path& root)
{
    Player player("fakesink");
    const auto wav = root / "stereo.wav";
    fixture(wav, 48000, 2, 16, true);
    player.open(wav.string(), {}, false);
    waitFor([&] { player.poll(); return player.state() == Player::State::Paused || player.state() == Player::State::Failed; }, "WAV preroll");
    require(player.state() == Player::State::Paused, "WAV decoder opened: " + player.error());
    require(std::abs(player.duration() - 2) < .02, "WAV duration");
    player.play();
    waitFor([&] { player.poll(); return player.position() > .10; }, "WAV playback progress");
    player.pause();
    waitFor([&] { player.poll(); return player.state() == Player::State::Paused; }, "WAV pause");
    const auto paused = player.position();
    std::this_thread::sleep_for(100ms);
    require(std::abs(player.position() - paused) < .03, "Pause holds position");
    player.seek(1.2);
    waitFor([&] { player.poll(); return std::abs(player.position() - 1.2) < .05; }, "Accurate WAV seek");
    player.setVolume(.3);
    rejects([&] { player.setVolume(2); }, "Volume range enforced");
    player.stop();
    waitFor([&] { player.poll(); return player.position() < .05; }, "Stop returns to zero");
    player.play();
    player.seek(1.85);
    waitFor([&] { player.poll(); return player.state() == Player::State::Ended; }, "End of stream");
    player.play();
    waitFor([&] { player.poll(); return player.state() == Player::State::Playing && player.position() < 1; }, "Replay after EOS");
    for (int bits : {8, 16, 24, 32}) {
        for (int channels : {1, 2}) {
            const auto raw = root / ("raw-" + std::to_string(bits) + "-" + std::to_string(channels) + ".pcm");
            fixture(raw, 16000, channels, bits, false, .3);
            player.open(raw.string(), {16000, channels, bits});
            waitFor([&] { player.poll(); return player.state() == Player::State::Playing || player.state() == Player::State::Failed; }, "Raw playback");
            require(player.state() == Player::State::Playing, "Raw format supported: " + player.error());
            require(std::abs(player.duration() - .3) < .02, "Raw duration uses frame size and rate");
            player.seek(.2);
            waitFor([&] { player.poll(); return player.state() == Player::State::Ended; }, "Raw EOS after seek");
        }
    }
    const auto large = root / "large-sparse.raw";
    { std::ofstream out(large, std::ios::binary); out.put(0); }
    constexpr std::uintmax_t largeSize = (std::uintmax_t{1} << 32) + 32000;
    std::filesystem::resize_file(large, largeSize);
    player.open(large.string(), {}, false);
    waitFor([&] { player.poll(); return player.state() == Player::State::Paused || player.state() == Player::State::Failed; }, "Large raw preroll");
    require(player.state() == Player::State::Paused, "Raw over 4 GB opens without loading the whole file");
    require(std::abs(player.duration() - static_cast<double>(largeSize) / 32000) < .02, "64-bit raw duration");
    const auto nearEnd = player.duration() - .25;
    player.seek(nearEnd);
    waitFor([&] { player.poll(); return std::abs(player.position() - nearEnd) < .05; }, "64-bit raw seek");
    player.close();
    std::filesystem::remove(large);
    for (const auto& codec : {std::make_pair("mp3", "lamemp3enc"), {"wma", "avenc_wmav2 ! avmux_asf"}, {"flac", "flacenc"}}) {
        const auto output = root / (std::string("encoded.") + codec.first);
        const auto pipelineText = std::string("audiotestsrc num-buffers=20 ! audioconvert ! audioresample ! ") +
                                  codec.second + " ! filesink location=\"" + output.string() + "\"";
        GError* error = nullptr;
        auto* pipeline = gst_parse_launch(pipelineText.c_str(), &error);
        const auto message = error ? std::string(error->message) : "";
        g_clear_error(&error);
        require(pipeline != nullptr && message.empty(), "Codec fixture pipeline: " + message);
        gst_element_set_state(pipeline, GST_STATE_PLAYING);
        auto* bus = gst_element_get_bus(pipeline);
        auto* finished = gst_bus_timed_pop_filtered(bus, 5 * GST_SECOND,
            static_cast<GstMessageType>(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));
        require(finished && GST_MESSAGE_TYPE(finished) == GST_MESSAGE_EOS, "Encode codec fixture");
        gst_message_unref(finished);
        gst_object_unref(bus);
        gst_element_set_state(pipeline, GST_STATE_NULL);
        gst_object_unref(pipeline);
        player.open(output.string(), {});
        waitFor([&] { player.poll(); return player.state() == Player::State::Playing || player.state() == Player::State::Failed; }, "Encoded playback");
        require(player.state() == Player::State::Playing, std::string(codec.first) + " decoder: " + player.error());
        waitFor([&] { player.poll(); return player.state() == Player::State::Ended || player.state() == Player::State::Failed; }, "Encoded EOS");
        require(player.state() == Player::State::Ended, "Encoded file completed");
    }
    const auto bad = root / "broken.wav";
    { std::ofstream out(bad); out << "not an audio file"; }
    player.open(bad.string(), {});
    waitFor([&] { player.poll(); return player.state() == Player::State::Failed; }, "Invalid audio must report a failure");
    require(!player.error().empty(), "Playback error is visible");
    rejects([&] { player.open((root / "missing.wav").string(), {}); }, "Missing playback file");
    player.close();
    require(player.state() == Player::State::Closed, "Close releases pipeline");
}

std::string image(int width, int height, const char* type)
{
    GdkPixbuf* pixbuf = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, width, height);
    gdk_pixbuf_fill(pixbuf, 0x3366ccff);
    gchar* buffer = nullptr;
    gsize size = 0;
    const bool saved = gdk_pixbuf_save_to_buffer(pixbuf, &buffer, &size, type, nullptr, nullptr);
    g_object_unref(pixbuf);
    require(saved, "Encode artwork fixture");
    std::string bytes(buffer, size);
    g_free(buffer);
    return bytes;
}

std::string slurp(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void tagTests(const std::filesystem::path& root)
{
    const auto png = image(32, 24, "png");
    const auto jpeg = image(40, 40, "jpeg");
    validateArtwork(png);
    validateArtwork(jpeg);
    rejects([] { validateArtwork("not an image"); }, "Non-image artwork rejected");
    rejects([] { validateArtwork(image(4097, 2, "png")); }, "Oversized artwork rejected");
    rejects([&] { validateArtwork(png.substr(0, png.size() / 2)); }, "Truncated artwork rejected");
    {
        const auto wide = decodeArtwork(image(400, 200, "png"), 50);
        require(wide.width == 50 && wide.height == 50 && wide.stride == 150 && !wide.alpha &&
                wide.pixels.size() == 50u * 150u && static_cast<unsigned char>(wide.pixels[2]) == 0xcc,
                "Artwork decoded as a scaled centre square");
        const auto small = decodeArtwork(png, 512);
        require(small.width == 24 && small.height == 24, "Small artwork is cropped, not enlarged");
        rejects([] { decodeArtwork(image(4097, 2, "png"), 64); }, "Oversized display artwork rejected");
        rejects([] { decodeArtwork("not an image", 64); }, "Undecodable display artwork rejected");
    }

    for (const char* name : {"encoded.mp3", "encoded.wma", "encoded.flac"}) {
        const auto audio = root / name;
        MetadataEdit edit;
        edit.title = "标题 Title";
        edit.artist = "Artist ünicode";
        edit.album = "Album";
        edit.artwork = png;
        std::vector<EditedFile> saved;
        applyFileEdit({audio}, edit, [&](const auto& files) { saved = files; });
        const auto tags = readTags(audio);
        require(saved.size() == 1 && saved[0].filePath == audio.string() && saved[0].size == std::filesystem::file_size(audio),
                std::string("Edited file reported: ") + name);
        require(tags.title == "标题 Title" && tags.artist == "Artist ünicode" && tags.album == "Album" && tags.hasPicture,
                std::string("Tags round-trip: ") + name);
        require(readArtwork(audio) == png, std::string("Artwork round-trip: ") + name);
        const auto before = slurp(audio);
        MetadataEdit again;
        again.artwork = jpeg;
        rejects([&] { applyFileEdit({audio}, again, {}); }, std::string("Existing artwork needs replacement: ") + name);
        require(slurp(audio) == before, std::string("Rejected artwork leaves the file unchanged: ") + name);
        again.replaceArtwork = true;
        applyFileEdit({audio}, again, {});
        require(readArtwork(audio) == jpeg && readTags(audio).title == "标题 Title", std::string("Artwork replaced: ") + name);
    }
    {
        TagLib::FileRef file((root / "encoded.flac").c_str());
        auto properties = file.file()->properties();
        properties.replace("LYRICS", TagLib::StringList(TagLib::String("[00:01.00]Embedded line", TagLib::String::UTF8)));
        file.file()->setProperties(properties);
        require(file.save(), "Write embedded lyrics fixture");
    }
    const auto embedded = loadLyrics(root / "encoded.flac");
    require(embedded.source == "Embedded lyrics" && embedded.lines.size() == 1 && embedded.lines[0].text == "Embedded line",
            "Embedded lyrics fallback");

    const auto wav = root / "tagged.wav";
    fixture(wav, 16000, 1, 16, true, .2);
    const auto mode = std::filesystem::perms::owner_read | std::filesystem::perms::owner_write | std::filesystem::perms::owner_exec |
                      std::filesystem::perms::group_read | std::filesystem::perms::others_read;
    std::filesystem::permissions(wav, mode);
    MetadataEdit wavEdit;
    wavEdit.title = "Grüße";
    wavEdit.artist = "Wav artist";
    wavEdit.album = "Wav album";
    applyFileEdit({wav}, wavEdit, {});
    const auto wavTags = readTags(wav);
    require(wavTags.title == "Grüße" && wavTags.artist == "Wav artist" && wavTags.album == "Wav album", "WAV tags round-trip");
    require(std::filesystem::status(wav).permissions() == mode, "Edited file keeps its permissions");
    Track probed;
    probed.path = wav.string();
    require(probeTrack(probed, RawFormat{}) && probed.sampleRate == 16000, "Tagged WAV still probes");

    const auto song = root / "song.wav";
    fixture(song, 8000, 1, 16, true, .1);
    { std::ofstream out(root / "song.lrc"); out << "[00:00.50]Sidecar"; }
    MetadataEdit rename;
    rename.fileName = "Renamed ü";
    std::vector<EditedFile> renamed;
    applyFileEdit({song}, rename, [&](const auto& files) { renamed = files; });
    const auto target = root / "Renamed ü.wav";
    require(renamed.size() == 1 && renamed[0].originalPath == song.string() && renamed[0].filePath == target.string(), "Rename reported");
    require(std::filesystem::exists(target) && !std::filesystem::exists(song), "Audio renamed");
    require(std::filesystem::exists(root / "Renamed ü.lrc") && !std::filesystem::exists(root / "song.lrc"), "Sidecar renamed with audio");

    fixture(song, 8000, 1, 16, true, .1);
    rejects([&] { applyFileEdit({song}, rename, {}); }, "Rename onto an existing file rejected");
    MetadataEdit lyrics;
    lyrics.lyrics = "[00:01.00]New lyrics";
    rejects([&] { applyFileEdit({target}, lyrics, {}); }, "Existing lyrics need replacement");
    lyrics.replaceLyrics = true;
    applyFileEdit({target}, lyrics, {});
    require(slurp(root / "Renamed ü.lrc") == "[00:01.00]New lyrics", "Lyrics replaced");
    lyrics.lyrics = "[00:99.00]bad";
    rejects([&] { applyFileEdit({target}, lyrics, {}); }, "Malformed lyrics rejected");

    const auto original = slurp(wav);
    MetadataEdit rollback;
    rollback.fileName = "rolled";
    rollback.title = "Never kept";
    bool failed = false;
    try {
        applyFileEdit({wav}, rollback, [](const auto&) { throw std::runtime_error("playlist save failed"); });
    } catch (const std::exception& failure) {
        failed = std::string(failure.what()).rfind("No file edits were kept.", 0) == 0;
    }
    require(failed && std::filesystem::exists(wav) && !std::filesystem::exists(root / "rolled.wav") && slurp(wav) == original,
            "Failed reference save rolls back the rename and tags");

    MetadataEdit title;
    title.title = "x";
    rejects([&] { applyFileEdit({wav, target}, title, {}); }, "Title is single-file only");
    const auto raw = root / "tag.raw";
    fixture(raw, 16000, 1, 16, false, .1);
    rejects([&] { applyFileEdit({raw}, title, {}); }, "RAW files have no tags");
    for (const char* name : {"a/b", " lead", "trail.", "..", ""}) {
        MetadataEdit invalid;
        invalid.fileName = name;
        rejects([&] { applyFileEdit({wav}, invalid, {}); }, std::string("Invalid file name rejected: ") + name);
    }
    rejects([&] { applyFileEdit({wav}, MetadataEdit{}, {}); }, "Empty edit rejected");
    MetadataEdit rawName;
    rawName.fileName = "raw renamed";
    applyFileEdit({raw}, rawName, {});
    require(std::filesystem::exists(root / "raw renamed.raw"), "RAW files can be renamed");
    for (const auto& entry : std::filesystem::directory_iterator(root)) {
        require(entry.path().filename().string().find(".xplayer-") == std::string::npos, "No abandoned edit files");
    }
}

void onlineTests()
{
    require(normalizeSongText("Ｈｅｌｌｏ, World! 2") == "helloworld2" && normalizeSongText("Ünïcödé") == "ünïcödé",
            "Song text normalization");
    Track track;
    track.path = "/music/01 - Some Artist - Song Name.mp3";
    track.duration = 200;
    auto query = SongQuery::fromTrack(track);
    require(query.title == "Song Name" && query.artist == "Some Artist", "Query from file name");
    track.title = " Tagged ";
    require(SongQuery::fromTrack(track).title == "Tagged" && SongQuery::fromTrack(track).artist.empty(), "Query prefers tags");

    const auto songs = parseLrclib(R"([
        {"id": 1, "trackName": "Song Name", "artistName": "Some Artist", "albumName": "First", "duration": 200, "syncedLyrics": "[00:01.00]a", "plainLyrics": "a"},
        {"id": 2, "trackName": "Song Name", "artistName": "Some Artist", "albumName": "First", "duration": 199, "plainLyrics": "b"},
        {"id": 1, "trackName": "Duplicate", "artistName": "x"},
        {"id": 3, "trackName": "Other", "artistName": "Someone", "albumName": "", "duration": 30, "instrumental": true},
        {"id": -4, "trackName": "Negative"},
        {"id": 5, "trackName": ""},
        {"id": 6.5, "trackName": "Fractional"}])");
    require(songs.size() == 3 && songs[0].id == 1 && songs[2].instrumental && songs[1].lyricsText() == "b", "LRCLIB parsing");
    require(parseLrclib("[]").empty(), "Empty LRCLIB result");
    rejects([] { parseLrclib(R"([{"id": 7, "trackName": ""}])"); }, "No valid LRCLIB candidates rejected");
    rejects([] { parseLrclib("{}"); }, "Non-array LRCLIB response rejected");
    rejects([] { parseLrclib("[1]"); }, "Invalid LRCLIB candidate rejected");

    const auto ranked = rankSongs(query, songs);
    require(ranked.size() == 3 && ranked[0].song.id == 1 && ranked[2].song.id == 3 && ranked[0].score > .95, "Ranking");
    require(ranked[0].description().rfind("100% match score  |  Song Name  /  Some Artist  /  First  /  ", 0) == 0 &&
            ranked[0].description().find("[timed lyrics]") != std::string::npos, "Match description");
    const auto automatic = automaticMatch(query, ranked);
    require(automatic && automatic->id == 1, "Automatic match picks the closest duration");
    auto ambiguous = songs;
    ambiguous[1].album = "Second";
    require(!automaticMatch(query, rankSongs(query, ambiguous)), "Different albums are ambiguous");
    auto noArtist = query;
    noArtist.artist.clear();
    require(!automaticMatch(noArtist, ranked), "Automatic match needs an artist");
    auto reordered = query;
    ambiguous = songs;
    ambiguous[0].artist = "Other & Some Artist";
    reordered.artist = "Some Artist; Other";
    require(automaticMatch(reordered, rankSongs(reordered, ambiguous))->id == 1, "Artist lists compare in any order");

    require(netEaseSearchUrl({" Song Name ", " A & B ", "Secret Album", 200}) ==
                "https://music.163.com/api/cloudsearch/pc?type=1&offset=0&limit=20&s=Song%20Name%20A%20%26%20B" &&
            netEaseLyricUrl(42) == "https://music.163.com/api/song/lyric?id=42&lv=1", "NetEase URLs send only title and artist");
    const auto netEase = parseNetEaseSearch(R"({"code": 200, "result": {"songs": [
        {"id": 11, "name": "Song Name", "ar": [{"name": "Some Artist"}, {"name": "Guest"}], "al": {"name": "Hits"}, "dt": 201000},
        {"id": 11, "name": "Duplicate"},
        {"id": 0, "name": "Zero"},
        {"id": 12.5, "name": "Fractional"},
        {"id": 13, "name": ""},
        "bad",
        {"id": 14, "name": "Other", "dt": 0}]}})");
    require(netEase.size() == 2 && netEase[0].id == 11 && netEase[0].artist == "Some Artist / Guest" && netEase[0].album == "Hits" &&
            netEase[0].duration == 201 && netEase[0].netEase && netEase[1].duration == 0, "NetEase search parsing");
    require(parseNetEaseSearch(R"({"code": 200, "result": {}})").empty() && parseNetEaseSearch(R"({"code": 200})").empty(),
            "Empty NetEase result");
    rejects([] { parseNetEaseSearch(R"({"code": 400})"); }, "NetEase error code rejected");
    rejects([] { parseNetEaseSearch("[]"); }, "Non-object NetEase response rejected");
    SongCandidate lyric;
    parseNetEaseLyric("{\"code\": 200, \"lrc\": {\"lyric\": \"{\\\"t\\\":0,\\\"c\\\":[]}\\r\\n[00:01.00]a\\r\\n[00:02.50]b\\n\"}}", lyric);
    require(lyric.syncedLyrics == "[00:01.00]a\n[00:02.50]b" && lyric.plainLyrics.empty(), "NetEase timed lyric, credits dropped");
    SongCandidate plain;
    parseNetEaseLyric(R"({"code": 200, "lrc": {"lyric": "line one\nline two"}})", plain);
    require(plain.plainLyrics == "line one\nline two" && plain.syncedLyrics.empty(), "NetEase plain lyric");
    SongCandidate none;
    parseNetEaseLyric(R"({"code": 200, "nolyric": true})", none);
    require(none.instrumental && none.lyricsText().empty(), "NetEase instrumental");
    rejects([] { SongCandidate song; parseNetEaseLyric(R"({"code": 404})", song); }, "NetEase lyric error rejected");
    require(netEase[0].description().find("[NetEase]") != std::string::npos && songs[0].description().find("NetEase") == std::string::npos,
            "NetEase source is shown");
    require(OnlineSongLookup().providers() == "LRCLIB" && OnlineSongLookup(true).providers() == "LRCLIB and NetEase Cloud Music" &&
            sentTo(OnlineSongLookup()) == "LRCLIB" &&
            sentTo(OnlineSongLookup(true)) == "LRCLIB (title and artist also to NetEase Cloud Music)", "Lookup providers");

    // LRCLIB decides; NetEase is used only when LRCLIB has no exact match, and lends lyrics.
    SongCandidate lrclibSong = songs[1];
    lrclibSong.plainLyrics.clear();
    SongCandidate neteaseSong;
    neteaseSong.id = 21;
    neteaseSong.netEase = true;
    neteaseSong.title = "Song Name";
    neteaseSong.artist = "Some Artist";
    neteaseSong.album = "Compilation";
    neteaseSong.duration = 200;
    neteaseSong.syncedLyrics = "[00:01.00]n";
    auto mixed = rankSongs(query, {lrclibSong, neteaseSong});
    auto chosen = automaticMatch(query, mixed);
    require(chosen && chosen->id == 2 && !chosen->netEase && chosen->syncedLyrics == "[00:01.00]n",
            "LRCLIB match borrows NetEase lyrics despite another album");
    require(automaticMatch(query, rankSongs(query, {neteaseSong}))->id == 21, "NetEase match used when LRCLIB has none");
    auto otherAlbum = neteaseSong;
    otherAlbum.id = 22;
    otherAlbum.album = "Live";
    require(!automaticMatch(query, rankSongs(query, {neteaseSong, otherAlbum})), "Different NetEase albums are ambiguous");
    auto lrclibLyrics = songs[0];
    lrclibLyrics.id = 9;
    lrclibLyrics.duration = 202;
    auto lrclibOnly = rankSongs(query, {lrclibSong, lrclibLyrics});
    require(automaticMatch(query, lrclibOnly)->lyricsText().empty(), "LRCLIB songs never lend lyrics");
    Cancellation cancel;
    for (const char* url : {"http://lrclib.net/api/search", "https://lrclib.net:8443/x", "https://user@lrclib.net/x",
                            "https://example.com/x", "https://coverartarchive.org/x", "https://evilarchive.org/x"}) {
        rejects([&] { httpsGet(url, 1024, false, cancel); }, std::string("Untrusted URL rejected: ") + url);
    }
    rejects([&] { httpsGet("https://evilarchive.org/x", 1024, true, cancel); }, "Archive suffix must be a subdomain");
    rejects([&] { httpsGet("https://music.163.com/x", 1024, true, cancel); }, "NetEase is not an artwork host");
    cancel.cancel();
    rejects([&] { httpsGet("https://lrclib.net/api/search?q=x", 1024, false, cancel); }, "Cancelled lookup stops");
    if (g_getenv("XPLAYER_ONLINE_TESTS")) {
        Cancellation live;
        OnlineSongLookup lookup;
        const auto found = lookup.search({"Yesterday", "The Beatles", "", 125}, live);
        require(!found.empty() && !found[0].song.lyricsText().empty(), "Live LRCLIB search");
        SongCandidate cover;
        cover.artist = "The Beatles";
        cover.album = "Help!";
        require(!lookup.cover(cover, live).empty(), "Live cover lookup");
        std::cout << "PASS: live LRCLIB and MusicBrainz/Cover Art Archive lookup\n";
        const auto chinese = OnlineSongLookup(true).search({"晴天", "周杰伦", "", 269}, live);
        require(std::any_of(chinese.begin(), chinese.end(), [](const SongMatch& match) {
            return match.song.netEase && !match.song.syncedLyrics.empty();
        }), "Live NetEase search");
        std::cout << "PASS: live NetEase Cloud Music lookup\n";
    }
}
}

int main()
{
    GError* error = nullptr;
    char* temporary = g_dir_make_tmp("xplayer-tests-XXXXXX", &error);
    if (!temporary) {
        std::cerr << error->message << '\n';
        g_error_free(error);
        return 1;
    }
    const std::filesystem::path root(temporary);
    g_free(temporary);
    try {
        libraryTests(root);
        std::cout << "PASS: library persistence, validation and original-file safety\n";
        formatTests(root);
        std::cout << "PASS: format detection, capability persistence and import gate\n";
        lyricsTests(root);
        std::cout << "PASS: LRC lyrics parsing, timing and sidecar encodings\n";
        orderTests();
        std::cout << "PASS: six playback modes and navigation history\n";
        launcherTests(root);
        std::cout << "PASS: XSap executable discovery and original Unicode path handoff\n";
        mediaTests(root);
        std::cout << "PASS: WAV, all raw formats, MP3/WMA/FLAC, seeking, pause, EOS and errors\n";
        tagTests(root);
        std::cout << "PASS: TagLib tags, artwork, embedded lyrics and transactional file edits\n";
        onlineTests();
        std::cout << "PASS: song matching, LRCLIB parsing and online URL allowlist\n";
        std::cout << assertions << " assertions passed\n";
        std::filesystem::remove_all(root);
        return 0;
    } catch (const std::exception& failure) {
        std::cerr << "FAIL: " << failure.what() << "\nArtifacts: " << root << '\n';
        return 1;
    }
}
