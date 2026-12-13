/*
 * HD text (port menu, PICTURE tab): the dialogue glyphs the game draws as
 * 16x16 sprites from its pixel font are left out of the GBA picture and drawn
 * over it with an outline font at the screen's resolution, at the same places
 * and in the same colours (palette and brightness fades included). After
 * ReKHCoM's HD text (port_hdtext.c there).
 *
 * Game thread: msg.c sets gPortTextChar while it draws a glyph; the sprite
 * engine tags the sprite entry (PortSpriteTag) and the OAM slot built from it
 * (PortOamTag, with the slot's attributes, so a slot something else rewrote
 * later is not taken for text). At capture, HdTextCapture turns the tagged
 * slots into the frame's glyph list and marks them for the renderer to skip.
 *
 * Video thread: the font (app0:font/KHMenu.otf) is rasterised once into an
 * atlas at the size of the pixel font's capitals (7 GBA pixels) on screen.
 * Each word starts where the game puts it, or after the previous word when
 * the outline font set that one wider; letters keep the font's spacing.
 * Characters the font lacks stay pixel art.
 */
#include <vitaGL.h>
#include <psp2/io/fcntl.h>

#include <stdlib.h>
#include <string.h>

#include "port.h"
#include "ppu.h"
#include "vita_host.h"

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "stb_truetype.h"

/* The pixel font's capitals are 7 pixels tall, rows 4 to 10 of the 16x16
 * cell: the baseline is row 11. */
#define CAP_PIXELS 7.0f
#define BASELINE_ROW 11
#define GAME_SPACE 3 /* the pixel font's space advance (msg.c) */
#define ATLAS_W 1024
#define ATLAS_LAYER_H 512
#define ATLAS_H (ATLAS_LAYER_H * 2)
#define OUTLINE_RADIUS 2

typedef struct {
    float u0, v0, u1, v1;
    int w, h;
    int left, top; /* bitmap position from the pen on the baseline */
    float advance;
} HdGlyph;

static HdGlyph sGlyphs[256];
static uint8_t sHas[256]; /* the font has this character */
static GLuint sAtlasTex;
static float sSpace;      /* the font's space advance, screen pixels */
static float sFontScale;  /* screen pixels per GBA pixel the atlas was made for */

/* Game thread: tags --------------------------------------------------------------- */

int gPortTextChar;
static uint16_t sEntryTag[128];
static uint16_t sOamTag[128];
static uint16_t sOamAttr[128][3];

void PortSpriteTag(int entry) {
    int c = gPortTextChar;

    if (entry < 0 || entry >= 128) {
        return;
    }
    /* Codes below 0x20 are icons (arrows, button shapes): they stay pixel art. */
    /* Translations can replace the glyphs behind the original character codes. */
    sEntryTag[entry] = c != 0 && gPortConfig.hdText && !gPortRomModified && sHas[c & 0xFF] ? (uint16_t)c : 0;
}

void PortOamTag(int slot, int entry, const uint16_t* oam) {
    if (slot < 0 || slot >= 128) {
        return;
    }
    sOamTag[slot] = entry >= 0 && entry < 128 ? sEntryTag[entry] : 0;
    sOamAttr[slot][0] = oam[0];
    sOamAttr[slot][1] = oam[1];
    sOamAttr[slot][2] = oam[2];
}

void PortOamTagsEnd(int emitted) {
    int i;

    for (i = emitted < 0 ? 0 : emitted; i < 128; i++) {
        sOamTag[i] = 0;
    }
}

/* Game thread: capture ------------------------------------------------------------ */

static uint32_t Rgba(uint16_t c, int bright, int evy) {
    int r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;

    if (bright > 0) {
        r += (31 - r) * evy / 16;
        g += (31 - g) * evy / 16;
        b += (31 - b) * evy / 16;
    } else if (bright < 0) {
        r -= r * evy / 16;
        g -= g * evy / 16;
        b -= b * evy / 16;
    }
    r = (r << 3) | (r >> 2);
    g = (g << 3) | (g >> 2);
    b = (b << 3) | (b >> 2);
    return 0xFF000000u | (b << 16) | (g << 8) | r;
}

