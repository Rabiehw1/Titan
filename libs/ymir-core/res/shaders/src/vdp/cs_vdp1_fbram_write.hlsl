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
        // Hi-res framebuffer: the write covers two 16-bit or four 8-bit native pixels; apply each one's bytes to its
        // S×S block. Works byte by byte through 32-bit read-modify-writes; a thread owns whole hi-res words because
        // the blocks of the pixels in one write are contiguous and start word-aligned.
        // (Hi-res drawing is not used with double-density interlace.)
        const bool pixel8 = BitTest(g_commonParams.displayParams, 2);
        const uint bytesPerPixel = pixel8 ? 1u : 2u;
        const uint nativeW = 512u << BitExtract(g_commonParams.displayParams, 0, 1);
        const uint rowBytes = nativeW * bytesPerPixel;
        const uint nativeX = (write.address % rowBytes) / bytesPerPixel;
        const uint nativeY = write.address / rowBytes;
        const uint pixelsPerWrite = 4u / bytesPerPixel;
        const uint hiRowBytes = rowBytes * kFBScale;
        const uint spanBytes = 4u * kFBScale; // hi-res bytes covered in each row
        for (uint j = 0; j < kFBScale; ++j) {
            const uint rowBase = drawFBOffset + (nativeY * kFBScale + j) * hiRowBytes + nativeX * kFBScale * bytesPerPixel;
            for (uint w = 0; w < kFBScale; ++w) {
                const uint addr = rowBase + w * 4u;
                uint andMask = 0;
                uint orMask = 0;
                for (uint k = 0; k < 4; ++k) {
                    // Hi-res byte (w*4 + k) of the row belongs to native pixel p, byte b of that pixel
                    const uint hiByte = w * 4u + k;
                    const uint p = (hiByte / bytesPerPixel) / kFBScale;
                    const uint b = hiByte % bytesPerPixel;
                    const uint srcShift = (p * bytesPerPixel + b) * 8u;
                    andMask |= ((write.andMask >> srcShift) & 0xFFu) << (k * 8u);
                    orMask |= ((write.orMask >> srcShift) & 0xFFu) << (k * 8u);
                }
                uint hiValue = g_fbramOut.Load(addr);
                hiValue &= andMask;
                hiValue |= orMask;
                g_fbramOut.Store(addr, hiValue);
                if (transparentMeshes) {
                    uint meshValue = g_fbramOut.Load(addr + kVDP1FBRAMSize * 2);
                    meshValue &= andMask;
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
