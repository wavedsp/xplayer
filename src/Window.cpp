#include "Window.h"
#include "HelpWindow.h"
#include "Probe.h"
#include "XsapLauncher.h"
// gtkmm.h includes this header only from gtkmm 4.16; Ubuntu 24.04 ships 4.14.
#include <gtkmm/eventcontrollerlegacy.h>
#include <algorithm>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <future>
#include <iostream>
#include <mutex>
#include <set>
#include <sstream>

namespace xplayer {
namespace {
constexpr Mode ModeChoices[] = {Mode::SingleFile, Mode::InOrder, Mode::ListLoop, Mode::Shuffle, Mode::Random, Mode::RepeatOne};
constexpr const char* ModeLabels[] = {"One file only", "In order", "List loop", "Shuffle", "Random", "One file loop"};
constexpr const char* ModeDescriptions[] = {
    "Play the current file once, then stop.",
    "Play the playlist in sequence, stopping after its last file.",
    "Play the playlist in sequence, then repeat it.",
    "Play every file once per shuffled cycle, then reshuffle.",
    "Make a fresh random choice each time; files can repeat before all have played.",
    "Repeat the current file until stopped."};
constexpr const char* AccentNames[] = {"Blue", "Green", "Red", "Purple", "Grey"};
// Accent, hover, pressed, light selection, dark selection, dark accent text (WPlayer Appearance.cs).
constexpr const char* AccentColors[][6] = {
    {"#2563EB", "#1D4ED8", "#1E40AF", "#DBEAFE", "#223B62", "#8DB9FF"},
    {"#157347", "#11623C", "#0D5031", "#DCF3E4", "#203E31", "#7ED7A5"},
    {"#C43B3B", "#AE3030", "#932727", "#FCE2E2", "#542D34", "#FFAAAA"},
    {"#7B3FB7", "#69339F", "#582989", "#EEE1FA", "#413051", "#D4ABFF"},
    {"#586575", "#485463", "#394553", "#E3E8EE", "#3B4552", "#CED7E3"}};
constexpr const char* MissingFile = "File not found. Remove it from the playlist or restore the original file.";

void accessibleName(Gtk::Widget& widget, const std::string& name)
{
    Glib::Value<Glib::ustring> value;
    value.init(Glib::Value<Glib::ustring>::value_type());
    value.set(name);
    widget.update_property(Gtk::Accessible::Property::LABEL, value);
}

void buttonIcon(Gtk::Button& widget, const std::string& name, const std::string& icon, const std::string& tooltip = {})
{
    const auto bundledIcon = "xplayer-" + icon;
    if (widget.get_icon_name().raw() != bundledIcon) widget.set_icon_name(bundledIcon);
    widget.set_tooltip_text(tooltip.empty() ? name : tooltip);
    accessibleName(widget, name);
    widget.add_css_class("icon-control");
}

Gtk::Button& button(Gtk::Box& box, const std::string& name, const std::string& icon,
                    const std::function<void()>& action, const std::string& tooltip = {})
{
    auto* widget = Gtk::make_managed<Gtk::Button>();
    buttonIcon(*widget, name, icon, tooltip);
    widget->add_css_class("flat");
    widget->signal_clicked().connect(action);
    box.append(*widget);
    return *widget;
}

Gtk::Label* label(const std::string& text, const std::string& css = {})
{
    auto* widget = Gtk::make_managed<Gtk::Label>(text);
    widget->set_xalign(0);
    widget->set_ellipsize(Pango::EllipsizeMode::END);
    if (!css.empty()) widget->add_css_class(css);
    return widget;
}

Gtk::Label* wrapped(const std::string& text, const std::string& css = {})
{
    auto* widget = Gtk::make_managed<Gtk::Label>(text);
    widget->set_xalign(0);
    widget->set_wrap(true);
    widget->set_max_width_chars(60);
    if (!css.empty()) widget->add_css_class(css);
    return widget;
}

void clearRows(Gtk::ListBox& box)
{
    while (auto* child = box.get_first_child()) box.remove(*child);
}

std::string fileName(const std::string& path) { return std::filesystem::path(path).filename().string(); }

std::string grouped(long long value)
{
    auto text = std::to_string(value);
    for (int i = static_cast<int>(text.size()) - 3; i > 0; i -= 3) text.insert(static_cast<std::size_t>(i), ",");
    return text;
}

std::string megabytes(std::uintmax_t size)
{
    char buffer[64];
    std::snprintf(buffer, sizeof buffer, "%.2f", static_cast<double>(size) / 1024.0 / 1024.0);
    std::string text = buffer;
    text.erase(text.find_last_not_of('0') + 1);
    if (text.back() == '.') text.pop_back();
    return text + " MB";
}

std::string durationText(double seconds) { return seconds > 0 ? timeText(seconds) : "--:--"; }

std::string lowerText(const std::string& value)
{
    gchar* folded = g_utf8_casefold(value.c_str(), -1);
    std::string result = folded;
    g_free(folded);
    return result;
}

std::string trimmed(const std::string& value)
{
    const auto begin = value.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) return {};
    return value.substr(begin, value.find_last_not_of(" \t\r\n") - begin + 1);
}

Glib::RefPtr<Gio::MenuItem> menuItem(const std::string& label, const std::string& action, const std::string& accel = {})
{
    auto item = Gio::MenuItem::create(label, action);
    if (!accel.empty()) item->set_attribute_value("accel", Glib::Variant<Glib::ustring>::create(accel));
    return item;
}

bool keyboardBusy(GtkWidget* widget)
{
    for (; widget; widget = gtk_widget_get_parent(widget)) {
        if (GTK_IS_EDITABLE(widget) || GTK_IS_TEXT(widget) || GTK_IS_TEXT_VIEW(widget) || GTK_IS_BUTTON(widget) ||
            GTK_IS_RANGE(widget) || GTK_IS_COMBO_BOX(widget) || GTK_IS_DROP_DOWN(widget) || GTK_IS_POPOVER(widget)) return true;
    }
    return false;
}

std::vector<std::filesystem::path> droppedFiles(const Glib::ValueBase& value)
{
    std::vector<std::filesystem::path> paths;
    if (!G_VALUE_HOLDS(value.gobj(), GDK_TYPE_FILE_LIST)) return paths;
    auto* list = static_cast<GdkFileList*>(g_value_get_boxed(value.gobj()));
    GSList* files = list ? gdk_file_list_get_files(list) : nullptr;
    for (GSList* item = files; item; item = item->next) {
        if (char* path = g_file_get_path(G_FILE(item->data))) {
            paths.emplace_back(path);
            g_free(path);
        }
    }
    g_slist_free(files);
    return paths;
}

Glib::RefPtr<Gio::ListStore<Gtk::FileFilter>> audioFilters()
{
    auto filters = Gio::ListStore<Gtk::FileFilter>::create();
    auto audio = Gtk::FileFilter::create();
    std::string names;
    for (const auto& ext : audioExtensions()) {
        audio->add_suffix(ext.substr(1));
        names += (names.empty() ? "" : ", ") + formatText("a" + ext);
    }
    audio->set_name("Audio files (" + names + ")");
    filters->append(audio);
    auto all = Gtk::FileFilter::create();
    all->set_name("All files");
    all->add_pattern("*");
    filters->append(all);
    return filters;
}

// Ubuntu 24.04 ships gtkmm 4.10 (with GTK 4.14), which lacks the 4.12 wrappers used here.
void scrollToRow(Gtk::ColumnView& view, guint row)
{
#if GTKMM_CHECK_VERSION(4, 12, 0)
    view.scroll_to(row);
#elif GTK_CHECK_VERSION(4, 12, 0)
    gtk_column_view_scroll_to(view.gobj(), row, nullptr, GTK_LIST_SCROLL_NONE, nullptr);
#else
    (void)view;
    (void)row;
#endif
}

bool pointIn(Gtk::Widget& from, Gtk::Widget& to, double x, double y, double& outX, double& outY)
{
#if GTKMM_CHECK_VERSION(4, 12, 0)
    const auto point = from.compute_point(to, Gdk::Graphene::Point(static_cast<float>(x), static_cast<float>(y)));
    if (!point) return false;
    outX = point->get_x();
    outY = point->get_y();
    return true;
#else
    return from.translate_coordinates(to, x, y, outX, outY);
#endif
}
} // namespace

Glib::RefPtr<TrackItem> TrackItem::create(std::string id)
{
    return Glib::make_refptr_for_instance<TrackItem>(new TrackItem(std::move(id)));
}

Window::Window(const Glib::RefPtr<Gtk::Application>& application, std::filesystem::path library,
               std::filesystem::path executable)
    : Gtk::ApplicationWindow(application), library_(std::move(library)),
      settings_(library_.loadSettings()), lists_(library_.load(settings_)), executable_(std::move(executable))
{
    set_title("XPlayer");
    loadFormats();
    set_icon_name("org.tianwang.xplayer");
    set_default_size(settings_.width, settings_.height);
    set_size_request(900, 620);
    Gtk::IconTheme::get_for_display(get_display())->add_resource_path("/org/tianwang/xplayer/icons");
    add_css_class("xplayer");
    {
        auto* gtkSettings = gtk_settings_get_default();
        gboolean preferDark = FALSE;
        gchar* theme = nullptr;
        g_object_get(gtkSettings, "gtk-application-prefer-dark-theme", &preferDark, "gtk-theme-name", &theme, nullptr);
        systemTheme_ = theme ? theme : "";
        systemDark_ = preferDark || lowerText(systemTheme_).find("dark") != std::string::npos;
        g_free(theme);
        if (g_object_class_find_property(G_OBJECT_GET_CLASS(gtkSettings), "gtk-interface-color-scheme")) {
            int scheme = 0;
            g_object_get(gtkSettings, "gtk-interface-color-scheme", &scheme, nullptr);
            if (scheme == 2) systemDark_ = true; // GTK_INTERFACE_COLOR_SCHEME_DARK
        }
    }
    auto css = Gtk::CssProvider::create();
    css->load_from_data(R"(
        .xplayer .player-panel { border-width: 1px; border-style: solid; }
        .xplayer .panel-header { padding: 5px 10px; border-bottom-width: 1px; border-bottom-style: solid; }
        .xplayer .playback-controls { padding: 8px 10px; border-top-width: 1px; border-top-style: solid; }
        .xplayer .section-title { font-size: 16px; font-weight: 600; }
        .xplayer .info-title { font-size: 19px; font-weight: 600; }
        .xplayer .semibold { font-weight: 600; }
        .xplayer .small { font-size: 11px; }
        .xplayer .clock { font-family: monospace; }
        .xplayer .icon-control { min-width: 28px; min-height: 28px; padding: 3px; }
        .xplayer .status-bar { padding: 3px 8px; }
        .xplayer .status-bar button { padding: 0 5px; min-height: 22px; }
        .xplayer .now-playing { padding: 0; min-height: 0; }
        .xplayer .playlist-row { padding: 6px 9px; }
        .xplayer columnview row cell { padding: 2px 6px; }
        .xplayer .lyrics row { padding: 5px; background: transparent; }
    )");
    Gtk::StyleContext::add_provider_for_display(get_display(), css, GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    appearance_ = Gtk::CssProvider::create();
    Gtk::StyleContext::add_provider_for_display(get_display(), appearance_, GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 1);
    applyAppearance();
    unmutedVolume_ = settings_.volume > 0 ? settings_.volume : 0.75;

    set_child(root_);
    buildMenu(application);
    root_.append(panels_);
    panels_.set_vexpand(true);
    panels_.set_margin(8);
    panels_.set_wide_handle(true);
    buildPlaylistPanel();
    rightPanes_.set_wide_handle(true);
    buildFilePanel();
    buildInfoPanel();
    panels_.set_start_child(playlistPanel_);
    panels_.set_end_child(rightPanes_);
    panels_.set_position(settings_.playlistWidth);
    panels_.set_resize_start_child(false);
    panels_.set_shrink_start_child(false);
    panels_.set_shrink_end_child(false);
    rightPanes_.set_start_child(filePanel_);
    rightPanes_.set_end_child(infoPanel_);
    rightPanes_.set_shrink_start_child(false);
    rightPanes_.set_shrink_end_child(false);
    buildStatusBar();

    auto keys = Gtk::EventControllerKey::create();
    keys->set_propagation_phase(Gtk::PropagationPhase::CAPTURE);
    keys->signal_key_pressed().connect([this](guint key, guint, Gdk::ModifierType state) { return onKey(key, state); }, false);
    add_controller(keys);

    signal_close_request().connect([this] {
        if (editingFiles_) {
            report("Wait for the file edit to finish before closing XPlayer.", true);
            return true;
        }
        bool failed = false;
        try {
            saveLayout();
            saveSettings();
        } catch (const std::exception& error) {
            report(error.what(), true);
            failed = true;
        }
        return failed;
    }, false);

    for (auto& list : lists_) for (auto& track : list.tracks) refreshLocalMetadata(track, settings_.raw);
    // WPlayer opens on the last played list, then the last selected list, then the first one.
    selected_ = findPlaylist(settings_.lastPlaylist) ? settings_.lastPlaylist :
                findPlaylist(settings_.selected) ? settings_.selected : lists_.empty() ? "" : lists_.front().id;
    rebuildLists();
    rebuildTracks(rememberedTrack(selected_));
    updateInfoVisibility();
    updatePlayback();
    std::string warnings;
    for (const auto& warning : library_.warnings()) warnings += warning + "\n";
    report(warnings.empty() ? "Ready" : warnings, !warnings.empty());
    timer_ = Glib::signal_timeout().connect(sigc::mem_fun(*this, &Window::tick), 100);
}

Window::~Window()
{
    timer_.disconnect();
    // Completions posted by workers check this token; lookups are cancelled so the joins below are prompt.
    alive_.reset();
    for (const auto& weak : cancellations_) if (const auto cancel = weak.lock()) cancel->cancel();
    for (auto& worker : workers_) if (worker.thread.joinable()) worker.thread.join();
    // Tear down list cells and the widget tree while the members their callbacks use are still alive.
    rebuilding_ = true;
    trackView_.set_model({});
    trackMenu_.unparent();
    //  GTK has already destroyed the window (and its tree) when it was closed; only a live one needs this
    if (gobj()) unset_child();
}

void Window::buildMenu(const Glib::RefPtr<Gtk::Application>& application)
{
    const auto act = [this](const char* name, const std::function<void()>& action) {
        add_action(name, [this, action] { safe(action); });
    };
    act("new-playlist", [this] { newPlaylist(); });
    act("add-files", [this] { addFilesClicked(); });
    act("open-library", [this] { openLibraryFolder(); });
    act("exit", [this] { close(); });
    act("play-pause", [this] { togglePlayback(); });
    act("stop", [this] { player_.stop(); updatePlayback(); });
    act("previous", [this] { advance(true); });
    act("next", [this] { advance(false); });
    act("settings", [this] { options(); });
    act("help-topics", [this] { helpTopics(); });
    act("about", [this] { about(); });
    act("detect-formats", [this] { detectFormats(); });
    act("play-selected", [this] { playSelected(); });
    act("open-xsap", [this] { openXsap(); });
    act("show-file", [this] { showFile(); });
    editAction_ = add_action("edit-files", [this] { safe([&] { editFilesClicked(); }); });
    fetchAction_ = add_action("fetch-property", [this] { safe([&] { fetchProperty(); }); });
    act("move-up", [this] { moveTrack(-1); });
    act("move-down", [this] { moveTrack(1); });
    act("remove-selected", [this] { removeTracks(selectedTrackIds()); });
    lyricsAction_ = add_action_bool("show-lyrics", [this] {
        bool shown = false;
        lyricsAction_->get_state(shown);
        lyricsAction_->change_state(!shown);
        settings_.showLyrics = !shown;
        safe([&] { saveSettings(); });
        updateLyrics(true);
    }, settings_.showLyrics);
    add_action_with_parameter("rename-playlist", Glib::VARIANT_TYPE_STRING, [this](const Glib::VariantBase& value) {
        renamePlaylist(Glib::VariantBase::cast_dynamic<Glib::Variant<Glib::ustring>>(value).get());
    });
    add_action_with_parameter("delete-playlist", Glib::VARIANT_TYPE_STRING, [this](const Glib::VariantBase& value) {
        deletePlaylist(Glib::VariantBase::cast_dynamic<Glib::Variant<Glib::ustring>>(value).get());
    });
    application->set_accels_for_action("win.new-playlist", {"<Control>n"});
    application->set_accels_for_action("win.add-files", {"<Control>o"});
    application->set_accels_for_action("win.previous", {"<Control>Left"});
    application->set_accels_for_action("win.next", {"<Control>Right"});
    application->set_accels_for_action("win.help-topics", {"F1"});
    application->set_accels_for_action("win.exit", {"<Alt>x"});

    auto bar = Gio::Menu::create();
    auto file = Gio::Menu::create();
    auto section = Gio::Menu::create();
    section->append_item(menuItem("_New playlist...", "win.new-playlist"));
    section->append_item(menuItem("_Add files...", "win.add-files"));
    file->append_section(section);
    section = Gio::Menu::create();
    section->append("Open _library folder", "win.open-library");
    file->append_section(section);
    section = Gio::Menu::create();
    section->append("E_xit", "win.exit");
    file->append_section(section);
    bar->append_submenu("_File", file);
    auto playback = Gio::Menu::create();
    playback->append_item(menuItem("_Play / Pause", "win.play-pause", "space"));
    playback->append("_Stop", "win.stop");
    playback->append_item(menuItem("Pre_vious track", "win.previous"));
    playback->append_item(menuItem("_Next track", "win.next"));
    bar->append_submenu("_Playback", playback);
    auto options = Gio::Menu::create();
    section = Gio::Menu::create();
    section->append("_Audio and XSap settings...", "win.settings");
    section->append("_Appearance...", "win.settings");
    options->append_section(section);
    section = Gio::Menu::create();
    section->append("Show _lyrics", "win.show-lyrics");
    options->append_section(section);
    section = Gio::Menu::create();
    section->append("_Detect Supported Formats", "win.detect-formats");
    options->append_section(section);
    bar->append_submenu("_Options", options);
    auto help = Gio::Menu::create();
    help->append_item(menuItem("_Help Topics", "win.help-topics", "F1"));
    help->append("_About XPlayer", "win.about");
    bar->append_submenu("_Help", help);
    auto* menuBar = Gtk::make_managed<Gtk::PopoverMenuBar>(bar);
    root_.append(*menuBar);

    auto context = Gio::Menu::create();
    section = Gio::Menu::create();
    section->append("_Play", "win.play-selected");
    section->append("Open in _XSap", "win.open-xsap");
    section->append("Show in _file manager", "win.show-file");
    section->append("_Edit file properties...", "win.edit-files");
    section->append("_Fetch property...", "win.fetch-property");
    context->append_section(section);
    section = Gio::Menu::create();
    section->append("Move _up", "win.move-up");
    section->append("Move _down", "win.move-down");
    section->append_item(menuItem("_Remove selected from playlist", "win.remove-selected", "Delete"));
    context->append_section(section);
    trackMenu_.set_menu_model(context);
    trackMenu_.set_has_arrow(false);
    trackMenu_.set_halign(Gtk::Align::START);
}

void Window::buildPlaylistPanel()
{
    playlistPanel_.add_css_class("player-panel");
    playlistPanel_.set_size_request(170, -1);
    auto* header = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 4);
    header->add_css_class("panel-header");
    auto* title = label("Playlists", "section-title");
    title->set_hexpand(true);
    header->append(*title);
    button(*header, "New playlist", "list-add-symbolic", [this] { safe([&] { newPlaylist(); }); }, "New playlist (Ctrl+N)");
    playlistPanel_.append(*header);
    listScroll_.set_policy(Gtk::PolicyType::NEVER, Gtk::PolicyType::AUTOMATIC);
    listScroll_.set_child(playlistRows_);
    listScroll_.set_vexpand(true);
    playlistOverlay_.set_child(listScroll_);
    noPlaylists_.set_text("No playlists yet.\nUse + to create your first list.");
    noPlaylists_.set_justify(Gtk::Justification::CENTER);
    noPlaylists_.add_css_class("dim-label");
    noPlaylists_.set_can_target(false);
    playlistOverlay_.add_overlay(noPlaylists_);
    playlistPanel_.append(playlistOverlay_);
    accessibleName(playlistRows_, "Playlists");
    playlistRows_.set_selection_mode(Gtk::SelectionMode::SINGLE);
    playlistRows_.signal_row_selected().connect([this](Gtk::ListBoxRow* row) {
        if (rebuilding_ || !row) return;
        const auto index = static_cast<std::size_t>(row->get_index());
        if (index >= lists_.size() || lists_[index].id == selected_) return;
        rememberSelection();
        selected_ = lists_[index].id;
        rebuildTracks(rememberedTrack(selected_));
        safe([&] { saveSettings(); });
    });
    auto* footer = wrapped("Listening lists are saved automatically. Removing an item never deletes its audio file.", "dim-label");
    footer->set_margin(12);
    footer->set_max_width_chars(20);
    playlistPanel_.append(*footer);
}

