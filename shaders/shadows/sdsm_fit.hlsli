// Same-frame cascade fit on the GPU (docs/research/shadows.md 10.3, src/enh/sdsm_gpu.*, src/enh/sdsm_fit.*): the push block of shaders/shadows/sdsm_fit.comp.hlsl.
// Mirror: enh::SdsmFitPush. The job / result / state records are read and written by raw offsets (the layouts are enh::sdsmfit::Job / Result, abi_blocks.cpp
// RvkSdsmFitJob / RvkSdsmFitOut; the offsets below are the C++ static_asserts' numbers).
#pragma once

#include "rvk_common.hlsli"

struct SdsmFitPush {
    RVK_PASS_PUSH_HEADER
    uint2 job;    // the job (read): the reduction's frame, the current camera, the cascades' slices / light views / sphere boxes
    uint2 bins;   // the reduction's bins (read): 128 x 4 order-preserving words (enh/sdsm: the GPU reduction of this frame, or the CPU path's read-back re-encoded)
    uint2 state;  // the extent state (read-write): 4 cascades x 2 axes x uint4 (cur, peak, calm, 0); unused when the job carries its own state
    uint2 res;    // the result (read-write): header + 4 cascade results
    uint2 table;  // the CPU view table (read; 0 = none): the 8 cascade slots (4..7 meshes, 8..11 trees) are copied with c0..c3 replaced
    uint2 copy;   // the second view table (read-write): 8 blocks of 640 bytes
    uint4 misc;   // x = 1: write the second view table; yz = the REAL view table (read-write pair; used when the job's flags ask for an in-place write, S3)
};
RVK_PUSH(SdsmFitPush, pc);

static const uint SDSM_FIT_BINS = 128;

// Job offsets (bytes)
static const uint J_HEAD = 0;        // uint4: count, flags (bit 0: the extent state is the job's, bit 1: reset the state), calm frames, map size
static const uint J_RED_A = 16;      // float4 x 3: the reduction's light basis rows
static const uint J_RED_T = 64;      // xyz translation, w zMin
static const uint J_RED_POS = 80;    // xyz camera position, w zMax
static const uint J_RED_AXES = 96;   // float4 x 3
static const uint J_RED_TAN = 144;   // x tanX, y tanY
static const uint J_CUR_POS = 160;
static const uint J_CUR_AXES = 176;  // float4 x 3
static const uint J_CUR_TAN = 224;   // x tanX, y tanY, z drift cm, w drift rad
static const uint J_CASCADE = 240;   // + c * 144: slice (n, f, depth bias, valid), view rows x 4 (+16), sphere lo (+80), sphere hi (+96), ext x 2 (+112)
static const uint J_STRIDE = 144;

// Result offsets (bytes)
static const uint O_CASCADE = 16;    // + c * 352: info (fitted, fail, margin, sun), lo, hi, aux (dp, angle, snap x, snap y), view x 4 (+64), proj x 4 (+128), vp x 4 (+192), tex x 4 (+256), ext x 2 (+320)
static const uint O_STRIDE = 352;