/* Whether sprites show at (x, y) of the original screen under the windows. */
static int ObjVisible(const uint8_t* io, int x, int y) {
    uint16_t dispcnt = *(const uint16_t*)&io[0x00];
    int w;

    if (!(dispcnt & 0x6000)) {
        return 1; /* no window (the sprite window is not checked) */
    }
    for (w = 0; w < 2; w++) {
        uint16_t h = *(const uint16_t*)&io[0x40 + w * 2], v = *(const uint16_t*)&io[0x44 + w * 2];
        int x0 = h >> 8, x1 = h & 0xFF, y0 = v >> 8, y1 = v & 0xFF;
        int inX = x0 <= x1 ? (x >= x0 && x < x1) : (x >= x0 || x < x1);
        int inY = y0 <= y1 ? (y >= y0 && y < y1) : (y >= y0 || y < y1);

        if ((dispcnt & (0x2000 << w)) && inX && inY) {
            return (io[0x48 + w] >> 4) & 1;
        }
    }
    return (io[0x4A] >> 4) & 1;
}

void HdTextCapture(PpuFrame* f, int width) {
    int i;

    (void)width;
    f->glyphCount = 0;
    memset(f->glyphs, 0, sizeof(f->glyphs));
    memset(f->hdObj, 0, sizeof(f->hdObj));
    if (!gPortConfig.hdText) {
        return;
    }
    for (i = 0; i < 128; i++) {
        const uint16_t* oam = (const uint16_t*)&f->oam[i * 8];
        uint16_t a0 = oam[0], a1 = oam[1], a2 = oam[2];
        int x, y, line, pal, face, bright = 0, evy = 0, alpha = 255;
        const uint8_t* io;
        uint16_t bldcnt;
        PpuGlyph* g;

        if (sOamTag[i] == 0 || a0 != sOamAttr[i][0] || a1 != sOamAttr[i][1] || a2 != sOamAttr[i][2]) {
            continue;
        }
        /* A plain 16x16, 16-colour sprite (the font's), shown. */
        if ((a0 & 0x0300) != 0 || (a0 & 0x2000) || (a0 >> 14) != 0 || (a1 >> 14) != 1 || (a0 & 0x1000)) {
            continue;
        }
        y = a0 & 0xFF;
        if (y + 16 > 256) {
            y -= 256;
        }
        x = a1 & 0x1FF;
        if (x >= 320) {
            x -= 512;
        }
        if (y <= -16 || y >= GBA_SCREEN_HEIGHT) {
            continue;
        }
        f->hdObj[i] = 1;
        if (f->clipObjs && (x < 0 || x + 16 > GBA_SCREEN_WIDTH)) {
            continue;
        }
        line = y + 8 < 0 ? 0 : y + 8 >= GBA_SCREEN_HEIGHT ? GBA_SCREEN_HEIGHT - 1 : y + 8;
        io = f->io[line];
        if (!ObjVisible(io, x + 8, line)) {
            continue;
        }

        /* Entry 1 is the highlight color. Entry 3 carries the palette's white,
         * including software fades, even in palettes with a dark pixel font. */
        pal = a2 >> 12;
        face = (sOamTag[i] & PORT_TEXT_HIGHLIGHT) ? 1 : 3;

        bldcnt = *(const uint16_t*)&io[0x50];
        if (bldcnt & 0x10) {
            int effect = (bldcnt >> 6) & 3;

            evy = io[0x54] & 31;
            evy = evy > 16 ? 16 : evy;
            bright = effect == 2 ? 1 : effect == 3 ? -1 : 0;
            if (effect == 1) {
                int eva = io[0x52] & 31;
                alpha = (eva > 16 ? 16 : eva) * 255 / 16;
            }
        }
        if (((a0 >> 10) & 3) == 1) { /* semi-transparent sprite */
            int eva = io[0x52] & 31;
            alpha = (eva > 16 ? 16 : eva) * 255 / 16;
        }
        if (alpha == 0) {
            continue;
        }

        g = &f->glyphs[f->glyphCount++];
        g->x = (int16_t)x;
        g->y = (int16_t)y;
        g->code = (uint8_t)(sOamTag[i] & 0xFF);
        g->width = (uint8_t)((sOamTag[i] & ~PORT_TEXT_HIGHLIGHT) >> 8);
        g->alpha = (uint8_t)alpha;
        g->face = Rgba(*(const uint16_t*)&f->pltt[0x200 + (pal * 16 + face) * 2], bright, evy);
        g->outline = Rgba(0, bright, evy);
    }
}

/* Video thread: font -------------------------------------------------------------- */

/* Windows-1252 0x80-0x9F; the rest of 0xA0-0xFF is Latin-1. */
static const uint16_t sCp1252[32] = {
    0x20AC, 0, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0, 0x017D, 0,
    0, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0, 0x017E, 0x0178,
};

static int Codepoint(int code) {
    return code >= 0x80 && code < 0xA0 ? sCp1252[code - 0x80] : code;
}

