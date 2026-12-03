// mxl-replay-worker: RIFE clip renders for replays on another host or GPU (docs/plans/remote-workers.md,
// docs/worker-protocol.md). Configured from the environment (WORKER_*); invalid configuration exits 78, a scratch
// directory or port that cannot be used exits 75, SIGTERM exits 143.

#include "config/config.hpp"
#include "util/logging.hpp"
#include "version.hpp"
#include "worker/worker.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <thread>

namespace
{
std::atomic<int> gSignal{0};

void onSignal(int signal)
{
    gSignal.store(signal);
}
} // namespace

int main(int argc, char** argv)
{
    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0)
        {
            std::cout << "mxl-replay-worker " << REPLAY_VERSION << " (protocol " << replay::worker::kProtocolVersion
                      << ")\nUsage: mxl-replay-worker (configured by WORKER_PORT, WORKER_TOKENS, WORKER_SCRATCH_DIR, …)\n";
            return 0;
        }
    }
    auto const env = [](char const* name) -> char const* { return std::getenv(name); };
    char const* level = std::getenv("LOG_LEVEL");
    char const* format = std::getenv("LOG_FORMAT");
    replay::setLogLevel(replay::parseLogLevel(level != nullptr ? level : "info"));
    replay::setLogFormatJson(format == nullptr || std::string(format) != "text");
    std::signal(SIGPIPE, SIG_IGN);
    std::signal(SIGTERM, onSignal);
    std::signal(SIGINT, onSignal);
    try
    {
        auto config = replay::worker::workerConfigFromEnv(env);
        replay::worker::Worker worker(std::move(config));
        worker.start();
        worker.listen();
        while (gSignal.load() == 0)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        replay::logInfo("worker_stopping", {{"signal", std::to_string(gSignal.load())}});
        worker.stop();
        return 128 + gSignal.load();
    }
    catch (replay::StartupError const& error)
    {
        replay::logError("worker_startup_failed", {{"error", error.what()}, {"exit", std::to_string(error.code())}});
        return error.code();
    }
    catch (std::exception const& error)
    {
        replay::logError("worker_failed", {{"error", error.what()}});
        return 1;
    }
}
