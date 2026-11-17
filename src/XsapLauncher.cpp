#include "XsapLauncher.h"
#include <glib.h>
#include <stdexcept>
#include <unistd.h>

namespace xplayer {
namespace {
bool executableFile(const std::filesystem::path& path)
{
    return std::filesystem::is_regular_file(path) && ::access(path.c_str(), X_OK) == 0;
}
}

std::string findXsap(const std::string& configured, const std::filesystem::path& executable)
{
    if (!configured.empty()) {
        if (!executableFile(configured)) throw std::runtime_error("Configured XSap executable is missing or not executable: " + configured);
        return std::filesystem::absolute(configured).string();
    }
    if (char* found = g_find_program_in_path("xsap")) {
        std::string result(found);
        g_free(found);
        return result;
    }
    auto directory = std::filesystem::absolute(executable).parent_path();
    while (!directory.empty()) {
        for (const auto& relative : {std::filesystem::path("xsap"), std::filesystem::path("xsap/build/xsap"),
                                    std::filesystem::path("xsap/bin/xsap")}) {
            const auto candidate = directory / relative;
            if (executableFile(candidate)) return candidate.string();
        }
        if (directory == directory.parent_path()) break;
        directory = directory.parent_path();
    }
    throw std::runtime_error("XSap was not found. Install xsap on PATH or set its executable in Options.");
}

std::vector<std::string> xsapArguments(const std::string& executable, const std::filesystem::path& audio)
{
    if (!std::filesystem::is_regular_file(audio)) throw std::runtime_error("Audio file is missing: " + audio.string());
    return {executable, "--", std::filesystem::absolute(audio).lexically_normal().string()};
}

void launchXsap(const std::string& executable, const std::filesystem::path& audio)
{
    const auto arguments = xsapArguments(executable, audio);
    gchar* argv[] = {const_cast<char*>(arguments[0].c_str()), const_cast<char*>(arguments[1].c_str()),
                     const_cast<char*>(arguments[2].c_str()), nullptr};
    GError* error = nullptr;
    const auto directory = std::filesystem::absolute(audio).parent_path();
    if (!g_spawn_async(directory.c_str(), argv, nullptr, G_SPAWN_DEFAULT, nullptr, nullptr, nullptr, &error)) {
        const std::string text = error->message;
        g_error_free(error);
        throw std::runtime_error("Cannot launch XSap: " + text);
    }
}
} // namespace xplayer
