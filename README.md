# XPlayer

XPlayer is the native Ubuntu playlist player in the WaveDSP audio pair:
**XPlayer + XSap** corresponds to **WPlayer + WinSap** on Windows. It uses C++17,
gtkmm 4 and GStreamer, not WPF, Wine or the Windows audio engine.

## Build on Ubuntu 24.04 or later

GStreamer is an external dependency installed through Ubuntu's package manager.
The application does not download codecs, contact media services, or convert
files on startup. Online song lookup runs only when you request it (see
[Artwork, tag editing and online lookup](#artwork-tag-editing-and-online-lookup)).

```sh
sudo apt update
sudo apt install build-essential cmake pkg-config libgtkmm-4.0-dev \
    nlohmann-json3-dev librsvg2-common libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev \
    gstreamer1.0-plugins-base gstreamer1.0-plugins-good \
    gstreamer1.0-plugins-ugly gstreamer1.0-libav
# Ubuntu 24.10 or later only: use the system TagLib 2
sudo apt install libtag-dev
./build.sh
./build/xplayer
```

`build.sh` configures, builds and runs the tests. `--clean` starts from scratch,
`--no-test` skips the tests, `--install` also installs, and `-D` options are
passed on to CMake. The same by hand:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

XPlayer builds with gtkmm 4.10 or later, including Ubuntu 24.04's gtkmm 4.10.

TagLib 2 (`libtag-dev`, Ubuntu 24.10 or later) reads and writes tags, artwork and
embedded lyrics. Ubuntu 24.04 has no `libtag-dev` (its `libtag1-dev` is TagLib 1,
which XPlayer does not use), so skip that package there. When CMake cannot find
TagLib 2 it downloads and builds a private static copy of TagLib 2.2.1 (this needs
network access once); install `libtag-dev` and reconfigure to use the system
library instead. While building that copy, TagLib may print
`Could not find utf8cpp (missing: utf8cpp_INCLUDE_DIR)`; this is harmless because
TagLib then uses its bundled utf8cpp (install `libutfcpp-dev` to silence it).

The `-dev` packages, compiler, CMake, pkg-config and JSON headers are build-time
dependencies. Runtime systems need `libgtkmm-4.0-0`, `librsvg2-common` (SVG image
loading), `libtag2` when built against the system TagLib, `libgstreamer1.0-0` and the
GStreamer plugin packages above. Ubuntu normally supplies the desktop audio
service; XPlayer uses GStreamer's automatic audio sink. Decoder and audio-device
failures are reported, not silently skipped.

Install the desktop launcher and icon with:

```sh
sudo cmake --install build
```

Or install for the current user only (no sudo; `~/.local/bin` must be on `PATH`):

```sh
cmake --install build --prefix ~/.local
update-desktop-database ~/.local/share/applications
gtk-update-icon-cache -f -t ~/.local/share/icons/hicolor
```

The install step refreshes the hicolor icon theme and the desktop database itself,
so a new launcher icon appears without logging out.

The default library runs with application id `org.tianwang.xplayer`, matching the
desktop file, so the shell shows the XPlayer icon for its window. Instances started
with `--library` use a separate id and do not share the launcher icon.

Build and install the sibling XSap separately, following its README. Both CMake
projects install executables into the installation prefix's `bin` directory.
There is no combined Debian package or self-contained binary bundle yet.

## Listening and playlists

The layout follows WPlayer: a File/Playback/Options/Help menu bar, playlists on
the left, the file table (#, File name, Title, Artist, Length, Album, Type) at
the top right, a collapsible file-information panel with sidecar `.lrc` lyrics
below it, the transport bar, and a status bar showing the raw PCM format. The
splitter positions and the information panel state are remembered.

Create playlists with the New playlist dialog (name plus files added with the
picker or by drag and drop); rename or delete them from each playlist's options
menu. Add files with Ctrl+O, the + button or by dropping files on the list.
Right-click a file (or press Menu / Shift+F10) to play it, open it in XSap, show
it in the file manager, move it up/down or remove the selected files. Shortcuts:
Space play/pause, Ctrl+N new playlist, Ctrl+Left/Right previous/next track and
Delete removes the selected files, Alt+X exits. Double-click a track to play it. Play/Pause controls the current track even when browsing a
different selection; when no track is open, Play starts the selected track.
Removing an entry or deleting a playlist never deletes the audio file.

Help > Help Topics (F1) opens a scrollable guide to the window, playback modes,
file properties, lyrics and online lookup, appearance and shortcut keys (Esc
closes it); Help > About shows the version, copyright and author, in the same layout as
the Windows and macOS About boxes and xmdv.

Toolbar and transport buttons use scalable SVG icons embedded in the executable,
with tooltips and accessible names, rounded panels and a highlighted
Play/Pause control. WPlayer uses Windows icon-font glyphs rather than portable
button artwork; XPlayer uses native vector equivalents without requiring that
font or an installed desktop icon theme. Add files supports multiple selections;
with no playlist it opens the New playlist dialog. Files passed on the command
line create a Default playlist when the library is empty. Duplicate paths are
ignored. Options also selects a Follow system/Light/Dark theme and a Blue, Green,
Red, Purple or Grey color scheme.

Playback supports pause, stop, seeking, five-second navigation, previous/next
and volume. The six modes are In order, List loop, Shuffle, Random, One file
loop and One file only. Shuffle visits each track once per cycle; Random avoids
immediate repeats when possible. Previous/next retain listening history in the
random modes. Manual next leaves a single-file mode; automatic end-of-file
honors it. Browsing a different playlist does not replace the playing queue.

WAV, RAW and PCM are always supported. On first run XPlayer checks the
GStreamer registry (no pipelines are built) and TagLib for MP3, WMA, FLAC, OGG,
OGA, OPUS, M4A, AIFF/AIF, APE, WV and MPC: an extension is accepted when a
demuxer/parser and a decoder for it are installed and TagLib can read its tags.
AIFF titles and artists are read from ID3, or else from the AIFF NAME and AUTH
chunks; edits are written as ID3.
The result is saved as `FormatCapabilities` in `settings.json` and gates the Add
files dialog, drag and drop and the command line; it is re-detected after an
upgrade or with Options > Detect Supported Formats. If detection fails, the
previous fixed list (WAV, RAW, PCM, MP3, WMA, FLAC, OGG and M4A) is used.
Files already in a playlist always load; an undecodable one reports an error
when played. Files are streamed rather than
loaded into memory. Raw PCM supports files over 4 GB and 64-bit seeking.
Options selects 8000-192000 Hz, mono/stereo, and 8/16/24/32-bit integer raw PCM.
8-bit PCM is unsigned; other depths are signed little-endian. Stereo is
interleaved. Defaults are 16000 Hz, mono, signed 16-bit, matching XSap.
Changing raw format updates raw file details and reopens an open raw track.

Embedded-format files use their own format, not the raw settings. Playback
uses conversion/resampling as required by the output device and is not
guaranteed bit-perfect. No temporary decoded audio files are created. Format,
channels, bit depth, duration and embedded tags are read with GStreamer's
discoverer when files are added (and refreshed when a track first plays).

Lyrics come from a `.lrc` file beside the audio file (UTF-8 or UTF-16), or else
from lyrics embedded in the file's tags. Timed
lines, multiple timestamps per line, `[offset:]` and word timing tags are
supported; the current line is highlighted during playback. Untimed lyrics are
shown as plain text. Options > Show lyrics hides the lyrics panel.

Lyrics appear beside the four information lines once the information panel has
room for both: 560 pixels for the information lines and at least 320 for the
lyrics (about 924 pixels including padding and the gap). Wider panels split
evenly between the two. Below that width the lyrics appear underneath, as before.

Files passed on the command line are added without autoplay. Launching again
forwards those files to the existing XPlayer window:

```sh
./build/xplayer -- "/path/to/audio file.wav"
./build/xplayer --library "/path/to/separate-library" -- "/path/to/test.raw"
```

Libraries are stored under `$XDG_DATA_HOME/xplayer` (normally
`~/.local/share/xplayer`), or in the explicitly selected `--library` directory.
Each list is a `<uuid-without-hyphens>.playlist.json`; `settings.json` stores
preferences and the last successfully played track. Startup restores that
selection without autoplay. `settings.json` also remembers each playlist's
selected file and playback position (the 200 most recently used playlists):
switching to another list and back reselects that list's file rather than the
first one, and playing the remembered file resumes where it was left. Stop
resets the position. Playlist JSON uses WPlayer's `Id`, `Name`, `Tracks`
and track property names, but Windows source paths need changing to actual Linux
paths before sharing a library. Settings are platform-specific.

Saves use same-directory temporary files, file synchronization and atomic
replacement. Invalid playlists are reported and preserved, not overwritten;
invalid settings prevent startup with an explicit diagnostic so the original
can be repaired. Errors are shown in the status line and written to stderr.

## Artwork, tag editing and online lookup

The information panel shows the file's embedded front cover (or its first
picture) as a square beside the file details. Images over 8 MiB or 4096 pixels
are not shown.

The pencil button above the file table, or *Edit file properties...* in the file
context menu, edits the selected files. Check only the fields to change: a single
file can be renamed (its `.lrc` sidecar follows) and have its title changed;
artist and album apply to every selected file. RAW/PCM files have no tags, so only
their name can be changed. Edits are written to the audio files, and every
playlist referring to them is updated. Saving stops the track if it is open.

*Fetch property...* looks up the selected file on [LRCLIB](https://lrclib.net)
and lets you review candidate titles, artists, albums and lyrics before saving.
It can save the chosen lyrics as an `.lrc` sidecar and fetch an album picture
from MusicBrainz / Cover Art Archive. The refresh button above the file table
fetches a whole playlist, saving only unambiguous exact matches (title and artist,
duration within 3 seconds, matching known album) and never replacing existing
lyrics or artwork or renaming files.

Lookups send only song title, artist and album over HTTPS to `lrclib.net`,
`musicbrainz.org` and `coverartarchive.org`; no audio or file paths are uploaded.
Nothing is contacted unless you open one of the fetch dialogs.

Optionally, **Options > Audio and XSap settings > Also search NetEase Cloud Music
for lyrics** (off by default) searches `music.163.com` alongside LRCLIB, which
helps with Chinese songs. Only the title and artist are sent. NetEase results are
marked `[NetEase]`; lyrics are fetched for the five best candidates. The playlist
refresh still prefers an exact LRCLIB match, and only falls back to NetEase, or
borrows NetEase lyrics for an LRCLIB match without any. This uses NetEase's
unofficial, undocumented web API, which may change or stop working at any time.

Every edit is staged in hidden temporary copies beside the files, verified, and
committed together; if any file or playlist save fails the originals are
restored. File permissions are preserved.

## Open in XSap

Select a file and choose **Open in XSap**. XPlayer locates the analyzer in this
order:

1. The explicit executable set in Options.
2. `xsap` on PATH.
3. An executable beside XPlayer, or a sibling `xsap/build/xsap` or `xsap/bin/xsap`
   found while walking the executable's ancestor directories.

An invalid configured path is reported rather than silently using another copy.
For builds outside the sibling layout, set the XSap executable in Options.

The **original absolute filename is passed as one argument after `--`**, without
a shell. Unicode, spaces and shell metacharacters remain part of the filename.
No downmixing, resampling, decoding, renaming or raw-to-WAV wrapping is done for
analysis. XSap decides whether it supports the file and reports rejection.
XSap has narrower input support than XPlayer and uses its own raw sample rate;
XPlayer does not change XSap's settings.

Use the updated sibling XSap source: it handles GApplication file-open requests,
so sending another file presents the existing analyzer and opens it. Each request
uses the normal startup upper/down slot ordering, starting at upper slot 0;
occupied corresponding slots are replaced as with a fresh startup request.
Active XSap playback is stopped before a new request replaces tracks.

## Tests

CTest covers JSON validation and atomic persistence, LRC parsing and sidecar
encodings, discoverer metadata, duplicate detection, MP3/WMA/FLAC/WAV tag and
artwork round-trips, atomic multi-file edits with rollback, LRCLIB and NetEase parsing and
match ranking,
source-file safety, all six modes, random-mode history, executable discovery,
literal filename handoff, WAV and all eight raw bit-depth/channel combinations,
raw files over 4 GB, MP3/WMA decoding, pause, seek, stop, replay after EOF and
visible failures. Playback unit tests use a clocked fake sink, not speakers.

An optional graphical integration test uses a private PulseAudio null sink,
Xvfb and an isolated D-Bus session. It exercises the real automatic audio
backend, UI transport, second-instance file forwarding, closed/running XSap
handoff, Unicode filenames, source hashes, per-playlist file/position memory and
restart without autoplay. It also
checks the menu bar and accessible icon controls, the New playlist dialog, the
file context menu, and uses the actual Add files chooser for duplicates,
cancellation and multi-file imports into a selected playlist:

```sh
sudo apt install python3-pyatspi at-spi2-core xvfb xauth xdotool dbus-x11 pulseaudio
dbus-run-session -- xvfb-run -a -s "-screen 0 1600x1000x24" \
    python3 tests/GuiSmoke.py build/xplayer ../xsap/build/xsap
```

Append `--auto-xsap` to exercise automatic executable discovery rather than the
explicit XSap setting; this requires the normal sibling build/install layout.
Minimal containers or WSL images without `/etc/machine-id` need one
(`sudo systemd-machine-id-setup`) before D-Bus accessibility works.

These tests do not establish physical speaker fidelity or glitch-free playback
on every audio device. Set `XPLAYER_ONLINE_TESTS=1` when running
`build/xplayer_tests` to also query the live LRCLIB, NetEase and MusicBrainz services.

## Scope and license

XPlayer follows WPlayer closely but is not complete feature parity. Multi-row
drag reordering and a combined installer are not implemented.

XPlayer source is MIT licensed; see `LICENSE`. GTK, gtkmm, GStreamer, TagLib (LGPL 2.1 / MPL 1.1),
the JSON library and codec plugins remain independently licensed dependencies.
