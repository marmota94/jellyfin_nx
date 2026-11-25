// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aurore.hpp>
#include <aurore/cadran/ui/cadran_kit.hpp>
#include <aurore/cadran/view/cadran_icon.hpp>
#include <stb_image.h>

#include <algorithm>
#include <chrono>
#include <deque>
#include <future>
#include <optional>

#include "jellyfin.hpp"

class PosterGallery {
public:
    static constexpr int Columns = 6;
    static constexpr int Gap = 14;
    static constexpr int CompactTileWidth = 156;
    static constexpr int CompactTileHeight = 240;

    aurore::Box* add(aurore::Box* row, const jellyfin::Item& item, const std::string& subtitle,
                     aurore::ActionListener open, bool compact = false)
    {
        using namespace aurore;
        const int tileWidth = compact ? CompactTileWidth : 180;
        const int artHeight = compact ? 176 : 228;
        const int progress = compact ? std::clamp(item.progress, 0, 100) : 0;
        auto* tile = new Box(Axis::COLUMN);
        tile->setId("item-" + item.id);
        tile->setDimensions(tileWidth, compact ? CompactTileHeight : TileHeight);
        tile->setShrink(0);
        tile->setPadding(8);
        tile->setGap(4);
        tile->setFocusable(true);
        auto description = item.name + ", " + subtitle;
        if (progress > 0)
            description += ", " + getStr("app/watch_progress", progress);
        tile->setAccessibilityLabel(description);
        tile->setCornerRadius(10);
        tile->setHighlightCornerRadius(10);
        tile->setHideHighlightBackground(true);
        tile->setThemeColor("backgroundColor", "cadran/surf");
        tile->addGestureRecognizer(new TapGestureRecognizer(tile));
        tile->registerClickAction(std::move(open));
        row->addView(tile);

        auto* art = addArtwork(tile, item, tileWidth - 16, artHeight, "poster-" + item.id, tile);

        if (progress > 0) {
            auto* bar = new cadran::kit::Bar();
            bar->setHeight(6);
            bar->setPositionType(PositionType::ABSOLUTE);
            bar->setPositionLeft(6);
            bar->setPositionRight(6);
            bar->setPositionBottom(6);
            bar->set(static_cast<float>(progress) / 100.0f);
            art->addView(bar);
        }

        auto* name = new Label();
        name->setText(item.name);
        name->setFontSize(compact ? 16 : 18);
        name->setHeight(22);
        name->setSingleLine(true);
        tile->addView(name);

        auto* detail = new Label();
        detail->setText(subtitle);
        detail->setFontSize(compact ? 13 : 14);
        detail->setHeight(18);
        detail->setSingleLine(true);
        detail->setThemeColor("textColor", "cadran/text2");
        tile->addView(detail);

        return tile;
    }

    aurore::Box* addArtwork(aurore::Box* parent, const jellyfin::Item& item, int width, int height,
                            const std::string& imageId, aurore::View* focus = nullptr)
    {
        using namespace aurore;
        auto* art = new Box(Axis::COLUMN);
        art->setDimensions(width, height);
        art->setShrink(0);
        art->setCornerRadius(6);
        art->setThemeColor("backgroundColor", "cadran/surf2");
        art->setJustifyContent(JustifyContent::CENTER);
        art->setAlignItems(AlignItems::CENTER);
        parent->addView(art);

        auto* placeholder = cadran::kit::icon(item.folder ? "folder" : "file", 40, "cadran/text3");
        art->addView(placeholder);

        auto* image = new Image();
        image->setId(imageId);
        image->setDimensions(width, height);
        image->setCornerRadius(6);
        image->setScalingType(ImageScalingType::FIT);
        image->setVisibility(Visibility::GONE);
        art->addView(image);
        tiles.push_back({item.posterId.empty() ? item.id : item.posterId, item.posterTag, focus, image, placeholder});
        return art;
    }

    void setViewport(aurore::ScrollingFrame* view, bool dashboard = false)
    {
        viewport = view;
        dashboardShelves = dashboard;
    }

    void resetViews()
    {
        viewport = nullptr;
        dashboardShelves = false;
        tiles.clear();
    }

    static bool loadImage(aurore::Image* image, const std::string& data)
    {
        if (data.empty() || data.size() > 1024 * 1024)
            return false;
        const auto* bytes = reinterpret_cast<const unsigned char*>(data.data());
        int width, height, channels;
        // Bound decoded textures even if the server ignores the thumbnail dimensions.
        if (!stbi_info_from_memory(bytes, static_cast<int>(data.size()), &width, &height, &channels) ||
            width <= 0 || height <= 0 || width > 480 || height > 480)
            return false;
        image->setImageFromMem(bytes, static_cast<int>(data.size()));
        return image->getTexture() != 0;
    }

    void forgetSession()
    {
        ++sessionGeneration;
        cache.clear();
    }

