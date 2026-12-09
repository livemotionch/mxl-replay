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
    status.setInputRing(2, 15, 15, true, 4);
    status.setInputRing(2, 15, 15, true, 2);
    status.countInput(2, GpuFlowsStatus::Source::Copy);
    status.countInput(2, GpuFlowsStatus::Source::Host);
    status.countInput(2, GpuFlowsStatus::Source::Gap, 3);
    status.countInput(2, GpuFlowsStatus::Source::Overwritten);
    status.countInput(2, GpuFlowsStatus::Source::Copy);
    status.countWait(2, 1.25);
    auto const out = status.output(1);
    CHECK(out.device == 2);
    CHECK(out.upload == 1);
    CHECK(out.skipped == 1);
    CHECK(out.failed == 1);
    CHECK(out.generation == 3);
    auto const in = status.input(2);
    CHECK(in.copy == 2);
    CHECK(in.host == 1);
    CHECK(in.gaps == 3);
    CHECK(in.overwritten == 1);
    CHECK(in.reencodes == 0);
    CHECK(in.waits == 1);
    CHECK(in.behindMax == 4);
    CHECK(in.generation == 7);
    CHECK(in.state == "on");
    Json parsed;
    REQUIRE(parseJson(status.json(), parsed));
    CHECK(status.json().find(R"("outputs":[{"channel":1,"state":"on","reason":"","flow":"flow-1","generation":3,"device":2,"upload":1,"skipped":1,"failed":1}])") !=
          std::string::npos);
    CHECK(status.json().find(R"("inputs":[{"camera":2,"state":"on","reason":"","flow":"cam-2","generation":7,"slots":15,"wanted_slots":15,"want_host":true,)"
                             R"("imports":1,"copy":2,"host":1,"gaps":3,"overwritten":1,"waits":1,"wait_ms":1.250,"reencodes":0,"behind_max":4}])") !=
          std::string::npos);
    // The state without the counters (instance sync's config.gpu_flows).
    REQUIRE(parseJson(status.stateJson(), parsed));
    CHECK(status.stateJson() == R"({"state":"on","reason":"","device":"a1b2c3d4","outputs":[{"channel":1,"state":"on","reason":"","flow":"flow-1","generation":3}],)"
                                R"("inputs":[{"camera":2,"state":"on","reason":"","flow":"cam-2","generation":7,"slots":15,"wanted_slots":15,"want_host":true}]})");
    // Another flow on the camera: its counters start again.
    status.setInput(2, "waiting", "", "cam-2b", 0, 0);
    CHECK(status.input(2).copy == 0);
    CHECK(status.input(2).gaps == 0);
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
    CHECK(GpuFlowReader::create("/nonexistent", "flow", 15, error) == nullptr);
    CHECK(error == why);
}

TEST_CASE("GPU flows: a recorder asks for 300 ms of grains, at least 8")
{
    CHECK(recorderRingSlots(50, 1) == 15);
    CHECK(recorderRingSlots(60000, 1001) == 18);
    CHECK(recorderRingSlots(25, 1) == 8);
    CHECK(recorderRingSlots(30000, 1001) == 9);
    CHECK(recorderRingSlots(120, 1) == 36);
    CHECK(recorderRingSlots(1000, 1) == 64);
    CHECK(recorderRingSlots(0, 1) == 15);
}

TEST_CASE("GPU flows: host demand goes on with the first fallback and off after a run of copies")
{
    HostDemandHysteresis demand{3};
    CHECK_FALSE(demand.on());
    CHECK_FALSE(demand.served());
    CHECK(demand.fellBack());
    CHECK_FALSE(demand.fellBack());
    CHECK(demand.on());
    CHECK_FALSE(demand.served());
    CHECK_FALSE(demand.served());
    // A fallback in between starts the run again.
    CHECK_FALSE(demand.fellBack());
    CHECK_FALSE(demand.served());
    CHECK_FALSE(demand.served());
    CHECK(demand.served());
    CHECK_FALSE(demand.on());
    CHECK_FALSE(demand.served());
}

TEST_CASE("GPU flows: gaps are logged once per run")
{
    GapRun gaps;
    CHECK_FALSE(gaps.flush().has_value());
    CHECK_FALSE(gaps.add(100, 1, "ring").has_value());
    CHECK_FALSE(gaps.add(101, 2, "ring").has_value());
    // Another reason ends the run.
    auto const ring = gaps.add(103, 1, "invalid");
    REQUIRE(ring);
    CHECK(ring->first == 100);
    CHECK(ring->last == 102);
    CHECK(ring->grains == 3);
    CHECK(ring->reason == "ring");
    // Not contiguous ends it too.
    auto const invalid = gaps.add(110, 1, "invalid");
    REQUIRE(invalid);
    CHECK(invalid->first == 103);
    CHECK(invalid->grains == 1);
    auto const last = gaps.flush();
    REQUIRE(last);
    CHECK(last->first == 110);
    CHECK(last->last == 110);
    CHECK_FALSE(gaps.flush().has_value());
}

TEST_CASE("GPU flows: the recording budget")
{
    CHECK(recordCapacityState(400, 0) == "unknown");
    CHECK(recordCapacityState(400, 1000) == "ok");
    CHECK(recordCapacityState(700, 1000) == "ok");
    CHECK(recordCapacityState(800, 1000) == "tight");
    CHECK(recordCapacityState(1000, 1000) == "tight");
    CHECK(recordCapacityState(1001, 1000) == "over");
    RecordCapacity c;
    c.state = "ok";
    c.msPerGrain = 1.5;
    c.grainsPerSecond = 1234.56;
    c.threads = 8;
    c.cameras = 24.7;
    c.needed = 400;
    c.fps = 50;
    CHECK(recordCapacityJson(c) ==
          R"({"state":"ok","ms_per_grain":1.500,"grains_per_s":1234.6,"threads":8,"cameras":24.7,"needed_grains_per_s":400.0,"fps":50.000})");
    Json parsed;
    CHECK(parseJson(recordCapacityJson(c), parsed));
}
