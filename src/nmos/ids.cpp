#include "nmos/ids.hpp"

#include "util/uuid.hpp"

namespace replay
{
namespace
{
std::string nameFor(std::string const& seed, std::string const& tail)
{
    return uuidV5(kUuidNamespaceUrl, "mxl-replay/" + seed + "/" + tail);
}
} // namespace

std::string NmosIds::videoReceiver(int camera, int phase) const
{
    return nameFor(seed, "in/" + std::to_string(camera) + "/video/" + std::to_string(phase));
}

std::string NmosIds::audioReceiver(int camera) const
{
    return nameFor(seed, "in/" + std::to_string(camera) + "/audio");
}

std::string NmosIds::tallyReceiver(bool camera, int index, bool program) const
{
    return nameFor(seed, std::string(camera ? "in/" : "out/") + std::to_string(index) + "/tally/" + (program ? "program" : "preview"));
}

std::string NmosIds::videoSource(int channel) const
{
    return nameFor(seed, "out/" + std::to_string(channel) + "/video/source");
}

std::string NmosIds::videoSender(int channel) const
{
    return nameFor(seed, "out/" + std::to_string(channel) + "/video/sender");
}

std::string NmosIds::videoFlow(int channel, std::string const& formatToken) const
{
    return nameFor(seed, "out/" + std::to_string(channel) + "/video/flow/" + formatToken);
}

std::string NmosIds::audioSource(int channel) const
{
    return nameFor(seed, "out/" + std::to_string(channel) + "/audio/source");
}

std::string NmosIds::audioSender(int channel) const
{
    return nameFor(seed, "out/" + std::to_string(channel) + "/audio/sender");
}

std::string NmosIds::audioFlow(int channel) const
{
    return nameFor(seed, "out/" + std::to_string(channel) + "/audio/flow");
}

std::string NmosIds::dataSource(int channel) const
{
    return nameFor(seed, "out/" + std::to_string(channel) + "/data/source");
}

std::string NmosIds::dataSender(int channel) const
{
    return nameFor(seed, "out/" + std::to_string(channel) + "/data/sender");
}

std::string NmosIds::dataFlow(int channel, std::string const& formatToken) const
{
    return nameFor(seed, "out/" + std::to_string(channel) + "/data/flow/" + formatToken);
}

std::string NmosIds::multiviewSource(int op) const
{
    return nameFor(seed, "operator/" + std::to_string(op) + "/multiview/source");
}

std::string NmosIds::multiviewSender(int op) const
{
    return nameFor(seed, "operator/" + std::to_string(op) + "/multiview/sender");
}

std::string NmosIds::multiviewFlow(int op, std::string const& formatToken) const
{
    return nameFor(seed, "operator/" + std::to_string(op) + "/multiview/flow/" + formatToken);
}

namespace
{
std::string mosaicName(int op)
{
    return op == 0 ? std::string("mosaic") : "operator/" + std::to_string(op) + "/mosaic";
}
} // namespace

std::string NmosIds::mosaicSource(int op) const
{
    return nameFor(seed, mosaicName(op) + "/source");
}

std::string NmosIds::mosaicSender(int op) const
{
    return nameFor(seed, mosaicName(op) + "/sender");
}

std::string NmosIds::mosaicFlow(int op, std::string const& formatToken) const
{
    return nameFor(seed, mosaicName(op) + "/flow/" + formatToken);
}

NmosIds makeNmosIds(std::string const& seed)
{
    NmosIds ids;
    ids.seed = seed;
    ids.node = nameFor(seed, "node");
    ids.device = nameFor(seed, "device");
    ids.domain = nameFor(seed, "domain");
    return ids;
}
} // namespace replay