Glib::RefPtr<Gtk::ColumnViewColumn> Window::addColumn(const std::string& title, int width, bool expand,
    const std::function<std::string(const Track&, std::size_t)>& text)
{
    auto factory = Gtk::SignalListItemFactory::create();
    factory->signal_setup().connect([this](const Glib::RefPtr<Gtk::ListItem>& item) {
        auto* cell = label("");
        cell->set_hexpand(true);
        item->set_child(*cell);
        cells_[cell] = item.get();
    });
    factory->signal_teardown().connect([this](const Glib::RefPtr<Gtk::ListItem>& item) {
        cells_.erase(item->get_child());
    });
    factory->signal_bind().connect([this, text](const Glib::RefPtr<Gtk::ListItem>& item) {
        auto* cell = dynamic_cast<Gtk::Label*>(item->get_child());
        const auto row = std::dynamic_pointer_cast<TrackItem>(item->get_item());
        const auto* list = selectedPlaylist();
        const auto found = row ? trackIndex_.find(row->id) : trackIndex_.end();
        if (!cell || !list || found == trackIndex_.end() || found->second >= list->tracks.size()) return;
        const auto& track = list->tracks[found->second];
        cell->set_text(text(track, found->second));
        cell->set_tooltip_text(track.issue.empty() ? track.path : track.path + "\n" + track.issue);
        if (selected_ == playingList_ && track.id == playingId_) cell->add_css_class("playing");
        else cell->remove_css_class("playing");
        if (track.issue.empty()) cell->remove_css_class("issue-row");
        else cell->add_css_class("issue-row");
    });
    auto column = Gtk::ColumnViewColumn::create(title, factory);
    column->set_resizable(true);
    column->set_expand(expand);
    if (width > 0) column->set_fixed_width(width);
    trackView_.append_column(column);
    return column;
}

void Window::buildFilePanel()
{
    filePanel_.add_css_class("player-panel");
    filePanel_.set_size_request(-1, 170);
    auto* header = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 4);
    header->add_css_class("panel-header");
    playlistHeading_.set_xalign(0);
    playlistHeading_.set_ellipsize(Pango::EllipsizeMode::END);
    playlistHeading_.add_css_class("section-title");
    playlistHeading_.set_hexpand(true);
    header->append(playlistHeading_);
    playlistSummary_.add_css_class("dim-label");
    playlistSummary_.set_margin_start(12);
    playlistSummary_.set_margin_end(12);
    header->append(playlistSummary_);
    buttonIcon(addFiles_, "Add files", "list-add-symbolic", "Add files (Ctrl+O)");
    addFiles_.add_css_class("flat");
    addFiles_.signal_clicked().connect([this] { safe([&] { addFilesClicked(); }); });
    header->append(addFiles_);
    buttonIcon(editFiles_, "Edit selected files", "document-edit-symbolic", "Edit selected audio files");
    editFiles_.add_css_class("flat");
    editFiles_.signal_clicked().connect([this] { safe([&] { editFilesClicked(); }); });
    header->append(editFiles_);
    buttonIcon(fetchPlaylist_, "Fetch playlist properties", "view-refresh-symbolic", "Fetch confident matches for this playlist");
    fetchPlaylist_.add_css_class("flat");
    fetchPlaylist_.signal_clicked().connect([this] { safe([&] { fetchPlaylist(); }); });
    header->append(fetchPlaylist_);
    filePanel_.append(*header);

    trackStore_ = Gio::ListStore<TrackItem>::create();
    trackSelection_ = Gtk::MultiSelection::create(trackStore_);
    trackView_.set_model(trackSelection_);
    trackView_.set_show_row_separators(true);
    trackView_.set_reorderable(false);
    accessibleName(trackView_, "Playlist files");
    addColumn("#", 44, false, [](const Track&, std::size_t index) { return std::to_string(index + 1); });
    addColumn("File name", 220, true, [](const Track& track, std::size_t) { return fileName(track.path); });
    addColumn("Title", 130, true, [](const Track& track, std::size_t) { return track.title; });
    addColumn("Artist", 110, true, [](const Track& track, std::size_t) { return track.artist; });
    addColumn("Length", 75, false, [](const Track& track, std::size_t) { return durationText(track.duration); });
    addColumn("Album", 110, true, [](const Track& track, std::size_t) { return track.album; });
    addColumn("Type", 62, false, [](const Track& track, std::size_t) { return formatText(track.path); });
    auto removeFactory = Gtk::SignalListItemFactory::create();
    removeFactory->signal_setup().connect([this](const Glib::RefPtr<Gtk::ListItem>& item) {
        auto* remove = Gtk::make_managed<Gtk::Button>();
        buttonIcon(*remove, "Remove file", "edit-delete-symbolic", "Remove from playlist (does not delete the file)");
        remove->add_css_class("flat");
        auto* raw = item.get();
        remove->signal_clicked().connect([this, raw] {
            const auto row = std::dynamic_pointer_cast<TrackItem>(raw->get_item());
            if (!row) return;
            const auto id = row->id;
            // The clicked button belongs to the row being removed; rebuild after its signal returns.
            Glib::signal_idle().connect_once([this, id] { safe([&] { removeTracks({id}); }); });
        });
        item->set_child(*remove);
    });
    auto removeColumn = Gtk::ColumnViewColumn::create("", removeFactory);
    removeColumn->set_fixed_width(44);
    trackView_.append_column(removeColumn);

    trackView_.signal_activate().connect([this](guint position) {
        safe([&] {
            const auto item = trackStore_->get_item(position);
            if (!item) return;
            selectedTrackId_ = item->id;
            playTrack(selected_, item->id);
        });
    });
    trackSelection_->signal_selection_changed().connect([this](guint, guint) {
        if (rebuilding_) return;
        const auto ids = selectedTrackIds();
        if (ids.empty()) return;
        if (std::find(ids.begin(), ids.end(), selectedTrackId_) == ids.end()) selectedTrackId_ = ids.front();
        rememberSelection();
        updateInfo();
    });
    auto menuClick = Gtk::GestureClick::create();
    menuClick->set_button(GDK_BUTTON_SECONDARY);
    menuClick->signal_pressed().connect([this](int, double x, double y) { popupTrackMenu(x, y); });
    trackView_.add_controller(menuClick);
    trackMenu_.set_parent(trackView_);

    trackScroll_.set_policy(Gtk::PolicyType::AUTOMATIC, Gtk::PolicyType::AUTOMATIC);
    trackScroll_.set_child(trackView_);
    trackScroll_.set_vexpand(true);
    trackOverlay_.set_child(trackScroll_);
    noTracks_.set_text("Drop audio files here or use + to add files.\nDouble-click a row to play.");
    noTracks_.set_justify(Gtk::Justification::CENTER);
    noTracks_.add_css_class("dim-label");
    noTracks_.set_can_target(false);
    trackOverlay_.add_overlay(noTracks_);
    auto drop = Gtk::DropTarget::create(GDK_TYPE_FILE_LIST, Gdk::DragAction::COPY);
    drop->signal_drop().connect([this](const Glib::ValueBase& value, double, double) {
        const auto paths = droppedFiles(value);
        if (paths.empty()) return false;
        Glib::signal_idle().connect_once([this, paths] { safe([&] { addPaths(paths); }); });
        return true;
    }, false);
    trackOverlay_.add_controller(drop);
    filePanel_.append(trackOverlay_);
}

/*
 * WPlayer DetailsPanel: lyrics go beside the information lines once both fit, 560 pixels for the lines and at least
 * 320 for the lyrics with a 16 pixel gap; wider panels split the content evenly. Narrower panels stack them.
 */
void Window::arrangeLyrics()
{
    constexpr int Padding = 14, ColumnGap = 16, MetadataPreferred = 560, LyricsMinimum = 320;
    constexpr int BesideMinimumWidth = 2 * Padding + MetadataPreferred + ColumnGap + LyricsMinimum;
    arrangedWidth_ = infoPanel_.get_width();
    const int content = std::max(0, arrangedWidth_ - 2 * Padding);
    const bool beside = arrangedWidth_ >= BesideMinimumWidth;
    infoColumns_.set_orientation(beside ? Gtk::Orientation::HORIZONTAL : Gtk::Orientation::VERTICAL);
    /*
     * An even split is a homogeneous box; below it the lines keep 560 and the lyrics take the rest. The labels report
     * a tiny natural width so a long path cannot squeeze the lyrics, and nothing requests the full 924, so the panel
     * can still shrink back to the stacked layout.
     */
    const bool even = beside && content / 2 >= MetadataPreferred;
    infoColumns_.set_homogeneous(even);
    infoColumn_.set_size_request(beside && !even ? MetadataPreferred : -1, -1);
    infoColumn_.set_hexpand(!beside || even);
    lyricsPanel_.set_margin_top(beside ? 0 : 12);
    lyricsPanel_.set_margin_start(beside ? ColumnGap : 0);
}

