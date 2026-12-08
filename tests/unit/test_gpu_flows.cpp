// GPU flows (REPLAY_GPU_FLOWS, IMPLEMENTATION_PLAN.md 81): what runs without a GPU and the status JSON.
#include "mxl/gpu_flows.hpp"
#include "util/json.hpp"

#include <doctest/doctest.h>

using namespace replay;

TEST_CASE("GPU flows: the status lists outputs and inputs with their counters")
{
    GpuFlowsStatus status;
    Json empty;
    REQUIRE(parseJson(status.json(), empty));
    CHECK(status.json() == R"({"state":"off","reason":"","device":"","outputs":[],"inputs":[]})");
    status.setProcess("on", "", "a1b2c3d4");
    CHECK(status.setOutput(1, "on", "", "flow-1", 3) == "off");
    status.countOutput(1, GpuFlowWriter::Wrote::Device);
    status.countOutput(1, GpuFlowWriter::Wrote::Device);
    status.countOutput(1, GpuFlowWriter::Wrote::Upload);
    status.countOutput(1, GpuFlowWriter::Wrote::Skipped);
    status.countOutput(1, GpuFlowWriter::Wrote::Failed);
    CHECK(status.setInput(2, "waiting", "", "cam-2", 0, 0) == "off");
    CHECK(status.setInput(2, "on", "", "cam-2", 7, 1) == "waiting");
    status.countInput(2, GpuFlowsStatus::Source::Gpu);
    status.countInput(2, GpuFlowsStatus::Source::Host);
    status.countInput(2, GpuFlowsStatus::Source::Fallback);
    status.countInput(2, GpuFlowsStatus::Source::Gpu);
    auto const out = status.output(1);
    CHECK(out.device == 2);
    CHECK(out.upload == 1);
    CHECK(out.skipped == 1);
    CHECK(out.failed == 1);
    CHECK(out.generation == 3);
    auto const in = status.input(2);
    CHECK(in.gpu == 2);
    CHECK(in.host == 1);
    CHECK(in.fallback == 1);
    CHECK(in.generation == 7);
    CHECK(in.state == "on");
    Json parsed;
    REQUIRE(parseJson(status.json(), parsed));
    CHECK(status.json().find(R"("outputs":[{"channel":1,"state":"on","reason":"","flow":"flow-1","generation":3,"device":2,"upload":1,"skipped":1,"failed":1}])") !=
          std::string::npos);
    CHECK(status.json().find(R"("inputs":[{"camera":2,"state":"on","reason":"","flow":"cam-2","generation":7,"imports":1,"gpu":2,"host":1,"fallback":1}])") !=
          std::string::npos);
    status.reset();
    CHECK(status.json() == R"({"state":"off","reason":"","device":"","outputs":[],"inputs":[]})");
}

TEST_CASE("GPU flows: without a GPU or libmxl-gpu nothing is created")
{
    std::string why;
    if (gpuFlowsAvailable(&why))
    {
        // A host with a GPU and the library (the image on a GPU node): covered by tests/integration/gpu_flows.sh.
        CHECK(why.empty());
        return;
    }
    CHECK((why == "no_gpu" || why == "no_libmxl_gpu" || why == "no_uuid" || why == "no_ordinal"));
    CHECK(gpuFlowsDevice().empty());
    std::string error;
    CHECK(GpuFlowWriter::create("/nonexistent", "flow", 5529600, error) == nullptr);
    CHECK(error == why);
    CHECK(GpuFlowReader::create("/nonexistent", "flow", error) == nullptr);
    CHECK(error == why);
}
