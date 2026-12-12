// mxl-replay: v210 to and from the codec's 16-bit planes (vmxcodec_v210.cpp).
#pragma once

#include "vmxcodec.h"

#include <cstdint>

// The rows of one slice: v210 (srcStride bytes a row) into the 16-bit Y, Cb and Cr planes.
void VMX_V210ToPlanar(BYTE* src, int srcStride, BYTE* ydst, int ystride, BYTE* udst, int ustride, BYTE* vdst, int vstride, VMX_SIZE size);

// The rows of one slice: the 16-bit planes into v210 (dstStride bytes a row).
void VMX_PlanarToV210(BYTE* ysrc, int ystride, BYTE* usrc, int ustride, BYTE* vsrc, int vstride, BYTE* dst, int dstStride, VMX_SIZE size);

// The fewest bytes a v210 row takes: 6 pixels in 16 bytes (a row is often padded further, to 128 bytes).
int VMX_V210RowBytes(int width);

// One slice's Y, Cb and Cr planes (VMX_SLICE_HEIGHT rows each), this thread's, in place of the instance's
// whole-picture planes: a slice is converted and coded in them while they are in the cache, and nothing
// goes back to memory. One set for encoding, one for decoding. The encoder's starts as VMX_Create
// leaves its planes (Y 0, Cb and Cr 0x8080) so the samples a conversion never writes (past the
// width, below the picture) are coded as they would be from the instance's planes.
struct VMX_V210Slice
{
	BYTE* y;
	BYTE* u;
	BYTE* v;
	int yStrideBytes;
	int cStrideBytes;
};
VMX_V210Slice* VMX_V210SliceBuffers(int encode, int yStrideBytes, int cStrideBytes);

// The encoder's rows [fromRow, VMX_SLICE_HEIGHT) back to VMX_Create's values (a last slice shorter than the
// others: the rows below the picture).
void VMX_V210ResetRows(VMX_V210Slice* slice, int fromRow);
