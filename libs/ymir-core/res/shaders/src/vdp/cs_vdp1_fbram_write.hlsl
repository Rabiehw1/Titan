#include "vdp1_defs.hlsli"
#include "vdp1_common_params.hlsli"
#include "vdp1_write_params.hlsli"

#include "util/bit_ops.hlsli"

struct FBRAMWriteParams {
    uint writeCount;
};

cbuffer CommonRenderParamsBuffer : register(b0) {
    CommonRenderParams g_commonParams;
    FBRAMWriteParams g_writeParams;
}

// Internal resolution scale of the framebuffer being drawn (1 = native)
static const uint kFBScale = max(BitExtract(g_commonParams.enhancements, 4, 4), 1u);

StructuredBuffer<FBRAMWrite> g_fbramWrites : register(t1);

RWByteAddressBuffer g_fbramOut : register(u1);

// ---------------------------------------------------------------------------------------------------------------------
// Parameters

static const bool doubleDensity = BitTest(g_commonParams.displayParams, 3);
static const uint drawFB = BitExtract(g_commonParams.displayParams, 7, 1);
static const uint drawFBOffset = drawFB * kVDP1FBSize;

static const bool deinterlace = BitTest(g_commonParams.enhancements, 0);
static const bool transparentMeshes = BitTest(g_commonParams.enhancements, 1);

// ---------------------------------------------------------------------------------------------------------------------
// Entrypoint

[numthreads(64, 1, 1)]
void CSMain(uint3 id : SV_DispatchThreadID) {
    const uint index = id.x;
    if (index >= g_writeParams.writeCount) {
        return;
    }

    const FBRAMWrite write = g_fbramWrites[index];

    if (kFBScale > 1) {
        // Hi-res framebuffer: the write covers two native 16-bit pixels; apply it to both S×S blocks.
        // (Hi-res drawing is only used with 16-bit pixels and without double-density interlace.)
        const uint nativeW = 512u << BitExtract(g_commonParams.displayParams, 0, 1);
        const uint px = write.address >> 1u;
        const uint2 native = uint2(px % nativeW, px / nativeW);
        const uint hiW = nativeW * kFBScale;
        for (uint j = 0; j < kFBScale; ++j) {
            const uint rowBase = (native.y * kFBScale + j) * hiW + native.x * kFBScale;
            for (uint i = 0; i < kFBScale; ++i) {
                // Word i covers hi-res pixels 2i and 2i+1 of the two blocks laid side by side
                const uint hiPx = rowBase + i * 2u;
                const uint addr = drawFBOffset + hiPx * 2u;
                // Pixel 2i belongs to the first native pixel if 2i < S; pixel 2i+1 if 2i+1 < S
                const uint and0 = (i * 2u < kFBScale) ? (write.andMask & 0xFFFFu) : (write.andMask >> 16u);
                const uint or0 = (i * 2u < kFBScale) ? (write.orMask & 0xFFFFu) : (write.orMask >> 16u);
                const uint and1 = (i * 2u + 1u < kFBScale) ? (write.andMask & 0xFFFFu) : (write.andMask >> 16u);
                const uint or1 = (i * 2u + 1u < kFBScale) ? (write.orMask & 0xFFFFu) : (write.orMask >> 16u);
                uint hiValue = g_fbramOut.Load(addr);
                hiValue &= and0 | (and1 << 16u);
                hiValue |= or0 | (or1 << 16u);
                g_fbramOut.Store(addr, hiValue);
                if (transparentMeshes) {
                    uint meshValue = g_fbramOut.Load(addr + kVDP1FBRAMSize * 2);
                    meshValue &= and0 | (and1 << 16u);
                    g_fbramOut.Store(addr + kVDP1FBRAMSize * 2, meshValue);
                }
            }
        }
        return;
    }

    // The address is relative to the start of the current CPU-visible framebuffer
    const uint address = write.address + drawFBOffset;
    uint value = g_fbramOut.Load(address);
    value &= write.andMask;
    value |= write.orMask;

    // Write updated value to FBRAM.
    // Clear corresponding pixels in the mesh buffers.
    // Replicate to the deinterlace buffers.
    g_fbramOut.Store(address, value);
    if (transparentMeshes) {
        uint meshValue = g_fbramOut.Load(address + kVDP1FBRAMSize * 2);
        meshValue &= write.andMask;
        g_fbramOut.Store(address + kVDP1FBRAMSize * 2, meshValue);
    }
    if (deinterlace && doubleDensity) {
        g_fbramOut.Store(address + kVDP1FBRAMSize, value);
        if (transparentMeshes) {
            uint meshValue = g_fbramOut.Load(address + kVDP1FBRAMSize * 3);
            meshValue &= write.andMask;
            g_fbramOut.Store(address + kVDP1FBRAMSize * 3, meshValue);
        }
    }
}
