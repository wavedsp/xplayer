#pragma once
#include "Cancellation.h"
#include "Tags.h"
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace xplayer {
struct EditedFile {
    std::string originalPath;
    std::string filePath;
    std::uintmax_t size = 0;
};

struct FileEditResult {
    std::vector<EditedFile> files;
    std::vector<std::string> warnings;
};

// Port of WPlayer's AudioFileEditor. Changes are staged in hidden temporary copies beside each file, committed
// together, and rolled back if any file or saveReferences fails. FileName is the new name without its extension.
// saveReferences runs on the calling thread after the files are committed; it must throw to undo the edit.
// Throws std::runtime_error with "No file edits were kept." when everything was restored.
FileEditResult applyFileEdit(const std::vector<std::filesystem::path>& paths, const MetadataEdit& edit,
                             const std::function<void(const std::vector<EditedFile>&)>& saveReferences,
                             const Cancellation* cancel = nullptr);
// The .lrc (or .LRC) sidecar beside an audio file, or empty when there is none.
std::filesystem::path lyricsSidecar(const std::filesystem::path& audio);
} // namespace xplayer
