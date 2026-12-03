// gif_decode.c —— GIF87a/89a 解码（多帧 + 延迟 + 处置方式），输出 BGRA8888
//
// 为什么自己写：stb_image 只读第一帧；要在 LenoImage 里替代 SDL3_image 的
//   IMG_LoadAnimation，就必须支持多帧。实现只覆盖显示所需的子集：
//   · 全局/局部调色板、透明索引、交错
//   · GCE 的 delay / transparent / disposal（2=清回透明，其余按"保留"）
//   · 忽略：文本扩展、应用扩展（NETSCAPE 循环次数只读不用）
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define EXPORT __declspec(dllexport)
#else
#define EXPORT __attribute__((visibility("default")))
#endif

typedef struct { unsigned char* px; int delay; } GifFrame;

typedef struct {
    int w, h, count;
    GifFrame* frames;
    unsigned char* canvas;      // 合成用 BGRA
    unsigned char* saved;       // disposal=3 时的上一帧快照
} Gif;

static int gif_read_subblocks(const unsigned char* d, int n, int* pos, unsigned char** out, int* out_len) {
    int cap = 64, len = 0;
    unsigned char* buf = (unsigned char*)malloc(cap);
    if (!buf) return 0;
    while (*pos < n) {
        int sz = d[(*pos)++];
        if (sz == 0) break;
        if (*pos + sz > n) { free(buf); return 0; }
        if (len + sz > cap) {
            while (cap < len + sz) cap *= 2;
            unsigned char* nb = (unsigned char*)realloc(buf, (size_t)cap);
            if (!nb) { free(buf); return 0; }
            buf = nb;
        }
        memcpy(buf + len, d + *pos, (size_t)sz);
        len += sz;
        *pos += sz;
    }
    *out = buf;
    *out_len = len;
    return 1;
}

// LZW 解码成索引序列（min_code_size，数据为子块拼好的字节流）
static int gif_lzw(const unsigned char* data, int len, int min_code, int expected, unsigned char* out) {
    int clear = 1 << min_code;
    int eoi = clear + 1;
    int code_size = min_code + 1;
    int next = eoi + 1;
    int max_code = (1 << 12);

    int prefix[4096];
    unsigned char suffix[4096];
    unsigned char stack[4096];
    for (int i = 0; i < clear; i++) { prefix[i] = -1; suffix[i] = (unsigned char)i; }

    int bitpos = 0, outpos = 0;
    int prev = -1;
    unsigned char first = 0;

    while (outpos < expected) {
        if (bitpos + code_size > len * 8) break;
        int code = 0;
        for (int i = 0; i < code_size; i++) {
            int bp = bitpos + i;
            int bit = (data[bp >> 3] >> (bp & 7)) & 1;
            code |= bit << i;
        }
        bitpos += code_size;

        if (code == clear) {
            code_size = min_code + 1;
            next = eoi + 1;
            prev = -1;
            continue;
        }
        if (code == eoi) break;

        int sp = 0;
        int cur = code;
        if (code == next) {
            if (prev < 0) break;
            stack[sp++] = first;
            cur = prev;
        } else if (code > next) {
            break;
        }
        while (cur >= 0) {
            stack[sp++] = suffix[cur];
            cur = prefix[cur];
        }
        first = stack[sp - 1];
        while (sp > 0 && outpos < expected) out[outpos++] = stack[--sp];

        if (prev >= 0 && next < max_code) {
            prefix[next] = prev;
            suffix[next] = first;
            next++;
            if (next == (1 << code_size) && code_size < 12) code_size++;
        }
        prev = code;
    }
    return outpos;
}

