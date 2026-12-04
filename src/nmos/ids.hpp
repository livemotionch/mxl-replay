#pragma once

#include <string>

namespace replay
{
struct NmosIds
{
    std::string seed;
    std::string node;
    std::string device;
    std::string domain;
    [[nodiscard]] std::string videoReceiver(int camera, int phase) const;
    [[nodiscard]] std::string audioReceiver(int camera) const;
    // The IS-07 tally receivers: a camera's ("Cam <n> Tally Program") or a channel's ("LSM A Tally Program").
    [[nodiscard]] std::string tallyReceiver(bool camera, int index, bool program) const;
    [[nodiscard]] std::string videoSource(int channel) const;
    [[nodiscard]] std::string videoSender(int channel) const;
    [[nodiscard]] std::string videoFlow(int channel, std::string const& formatToken) const;
    [[nodiscard]] std::string audioSource(int channel) const;
    [[nodiscard]] std::string audioSender(int channel) const;
    [[nodiscard]] std::string audioFlow(int channel) const;
    [[nodiscard]] std::string dataSource(int channel) const;
    [[nodiscard]] std::string dataSender(int channel) const;
    [[nodiscard]] std::string dataFlow(int channel, std::string const& formatToken) const;
    // An operator's multiview (docs/plans/multiview.md §3): from its index, so they stay when operators are added.
    [[nodiscard]] std::string multiviewSource(int op) const;
    [[nodiscard]] std::string multiviewSender(int op) const;
    [[nodiscard]] std::string multiviewFlow(int op, std::string const& formatToken) const;
    // A mosaic as an MXL sender (PREVIEW_MOSAIC_OUTPUT=mxl): `op` 0 the shared one, else that operator's.
    // `formatToken`: its size and rate (the flow changes with them).
    [[nodiscard]] std::string mosaicSource(int op) const;
    [[nodiscard]] std::string mosaicSender(int op) const;
    [[nodiscard]] std::string mosaicFlow(int op, std::string const& formatToken) const;
};

[[nodiscard]] NmosIds makeNmosIds(std::string const& seed);
} // namespace replay
