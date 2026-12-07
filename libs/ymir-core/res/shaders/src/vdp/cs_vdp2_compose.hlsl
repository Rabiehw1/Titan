#include "vdp2_common_params.hlsli"
#include "vdp2_compose_params.hlsli"

#include "vdp2_defs.hlsli"

#include "util/bit_ops.hlsli"
#include "util/data_ops.hlsli"

#ifdef __spirv__
    #define VK_IMAGE_FORMAT(f) [[vk::image_format(f)]]
#else
    #define VK_IMAGE_FORMAT(f)
#endif

cbuffer CommonRenderParams : register(b0) {
    CommonRenderParams g_commonParams;
}

StructuredBuffer<ComposeParams> g_composeParams : register(t1);
Texture2DArray<uint4> g_layerIn : register(t2);
VK_IMAGE_FORMAT("rgba8ui") Buffer<uint4> g_lnclBackIn : register(t3);
Texture2DArray<uint4> g_rbgLineColorIn : register(t4);
Texture2DArray<uint> g_spriteAttrsIn : register(t5);
Texture2D<uint> g_colorCalcWindowIn : register(t6);
// Hi-res sprite layer and attributes (slices 0 = sprite, 1 = mesh); used when kScale > 1
Texture2DArray<uint4> g_hiSpriteIn : register(t7);
Texture2DArray<uint> g_hiSpriteAttrsIn : register(t8);
// Hi-res rotation layers (slices 0 = RBG0, 1 = RBG1); used when kScale > 1
Texture2DArray<uint4> g_hiRBGIn : register(t9);

VK_IMAGE_FORMAT("rgba8") RWTexture2D<float4> g_compositeOut : register(u1);

// ---------------------------------------------------------------------------------------------------------------------
// Definitions

static const uint kBGLayerNBG0 = 0;
static const uint kBGLayerNBG1 = 1;
static const uint kBGLayerNBG2 = 2;
static const uint kBGLayerNBG3 = 3;
static const uint kBGLayerRBG0 = 4;
static const uint kBGLayerRBG1 = 5;
static const uint kBGLayerSprite = 6;
static const uint kBGLayerMesh = 7;
static const uint kBGLayerInvalid = 8;

static const uint kLayerSprite = 0;
static const uint kLayerRBG0 = 1;
static const uint kLayerNBG0_RBG1 = 2;
static const uint kLayerNBG1_EXBG = 3;
static const uint kLayerNBG2 = 4;
static const uint kLayerNBG3 = 5;
static const uint kLayerBack = 6;
static const uint kLayerLine = 7; // not used in the stack, but referenced by parameters
static const uint kLayerMesh = 8; // not used in the stack, but referenced by parameters

static const uint kSpriteCCCondPriorityLE = 0;
static const uint kSpriteCCCondPriorityEQ = 1;
static const uint kSpriteCCCondPriorityGE = 2;
static const uint kSpriteCCCondColorMSB = 3;

// ---------------------------------------------------------------------------------------------------------------------
// Parameters

// Internal resolution scale (> 1: output is hi-res; sprite layers come from the hi-res textures)
static const uint kScale = max(BitExtract(g_commonParams.enhancements, 4, 4), 1u);
// Hi-res pixel being composed (when kScale > 1)
static uint2 g_hiPos;

static const uint interlaceMode = BitExtract(g_commonParams.displayParams, 2, 2);
static const uint oddField = BitExtract(g_commonParams.displayParams, 4, 1);
static const bool exclusiveMonitor = BitTest(g_commonParams.displayParams, 5);
static const uint cramMode = BitExtract(g_commonParams.displayParams, 6, 2);
static const bool hiResH = BitExtract(g_commonParams.displayParams, 10, 3) & 2;
static const bool normalTVMode = BitExtract(g_commonParams.displayParams, 10, 3) < 2;
static const bool firstInterlacedFrame = BitTest(g_commonParams.displayParams, 17);

static const bool colorGradEnable = BitTest(g_commonParams.layerParams, 28);

static const bool deinterlace = BitTest(g_commonParams.enhancements, 0);
static const bool transparentMeshes = BitTest(g_commonParams.enhancements, 1);
static const bool smoothBackgrounds = BitTest(g_commonParams.enhancements, 2);