void Window::buildInfoPanel()
{
    infoPanel_.add_css_class("player-panel");
    details_.set_margin(14);
    details_.set_vexpand(true);
    infoTitle_.add_css_class("info-title");
    infoArtist_.add_css_class("dim-label");
    infoArtist_.set_margin_top(4);
    infoFormat_.set_margin_top(10);
    infoPath_.add_css_class("dim-label");
    infoPath_.set_margin_top(7);
    for (auto* text : {&infoTitle_, &infoArtist_, &infoFormat_, &infoPath_}) {
        text->set_xalign(0);
        text->set_ellipsize(Pango::EllipsizeMode::END);
        text->set_max_width_chars(1);
        text->set_selectable(false);
        infoLines_.append(*text);
    }
    // WPlayer shows embedded cover art as a square as tall as the information lines, left of them.
    cover_.set_valign(Gtk::Align::START);
    cover_.set_margin_end(14);
    cover_.add_css_class("cover-art");
    cover_.set_visible(false);
    accessibleName(cover_, "Embedded cover art");
    metadata_.append(cover_);
    infoLines_.set_hexpand(true);
    infoLines_.set_valign(Gtk::Align::START);
    metadata_.append(infoLines_);
    infoColumn_.append(metadata_);
    infoIssue_.set_xalign(0);
    infoIssue_.set_wrap(true);
    infoIssue_.set_max_width_chars(1);
    infoIssue_.set_margin_top(5);
    infoIssue_.add_css_class("issue");
    infoColumn_.append(infoIssue_);
    infoColumn_.set_valign(Gtk::Align::START);
    infoColumns_.append(infoColumn_);
    lyricsPanel_.set_vexpand(true);
    lyricsPanel_.set_hexpand(true);
    lyricsScroll_.set_policy(Gtk::PolicyType::NEVER, Gtk::PolicyType::AUTOMATIC);
    lyricsScroll_.set_min_content_height(100);
    lyricsScroll_.set_vexpand(true);
    lyricsScroll_.set_child(lyricsRows_);
    lyricsRows_.set_selection_mode(Gtk::SelectionMode::NONE);
    lyricsRows_.add_css_class("lyrics");
    accessibleName(lyricsRows_, "Lyrics");
    lyricsPanel_.append(lyricsScroll_);
    infoColumns_.append(lyricsPanel_);
    infoColumns_.set_vexpand(true);
    details_.append(infoColumns_);
    infoPanel_.append(details_);
    arrangeLyrics();

    controls_.add_css_class("playback-controls");
    auto* top = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
    nowPlayingText_.set_xalign(0);
    nowPlayingText_.set_ellipsize(Pango::EllipsizeMode::END);
    nowPlayingText_.add_css_class("semibold");
    nowPlaying_.set_child(nowPlayingText_);
    nowPlaying_.add_css_class("flat");
    nowPlaying_.add_css_class("now-playing");
    nowPlaying_.set_hexpand(true);
    nowPlaying_.set_tooltip_text("Select the playing file and show its information and lyrics");
    accessibleName(nowPlaying_, "Show playing file");
    nowPlaying_.signal_clicked().connect([this] { showPlaying(); });
    top->append(nowPlaying_);
    playbackState_.add_css_class("dim-label");
    playbackState_.set_margin_start(12);
    top->append(playbackState_);
    infoButton_.add_css_class("flat");
    infoButton_.signal_clicked().connect([this] {
        if (settings_.infoExpanded && rightPanes_.get_height() > 0) {
            settings_.filePanelFraction = std::clamp(static_cast<double>(rightPanes_.get_position()) / rightPanes_.get_height(), 0.1, 0.9);
        }
        settings_.infoExpanded = !settings_.infoExpanded;
        updateInfoVisibility();
        safe([&] { saveSettings(); });
    });
    top->append(infoButton_);
    controls_.append(*top);

    auto* seekRow = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 10);
    position_.set_range(0, 1);
    position_.set_draw_value(false);
    position_.set_hexpand(true);
    position_.set_tooltip_text("Seek within the playing track");
    accessibleName(position_, "Playback position");
    // A legacy controller sees the release even after the scale's own drag gesture claims the pointer.
    auto pointer = Gtk::EventControllerLegacy::create();
    pointer->set_propagation_phase(Gtk::PropagationPhase::CAPTURE);
    pointer->signal_event().connect([this](const Glib::RefPtr<const Gdk::Event>& event) {
        const auto type = event->get_event_type();
        if (type == Gdk::Event::Type::BUTTON_PRESS || type == Gdk::Event::Type::TOUCH_BEGIN) dragging_ = true;
        else if (dragging_ && (type == Gdk::Event::Type::BUTTON_RELEASE || type == Gdk::Event::Type::TOUCH_END ||
                               type == Gdk::Event::Type::TOUCH_CANCEL)) {
            dragging_ = false;
            safe([&] { if (playingTrack()) player_.seek(position_.get_value()); });
        }
        return false;
    }, false);
    position_.add_controller(pointer);
    position_.signal_value_changed().connect([this] {
        if (updatingPosition_) return;
        clock_.set_text(timeText(position_.get_value()) + " / " + timeText(player_.duration()));
        if (!dragging_) safe([&] { if (playingTrack()) player_.seek(position_.get_value()); });
    });
    seekRow->append(position_);
    clock_.set_text("0:00 / 0:00");
    clock_.add_css_class("clock");
    clock_.set_width_chars(15);
    clock_.set_xalign(1);
    seekRow->append(clock_);
    controls_.append(*seekRow);

    transport_.set_margin_top(4);
    button(transport_, "Previous", "media-skip-backward-symbolic", [this] { safe([&] { advance(true); }); }, "Previous track (Ctrl+Left)");
    button(transport_, "Seek backward 5 seconds", "media-seek-backward-symbolic", [this] { safe([&] { seekBy(-5); }); }, "Back 5 seconds");
    button(transport_, "Stop", "media-playback-stop-symbolic", [this] { safe([&] { player_.stop(); updatePlayback(); }); });
    buttonIcon(play_, "Play", "media-playback-start-symbolic", "Play (Space)");
    play_.add_css_class("flat");
    play_.add_css_class("transport-accent");
    play_.signal_clicked().connect([this] { safe([&] { togglePlayback(); }); });
    transport_.append(play_);
    button(transport_, "Seek forward 5 seconds", "media-seek-forward-symbolic", [this] { safe([&] { seekBy(5); }); }, "Forward 5 seconds");
    button(transport_, "Next", "media-skip-forward-symbolic", [this] { safe([&] { advance(false); }); }, "Next track (Ctrl+Right)");
    for (auto* child = transport_.get_first_child(); child; child = child->get_next_sibling()) child->add_css_class("transport-accent");
    auto* spacer = Gtk::make_managed<Gtk::Box>();
    spacer->set_hexpand(true);
    transport_.append(*spacer);
    buttonIcon(mute_, "Mute", "audio-volume-high-symbolic", "Mute / restore volume");
    mute_.add_css_class("flat");
    mute_.add_css_class("transport-accent");
    mute_.signal_clicked().connect([this] { toggleMute(); });
    transport_.append(mute_);
    volume_.set_range(0, 1);
    volume_.set_increments(0.05, 0.1);
    volume_.set_draw_value(false);
    volume_.set_size_request(85, -1);
    volume_.set_valign(Gtk::Align::CENTER);
    volume_.set_tooltip_text("Volume");
    accessibleName(volume_, "Volume");
    volume_.set_value(settings_.volume);
    player_.setVolume(settings_.volume);
    volume_.signal_value_changed().connect([this] {
        safe([&] {
            settings_.volume = volume_.get_value();
            player_.setVolume(settings_.volume);
            volumeText_.set_text(std::to_string(static_cast<int>(std::lround(settings_.volume * 100))) + "%");
            buttonIcon(mute_, "Mute", settings_.volume == 0 ? "audio-volume-muted-symbolic" : "audio-volume-high-symbolic",
                       "Mute / restore volume");
            saveSettings();
        });
    });
    transport_.append(volume_);
    volumeText_.set_text(std::to_string(static_cast<int>(std::lround(settings_.volume * 100))) + "%");
    volumeText_.set_width_chars(4);
    volumeText_.set_xalign(1);
    transport_.append(volumeText_);
    for (const auto* text : ModeLabels) mode_.append(text);
    const auto active = std::find(std::begin(ModeChoices), std::end(ModeChoices), settings_.mode) - std::begin(ModeChoices);
    mode_.set_active(static_cast<int>(active));
    mode_.set_tooltip_text(ModeDescriptions[active]);
    mode_.set_size_request(136, -1);
    mode_.set_margin_start(8);
    mode_.set_valign(Gtk::Align::CENTER);
    accessibleName(mode_, "Playback mode");
    mode_.signal_changed().connect([this] {
        const auto row = mode_.get_active_row_number();
        if (row < 0) return;
        settings_.mode = ModeChoices[row];
        mode_.set_tooltip_text(ModeDescriptions[row]);
        safe([&] { saveSettings(); });
    });
    transport_.append(mode_);
    controls_.append(transport_);
    infoPanel_.append(controls_);
}

void Window::buildStatusBar()
{
    statusBar_.add_css_class("status-bar");
    status_.set_xalign(0);
    status_.set_ellipsize(Pango::EllipsizeMode::END);
    status_.set_hexpand(true);
    statusBar_.append(status_);
    statusBar_.append(librarySummary_);
    statusBar_.append(*Gtk::make_managed<Gtk::Separator>(Gtk::Orientation::VERTICAL));
    rawStatus_.set_tooltip_text("Configure raw PCM sample rate, channels, and bit depth");
    rawStatus_.signal_clicked().connect([this] { safe([&] { options(); }); });
    statusBar_.append(rawStatus_);
    root_.append(statusBar_);
}

bool Window::isDark() const { return settings_.theme == 2 || (settings_.theme == 0 && systemDark_); }

void Window::applyAppearance()
{
    const bool dark = isDark();
    // A "-dark" system theme ignores prefer-dark, so forced Light/Dark also picks the matching theme variant.
    auto themeName = systemTheme_;
    if (settings_.theme != 0 && !themeName.empty()) {
        const auto variant = lowerText(themeName).find("-dark");
        auto base = themeName;
        if (variant != std::string::npos) base.erase(variant, 5);
        const auto installed = [](const std::string& name) {
            if (name == "Adwaita" || name == "Default") return true;
            for (const auto& dir : {std::filesystem::path(Glib::get_user_data_dir()) / "themes",
                                    std::filesystem::path(Glib::get_home_dir()) / ".themes",
                                    std::filesystem::path("/usr/share/themes"), std::filesystem::path("/usr/local/share/themes")}) {
                std::error_code ignored;
                if (std::filesystem::is_directory(dir / name / "gtk-4.0", ignored)) return true;
            }
            return false;
        };
        if (dark && variant == std::string::npos && installed(base + "-dark")) themeName = base + "-dark";
        else if (!dark && variant != std::string::npos) themeName = installed(base) ? base : "Adwaita";
    }
    g_object_set(gtk_settings_get_default(), "gtk-theme-name", themeName.empty() ? nullptr : themeName.c_str(),
                 "gtk-application-prefer-dark-theme", dark, nullptr);
    const auto* accent = AccentColors[std::clamp(settings_.accent, 0, 4)];
    const std::string window = dark ? "#121519" : "#F3F4F6";
    const std::string surface = dark ? "#1A1D23" : "#FFFFFF";
    const std::string header = dark ? "#20242C" : "#F5F6F8";
    const std::string border = dark ? "#3A414D" : "#D5D9DF";
    const std::string grid = dark ? "#282D36" : "#EEF0F3";
    const std::string text = dark ? "#F0F3F8" : "#202A36";
    const std::string muted = dark ? "#B5BFCE" : "#586575";
    const std::string error = dark ? "#FFABA3" : "#AE2B20";
    const std::string selection = dark ? accent[4] : accent[3];
    const std::string accentText = dark ? accent[5] : accent[0];
    std::ostringstream css;
    css << "window.xplayer, window.xplayer > box { background-color: " << window << "; color: " << text << "; }\n"
        << ".xplayer .player-panel { background-color: " << surface << "; border-color: " << border << "; }\n"
        << ".xplayer .panel-header, .xplayer .playback-controls, .xplayer .status-bar, .xplayer popovermenubar { background-color: "
        << header << "; border-color: " << border << "; }\n"
        << ".xplayer list, .xplayer columnview, .xplayer columnview listview { background-color: " << surface << "; color: " << text << "; }\n"
        << ".xplayer columnview listview row { border-color: " << grid << "; }\n"
        << ".xplayer columnview header button { background-color: " << header << "; color: " << text << "; }\n"
        << ".xplayer list row:selected, .xplayer columnview listview row:selected { background-color: " << selection << "; color: " << text << "; }\n"
        << ".xplayer list row:selected button, .xplayer columnview listview row:selected button { color: " << text << "; }\n"
        << ".xplayer .dim-label { color: " << muted << "; opacity: 1; }\n"
        << ".xplayer .issue, .xplayer .issue-row, .xplayer .error-text { color: " << error << "; }\n"
        << ".xplayer .cover-art { background-color: " << header << "; }\n"
        << ".xplayer .playing, .xplayer .current-lyric { font-weight: bold; color: " << accentText << "; }\n"
        << ".xplayer scale > trough { min-height: 4px; border: none; border-radius: 2px; background-color: " << border << "; }\n"
        // GTK adds .fine-tune while dragging; Yaru's -3px trough margin would make the 4px trough negative.
        << ".xplayer scale.fine-tune > trough { margin: 0; border-radius: 2px; }\n"
        << ".xplayer scale.fine-tune > trough > highlight { border-radius: 2px; }\n"
        << ".xplayer scale > trough > highlight, .xplayer scale > trough > highlight:disabled { margin: 0; border: none; "
           "border-radius: 2px; background-color: " << accentText << "; }\n"
        << ".xplayer scale > trough > slider { min-width: 14px; min-height: 14px; margin: -6px; border: 1px solid " << border
        << "; border-radius: 50%; box-shadow: none; background-color: " << surface << "; background-image: radial-gradient(circle, "
        << accentText << " 3px, " << surface << " 4px); }\n"
        << ".xplayer scale > trough > slider:hover { background-image: radial-gradient(circle, " << accentText << " 4px, "
        << surface << " 5px); }\n"
        << ".xplayer scale:focus-visible > trough { outline-color: " << accent[0] << "; }\n"
        << ".xplayer scale:disabled > trough > slider { background-image: none; }\n"
        << ".xplayer .transport-accent { color: " << accentText << "; }\n"
        << ".xplayer .about-title { color: " << accentText << "; font-size: 16pt; font-weight: bold; }\n"
        << ".xplayer entry:focus-within, .xplayer dropdown:focus-within > button { outline-color: " << accent[0] << "; }\n";
    appearance_->load_from_data(css.str());
}

bool Window::safe(const std::function<void()>& action)
{
    try { action(); return true; }
    catch (const std::exception& error) { report(error.what(), true); return false; }
}

void Window::report(const std::string& text, bool error)
{
    status_.set_text(text);
    status_.set_tooltip_text(text);
    if (error) std::cerr << "xplayer: " << text << '\n';
}

void Window::message(const std::string& title, const std::string& text, bool error)
{
    auto alert = Gtk::AlertDialog::create(title);
    alert->set_detail(text);
    alert->set_modal(true);
    alert->show(*this);
    if (error) std::cerr << "xplayer: " << title << ": " << text << '\n';
}

std::shared_ptr<Gtk::Window> Window::dialog(const std::string& title, int width, int height)
{
    auto window = std::make_shared<Gtk::Window>();
    window->set_title(title);
    window->set_transient_for(*this);
    window->set_modal(true);
    window->set_hide_on_close(true);
    window->set_default_size(width, height);
    window->add_css_class("xplayer");
    auto keys = Gtk::EventControllerKey::create();
    keys->signal_key_pressed().connect([raw = window.get()](guint key, guint, Gdk::ModifierType) {
        if (key != GDK_KEY_Escape) return false;
        raw->close();
        return true;
    }, false);
    window->add_controller(keys);
    dialogs_.push_back(window);
    return window;
}

Playlist* Window::findPlaylist(const std::string& id)
{
    const auto it = std::find_if(lists_.begin(), lists_.end(), [&](const auto& list) { return list.id == id; });
    return id.empty() || it == lists_.end() ? nullptr : &*it;
}

Track* Window::findTrack(Playlist* list, const std::string& id)
{
    if (!list || id.empty()) return nullptr;
    const auto it = std::find_if(list->tracks.begin(), list->tracks.end(), [&](const auto& track) { return track.id == id; });
    return it == list->tracks.end() ? nullptr : &*it;
}

Track* Window::selectedTrack() { return findTrack(selectedPlaylist(), selectedTrackId_); }
Track* Window::playingTrack() { return findTrack(playingPlaylist(), playingId_); }

std::vector<std::string> Window::selectedTrackIds() const
{
    std::vector<std::string> ids;
    for (guint i = 0; i < trackStore_->get_n_items(); ++i) {
        if (trackSelection_->is_selected(i)) ids.push_back(trackStore_->get_item(i)->id);
    }
    return ids;
}

void Window::rebuildLists()
{
    rebuilding_ = true;
    clearRows(playlistRows_);
    for (std::size_t i = 0; i < lists_.size(); ++i) {
        const auto& list = lists_[i];
        auto* row = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 4);
        row->add_css_class("playlist-row");
        auto* text = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 3);
        text->set_hexpand(true);
        text->set_valign(Gtk::Align::CENTER);
        text->append(*label(list.name, "semibold"));
        auto* summary = label(playlistSummary(list), "dim-label");
        summary->add_css_class("small");
        text->append(*summary);
        row->append(*text);
        auto* options = Gtk::make_managed<Gtk::MenuButton>();
        options->set_icon_name("xplayer-view-more-symbolic");
        options->set_tooltip_text("Playlist options");
        options->add_css_class("flat");
        options->set_valign(Gtk::Align::CENTER);
        accessibleName(*options, "Playlist options");
        auto menu = Gio::Menu::create();
        auto rename = Gio::MenuItem::create("Rename...", "");
        rename->set_action_and_target("win.rename-playlist", Glib::Variant<Glib::ustring>::create(list.id));
        menu->append_item(rename);
        auto remove = Gio::MenuItem::create("Delete playlist...", "");
        remove->set_action_and_target("win.delete-playlist", Glib::Variant<Glib::ustring>::create(list.id));
        menu->append_item(remove);
        options->set_menu_model(menu);
        row->append(*options);
        playlistRows_.append(*row);
        if (list.id == selected_) playlistRows_.select_row(*playlistRows_.get_row_at_index(static_cast<int>(i)));
    }
    noPlaylists_.set_visible(lists_.empty());
    librarySummary_.set_text(std::to_string(lists_.size()) + " playlists");
    rebuilding_ = false;
}

void Window::rebuildTracks(const std::string& select)
{
    rebuilding_ = true;
    auto* list = selectedPlaylist();
    trackIndex_.clear();
    std::vector<Glib::RefPtr<TrackItem>> items;
    if (list) {
        for (std::size_t i = 0; i < list->tracks.size(); ++i) {
            trackIndex_[list->tracks[i].id] = i;
            items.push_back(TrackItem::create(list->tracks[i].id));
        }
    }
    trackStore_->splice(0, trackStore_->get_n_items(), items);
    selectedTrackId_.clear();
    if (list && !list->tracks.empty()) {
        const auto found = trackIndex_.find(select);
        const auto index = found == trackIndex_.end() ? 0 : found->second;
        selectedTrackId_ = list->tracks[index].id;
        trackSelection_->select_item(static_cast<guint>(index), true);
        scrollToRow(trackView_, static_cast<guint>(index));
    }
    playlistHeading_.set_text(list ? list->name : "Select or create a playlist");
    playlistHeading_.set_tooltip_text(list ? list->name : "");
    playlistSummary_.set_text(list ? playlistSummary(*list) : "");
    noTracks_.set_visible(!list || list->tracks.empty());
    rebuilding_ = false;
    rememberSelection();
    updateInfo();
}

void Window::selectTrackRow(const std::string& id, bool scroll)
{
    const auto found = trackIndex_.find(id);
    if (found == trackIndex_.end()) return;
    selectedTrackId_ = id;
    rebuilding_ = true;
    trackSelection_->select_item(static_cast<guint>(found->second), true);
    rebuilding_ = false;
    if (scroll) scrollToRow(trackView_, static_cast<guint>(found->second));
    rememberSelection();
    updateInfo();
}

