#!/usr/bin/env python3
"""Run under dbus-run-session and xvfb-run; requires python3-pyatspi and PulseAudio."""

import hashlib
import json
import os
from pathlib import Path
import re
import signal
import struct
import subprocess
import sys
import tempfile
import time
import wave

import gi
import pyatspi

gi.require_version("GdkPixbuf", "2.0")
from gi.repository import GdkPixbuf, GLib


def wait_for(predicate, description, timeout=12):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        value = predicate()
        if value:
            return value
        time.sleep(0.1)
    raise AssertionError(description)


def descendants(node):
    yield node
    for child in node:
        if child:
            yield from descendants(child)


def app_named(name):
    # GTK 4.14 (Ubuntu 24.04) reports the reverse-DNS program name; newer GTK reports the short name.
    names = {name, "org.tianwang." + name}
    return next((app for app in pyatspi.Registry.getDesktop(0) if app.name in names), None)


def named(app, name):
    return next((node for node in descendants(app) if node.name == name), None)


def click(app, name):
    widget = wait_for(lambda: named(app, name), "Missing widget: " + name)
    actions = widget.queryAction()
    if not actions.nActions or not actions.doAction(0):
        raise AssertionError("Cannot activate " + name)
    time.sleep(0.2)


# Popover menu items in model order. GTK 4.14 (Ubuntu 24.04) exposes these items without accessible
# names, so they are matched by position within the open popover instead.
POPOVER_MENUS = [
    ["Play", "Open in XSap", "Show in file manager", "Edit file properties...", "Fetch property...",
     "Move up", "Move down", "Remove selected from playlist"],
    ["Audio and XSap settings...", "Appearance...", "Show lyrics"],
    ["Rename...", "Delete playlist..."],
]


def click_menu_item(app, name, scope=None):
    """Activates menu item name; scope limits the search to one menu button's popover."""
    root = scope or app

    def find():
        node = named(root, name)
        if node:
            return node
        items = [node for node in descendants(root)
                 if node.getRole() == pyatspi.ROLE_MENU_ITEM and not node.name
                 and node.getState().contains(pyatspi.STATE_SHOWING)]
        # Earlier popovers can still report SHOWING, so match each popover's items separately.
        def popover(node):
            node = node.parent
            while node is not None and node.getRole() != pyatspi.ROLE_MENU:
                node = node.parent
            return hash(node)

        groups = {}
        for node in items:
            groups.setdefault(popover(node), []).append(node)
        for group in groups.values():
            labels = next((labels for labels in POPOVER_MENUS if name in labels and len(labels) == len(group)), None)
            if labels:
                return group[labels.index(name)]
        return None

    widget = wait_for(find, "Missing menu item: " + name)
    actions = widget.queryAction()
    if not actions.nActions or not actions.doAction(0):
        raise AssertionError("Cannot activate " + name)
    time.sleep(0.2)


def names(app):
    return [node.name for node in descendants(app) if node.name]


def position_seconds(app):
    clock = next((name for name in names(app) if re.fullmatch(r"\d+:\d{2} / 0:15", name)), None)
    if clock is None:
        return -1
    minutes, seconds = clock.split(" / ")[0].split(":")
    return int(minutes) * 60 + int(seconds)


def verify_analyzer_file(app, filename, env):
    subprocess.run(
        ["gdbus", "call", "--session", "--dest", "org.tianwang.xsap",
         "--object-path", "/org/tianwang/xsap", "--method", "org.gtk.Actions.Activate",
         "close-files", "[]", "{}"], env=env, check=True, stdout=subprocess.DEVNULL,
    )
    wait_for(lambda: any(node.getRole() == pyatspi.ROLE_CHECK_BOX and filename in node.name
                         for node in descendants(app)),
             "XSap did not load " + filename)
    click(app, "Cancel")


def analyzer_action(action, env):
    subprocess.run(
        ["gdbus", "call", "--session", "--dest", "org.tianwang.xsap",
         "--object-path", "/org/tianwang/xsap", "--method", "org.gtk.Actions.Activate",
         action, "[]", "{}"], env=env, check=True, stdout=subprocess.DEVNULL,
    )