static uint8_t* ReadFile(const char* path, int* size) {
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    uint8_t* data;
    int len;

    if (fd < 0) {
        return NULL;
    }
    len = (int)sceIoLseek(fd, 0, SCE_SEEK_END);
    sceIoLseek(fd, 0, SCE_SEEK_SET);
    data = len > 0 ? malloc(len) : NULL;
    if (data != NULL && sceIoRead(fd, data, len) != len) {
        free(data);
        data = NULL;
    }
    sceIoClose(fd);
    *size = len;
    return data;
}

static void AddGlyphToAtlas(uint8_t* atlas, int x, int y, const uint8_t* bitmap, int w, int h) {
    int row, col, dx, dy;

    for (row = 0; row < h; row++) {
        for (col = 0; col < w; col++) {
            uint8_t coverage = bitmap[row * w + col];
            int pixel = (y + row) * ATLAS_W + x + col;

            atlas[pixel * 4 + 3] = coverage;
            if (coverage == 0) {
                continue;
            }
            for (dy = -OUTLINE_RADIUS; dy <= OUTLINE_RADIUS; dy++) {
                for (dx = -OUTLINE_RADIUS; dx <= OUTLINE_RADIUS; dx++) {
                    int outline = pixel + (ATLAS_LAYER_H + dy) * ATLAS_W + dx;
                    uint8_t* alpha = &atlas[outline * 4 + 3];

                    if (dx * dx + dy * dy <= OUTLINE_RADIUS * OUTLINE_RADIUS && *alpha < coverage) {
                        *alpha = coverage;
                    }
                }
            }
        }
    }
}

void HdTextInit(void) {
    static const char* const paths[] = { "app0:font/KHMenu.otf", "ux0:data/khcom/KHMenu.otf" };
    stbtt_fontinfo font;
    uint8_t* file = NULL;
    uint8_t* atlas;
    int size = 0, i, x0, y0, x1, y1, penX = 1, penY = 1, rowH = 0, adv, lsb, count = 0;
    float scale;

    for (i = 0; i < 2 && file == NULL; i++) {
        file = ReadFile(paths[i], &size);
    }
    if (file == NULL || !stbtt_InitFont(&font, file, stbtt_GetFontOffsetForIndex(file, 0))) {
        PortLog("hdtext: no font (app0:font/KHMenu.otf), HD text off");
        free(file);
        return;
    }
    atlas = malloc(ATLAS_W * ATLAS_H * 4);
    if (atlas == NULL) {
        free(file);
        return;
    }
    for (i = 0; i < ATLAS_W * ATLAS_H; i++) {
        atlas[i * 4] = atlas[i * 4 + 1] = atlas[i * 4 + 2] = 255;
        atlas[i * 4 + 3] = 0;
    }
    /* Capitals as tall on screen as the pixel font's: 7 GBA pixels. */
    sFontScale = (float)544 / GBA_SCREEN_HEIGHT;
    if (!stbtt_GetCodepointBox(&font, 'H', &x0, &y0, &x1, &y1) || y1 <= 0) {
        y1 = 700;
    }
    scale = CAP_PIXELS * sFontScale / y1;
    stbtt_GetCodepointHMetrics(&font, ' ', &adv, &lsb);
    sSpace = adv * scale;

    for (i = 0x21; i < 0x100; i++) {
        int cp = Codepoint(i), w = 0, h = 0, gx = 0, gy = 0, paddedW, paddedH;
        unsigned char* bm;
        HdGlyph* g = &sGlyphs[i];

        if (i == 0x7F || cp == 0 || stbtt_FindGlyphIndex(&font, cp) == 0) {
            continue;
        }
        bm = stbtt_GetCodepointBitmap(&font, scale, scale, cp, &w, &h, &gx, &gy);
        if (bm == NULL) {
            continue;
        }
        paddedW = w + 2 * OUTLINE_RADIUS;
        paddedH = h + 2 * OUTLINE_RADIUS;
        if (penX + paddedW + 1 > ATLAS_W) {
            penX = 1;
            penY += rowH + 1;
            rowH = 0;
        }
        if (penY + paddedH + 1 > ATLAS_LAYER_H) {
            stbtt_FreeBitmap(bm, NULL);
            break;
        }
        AddGlyphToAtlas(atlas, penX + OUTLINE_RADIUS, penY + OUTLINE_RADIUS, bm, w, h);
        stbtt_FreeBitmap(bm, NULL);
        stbtt_GetCodepointHMetrics(&font, cp, &adv, &lsb);
        g->u0 = (float)penX / ATLAS_W;
        g->v0 = (float)penY / ATLAS_H;
        g->u1 = (float)(penX + paddedW) / ATLAS_W;
        g->v1 = (float)(penY + paddedH) / ATLAS_H;
        g->w = paddedW;
        g->h = paddedH;
        g->left = gx - OUTLINE_RADIUS;
        g->top = gy - OUTLINE_RADIUS;
        g->advance = adv * scale;
        sHas[i] = 1;
        count++;
        penX += paddedW + 1;
        rowH = paddedH > rowH ? paddedH : rowH;
    }
    free(file);

    glGenTextures(1, &sAtlasTex);
    glBindTexture(GL_TEXTURE_2D, sAtlasTex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, ATLAS_W, ATLAS_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, atlas);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    free(atlas);
    PortLog("hdtext: font ready, %d characters", count);
}