// ---------------------------------------------------------------------------------------------------------------------
// Utilities

bool IsInterlaced() {
    return interlaceMode >= kInterlaceModeSingleDensity && !exclusiveMonitor;
}

uint GetLoResInputX(uint x) {
    if (hiResH) {
        return x >> 1u;
    } else {
        return x;
    }
}

uint GetLoResInputY(uint y) {
    if (((deinterlace && interlaceMode == kInterlaceModeSingleDensity) || interlaceMode == kInterlaceModeDoubleDensity) && !exclusiveMonitor) {
        return y >> 1u;
    } else {
        return y;
    }
}

uint GetOutputY(uint y) {
    if (!deinterlace && IsInterlaced()) {
        return (y << 1u) | oddField;
    } else {
        return y;
    }
}

bool IsBGLayerEnabled(uint bgLayer) {
    return BitTest(g_commonParams.layerParams, bgLayer + 6);
}

bool IsLayerEnabled(uint layer) {
    return BitTest(g_commonParams.layerParams, layer);
}

// Edge-directed pixel-art smoothing of a native layer at the current hi-res pixel. Generalizes EPX/Scale2x to any
// scale: where two orthogonal neighbors match each other and differ from the other two, the corner triangle of this
// pixel nearest to them takes their texel (color and attributes). At 2x this is exactly EPX.
uint4 SmoothLayerIn(uint2 pos, uint layer) {
    const uint4 E = g_layerIn[uint3(pos, layer)];
    const uint4 B = g_layerIn[uint3(pos.x, pos.y > 0 ? pos.y - 1 : pos.y, layer)];
    const uint4 D = g_layerIn[uint3(pos.x > 0 ? pos.x - 1 : pos.x, pos.y, layer)];
    const uint4 F = g_layerIn[uint3(pos.x + 1, pos.y, layer)];
    const uint4 H = g_layerIn[uint3(pos.x, pos.y + 1, layer)];
    const bool BD = all(B == D);
    const bool BF = all(B == F);
    const bool DH = all(D == H);
    const bool FH = all(F == H);
    // Sub-pixel center within the native pixel, in units of 1/(2*kScale)
    const uint2 sub = (g_hiPos % kScale) * 2u + 1u;
    const uint2 inv = kScale * 2u - sub;
    // Corner triangle test: distance from the corner (x + y) at most half a pixel, i.e. <= kScale in these units
    if (sub.x + sub.y <= kScale && BD && !BF && !DH) {
        return B;
    }
    if (inv.x + sub.y <= kScale && BF && !BD && !FH) {
        return F;
    }
    if (sub.x + inv.y <= kScale && DH && !BD && !FH) {
        return D;
    }
    if (inv.x + inv.y <= kScale && FH && !BF && !DH) {
        return H;
    }
    return E;
}

// Reads a layer at the native pixel `pos`, or the hi-res sprite layers at the current hi-res pixel
uint4 LayerIn(uint2 pos, uint layer) {
    if (kScale > 1 && smoothBackgrounds && layer <= kBGLayerNBG3) {
        return SmoothLayerIn(pos, layer);
    }
    if (kScale > 1 && layer >= kBGLayerSprite) {
        return g_hiSpriteIn[uint3(g_hiPos, layer - kBGLayerSprite)];
    }
    if (kScale > 1 && layer <= kBGLayerRBG1) {
        return g_hiRBGIn[uint3(g_hiPos, layer)]; // hi-res NBG0-3 and RBG0/1, same slices as g_layerIn
    }
    return g_layerIn[uint3(pos, layer)];
}

// Reads sprite attributes at the native pixel `pos`, or at the current hi-res pixel
uint SpriteAttrsIn(uint2 pos, uint index) {
    if (kScale > 1) {
        return g_hiSpriteAttrsIn[uint3(g_hiPos, index)];
    }
    return g_spriteAttrsIn[uint3(pos, index)];
}