EXPORT void* gif_open(const char* data, int n, int* out_w, int* out_h, int* out_count) {
    const unsigned char* d = (const unsigned char*)data;
    if (n < 13 || memcmp(d, "GIF", 3) != 0) return NULL;
    int w = d[6] | (d[7] << 8);
    int h = d[8] | (d[9] << 8);
    int packed = d[10];
    int pos = 13;

    unsigned char gct[256 * 3];
    int has_gct = (packed & 0x80) != 0;
    int gct_size = 1 << ((packed & 7) + 1);
    if (has_gct) {
        if (pos + gct_size * 3 > n) return NULL;
        memcpy(gct, d + pos, (size_t)gct_size * 3);
        pos += gct_size * 3;
    }

    Gif* g = (Gif*)calloc(1, sizeof(Gif));
    if (!g) return NULL;
    g->w = w; g->h = h;
    g->canvas = (unsigned char*)calloc((size_t)w * h * 4, 1);
    if (!g->canvas) { free(g); return NULL; }
    int cap = 8;
    g->frames = (GifFrame*)calloc((size_t)cap, sizeof(GifFrame));

    int delay = 0, disposal = 0, transparent = -1;
    while (pos < n) {
        int marker = d[pos++];
        if (marker == 0x3B) break;                      // trailer
        if (marker == 0x21) {                           // extension
            int label = d[pos++];
            unsigned char* blk = NULL; int blen = 0;
            if (!gif_read_subblocks(d, n, &pos, &blk, &blen)) break;
            if (label == 0xF9 && blen >= 4) {
                disposal = (blk[0] >> 2) & 7;
                delay = (blk[1] | (blk[2] << 8)) * 10;  // 1/100s → ms
                transparent = (blk[0] & 1) ? blk[3] : -1;
            }
            free(blk);
            continue;
        }
        if (marker != 0x2C) break;                      // image descriptor
        if (pos + 9 > n) break;
        int fx = d[pos] | (d[pos+1] << 8);
        int fy = d[pos+2] | (d[pos+3] << 8);
        int fw = d[pos+4] | (d[pos+5] << 8);
        int fh = d[pos+6] | (d[pos+7] << 8);
        int fp = d[pos+8];
        pos += 9;

        unsigned char* pal = gct;
        int pal_size = gct_size;
        if (fp & 0x80) {
            pal_size = 1 << ((fp & 7) + 1);
            if (pos + pal_size * 3 > n) break;
            pal = (unsigned char*)d + pos;
            pos += pal_size * 3;
        }
        int interlaced = (fp & 0x40) != 0;

        if (pos >= n) break;
        int min_code = d[pos++];
        unsigned char* lzw = NULL; int lzw_len = 0;
        if (!gif_read_subblocks(d, n, &pos, &lzw, &lzw_len)) break;

        int npix = fw * fh;
        unsigned char* idx = (unsigned char*)malloc((size_t)npix);
        if (!idx) { free(lzw); break; }
        gif_lzw(lzw, lzw_len, min_code, npix, idx);
        free(lzw);

        // disposal=3 需要上一帧快照
        if (disposal == 3) {
            if (!g->saved) g->saved = (unsigned char*)malloc((size_t)w * h * 4);
            if (g->saved) memcpy(g->saved, g->canvas, (size_t)w * h * 4);
        }

        // 交错重排
        int* rows = NULL;
        if (interlaced) {
            rows = (int*)malloc(sizeof(int) * (size_t)fh);
            int r = 0, pass[4][2] = {{0,8},{4,8},{2,4},{1,2}};
            for (int p = 0; p < 4; p++)
                for (int y = pass[p][0]; y < fh; y += pass[p][1]) rows[r++] = y;
        }

        for (int yy = 0; yy < fh; yy++) {
            int cy = fy + (interlaced ? rows[yy] : yy);
            if (cy < 0 || cy >= h) continue;
            for (int xx = 0; xx < fw; xx++) {
                int cx = fx + xx;
                if (cx < 0 || cx >= w) continue;
                int ci = idx[yy * fw + xx];
                if (ci == transparent) continue;
                unsigned char* p = g->canvas + ((size_t)cy * w + cx) * 4;
                p[0] = pal[ci * 3 + 2];
                p[1] = pal[ci * 3 + 1];
                p[2] = pal[ci * 3 + 0];
                p[3] = 255;
            }
        }
        free(rows);
        free(idx);

        // 存一帧
        if (g->count == cap) {
            cap *= 2;
            GifFrame* nf = (GifFrame*)realloc(g->frames, sizeof(GifFrame) * (size_t)cap);
            if (!nf) break;
            g->frames = nf;
        }
        g->frames[g->count].px = (unsigned char*)malloc((size_t)w * h * 4);
        if (!g->frames[g->count].px) break;
        memcpy(g->frames[g->count].px, g->canvas, (size_t)w * h * 4);
        g->frames[g->count].delay = delay > 0 ? delay : 100;
        g->count++;

        // 帧后处置
        if (disposal == 2) {
            for (int yy = 0; yy < fh; yy++) {
                int cy = fy + yy;
                if (cy < 0 || cy >= h) continue;
                for (int xx = 0; xx < fw; xx++) {
                    int cx = fx + xx;
                    if (cx < 0 || cx >= w) continue;
                    memset(g->canvas + ((size_t)cy * w + cx) * 4, 0, 4);
                }
            }
        } else if (disposal == 3 && g->saved) {
            memcpy(g->canvas, g->saved, (size_t)w * h * 4);
        }
        delay = 0; disposal = 0; transparent = -1;
    }

    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    if (out_count) *out_count = g->count;
    return g;
}

EXPORT void* gif_frame(void* handle, int idx, int* out_delay) {
    Gif* g = (Gif*)handle;
    if (!g || idx < 0 || idx >= g->count) return NULL;
    size_t n = (size_t)g->w * g->h * 4;
    unsigned char* px = (unsigned char*)malloc(n);
    if (!px) return NULL;
    memcpy(px, g->frames[idx].px, n);
    if (out_delay) *out_delay = g->frames[idx].delay;
    return px;
}

EXPORT void gif_free(void* p) { free(p); }

EXPORT void gif_close(void* handle) {
    Gif* g = (Gif*)handle;
    if (!g) return;
    for (int i = 0; i < g->count; i++) free(g->frames[i].px);
    free(g->frames);
    free(g->canvas);
    free(g->saved);
    free(g);
}

EXPORT int gif_is_gif(const char* data, int n) {
    return n >= 3 && memcmp(data, "GIF", 3) == 0;
}