    std::optional<NVGcolor> focusColor(aurore::View* focus)
    {
        auto tile = std::ranges::find_if(tiles, [focus](const Tile& candidate) { return candidate.view == focus; });
        if (tile == tiles.end() || !tile->image->getTexture())
            return {};
        if (tile->sampledColor)
            return tile->color;
        const auto entry = std::ranges::find_if(cache, [&](const Entry& candidate) {
            return candidate.id == tile->id && candidate.tag == tile->tag;
        });
        if (entry == cache.end())
            return {};

        tile->sampledColor = true;
        int width = 0, height = 0;
        const auto* data = reinterpret_cast<const unsigned char*>(entry->data.data());
        auto* pixels = nvgDecodeImageMem(data, static_cast<int>(entry->data.size()), &width, &height);
        if (!pixels)
            return {};
        float rgb[3]{};
        float weight = 0;
        for (int i = 0; i < width * height; i += 11) {
            const auto* pixel = pixels + 4 * i;
            const int spread = std::max({pixel[0], pixel[1], pixel[2]}) -
                               std::min({pixel[0], pixel[1], pixel[2]});
            const float emphasis = (16 + spread) * (pixel[3] / 255.0f);
            for (int channel = 0; channel < 3; ++channel)
                rgb[channel] += pixel[channel] * emphasis;
            weight += emphasis;
        }
        nvgFreeImageData(pixels);
        if (weight > 0)
            tile->color = nvgRGBf(rgb[0] / (255 * weight), rgb[1] / (255 * weight), rgb[2] / (255 * weight));
        return tile->color;
    }

    void wait()
    {
        if (job.valid())
            job.wait();
    }

    void tick(const jellyfin::Session& session)
    {
        if (job.valid() && job.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            auto data = job.get();
            if (sessionGeneration == requestGeneration) {
                if (cache.size() == 36)
                    cache.pop_front();
                cache.push_back({std::move(pendingId), std::move(pendingTag), std::move(data)});
            }
        }
        if ((viewport && viewport->getHeight() <= 0) || session.token.empty())
            return;

        size_t start = 0;
        size_t end = tiles.size();
        if (viewport && !dashboardShelves) {
            const auto offset = std::max(0.0f, viewport->getContentOffsetY());
            const auto first = static_cast<size_t>(offset / RowHeight);
            const auto last = static_cast<size_t>((offset + viewport->getHeight()) / RowHeight);
            for (size_t i = 0; i < tiles.size(); ++i) {
                auto& tile = tiles[i];
                const auto row = i / Columns;
                if ((row + 2 < first || row > last + 2) && tile.image->getTexture()) {
                    tile.image->clear();
                    tile.image->setVisibility(aurore::Visibility::GONE);
                    tile.placeholder->setVisibility(aurore::Visibility::VISIBLE);
                    tile.loaded = false;
                }
            }
            // Load visible rows first. The next row can wait for unfinished visible artwork.
            start = first * Columns;
            end = std::min(tiles.size(), (last + 2) * Columns);
        }

        for (size_t i = start; i < end; ++i) {
            auto& tile = tiles[i];
            if (tile.loaded || tile.tag.empty())
                continue;
            const auto cached = std::ranges::find_if(cache, [&](const Entry& entry) {
                return entry.id == tile.id && entry.tag == tile.tag;
            });
            if (cached != cache.end()) {
                show(tile, cached->data);
                return;
            }
            if (job.valid())
                continue;
            pendingId = tile.id;
            pendingTag = tile.tag;
            requestGeneration = sessionGeneration;
            try {
                job = std::async(std::launch::async, [session, id = tile.id, tag = tile.tag] {
                    try {
                        return jellyfin::poster(session, id, tag);
                    } catch (const std::exception&) {
                        return std::string{};
                    }
                });
            } catch (const std::system_error&) {
                tile.loaded = true;
            }
            return;
        }
    }

private:
    static constexpr int TileHeight = 292;
    static constexpr int RowHeight = TileHeight + Gap;

    struct Tile {
        std::string id;
        std::string tag;
        aurore::View* view;
        aurore::Image* image;
        aurore::View* placeholder;
        bool loaded = false;
        std::optional<NVGcolor> color;
        bool sampledColor = false;
    };

    struct Entry {
        std::string id;
        std::string tag;
        std::string data;
    };

    static void show(Tile& tile, const std::string& data)
    {
        tile.loaded = true;
        if (loadImage(tile.image, data)) {
            tile.placeholder->setVisibility(aurore::Visibility::GONE);
            tile.image->setVisibility(aurore::Visibility::VISIBLE);
        }
    }

    aurore::ScrollingFrame* viewport = nullptr;
    bool dashboardShelves = false;
    std::vector<Tile> tiles;
    std::deque<Entry> cache;
    std::future<std::string> job;
    std::string pendingId, pendingTag;
    unsigned sessionGeneration = 0;
    unsigned requestGeneration = 0;
};
