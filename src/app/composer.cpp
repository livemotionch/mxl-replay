#include "app/composer.hpp"

#include "media/scale.hpp"
#include "media/timebase.hpp"
#include "media/v210.hpp"
#include "ops/preview.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <sstream>

namespace replay
{
namespace
{
constexpr std::uint16_t kBlackY = 64;
constexpr std::uint16_t kBlackC = 512;

Rgba tallyColour(int tally)
{
    switch (tally)
    {
    case 1:
        return {220, 32, 32, 255};
    case 2:
        return {32, 180, 64, 255};
    case 3:
        return {220, 160, 32, 255};
    default:
        return {0, 0, 0, 0};
    }
}

Rgba stateColour(std::string const& state)
{
    if (state == "LIVE")
    {
        return {217, 72, 59, 235};
    }
    if (state == "PLAY")
    {
        return {32, 150, 70, 235};
    }
    if (state == "PAUSE" || state == "CUE")
    {
        return {200, 140, 30, 235};
    }
    return {70, 80, 95, 235};
}

std::string percent(double speed)
{
    return std::to_string(static_cast<long long>(std::lround(speed * 100))) + "%";
}

// "PLAY 50%", "LIVE", "PAUSE".
std::string stateText(std::string const& state, double speed)
{
    return state == "PLAY" ? state + " " + percent(speed) : state;
}

int scaled(double value, double s, int least)
{
    return std::max(least, static_cast<int>(std::lround(value * s)));
}

// Text on a bar: vertically centred on [top, top + height).
void barText(Overlay& overlay, int x, int top, int height, std::string const& text, int size, Rgba colour)
{
    overlay.text(x, top + (height - size) / 2, text, size, colour);
}
} // namespace

Rgba multiviewChannelColour(int channel)
{
    // Not red, green or amber (tally) and not the yellow of the controlled outline.
    static constexpr Rgba kColours[] = {{77, 163, 255, 255}, {192, 132, 252, 255}, {34, 211, 238, 255}, {244, 114, 182, 255}, {163, 230, 53, 255},
        {251, 146, 60, 255}, {229, 231, 235, 255}, {129, 140, 248, 255}};
    return kColours[static_cast<std::size_t>(std::max(0, channel - 1)) % std::size(kColours)];
}

std::shared_ptr<Frame10 const> MultiviewTileCache::get(Engine const& engine, int camera, std::uint64_t frameNs, int minWidth)
{
    Key const key{camera, frameNs, minWidth};
    {
        std::lock_guard lock{mutex_};
        if (auto const it = entries_.find(key); it != entries_.end())
        {
            it->second.used = ++clock_;
            return it->second.frame;
        }
    }
    auto frame = std::make_shared<Frame10>();
    if (!engine.decodeStoredFrame(camera, frameNs, minWidth, *frame))
    {
        return nullptr;
    }
    std::lock_guard lock{mutex_};
    ++decodes_;
    if (entries_.size() >= capacity_)
    {
        auto oldest = entries_.begin();
        for (auto it = entries_.begin(); it != entries_.end(); ++it)
        {
            if (it->second.used < oldest->second.used)
            {
                oldest = it;
            }
        }
        entries_.erase(oldest);
    }
    entries_[key] = Entry{frame, ++clock_};
    return frame;
}

std::uint64_t MultiviewTileCache::decodes() const
{
    std::lock_guard lock{mutex_};
    return decodes_;
}

MultiviewComposer::MultiviewComposer(Engine& engine, int op, MultiviewTileCache& cache)
    : engine_(engine)
    , op_(op)
    , cache_(cache)
    , width_(engine.config().format.width)
    , height_(engine.config().format.height)
    , step_(static_cast<std::uint64_t>(mosaicStep(engine.config())))
{
    // The operator's channels need a restart to change (Operators::sameLayout): the layout is made once.
    auto const operators = engine.operators();
    std::vector<int> channels;
    if (auto const* found = operators.find(op))
    {
        channels = found->channels;
    }
    std::vector<int> cameras;
    for (auto const& camera : engine.config().cameras)
    {
        cameras.push_back(camera.index);
    }
    layout_ = multiviewLayout(width_, height_, channels, cameras);
    base_.allocate(width_, height_);
    base_.fill(kBlackY, kBlackC, kBlackC);
    shown_.resize(layout_.tiles.size());
    overlay_.resize(width_, height_);
    pool_.push_back(std::make_shared<std::vector<std::uint8_t>>(v210Size(width_, height_)));
    packV210WithOverlay(base_, nullptr, pool_.front()->data());
    for (char const* result : {"drawn", "repeat", "missing"})
    {
        engine_.metrics().inc("multiview_tiles_total", {{"operator", std::to_string(op_)}, {"result", result}}, 0);
    }
    engine_.metrics().inc("multiview_late_total", {{"operator", std::to_string(op_)}}, 0);
}

std::vector<std::uint8_t> const& MultiviewComposer::compose(std::uint64_t taiNs)
{
    auto const index = timestampToIndex(engine_.config().format.rateNum, engine_.config().format.rateDen, taiNs);
    // The tiles refresh at the mosaic rate; a grid that jumped (a resync) composes at once.
    if (!composed_ || index % step_ == 0 || index >= lastIndex_ + step_ || index < lastIndex_)
    {
        composed_ = true;
        lastIndex_ = index;
        refresh();
    }
    return *pool_[current_];
}

void MultiviewComposer::countTile(char const* result)
{
    engine_.metrics().inc("multiview_tiles_total", {{"operator", std::to_string(op_)}, {"result", result}});
    auto& count = std::strcmp(result, "drawn") == 0 ? counts_.drawn : std::strcmp(result, "repeat") == 0 ? counts_.repeat : counts_.missing;
    ++count;
}

void MultiviewComposer::refresh()
{
    auto const began = std::chrono::steady_clock::now();
    MultiviewState state;
    // The only part under the engine lock: the state and a copy of each channel's last picture.
    if (!engine_.multiviewState(op_, state, &pictures_))
    {
        return;
    }
    bool changed = false;
    std::size_t channel = 0;
    std::size_t camera = 0;
    for (std::size_t i = 0; i < layout_.tiles.size(); ++i)
    {
        auto const& tile = layout_.tiles[i];
        auto& shown = shown_[i];
        TileRect const rect{tile.rect.x, tile.rect.y, tile.rect.w, tile.rect.h};
        if (tile.kind == "channel")
        {
            auto& picture = channel < pictures_.size() ? pictures_[channel] : shown.picture;
            ++channel;
            if (picture.empty())
            {
                if (!shown.valid || !shown.missing)
                {
                    fillRect10(base_, rect, kBlackY, kBlackC, kBlackC);
                    changed = true;
                }
                shown.valid = true;
                shown.missing = true;
                shown.picture.clear();
                countTile("missing");
                continue;
            }
            // A paused channel repeats its picture: compared, not scaled again.
            if (shown.valid && !shown.missing && shown.picture.size() == picture.size() && std::memcmp(shown.picture.data(), picture.data(), picture.size()) == 0)
            {
                countTile("repeat");
                continue;
            }
            scaleV210Into(base_, rect, picture.data(), width_, height_);
            // The copy becomes the tile's picture; the old one is the buffer of the next copy.
            shown.picture.swap(picture);
            shown.valid = true;
            shown.missing = false;
            changed = true;
            countTile("drawn");
            continue;
        }
        auto const* cam = camera < state.cameras.size() ? &state.cameras[camera] : nullptr;
        ++camera;
        if (cam == nullptr || !cam->found)
        {
            if (!shown.valid || !shown.missing)
            {
                fillRect10(base_, rect, kBlackY, kBlackC, kBlackC);
                changed = true;
            }
            shown.valid = true;
            shown.missing = true;
            countTile("missing");
            continue;
        }
        // The same stored frame: nothing is decoded or scaled again (a paused channel costs nothing here).
        if (shown.valid && !shown.missing && shown.frameNs == cam->frameNs)
        {
            countTile("repeat");
            continue;
        }
        auto const frame = cache_.get(engine_, cam->index, cam->frameNs, rect.w);
        if (!frame)
        {
            if (!shown.valid || !shown.missing)
            {
                fillRect10(base_, rect, kBlackY, kBlackC, kBlackC);
                changed = true;
            }
            shown.valid = true;
            shown.missing = true;
            countTile("missing");
            continue;
        }
        scaleFrameInto(base_, rect, *frame);
        shown.valid = true;
        shown.missing = false;
        shown.frameNs = cam->frameNs;
        changed = true;
        countTile("drawn");
    }
    changed = updateOverlay(state) || changed;
    if (changed)
    {
        // A picture nobody else holds (the preview may still read the last one).
        std::size_t next = pool_.size();
        for (std::size_t i = 0; i < pool_.size(); ++i)
        {
            if (i != current_ && pool_[i].use_count() == 1)
            {
                next = i;
                break;
            }
        }
        if (next == pool_.size())
        {
            pool_.push_back(std::make_shared<std::vector<std::uint8_t>>(v210Size(width_, height_)));
        }
        packV210WithOverlay(base_, &prepared_, pool_[next]->data());
        current_ = next;
        engine_.keepMultiviewPicture(op_, pool_[current_]);
        ++counts_.composes;
    }
    engine_.metrics().observe("multiview_compose_seconds", {{"operator", std::to_string(op_)}},
        std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count());
}

bool MultiviewComposer::updateOverlay(MultiviewState const& state)
{
    bool const blend2d = overlayUsesBlend2d();
    std::string const dot = blend2d ? " \xC2\xB7 " : " - "; // U+00B7; the 8×8 font is ASCII
    auto const& cfg = engine_.config();
    std::string const positionTc = formatTimecode(state.positionNs, cfg.format.rateNum, cfg.format.rateDen);
    std::string const headerLeft = state.label + dot + "FOLLOWING " + state.followLabel;
    std::string const headerRight = (state.live ? std::string("LIVE") : percent(state.speed)) + "  " + positionTc;
    // Everything the overlay shows: drawn again only when this changes.
    std::ostringstream key;
    key << headerLeft << '|' << headerRight;
    for (auto const& channel : state.channels)
    {
        key << "|c" << channel.index << ':' << channel.label << ':' << stateText(channel.state, channel.speed) << ':' << channel.timecode << ':' << channel.tally << ':'
            << channel.controlled << channel.primary;
    }
    for (auto const& camera : state.cameras)
    {
        key << "|k" << camera.index << ':' << camera.label << ':' << camera.colour << ':' << camera.found << ':' << camera.timecode;
        for (auto const& [on, red] : camera.on)
        {
            key << ',' << on << red;
        }
    }
    if (key.str() == overlayKey_)
    {
        return false;
    }
    overlayKey_ = key.str();
    double const s = height_ / 1080.0;
    drawOverlay(overlay_, [&](Overlay& overlay) {
        // Header: the operator, the channel it follows, its speed and the position.
        auto const& header = layout_.header;
        overlay.fillRect(header.x, header.y, header.w, header.h, {14, 18, 24, 255});
        int const headerSize = scaled(30, s, 8);
        int const pad = scaled(16, s, 2);
        int const rightWidth = overlay.textWidth(headerRight, headerSize);
        barText(overlay, header.x + pad, header.y, header.h, fitText(overlay, headerLeft, headerSize, header.w - rightWidth - 4 * pad), headerSize,
            {255, 255, 255, 255});
        barText(overlay, header.x + header.w - pad - rightWidth, header.y, header.h, headerRight, headerSize, {255, 255, 255, 255});

        std::size_t channel = 0;
        std::size_t camera = 0;
        for (auto const& tile : layout_.tiles)
        {
            auto const& r = tile.rect;
            int const border = scaled(6, s, 2);
            // A thin frame between tiles; the tally replaces it.
            if (tile.kind == "channel")
            {
                if (channel >= state.channels.size())
                {
                    continue;
                }
                auto const& ch = state.channels[channel++];
                overlay.strokeRect(r.x, r.y, r.w, r.h, border, ch.tally != 0 ? tallyColour(ch.tally) : Rgba{40, 48, 60, 255});
                if (ch.controlled)
                {
                    // Controlled: an outline inside the tally border, thicker on the primary.
                    int const thickness = ch.primary ? scaled(10, s, 4) : scaled(4, s, 2);
                    overlay.strokeRect(r.x + border, r.y + border, r.w - 2 * border, r.h - 2 * border, thickness, {250, 204, 21, 255});
                }
                int const size = std::max(8, std::min(scaled(28, s, 8), r.h / 14));
                int const bar = size * 3 / 2;
                int const inset = border + (ch.controlled && ch.primary ? scaled(10, s, 4) : scaled(4, s, 2));
                int const barY = r.y + r.h - inset - bar;
                overlay.fillRect(r.x + inset, barY, r.w - 2 * inset, bar, {0, 0, 0, 170});
                int const tcWidth = overlay.textWidth(ch.timecode, size);
                barText(overlay, r.x + r.w - inset - pad - tcWidth, barY, bar, ch.timecode, size, {255, 255, 255, 255});
                barText(overlay, r.x + inset + pad, barY, bar, fitText(overlay, ch.label, size, r.w - 2 * inset - 3 * pad - tcWidth), size, {255, 255, 255, 255});
                // State and speed, top left.
                auto const text = stateText(ch.state, ch.speed);
                int const badgeWidth = overlay.textWidth(text, size) + 2 * pad;
                overlay.fillRect(r.x + inset + pad, r.y + inset + pad, badgeWidth, bar, stateColour(ch.state));
                barText(overlay, r.x + inset + 2 * pad, r.y + inset + pad, bar, text, size, {255, 255, 255, 255});
                continue;
            }
            if (camera >= state.cameras.size())
            {
                continue;
            }
            auto const& cam = state.cameras[camera++];
            int const thin = scaled(2, s, 2);
            overlay.strokeRect(r.x, r.y, r.w, r.h, thin, {40, 48, 60, 255});
            int const size = std::max(8, std::min(scaled(22, s, 8), r.h / 10));
            int const bar = size * 3 / 2;
            int const small = std::max(2, pad / 2);
            int const barY = r.y + r.h - thin - bar;
            overlay.fillRect(r.x + thin, barY, r.w - 2 * thin, bar, {0, 0, 0, 170});
            // The camera's colour swatch, its label, and the timecode of the frame shown.
            int const swatch = size * 2 / 3;
            overlay.fillRect(r.x + thin + small, barY + (bar - swatch) / 2, swatch, swatch, parseHexColor(cam.colour, {59, 130, 246, 255}));
            int const tcWidth = cam.found ? overlay.textWidth(cam.timecode, size) : 0;
            if (cam.found)
            {
                barText(overlay, r.x + r.w - thin - small - tcWidth, barY, bar, cam.timecode, size, {255, 255, 255, 255});
            }
            int const labelX = r.x + thin + 2 * small + swatch;
            barText(overlay, labelX, barY, bar, fitText(overlay, cam.label, size, r.x + r.w - thin - 2 * small - tcWidth - labelX), size, {255, 255, 255, 255});
            if (!cam.found)
            {
                int const big = std::max(8, size * 3 / 2);
                std::string const none = "NO FRAME";
                overlay.text(r.x + (r.w - overlay.textWidth(none, big)) / 2, r.y + (r.h - bar - big) / 2, none, big, {200, 200, 200, 255});
            }
            // A strip for every channel showing this camera, in the channel's colour (red while its tally is red).
            if (!cam.on.empty())
            {
                int const strip = std::max(6, size);
                int const count = static_cast<int>(cam.on.size());
                int const segment = (r.w - 2 * thin) / count;
                for (int i = 0; i < count; ++i)
                {
                    auto const [on, red] = cam.on[static_cast<std::size_t>(i)];
                    int const x = r.x + thin + i * segment;
                    overlay.fillRect(x, r.y + thin, segment - (i + 1 < count ? thin : 0), strip, red ? tallyColour(1) : multiviewChannelColour(on));
                    auto const& channels = cfg.channelList;
                    auto const label = on >= 1 && on <= static_cast<int>(channels.size()) ? channels[static_cast<std::size_t>(on - 1)].label : std::to_string(on);
                    int const textSize = std::max(8, strip * 3 / 4);
                    barText(overlay, x + small, r.y + thin, strip, fitText(overlay, label, textSize, segment - 2 * small), textSize, {0, 0, 0, 255});
                }
            }
        }
    });
    prepareOverlay(overlay_, prepared_);
    ++counts_.overlays;
    return true;
}
} // namespace replay