uint GetBGLayerIndex(uint layer) {
    switch (layer) {
        case kLayerSprite:
            return kBGLayerSprite;
        case kLayerMesh:
            return kBGLayerMesh;
        case kLayerRBG0:
            return kBGLayerRBG0;
        case kLayerNBG0_RBG1:
            return IsBGLayerEnabled(kBGLayerRBG1) ? kBGLayerRBG1 : kBGLayerNBG0;
        case kLayerNBG1_EXBG:
            return kBGLayerNBG1;
        case kLayerNBG2:
            return kBGLayerNBG2;
        case kLayerNBG3:
            return kBGLayerNBG3;
        default:
            return kBGLayerInvalid; // go out of bounds intentionally to read blanks
    }
}

uint GetColorGradScreenLayerIndex(uint colorGradScreen) {
    switch (colorGradScreen) {
        case kColorGradScreenNBG0_RBG0:
            return kLayerNBG0_RBG1;
        case kColorGradScreenNBG1_EXBG:
            return kLayerNBG1_EXBG;
        case kColorGradScreenNBG2:
            return kLayerNBG2;
        case kColorGradScreenNBG3:
            return kLayerNBG3;
        case kColorGradScreenRBG0:
            return kLayerRBG0;
        case kColorGradScreenSprite:
            return kLayerSprite;
        default:
            return kLayerBack;
    }
}

bool IsColorCalcEnabled(uint layer, uint2 pos) {
    const bool enabled = BitTest(g_composeParams[0].colorCalcEnable, layer);
    if (layer >= kLayerBack) {
        // Back and line screen layers use the enable bit alone
        return enabled;
    }
    if (!enabled) {
        // Color calculation is disabled for this layer
        return false;
    }
    if (g_colorCalcWindowIn[pos] != 0) {
        return false;
    }
    const bool restrictedColorCalc = BitTest(g_commonParams.layerParams, 24);
    if (layer == kLayerSprite) {
        // Sprites use condition modes based on priority or color MSB
        const uint layerAttrs = LayerIn(pos, kLayerIndexSprite).a;
        if (restrictedColorCalc && BitTest(layerAttrs, kPixelAttrBitSpecColorCalc)) {
            return false;
        }
        const uint attrs = SpriteAttrsIn(pos, 0);
        const uint priority = BitExtract(layerAttrs, 0, 3);
        const uint value = BitExtract(g_commonParams.spriteParams, 12, 3);
        const uint cond = BitExtract(g_commonParams.spriteParams, 15, 2);
        switch (cond) {
            case kSpriteCCCondPriorityLE:
                return priority <= value;
            case kSpriteCCCondPriorityEQ:
                return priority == value;
            case kSpriteCCCondPriorityGE:
                return priority >= value;
            case kSpriteCCCondColorMSB:
                return BitTest(attrs, kSpriteAttrBitColorMSB);
        }
        return false;
    }
    // BG layers use the per-pixel special color calculation flag
    const uint bgLayer = GetBGLayerIndex(layer);
    const uint attrs = LayerIn(pos.xy, bgLayer).a;
    if (restrictedColorCalc && BitTest(attrs, kPixelAttrBitPaletteFormat)) {
        return false;
    }
    return BitTest(attrs, kPixelAttrBitSpecColorCalc);
}

bool IsLineColorEnabled(uint layer, uint2 pos) {
    return BitTest(g_composeParams[0].lineColorEnable, layer);
}

uint3 GetLineColor(uint layer, uint2 pos) {
    if (layer == kLayerRBG0 || (layer == kLayerNBG0_RBG1 && IsBGLayerEnabled(kBGLayerRBG1))) {
        uint y = pos.y;
        if (deinterlace && IsInterlaced()) {
            y >>= 1u;
        }
        return g_rbgLineColorIn[uint3(GetLoResInputX(pos.x), y, layer - kLayerRBG0)].rgb;
    }
    return g_lnclBackIn[GetLoResInputY(pos.y)].rgb;
}

int GetColorCalcRatio(uint layer, uint2 pos) {
    switch (layer) {
        case kLayerSprite:
            return BitExtract(SpriteAttrsIn(pos, 0), kSpriteAttrBitColorCalcRatio, 5);
        case kLayerRBG0:
        case kLayerNBG0_RBG1:
        case kLayerNBG1_EXBG:
        case kLayerNBG2:
        case kLayerNBG3:
            return g_composeParams[0].bgColorCalcRatios[layer - kLayerRBG0];
        case kLayerBack:
        case kLayerLine:
            if (IsColorCalcEnabled(layer, pos)) {
                return g_composeParams[0].backLineColorCalcRatios[1];
            } else {
                return g_composeParams[0].backLineColorCalcRatios[0];
            }
        default:
            return 31;
    }
}

