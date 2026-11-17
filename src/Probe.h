#pragma once
#include "Library.h"

namespace xplayer {
// Reads tags, stream format, duration and size into track. Raw PCM uses the raw settings.
// Returns false (leaving track.issue set) when the file is missing or cannot be decoded.
bool probeTrack(Track& track, const RawFormat& raw, double timeoutSeconds = 5);
} // namespace xplayer
