#include "FileEditor.h"
#include "Library.h"
#include "Lyrics.h"
#include <fcntl.h>
#include <glib.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <optional>
#include <set>
#include <stdexcept>
#include <system_error>

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE (1 << 0)
#endif

namespace xplayer {
namespace fs = std::filesystem;
namespace {
std::runtime_error systemError(const std::string& action, const fs::path& path, int code = errno)
{
    return std::runtime_error(action + " " + path.string() + ": " + std::strerror(code));
}

bool present(const fs::path& path)
{
    std::error_code error;
    return fs::exists(fs::symlink_status(path, error));
}

void renameNoReplace(const fs::path& from, const fs::path& to)
{
#ifdef SYS_renameat2
    if (syscall(SYS_renameat2, AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) == 0) return;
    if (errno != ENOSYS && errno != EINVAL && errno != ENOTSUP) throw systemError("Could not rename to", to);
#endif
    if (present(to)) throw systemError("Could not rename to", to, EEXIST);
    if (std::rename(from.c_str(), to.c_str()) != 0) throw systemError("Could not rename to", to);
}

void renameOver(const fs::path& from, const fs::path& to)
{
    if (std::rename(from.c_str(), to.c_str()) != 0) throw systemError("Could not replace", to);
}

// Moves temporary over destination and keeps the original as backup (Windows File.Replace semantics).
void replace(const fs::path& temporary, const fs::path& destination, const fs::path& backup)
{
    if (::link(destination.c_str(), backup.c_str()) == 0) {
        if (std::rename(temporary.c_str(), destination.c_str()) != 0) {
            const int code = errno;
            ::unlink(backup.c_str());
            throw systemError("Could not replace", destination, code);
        }
        return;
    }
    renameNoReplace(destination, backup);
    if (std::rename(temporary.c_str(), destination.c_str()) != 0) {
        const int code = errno;
        std::rename(backup.c_str(), destination.c_str());
        throw systemError("Could not replace", destination, code);
    }
}

void writeNew(const fs::path& path, const std::string& bytes)
{
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd < 0) throw systemError("Could not create", path);
    std::size_t written = 0;
    while (written < bytes.size()) {
        const auto count = ::write(fd, bytes.data() + written, bytes.size() - written);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            const int code = errno;
            ::close(fd);
            throw systemError("Could not write", path, code);
        }
        written += static_cast<std::size_t>(count);
    }
    if (::fsync(fd) != 0 || ::close(fd) != 0) throw systemError("Could not write", path);
}