void Window::refreshPlayingMarks()
{
    for (const auto& [widget, item] : cells_) {
        const auto row = std::dynamic_pointer_cast<TrackItem>(item->get_item());
        if (row && selected_ == playingList_ && row->id == playingId_) widget->add_css_class("playing");
        else widget->remove_css_class("playing");
    }
}

void Window::refreshTrackRow(const std::string& id)
{
    const auto found = trackIndex_.find(id);
    if (found == trackIndex_.end()) return;
    const auto position = static_cast<guint>(found->second);
    const bool wasSelected = trackSelection_->is_selected(position);
    rebuilding_ = true;
    trackStore_->splice(position, 1, std::vector<Glib::RefPtr<TrackItem>>{TrackItem::create(id)});
    if (wasSelected) trackSelection_->select_item(position, false);
    rebuilding_ = false;
}

void Window::updateInfo()
{
    auto* track = selectedTrack();
    if (track && track->issue.empty() && !isRaw(track->path) && track->sampleRate == 0) {
        // Libraries created before format columns existed are filled in on first view.
        auto* list = selectedPlaylist();
        auto changed = *list;
        auto* item = findTrack(&changed, track->id);
        if (probeTrack(*item, settings_.raw, 3)) {
            safe([&] { library_.save(changed); });
            *list = std::move(changed);
            track = selectedTrack();
            refreshTrackRow(track->id);
        } else track->issue = item->issue;
    }
    if (track) {
        infoTitle_.set_text(track->title.empty() ? fileName(track->path) : track->title);
        std::string artist = track->artist;
        if (!track->album.empty()) artist += (artist.empty() ? "" : "  /  ") + track->album;
        infoArtist_.set_text(artist);
        std::vector<std::string> parts{formatText(track->path)};
        if (track->sampleRate > 0) parts.push_back(grouped(track->sampleRate) + " Hz");
        if (track->channels > 0) parts.push_back(track->channels == 2 ? "Stereo (2 channels)" : std::to_string(track->channels) + " channel");
        if (track->bits > 0) parts.push_back(std::to_string(track->bits) + "-bit");
        parts.push_back(durationText(track->duration));
        parts.push_back(megabytes(track->size));
        std::string format;
        for (const auto& part : parts) {
            if (part.empty()) continue;
            format += (format.empty() ? "" : "   |   ") + part;
        }
        infoFormat_.set_text(format);
        infoPath_.set_text(track->path);
        infoIssue_.set_text(track->issue);
    } else {
        infoTitle_.set_text("Select an audio file");
        infoArtist_.set_text("Add files to a playlist, then double-click a row to listen.");
        infoFormat_.set_text("RAW / PCM, WAV, MP3, WMA, FLAC, OGG and M4A  |  Mono and stereo playback");
        infoPath_.set_text("");
        infoIssue_.set_text("");
    }
    for (auto* text : {&infoTitle_, &infoArtist_, &infoFormat_, &infoPath_}) text->set_tooltip_text(text->get_text());
    infoIssue_.set_visible(track && !track->issue.empty());
    updateLyrics(true);
    loadArtwork();
    updateEditing();
}

void Window::updateLyrics(bool force)
{
    const auto* track = selectedTrack();
    const auto id = track ? track->id : "";
    if (id != lyricsTrack_ || force) {
        if (id != lyricsTrack_) {
            lyricsTrack_ = id;
            lyrics_ = track ? loadLyrics(track->path) : Lyrics{};
            if (!lyrics_.warning.empty()) report(lyrics_.warning, true);
            clearRows(lyricsRows_);
            for (const auto& line : lyrics_.lines) {
                auto* text = Gtk::make_managed<Gtk::Label>(line.text);
                text->set_xalign(0);
                text->set_wrap(true);
                lyricsRows_.append(*text);
            }
            lyricsRows_.set_tooltip_text(lyrics_.source);
            currentLyric_ = -1;
        }
        lyricsPanel_.set_visible(!lyrics_.lines.empty() && settings_.showLyrics);
    }
    const bool current = track && selected_ == playingList_ && id == playingId_;
    const int index = lyrics_.find(current ? player_.position() : -1);
    if (index == currentLyric_) return;
    if (auto* old = lyricsRows_.get_row_at_index(currentLyric_)) old->get_child()->remove_css_class("current-lyric");
    currentLyric_ = index;
    if (auto* row = lyricsRows_.get_row_at_index(index)) {
        row->get_child()->add_css_class("current-lyric");
        // Keep the current line centered like WPlayer's lyrics list.
        Glib::signal_idle().connect_once([this, index] {
            auto* target = lyricsRows_.get_row_at_index(index);
            if (!target || index != currentLyric_) return;
            double x = 0, y = 0;
            if (!target->translate_coordinates(lyricsRows_, 0, 0, x, y)) return;
            auto adjustment = lyricsScroll_.get_vadjustment();
            adjustment->set_value(std::clamp(y + target->get_height() / 2.0 - adjustment->get_page_size() / 2,
                                             adjustment->get_lower(), adjustment->get_upper() - adjustment->get_page_size()));
        });
    }
}

void Window::updateInfoVisibility()
{
    details_.set_visible(settings_.infoExpanded);
    const bool expanded = settings_.infoExpanded;
    buttonIcon(infoButton_, expanded ? "Hide file information" : "Show file information",
               expanded ? "pan-down-symbolic" : "pan-up-symbolic");
    layoutApplied_ = false;
}

void Window::updatePlayback()
{
    const auto* track = playingTrack();
    const auto* list = playingPlaylist();
    nowPlayingText_.set_text(track && list ? list->name + "  /  " + fileName(track->path) : "No track playing");
    nowPlaying_.set_sensitive(track && list);
    const auto state = player_.state();
    const auto position = player_.position();
    const auto duration = player_.duration();
    playbackState_.set_text(state == Player::State::Opening ? "Opening..." : state == Player::State::Playing ? "Playing" :
        !track ? "Stopped" : state == Player::State::Paused && position > 0 ? "Paused" : "Stopped");
    const bool playing = state == Player::State::Playing || state == Player::State::Opening;
    buttonIcon(play_, playing ? "Pause" : "Play", playing ? "media-playback-pause-symbolic" : "media-playback-start-symbolic",
               playing ? "Pause (Space)" : "Play (Space)");
    position_.set_sensitive(track && duration > 0 && state != Player::State::Opening);
    if (!dragging_) {
        updatingPosition_ = true;
        position_.set_range(0, std::max(1.0, duration));
        position_.set_value(std::clamp(position, 0.0, std::max(1.0, duration)));
        updatingPosition_ = false;
        clock_.set_text(timeText(position) + " / " + timeText(duration));
    }
    rawStatus_.set_label("Raw " + std::to_string(settings_.raw.rate) + " Hz | " + (settings_.raw.channels == 2 ? "Stereo" : "Mono") +
                         " | " + std::to_string(settings_.raw.bits) + "-bit");
    updateLyrics();
}

void Window::saveSettings()
{
    rememberPlayingPosition();
    settings_.selected = selected_;
    settings_.order.clear();
    for (const auto& list : lists_) settings_.order.push_back(list.id);
    library_.save(settings_);
}

void Window::loadFormats()
{
    if (needsFormatProbe(settings_.formats, XPLAYER_VERSION)) {
        settings_.formats = {FormatProbeVersion, XPLAYER_VERSION, probeAudioExtensions()};
        // The rest of settings_ is still exactly as loaded, so this only adds the detected list.
        try { library_.save(settings_); }
        catch (const std::exception& error) { std::cerr << "xplayer: " << error.what() << '\n'; }
    }
    setAudioExtensions(settings_.formats.audioExtensions);
}

void Window::detectFormats()
{
    settings_.formats = {FormatProbeVersion, XPLAYER_VERSION, probeAudioExtensions()};
    setAudioExtensions(settings_.formats.audioExtensions);
    saveSettings();
    const auto& extensions = audioExtensions();
    std::string list;
    for (const auto& ext : extensions) list += (list.empty() ? "" : " ") + ext;
    const auto builtIn = baselineAudioExtensions().size();
    message("Supported formats", std::to_string(extensions.size()) + " audio extensions (" + std::to_string(builtIn) +
            " built in, " + std::to_string(extensions.size() - builtIn) + " detected):\n" + list);
    report("Detected " + std::to_string(extensions.size()) + " supported audio extensions");
}

void Window::saveLayout()
{
    if (!is_maximized()) {
        settings_.width = std::max(900, get_width());
        settings_.height = std::max(620, get_height());
    }
    settings_.playlistWidth = std::clamp(panels_.get_position(), 170, 440);
    if (settings_.infoExpanded && rightPanes_.get_height() > 0) {
        settings_.filePanelFraction = std::clamp(static_cast<double>(rightPanes_.get_position()) / rightPanes_.get_height(), 0.1, 0.9);
    }
}

std::vector<Track> Window::importTracks(const std::vector<std::filesystem::path>& files,
                                        const std::vector<Track>& existing, std::vector<std::string>& warnings)
{
    Playlist candidate{"", "", existing};
    std::vector<Track> added;
    for (const auto& file : files) {
        try {
            if (std::filesystem::is_directory(file)) {
                warnings.push_back("Folders are not added: " + file.string());
                continue;
            }
            if (!addTrack(candidate, file)) continue;
            auto& track = candidate.tracks.back();
            if (!probeTrack(track, settings_.raw)) warnings.push_back(fileName(track.path) + ": " + track.issue);
            added.push_back(track);
        } catch (const std::exception& error) {
            warnings.push_back(error.what());
        }
    }
    return added;
}

void Window::newPlaylist()
{
    auto window = dialog("New playlist", 720, 510);
    auto tracks = std::make_shared<std::vector<Track>>();
    auto* content = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 6);
    content->set_margin(14);
    window->set_child(*content);
    content->append(*label("Playlist name", "semibold"));
    auto* name = Gtk::make_managed<Gtk::Entry>();
    name->set_max_length(120);
    name->set_activates_default(true);
    accessibleName(*name, "Playlist name");
    content->append(*name);
    auto* tools = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 10);
    tools->set_margin_top(10);
    auto* add = Gtk::make_managed<Gtk::Button>("+ Add Files");
    accessibleName(*add, "Add playlist files");
    tools->append(*add);
    auto* hint = label("or drag audio files into the list below", "dim-label");
    tools->append(*hint);
    content->append(*tools);
    auto* overlay = Gtk::make_managed<Gtk::Overlay>();
    overlay->set_vexpand(true);
    overlay->set_margin_top(6);
    auto* scroll = Gtk::make_managed<Gtk::ScrolledWindow>();
    scroll->add_css_class("player-panel");
    auto* rows = Gtk::make_managed<Gtk::ListBox>();
    rows->set_selection_mode(Gtk::SelectionMode::NONE);
    accessibleName(*rows, "Playlist files");
    scroll->set_child(*rows);
    overlay->set_child(*scroll);
    auto* empty = Gtk::make_managed<Gtk::Label>("Drop RAW, WAV, MP3 or WMA files here.");
    empty->add_css_class("dim-label");
    empty->set_can_target(false);
    overlay->add_overlay(*empty);
    content->append(*overlay);
    auto* bottom = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
    bottom->set_margin_top(10);
    auto* count = label("0 files", "dim-label");
    count->set_hexpand(true);
    bottom->append(*count);
    auto* cancel = Gtk::make_managed<Gtk::Button>("Cancel");
    cancel->set_size_request(85, -1);
    bottom->append(*cancel);
    auto* save = Gtk::make_managed<Gtk::Button>("Create playlist");
    save->set_size_request(120, -1);
    save->add_css_class("suggested-action");
    bottom->append(*save);
    content->append(*bottom);
    window->set_default_widget(*save);

    auto refresh = std::make_shared<std::function<void()>>();
    *refresh = [tracks, rows, empty, count, refresh] {
        clearRows(*rows);
        for (std::size_t i = 0; i < tracks->size(); ++i) {
            const auto& track = (*tracks)[i];
            auto* row = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 10);
            row->set_margin_start(6);
            row->set_margin_end(6);
            auto* number = label(std::to_string(i + 1));
            number->set_width_chars(3);
            row->append(*number);
            auto* file = label(fileName(track.path));
            file->set_hexpand(true);
            file->set_tooltip_text(track.path);
            row->append(*file);
            auto* title = label(track.title);
            title->set_width_chars(18);
            row->append(*title);
            auto* length = label(durationText(track.duration));
            length->set_width_chars(7);
            row->append(*length);
            auto* type = label(formatText(track.path));
            type->set_width_chars(5);
            row->append(*type);
            auto* remove = Gtk::make_managed<Gtk::Button>();
            buttonIcon(*remove, "Remove playlist file", "edit-delete-symbolic", "Remove file");
            remove->add_css_class("flat");
            const auto id = track.id;
            remove->signal_clicked().connect([tracks, refresh, id] {
                Glib::signal_idle().connect_once([tracks, refresh, id] {
                    tracks->erase(std::remove_if(tracks->begin(), tracks->end(),
                        [&](const auto& item) { return item.id == id; }), tracks->end());
                    (*refresh)();
                });
            });
            row->append(*remove);
            rows->append(*row);
        }
        count->set_text(std::to_string(tracks->size()) + " files");
        empty->set_visible(tracks->empty());
    };
    (*refresh)();
    auto addPathsToDialog = [this, tracks, refresh, raw = window.get()](const std::vector<std::filesystem::path>& paths) {
        std::vector<std::string> warnings;
        auto added = importTracks(paths, *tracks, warnings);
        tracks->insert(tracks->end(), added.begin(), added.end());
        (*refresh)();
        if (!warnings.empty()) {
            std::string text;
            for (std::size_t i = 0; i < warnings.size() && i < 12; ++i) text += warnings[i] + "\n";
            auto alert = Gtk::AlertDialog::create("File import notes");
            alert->set_detail(text);
            alert->show(*raw);
        }
    };
    add->signal_clicked().connect([this, addPathsToDialog] { chooseFiles("Add audio files", addPathsToDialog); });
    auto drop = Gtk::DropTarget::create(GDK_TYPE_FILE_LIST, Gdk::DragAction::COPY);
    drop->signal_drop().connect([addPathsToDialog](const Glib::ValueBase& value, double, double) {
        const auto paths = droppedFiles(value);
        if (paths.empty()) return false;
        Glib::signal_idle().connect_once([addPathsToDialog, paths] { addPathsToDialog(paths); });
        return true;
    }, false);
    overlay->add_controller(drop);
    cancel->signal_clicked().connect([raw = window.get()] { raw->close(); });
    const auto create = [this, raw = window.get(), name, tracks] {
        const auto value = trimmed(name->get_text());
        if (value.empty()) {
            auto alert = Gtk::AlertDialog::create("Enter a playlist name.");
            alert->show(*raw);
            name->grab_focus();
            return;
        }
        if (std::any_of(lists_.begin(), lists_.end(), [&](const auto& list) { return lowerText(list.name) == lowerText(value); })) {
            auto alert = Gtk::AlertDialog::create("A playlist with that name already exists. Choose another name.");
            alert->show(*raw);
            name->grab_focus();
            return;
        }
        if (!safe([&] {
            Playlist created{newId(), value, *tracks};
            library_.save(created);
            selected_ = created.id;
            lists_.push_back(std::move(created));
            saveSettings();
            rebuildLists();
            rebuildTracks();
            report("Created \"" + value + "\"");
        })) return;
        raw->close();
    };
    save->signal_clicked().connect(create);
    name->signal_activate().connect(create);
    window->present();
    name->grab_focus();
}

void Window::renamePlaylist(const std::string& id)
{
    auto* list = findPlaylist(id);
    if (!list) return;
    auto window = dialog("Rename playlist", 380);
    window->set_resizable(false);
    auto* content = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 8);
    content->set_margin(16);
    window->set_child(*content);
    content->append(*label("Playlist name"));
    auto* name = Gtk::make_managed<Gtk::Entry>();
    name->set_text(list->name);
    name->set_max_length(120);
    accessibleName(*name, "Playlist name");
    content->append(*name);
    auto* buttons = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
    buttons->set_halign(Gtk::Align::END);
    buttons->set_margin_top(10);
    auto* cancel = Gtk::make_managed<Gtk::Button>("Cancel");
    cancel->set_size_request(85, -1);
    auto* save = Gtk::make_managed<Gtk::Button>("Rename");
    save->set_size_request(85, -1);
    save->add_css_class("suggested-action");
    buttons->append(*cancel);
    buttons->append(*save);
    content->append(*buttons);
    cancel->signal_clicked().connect([raw = window.get()] { raw->close(); });
    const auto apply = [this, raw = window.get(), name, id] {
        const auto value = trimmed(name->get_text());
        if (value.empty()) return;
        if (!safe([&] {
            auto* target = findPlaylist(id);
            if (!target) throw std::runtime_error("The playlist no longer exists.");
            if (std::any_of(lists_.begin(), lists_.end(), [&](const auto& list) {
                    return list.id != id && lowerText(list.name) == lowerText(value); })) {
                throw std::runtime_error("A playlist with that name already exists.");
            }
            auto changed = *target;
            changed.name = value;
            library_.save(changed);
            *target = std::move(changed);
            rebuildLists();
            if (id == selected_) {
                playlistHeading_.set_text(value);
                playlistHeading_.set_tooltip_text(value);
            }
            updatePlayback();
            report("Renamed playlist to \"" + value + "\"");
        })) return;
        raw->close();
    };
    save->signal_clicked().connect(apply);
    name->signal_activate().connect(apply);
    window->present();
    name->grab_focus();
    name->select_region(0, -1);
}

