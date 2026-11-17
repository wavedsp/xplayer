#include "Window.h"
#include <cstdlib>
#include <iostream>

int main(int argc, char** argv)
{
    try {
        auto root = xplayer::Library::defaultRoot();
        std::vector<std::filesystem::path> files;
        bool positional = false;
        for (int i = 1; i < argc; ++i) {
            const std::string argument = argv[i];
            if (!positional && argument == "--help") {
                std::cout << "Usage: xplayer [--library DIRECTORY] [--] [audio-file ...]\n"
                             "Adds files to the selected playlist without autoplay.\n";
                return 0;
            }
            if (!positional && argument == "--version") {
                std::cout << "XPlayer " << XPLAYER_VERSION << '\n';
                return 0;
            }
            if (!positional && argument == "--") { positional = true; continue; }
            if (!positional && argument == "--library") {
                if (++i >= argc) throw std::runtime_error("--library requires a directory.");
                root = std::filesystem::absolute(argv[i]);
                continue;
            }
            if (!positional && !argument.empty() && argument[0] == '-') throw std::runtime_error("Unknown option: " + argument);
            files.push_back(std::filesystem::absolute(argument));
        }
        if (std::getenv("WSL_DISTRO_NAME") || std::getenv("WSL_INTEROP")) {
            if (!std::getenv("GDK_BACKEND")) g_setenv("GDK_BACKEND", "x11", FALSE);
            if (!std::getenv("GSK_RENDERER")) g_setenv("GSK_RENDERER", "cairo", FALSE);
        }
        // The default library uses the desktop-file id so the shell can match the window to its launcher
        // icon; separate test/import libraries must not forward requests into the user's normal library.
        const auto rootText = std::filesystem::absolute(root).lexically_normal().string();
        std::string applicationId = "org.tianwang.xplayer";
        if (rootText != std::filesystem::absolute(xplayer::Library::defaultRoot()).lexically_normal().string()) {
            char* hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256, rootText.c_str(), -1);
            applicationId += ".lib" + std::string(hash, 16);
            g_free(hash);
        }
        g_set_prgname("org.tianwang.xplayer");
        auto application = Gtk::Application::create(applicationId, Gio::Application::Flags::HANDLES_OPEN);
        std::unique_ptr<xplayer::Window> window;
        auto ensureWindow = [&] {
            if (!window) {
                window = std::make_unique<xplayer::Window>(application, root, std::filesystem::canonical("/proc/self/exe"));
            }
            window->present();
        };
        std::string startupError;
        application->signal_activate().connect([&] {
            try { ensureWindow(); }
            catch (const std::exception& error) { startupError = error.what(); application->quit(); }
        });
        application->signal_open().connect([&](const Gio::Application::type_vec_files& incoming, const Glib::ustring&) {
            try {
                ensureWindow();
                std::vector<std::filesystem::path> paths;
                for (const auto& file : incoming) paths.emplace_back(file->get_path());
                window->openFiles(paths);
            } catch (const std::exception& error) { startupError = error.what(); application->quit(); }
        });
        std::vector<std::string> arguments{argv[0]};
        if (!files.empty()) arguments.push_back("--");
        for (const auto& file : files) arguments.push_back(file.string());
        std::vector<char*> pointers;
        for (auto& argument : arguments) pointers.push_back(argument.data());
        pointers.push_back(nullptr);
        const int result = application->run(static_cast<int>(arguments.size()), pointers.data());
        if (!startupError.empty()) throw std::runtime_error(startupError);
        return result;
    } catch (const std::exception& error) {
        std::cerr << "xplayer: " << error.what() << '\n';
        return 1;
    }
}
