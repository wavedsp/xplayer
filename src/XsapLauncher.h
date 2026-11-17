#pragma once
#include <filesystem>
#include <string>
#include <vector>

namespace xplayer {
std::string findXsap(const std::string& configured, const std::filesystem::path& executable);
std::vector<std::string> xsapArguments(const std::string& executable, const std::filesystem::path& audio);
void launchXsap(const std::string& executable, const std::filesystem::path& audio);
} // namespace xplayer