void Window::deletePlaylist(const std::string& id)
{
    auto* list = findPlaylist(id);
    if (!list) return;
    auto alert = Gtk::AlertDialog::create("Delete playlist \"" + list->name + "\"?");
    alert->set_detail("Your audio files will not be deleted.");
    alert->set_buttons({"No", "Yes"});
    alert->set_cancel_button(0);
    alert->set_default_button(0);
    alert->choose(*this, [this, alert, id](const Glib::RefPtr<Gio::AsyncResult>& result) {
        int response = 0;
        try { response = alert->choose_finish(result); }
        catch (const Glib::Error&) { return; }
        if (response != 1) return;
        safe([&] {
            auto it = std::find_if(lists_.begin(), lists_.end(), [&](const auto& value) { return value.id == id; });
            if (it == lists_.end()) return;
            library_.remove(*it);
            settings_.forget(id);
            if (playingList_ == id) {
                player_.close();
                resumeAt_ = -1;
                playingList_.clear();
                playingId_.clear();
                order_.reset();
            }
            lists_.erase(it);
            if (selected_ == id) selected_ = lists_.empty() ? "" : lists_.front().id;
            saveSettings();
            rebuildLists();
            rebuildTracks();
            updatePlayback();
            report("Playlist deleted; audio files kept");
        });
    });
}

void Window::chooseFiles(const std::string& title, const std::function<void(std::vector<std::filesystem::path>)>& done)
{
    auto chooser = Gtk::FileDialog::create();
    chooser->set_title(title);
    chooser->set_accept_label("Add files");
    chooser->set_modal(true);
    chooser->set_filters(audioFilters());
    Gtk::Window* parent = this;
    for (auto it = dialogs_.rbegin(); it != dialogs_.rend(); ++it) {
        if ((*it)->get_visible()) { parent = it->get(); break; }
    }
    chooser->open_multiple(*parent, [this, chooser, done](const Glib::RefPtr<Gio::AsyncResult>& result) {
        std::vector<Glib::RefPtr<Gio::File>> files;
        try { files = chooser->open_multiple_finish(result); }
        catch (const Glib::Error&) { return; }
        safe([&] {
            std::vector<std::filesystem::path> paths;
            for (const auto& file : files) {
                const auto path = file->get_path();
                if (path.empty()) throw std::runtime_error("Choose local audio files.");
                paths.emplace_back(path);
            }
            done(paths);
        });
    });
}

void Window::addFilesClicked()
{
    if (!selectedPlaylist()) { newPlaylist(); return; }
    chooseFiles("Add files to playlist", [this](const std::vector<std::filesystem::path>& paths) { addPaths(paths); });
}

void Window::addPaths(const std::vector<std::filesystem::path>& files)
{
    auto* target = selectedPlaylist();
    if (!target) { report("Create or select a playlist before adding files"); return; }
    if (files.empty()) return;
    report("Reading audio information...");
    std::vector<std::string> warnings;
    const auto added = importTracks(files, target->tracks, warnings);
    auto candidate = *target;
    candidate.tracks.insert(candidate.tracks.end(), added.begin(), added.end());
    library_.save(candidate);
    const auto keep = selectedTrackId_;
    *target = std::move(candidate);
    rebuildLists();
    rebuildTracks(keep);
    report("Added " + std::to_string(added.size()) + " file(s) to " + target->name);
    if (!warnings.empty()) {
        std::string text;
        for (std::size_t i = 0; i < warnings.size() && i < 15; ++i) text += warnings[i] + "\n";
        message("File import notes", text);
    }
}

void Window::openFiles(const std::vector<std::filesystem::path>& files)
{
    if (files.empty()) return;
    safe([&] {
        if (!selectedPlaylist()) {
            Playlist created{newId(), "Default", {}};
            library_.save(created);
            selected_ = created.id;
            lists_.push_back(std::move(created));
            saveSettings();
            rebuildLists();
            rebuildTracks();
        }
        addPaths(files);
    });
}

void Window::removeTracks(const std::vector<std::string>& ids)
{
    auto* list = selectedPlaylist();
    if (!list || ids.empty()) return;
    const std::set<std::string> removed(ids.begin(), ids.end());
    auto changed = *list;
    changed.tracks.erase(std::remove_if(changed.tracks.begin(), changed.tracks.end(),
        [&](const auto& item) { return removed.count(item.id) > 0; }), changed.tracks.end());
    const auto count = list->tracks.size() - changed.tracks.size();
    if (count == 0) return;
    library_.save(changed);
    if (list->id == playingList_ && removed.count(playingId_)) {
        player_.close();
        playingList_.clear();
        playingId_.clear();
    }
    // Keep the selection near the removed rows.
    std::size_t first = list->tracks.size();
    for (std::size_t i = 0; i < list->tracks.size(); ++i) if (removed.count(list->tracks[i].id)) { first = i; break; }
    *list = std::move(changed);
    const auto keep = list->tracks.empty() ? "" : list->tracks[std::min(first, list->tracks.size() - 1)].id;
    rebuildLists();
    rebuildTracks(removed.count(selectedTrackId_) ? keep : selectedTrackId_);
    updatePlayback();
    report("Removed " + std::to_string(count) + " file(s) from playlist; audio files kept");
}

void Window::moveTrack(int direction)
{
    auto* list = selectedPlaylist();
    auto* track = selectedTrack();
    if (!list || !track) return;
    const auto id = track->id;
    const auto index = static_cast<int>(track - list->tracks.data());
    const auto target = index + direction;
    if (target < 0 || target >= static_cast<int>(list->tracks.size())) return;
    auto changed = *list;
    std::swap(changed.tracks[static_cast<std::size_t>(index)], changed.tracks[static_cast<std::size_t>(target)]);
    library_.save(changed);
    *list = std::move(changed);
    rebuildTracks(id);
}

void Window::playSelected()
{
    if (auto* track = selectedTrack()) playTrack(selected_, track->id);
}

void Window::playTrack(const std::string& playlistId, const std::string& trackId, bool recordSelection, bool resume)
{
    auto* list = findPlaylist(playlistId);
    auto* track = findTrack(list, trackId);
    if (!track) return;
    // Arguments can alias playingId_ during repeat-one, so copy before changing state.
    const auto id = track->id;
    const auto listId = list->id;
    const auto path = track->path;
    rememberPlayingPosition();
    // Playing a playlist's remembered file resumes it, unless that file is already open (which restarts it).
    const auto* memory = settings_.recall(listId);
    double start = resume && memory && memory->track == id && (playingList_ != listId || playingId_ != id) ? memory->position : 0;
    if (track->duration > 0 && start >= track->duration - 0.5) start = 0;
    if (playingList_ != listId) order_.reset();
    playingList_ = listId;
    if (recordSelection) order_.select(id);
    resumeAt_ = -1;
    try { player_.open(path, settings_.raw, start <= 0); }
    catch (...) {
        playingId_.clear();
        playingList_.clear();
        refreshPlayingMarks();
        updatePlayback();
        report("Playback failed");
        throw;
    }
    playingId_ = id;
    if (start > 0) {
        resumeAt_ = start;
        resumePlay_ = true;
    }
    dragging_ = false;
    metadataSaved_ = false;
    lastState_ = Player::State::Opening;
    settings_.lastPlaylist = listId;
    settings_.lastTrack = id;
    settings_.remember(listId, id, start);
    safe([&] { saveSettings(); });
    refreshPlayingMarks();
    updatePlayback();
    report(start > 0 ? "Resuming " + fileName(path) + " at " + timeText(start) : "Opening " + fileName(path));
}

std::string Window::rememberedTrack(const std::string& playlist) const
{
    if (const auto* memory = settings_.recall(playlist)) return memory->track;
    return playlist == settings_.lastPlaylist ? settings_.lastTrack : std::string{};
}

void Window::rememberSelection()
{
    if (!selectedTrack()) return;
    const auto* memory = settings_.recall(selected_);
    double position = memory && memory->track == selectedTrackId_ ? memory->position : 0;
    const auto state = player_.state();
    if (selected_ == playingList_ && selectedTrackId_ == playingId_ && resumeAt_ < 0 &&
        (state == Player::State::Playing || state == Player::State::Paused || state == Player::State::Stopped)) {
        position = player_.position();
    }
    settings_.remember(selected_, selectedTrackId_, position);
}

void Window::rememberPlayingPosition()
{
    const auto state = player_.state();
    if (resumeAt_ >= 0 || !playingTrack() ||
        (state != Player::State::Playing && state != Player::State::Paused && state != Player::State::Stopped)) return;
    // Only the playlist's remembered file keeps a position; browsing to another file in it replaces the memory.
    for (auto& entry : settings_.playlistMemory) {
        if (entry.playlist == playingList_ && entry.track == playingId_) entry.position = std::max(0.0, player_.position());
    }
}

void Window::togglePlayback()
{
    if (playingTrack()) {
        if (player_.state() == Player::State::Failed) { playTrack(playingList_, playingId_, false); return; }
        if (player_.state() == Player::State::Playing || player_.state() == Player::State::Opening) {
            resumePlay_ = false;
            player_.pause();
        }
        else player_.play();
        updatePlayback();
        return;
    }
    auto* list = selectedPlaylist();
    if (!list || list->tracks.empty()) return;
    const auto* track = selectedTrack();
    playTrack(selected_, track ? track->id : list->tracks.front().id);
}

std::vector<std::string> Window::queue() const
{
    std::vector<std::string> ids;
    const auto list = std::find_if(lists_.begin(), lists_.end(), [&](const auto& value) { return value.id == playingList_; });
    if (list != lists_.end()) for (const auto& track : list->tracks) ids.push_back(track.id);
    return ids;
}

void Window::advance(bool previous, bool ended)
{
    if (!playingPlaylist()) {
        if (!selectedPlaylist()) return;
        playingList_ = selected_;
        order_.reset();
    }
    const auto current = playingTrack() ? playingId_ : std::string{};
    const auto next = previous ? order_.previous(queue(), current, settings_.mode) :
                                 order_.next(queue(), current, settings_.mode, ended);
    if (!next) {
        if (playingTrack()) player_.stop();
        updatePlayback();
        report(settings_.mode == Mode::SingleFile ? "End of file" : "End of playlist");
        return;
    }
    if (selected_ == playingList_) selectTrackRow(*next, true);
    playTrack(playingList_, *next, false, false);
}

void Window::seekBy(double seconds)
{
    if (playingTrack() && player_.state() != Player::State::Closed) player_.seek(player_.position() + seconds);
}

void Window::showPlaying()
{
    if (!playingTrack()) return;
    if (selected_ != playingList_) {
        selected_ = playingList_;
        rebuildLists();
        rebuildTracks(playingId_);
        safe([&] { saveSettings(); });
    } else {
        rebuilding_ = true;
        trackSelection_->unselect_all();
        rebuilding_ = false;
        selectTrackRow(playingId_, true);
    }
    trackView_.grab_focus();
}

void Window::toggleMute()
{
    if (volume_.get_value() > 0) {
        unmutedVolume_ = volume_.get_value();
        volume_.set_value(0);
    } else volume_.set_value(unmutedVolume_ > 0 ? unmutedVolume_ : 0.75);
}

void Window::openXsap()
{
    const auto* track = selectedTrack();
    if (!track) return;
    const auto path = track->path;
    std::string executable;
    try { executable = findXsap(settings_.xsap, executable_); }
    catch (const std::exception&) {
        auto chooser = Gtk::FileDialog::create();
        chooser->set_title("Locate XSap");
        chooser->set_modal(true);
        chooser->open(*this, [this, chooser, path](const Glib::RefPtr<Gio::AsyncResult>& result) {
            Glib::RefPtr<Gio::File> file;
            try { file = chooser->open_finish(result); }
            catch (const Glib::Error&) { return; }
            safe([&] {
                const auto located = findXsap(file->get_path(), executable_);
                settings_.xsap = file->get_path();
                saveSettings();
                launchXsap(located, path);
                report("Sent original file to XSap: " + fileName(path));
            });
        });
        return;
    }
    launchXsap(executable, path);
    report("Sent original file to XSap: " + fileName(path));
}

void Window::showFile()
{
    const auto* track = selectedTrack();
    if (!track) return;
    const auto uri = Gio::File::create_for_path(track->path)->get_uri();
    GError* error = nullptr;
    GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
    GVariant* reply = nullptr;
    if (bus) {
        const gchar* uris[] = {uri.c_str(), nullptr};
        reply = g_dbus_connection_call_sync(bus, "org.freedesktop.FileManager1", "/org/freedesktop/FileManager1",
            "org.freedesktop.FileManager1", "ShowItems", g_variant_new("(^ass)", uris, ""), nullptr,
            G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, &error);
        g_object_unref(bus);
    }
    if (error) g_error_free(error);
    if (reply) { g_variant_unref(reply); return; }
    // No file manager service: open the containing folder instead.
    Gio::AppInfo::launch_default_for_uri(Gio::File::create_for_path(
        std::filesystem::path(track->path).parent_path().string())->get_uri());
}

void Window::openLibraryFolder()
{
    Gio::AppInfo::launch_default_for_uri(Gio::File::create_for_path(library_.root().string())->get_uri());
}

void Window::popupTrackMenu(double x, double y)
{
    if (!selectedPlaylist()) return;
    if (auto* picked = trackView_.pick(x, y)) {
        for (Gtk::Widget* widget = picked; widget && widget != &trackView_; widget = widget->get_parent()) {
            const auto found = cells_.find(widget);
            if (found == cells_.end()) continue;
            const auto position = found->second->get_position();
            if (position != GTK_INVALID_LIST_POSITION && !trackSelection_->is_selected(position)) {
                if (const auto item = trackStore_->get_item(position)) selectTrackRow(item->id, false);
            }
            break;
        }
    }
    if (!selectedTrack()) return;
    trackMenu_.set_pointing_to(Gdk::Rectangle(static_cast<int>(x), static_cast<int>(y), 1, 1));
    trackMenu_.popup();
}

