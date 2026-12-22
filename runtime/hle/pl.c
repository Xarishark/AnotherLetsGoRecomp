// nn::pl shared system fonts. The Switch's system fonts are not part of the game; in order of preference:
//  1. LARECOMP_FONT=<file> (.ttf / .otf / .ttc face 0 / .bfttf)
//  2. a dump from the user's own console in fonts/: nintendo_udsg-r_std_003.bfttf (Standard, Morisawa UD Shin Go)
//     and nintendo_ext_003.bfttf (NintendoExt button glyphs); plain .ttf versions of those names also work
//  3. a Japanese gothic like UD Shin Go (much closer to the game's look than Arial): Hiragino Sans W4 on macOS,
//     Yu Gothic Regular / Medium on Windows
//  4. Arial; on Linux the system's DejaVu Sans, else the copy that comes with the AppImage (third_party/fonts/DejaVu)
// The Chinese and Korean types have their own lists (the Japanese fonts lack many of their characters, which the game
// then leaves out): a dump, the Windows font of that language, WenQuanYi Zen Hei on Linux, else the Standard font.
// .bfttf is the console's obfuscated TTF: 8-byte header (magic, size) then every u32 XORed with a fixed key.
// .ttc collections get face 0 copied out as a standalone font (the game's font engine wants one sfnt).
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "../hle.h"
#include "../paths.h"

typedef struct { uint64_t addr, size; const char *path; } Font;
// SharedFontType: 0 Standard, 1 ChineseSimple, 2 ChineseSimpleExt, 3 ChineseTraditional, 4 Korean, 5 NintendoExt
#define NTYPES 6
static Font fonts[NTYPES];
static uint8_t tried[NTYPES];

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static void put32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

static uint8_t *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    *len = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *p = malloc(*len + 4);
    if (fread(p, 1, *len, f) != *len) { free(p); p = NULL; }
    fclose(f);
    return p;
}

// .bfttf -> TTF in place (returns the new length, 0 if it isn't one)
static size_t bfttf_decode(uint8_t *d, size_t len) {
    static const uint32_t KEY = 0x49621806;
    if (len < 12) return 0;
    for (int swap = 0; swap < 2; swap++) {  // the key's byte order differs between descriptions; accept both
        uint32_t k = swap ? __builtin_bswap32(KEY) : KEY;
        uint32_t w0, w1, w2;
        memcpy(&w0, d, 4); memcpy(&w1, d + 4, 4); memcpy(&w2, d + 8, 4);
        uint32_t size = w1 ^ k, ver = w2 ^ k;
        if (size == 0 || size > len - 8 || (ver != 0x00000100u && ver != 0x4F54544Fu)) continue;  // sfnt 1.0 / OTTO
        (void)w0;
        for (size_t i = 0; i + 4 <= size; i += 4) {
            uint32_t w;
            memcpy(&w, d + 8 + i, 4);
            w ^= k;
            memcpy(d + i, &w, 4);
        }
        return size;
    }
    return 0;
}

// .ttc -> face 0 as its own sfnt (table data copied, offsets rewritten)
static uint8_t *ttc_face0(const uint8_t *f, size_t len, size_t *out_len) {
    if (len < 16 || memcmp(f, "ttcf", 4)) return NULL;
    uint32_t o = be32(f + 12);
    if (o + 12 > len) return NULL;
    uint32_t nt = (uint32_t)f[o + 4] << 8 | f[o + 5];
    size_t total = 12 + 16 * nt;
    for (uint32_t i = 0; i < nt; i++) total += (be32(f + o + 12 + 16 * i + 12) + 3) & ~3u;
    uint8_t *out = calloc(1, total);
    memcpy(out, f + o, 12);
    size_t pos = 12 + 16 * nt;
    for (uint32_t i = 0; i < nt; i++) {
        const uint8_t *e = f + o + 12 + 16 * i;
        uint32_t off = be32(e + 8), n = be32(e + 12);
        if ((size_t)off + n > len) { free(out); return NULL; }
        memcpy(out + 12 + 16 * i, e, 8);  // tag, checksum
        put32(out + 12 + 16 * i + 8, (uint32_t)pos);
        put32(out + 12 + 16 * i + 12, n);
        memcpy(out + pos, f + off, n);
        pos += (n + 3) & ~3u;
    }
    *out_len = total;
    return out;
}

static int load_one(const char *path, Font *ft) {
    int type = (int)(ft - fonts);
    for (int i = 0; i < NTYPES; i++)  // (the same file for several types: one copy)
        if (fonts[i].addr && !strcmp(fonts[i].path, path)) {
            *ft = fonts[i];
            LOG("[pl] shared font type %d: as type %d\n", type, i);
            return 1;
        }
    size_t len;
    uint8_t *d = read_file(path, &len);
    if (!d) return 0;
    size_t n = strlen(path);
    if (n > 6 && !strcasecmp(path + n - 6, ".bfttf")) {
        len = bfttf_decode(d, len);
        if (!len) { LOG("[pl] %s: not a valid .bfttf\n", path); free(d); return 0; }
    } else if (len >= 4 && !memcmp(d, "ttcf", 4)) {
        size_t l2;
        uint8_t *f0 = ttc_face0(d, len, &l2);
        free(d);
        if (!f0) { LOG("[pl] %s: bad font collection\n", path); return 0; }
        d = f0;
        len = l2;
    }
    void *p = hle_alloc(len + 16);
    memcpy(p, d, len);
    free(d);
    ft->addr = (uint64_t)p;
    ft->size = len;
    ft->path = path;
    LOG("[pl] shared font type %d: %s (%zu bytes)\n", type, path, len);
    return 1;
}

