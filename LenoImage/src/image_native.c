// image_native.c —— LenoImage 的原生层（stb_image 解码 + stb_image_write 编码 + 常用像素操作）
//
// 口径（与 LenoImage 的 px 一致）：**BGRA8888**、紧凑排列（pitch = w*4）、无行对齐。
//   stb_image 返回 RGBA ⇒ 这里解码后交换 R/B；编码前再换回来。
//   draw 类函数收 R,G,B,A 逻辑序，内部写 B,G,R,A。
//
// 内存约定：
//   · im_decode / im_encode_* 返回 malloc 的缓冲，调用方必须 im_free
//   · 其余函数由 Leno 侧提供 src/dst 缓冲（ffi.malloc / ffi.read_bytes）
//   · 尺寸/长度出参：int*（Leno 侧用 ffi.read_int 读）
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#ifdef _WIN32
#define EXPORT __declspec(dllexport)
#else
#define EXPORT __attribute__((visibility("default")))
#endif

static void swap_rb(unsigned char* p, size_t n) {
    for (size_t i = 0; i + 3 < n; i += 4) {
        unsigned char r = p[i];
        p[i] = p[i + 2];
        p[i + 2] = r;
    }
}

EXPORT int im_version(void) { return 1; }

// 解码：任意 stb 支持的格式（PNG/JPEG/GIF/BMP/TGA/PSD/HDR…）→ BGRA
EXPORT void* im_decode(const char* data, int n, int* out_w, int* out_h) {
    int w = 0, h = 0, comp = 0;
    unsigned char* px = stbi_load_from_memory((const unsigned char*)data, n, &w, &h, &comp, 4);
    if (!px) return NULL;
    swap_rb(px, (size_t)w * (size_t)h * 4);
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    return px;
}

EXPORT void im_free(void* p) { if (p) stbi_image_free(p); }

EXPORT void* im_encode_png(const char* bgra, int w, int h, int* out_n) {
    size_t n = (size_t)w * (size_t)h * 4;
    unsigned char* tmp = (unsigned char*)malloc(n);
    if (!tmp) return NULL;
    memcpy(tmp, bgra, n);
    swap_rb(tmp, n);                       // BGRA → RGBA
    int len = 0;
    unsigned char* png = stbi_write_png_to_mem(tmp, w * 4, w, h, 4, &len);
    free(tmp);
    if (!png) return NULL;
    if (out_n) *out_n = len;
    return png;
}

typedef struct { unsigned char* buf; int len; int cap; } JpgSink;

static void jpg_write(void* ctx, void* data, int size) {
    JpgSink* s = (JpgSink*)ctx;
    if (s->len + size > s->cap) {
        int cap = s->cap ? s->cap : 16384;
        while (cap < s->len + size) cap *= 2;
        unsigned char* nb = (unsigned char*)realloc(s->buf, (size_t)cap);
        if (!nb) return;
        s->buf = nb;
        s->cap = cap;
    }
    memcpy(s->buf + s->len, data, (size_t)size);
    s->len += size;
}

EXPORT void* im_encode_jpeg(const char* bgra, int w, int h, int quality, int* out_n) {
    size_t n = (size_t)w * (size_t)h * 4;
    unsigned char* tmp = (unsigned char*)malloc(n);
    if (!tmp) return NULL;
    memcpy(tmp, bgra, n);
    swap_rb(tmp, n);
    JpgSink sink; sink.buf = NULL; sink.len = 0; sink.cap = 0;
    int ok = stbi_write_jpg_to_func(jpg_write, &sink, w, h, 4, tmp, quality);
    free(tmp);
    if (!ok || !sink.buf) { free(sink.buf); return NULL; }
    if (out_n) *out_n = sink.len;
    return sink.buf;
}

