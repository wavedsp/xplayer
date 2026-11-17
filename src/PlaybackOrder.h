#pragma once
#include "Library.h"
#include <optional>
#include <random>

namespace xplayer {
class PlaybackOrder {
public:
    explicit PlaybackOrder(unsigned seed = std::random_device{}()) : random_(seed) {}
    void reset();
    void select(const std::string& id);
    std::optional<std::string> next(const std::vector<std::string>& tracks,
                                    const std::string& current, Mode mode, bool ended = false);
    std::optional<std::string> previous(const std::vector<std::string>& tracks,
                                        const std::string& current, Mode mode);
private:
    std::mt19937 random_;
    std::vector<std::string> history_;
    std::vector<std::string> bag_;
    int index_ = -1;
    Mode mode_ = Mode::InOrder;
    bool shuffleStarted_ = false;
};
} // namespace xplayer
