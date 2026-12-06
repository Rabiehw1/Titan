#ifndef YMIR_VDP_VDP1_DEFS_HLSLI
#define YMIR_VDP_VDP1_DEFS_HLSLI

// Size of a single VDP1 framebuffer
// Scaled by the internal resolution scale (kFBScale, defined by each shader from its parameters) for the hi-res
// framebuffer; the native framebuffer uses scale 1.
#define kVDP1FBSize (256u * 1024u * kFBScale * kFBScale)
// Size of the entire VDP1 FBRAM
#define kVDP1FBRAMSize (kVDP1FBSize * 2u)

// CMDPMOD bits 0..1
static const uint kColorBlendModeReplace = 0;
static const uint kColorBlendModeShadow = 1;
static const uint kColorBlendModeHalfLuminance = 2;
static const uint kColorBlendModeHalfTransparency = 3;

struct OITFragment {
    uint data; // packed sprite data + sequence number
    uint next; // pointer to next fragment; 0xFFFFFFFF = end of list
};

#endif
