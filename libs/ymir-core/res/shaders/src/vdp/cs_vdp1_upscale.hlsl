#include "vdp1_defs.hlsli"
#include "vdp1_common_params.hlsli"

#include "util/bit_ops.hlsli"

// Rebuilds the hi-res VDP1 framebuffer from native FBRAM by pixel replication.
// Used when hi-res drawing starts (scale change, mode change, save state load).
// Covers both framebuffers and, with transparent meshes, both mesh framebuffers; 8-bit and 16-bit pixels.
//
// id.x: hi-res 32-bit word in a row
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
static const bool kPixel8 = BitTest(g_commonParams.displayParams, 2);
static const uint kBytesPerPixel = kPixel8 ? 1u : 2u;
static const uint kNativeW = 512u << BitExtract(g_commonParams.displayParams, 0, 1);
static const uint kNativeRowBytes = kNativeW * kBytesPerPixel;
static const uint kNativeH = kNativeFBSize / kNativeRowBytes;

[numthreads(32, 8, 1)]
void CSMain(uint3 id : SV_DispatchThreadID) {
    // id.x: hi-res 32-bit word in a row
    const uint hiRowBytes = kNativeRowBytes * kFBScale;
    const uint hiH = kNativeH * kFBScale;
    if (id.x * 4u >= hiRowBytes || id.y >= hiH) {
        return;
    }

    const uint region = id.z;
    const uint fbIndex = region & 1u;
    const bool mesh = region >= 2u;
    // Native layout: [FB0][FB1][deinterlace FB0][deinterlace FB1][mesh FB0][mesh FB1]...
    const uint nativeBase = (mesh ? kNativeFBSize * 4u : 0u) + fbIndex * kNativeFBSize;
    const uint hiBase = (mesh ? kVDP1FBRAMSize * 2u : 0u) + fbIndex * kVDP1FBSize;
    const uint nativeRow = (id.y / kFBScale) * kNativeRowBytes;

    uint value = 0;
    for (uint k = 0; k < 4; ++k) {
        const uint hiByte = id.x * 4u + k;
        const uint nativePixel = (hiByte / kBytesPerPixel) / kFBScale;
        const uint nativeByte = nativeRow + nativePixel * kBytesPerPixel + hiByte % kBytesPerPixel;
        const uint word = g_nativeFbram.Load(nativeBase + (nativeByte & ~3u));
        value |= ((word >> ((nativeByte & 3u) * 8u)) & 0xFFu) << (k * 8u);
    }
    g_hiFbramOut.Store(hiBase + id.y * hiRowBytes + id.x * 4u, value);
}