bool IsColorOffsetEnabled(uint layer) {
    return BitTest(g_composeParams[0].colorOffsetEnable, layer);
}

int3 GetColorOffset(uint layer) {
    const bool selB = BitTest(g_composeParams[0].colorOffsetSelect, layer);
    return selB ? g_composeParams[0].colorOffsetB : g_composeParams[0].colorOffsetA;
}

uint4 GetLayerOutput(uint layer, uint2 pos) {
    switch (layer) {
        case kLayerSprite:
        case kLayerMesh:
        case kLayerRBG0:
        case kLayerNBG0_RBG1:
        case kLayerNBG1_EXBG:
        case kLayerNBG2:
        case kLayerNBG3:
            return LayerIn(pos.xy, GetBGLayerIndex(layer));
        case kLayerBack:
            return g_lnclBackIn[GetLoResInputY(pos.y) + kMaxNormalResV];
        case kLayerLine:
            return g_lnclBackIn[GetLoResInputY(pos.y)];
        default:
            return kTransparentPixel; // should never happpen
    }
}

struct Attributes {
    uint priority;
    bool specColorCalc;
};

Attributes ToAttributes(uint pixelData) {
    Attributes attrs;
    attrs.priority = BitExtract(pixelData, 0, 3);
    attrs.specColorCalc = BitTest(pixelData, kPixelAttrBitSpecColorCalc);
    return attrs;
}

// ---------------------------------------------------------------------------------------------------------------------
// Compositor

