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

namespace
{
// A helper that logs every command it reads to `log`; a manifest with PAUSE stops after its first picture until
// "resume" comes.
std::string loggingHelper(std::filesystem::path const& dir, std::filesystem::path const& log)
{
    auto const path = dir / "logging-rife.sh";
    std::ofstream out(path);
    out << "#!/bin/sh\n"
           "log='" << log.string() << "'\n"
           "echo ready fake\n"
           "while read cmd arg; do\n"
           "  echo \"$cmd${arg:+ $arg}\" >> \"$log\"\n"
           "  [ \"$cmd\" = render ] || continue\n"
           "  n=$(wc -l < \"$arg\")\n"
           "  i=0\n"
           "  if grep -q PAUSE \"$arg\"; then\n"
           "    i=1; echo \"progress 1 $n\"\n"
           "    while read c r; do echo \"$c${r:+ $r}\" >> \"$log\"; [ \"$c\" = resume ] && break; done\n"
           "  fi\n"
           "  while [ $i -lt $n ]; do i=$((i+1)); echo \"progress $i $n\"; done\n"
           "  echo \"done $n 0.1\"\n"
           "done\n";
    out.close();
    std::filesystem::permissions(path, std::filesystem::perms::owner_all);
    return path.string();
}

std::vector<std::string> readLines(std::filesystem::path const& path)
{
    std::vector<std::string> out;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line))
    {
        out.push_back(line);
    }
    return out;
}
} // namespace

TEST_CASE("RIFE worker: a render whose cancel flag is set before it is sent does not reach the helper")
{
    TempDir dir;
    auto const log = dir.path / "log";
    RifeWorker worker({loggingHelper(dir.path, log)});
    std::atomic<bool> cancelled{true};
    RifeWorker::Control control;
    control.cancelled = &cancelled;
    CHECK(worker.render(manifest(dir.path, "a.txt", {"a b 0.5 o0"}), nullptr, control).outcome == RifeWorker::Outcome::Cancelled);
    // A cancel or a pause with no render running sends nothing either.
    worker.cancel();
    worker.pause(true);
    CHECK_FALSE(worker.paused());
    cancelled = false;
    CHECK(worker.render(manifest(dir.path, "b.txt", {"a b 0.5 o0"}), nullptr, control).outcome == RifeWorker::Outcome::Done);
    auto const lines = readLines(log);
    REQUIRE(lines.size() == 1);
    CHECK(lines[0] == "render " + (dir.path / "b.txt").string());
}

TEST_CASE("RIFE worker: pause and resume hold a running render; the quality goes before its render")
{
    TempDir dir;
    auto const log = dir.path / "log";
    RifeWorker worker({loggingHelper(dir.path, log)});
    RifeWorker::Control control;
    control.quality = 80;
    control.tickMs = 5;
    int ticks = 0;
    int heldTicks = 0;
    control.tick = [&] {
        ++ticks;
        if (worker.paused() && ++heldTicks == 3)
        {
            worker.pause(false);
        }
    };
    std::vector<int> seen;
    auto const result = worker.render(manifest(dir.path, "p.txt", {"PAUSE", "x", "y"}), [&](int done) {
        seen.push_back(done);
        if (done == 1)
        {
            worker.pause(true);
            worker.pause(true); // once only
        }
    }, control);
    CHECK(result.outcome == RifeWorker::Outcome::Done);
    CHECK(seen == std::vector<int>{1, 2, 3});
    CHECK(heldTicks >= 3);
    CHECK(ticks >= heldTicks);
    CHECK_FALSE(worker.paused());
    auto const lines = readLines(log);
    REQUIRE(lines.size() == 4);
    CHECK(lines[0] == "quality 80");
    CHECK(lines[1] == "render " + (dir.path / "p.txt").string());
    CHECK(lines[2] == "pause");
    CHECK(lines[3] == "resume");
}

TEST_CASE("RIFE worker: a render that ends held releases the hold, so the next one starts unheld")
{
    TempDir dir;
    auto const log = dir.path / "log";
    RifeWorker worker({loggingHelper(dir.path, log)});
    auto const result = worker.render(manifest(dir.path, "a.txt", {"a", "b"}), [&](int done) {
        if (done == 2)
        {
            worker.pause(true);
        }
    });
    CHECK(result.outcome == RifeWorker::Outcome::Done);
    CHECK_FALSE(worker.paused());
    CHECK(worker.render(manifest(dir.path, "b.txt", {"a"}), nullptr).outcome == RifeWorker::Outcome::Done);
    auto const lines = readLines(log);
    REQUIRE(lines.size() == 4);
    CHECK(lines[1] == "pause");
    CHECK(lines[2] == "resume");
    CHECK(lines[3] == "render " + (dir.path / "b.txt").string());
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
