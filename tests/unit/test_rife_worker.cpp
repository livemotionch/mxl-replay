#include <doctest/doctest.h>

#include "app/rife_worker.hpp"

#include <unistd.h>

#include <fcntl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

using namespace replay;

namespace
{
// A stand-in for mxl-replay-rife --serve that speaks its protocol: a manifest's lines are its pictures; one with FAIL
// fails, one with DIE ends the helper, one with WAIT waits for "cancel" after the first picture.
std::string fakeHelper(std::filesystem::path const& dir)
{
    auto const path = dir / "fake-rife.sh";
    std::ofstream out(path);
    out << "#!/bin/sh\nls /proc/$$/fd > " << (dir / "fds.txt").string() << "\n";
    out << R"(echo "ready fake"
while read cmd arg; do
  case "$cmd" in
    render)
      n=$(wc -l < "$arg")
      if grep -q DIE "$arg"; then echo "progress 1 $n"; exit 3; fi
      if grep -q WAIT "$arg"; then
        echo "progress 1 $n"
        read next rest
        if [ "$next" = cancel ]; then echo cancelled; else echo "failed expected cancel"; fi
        continue
      fi
      i=0
      while [ $i -lt $n ]; do i=$((i+1)); echo "progress $i $n"; done
      if grep -q FAIL "$arg"; then echo "failed broken picture"; else echo "done $n 0.1"; fi
      ;;
    cancel) ;;
    quit) exit 0 ;;
  esac
done
)";
    out.close();
    std::filesystem::permissions(path, std::filesystem::perms::owner_all);
    return path.string();
}

std::string manifest(std::filesystem::path const& dir, std::string const& name, std::vector<std::string> const& lines)
{
    auto const path = dir / name;
    std::ofstream out(path);
    for (auto const& line : lines)
    {
        out << line << "\n";
    }
    return path.string();
}

struct TempDir
{
    std::filesystem::path path;
    TempDir()
        : path(std::filesystem::temp_directory_path() / ("rife-worker-" + std::to_string(::getpid()) + "-" +
                                                         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())))
    {
        std::filesystem::create_directories(path);
    }
    ~TempDir()
    {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};
} // namespace

TEST_CASE("RIFE worker: renders through one kept helper and reports progress in order")
{
    TempDir dir;
    RifeWorker worker({fakeHelper(dir.path)});
    REQUIRE(worker.start());
    std::vector<int> seen;
    auto const result = worker.render(manifest(dir.path, "a.txt", {"a b 0.5 o0", "b c 0.5 o1", "c d 0.5 o2"}), [&](int done) { seen.push_back(done); });
    CHECK(result.outcome == RifeWorker::Outcome::Done);
    CHECK(seen == std::vector<int>{1, 2, 3});
    CHECK(worker.provider() == "fake");
    auto const second = worker.render(manifest(dir.path, "b.txt", {"a b 0.5 o0"}), nullptr);
    CHECK(second.outcome == RifeWorker::Outcome::Done);
    CHECK(worker.running());
    worker.stop();
    CHECK_FALSE(worker.running());
}

TEST_CASE("RIFE worker: a failed render keeps the helper; a helper that ends is started again")
{
    TempDir dir;
    RifeWorker worker({fakeHelper(dir.path)});
    auto const failed = worker.render(manifest(dir.path, "f.txt", {"FAIL"}), nullptr);
    CHECK(failed.outcome == RifeWorker::Outcome::Failed);
    CHECK(failed.error == "broken picture");
    CHECK(worker.running());

    auto const died = worker.render(manifest(dir.path, "d.txt", {"DIE", "x"}), nullptr);
    CHECK(died.outcome == RifeWorker::Outcome::Failed);
    CHECK_FALSE(worker.running());

    auto const again = worker.render(manifest(dir.path, "g.txt", {"a b 0.5 o0"}), nullptr);
    CHECK(again.outcome == RifeWorker::Outcome::Done);
}

TEST_CASE("RIFE worker: cancel stops the running render, the helper stays")
{
    TempDir dir;
    RifeWorker worker({fakeHelper(dir.path)});
    std::atomic<bool> started{false};
    std::thread canceller([&] {
        while (!started.load())
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        worker.cancel();
    });
    auto const result = worker.render(manifest(dir.path, "w.txt", {"WAIT", "x"}), [&](int) { started = true; });
    canceller.join();
    CHECK(result.outcome == RifeWorker::Outcome::Cancelled);
    CHECK(worker.running());
    CHECK(worker.render(manifest(dir.path, "n.txt", {"a b 0.5 o0"}), nullptr).outcome == RifeWorker::Outcome::Done);
}

TEST_CASE("RIFE worker: stop ends a helper that is waiting, and a render then fails instead of hanging")
{
    TempDir dir;
    RifeWorker worker({fakeHelper(dir.path)});
    std::atomic<bool> started{false};
    std::thread stopper([&] {
        while (!started.load())
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        worker.stop(500);
    });
    auto const result = worker.render(manifest(dir.path, "w.txt", {"WAIT", "x"}), [&](int) { started = true; });
    stopper.join();
    CHECK(result.outcome == RifeWorker::Outcome::Failed);
    CHECK_FALSE(worker.running());
}

TEST_CASE("RIFE worker: the helper does not inherit the replay's descriptors")
{
    TempDir dir;
    int const held = ::open((dir.path / "held").c_str(), O_CREAT | O_WRONLY, 0600); // not close-on-exec
    REQUIRE(held > 2);
    RifeWorker worker({fakeHelper(dir.path)});
    REQUIRE(worker.render(manifest(dir.path, "a.txt", {"a b 0.5 o0"}), nullptr).outcome == RifeWorker::Outcome::Done);
    std::ifstream in(dir.path / "fds.txt");
    std::vector<int> fds;
    for (int fd = 0; in >> fd;)
    {
        fds.push_back(fd);
    }
    // 0-2, and the shell's own (it keeps its script open); not the replay's.
    CHECK(fds.size() >= 3);
    CHECK(std::find(fds.begin(), fds.end(), held) == fds.end());
    ::close(held);
}
