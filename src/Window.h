#pragma once
#include "FileEditor.h"
#include "Library.h"
#include "Lyrics.h"
#include "Online.h"
#include "PlaybackOrder.h"
#include "Player.h"
#include <gtkmm.h>
#include <atomic>
#include <functional>
#include <map>
#include <set>
#include <memory>
#include <thread>
#include <unordered_map>

namespace xplayer {
class TrackItem : public Glib::Object {
public:
    static Glib::RefPtr<TrackItem> create(std::string id);
    const std::string id;

protected:
    explicit TrackItem(std::string value) : id(std::move(value)) {}
};

class Window : public Gtk::ApplicationWindow {
public:
    Window(const Glib::RefPtr<Gtk::Application>& application, std::filesystem::path library,
           std::filesystem::path executable);
    ~Window() override;
    // Files from the command line or a second instance; creates "Default" when there is no playlist.
    void openFiles(const std::vector<std::filesystem::path>& files);

private:
    bool safe(const std::function<void()>& action);
    void report(const std::string& message, bool error = false);
    void message(const std::string& title, const std::string& text, bool error = false);
    Playlist* findPlaylist(const std::string& id);
    Playlist* selectedPlaylist() { return findPlaylist(selected_); }
    Playlist* playingPlaylist() { return findPlaylist(playingList_); }
    Track* findTrack(Playlist* list, const std::string& id);
    Track* selectedTrack();
    Track* playingTrack();
    std::vector<std::string> selectedTrackIds() const;

    void buildMenu(const Glib::RefPtr<Gtk::Application>& application);
    void buildPlaylistPanel();
    void buildFilePanel();
    void buildInfoPanel();
    void buildStatusBar();
    Glib::RefPtr<Gtk::ColumnViewColumn> addColumn(const std::string& title, int width, bool expand,
        const std::function<std::string(const Track&, std::size_t)>& text);
    void applyAppearance();
    bool isDark() const;

    void rebuildLists();
    void rebuildTracks(const std::string& select = {});
    void selectTrackRow(const std::string& id, bool scroll);
    void refreshPlayingMarks();
    void refreshTrackRow(const std::string& id);
    std::shared_ptr<Gtk::Window> dialog(const std::string& title, int width = -1, int height = -1);
    void updateInfo();
    void updateLyrics(bool force = false);
    void arrangeLyrics();
    void updatePlayback();
    void updateInfoVisibility();

    void newPlaylist();
    void renamePlaylist(const std::string& id);
    void deletePlaylist(const std::string& id);
    void addFilesClicked();
    void chooseFiles(const std::string& title, const std::function<void(std::vector<std::filesystem::path>)>& done);
    void addPaths(const std::vector<std::filesystem::path>& files);
    std::vector<Track> importTracks(const std::vector<std::filesystem::path>& files,
                                    const std::vector<Track>& existing, std::vector<std::string>& warnings);
    void removeTracks(const std::vector<std::string>& ids);
    void moveTrack(int direction);
    void playSelected();
    void playTrack(const std::string& playlist, const std::string& track, bool recordSelection = true, bool resume = true);
    // Per-playlist memory of the selected file and its playback position.
    std::string rememberedTrack(const std::string& playlist) const;
    void rememberSelection();
    void rememberPlayingPosition();
    void togglePlayback();
    void advance(bool previous, bool ended = false);
    void seekBy(double seconds);
    void showPlaying();
    void toggleMute();
    void options();
    void helpTopics();
    void about();
    void loadFormats();
    void detectFormats();
    void openXsap();
    void showFile();
    void openLibraryFolder();
    void popupTrackMenu(double x, double y);
    void saveSettings();
    void saveLayout();
    bool onKey(guint key, Gdk::ModifierType state);
    // Worker threads: work() runs off the UI thread and returns a completion that runs on it, unless the window
    // has closed. Workers are joined, after cancelling their lookups, when the window is destroyed.
    void background(std::function<std::function<void()>()> work);
    std::shared_ptr<Cancellation> cancellation();
    // Embedded artwork and file editing (WPlayer MainWindow.FileEditing).
    void loadArtwork(bool force = false);
    void showArtwork(const ArtworkImage* image);
    int coverSide();
    void updateEditing();
    void editFilesClicked();
    void fetchProperty();
    void fetchPlaylist();
    // Applies an edit on a worker thread and updates every playlist reference; done gets an error message or "".
    void editFiles(const std::vector<std::string>& paths, const MetadataEdit& edit,
                   const std::function<void(const std::string&)>& done, std::shared_ptr<Cancellation> cancel = nullptr);
    void saveReferences(const std::set<std::string>& paths, const MetadataEdit& edit, const std::vector<EditedFile>& files);
    bool tick();
    std::vector<std::string> queue() const;

