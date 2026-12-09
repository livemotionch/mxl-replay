// outlat: per grain of an MXL flow, when it became readable on the host relative to its index's TAI time t(i).
//   outlat DOMAIN_DIR SECS FLOW_ID     (rate 50/1)   prints "index lat_us" per grain, "index -1" when it never came
// A core reader blocking in mxlFlowReaderGetGrain for each index in turn (futex wake-up). For the replay's outputs
// (their host grains are always written).
#include <mxl/flow.h>
#include <mxl/mxl.h>
#include <mxl/time.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char** argv)
{
    if (argc < 4)
    {
        fprintf(stderr, "outlat DOMAIN SECS FLOW\n");
        return 64;
    }
    mxlInstance inst = mxlCreateInstance(argv[1], "");
    mxlFlowReader r = NULL;
    if (!inst || mxlCreateFlowReader(inst, argv[3], "", &r) != MXL_STATUS_OK)
    {
        fprintf(stderr, "no reader\n");
        return 70;
    }
    mxlRational rate = {50, 1};
    double secs = atof(argv[2]);
    uint64_t i = mxlGetCurrentIndex(&rate) + 1;
    uint64_t end = mxlGetTime() + (uint64_t)(secs * 1e9);
    while (mxlGetTime() < end)
    {
        mxlGrainInfo gi;
        uint8_t* p = NULL;
        uint64_t t = mxlIndexToTimestamp(&rate, i);
        mxlStatus s = mxlFlowReaderGetGrain(r, i, 500000000ull, &gi, &p);
        uint64_t now = mxlGetTime();
        if (s == MXL_STATUS_OK)
        {
            printf("%llu %lld\n", (unsigned long long)i, (long long)(now - t) / 1000);
        }
        else
        {
            printf("%llu -1\n", (unsigned long long)i);
        }
        ++i;
        uint64_t cur = mxlGetCurrentIndex(&rate);
        if (cur > i + 10)
        {
            i = cur;
        }
    }
    fflush(stdout);
    mxlReleaseFlowReader(inst, r);
    mxlDestroyInstance(inst);
    return 0;
}