std::string readAll(const fs::path& path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file) throw systemError("Could not read", path);
    return std::string{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

std::string hidden(const fs::path& near, const std::string& suffix)
{
    return (near.parent_path() / (".xplayer-" + newId() + suffix)).string();
}

bool blank(const std::string& text) { return text.find_first_not_of(" \t\r\n\f\v") == std::string::npos; }

void validateName(const std::string& name)
{
    const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v'; };
    if (name.empty() || space(name.front()) || space(name.back()) ||
        name.find('/') != std::string::npos || name.find('\0') != std::string::npos || name.back() == '.' ||
        name == "." || name == ".." || name.size() > 240 || !g_utf8_validate(name.data(), static_cast<gssize>(name.size()), nullptr)) {
        throw std::runtime_error("Enter a valid file name without its extension or folder path.");
    }
}

struct Entry {
    fs::path source, target, temporary, backup;
    fs::path lyricsSource, lyricsTarget, lyricsTemporary, lyricsBackup;
    std::optional<std::string> lyricsText;
    bool staged = false, replaced = false, renamed = false, lyricsReplaced = false, copiedLyrics = false;
    bool lyricsExisted = false;
    std::uintmax_t length = 0, lyricsLength = 0;
    fs::file_time_type writeTime, lyricsWriteTime;

    Entry(fs::path from, fs::path to) : source(std::move(from)), target(std::move(to))
    {
        temporary = hidden(source, source.extension().string());
        backup = source.string() + ".xplayer-" + newId() + ".bak";
        length = fs::file_size(source);
        writeTime = fs::last_write_time(source);
    }

    void prepareLyrics()
    {
        if (lyricsTarget.empty()) return;
        lyricsTemporary = lyricsTarget.string() + ".xplayer-" + newId() + ".tmp";
        lyricsBackup = lyricsTarget.string() + ".xplayer-" + newId() + ".bak";
        lyricsExisted = present(lyricsTarget);
        if (lyricsExisted) {
            lyricsLength = fs::file_size(lyricsTarget);
            lyricsWriteTime = fs::last_write_time(lyricsTarget);
        }
    }

    void stage(const MetadataEdit& edit)
    {
        if (!lyricsTarget.empty()) {
            writeNew(lyricsTemporary, lyricsText ? *lyricsText : readAll(lyricsSource));
            const auto& model = lyricsExisted ? lyricsTarget : lyricsSource;
            if (!model.empty() && present(model)) fs::permissions(lyricsTemporary, fs::status(model).permissions(), fs::perm_options::replace);
        }
        if (!edit.hasTags()) return;
        fs::copy_file(source, temporary, fs::copy_options::none);
        staged = true;
        writeTags(temporary, edit);
        // The edited copy replaces the original, so it keeps the original's permission bits.
        fs::permissions(temporary, fs::status(source).permissions(), fs::perm_options::replace);
    }

    void checkUnchanged() const
    {
        std::error_code error;
        if (fs::file_size(source, error) != length || fs::last_write_time(source, error) != writeTime || error) {
            throw std::runtime_error("The file changed while its edits were being prepared. Please try again:\n" + source.string());
        }
        if (!lyricsTarget.empty() &&
            (present(lyricsTarget) != lyricsExisted ||
             (lyricsExisted && (fs::file_size(lyricsTarget, error) != lyricsLength ||
                                fs::last_write_time(lyricsTarget, error) != lyricsWriteTime)))) {
            throw std::runtime_error("The destination lyrics changed while preparing the edit. Please try again.");
        }
    }

    void commit()
    {
        if (staged) {
            replace(temporary, source, backup);
            replaced = true;
        }
        if (source != target) {
            renameNoReplace(source, target);
            renamed = true;
        }
        if (!lyricsTarget.empty()) {
            if (lyricsExisted) {
                replace(lyricsTemporary, lyricsTarget, lyricsBackup);
                lyricsReplaced = true;
            } else {
                renameNoReplace(lyricsTemporary, lyricsTarget);
                copiedLyrics = true;
            }
        }
    }

    void rollback()
    {
        std::vector<std::string> errors;
        try {
            if (copiedLyrics) {
                fs::remove(lyricsTarget);
                copiedLyrics = false;
            }
            if (lyricsReplaced) {
                renameOver(lyricsBackup, lyricsTarget);
                lyricsReplaced = false;
            }
        } catch (const std::exception& failure) {
            errors.emplace_back(failure.what());
        }
        try {
            if (renamed) {
                renameNoReplace(target, source);
                renamed = false;
            }
            if (replaced) {
                renameOver(backup, source);
                replaced = false;
            }
        } catch (const std::exception& failure) {
            errors.emplace_back(failure.what());
        }
        if (!errors.empty()) {
            std::string text;
            for (const auto& error : errors) text += (text.empty() ? "" : "\n") + error;
            throw std::runtime_error(text);
        }
    }
};

std::vector<Entry> plan(const std::vector<fs::path>& paths, const MetadataEdit& edit)
{
    std::vector<fs::path> sources;
    std::set<fs::path> seen;
    for (const auto& path : paths) {
        auto full = fs::absolute(path).lexically_normal();
        if (seen.insert(full).second) sources.push_back(std::move(full));
    }
    if (sources.empty() || edit.empty()) throw std::runtime_error("Select files and at least one field to change.");
    if (sources.size() > 1 && (edit.fileName || edit.title)) {
        throw std::runtime_error("File name and Title can only be edited for a single file.");
    }
    if (sources.size() > 1 && (edit.lyrics || edit.artwork)) {
        throw std::runtime_error("Downloaded lyrics and artwork must be applied to one file at a time.");
    }
    if (edit.lyrics) {
        if (blank(*edit.lyrics) || edit.lyrics->size() > 2 * 1024 * 1024 ||
            !g_utf8_validate(edit.lyrics->data(), static_cast<gssize>(edit.lyrics->size()), nullptr)) {
            throw std::runtime_error("Lyrics must be nonempty and no larger than 2 MiB.");
        }
        parseLyrics(*edit.lyrics);
    }
    if (edit.artwork) validateArtwork(*edit.artwork);
    if (edit.fileName) validateName(*edit.fileName);
    for (const auto* field : {&edit.title, &edit.artist, &edit.album}) {
        if (*field && !g_utf8_validate((*field)->data(), static_cast<gssize>((*field)->size()), nullptr)) {
            throw std::runtime_error("Tags must be valid UTF-8 text.");
        }
    }
    std::vector<Entry> entries;
    for (const auto& source : sources) {
        if (!isSupported(source)) throw std::runtime_error("Unsupported audio file: " + source.string());
        if (edit.hasTags() && isRaw(source)) {
            throw std::runtime_error("RAW/PCM files have no embedded Title, Artist or Album tags. Only their file name can be edited.");
        }
        if (!fs::is_regular_file(source)) throw std::runtime_error("File not found: " + source.string());
        if (::access(source.c_str(), W_OK) != 0) throw std::runtime_error("The file is read-only: " + source.string());
        if (::access(source.parent_path().c_str(), W_OK | X_OK) != 0) {
            throw std::runtime_error("The folder is read-only: " + source.parent_path().string());
        }
        const auto target = edit.fileName ? source.parent_path() / (*edit.fileName + source.extension().string()) : source;
        if (source != target && present(target)) {
            throw std::runtime_error("The name is already in use. No files were changed:\n" + target.string());
        }
        Entry entry(source, target);
        const auto sidecar = lyricsSidecar(source);
        if (edit.lyrics) {
            entry.lyricsText = edit.lyrics;
            entry.lyricsTarget = source == target && !sidecar.empty() ? sidecar : fs::path(target).replace_extension(".lrc");
            if (present(entry.lyricsTarget) && !edit.replaceLyrics) {
                throw std::runtime_error("Lyrics already exist. Select explicit replacement to overwrite the .lrc file.");
            }
        } else if (source != target && !sidecar.empty()) {
            entry.lyricsSource = sidecar;
            entry.lyricsTarget = fs::path(target).replace_extension(sidecar.extension());
            if (present(entry.lyricsTarget)) {
                throw std::runtime_error("A lyrics file already uses the new name. No files were changed:\n" + entry.lyricsTarget.string());
            }
        }
        entry.prepareLyrics();
        entries.push_back(std::move(entry));
    }
    return entries;
}

std::vector<std::string> cleanup(const std::vector<Entry>& entries, bool committed)
{
    std::vector<std::string> warnings;
    for (const auto& entry : entries) {
        std::vector<fs::path> paths{entry.lyricsTemporary};
        if (entry.staged) paths.push_back(entry.temporary);
        if (committed || !entry.replaced) paths.push_back(entry.backup);
        if (committed || !entry.lyricsReplaced) paths.push_back(entry.lyricsBackup);
        // The sidecar moved with a renamed file; WPlayer leaves the old copy behind, which would orphan it.
        if (committed && !entry.lyricsSource.empty()) paths.push_back(entry.lyricsSource);
        for (const auto& path : paths) {
            if (path.empty()) continue;
            std::error_code error;
            fs::remove(path, error);
            if (error) warnings.push_back("Could not remove temporary file " + path.string() + ": " + error.message());
        }
    }
    return warnings;
}

void checkCancel(const Cancellation* cancel)
{
    if (cancel && cancel->cancelled()) throw std::runtime_error("The edit was cancelled.");
}
} // namespace