// ==================== 几何 ====================
EXPORT void im_resize(const char* src, int sw, int sh, unsigned char* dst, int dw, int dh, int bilinear) {
    const unsigned char* s = (const unsigned char*)src;
    for (int y = 0; y < dh; y++) {
        for (int x = 0; x < dw; x++) {
            int dx = (int)((long long)x * (sw - 1) / (dw > 1 ? dw - 1 : 1));
            int dy = (int)((long long)y * (sh - 1) / (dh > 1 ? dh - 1 : 1));
            if (!bilinear || dw == 1 || dh == 1) {
                memcpy(dst + ((size_t)y * dw + x) * 4, s + ((size_t)dy * sw + dx) * 4, 4);
            } else {
                double fx = (double)x * (sw - 1) / (dw - 1);
                double fy = (double)y * (sh - 1) / (dh - 1);
                int x0 = (int)fx, y0 = (int)fy;
                int x1 = x0 + 1 < sw ? x0 + 1 : x0;
                int y1 = y0 + 1 < sh ? y0 + 1 : y0;
                double tx = fx - x0, ty = fy - y0;
                for (int c = 0; c < 4; c++) {
                    double a = s[((size_t)y0 * sw + x0) * 4 + c];
                    double b = s[((size_t)y0 * sw + x1) * 4 + c];
                    double cc = s[((size_t)y1 * sw + x0) * 4 + c];
                    double d = s[((size_t)y1 * sw + x1) * 4 + c];
                    double v = (a * (1 - tx) + b * tx) * (1 - ty) + (cc * (1 - tx) + d * tx) * ty;
                    dst[((size_t)y * dw + x) * 4 + c] = (unsigned char)(v + 0.5);
                }
            }
        }
    }
}

EXPORT void im_crop(const char* src, int sw, int sh, int x, int y, int w, int h, unsigned char* dst) {
    const unsigned char* s = (const unsigned char*)src;
    for (int j = 0; j < h; j++) {
        int sy = y + j;
        if (sy < 0 || sy >= sh) continue;
        for (int i = 0; i < w; i++) {
            int sx = x + i;
            if (sx < 0 || sx >= sw) continue;
            memcpy(dst + ((size_t)j * w + i) * 4, s + ((size_t)sy * sw + sx) * 4, 4);
        }
    }
}

EXPORT void im_flip_h(const char* src, int w, int h, unsigned char* dst) {
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            memcpy(dst + ((size_t)y * w + x) * 4, src + ((size_t)y * w + (w - 1 - x)) * 4, 4);
}

EXPORT void im_flip_v(const char* src, int w, int h, unsigned char* dst) {
    for (int y = 0; y < h; y++)
        memcpy(dst + (size_t)y * w * 4, src + (size_t)(h - 1 - y) * w * 4, (size_t)w * 4);
}

// 90° 顺时针：宽高互换
EXPORT void im_rot90(const char* src, int w, int h, unsigned char* dst) {
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            memcpy(dst + ((size_t)x * h + (h - 1 - y)) * 4, src + ((size_t)y * w + x) * 4, 4);
}

EXPORT void im_rot180(const char* src, int w, int h, unsigned char* dst) {
    int n = w * h;
    for (int i = 0; i < n; i++)
        memcpy(dst + (size_t)(n - 1 - i) * 4, src + (size_t)i * 4, 4);
}

EXPORT void im_rot270(const char* src, int w, int h, unsigned char* dst) {
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            memcpy(dst + ((size_t)(w - 1 - x) * h + y) * 4, src + ((size_t)y * w + x) * 4, 4);
}

// ==================== 绘制 ====================
static void put(unsigned char* img, int w, int h, int x, int y, int r, int g, int b, int a) {
    if (x < 0 || y < 0 || x >= w || y >= h) return;
    unsigned char* p = img + ((size_t)y * w + x) * 4;
    if (a >= 255) { p[0] = (unsigned char)b; p[1] = (unsigned char)g; p[2] = (unsigned char)r; p[3] = 255; return; }
    if (a <= 0) return;
    int ia = 255 - a;
    p[0] = (unsigned char)((b * a + p[0] * ia) / 255);
    p[1] = (unsigned char)((g * a + p[1] * ia) / 255);
    p[2] = (unsigned char)((r * a + p[2] * ia) / 255);
    p[3] = (unsigned char)((a * 255 + p[3] * ia) / 255);
}

EXPORT void im_blit_alpha(const char* src, int sw, int sh, int sx, int sy, int cw, int ch,
                          unsigned char* dst, int dw, int dh, int dx, int dy) {
    for (int j = 0; j < ch; j++) {
        for (int i = 0; i < cw; i++) {
            int x = sx + i, y = sy + j;
            if (x < 0 || y < 0 || x >= sw || y >= sh) continue;
            const unsigned char* p = (const unsigned char*)src + ((size_t)y * sw + x) * 4;
            put(dst, dw, dh, dx + i, dy + j, p[2], p[1], p[0], p[3]);
        }
    }
}