    Library library_;
    Settings settings_;
    std::vector<Playlist> lists_;
    std::filesystem::path executable_;
    Player player_;
    PlaybackOrder order_;
    std::string selected_;
    std::string selectedTrackId_;
    std::string playingList_, playingId_;
    Player::State lastState_ = Player::State::Closed;
    // A remembered position to seek to once the opened file has prerolled; negative when none is pending.
    double resumeAt_ = -1;
    bool resumePlay_ = false;
    bool rebuilding_ = false;
    bool updatingPosition_ = false;
    bool dragging_ = false;
    bool metadataSaved_ = false;
    bool layoutApplied_ = false;
    int arrangedWidth_ = -1;
    bool systemDark_ = false;
    std::string systemTheme_;
    double unmutedVolume_ = 0.75;
    Lyrics lyrics_;
    std::string lyricsTrack_;
    int currentLyric_ = -1;
    sigc::connection timer_;
    std::vector<std::shared_ptr<Gtk::Window>> dialogs_;
    Glib::RefPtr<Gtk::CssProvider> appearance_;
    Glib::RefPtr<Gio::SimpleAction> lyricsAction_;
    std::map<Gtk::Widget*, Gtk::ListItem*> cells_;
    std::unordered_map<std::string, std::size_t> trackIndex_;
    std::shared_ptr<int> alive_ = std::make_shared<int>(0);
    struct Worker {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;
    };
    std::vector<Worker> workers_;
    std::vector<std::weak_ptr<Cancellation>> cancellations_;
    bool editingFiles_ = false;
    std::string artworkPath_;
    unsigned artworkGeneration_ = 0;
    Glib::RefPtr<Gio::SimpleAction> editAction_, fetchAction_;

    Gtk::Box root_{Gtk::Orientation::VERTICAL};
    Gtk::Paned panels_{Gtk::Orientation::HORIZONTAL};
    // Playlists.
    Gtk::Box playlistPanel_{Gtk::Orientation::VERTICAL};
    Gtk::Overlay playlistOverlay_;
    Gtk::ScrolledWindow listScroll_;
    Gtk::ListBox playlistRows_;
    Gtk::Label noPlaylists_;
    // Files.
    Gtk::Paned rightPanes_{Gtk::Orientation::VERTICAL};
    Gtk::Box filePanel_{Gtk::Orientation::VERTICAL};
    Gtk::Label playlistHeading_;
    Gtk::Label playlistSummary_;
    Gtk::Button addFiles_;
    Gtk::Button editFiles_;
    Gtk::Button fetchPlaylist_;
    Gtk::Overlay trackOverlay_;
    Gtk::ScrolledWindow trackScroll_;
    Gtk::ColumnView trackView_;
    Glib::RefPtr<Gio::ListStore<TrackItem>> trackStore_;
    Glib::RefPtr<Gtk::MultiSelection> trackSelection_;
    Gtk::Label noTracks_;
    Gtk::PopoverMenu trackMenu_;
    // Information and playback.
    Gtk::Box infoPanel_{Gtk::Orientation::VERTICAL};
    Gtk::Box details_{Gtk::Orientation::VERTICAL, 0};
    // Vertical with the lyrics under the information lines, horizontal with them beside the lines.
    Gtk::Box infoColumns_{Gtk::Orientation::VERTICAL, 0};
    Gtk::Box infoColumn_{Gtk::Orientation::VERTICAL, 0};
    Gtk::Box metadata_{Gtk::Orientation::HORIZONTAL, 0};
    Gtk::Image cover_;
    Gtk::Box infoLines_{Gtk::Orientation::VERTICAL, 0};
    Gtk::Label infoTitle_, infoArtist_, infoFormat_, infoPath_, infoIssue_;
    Gtk::Box lyricsPanel_{Gtk::Orientation::VERTICAL};
    Gtk::ScrolledWindow lyricsScroll_;
    Gtk::ListBox lyricsRows_;
    Gtk::Box controls_{Gtk::Orientation::VERTICAL, 4};
    Gtk::Button nowPlaying_;
    Gtk::Label nowPlayingText_;
    Gtk::Label playbackState_;
    Gtk::Button infoButton_;
    Gtk::Scale position_{Gtk::Orientation::HORIZONTAL};
    Gtk::Label clock_;
    Gtk::Box transport_{Gtk::Orientation::HORIZONTAL, 4};
    Gtk::Button play_;
    Gtk::Button mute_;
    Gtk::Scale volume_{Gtk::Orientation::HORIZONTAL};
    Gtk::Label volumeText_;
    Gtk::ComboBoxText mode_;
    // Status bar.
    Gtk::Box statusBar_{Gtk::Orientation::HORIZONTAL, 8};
    Gtk::Label status_;
    Gtk::Label librarySummary_;
    Gtk::Button rawStatus_;
};
} // namespace xplayer