void Window::helpTopics()
{
    static const char* const Markup =
        "# XPlayer Help\n"
        "XPlayer plays your audio files from playlists. Playlists, settings and remembered positions are kept "
        "in the library folder, %LIBRARY%, and saved as you go.\n"

        "## The window\n"
        "- **Playlists** (left): **+** creates a playlist. Each playlist's **...** menu renames or deletes it. "
        "Drag a playlist name to reorder the list.\n"
        "- **Files** (upper right): **+** or drag-and-drop adds files; the pencil edits file properties and "
        "the refresh icon fetches properties online. Click a column heading to sort the view; the number "
        "column is the playing order. Drag rows to reorder them.\n"
        "- **Information** (lower right): title, artist and album, format, path, cover art and lyrics. The "
        "chevron beside the playing file name folds it away; click that name to jump to the playing file.\n"
        "- **Toolbar** (bottom): previous and next track, five seconds back or forward, stop, play and pause, "
        "volume and mute, and the position bar for seeking.\n"
        "Both dividers can be dragged. Each playlist remembers its own selected file and position, so "
        "switching away and back returns to where you were.\n"

        "## Playing\n"
        "Double-click a file to play it. The playback mode decides what happens at the end of a track:\n"
        "One file only\tPlay the current file once, then stop\n"
        "In order\tNext file; stop at the end of the list\n"
        "List loop\tNext file; start again at the end of the list\n"
        "Shuffle\tEvery file once per cycle, then reshuffle\n"
        "Random\tA fresh random choice each time; files can repeat\n"
        "One file loop\tRepeat the current file\n"
        "Browsing another playlist does not change what is playing.\n"
        "WAV and headerless RAW/PCM always play; MP3, WMA, AAC, AIFF, FLAC, M4A, Ogg, Opus and others play when "
        "GStreamer has their decoders (**Options > Detect Supported Formats**). The RAW sample rate, channels and "
        "bits are set in **Options > Audio and XSap settings**, or by clicking the RAW readout.\n"

        "## Files and properties\n"
        "Right-click a file for **Play**, **Open in XSap**, **Show in file manager**, **Edit file properties**, "
        "**Fetch property**, **Move up**, **Move down** and **Remove**. Removing takes the entry off the "
        "playlist; the audio file is not deleted.\n"
        "**Edit file properties** changes the file name, title, artist and album of one file, or the artist "
        "and album of several. Only checked fields are written, without re-encoding the audio.\n"

        "## Lyrics and online lookup\n"
        "Lyrics come from a .lrc file with the same name as the audio file, or from lyrics embedded in the "
        "file's tags. Timed lyrics follow the music with the current line in bold. When the information "
        "panel is wide enough they appear beside the information lines, otherwise underneath them. **Options "
        "> Show lyrics** hides them.\n"
        "- **Fetch property** looks up one file: pick a match, choose the fields to write, and preview and "
        "save a lyrics version.\n"
        "- The **refresh icon** fetches confident matches for the whole playlist, without renaming files or "
        "replacing existing lyrics and pictures.\n"
        "Lookups use LRCLIB for properties and lyrics, and MusicBrainz with the Cover Art Archive for "
        "pictures. NetEase Cloud Music lyrics can be added in **Options > Audio and XSap settings**. Only "
        "titles, artists and albums are sent; nothing is fetched unless you ask.\n"

        "## Appearance and XSap\n"
        "**Options > Appearance** chooses Light, Dark or Follow system, and a Blue, Green, Red, Purple or "
        "Grey accent. **Open in XSap** opens the original file in XSap, found on the PATH, beside XPlayer, in a "
        "sibling xsap folder, or set in Options.\n"

        "## Shortcut keys\n"
        "### Playing\n"
        "Space\tPlay or pause\n"
        "Ctrl+Left\tPrevious track\n"
        "Ctrl+Right\tNext track\n"
        "Double-click a file\tPlay that file\n"
        "### Playlists and files\n"
        "Ctrl+N\tNew playlist\n"
        "Ctrl+O\tAdd files\n"
        "Delete\tRemove the selected files from the playlist\n"
        "Ctrl+A\tSelect all files\n"
        "Up, Down, Page Up, Page Down, Home, End\tMove in the playlist or file list; Shift extends the selection\n"
        "Shift+F10 or Menu key\tFile context menu\n"
        "### Window\n"
        "F10\tMenu bar\n"
        "F1\tHelp Topics\n"
        "Esc\tClose the Help Topics window\n"
        "Alt+X\tExit\n";
    std::string text = Markup;
    const auto at = text.find("%LIBRARY%");
    text.replace(at, 9, library_.root().string());
    const auto accent = AccentColors[std::clamp(settings_.accent, 0, 4)];
    const bool dark = isDark();
    const auto color = [](const char* css) { return wavedsp::HelpColor(css); };
    const wavedsp::HelpTheme theme{color(dark ? "#1A1D23" : "#FFFFFF"), color(dark ? "#F0F3F8" : "#202A36"),
                                   color(dark ? accent[5] : accent[0]),  color(dark ? accent[5] : accent[0]),
                                   color(dark ? "#B5BFCE" : "#586575"),  color(dark ? "#282D36" : "#EEF0F3"), dark};
    wavedsp::ShowHelp(*this, "XPlayer Help Topics", text, theme, "org.tianwang.xplayer");
}

/*
 * The About box shared with WinMDV, WPlayer, WVista and xmdv: icon, name in the accent colour, subtitle, version,
 * copyright and author, with OK centred below. Esc or Enter closes it; keys and modes are in Help Topics.
 */
void Window::about()
{
    const std::string product = "XPlayer";
    auto window = dialog("About " + product, -1);
    window->set_resizable(false);
    auto* outer = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 18);
    outer->set_margin(22);
    auto* row = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 22);
    auto* icon = Gtk::make_managed<Gtk::Image>();
    icon->set_from_icon_name("org.tianwang.xplayer");
    icon->set_pixel_size(64);
    icon->set_valign(Gtk::Align::START);
    accessibleName(*icon, product + " icon");
    row->append(*icon);
    auto* text = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 6);
    const auto addLine = [text](const std::string& value) {
        auto* line = Gtk::make_managed<Gtk::Label>(value);
        line->set_xalign(0);
        text->append(*line);
        return line;
    };
    addLine(product)->add_css_class("about-title");
    addLine("Playlist-focused audio player");
    addLine("Version " XPLAYER_VERSION);
    addLine("Copyright 2026 Tian Wang");
    addLine("Tian Wang @ Bellevue WA, USA")->set_margin_top(10);
    row->append(*text);
    outer->append(*row);
    auto* ok = Gtk::make_managed<Gtk::Button>("OK");
    ok->set_size_request(90, 30);
    ok->set_halign(Gtk::Align::CENTER);
    ok->signal_clicked().connect([raw = window.get()] { raw->close(); });
    outer->append(*ok);
    window->set_child(*outer);
    window->set_default_widget(*ok);
    window->present();
    ok->grab_focus();
}

void Window::options()
{
    auto window = dialog("XPlayer settings", 560);
    window->set_resizable(false);
    auto* content = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 6);
    content->set_margin(16);
    window->set_child(*content);
    content->append(*label("Raw PCM format", "section-title"));
    content->append(*wrapped("Headerless integer PCM, little-endian; 8-bit is unsigned.\n"
        "Applies to all .raw and .pcm files. WAV/MP3/WMA use their own format.", "dim-label"));
    auto* raw = Gtk::make_managed<Gtk::Grid>();
    raw->set_column_spacing(12);
    raw->set_row_spacing(5);
    raw->set_column_homogeneous(true);
    raw->set_margin_top(6);
    raw->attach(*label("Sample rate (Hz)"), 0, 0);
    raw->attach(*label("Channels"), 1, 0);
    raw->attach(*label("Bit depth"), 2, 0);
    auto* rate = Gtk::make_managed<Gtk::ComboBoxText>(true);
    for (const auto* value : {"8000", "12000", "16000", "22050", "24000", "32000", "44100", "48000", "96000", "192000"}) rate->append(value);
    rate->get_entry()->set_text(std::to_string(settings_.raw.rate));
    accessibleName(*rate, "Raw sample rate");
    auto* channels = Gtk::make_managed<Gtk::ComboBoxText>();
    channels->append("Mono (1)");
    channels->append("Stereo (2)");
    channels->set_active(settings_.raw.channels - 1);
    accessibleName(*channels, "Raw channels");
    auto* bits = Gtk::make_managed<Gtk::ComboBoxText>();
    for (const auto* text : {"8", "16", "24", "32"}) bits->append(text);
    bits->set_active(settings_.raw.bits / 8 - 1);
    accessibleName(*bits, "Raw bit depth");
    raw->attach(*rate, 0, 1);
    raw->attach(*channels, 1, 1);
    raw->attach(*bits, 2, 1);
    content->append(*raw);
    auto* xsapTitle = label("XSap executable", "section-title");
    xsapTitle->set_margin_top(18);
    content->append(*xsapTitle);
    auto* pathRow = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
    auto* xsap = Gtk::make_managed<Gtk::Entry>();
    xsap->set_text(settings_.xsap);
    xsap->set_hexpand(true);
    accessibleName(*xsap, "XSap executable");
    pathRow->append(*xsap);
    auto* browse = Gtk::make_managed<Gtk::Button>("Browse...");
    pathRow->append(*browse);
    content->append(*pathRow);
    content->append(*wrapped("Leave blank to find XSap on PATH, beside XPlayer or in a sibling xsap folder. "
        "Files are sent unchanged; XSap decides which formats it can open.", "dim-label"));
    auto* appearanceTitle = label("Appearance", "section-title");
    appearanceTitle->set_margin_top(18);
    content->append(*appearanceTitle);
    auto* appearance = Gtk::make_managed<Gtk::Grid>();
    appearance->set_column_spacing(12);
    appearance->set_row_spacing(5);
    appearance->set_column_homogeneous(true);
    appearance->attach(*label("Theme"), 0, 0);
    appearance->attach(*label("Color scheme"), 1, 0);
    auto* theme = Gtk::make_managed<Gtk::ComboBoxText>();
    for (const auto* text : {"Follow system", "Light", "Dark"}) theme->append(text);
    theme->set_active(settings_.theme);
    accessibleName(*theme, "Theme");
    auto* accent = Gtk::make_managed<Gtk::ComboBoxText>();
    for (const auto* text : AccentNames) accent->append(text);
    accent->set_active(settings_.accent);
    accessibleName(*accent, "Color scheme");
    appearance->attach(*theme, 0, 1);
    appearance->attach(*accent, 1, 1);
    content->append(*appearance);
    auto* onlineTitle = label("Online lookup", "section-title");
    onlineTitle->set_margin_top(18);
    content->append(*onlineTitle);
    auto* netEase = Gtk::make_managed<Gtk::CheckButton>("Also search NetEase Cloud Music for lyrics");
    netEase->set_active(settings_.netEaseLyrics);
    content->append(*netEase);
    content->append(*wrapped("Off by default. Better coverage for Chinese songs. Uses NetEase's unofficial, undocumented web API, "
        "which may change or stop working at any time. Only song title and artist are sent.", "dim-label"));
    auto* buttons = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
    buttons->set_halign(Gtk::Align::END);
    buttons->set_margin_top(20);
    auto* cancel = Gtk::make_managed<Gtk::Button>("Cancel");
    cancel->set_size_request(85, -1);
    auto* save = Gtk::make_managed<Gtk::Button>("Save");
    save->set_size_request(85, -1);
    save->add_css_class("suggested-action");
    buttons->append(*cancel);
    buttons->append(*save);
    content->append(*buttons);
    window->set_default_widget(*save);

    browse->signal_clicked().connect([xsap, raw = window.get()] {
        auto chooser = Gtk::FileDialog::create();
        chooser->set_title("Locate XSap");
        chooser->set_modal(true);
        chooser->open(*raw, [chooser, xsap](const Glib::RefPtr<Gio::AsyncResult>& result) {
            try { xsap->set_text(chooser->open_finish(result)->get_path()); }
            catch (const Glib::Error&) {}
        });
    });
    cancel->signal_clicked().connect([raw = window.get()] { raw->close(); });
    save->signal_clicked().connect([this, raw = window.get(), rate, channels, bits, xsap, theme, accent, netEase] {
        const auto rateText = trimmed(rate->get_entry()->get_text());
        char* end = nullptr;
        const long value = std::strtol(rateText.c_str(), &end, 10);
        if (rateText.empty() || *end != '\0' || value < 8000 || value > 192000) {
            Gtk::AlertDialog::create("Enter a sample rate between 8000 and 192000 Hz.")->show(*raw);
            return;
        }
        const auto path = trimmed(xsap->get_text());
        if (!path.empty()) {
            try { findXsap(path, executable_); }
            catch (const std::exception&) {
                Gtk::AlertDialog::create("Choose an existing XSap executable or leave the path blank.")->show(*raw);
                return;
            }
        }
        auto changed = settings_;
        changed.raw = {static_cast<int>(value), channels->get_active_row_number() + 1, (bits->get_active_row_number() + 1) * 8};
        changed.xsap = path;
        changed.theme = theme->get_active_row_number();
        changed.accent = accent->get_active_row_number();
        changed.netEaseLyrics = netEase->get_active();
        const bool rawChanged = changed.raw.rate != settings_.raw.rate || changed.raw.channels != settings_.raw.channels ||
                                changed.raw.bits != settings_.raw.bits;
        if (!safe([&] {
            changed.validate();
            library_.save(changed);
        })) return;
        settings_ = changed;
        applyAppearance();
        if (rawChanged) {
            for (auto& list : lists_) for (auto& track : list.tracks) if (isRaw(track.path)) refreshLocalMetadata(track, settings_.raw);
            rebuildTracks(selectedTrackId_);
            if (const auto* current = playingTrack(); current && isRaw(current->path)) {
                const bool resume = player_.state() == Player::State::Playing || player_.state() == Player::State::Opening;
                player_.open(current->path, settings_.raw, resume);
                metadataSaved_ = false;
            }
        }
        updatePlayback();
        report("Settings saved");
        raw->close();
    });
    window->present();
}

bool Window::onKey(guint key, Gdk::ModifierType state)
{
    const auto modifiers = state & (Gdk::ModifierType::CONTROL_MASK | Gdk::ModifierType::ALT_MASK |
                                    Gdk::ModifierType::SHIFT_MASK | Gdk::ModifierType::SUPER_MASK);
    if ((key == GDK_KEY_Menu && modifiers == Gdk::ModifierType{}) ||
        (key == GDK_KEY_F10 && modifiers == Gdk::ModifierType::SHIFT_MASK)) {
        auto* focus = get_focus();
        if (!focus || !(focus == &trackView_ || focus->is_ancestor(trackView_)) || !selectedTrack()) return false;
        double x = 24, y = 24;
        if (focus != &trackView_) {
            double fx = x, fy = y;
            if (pointIn(*focus, trackView_, 8, 8, fx, fy)) {
                x = fx;
                y = fy;
            }
        }
        trackMenu_.set_pointing_to(Gdk::Rectangle(static_cast<int>(x), static_cast<int>(y), 1, 1));
        trackMenu_.popup();
        return true;
    }
    if (modifiers != Gdk::ModifierType{}) return false;
    if (key != GDK_KEY_space && key != GDK_KEY_Delete && key != GDK_KEY_KP_Delete) return false;
    auto* focus = get_focus();
    if (focus && keyboardBusy(focus->gobj())) return false;
    if (key == GDK_KEY_space) {
        safe([&] { togglePlayback(); });
        return true;
    }
    if (focus && (focus == &trackView_ || focus->is_ancestor(trackView_))) {
        safe([&] { removeTracks(selectedTrackIds()); });
        return true;
    }
    return false;
}

namespace {
using Completion = std::function<void()>;

// Runs action on the UI thread unless the window owning alive has been destroyed.
void postMain(const std::weak_ptr<int>& alive, Completion action)
{
    using Item = std::pair<std::weak_ptr<int>, Completion>;
    g_idle_add_full(G_PRIORITY_DEFAULT, [](gpointer data) -> gboolean {
        auto* item = static_cast<Item*>(data);
        if (!item->first.expired()) {
            try { item->second(); }
            catch (const std::exception& error) { std::cerr << "xplayer: " << error.what() << '\n'; }
        }
        return G_SOURCE_REMOVE;
    }, new Item(alive, std::move(action)), [](gpointer data) { delete static_cast<Item*>(data); });
}

// From a worker: runs action on the UI thread and waits until it delivers an error message, or "" for success.
std::string awaitMain(const std::weak_ptr<int>& alive, std::function<void(const std::function<void(std::string)>&)> action)
{
    auto result = std::make_shared<std::promise<std::string>>();
    auto future = result->get_future();
    auto once = std::make_shared<std::once_flag>();
    std::function<void(std::string)> deliver = [result, once](std::string value) {
        std::call_once(*once, [&] { result->set_value(std::move(value)); });
    };
    postMain(alive, [action = std::move(action), deliver] {
        try { action(deliver); }
        catch (const std::exception& error) { deliver(error.what()); }
    });
    while (future.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready) {
        if (alive.expired()) throw std::runtime_error("XPlayer is closing.");
    }
    return future.get();
}

std::string joinLines(const std::vector<std::string>& lines)
{
    std::string text;
    for (const auto& line : lines) text += (text.empty() ? "" : "\n") + line;
    return text;
}

std::string commonValue(const std::vector<Track>& tracks, std::string Track::*field)
{
    for (const auto& track : tracks) if (track.*field != tracks.front().*field) return "";
    return tracks.empty() ? "" : tracks.front().*field;
}

struct PropertyField {
    Gtk::CheckButton* check;
    Gtk::Entry* entry;
};

PropertyField propertyField(const std::string& text, const std::string& name, int maximum)
{
    auto* check = Gtk::make_managed<Gtk::CheckButton>(text);
    auto* entry = Gtk::make_managed<Gtk::Entry>();
    entry->set_max_length(maximum);
    entry->set_sensitive(false);
    accessibleName(*entry, name);
    return {check, entry};
}

Gtk::ListBox* candidateList(Gtk::Box& box, const std::string& name, int height)
{
    auto* scroll = Gtk::make_managed<Gtk::ScrolledWindow>();
    scroll->set_policy(Gtk::PolicyType::NEVER, Gtk::PolicyType::AUTOMATIC);
    scroll->set_min_content_height(height);
    scroll->set_max_content_height(height);
    scroll->add_css_class("player-panel");
    auto* rows = Gtk::make_managed<Gtk::ListBox>();
    rows->set_selection_mode(Gtk::SelectionMode::SINGLE);
    accessibleName(*rows, name);
    scroll->set_child(*rows);
    box.append(*scroll);
    return rows;
}

void addCandidate(Gtk::ListBox& rows, const std::string& text)
{
    auto* row = label(text);
    row->set_tooltip_text(text);
    row->set_margin(4);
    rows.append(*row);
}
} // namespace