EXPORT void im_blit_opaque(const char* src, int sw, int sh, unsigned char* dst, int dw, int dh, int dx, int dy) {
    for (int y = 0; y < sh; y++) {
        int ty = dy + y;
        if (ty < 0 || ty >= dh) continue;
        for (int x = 0; x < sw; x++) {
            int tx = dx + x;
            if (tx < 0 || tx >= dw) continue;
            memcpy(dst + ((size_t)ty * dw + tx) * 4, src + ((size_t)y * sw + x) * 4, 4);
        }
    }
}

EXPORT void im_fill_rect(unsigned char* img, int w, int h, int x0, int y0, int x1, int y1,
                         int r, int g, int b, int a) {
    if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
    if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
    for (int y = y0; y <= y1; y++)
        for (int x = x0; x <= x1; x++)
            put(img, w, h, x, y, r, g, b, a);
}

EXPORT void im_fill_circle(unsigned char* img, int w, int h, int cx, int cy, int rad,
                           int r, int g, int b, int a) {
    for (int y = -rad; y <= rad; y++)
        for (int x = -rad; x <= rad; x++)
            if (x * x + y * y <= rad * rad) put(img, w, h, cx + x, cy + y, r, g, b, a);
}

EXPORT void im_line(unsigned char* img, int w, int h, int x0, int y0, int x1, int y1,
                    int r, int g, int b, int a) {
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        put(img, w, h, x0, y0, r, g, b, a);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

EXPORT void im_to_gray(const char* src, int w, int h, unsigned char* dst) {
    int n = w * h;
    for (int i = 0; i < n; i++) {
        const unsigned char* p = (const unsigned char*)src + (size_t)i * 4;
        int v = (p[2] * 299 + p[1] * 587 + p[0] * 114) / 1000;   // BGR 顺序
        dst[i * 4 + 0] = (unsigned char)v;
        dst[i * 4 + 1] = (unsigned char)v;
        dst[i * 4 + 2] = (unsigned char)v;
        dst[i * 4 + 3] = p[3];
    }
}

EXPORT void im_invert(const char* src, int n4, unsigned char* dst) {
    for (int i = 0; i < n4; i++) {
        const unsigned char* p = (const unsigned char*)src + (size_t)i * 4;
        dst[i * 4 + 0] = (unsigned char)(255 - p[0]);
        dst[i * 4 + 1] = (unsigned char)(255 - p[1]);
        dst[i * 4 + 2] = (unsigned char)(255 - p[2]);
        dst[i * 4 + 3] = p[3];
    }
}

// ==================== WebP（运行时加载 libwebp，不引入编译期依赖）====================
// stb_image 没有 WebP；这里按需 LoadLibrary，找到就用 WebPDecodeBGRA（输出正好是 BGRA）。
// 找不到 ⇒ 返回 NULL，调用方报"不支持 WebP（缺 libwebp）"。
#if defined(_WIN32)
#include <windows.h>
static void* webp_try_load(void) {
    const char* names[] = {
        "libwebp-7.dll", "libwebp.dll",
        "build/leno_module/LenoSDL3/lib/win/libwebp-7.dll",
        "lib/win/libwebp-7.dll",
        "libwebp-7.dll",
        NULL
    };
    for (int i = 0; names[i]; i++) {
        HMODULE h = LoadLibraryA(names[i]);
        if (h) return (void*)h;
    }
    return NULL;
}
static void* webp_sym(void* h, const char* n) { return (void*)GetProcAddress((HMODULE)h, n); }
#else
#include <dlfcn.h>
static void* webp_try_load(void) {
    const char* names[] = { "libwebp.so.7", "libwebp.so", NULL };
    for (int i = 0; names[i]; i++) {
        void* h = dlopen(names[i], RTLD_LAZY);
        if (h) return h;
    }
    return NULL;
}
static void* webp_sym(void* h, const char* n) { return dlsym(h, n); }
#endif

typedef int (*webp_info_fn)(const unsigned char*, size_t, int*, int*);
typedef unsigned char* (*webp_dec_fn)(const unsigned char*, size_t, int*, int*);

EXPORT int im_is_webp(const char* data, int n) {
    return n >= 12 && memcmp(data, "RIFF", 4) == 0 && memcmp(data + 8, "WEBP", 4) == 0;
}

EXPORT void* im_decode_webp(const char* data, int n, int* out_w, int* out_h) {
    void* lib = webp_try_load();
    if (!lib) return NULL;
    webp_dec_fn dec = (webp_dec_fn)webp_sym(lib, "WebPDecodeBGRA");
    if (!dec) return NULL;
    int w = 0, h = 0;
    unsigned char* px = dec((const unsigned char*)data, (size_t)n, &w, &h);
    if (!px) return NULL;
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    return px;
}