/* Video thread: drawing ----------------------------------------------------------- */

static void Quad(const HdGlyph* g, float x, float y, uint32_t color, int alpha, float vOffset) {
    float l = (float)(int)(x + 0.5f) + g->left, t = (float)(int)(y + 0.5f) + g->top;

    if (g->w == 0 || color == 0) {
        return;
    }
    glColor4f((color & 0xFF) / 255.0f, ((color >> 8) & 0xFF) / 255.0f, ((color >> 16) & 0xFF) / 255.0f, alpha / 255.0f);
    glTexCoord2f(g->u0, g->v0 + vOffset);
    glVertex3f(l, t, 0);
    glTexCoord2f(g->u1, g->v0 + vOffset);
    glVertex3f(l + g->w, t, 0);
    glTexCoord2f(g->u1, g->v1 + vOffset);
    glVertex3f(l + g->w, t + g->h, 0);
    glTexCoord2f(g->u0, g->v1 + vOffset);
    glVertex3f(l, t + g->h, 0);
}

static int CompareGlyphs(const void* a, const void* b) {
    const PpuGlyph* p = a;
    const PpuGlyph* q = b;

    return p->y != q->y ? p->y - q->y : p->x - q->x;
}

void HdTextDraw(const PpuGlyph* in, int n, float x0, float x1, float u0, float u1, int frameW) {
    static PpuGlyph glyphs[PPU_MAX_GLYPHS];
    float kx, ky = sFontScale, lineEnd = 0;
    int margin = (frameW - GBA_SCREEN_WIDTH) / 2, lineY = -1000, lineGameEnd = 0, i, j, pass;

    if (n <= 0 || sAtlasTex == 0) {
        return;
    }
    if (n > PPU_MAX_GLYPHS) {
        n = PPU_MAX_GLYPHS;
    }
    memcpy(glyphs, in, n * sizeof(glyphs[0]));
    qsort(glyphs, n, sizeof(glyphs[0]), CompareGlyphs);
    kx = (x1 - x0) / ((u1 - u0) * frameW);

    glBindTexture(GL_TEXTURE_2D, sAtlasTex);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glBegin(GL_QUADS);
    /* Words: glyphs on one line, each where the previous one ends. */
    for (i = 0; i < n; i = j) {
        float start, pen = 0, baseline;

        for (j = i + 1; j < n; j++) {
            const PpuGlyph* p = &glyphs[j - 1];

            if (glyphs[j].y != p->y || glyphs[j].x != p->x + p->width) {
                break;
            }
        }
        start = x0 + ((glyphs[i].x + margin) / (float)frameW - u0) * frameW * kx;
        if (glyphs[i].y == lineY) {
            /* Words of a sentence follow each other with the font's own
             * space; a wider gap is a column and keeps its place. */
            int gap = glyphs[i].x - lineGameEnd;

            if (gap <= GAME_SPACE * 2) {
                int spaces = (gap + GAME_SPACE / 2) / GAME_SPACE;

                start = lineEnd + sSpace * (spaces < 1 ? 1 : spaces);
            } else if (start < lineEnd + sSpace) {
                start = lineEnd + sSpace;
            }
        }
        baseline = (glyphs[i].y + BASELINE_ROW) * ky;
        for (pass = 0; pass < 2; pass++) {
            int t;

            pen = start;
            for (t = i; t < j; t++) {
                const HdGlyph* g = &sGlyphs[glyphs[t].code];

                if (pass == 0) {
                    Quad(g, pen, baseline, glyphs[t].outline, glyphs[t].alpha, 0.5f);
                } else {
                    Quad(g, pen, baseline, glyphs[t].face, glyphs[t].alpha, 0.0f);
                }
                pen += g->advance;
            }
        }
        lineY = glyphs[i].y;
        lineEnd = pen;
        lineGameEnd = glyphs[j - 1].x + glyphs[j - 1].width;
    }
    glEnd();
    glDisable(GL_BLEND);
    glColor4f(1, 1, 1, 1);
}