fs::path lyricsSidecar(const fs::path& audio)
{
    for (const char* extension : {".lrc", ".LRC"}) {
        auto sidecar = audio;
        sidecar.replace_extension(extension);
        std::error_code error;
        if (fs::is_regular_file(sidecar, error)) return sidecar;
    }
    return {};
}

FileEditResult applyFileEdit(const std::vector<fs::path>& paths, const MetadataEdit& edit,
                             const std::function<void(const std::vector<EditedFile>&)>& saveReferences,
                             const Cancellation* cancel)
{
    auto entries = plan(paths, edit);
    try {
        for (auto& entry : entries) {
            checkCancel(cancel);
            entry.stage(edit);
        }
        checkCancel(cancel);
        for (const auto& entry : entries) entry.checkUnchanged();
        for (auto& entry : entries) entry.commit();
        std::vector<EditedFile> files;
        for (const auto& entry : entries) files.push_back({entry.source.string(), entry.target.string(), fs::file_size(entry.target)});
        if (saveReferences) saveReferences(files);
        return {std::move(files), cleanup(entries, true)};
    } catch (const std::exception& failure) {
        std::vector<std::string> errors;
        for (auto entry = entries.rbegin(); entry != entries.rend(); ++entry) {
            try {
                entry->rollback();
            } catch (const std::exception& restore) {
                errors.push_back("Could not restore " + entry->source.string() + ": " + restore.what() +
                                 ". Keep recovery backups, if present: " + entry->backup.string() +
                                 (entry->lyricsBackup.empty() ? "" : "; " + entry->lyricsBackup.string()));
            }
        }
        const auto warnings = cleanup(entries, false);
        errors.insert(errors.end(), warnings.begin(), warnings.end());
        if (!errors.empty()) {
            std::string text = std::string("Editing failed: ") + failure.what() + "\n";
            for (const auto& error : errors) text += "\n" + error;
            throw std::runtime_error(text);
        }
        throw std::runtime_error(std::string("No file edits were kept. ") + failure.what());
    }
}
} // namespace xplayer