void Window::background(std::function<Completion()> work)
{
    auto done = std::make_shared<std::atomic<bool>>(false);
    std::weak_ptr<int> alive = alive_;
    std::thread thread([work = std::move(work), done, alive]() mutable {
        Completion finish;
        try { finish = work(); }
        catch (const std::exception& error) { std::cerr << "xplayer: " << error.what() << '\n'; }
        // The work closure may hold widgets; it is released with the completion on the UI thread.
        postMain(alive, [work = std::move(work), finish = std::move(finish)] { if (finish) finish(); });
        done->store(true);
    });
    workers_.push_back({std::move(thread), done});
}

std::shared_ptr<Cancellation> Window::cancellation()
{
    auto cancel = std::make_shared<Cancellation>();
    cancellations_.push_back(cancel);
    return cancel;
}

int Window::coverSide()
{
    int minimum = 0, natural = 0, baseline = 0, naturalBaseline = 0;
    infoLines_.measure(Gtk::Orientation::VERTICAL, -1, minimum, natural, baseline, naturalBaseline);
    return std::clamp(natural, 48, 160);
}

void Window::loadArtwork(bool force)
{
    const auto* track = selectedTrack();
    const std::string path = track && track->issue.empty() && !isRaw(track->path) ? track->path : "";
    if (path == artworkPath_ && !force) return;
    artworkPath_ = path;
    const auto generation = ++artworkGeneration_;
    showArtwork(nullptr);
    if (path.empty() || editingFiles_) return;
    const int pixels = std::min(512, coverSide() * std::max(1, get_scale_factor()));
    background([this, path, generation, pixels]() -> Completion {
        try {
            auto image = std::make_shared<ArtworkImage>();
            if (const auto bytes = readArtwork(path); !bytes.empty()) *image = decodeArtwork(bytes, pixels);
            return [this, image, generation] {
                if (generation == artworkGeneration_) showArtwork(image->pixels.empty() ? nullptr : image.get());
            };
        } catch (const std::exception& error) {
            return [this, message = std::string(error.what()), generation] {
                if (generation == artworkGeneration_) report("Artwork could not be read: " + message, true);
            };
        }
    });
}

void Window::showArtwork(const ArtworkImage* image)
{
    if (!image) {
        cover_.clear();
        cover_.set_visible(false);
        return;
    }
    GBytes* bytes = g_bytes_new(image->pixels.data(), image->pixels.size());
    GdkTexture* texture = gdk_memory_texture_new(image->width, image->height,
        image->alpha ? GDK_MEMORY_R8G8B8A8 : GDK_MEMORY_R8G8B8, bytes, image->stride);
    g_bytes_unref(bytes);
    gtk_image_set_from_paintable(cover_.gobj(), GDK_PAINTABLE(texture));
    g_object_unref(texture);
    cover_.set_pixel_size(coverSide());
    cover_.set_visible(true);
}

void Window::updateEditing()
{
    const auto* list = selectedPlaylist();
    const bool selection = list && !selectedTrackIds().empty();
    editFiles_.set_sensitive(!editingFiles_ && selection);
    fetchPlaylist_.set_sensitive(!editingFiles_ && list && !list->tracks.empty());
    if (editAction_) editAction_->set_enabled(!editingFiles_ && selection);
    if (fetchAction_) fetchAction_->set_enabled(!editingFiles_ && selectedTrack());
}

void Window::saveReferences(const std::set<std::string>& paths, const MetadataEdit& edit, const std::vector<EditedFile>& files)
{
    std::vector<std::size_t> affected;
    std::vector<Playlist> changed;
    for (std::size_t i = 0; i < lists_.size(); ++i) {
        auto copy = lists_[i];
        bool any = false;
        for (auto& track : copy.tracks) {
            if (!paths.count(track.path)) continue;
            const auto file = std::find_if(files.begin(), files.end(), [&](const auto& item) { return item.originalPath == track.path; });
            if (file == files.end()) continue;
            track.path = file->filePath;
            track.size = file->size;
            if (edit.title) track.title = *edit.title;
            if (edit.artist) track.artist = *edit.artist;
            if (edit.album) track.album = *edit.album;
            any = true;
        }
        if (!any) continue;
        affected.push_back(i);
        changed.push_back(std::move(copy));
    }
    try {
        for (const auto& list : changed) library_.save(list);
    } catch (const std::exception& failure) {
        std::string text = failure.what();
        for (const auto index : affected) {
            try { library_.save(lists_[index]); }
            catch (const std::exception& error) { text += "\nCould not restore playlist " + lists_[index].name + ": " + error.what(); }
        }
        throw std::runtime_error(text);
    }
    for (std::size_t i = 0; i < affected.size(); ++i) lists_[affected[i]] = std::move(changed[i]);
}

void Window::editFiles(const std::vector<std::string>& paths, const MetadataEdit& edit,
                       const std::function<void(const std::string&)>& done, std::shared_ptr<Cancellation> cancel)
{
    if (cancel && cancel->cancelled()) throw std::runtime_error("The edit was cancelled.");
    if (editingFiles_) throw std::runtime_error("Another file edit is already running.");
    const std::set<std::string> unique(paths.begin(), paths.end());
    editingFiles_ = true;
    updateEditing();
    if (const auto* current = playingTrack(); current && unique.count(current->path)) {
        player_.close();
        playingList_.clear();
        playingId_.clear();
        refreshPlayingMarks();
        updatePlayback();
    }
    ++artworkGeneration_;
    report("Saving properties for " + std::to_string(unique.size()) + " file(s)...");
    std::weak_ptr<int> alive = alive_;
    background([this, alive, unique, edit, done, cancel]() -> Completion {
        FileEditResult result;
        std::string error;
        try {
            result = applyFileEdit(std::vector<std::filesystem::path>(unique.begin(), unique.end()), edit,
                [&](const std::vector<EditedFile>& files) {
                    const auto failure = awaitMain(alive, [this, &unique, &edit, files](const auto& deliver) {
                        saveReferences(unique, edit, files);
                        deliver("");
                    });
                    if (!failure.empty()) throw std::runtime_error(failure);
                }, cancel.get());
        } catch (const std::exception& failure) {
            error = failure.what();
        }
        return [this, result, error, done] {
            editingFiles_ = false;
            if (error.empty()) {
                auto text = "Updated " + std::to_string(result.files.size()) + " audio file(s)";
                if (!result.warnings.empty()) {
                    text += "; temporary-file cleanup needs attention";
                    message("Edits saved - cleanup warning", joinLines(result.warnings), true);
                }
                report(text);
            } else {
                report("File editing failed: " + error, true);
            }
            rebuildLists();
            lyricsTrack_.clear();
            rebuildTracks(selectedTrackId_);
            loadArtwork(true);
            updateEditing();
            if (done) done(error);
        };
    });
}

void Window::editFilesClicked()
{
    auto* list = selectedPlaylist();
    if (!list || editingFiles_) return;
    std::vector<Track> tracks;
    for (const auto& id : selectedTrackIds()) if (const auto* track = findTrack(list, id)) tracks.push_back(*track);
    if (tracks.empty()) return;
    const auto* current = playingTrack();
    const bool closesPlayback = current && std::any_of(tracks.begin(), tracks.end(), [&](const auto& track) { return track.path == current->path; });
    const bool single = tracks.size() == 1;
    const bool tags = std::none_of(tracks.begin(), tracks.end(), [](const auto& track) { return isRaw(track.path); });

    auto window = dialog(single ? "Edit file properties" : "Edit " + std::to_string(tracks.size()) + " files", 580, -1);
    window->set_resizable(false);
    auto* panel = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 0);
    panel->set_margin(20);
    window->set_child(*panel);
    auto* heading = wrapped(single ? tracks.front().path : std::to_string(tracks.size()) + " selected files");
    heading->set_margin_bottom(12);
    panel->append(*heading);
    auto* note = wrapped("Check only the fields to change. A checked, empty metadata field clears that tag. "
                         "Changes are written to the audio files, not just the playlist.");
    note->set_margin_bottom(10);
    panel->append(*note);
    auto* save = Gtk::make_managed<Gtk::Button>("Save");
    save->set_size_request(85, -1);
    save->add_css_class("suggested-action");
    const std::vector<PropertyField> fields{
        propertyField("File name (without extension)", "File name", 200), propertyField("Title", "Title", 4096),
        propertyField("Artist", "Artist", 4096), propertyField("Album", "Album", 4096)};
    const bool enabled[] = {single, single && tags, tags, tags};
    fields[0].entry->set_text(single ? std::filesystem::path(tracks.front().path).stem().string() : "");
    fields[1].entry->set_text(single ? tracks.front().title : "");
    fields[2].entry->set_text(commonValue(tracks, &Track::artist));
    fields[3].entry->set_text(commonValue(tracks, &Track::album));
    auto saving = std::make_shared<bool>(false);
    const auto updateSave = [fields, save, saving] {
        save->set_sensitive(!*saving && std::any_of(fields.begin(), fields.end(), [](const auto& field) { return field.check->get_active(); }));
    };
    for (std::size_t i = 0; i < fields.size(); ++i) {
        const auto field = fields[i];
        field.check->set_sensitive(enabled[i]);
        field.check->set_margin_top(8);
        field.check->set_margin_bottom(4);
        field.check->signal_toggled().connect([field, updateSave] {
            field.entry->set_sensitive(field.check->get_active());
            updateSave();
        });
        field.entry->set_activates_default(true);
        panel->append(*field.check);
        panel->append(*field.entry);
    }
    std::vector<std::string> notes;
    if (!single) notes.push_back("File name and Title are single-file only. Artist and Album apply the same value to every selected file.");
    if (!tags) notes.push_back("RAW/PCM files have no embedded tags; only a single file's name can be changed.");
    if (closesPlayback) notes.push_back("Saving these edits stops and closes the currently open track.");
    if (!notes.empty()) {
        auto* text = wrapped(joinLines(notes));
        text->set_margin_top(12);
        panel->append(*text);
    }
    auto* error = wrapped("", "error-text");
    error->set_margin_top(12);
    error->set_visible(false);
    panel->append(*error);
    auto* buttons = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
    buttons->set_halign(Gtk::Align::END);
    buttons->set_margin_top(12);
    auto* cancel = Gtk::make_managed<Gtk::Button>("Cancel");
    cancel->set_size_request(85, -1);
    buttons->append(*cancel);
    buttons->append(*save);
    panel->append(*buttons);
    window->set_default_widget(*save);
    updateSave();
    cancel->signal_clicked().connect([raw = window.get()] { raw->close(); });
    window->signal_close_request().connect([saving] { return *saving; }, false);
    std::vector<std::string> paths;
    for (const auto& track : tracks) paths.push_back(track.path);
    save->signal_clicked().connect([this, weak = std::weak_ptr<Gtk::Window>(window), fields, paths, panel, error, saving, updateSave] {
        if (*saving || std::none_of(fields.begin(), fields.end(), [](const auto& field) { return field.check->get_active(); })) return;
        MetadataEdit edit;
        if (fields[0].check->get_active()) edit.fileName = fields[0].entry->get_text();
        if (fields[1].check->get_active()) edit.title = fields[1].entry->get_text();
        if (fields[2].check->get_active()) edit.artist = fields[2].entry->get_text();
        if (fields[3].check->get_active()) edit.album = fields[3].entry->get_text();
        *saving = true;
        updateSave();
        panel->set_sensitive(false);
        error->remove_css_class("error-text");
        error->add_css_class("dim-label");
        error->set_text("Saving...");
        error->set_visible(true);
        const auto finished = [weak, panel, error, saving, updateSave](const std::string& failure) {
            const auto window = weak.lock();
            if (!window) return;
            *saving = false;
            panel->set_sensitive(true);
            updateSave();
            if (failure.empty()) { window->close(); return; }
            error->remove_css_class("dim-label");
            error->add_css_class("error-text");
            error->set_text(failure);
        };
        try { editFiles(paths, edit, finished); }
        catch (const std::exception& failure) { finished(failure.what()); }
    });
    window->present();
}

