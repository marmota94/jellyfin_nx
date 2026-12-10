// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cmath>
#include <string_view>
#include <vector>
#include <mpv/client.h>

namespace video_cache {

inline constexpr double WindowSeconds = 120;
// mpv accounts for compressed packets and their metadata, not decoded frames.
// Its limits can be exceeded by the packet currently being read.
inline constexpr const char* ForwardBytes = "128MiB";
inline constexpr const char* BackwardBytes = "128MiB";

struct Range {
    double start, end;
    bool operator==(const Range&) const = default;
};

inline const mpv_node* member(const mpv_node& node, std::string_view key)
{
    if (node.format == MPV_FORMAT_NODE_MAP && node.u.list) {
        for (int i = 0; i < node.u.list->num; ++i)
            if (node.u.list->keys[i] && key == node.u.list->keys[i])
                return &node.u.list->values[i];
    }
    return nullptr;
}

// mpv reports seekable packet ranges in its playback clock. Progressive
// Jellyfin streams start their clock at zero after a server-side seek.
inline std::vector<Range> readRanges(const mpv_node& state, double offset, double seekPreroll = 0)
{
    std::vector<Range> result;
    const auto* ranges = member(state, "seekable-ranges");
    if (!std::isfinite(offset) || !std::isfinite(seekPreroll) || seekPreroll < 0 ||
        !ranges || ranges->format != MPV_FORMAT_NODE_ARRAY || !ranges->u.list)
        return result;
    for (int i = 0; i < ranges->u.list->num; ++i) {
        const auto& range = ranges->u.list->values[i];
        const auto* start = member(range, "start");
        const auto* end = member(range, "end");
        if (!start || !end || start->format != MPV_FORMAT_DOUBLE || end->format != MPV_FORMAT_DOUBLE)
            continue;
        if (!std::isfinite(start->u.double_) || !std::isfinite(end->u.double_))
            continue;
        const double first = std::max(offset, start->u.double_ + offset + seekPreroll);
        const double last = end->u.double_ + offset;
        if (std::isfinite(first) && std::isfinite(last) && first < last)
            result.push_back({first, last});
    }
    return result;
}

// Both the timeline and cached-seek decision use this same two-minute window.
// Byte limits can shorten it. Disjoint ranges must remain disjoint: a gap has
// no packets even when data on either side of it is still resident.
inline std::vector<Range> window(const std::vector<Range>& ranges, double position, double duration)
{
    std::vector<Range> result;
    if (!std::isfinite(position) || position < 0)
        return result;
    const double first = std::max(0.0, position - WindowSeconds);
    const double last = std::isfinite(duration) && duration > 0
        ? std::min(duration, position + WindowSeconds) : position + WindowSeconds;
    for (const auto& range : ranges) {
        if (!std::isfinite(range.start) || !std::isfinite(range.end))
            continue;
        const double start = std::max(first, range.start), end = std::min(last, range.end);
        if (start < end)
            result.push_back({start, end});
    }
    return result;
}

inline bool contains(const std::vector<Range>& ranges, double target)
{
    return std::isfinite(target) && std::ranges::any_of(ranges, [target](const Range& range) {
        return target >= range.start && target < range.end;
    });
}

} // namespace video_cache