uint3 Compose(uint2 basePos) {
    const uint2 pos = uint2(basePos.x, GetOutputY(basePos.y));

    // Clear screen if display is disabled
    const bool displayEnabled = BitTest(g_commonParams.displayParams, 0);
    if (!displayEnabled) {
        const bool borderColorMode = BitTest(g_commonParams.displayParams, 1);
        if (borderColorMode) {
            // Use back screen color
            return g_lnclBackIn[GetLoResInputY(pos.y) + kMaxNormalResV].rgb;
        }
        return uint3(0, 0, 0);
    }

    // Determine layer order
    uint layerStack[3] = { kLayerBack, kLayerBack, kLayerBack };
    uint layerPrios[3] = { 0, 0, 0 };

    for (uint layer = 0; layer < 6; layer++) {
        // Skip disabled layers
        if (!IsLayerEnabled(layer)) {
            continue;
        }

        const uint4 layerOutput = GetLayerOutput(layer, pos);
        const Attributes attrs = ToAttributes(layerOutput.a);

        // Priority zero means transparent pixel
        if (attrs.priority == 0) {
            continue;
        }

        // Skip normal shadow sprite layer pixels
        if (layer == kLayerSprite) {
            const uint spriteAttrs = SpriteAttrsIn(pos, 0);
            if (BitExtract(spriteAttrs, kSpriteAttrBitSpecial, 2) != kSpriteDataNormal) {
                continue;
            }
        }

        // Insert the layer into the appropriate position in the stack
        // - Higher priority beats lower priority
        // - If same priority, lower Layer index beats higher Layer index
        // - layerStack[0] is topmost (first) layer
        for (int i = 0; i < 3; i++) {
            if (attrs.priority > layerPrios[i] || (attrs.priority == layerPrios[i] && layer < layerStack[i])) {
                // Push layers back
                for (int j = 2; j > i; j--) {
                    layerStack[j] = layerStack[j - 1];
                    layerPrios[j] = layerPrios[j - 1];
                }
                layerStack[i] = layer;
                layerPrios[i] = attrs.priority;
                break;
            }
        }
    }

    // Find sprite mesh layer stack position
    uint meshLayer = 0xFF;
    uint3 meshPixel;
    if (transparentMeshes && IsLayerEnabled(kLayerSprite)) {
        const uint4 meshOutput = GetLayerOutput(kLayerMesh, pos);
        meshPixel = meshOutput.rgb;
        const Attributes meshAttrs = ToAttributes(meshOutput.a);
        const uint meshSpriteAttrs = SpriteAttrsIn(pos, 1);
        if (meshAttrs.priority > 0 && BitExtract(meshSpriteAttrs, kSpriteAttrBitSpecial, 2) != kSpriteDataShadow) {
            for (uint i = 0; i < 3; i++) {
                // The sprite layer has the highest priority on ties, so the priority check can be simplified.
                // Sprite pixels drawn of top of mesh pixels erase the corresponding pixels from the mesh layer,
                // therefore the mesh layer can be considered always on top of the sprite layer.
                if (meshAttrs.priority >= layerPrios[i]) {
                    meshLayer = i;
                    break;
                }
            }
        }
    }

    uint3 output = { 0, 0, 0 };

    const bool useColorGrad = normalTVMode && cramMode == 0 && colorGradEnable;
    const bool layer0LineColorEnabled = !useColorGrad && IsLineColorEnabled(layerStack[0], pos);
    const bool extendedColorCalc = BitTest(g_commonParams.layerParams, 25);

    uint3 layer0Pixel = GetLayerOutput(layerStack[0], pos).rgb;

    if (IsColorCalcEnabled(layerStack[0], pos)) {
        uint3 layer1Pixel = GetLayerOutput(layerStack[1], pos).rgb;

        // Compute layer 1 output
        if (useColorGrad) {
            // Compute color gradation
            const uint colorGradScreen = BitExtract(g_commonParams.layerParams, 29, 3);
            const uint colorGradLayer = GetColorGradScreenLayerIndex(colorGradScreen);

            // Set layer 1 output to the color gradation screen where the designated screen is the topmost two layers
            if (layerStack[0] == colorGradLayer || layerStack[1] == colorGradLayer) {
                const uint currentHiX = g_hiPos.x;
                const int x = int(pos.x);
                if (kScale > 1) {
                    g_hiPos.x = currentHiX - min(pos.x, 2u) * kScale;
                }
                const uint3 input2 = GetLayerOutput(colorGradLayer, uint2(max(x - 2, 0), pos.y)).rgb;
                if (kScale > 1) {
                    g_hiPos.x = currentHiX - min(pos.x, 1u) * kScale;
                }
                const uint3 input1 = GetLayerOutput(colorGradLayer, uint2(max(x - 1, 0), pos.y)).rgb;
                g_hiPos.x = currentHiX;
                const uint3 input0 = GetLayerOutput(colorGradLayer, pos).rgb;
                layerStack[1] = colorGradLayer;
                layer1Pixel = (((input2 + input1) >> 1u) + input0) >> 1u;
            }
        } else if (normalTVMode && extendedColorCalc) {
            // Apply color gradation or extended color calculations to layer 1
            if (IsColorCalcEnabled(layerStack[1], pos)) {
                uint3 layer2Pixel = GetLayerOutput(layerStack[2], pos).rgb;

                // Blend layer 2 with sprite mesh layer colors
                // TODO: apply color calculation effects
                if (transparentMeshes && meshLayer == 2) {
                    layer2Pixel = (layer2Pixel + meshPixel) >> 1;
                }

                layer1Pixel = (layer1Pixel + layer2Pixel) >> 1;
            }

            if (layer0LineColorEnabled) {
                const uint3 lineColor = GetLineColor(layerStack[0], basePos);
                if (IsColorCalcEnabled(kLayerLine, pos)) {
                    // Blend line color if top layer uses it
                    layer1Pixel = (layer1Pixel + lineColor) >> 1;
                } else {
                    // Replace with line color if top layer uses it
                    layer1Pixel = lineColor;
                }
            }
        } else if (layer0LineColorEnabled) {
            // Replace layer 1 pixels with line color screen
            layer1Pixel = GetLineColor(layerStack[0], basePos);
        }

        // Blend layer 1 with sprite mesh layer colors
        // TODO: apply color calculation effects
        if (transparentMeshes && meshLayer == 1) {
            layer1Pixel = (layer1Pixel + meshPixel) >> 1;
        }

        // Blend layer 0 and layer 1
        const bool useAdditiveBlend = BitTest(g_commonParams.layerParams, 26);
        if (useAdditiveBlend) {
            output = min(layer0Pixel + layer1Pixel, 255);
        } else {
            const bool useSecondScreenRatio = BitTest(g_commonParams.layerParams, 27);
            int ratio;
            if (useSecondScreenRatio && layer0LineColorEnabled) {
                ratio = g_composeParams[0].backLineColorCalcRatios[1];
            } else {
                const uint ratioLayer = useSecondScreenRatio ? layerStack[1] : layerStack[0];
                ratio = GetColorCalcRatio(ratioLayer, pos);
            }
            output = int3(layer1Pixel) + (((int3(layer0Pixel) - int3(layer1Pixel)) * ratio) >> 5);
        }
    } else {
        output = layer0Pixel;
    }

    // Apply sprite shadow if sprite layer has a shadow pixel and is on top of the topmost layer
    const uint4 spriteOutput = GetLayerOutput(kLayerSprite, pos);
    const uint spritePriority = BitExtract(spriteOutput.a, 0, 3);
    if (spritePriority >= layerPrios[0]) {
        const uint spriteAttrs = SpriteAttrsIn(pos, 0);
        const bool useSpriteWindow = BitTest(g_commonParams.spriteParams, 20);
        const bool isNormalShadow = BitExtract(spriteAttrs, kSpriteAttrBitSpecial, 2) == kSpriteDataShadow;
        const bool isMSBShadow = !useSpriteWindow && BitTest(spriteAttrs, kSpriteAttrBitShadowWindow);
        if (isNormalShadow || isMSBShadow) {
            output >>= 1;
        }
    }

    // Apply color offset if enabled
    if (IsColorOffsetEnabled(layerStack[0])) {
        const int3 offset = GetColorOffset(layerStack[0]);
        output = clamp(int3(output) + offset, 0, 255);
    }

    // Blend layer 0 with sprite mesh layer colors
    if (transparentMeshes && meshLayer == 0) {
        if (IsColorCalcEnabled(kLayerMesh, pos)) {
            const bool useAdditiveBlend = BitTest(g_commonParams.layerParams, 26);
            if (useAdditiveBlend) {
                meshPixel = min(meshPixel + output, 255);
            } else {
                const bool useSecondScreenRatio = BitTest(g_commonParams.layerParams, 27);
                int ratio;
                if (useSecondScreenRatio && layer0LineColorEnabled) {
                    ratio = g_composeParams[0].backLineColorCalcRatios[1];
                } else {
                    const uint ratioLayer = useSecondScreenRatio ? layerStack[1] : layerStack[0];
                    ratio = GetColorCalcRatio(ratioLayer, pos);
                }
                meshPixel = int3(output) + (((int3(meshPixel) - int3(output)) * ratio) >> 5);
            }
        }

        // Apply color offset if enabled
        if (IsColorOffsetEnabled(layerStack[0])) {
            const int3 offset = GetColorOffset(layerStack[0]);
            meshPixel = clamp(int3(meshPixel) + offset, 0, 255);
        }

        // Blend with output
        output = (output + meshPixel) >> 1;
    }

    return output;
}

// ---------------------------------------------------------------------------------------------------------------------
// Entrypoint

// TODO: 32 threads might be suboptimal on AMD GPUs
[numthreads(32, 1, 1)]
void CSMain(uint3 id : SV_DispatchThreadID) {
    if (kScale > 1) {
        // Hi-res output: id.xy are hi-res pixels (no interlacing in this mode)
        g_hiPos = uint2(id.x, id.y + g_commonParams.startY * kScale);
        const uint3 hiColor = Compose(g_hiPos / kScale);
        g_compositeOut[g_hiPos] = float4(hiColor / 255.0, 1.0f);
        return;
    }
    const uint2 drawCoord = uint2(id.x, id.y + g_commonParams.startY);
    const uint2 outCoord = uint2(drawCoord.x, GetOutputY(drawCoord.y));
    const uint3 outColor = Compose(drawCoord);
    g_compositeOut[outCoord] = float4(outColor / 255.0, 1.0f);
    if (firstInterlacedFrame && !deinterlace && IsInterlaced()) {
        g_compositeOut[uint2(outCoord.x, outCoord.y ^ 1u)] = float4(outColor / 255.0, 1.0f);
    }
}