void Window::fetchProperty()
{
    const auto* selected = selectedTrack();
    if (!selected || editingFiles_) return;
    const Track track = *selected;
    const bool raw = isRaw(track.path);
    const bool netEase = settings_.netEaseLyrics;
    const OnlineSongLookup lookup(netEase);
    struct State {
        std::vector<SongMatch> matches;
        std::vector<std::size_t> lyrics;
        bool selecting = false, busy = false, closeRequested = false;
        std::shared_ptr<Cancellation> cancel;
    };
    auto state = std::make_shared<State>();
    state->cancel = cancellation();

    auto window = dialog("Fetch property", 850, 790);
    window->set_size_request(650, 500);
    auto* content = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 0);
    content->set_margin(14);
    window->set_child(*content);
    auto* scroll = Gtk::make_managed<Gtk::ScrolledWindow>();
    scroll->set_policy(Gtk::PolicyType::NEVER, Gtk::PolicyType::AUTOMATIC);
    scroll->set_vexpand(true);
    content->append(*scroll);
    auto* fields = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 0);
    fields->set_margin_end(6);
    scroll->set_child(*fields);
    const auto note = [fields](const std::string& text) {
        auto* widget = wrapped(text);
        widget->set_max_width_chars(-1);
        widget->set_margin_top(5);
        widget->set_margin_bottom(7);
        fields->append(*widget);
    };
    note("Online lookup is only run on request. Song title, artist and album are sent to " + sentTo(lookup) + "; duration is compared "
         "locally. picture lookup uses MusicBrainz / Cover Art Archive. No audio or full paths are uploaded.");
    note("Choose a possible match, review the values, and check only what to save. Scores are name/duration similarity, "
         "not a guarantee. Saving stops playback if this file is currently open.");
    const auto query = SongQuery::fromTrack(track);
    const std::vector<PropertyField> form{
        propertyField("File name (without extension)", "File name (without extension)", 256), propertyField("Title", "Title", 256),
        propertyField("Artist", "Artist", 256), propertyField("Album", "Album", 256)};
    form[0].entry->set_text(std::filesystem::path(track.path).stem().string());
    form[1].entry->set_text(query.title);
    form[2].entry->set_text(query.artist);
    form[3].entry->set_text(query.album);
    auto* grid = Gtk::make_managed<Gtk::Grid>();
    grid->set_column_spacing(8);
    for (std::size_t i = 0; i < form.size(); ++i) {
        const auto field = form[i];
        field.check->set_size_request(220, -1);
        field.check->set_margin_top(6);
        field.check->set_margin_bottom(6);
        field.entry->set_hexpand(true);
        field.entry->set_margin_top(3);
        field.entry->set_margin_bottom(3);
        if (i > 0) {
            field.check->set_sensitive(!raw);
            field.check->set_active(!raw);
            field.entry->set_sensitive(true);
        } else {
            field.check->signal_toggled().connect([field] { field.entry->set_sensitive(field.check->get_active()); });
        }
        grid->attach(*field.check, 0, static_cast<int>(i));
        grid->attach(*field.entry, 1, static_cast<int>(i));
    }
    fields->append(*grid);
    auto* search = Gtk::make_managed<Gtk::Button>("Refresh lyrics list");
    search->set_halign(Gtk::Align::START);
    search->set_margin_top(8);
    fields->append(*search);
    note("Possible properties (" + lookup.providers() + ")");
    auto* candidates = candidateList(*fields, "Possible properties", 95);
    note("Possible lyrics - select a version to preview");
    auto* lyricsList = candidateList(*fields, "Possible lyrics", 95);
    auto* previewScroll = Gtk::make_managed<Gtk::ScrolledWindow>();
    previewScroll->set_policy(Gtk::PolicyType::NEVER, Gtk::PolicyType::AUTOMATIC);
    previewScroll->set_min_content_height(135);
    previewScroll->set_max_content_height(135);
    previewScroll->set_margin_top(6);
    previewScroll->add_css_class("player-panel");
    auto* preview = Gtk::make_managed<Gtk::TextView>();
    preview->set_editable(false);
    preview->set_wrap_mode(Gtk::WrapMode::WORD_CHAR);
    preview->set_left_margin(4);
    preview->set_right_margin(4);
    accessibleName(*preview, "Lyrics preview");
    previewScroll->set_child(*preview);
    fields->append(*previewScroll);
    auto* lyricsCheck = Gtk::make_managed<Gtk::CheckButton>("Save selected lyrics as .lrc (replaces existing sidecar)");
    lyricsCheck->set_active(true);
    lyricsCheck->set_margin_top(6);
    fields->append(*lyricsCheck);
    auto* coverCheck = Gtk::make_managed<Gtk::CheckButton>("Fetch and save album picture (replaces existing front cover)");
    coverCheck->set_sensitive(!raw);
    fields->append(*coverCheck);
    if (raw) note("RAW/PCM can save its file name and an .lrc sidecar, but has no embedded tags or picture storage.");
    auto* footer = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
    footer->set_margin_top(10);
    auto* status = wrapped("", "dim-label");
    status->set_max_width_chars(-1);
    status->set_hexpand(true);
    footer->append(*status);
    auto* cancel = Gtk::make_managed<Gtk::Button>("Cancel");
    cancel->set_size_request(85, -1);
    cancel->set_valign(Gtk::Align::CENTER);
    footer->append(*cancel);
    auto* save = Gtk::make_managed<Gtk::Button>("Save");
    save->set_size_request(85, -1);
    save->set_valign(Gtk::Align::CENTER);
    save->add_css_class("suggested-action");
    footer->append(*save);
    content->append(*footer);

    const std::weak_ptr<Gtk::Window> weak = window;
    const auto setBusy = [state, fields, save](bool value) {
        state->busy = value;
        fields->set_sensitive(!value);
        save->set_sensitive(!value);
    };
    const auto finish = [weak, state, setBusy] {
        setBusy(false);
        if (const auto window = weak.lock(); window && state->closeRequested && window->get_visible()) window->close();
    };
    const auto fillLyrics = [state, lyricsList, preview] {
        state->selecting = true;
        clearRows(*lyricsList);
        state->lyrics.clear();
        for (std::size_t i = 0; i < state->matches.size(); ++i) {
            if (state->matches[i].song.lyricsText().empty()) continue;
            state->lyrics.push_back(i);
            addCandidate(*lyricsList, state->matches[i].description());
        }
        preview->get_buffer()->set_text("");
        state->selecting = false;
    };
    const auto queryText = [form, track] {
        return SongQuery{trimmed(form[1].entry->get_text()), trimmed(form[2].entry->get_text()),
                         trimmed(form[3].entry->get_text()), track.duration};
    };
    candidates->signal_row_selected().connect([state, form, fillLyrics, lyricsList](Gtk::ListBoxRow* row) {
        if (!row || state->selecting) return;
        const auto index = static_cast<std::size_t>(row->get_index());
        if (index >= state->matches.size()) return;
        const auto& song = state->matches[index].song;
        state->selecting = true;
        form[1].entry->set_text(song.title);
        form[2].entry->set_text(song.artist);
        form[3].entry->set_text(song.album);
        state->selecting = false;
        fillLyrics();
        const auto found = std::find(state->lyrics.begin(), state->lyrics.end(), index);
        if (found != state->lyrics.end()) lyricsList->select_row(*lyricsList->get_row_at_index(static_cast<int>(found - state->lyrics.begin())));
    });
    lyricsList->signal_row_selected().connect([state, preview](Gtk::ListBoxRow* row) {
        const auto index = row ? static_cast<std::size_t>(row->get_index()) : state->lyrics.size();
        preview->get_buffer()->set_text(index < state->lyrics.size() ? state->matches[state->lyrics[index]].song.lyricsText() : "");
    });
    for (std::size_t i = 1; i < form.size(); ++i) {
        form[i].entry->signal_changed().connect([state, candidates, lyricsList, preview, status] {
            if (state->selecting) return;
            state->selecting = true;
            candidates->unselect_all();
            clearRows(*lyricsList);
            state->lyrics.clear();
            preview->get_buffer()->set_text("");
            state->selecting = false;
            status->set_text("Properties changed. Refresh lyrics list to search with these values.");
        });
    }
    const auto runSearch = [this, weak, state, setBusy, finish, fillLyrics, queryText, candidates, lyricsList, status, netEase,
                            providers = lookup.providers()] {
        if (state->busy) return;
        setBusy(true);
        status->set_text("Searching " + providers + "...");
        state->selecting = true;
        clearRows(*candidates);
        state->selecting = false;
        state->matches.clear();
        fillLyrics();
        background([weak, state, finish, fillLyrics, candidates, status, netEase, query = queryText()]() -> Completion {
            std::vector<SongMatch> matches;
            std::string error;
            try { matches = OnlineSongLookup(netEase).search(query, *state->cancel); }
            catch (const std::exception& failure) { error = failure.what(); }
            return [weak, state, finish, fillLyrics, candidates, status, matches, error] {
                if (!weak.lock()) return;
                if (!error.empty()) {
                    status->set_text(state->cancel->cancelled() ? "Cancelled." : "Lookup failed: " + error);
                } else {
                    state->matches = matches;
                    state->selecting = true;
                    for (const auto& match : matches) addCandidate(*candidates, match.description());
                    state->selecting = false;
                    fillLyrics();
                    status->set_text(matches.empty() ? "No candidates found. Adjust the title/artist and refresh."
                        : std::to_string(matches.size()) + " candidate(s). Select a match to fill its properties; nothing is saved yet.");
                }
                finish();
            };
        });
    };
    search->signal_clicked().connect(runSearch);
    save->signal_clicked().connect([this, weak, state, setBusy, finish, form, queryText, lyricsList, lyricsCheck, coverCheck, status, path = track.path] {
        if (state->busy) return;
        setBusy(true);
        status->set_text("Preparing the selected changes...");
        MetadataEdit edit;
        if (form[0].check->get_active()) edit.fileName = form[0].entry->get_text();
        if (form[1].check->get_active()) edit.title = form[1].entry->get_text();
        if (form[2].check->get_active()) edit.artist = form[2].entry->get_text();
        if (form[3].check->get_active()) edit.album = form[3].entry->get_text();
        if (auto* row = lyricsList->get_selected_row(); lyricsCheck->get_active() && row &&
            static_cast<std::size_t>(row->get_index()) < state->lyrics.size()) {
            edit.lyrics = state->matches[state->lyrics[row->get_index()]].song.lyricsText();
            edit.replaceLyrics = true;
        }
        const bool wantCover = coverCheck->get_active();
        std::weak_ptr<int> alive = alive_;
        background([this, alive, weak, state, finish, status, path, edit, wantCover, query = queryText()]() mutable -> Completion {
            std::string error;
            try {
                if (wantCover) {
                    SongCandidate song;
                    song.title = query.title;
                    song.artist = query.artist;
                    song.album = query.album;
                    song.duration = query.duration;
                    auto artwork = OnlineSongLookup().cover(song, *state->cancel);
                    if (artwork.empty())
                        throw std::runtime_error("No exact album/artist cover was found. Uncheck the picture option to save other changes.");
                    edit.artwork = std::move(artwork);
                    edit.replaceArtwork = true;
                }
                error = awaitMain(alive, [this, path, edit, cancel = state->cancel](const auto& deliver) {
                    editFiles({path}, edit, [deliver](const std::string& failure) { deliver(failure); }, cancel);
                });
            } catch (const std::exception& failure) {
                error = failure.what();
            }
            return [weak, state, finish, status, error] {
                const auto window = weak.lock();
                if (!window) return;
                if (error.empty()) {
                    state->busy = false;
                    window->close();
                    return;
                }
                status->set_text(state->cancel->cancelled() ? "Cancelled." : "Save failed: " + error);
                finish();
            };
        });
    });
    cancel->signal_clicked().connect([raw = window.get()] { raw->close(); });
    window->signal_close_request().connect([state, status] {
        state->cancel->cancel();
        if (!state->busy) return false;
        state->closeRequested = true;
        status->set_text("Cancelling; finishing any file commit already in progress...");
        return true;
    }, false);
    window->present();
    runSearch();
}

void Window::fetchPlaylist()
{
    const auto* list = selectedPlaylist();
    if (!list || editingFiles_) return;
    std::vector<Track> tracks;
    std::set<std::string> seen;
    for (const auto& track : list->tracks) if (seen.insert(track.path).second) tracks.push_back(track);
    struct State {
        bool busy = false, closeRequested = false;
        std::shared_ptr<Cancellation> cancel;
    };
    auto state = std::make_shared<State>();
    state->cancel = cancellation();
    const bool netEase = settings_.netEaseLyrics;

    auto window = dialog("Fetch playlist properties", 790, 490);
    auto* content = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 0);
    content->set_margin(14);
    window->set_child(*content);
    auto* intro = wrapped("Look up " + std::to_string(tracks.size()) + " file(s) in this playlist? This sends song names, artists "
        "and albums to " + sentTo(OnlineSongLookup(netEase)) + ", with MusicBrainz / Cover Art Archive used for missing pictures; duration is compared locally. "
        "Audio and full paths are never uploaded.\n\nOnly an unambiguous exact title/artist match within 3 seconds is saved. "
        "Known albums must also match. Unknown artists and ambiguous results need individual review. File names, existing "
        "lyrics and artwork are preserved. Saving the currently open file stops playback. Cancellation keeps completed files.");
    intro->set_max_width_chars(-1);
    content->append(*intro);
    auto* status = wrapped("", "dim-label");
    status->set_max_width_chars(-1);
    status->set_margin_top(10);
    content->append(*status);
    auto* scroll = Gtk::make_managed<Gtk::ScrolledWindow>();
    scroll->set_policy(Gtk::PolicyType::NEVER, Gtk::PolicyType::AUTOMATIC);
    scroll->set_vexpand(true);
    scroll->set_margin_top(8);
    scroll->add_css_class("player-panel");
    auto* results = Gtk::make_managed<Gtk::ListBox>();
    results->set_selection_mode(Gtk::SelectionMode::NONE);
    accessibleName(*results, "Fetch results");
    scroll->set_child(*results);
    content->append(*scroll);
    auto* buttons = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
    buttons->set_halign(Gtk::Align::END);
    buttons->set_margin_top(10);
    auto* close = Gtk::make_managed<Gtk::Button>("Close");
    close->set_size_request(85, -1);
    buttons->append(*close);
    auto* start = Gtk::make_managed<Gtk::Button>("Fetch confident matches");
    start->add_css_class("suggested-action");
    buttons->append(*start);
    content->append(*buttons);
    window->set_default_widget(*start);

    const std::weak_ptr<Gtk::Window> weak = window;
    start->signal_clicked().connect([this, weak, state, tracks, start, close, status, results, scroll, netEase] {
        if (state->busy) return;
        state->busy = true;
        start->set_sensitive(false);
        close->set_label("Cancel");
        clearRows(*results);
        std::weak_ptr<int> alive = alive_;
        const auto show = [alive, weak, status, results, scroll](std::string line, std::string progress) {
            postMain(alive, [weak, status, results, scroll, line = std::move(line), progress = std::move(progress)] {
                if (!weak.lock()) return;
                if (!progress.empty()) status->set_text(progress);
                if (line.empty()) return;
                auto* row = label(line);
                row->set_tooltip_text(line);
                row->set_margin(3);
                results->append(*row);
                Glib::signal_idle().connect_once([weak, scroll] {
                    if (!weak.lock()) return;
                    const auto adjustment = scroll->get_vadjustment();
                    adjustment->set_value(adjustment->get_upper());
                });
            });
        };
        background([this, alive, weak, state, tracks, show, start, close, status, netEase]() -> Completion {
            int updated = 0, skipped = 0, errors = 0, pictureWarnings = 0;
            bool cancelled = false;
            const auto& cancel = *state->cancel;
            OnlineSongLookup lookup(netEase);
            for (const auto& track : tracks) {
                if (cancel.cancelled()) { cancelled = true; break; }
                const auto name = fileName(track.path);
                show("", "Looking up " + name + "...");
                try {
                    const auto query = SongQuery::fromTrack(track);
                    const auto song = automaticMatch(query, lookup.search(query, cancel));
                    if (!song) {
                        ++skipped;
                        show(name + ": skipped - no confident, unambiguous match. Use Fetch property to review.", "");
                    } else {
                        const bool raw = isRaw(track.path);
                        const auto existing = loadLyrics(track.path);
                        if (!existing.warning.empty()) throw std::runtime_error(existing.warning);
                        const auto tags = raw ? EmbeddedTags{} : readTags(track.path);
                        std::optional<std::string> lyrics;
                        if (lyricsSidecar(track.path).empty() && trimmed(tags.lyrics).empty() && existing.lines.empty() &&
                            !song->lyricsText().empty()) lyrics = song->lyricsText();
                        std::optional<std::string> artwork;
                        std::string pictureNote;
                        if (!raw && !tags.hasPicture) {
                            try {
                                auto bytes = lookup.cover(*song, cancel);
                                if (bytes.empty()) pictureNote = "; no exact cover available";
                                else artwork = std::move(bytes);
                            } catch (const std::exception& failure) {
                                if (cancel.cancelled()) throw;
                                pictureNote = std::string("; picture lookup failed: ") + failure.what();
                            }
                        }
                        if (raw && !lyrics) {
                            ++skipped;
                            show(name + ": skipped - RAW has no tags and no new lyrics were found.", "");
                        } else {
                            MetadataEdit edit;
                            edit.lyrics = lyrics;
                            if (!raw) {
                                edit.title = song->title;
                                edit.artist = song->artist;
                                edit.album = song->album;
                                edit.artwork = artwork;
                            }
                            const auto failure = awaitMain(alive, [this, path = track.path, edit, cancel = state->cancel](const auto& deliver) {
                                editFiles({path}, edit, [deliver](const std::string& error) { deliver(error); }, cancel);
                            });
                            if (!failure.empty()) throw std::runtime_error(failure);
                            ++updated;
                            if (!pictureNote.empty()) ++pictureWarnings;
                            show(name + ": updated" + pictureNote, "");
                        }
                    }
                } catch (const std::exception& failure) {
                    if (cancel.cancelled()) { cancelled = true; break; }
                    ++errors;
                    show(name + ": failed - " + failure.what(), "");
                }
                for (int i = 0; i < 5 && !cancel.cancelled(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            if (cancel.cancelled()) cancelled = true;
            const auto summary = cancelled
                ? "Cancelled: " + std::to_string(updated) + " completed file(s) kept, " + std::to_string(skipped) + " skipped, " +
                  std::to_string(errors) + " failed."
                : std::to_string(updated) + " updated, " + std::to_string(skipped) + " skipped, " + std::to_string(errors) +
                  " failed; " + std::to_string(pictureWarnings) + " picture warning(s). No files were renamed.";
            return [weak, state, start, close, status, summary] {
                const auto window = weak.lock();
                if (!window) return;
                status->set_text(summary);
                state->busy = false;
                close->set_label("Close");
                start->set_sensitive(!state->cancel->cancelled());
                if (state->closeRequested && window->get_visible()) window->close();
            };
        });
    });
    close->signal_clicked().connect([raw = window.get()] { raw->close(); });
    window->signal_close_request().connect([state, status] {
        state->cancel->cancel();
        if (!state->busy) return false;
        state->closeRequested = true;
        status->set_text("Cancelling; finishing any file commit already in progress...");
        return true;
    }, false);
    window->present();
}

bool Window::tick()
{
    for (auto it = workers_.begin(); it != workers_.end();) {
        if (it->done->load()) {
            it->thread.join();
            it = workers_.erase(it);
        } else ++it;
    }
    cancellations_.erase(std::remove_if(cancellations_.begin(), cancellations_.end(),
        [](const auto& weak) { return weak.expired(); }), cancellations_.end());
    dialogs_.erase(std::remove_if(dialogs_.begin(), dialogs_.end(),
        [](const auto& dialog) { return !dialog->get_visible(); }), dialogs_.end());
    if (!layoutApplied_ && rightPanes_.get_height() > 0) {
        const auto height = rightPanes_.get_height();
        rightPanes_.set_position(settings_.infoExpanded ? static_cast<int>(height * settings_.filePanelFraction) : height);
        layoutApplied_ = true;
    }
    if (infoPanel_.get_width() != arrangedWidth_) arrangeLyrics();
    safe([&] {
        player_.poll();
        const auto state = player_.state();
        const bool newState = state != lastState_;
        lastState_ = state;
        if (state == Player::State::Failed) {
            resumeAt_ = -1;
            if (newState) report(player_.error(), true);
            updatePlayback();
            return;
        }
        if (newState && resumeAt_ < 0 && (state == Player::State::Paused || state == Player::State::Stopped)) saveSettings();
        if (resumeAt_ >= 0 && state != Player::State::Opening) {
            // The file was opened paused so the remembered position can be applied before any audio is heard.
            const auto target = resumeAt_;
            resumeAt_ = -1;
            if (state == Player::State::Paused || state == Player::State::Playing) {
                const auto length = player_.duration();
                if (length <= 0 || target < length - 0.5) player_.seek(target);
                if (state == Player::State::Paused && resumePlay_) player_.play();
            }
        }
        if (state == Player::State::Playing && !metadataSaved_) {
            if (auto* track = playingTrack()) {
                auto changed = *playingPlaylist();
                auto* item = findTrack(&changed, track->id);
                if (player_.duration() > 0) item->duration = player_.duration();
                if (!player_.title().empty()) item->title = player_.title();
                if (!player_.artist().empty()) item->artist = player_.artist();
                if (!player_.album().empty()) item->album = player_.album();
                library_.save(changed);
                *playingPlaylist() = std::move(changed);
                metadataSaved_ = true;
                if (selected_ == playingList_) {
                    refreshTrackRow(playingId_);
                    if (selectedTrackId_ == playingId_) updateInfo();
                }
                report("Playing " + fileName(item->path));
            }
        }
        updatePlayback();
        rememberPlayingPosition();
        if (newState && state == Player::State::Ended) advance(false, true);
    });
    return true;
}
} // namespace xplayer