def set_dialog_text(app, value):
    widget = wait_for(
        lambda: next((node for node in descendants(app) if node.getRole() == pyatspi.ROLE_TEXT), None),
        "Dialog text field",
    )
    assert widget.queryEditableText().setTextContents(value)


def all_named(app, name):
    return [node for node in descendants(app) if node.name == name]


def activate(widget, name):
    actions = widget.queryAction()
    if not actions.nActions or not actions.doAction(0):
        raise AssertionError("Cannot activate " + name)
    time.sleep(0.2)


def menu(app, top, item):
    widget = wait_for(lambda: named(app, top), "Missing widget: " + top)
    if widget.queryAction().nActions:
        activate(widget, top)
    else:
        # GTK 4.14 (Ubuntu 24.04) menu bar items expose no AT-SPI action; click them through X11.
        x_click(app, widget)
    click_menu_item(app, item)


def x_click(app, widget):
    x, y, width, height = widget.queryComponent().getExtents(pyatspi.WINDOW_COORDS)
    window = subprocess.check_output(
        ["xdotool", "search", "--onlyvisible", "--pid", str(app.get_process_id())], text=True,
    ).splitlines()[0]
    # Without a window manager another app's window (XSap) can cover this one; raise it first.
    subprocess.run(["xdotool", "windowraise", window, "mousemove", "--window", window,
                    str(x + width // 2), str(y + height // 2), "click", "1"], check=True)
    time.sleep(0.2)


def focus_file_list(app, row_name):
    """Focuses the file list; returns False when GTK needed the X11 fallback of clicking row_name."""
    files = wait_for(lambda: named(app, "Playlist files"), "Playlist file list")
    try:
        if files.queryComponent().grabFocus():
            return True
    except GLib.GError:
        pass
    # GTK 4.14 (Ubuntu 24.04) does not implement AT-SPI GrabFocus; click the intended row instead.
    row = wait_for(lambda: next((node.parent for node in descendants(files)
                                 if node.getRole() == pyatspi.ROLE_TABLE_CELL and node.name == row_name), None),
                   "Playlist file row: " + row_name)
    x_click(app, row)
    return False


def track_menu(app, item, row_name):
    # The file list context menu opens from the keyboard like WPlayer's (Menu key / Shift+F10).
    if focus_file_list(app, row_name):
        pyatspi.Registry.generateKeyboardEvent(0xFF67, None, pyatspi.KEY_SYM)
    else:
        subprocess.run(["xdotool", "key", "Menu"], check=True)
    click_menu_item(app, item)


def playlist_options(app, index, item):
    def buttons():
        # GTK 4.14 (Ubuntu 24.04) also names the menu button's inner button; keep one node per row.
        return [node for node in all_named(app, "Playlist options")
                if node.parent is None or node.parent.name != "Playlist options"][index:]

    button = wait_for(buttons, "Playlist options menu")[0]
    inner = next((node for node in button if node is not None and node.name == "Playlist options"), None)
    activate(button if button.queryAction().nActions or inner is None else inner, "Playlist options")
    click_menu_item(app, item, button)


def now_playing(app, filename):
    return any(name.endswith("  /  " + filename) for name in names(app))


def create_playlist(app, value):
    click(app, "New playlist")
    set_dialog_text(app, value)
    click(app, "Create playlist")
    wait_for(lambda: not named(app, "Create playlist"), "New playlist dialog did not close")


def add_files(app, paths, env):
    click(app, "Add files")
    dialog = wait_for(lambda: named(app, "Add files to playlist"), "File chooser did not open")
    window = subprocess.check_output(
        ["xdotool", "search", "--onlyvisible", "--name", "^Add files to playlist$"], env=env, text=True,
    ).splitlines()[-1]
    subprocess.run(["xdotool", "windowraise", window, "windowfocus", "--sync", window],
                   env=env, check=True)
    if len(paths) > 1:
        subprocess.run(["xdotool", "windowsize", "--sync", window, "1100", "800"],
                       env=env, check=True)
    subprocess.run(["xdotool", "key", "--clearmodifiers", "ctrl+l"], env=env, check=True)
    location = wait_for(
        lambda: next((node for node in descendants(dialog)
                      if node.getRole() == pyatspi.ROLE_TEXT
                      and node.getState().contains(pyatspi.STATE_FOCUSED)), None),
        "File chooser location field",
    )
    value = str(paths[0]) if len(paths) == 1 else str(paths[0].parent) + "/"
    assert location.queryEditableText().setTextContents(value)
    if len(paths) > 1:
        assert all(path.parent == paths[0].parent for path in paths)
        wait_for(lambda: named(dialog, "Add files").getState().contains(pyatspi.STATE_SENSITIVE),
                 "File chooser folder was not accepted")
        click(dialog, "Add files")
        wait_for(lambda: all(named(dialog, path.name) for path in paths),
                 "File chooser did not finish loading the folder")
        selection = None
        for path in paths:
            cell = named(dialog, path.name)
            row = cell.parent
            if selection is None:
                selection = row.parent.querySelection()
                selection.clearSelection()
            assert selection.selectChild(row.getIndexInParent()), "Select file row: " + path.name
    wait_for(lambda: named(dialog, "Add files").getState().contains(pyatspi.STATE_SENSITIVE),
             "File chooser selection was not accepted")
    click(dialog, "Add files")
    wait_for(lambda: not named(app, "Add files to playlist"), "File chooser did not close")


def xsap_pid(executable):
    for directory in Path("/proc").iterdir():
        if directory.name.isdecimal():
            try:
                if (directory / "exe").resolve() == executable:
                    return int(directory.name)
            except FileNotFoundError:
                continue
    return None


def main():
    player, xsap = (Path(arg).resolve() for arg in sys.argv[1:3])
    resources = set(subprocess.check_output(["gresource", "list", str(player)], text=True).splitlines())
    for icon in ("preferences-system", "utilities-system-monitor", "folder-open", "list-add",
                 "document-edit", "edit-delete", "list-remove", "go-up", "go-down",
                 "media-skip-backward", "media-seek-backward", "media-playback-stop",
                 "media-playback-start", "media-playback-pause", "media-seek-forward",
                 "media-skip-forward"):
        path = "/org/tianwang/xplayer/icons/scalable/actions/xplayer-" + icon + "-symbolic.svg"
        assert path in resources
        loader = GdkPixbuf.PixbufLoader.new_with_type("svg")
        loader.write(subprocess.check_output(["gresource", "extract", str(player), path]))
        loader.close()
        image = loader.get_pixbuf()
        assert image.get_width() == 24 and image.get_height() == 24, path
    print("PASS: all 16 vector button icons are embedded and decode successfully")
    processes = []
    analyzer_pid = None
    with tempfile.TemporaryDirectory(prefix="xplayer-gui-") as temporary:
        root = Path(temporary)
        (root / "runtime").mkdir(mode=0o700)
        env = os.environ | {
            "GDK_BACKEND": "x11",
            "GSK_RENDERER": "cairo",
            "GTK_A11Y": "atspi",
            "XDG_CONFIG_HOME": str(root / "config"),
            "XDG_DATA_HOME": str(root / "data"),
            "XDG_CACHE_HOME": str(root / "cache"),
            "XDG_RUNTIME_DIR": str(root / "runtime"),
            "PULSE_SERVER": "unix:" + str(root / "pulse"),
            "PULSE_SINK": "xplayer_test",
        }
        # The session bus starts accessibility services with its own environment.
        os.environ["GTK_A11Y"] = "atspi"
        audio = root / "original \u03a9 ; $(not-a-command).wav"
        second = root / "second track.wav"
        for path, amplitude in ((audio, 1000), (second, 2000)):
            with wave.open(str(path), "wb") as out:
                out.setparams((1, 2, 16000, 0, "NONE", "not compressed"))
                out.writeframes(struct.pack("<h", amplitude) * (16000 * 15))
        stereo = root / "stereo analysis rejection.wav"
        with wave.open(str(stereo), "wb") as out:
            out.setparams((2, 2, 16000, 0, "NONE", "not compressed"))
            out.writeframes(struct.pack("<hh", 1000, -1000) * 16000)
        originals = {path: hashlib.sha256(path.read_bytes()).hexdigest() for path in (audio, second, stereo)}
        library = root / "library"
        library.mkdir()
        settings = {} if "--auto-xsap" in sys.argv[3:] else {"XsapPath": str(xsap)}
        (library / "settings.json").write_text(json.dumps(settings))
        log = open(root / "application.log", "w+")
        try:
            pulse = subprocess.Popen(
                ["pulseaudio", "-n", "--daemonize=no", "--exit-idle-time=-1",
                 "--use-pid-file=no", "--disable-shm",
                 "--load=module-native-protocol-unix socket=" + str(root / "pulse") + " auth-anonymous=1",
                 "--load=module-null-sink sink_name=xplayer_test rate=48000 channels=2"],
                env=env, stdout=log, stderr=log,
            )
            processes.append(pulse)
            wait_for(lambda: (root / "pulse").exists(), "PulseAudio null sink startup")
            running = subprocess.Popen([str(player), "--library", str(library)],
                                       env=env, stdout=log, stderr=log)
            processes.append(running)
            app = wait_for(lambda: app_named("xplayer"), "XPlayer accessible window")
            for name in ("New playlist", "Add files", "Previous", "Seek backward 5 seconds",
                         "Stop", "Play", "Seek forward 5 seconds", "Next", "Mute"):
                control = wait_for(lambda: named(app, name), "Accessible icon button: " + name)
                assert control.getRole() == pyatspi.ROLE_PUSH_BUTTON, name
                assert not any(node.getRole() == pyatspi.ROLE_LABEL and node.name == name
                               for node in descendants(control)), "Text-only button: " + name
            for name in ("File", "Playback", "Options", "Help"):
                wait_for(lambda: named(app, name), "Menu bar item: " + name)
            print("PASS: menu bar, icon-only toolbar and transport retain accessible names")
            create_playlist(app, "Default")
            add_files(app, [audio], env)
            wait_for(lambda: named(app, audio.name), "Original file row")
            playlist_file = next(library.glob("*.playlist.json"))
            assert json.loads(playlist_file.read_text())["Tracks"][0]["FilePath"] == str(audio)
            add_files(app, [audio], env)
            assert len(json.loads(playlist_file.read_text())["Tracks"]) == 1
            click(app, "Add files")
            chooser = wait_for(lambda: named(app, "Add files to playlist"), "Cancel file chooser")
            click(chooser, "Cancel")
            assert len(json.loads(playlist_file.read_text())["Tracks"]) == 1
            print("PASS: Add files picker, duplicate detection and cancel")
            click(app, "Play")
            wait_for(lambda: named(app, "Pause"), "Playback did not start")
            wait_for(lambda: any("0:01 / 0:15" in name for name in names(app)), "Playback position did not advance")
            click(app, "Pause")
            wait_for(lambda: named(app, "Play"), "Pause did not take effect")
            paused_at = position_seconds(app)
            time.sleep(0.4)
            assert position_seconds(app) == paused_at, "Paused playback advanced"
            click(app, "Seek forward 5 seconds")
            wait_for(lambda: position_seconds(app) >= paused_at + 5, "Forward seek")
            click(app, "Seek backward 5 seconds")
            wait_for(lambda: position_seconds(app) == paused_at, "Backward seek")
            click(app, "Stop")
            wait_for(lambda: position_seconds(app) == 0 and named(app, "Play"), "Stop resets position")
            click(app, "Play")
            wait_for(lambda: named(app, "Pause"), "Replay after stop")
            click(app, "Pause")
            print("PASS: real audio backend, play/pause, both seek buttons, stop and replay")

            subprocess.run([str(player), "--library", str(library), str(second)],
                           env=env, check=True, timeout=10, stdout=log, stderr=log)
            wait_for(lambda: named(app, second.name), "Second-instance file was not forwarded")
            stored = json.loads(next(library.glob("*.playlist.json")).read_text())
            assert len(stored["Tracks"]) == 2
            assert running.poll() is None
            print("PASS: XPlayer single-instance file forwarding and persistent playlist")

            click(app, "Next")
            wait_for(lambda: now_playing(app, second.name), "Next track")
            click(app, "Previous")
            wait_for(lambda: now_playing(app, audio.name), "Previous track")
            wait_for(lambda: named(app, "Pause"), "Previous track playback")
            click(app, "Pause")
            assert now_playing(app, audio.name)
            track_menu(app, "Move up", second.name)
            playlist_file = next(library.glob("*.playlist.json"))
            wait_for(lambda: json.loads(playlist_file.read_text())["Tracks"][0]["FilePath"] == str(second),
                     "Move up was not persisted")
            track_menu(app, "Move down", second.name)
            wait_for(lambda: json.loads(playlist_file.read_text())["Tracks"][1]["FilePath"] == str(second),
                     "Move down was not persisted")
            track_menu(app, "Remove selected from playlist", second.name)
            wait_for(lambda: len(json.loads(playlist_file.read_text())["Tracks"]) == 1, "Entry removal")
            assert second.exists()
            subprocess.run([str(player), "--library", str(library), str(second)],
                           env=env, check=True, timeout=10, stdout=log, stderr=log)
            wait_for(lambda: named(app, second.name), "Re-added track")
            print("PASS: browsing preserves playing track; reorder and remove never modify sources")

            track_menu(app, "Open in XSap", second.name)
            analyzer_pid = wait_for(lambda: xsap_pid(xsap), "XSap was not launched")
            analyzer = wait_for(lambda: app_named("xsap"), "XSap accessible window")
            verify_analyzer_file(analyzer, second.name, env)
            print("PASS: Open in XSap launches analyzer with the selected original")

            analyzer_action("play-all", env)
            wait_for(lambda: any("Playing upper" in name for name in names(analyzer)), "XSap playback did not start")
            subprocess.run([str(xsap), "--", str(audio)], env=env, check=True, timeout=10,
                           stdout=log, stderr=log)
            verify_analyzer_file(analyzer, audio.name, env)
            assert xsap_pid(xsap) == analyzer_pid
            wait_for(lambda: not any("Playing upper" in name for name in names(analyzer)),
                     "XSap did not stop playback before replacing the track")
            print("PASS: running XSap accepts Unicode/spaced filenames without another instance")

            subprocess.run([str(player), "--library", str(library), str(stereo)],
                           env=env, check=True, timeout=10, stdout=log, stderr=log)
            wait_for(lambda: named(app, stereo.name), "Stereo track row")
            track_menu(app, "Open in XSap", stereo.name)
            wait_for(lambda: named(analyzer, "Startup open results"), "Unsupported analyzer input was not reported")
            click(analyzer, "OK")
            verify_analyzer_file(analyzer, audio.name, env)
            assert xsap_pid(xsap) == analyzer_pid
            print("PASS: XSap rejects unsupported original stereo without losing its existing track")

            menu(app, "Options", "Audio and XSap settings...")
            wait_for(lambda: named(app, "XPlayer settings"), "Options dialog did not open")
            click(app, "Cancel")
            create_playlist(app, "New test list")
            wait_for(lambda: named(app, "New test list"), "New playlist")
            new_list = next(path for path in library.glob("*.playlist.json")
                            if json.loads(path.read_text())["Name"] == "New test list")
            add_files(app, [audio, second], env)
            wait_for(lambda: len(json.loads(new_list.read_text())["Tracks"]) == 2,
                     "Multi-file chooser import into selected playlist")
            assert {track["FilePath"] for track in json.loads(new_list.read_text())["Tracks"]} == {
                str(audio), str(second)}
            assert len(json.loads(playlist_file.read_text())["Tracks"]) == 3
            assert now_playing(app, audio.name), "Browsing changed the playing track"
            print("PASS: multi-file picker imports into selected playlist, not the playing queue")

            def select_playlist(name):
                rows = lambda: next((node for lists in all_named(app, "Playlists") for node in descendants(lists)
                                     if node.name == name and node.getRole() == pyatspi.ROLE_LABEL), None)
                x_click(app, wait_for(rows, "Playlist row: " + name))

            def memory(playlist_path):
                playlist_id = json.loads(playlist_path.read_text())["Id"]
                saved = json.loads((library / "settings.json").read_text()).get("PlaylistMemory", [])
                return next((entry for entry in saved if entry["Playlist"] == playlist_id), None)

            def play_file(name):
                files = wait_for(lambda: named(app, "Playlist files"), "Playlist file list")
                x_click(app, wait_for(lambda: next((node.parent for node in descendants(files) if node.getRole() ==
                                                    pyatspi.ROLE_TABLE_CELL and node.name == name), None),
                                      "Playlist file row: " + name))
                subprocess.run(["xdotool", "key", "Return"], env=env, check=True)

            second_id = next(track["Id"] for track in json.loads(new_list.read_text())["Tracks"]
                             if track["FilePath"] == str(second))
            play_file(second.name)
            wait_for(lambda: now_playing(app, second.name) and named(app, "Pause"), "Play from the second playlist")
            click(app, "Pause")
            wait_for(lambda: named(app, "Play"), "Pause in the second playlist")
            click(app, "Seek forward 5 seconds")
            wait_for(lambda: position_seconds(app) >= 5, "Seek in the second playlist")
            select_playlist("Default")
            wait_for(lambda: (memory(new_list) or {}).get("Track") == second_id and memory(new_list)["Position"] >= 5,
                     "Switching playlists saves the selected file and position")
            play_file(audio.name)
            wait_for(lambda: now_playing(app, audio.name) and named(app, "Pause"), "Play from the first playlist")
            click(app, "Pause")
            select_playlist("New test list")
            wait_for(lambda: named(app, str(second)), "Returning to a playlist reselects its remembered file")
            play_file(second.name)
            wait_for(lambda: now_playing(app, second.name) and position_seconds(app) >= 5,
                     "Playing the remembered file resumes at its saved position")
            click(app, "Pause")
            print("PASS: each playlist remembers its selected file and resumes its playback position")
            playlist_options(app, 1, "Rename...")
            set_dialog_text(app, "Renamed test list")
            click(app, "Rename")
            wait_for(lambda: json.loads(new_list.read_text())["Name"] == "Renamed test list", "Playlist rename")
            playlist_options(app, 1, "Delete playlist...")
            click(app, "Yes")
            wait_for(lambda: not new_list.exists(), "Playlist deletion")
            for path, digest in originals.items():
                assert hashlib.sha256(path.read_bytes()).hexdigest() == digest
            print("PASS: settings, playlist create/rename/delete and original audio unchanged")

            running.terminate()
            running.wait(timeout=5)
            restarted = subprocess.Popen([str(player), "--library", str(library)],
                                         env=env, stdout=log, stderr=log)
            processes.append(restarted)
            time.sleep(0.5)
            restored = wait_for(lambda: app_named("xplayer"), "Restarted XPlayer")
            wait_for(lambda: named(restored, audio.name), "Playlist did not restore")
            assert named(restored, "Pause") is None, "Restart must not autoplay"
            print("PASS: restart restores playlists without autoplay")
        except Exception:
            log.flush()
            log.seek(0)
            print(log.read(), file=sys.stderr)
            raise
        finally:
            if analyzer_pid:
                try:
                    os.kill(analyzer_pid, signal.SIGTERM)
                except ProcessLookupError:
                    pass
            for process in reversed(processes):
                if process.poll() is None:
                    process.terminate()
                    process.wait(timeout=5)
            log.close()


if __name__ == "__main__":
    main()