RT_ON_RESET(pl_reset) { memset(fonts, 0, sizeof fonts); memset(tried, 0, sizeof tried); }  // (they were in the HLE heap)

// Candidates per type, best first. All TrueType outlines: the game's font engine crashes on CFF ones, so not Noto Sans
// CJK or Source Han Sans, which is what most Linux systems have.
static const char *const std_fonts[] = {
    "fonts/nintendo_udsg-r_std_003.bfttf", "fonts/nintendo_udsg-r_std_003.ttf",
    "fonts/nintendo_udsgr_std_003.ttf", "fonts/nintendo_udsgr_std_003.bfttf",
    "/System/Library/Fonts/ヒラギノ角ゴシック W4.ttc",
    // Windows: Yu Gothic Medium and MS Gothic before Regular, whose face on some Windows 10
    // builds crashes the game's font engine at boot (issue #1: c0000005 accessing 0x38)
    "C:/Windows/Fonts/YuGothM.ttc", "C:/Windows/Fonts/msgothic.ttc", "C:/Windows/Fonts/YuGothR.ttc",
    "/System/Library/Fonts/Supplemental/Arial.ttf", "C:/Windows/Fonts/arial.ttf", "C:/Windows/Fonts/tahoma.ttf",
    // Linux: DejaVu Sans (Debian / Ubuntu, Arch, Fedora)
    "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", "/usr/share/fonts/TTF/DejaVuSans.ttf",
    "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf", NULL};
// Linux: WenQuanYi Zen Hei (Arch, Debian / Ubuntu, Fedora) has every Chinese character of the BMP, kana and Hangul
#define LINUX_CJK "/usr/share/fonts/wenquanyi/wqy-zenhei/wqy-zenhei.ttc", "/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc", \
                  "/usr/share/fonts/wqy-zenhei-fonts/wqy-zenhei.ttc", "/usr/share/fonts/wqy-zenhei/wqy-zenhei.ttc"
#define ZH_CN "fonts/nintendo_udsg-r_org_zh-cn_003.bfttf", "fonts/nintendo_udsg-r_org_zh-cn_003.ttf", \
              "C:/Windows/Fonts/msyh.ttc", "C:/Windows/Fonts/msyh.ttf", "C:/Windows/Fonts/simhei.ttf", LINUX_CJK
static const char *const zh_cn_fonts[] = {ZH_CN, NULL};
static const char *const zh_cn_ext_fonts[] = {"fonts/nintendo_udsg-r_ext_zh-cn_003.bfttf",
                                              "fonts/nintendo_udsg-r_ext_zh-cn_003.ttf", ZH_CN, NULL};
static const char *const zh_tw_fonts[] = {"fonts/nintendo_udjxh-db_zh-tw_003.bfttf", "fonts/nintendo_udjxh-db_zh-tw_003.ttf",
                                          "C:/Windows/Fonts/msjh.ttc", "C:/Windows/Fonts/msjh.ttf", LINUX_CJK, NULL};
static const char *const ko_fonts[] = {"fonts/nintendo_udsg-r_ko_003.bfttf", "fonts/nintendo_udsg-r_ko_003.ttf",
                                       "C:/Windows/Fonts/malgun.ttf", LINUX_CJK, NULL};
static const char *const ext_fonts[] = {"fonts/nintendo_ext_003.bfttf", "fonts/nintendo_ext_003.ttf", NULL};
static const char *const *const candidates[NTYPES] = {std_fonts, zh_cn_fonts, zh_cn_ext_fonts, zh_tw_fonts, ko_fonts, ext_fonts};

static void load_type(int type) {
    if (tried[type]) return;
    tried[type] = 1;
    const char *env = getenv("LARECOMP_FONT");  // (every type but the button glyphs)
    if (type != 5 && env && *env) {
        if (type) return;  // (the Standard slot has it)
        if (load_one(env, &fonts[0])) return;
    }
    for (const char *const *p = candidates[type]; *p; p++)
        if (load_one(*p, &fonts[type])) return;
    static char bundled[1100];  // (Font.path points to it) not every distribution has DejaVu Sans: Bazzite, issue #5
    if (type == 0 && rt_resource("DejaVuSans.ttf", "third_party/fonts/DejaVu/DejaVuSans.ttf", bundled, sizeof bundled) &&
        load_one(bundled, &fonts[0])) return;
    if (type >= 1 && type <= 4) LOG("[pl] no font for shared font type %d: characters may be missing\n", type);
}

// The type's own font, loaded when the game first asks for it (the Chinese and Korean ones are 10 to 20 MB each), or
// the Standard one when there is none.
static const Font *font_for(uint64_t type) {
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&m);
    if (type >= NTYPES) type = 0;
    load_type((int)type);
    if (!fonts[type].addr) load_type((int)(type = 0));
    if (!fonts[type].addr) FATAL("no usable system font substitute\n");
    pthread_mutex_unlock(&m);
    return &fonts[type];
}

HLE_FUNC("_ZN2nn2pl22GetSharedFontLoadStateENS0_14SharedFontTypeE", pl_get_load_state) { c->x[0] = 1; }
HLE_FUNC("_ZN2nn2pl20GetSharedFontAddressENS0_14SharedFontTypeE", pl_get_address) { c->x[0] = font_for(c->x[0])->addr; }
HLE_FUNC("_ZN2nn2pl17GetSharedFontSizeENS0_14SharedFontTypeE", pl_get_size) { c->x[0] = font_for(c->x[0])->size; }
