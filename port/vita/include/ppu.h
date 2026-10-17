#ifndef GUARD_PPU_H
#define GUARD_PPU_H

#include <stdint.h>

#include "port.h"

/* Number of IO register bytes the renderer needs per line (DISPCNT..BLDY). */
#define PPU_LINE_IO_SIZE 0x60

/* Max 32x32-tile blocks of a streamed map kept per background. */
#define PPU_STREAM_MAX_BLOCKS 256

/* A background the game streams from a larger map (engine.c's BgEntry). */
typedef struct PpuBgStream {
    int valid;
    int panel; /* a sliding panel (message box): see PortSetBgPanel */
    int keepMargins; /* PORT_MARGIN_* sides drawn from the map (PortBgMargins) */
    int split;       /* column the layer is split at for 16:9, or 0 (PortBgSplit) */
    int width, height; /* in 256x256-pixel blocks */
    int worldX, worldY; /* map position shown at screen (0,0) when the scroll registers equal the shadows */
    int shadowHofs, shadowVofs;
    const uint16_t* blocks[PPU_STREAM_MAX_BLOCKS];
} PpuBgStream;

/* HD text: a dialogue glyph left out of the picture (vita_hdtext.c), at its
 * OAM position (original 240-column screen) with its colours. */
#define PPU_MAX_GLYPHS 128
typedef struct PpuGlyph {
    int16_t x, y;
    uint8_t code;  /* Windows-1252 */
    uint8_t width; /* the pixel font's advance */
    uint8_t alpha; /* 255 opaque */
    uint8_t pad;
    uint32_t face, shadow; /* RGBA8888 (shadow 0: none) */
} PpuGlyph;

/* Everything the renderer reads for one frame, captured by the game thread. */
typedef struct PpuFrame {
    PpuBgStream streams[4];
    int clipObjs; /* sprites only in the original 240 columns (PortUiOverlay) */
    int clipY0, clipY1; /* ... on these rows only (PortUiClipRows) */
    int sceneMargins; /* margins in the scene's background colour (PortModeStart) */
    int wideMenu;     /* a menu, stretched to the whole screen (PortWideMenu) */
    int artMargins;   /* a menu screen whose margins carry on its own art (vita_render.c) */
    int glyphCount;   /* HD text glyphs (vita_hdtext.c) */
    PpuGlyph glyphs[PPU_MAX_GLYPHS];
    uint8_t hdObj[128]; /* OAM slots drawn as HD text: the renderer skips them */
    uint8_t io[GBA_SCREEN_HEIGHT][PPU_LINE_IO_SIZE];
    uint8_t pltt[0x400];
    uint8_t oam[0x400];
    uint8_t vram[0x18000];
} PpuFrame;

/* Sets the RGBA8888 frame the renderer writes into and its width in pixels. */
void PpuSetOutput(uint32_t* out, int width, int pitch);
int PpuGetWidth(void);
void PpuRenderFrame(const PpuFrame* frame);

/* Split rendering: decode the frame once, then render line ranges (slices)
 * concurrently, each slice index on its own thread. */
#define PPU_MAX_SLICES 3
void PpuPrepareFrame(const PpuFrame* frame);
/* Where to record, per output pixel, whether a sprite is in front (same
 * pitch as the output), or NULL. */
void PpuSetMask(uint8_t* mask);
void PpuRenderSlice(const PpuFrame* frame, int slice, int y0, int y1);

#endif /* GUARD_PPU_H */
