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

// ==================== WebP（libwebp 源码**编进本 DLL**，不依赖外部 libwebp-7.dll）====================
// 只用 libwebp 的**解码**子集（src/dec + src/dsp + src/utils，见 libwebp/）。
// 输出 WebPDecodeBGRA 正好是 BGRA，与 LenoImage 的 px 口径一致，无需交换。
#include "webp/decode.h"

EXPORT int im_is_webp(const char* data, int n) {
    return n >= 12 && memcmp(data, "RIFF", 4) == 0 && memcmp(data + 8, "WEBP", 4) == 0;
}

EXPORT void* im_decode_webp(const char* data, int n, int* out_w, int* out_h) {
    int w = 0, h = 0;
    unsigned char* px = WebPDecodeBGRA((const uint8_t*)data, (size_t)n, &w, &h);
    if (!px) return NULL;
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    return px;
}

// ==================== BMP 编码（32bpp BGRA，行序自下而上）====================
// 为什么补它：SDL3.saveBMP 以前转给 SDL3_image；去掉 SDL3_image 后需要自己写。
// BMP 头部 54 字节（BITMAPFILEHEADER 14 + BITMAPINFOHEADER 40），像素行 4 字节对齐。
EXPORT void* im_encode_bmp(const char* bgra, int w, int h, int* out_n) {
    int stride = w * 4;                       // 32bpp：天然 4 字节对齐
    int data = stride * h;
    int total = 54 + data;
    unsigned char* out = (unsigned char*)malloc((size_t)total);
    if (!out) return NULL;
    memset(out, 0, 54);
    out[0] = 'B'; out[1] = 'M';
    out[2] = (unsigned char)(total); out[3] = (unsigned char)(total >> 8);
    out[4] = (unsigned char)(total >> 16); out[5] = (unsigned char)(total >> 24);
    out[10] = 54;                             // 像素数据偏移
    out[14] = 40;                             // BITMAPINFOHEADER 大小
    out[18] = (unsigned char)(w); out[19] = (unsigned char)(w >> 8);
    out[20] = (unsigned char)(w >> 16); out[21] = (unsigned char)(w >> 24);
    out[22] = (unsigned char)(h); out[23] = (unsigned char)(h >> 8);
    out[24] = (unsigned char)(h >> 16); out[25] = (unsigned char)(h >> 24);
    out[26] = 1;                              // planes
    out[28] = 32;                             // bpp
    out[30] = 0;                              // BI_RGB
    out[34] = (unsigned char)(data); out[35] = (unsigned char)(data >> 8);
    out[36] = (unsigned char)(data >> 16); out[37] = (unsigned char)(data >> 24);
    for (int y = 0; y < h; y++) {
        memcpy(out + 54 + (size_t)(h - 1 - y) * stride,
               bgra + (size_t)y * stride, (size_t)stride);
    }
    if (out_n) *out_n = total;
    return out;
}

// ==================== 面积平均缩放（BOX）====================
// 缩小时把源矩形内所有像素求平均（缩略图比双线性更干净）；放大时退化为最近邻。
EXPORT void im_resize_box(const char* src, int sw, int sh, unsigned char* dst, int dw, int dh) {
    const unsigned char* s = (const unsigned char*)src;
    for (int y = 0; y < dh; y++) {
        int y0 = (int)((long long)y * sh / dh);
        int y1 = (int)((long long)(y + 1) * sh / dh);
        if (y1 <= y0) y1 = y0 + 1;
        if (y1 > sh) y1 = sh;
        for (int x = 0; x < dw; x++) {
            int x0 = (int)((long long)x * sw / dw);
            int x1 = (int)((long long)(x + 1) * sw / dw);
            if (x1 <= x0) x1 = x0 + 1;
            if (x1 > sw) x1 = sw;
            int cnt = (x1 - x0) * (y1 - y0);
            int r = 0, g = 0, b = 0, a = 0;
            for (int yy = y0; yy < y1; yy++) {
                for (int xx = x0; xx < x1; xx++) {
                    const unsigned char* p = s + ((size_t)yy * sw + xx) * 4;
                    b += p[0]; g += p[1]; r += p[2]; a += p[3];
                }
            }
            unsigned char* d = dst + ((size_t)y * dw + x) * 4;
            d[0] = (unsigned char)(b / cnt);
            d[1] = (unsigned char)(g / cnt);
            d[2] = (unsigned char)(r / cnt);
            d[3] = (unsigned char)(a / cnt);
        }
    }
}

// JPEG EXIF 方向交还 Leno 侧处理太麻烦：这里只暴露"是否需要转置"的读法
// （读 APP1 里的 0x0112 Orientation；读不到返回 1 = 正常）
EXPORT int im_jpeg_orientation(const char* data, int n) {
    const unsigned char* d = (const unsigned char*)data;
    if (n < 4 || d[0] != 0xFF || d[1] != 0xD8) return 1;
    int i = 2;
    while (i + 4 <= n) {
        if (d[i] != 0xFF) { i++; continue; }
        int m = d[i + 1];
        if (m == 0xD8 || m == 0x01) { i += 2; continue; }
        int len = (d[i + 2] << 8) | d[i + 3];
        if (len < 2) break;
        if (m == 0xE1 && i + 4 + 6 <= n) {
            const unsigned char* p = d + i + 4;
            if (len >= 8 && memcmp(p, "Exif\0\0", 6) == 0) {
                const unsigned char* t = p + 6;
                const unsigned char* end = d + i + 2 + len;
                if (t + 8 > end) return 1;
                int le = (t[0] == 'I');
                // TIFF 头：字节 2-3 是魔数 42，IFD 偏移在字节 4-7（此前误读 2-5 ⇒ 偏移永远是 42）
                int tiff = le
                    ? (t[4] | (t[5] << 8) | (t[6] << 16) | (t[7] << 24))
                    : ((t[4] << 24) | (t[5] << 16) | (t[6] << 8) | t[7]);
                const unsigned char* ifd = t + tiff;
                if (ifd + 2 > end) return 1;
                int cnt = le ? (ifd[0] | (ifd[1] << 8)) : ((ifd[0] << 8) | ifd[1]);
                const unsigned char* e = ifd + 2;
                for (int k = 0; k < cnt; k++, e += 12) {
                    if (e + 12 > end) break;
                    int tag = le ? (e[0] | (e[1] << 8)) : ((e[0] << 8) | e[1]);
                    if (tag == 0x0112) {
                        int v = le ? (e[8] | (e[9] << 8)) : ((e[8] << 8) | e[9]);
                        if (v >= 1 && v <= 8) return v;
                        return 1;
                    }
                }
            }
        }
        i += 2 + len;
        if (m == 0xDA) break;                 // SOS 之后是压缩数据
    }
    return 1;
}
