#include "PlaybackOrder.h"
#include <algorithm>

namespace xplayer {
namespace {
bool contains(const std::vector<std::string>& values, const std::string& id)
{
    return std::find(values.begin(), values.end(), id) != values.end();
}
}

void PlaybackOrder::reset()
{
    history_.clear();
    bag_.clear();
    index_ = -1;
    shuffleStarted_ = false;
}

void PlaybackOrder::select(const std::string& id)
{
    if (index_ >= 0 && history_[index_] == id) return;
    history_.resize(static_cast<std::size_t>(index_ + 1));
    history_.push_back(id);
    index_ = static_cast<int>(history_.size()) - 1;
    bag_.erase(std::remove(bag_.begin(), bag_.end(), id), bag_.end());
}

std::optional<std::string> PlaybackOrder::next(const std::vector<std::string>& tracks,
                                               const std::string& current, Mode mode, bool ended)
{
    if (tracks.empty()) return {};
    if (mode_ != mode) {
        bag_.clear();
        shuffleStarted_ = false;
        mode_ = mode;
    }
    if (ended && mode == Mode::SingleFile) return {};
    if (ended && mode == Mode::RepeatOne && contains(tracks, current)) return current;
    const bool randomMode = mode == Mode::Shuffle || mode == Mode::Random;
    if (randomMode) {
        while (index_ + 1 < static_cast<int>(history_.size())) {
            if (contains(tracks, history_[++index_])) return history_[index_];
        }
    }
    std::string nextId;
    if (mode == Mode::Shuffle) {
        bag_.erase(std::remove_if(bag_.begin(), bag_.end(), [&](const auto& id) {
            return !contains(tracks, id) || id == current;
        }), bag_.end());
        if (bag_.empty()) {
            for (const auto& id : tracks) if (shuffleStarted_ || id != current) bag_.push_back(id);
            shuffleStarted_ = true;
            if (bag_.empty()) bag_.push_back(tracks.front());
            std::shuffle(bag_.begin(), bag_.end(), random_);
            if (bag_.size() > 1 && bag_.front() == current) std::swap(bag_[0], bag_[1]);
        }
        nextId = bag_.front();
        bag_.erase(bag_.begin());
    } else if (mode == Mode::Random) {
        auto candidates = tracks;
        if (candidates.size() > 1) candidates.erase(std::remove(candidates.begin(), candidates.end(), current), candidates.end());
        nextId = candidates[std::uniform_int_distribution<std::size_t>(0, candidates.size() - 1)(random_)];
    } else {
        auto currentIt = std::find(tracks.begin(), tracks.end(), current);
        auto nextIt = currentIt == tracks.end() ? tracks.begin() : std::next(currentIt);
        if (nextIt == tracks.end()) {
            if (ended && (mode == Mode::InOrder || mode == Mode::RepeatOne)) return {};
            nextIt = tracks.begin();
        }
        nextId = *nextIt;
    }
    select(nextId);
    return nextId;
}

std::optional<std::string> PlaybackOrder::previous(const std::vector<std::string>& tracks,
                                                   const std::string& current, Mode mode)
{
    if (tracks.empty()) return {};
    if (mode == Mode::Shuffle || mode == Mode::Random) {
        while (index_ > 0) if (contains(tracks, history_[--index_])) return history_[index_];
        return contains(tracks, current) ? current : tracks.front();
    }
    auto it = std::find(tracks.begin(), tracks.end(), current);
    const auto id = it == tracks.begin() || it == tracks.end() ? tracks.back() : *std::prev(it);
    select(id);
    return id;
}
} // namespace xplayer
