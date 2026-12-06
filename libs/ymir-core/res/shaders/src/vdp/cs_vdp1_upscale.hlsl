#include "vdp1_defs.hlsli"
#include "vdp1_common_params.hlsli"

#include "util/bit_ops.hlsli"

// Rebuilds the hi-res VDP1 framebuffer from native FBRAM by pixel replication.
// Used when hi-res drawing starts (scale change, mode change, save state load).
// Covers both framebuffers and, with transparent meshes, both mesh framebuffers. 16-bit pixels only.
//
// id.x: hi-res 32-bit word in a row (two hi-res pixels)
// id.y: hi-res row
// id.z: region (0 = FB0, 1 = FB1, 2 = mesh FB0, 3 = mesh FB1)

cbuffer CommonRenderParamsBuffer : register(b0) {
    CommonRenderParams g_commonParams;
}

// Internal resolution scale of the hi-res framebuffer
static const uint kFBScale = max(BitExtract(g_commonParams.enhancements, 4, 4), 1u);

ByteAddressBuffer g_nativeFbram : register(t1);
RWByteAddressBuffer g_hiFbramOut : register(u1);

static const uint kNativeFBSize = 256u * 1024u;
static const uint kNativeW = 512u;
static const uint kNativeH = 256u;

[numthreads(32, 8, 1)]
void CSMain(uint3 id : SV_DispatchThreadID) {
    const uint hiW = kNativeW * kFBScale;
    const uint hiH = kNativeH * kFBScale;
    if (id.x * 2u >= hiW || id.y >= hiH) {
        return;
    }

    const uint region = id.z;
    const uint fbIndex = region & 1u;
    const bool mesh = region >= 2u;
    // Native layout: [FB0][FB1][deinterlace FB0][deinterlace FB1][mesh FB0][mesh FB1]...
    const uint nativeBase = (mesh ? kNativeFBSize * 4u : 0u) + fbIndex * kNativeFBSize;
    const uint hiBase = (mesh ? kVDP1FBRAMSize * 2u : 0u) + fbIndex * kVDP1FBSize;

    uint words[2];
    for (uint i = 0; i < 2; ++i) {
        const uint hiX = id.x * 2u + i;
        const uint nativeX = hiX / kFBScale;
        const uint nativeY = id.y / kFBScale;
        const uint nativePx = nativeY * kNativeW + nativeX;
        const uint word = g_nativeFbram.Load(nativeBase + (nativePx & ~1u) * 2u);
        words[i] = (nativePx & 1u) ? (word >> 16u) : (word & 0xFFFFu);
    }

    const uint hiPx = id.y * hiW + id.x * 2u;
    g_hiFbramOut.Store(hiBase + hiPx * 2u, words[0] | (words[1] << 16u));
}
