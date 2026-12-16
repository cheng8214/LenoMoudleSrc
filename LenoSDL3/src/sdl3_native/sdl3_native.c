// sdl3_native.c —— LenoSDL3 的 CPU 侧渲染辅助原生层
//
// 定位：**纯计算，不链接 SDL3、不碰任何 SDL 句柄**。只吃裸指针 + 标量，
//   把结果写进调用方给的缓冲区；纹理创建 / 上传 / SDL_RenderGeometry 提交
//   仍全部留在 sdl_renderer.leno 里。
//
// 为什么放独立 DLL 而不是改 SDL3 源码（2026-12-14 决定）：
//   · LenoMoudleSrc/LenoSDL3/src/sdl3 是**上游原样拷贝**（见 src/README.md），
//     改了就成了 fork，每次升 SDL3 要重放补丁；而且三端（win/linux/android）
//     都得重编，仓库里只有 Android 的构建脚本
//   · 新增公开符号要登记 SDL3 的 dynapi 表（src/dynapi/SDL_dynapi_procs.h），
//     而且用户拿官方 SDL3.dll 就会缺符号
//   · 这些算法（SDF 蒙版、顶点填充）不需要 SDL 内部状态，SDK 公开 API 足够；
//     沿用本仓既有 `image_native.dll` / `crypto_native.dll` 的模块自有原生库模式
//
// 与 Leno 版的关系：
//   · 数学口径以 `sdl_renderer.leno` 为准，**逐字节一致**（回归由
//     test/test_sdl3_native.leno 逐字节比对面量/顶点缓冲）
//   · Leno 那边的 float 是 double；只有写进顶点缓冲（SDL_Vertex 的 f32 字段）
//     和像素缓冲（u32）时才截断 —— 本文件照同一顺序做，所以结果字节相同
//   · 与 Leno 版不同的是**写法**：不做镜像/跳格/批量合并之类的性能取舍，
//     直接按完整公式跑；Leno 侧原来为性能拆开的调用（渐变逐行提交等）
//     可以在后续接入时换成 C 侧一次生成整段顶点
//
// 命名空间：导出符号一律 `l3_` 前缀，避免和 SDL3.dll 的 `SDL_*` 在 Linux
//   同进程加载时符号混淆。新增函数请同步 lib/sdl3_native.leno 的 clib 声明。

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define L3_EXPORT __declspec(dllexport)
#else
#define L3_EXPORT __attribute__((visibility("default")))
#endif

// SDL_Vertex：8 个 f32（x,y,r,g,b,a,u,v），共 32 字节
typedef struct {
    float x, y;
    float r, g, b, a;
    float u, v;
} L3Vtx;

L3_EXPORT int l3_version(void) { return 1; }

// ============================================================================
// 圆角矩形覆盖率蒙版（对应 sdl_renderer.leno 的 rrMask）
// ============================================================================

// 蒙版边长：2*M+2；描边环（lw > 0）额外各边留 1px 内边距（理由见 Leno 侧注释：
//   环的墨迹落在纹理边缘时会被光栅器整条丢掉，实测 r=20 的环右直边消失）
L3_EXPORT int l3_rr_mask_size(int M, int lw) {
    int pad = lw > 0 ? 1 : 0;
    return 2 * M + 2 + 2 * pad;
}

// 填满 N×N 的 RGBA8888 像素缓冲（N 由 l3_rr_mask_size 给出，像素格式与
//   Leno PixelBuffer 相同：u32 = (r<<24)|(g<<16)|(b<<8)|a，小端内存 = [A,B,G,R]）
// 透明区必须是 0xFFFFFF00（白 + alpha=0），不能是 0 —— 理由见 Leno 的 rrMask 注释：
//   非预乘 BLEND 下双线性采样会和黑透明色混色，AA 斜坡被二次衰减
L3_EXPORT void l3_rr_mask(unsigned char *out, int M, int lw) {
    int pad = lw > 0 ? 1 : 0;
    int N = 2 * M + 2 + 2 * pad;
    double c = (double)(M + 1 + pad);        // 圆心；N 恒为偶数 ⇒ 与 N/2 相等
    double fM = (double)M;
    double fLw = (double)lw;
    double o2 = (fM + 0.5) * (fM + 0.5);     // 圆外（外沿已 0）
    double i2 = (fM - 0.5) * (fM - 0.5);     // 实心区（外沿已满）
    double kFull = (fM - fLw + 0.5) * (fM - fLw + 0.5);   // 内沿已满
    double kHole = (fM - fLw - 0.5) * (fM - fLw - 0.5);   // 内孔（覆盖率 0）
    uint32_t *dst = (uint32_t *)out;
    for (int py = 0; py < N; py++) {
        double dy = fabs((double)py + 0.5 - c);
        double qy = dy - 1.0;
        if (qy < 0.0) qy = 0.0;
        double qy2 = qy * qy;
        uint32_t *row = dst + (size_t)py * (size_t)N;
        for (int px = 0; px < N; px++) {
            double dx = fabs((double)px + 0.5 - c);
            double qx = dx - 1.0;
            if (qx < 0.0) qx = 0.0;
            double dd2 = qx * qx + qy2;
            uint32_t col = 0xFFFFFF00u;
            if (dd2 < o2) {
                int full = (dd2 <= i2);
                int skip = 0;
                if (lw > 0) {
                    if (dd2 <= kHole) skip = 1;
                    if (dd2 < kFull) full = 0;
                }
                if (!skip) {
                    int a = 255;
                    if (!full) {
                        double dd = sqrt(dd2);
                        // 1px 线性覆盖率斜坡（解析式 AA）
                        double cov = 0.5 - (dd - fM);
                        if (cov < 0.0) cov = 0.0;
                        if (cov > 1.0) cov = 1.0;
                        if (lw > 0) {
                            // 内孔外侧覆盖率（内半径 = M - lw），两档相乘
                            double ci = 0.5 + (dd - (fM - fLw));
                            if (ci < 0.0) ci = 0.0;
                            if (ci > 1.0) ci = 1.0;
                            cov = cov * ci;
                        }
                        // 与 Leno 的 maths.roundi 同口径：llround（远离零）
                        a = (int)llround(cov * 255.0);
                    }
                    col = 0xFFFFFF00u | (uint32_t)(unsigned)a;
                }
            }
            row[px] = col;
        }
    }
}

// ============================================================================
// AA 线段剖面纹理（对应 lineTex）：W×H 个 RGBA8888 像素
// ============================================================================
L3_EXPORT void l3_line_tex(unsigned char *out, int W, int H) {
    uint32_t *dst = (uint32_t *)out;
    for (int yy = 0; yy < H; yy++) {
        for (int xx = 0; xx < W; xx++) {
            double d = ((double)xx + 0.5) / (double)W - 0.5;
            d = d * 2.0;
            if (d < 0.0) d = -d;
            double cov = 1.0 - d;
            if (cov < 0.0) cov = 0.0;
            int a = (int)llround(cov * 255.0);
            dst[yy * W + xx] = 0xFFFFFF00u | (uint32_t)(unsigned)a;
        }
    }
}

// ============================================================================
// PixelBuffer 的批量像素操作（对应 PixelBuffer.fill / fillSpan / fillRect）
// ============================================================================
L3_EXPORT void l3_pixel_fill(unsigned char *p, int w, int h, int r, int g, int b, int a) {
    if (r == 0 && g == 0 && b == 0 && a == 0) {
        memset(p, 0, (size_t)w * (size_t)h * 4u);
        return;
    }
    uint32_t col = ((uint32_t)r << 24) | ((uint32_t)g << 16) | ((uint32_t)b << 8) | (uint32_t)a;
    uint32_t *dst = (uint32_t *)p;
    int total = w * h;
    for (int i = 0; i < total; i++) dst[i] = col;
}

L3_EXPORT void l3_pixel_fill_span(unsigned char *p, int w, int h, int x, int y, int len,
                                  int r, int g, int b, int a) {
    if (len <= 0 || y < 0 || y >= h) return;
    int x1 = x + len;
    if (x < 0) x = 0;
    if (x1 > w) x1 = w;
    if (x1 <= x) return;
    uint32_t col = ((uint32_t)r << 24) | ((uint32_t)g << 16) | ((uint32_t)b << 8) | (uint32_t)a;
    uint32_t *row = (uint32_t *)p + (size_t)y * (size_t)w + (size_t)x;
    int n = x1 - x;
    for (int i = 0; i < n; i++) row[i] = col;
}

L3_EXPORT void l3_pixel_fill_rect(unsigned char *p, int w, int h, int x, int y, int bw, int bh,
                                  int r, int g, int b, int a) {
    if (bw <= 0 || bh <= 0) return;
    int x0 = x; if (x0 < 0) x0 = 0;
    int x1 = x + bw; if (x1 > w) x1 = w;
    int y0 = y; if (y0 < 0) y0 = 0;
    int y1 = y + bh; if (y1 > h) y1 = h;
    if (x1 <= x0 || y1 <= y0) return;
    uint32_t col = ((uint32_t)r << 24) | ((uint32_t)g << 16) | ((uint32_t)b << 8) | (uint32_t)a;
    int n = x1 - x0;
    for (int yy = y0; yy < y1; yy++) {
        uint32_t *row = (uint32_t *)p + (size_t)yy * (size_t)w + (size_t)x0;
        for (int i = 0; i < n; i++) row[i] = col;
    }
}

// ============================================================================
// AA 线段顶点（对应 pushAALine / edgeAA）
//   buf：调用方给的顶点缓冲；vn：当前已有顶点数；返回新的顶点数
//   每个顶点 8 个 f32（顺序 x,y,r,g,b,a,u,v；v = 0.25 落在剖面纹理第 1 行内）
// ============================================================================
static int push_aa_line_raw(L3Vtx *buf, int vn,
                            double x1, double y1, double x2, double y2,
                            double cr, double cg, double cb, double ca) {
    double dx = x2 - x1;
    double dy = y2 - y1;
    double len = sqrt(dx * dx + dy * dy);
    if (len <= 0.0001) return vn;
    double nx = -dy / len;      // 单位法线
    double ny = dx / len;
    // 6 个顶点：p1+n / p2+n / p2-n 与 p1+n / p2-n / p1-n（两个三角形）
    double px[6], py[6], uu[6];
    px[0] = x1 + nx; py[0] = y1 + ny; uu[0] = 0.0;
    px[1] = x2 + nx; py[1] = y2 + ny; uu[1] = 0.0;
    px[2] = x2 - nx; py[2] = y2 - ny; uu[2] = 1.0;
    px[3] = x1 + nx; py[3] = y1 + ny; uu[3] = 0.0;
    px[4] = x2 - nx; py[4] = y2 - ny; uu[4] = 1.0;
    px[5] = x1 - nx; py[5] = y1 - ny; uu[5] = 1.0;
    for (int k = 0; k < 6; k++) {
        L3Vtx *v = &buf[vn + k];
        v->x = (float)px[k];
        v->y = (float)py[k];
        v->r = (float)cr;
        v->g = (float)cg;
        v->b = (float)cb;
        v->a = (float)ca;
        v->u = (float)uu[k];
        v->v = 0.25f;
    }
    return vn + 6;
}

L3_EXPORT int l3_push_aa_line(unsigned char *buf, int vn,
                              double x1, double y1, double x2, double y2,
                              double cr, double cg, double cb, double ca) {
    return push_aa_line_raw((L3Vtx *)buf, vn, x1, y1, x2, y2, cr, cg, cb, ca);
}

// 一条边拆成 segs 段 → 往顶点缓冲追加（供 l3_edge_aa 与 l3_tri_fill 复用；同一套算术）
static int edge_aa_into(L3Vtx *out, int vn,
                        double x1, double y1, double x2, double y2,
                        double r1, double g1, double b1, double a1,
                        double r2, double g2, double b2, double a2, int segs) {
    if (segs <= 0) return vn;
    double dx = (x2 - x1) / (double)segs;
    double dy = (y2 - y1) / (double)segs;
    double dr = (r2 - r1) / (double)segs;
    double dg = (g2 - g1) / (double)segs;
    double db = (b2 - b1) / (double)segs;
    double da = (a2 - a1) / (double)segs;
    for (int i = 0; i < segs; i++) {
        double t0 = (double)i;
        double t1 = (double)(i + 1);
        double mr = r1 + dr * (t0 + t1) * 0.5;
        double mg = g1 + dg * (t0 + t1) * 0.5;
        double mb = b1 + db * (t0 + t1) * 0.5;
        double ma = a1 + da * (t0 + t1) * 0.5;
        vn = push_aa_line_raw(out, vn,
                              x1 + dx * t0, y1 + dy * t0,
                              x1 + dx * t1, y1 + dy * t1,
                              mr, mg, mb, ma);
    }
    return vn;
}

// 一条边拆成 segs 段（端点色线性插值，分段取中色）；返回新的顶点数
//   p[0..11] = x1,y1,x2,y2, r1,g1,b1,a1, r2,g2,b2,a2
//   ⚠ 参数打包成数组：Leno 的 clib 调用上限 12 个实参（FFI_MAX_ARGS），展开写是 15 个
L3_EXPORT int l3_edge_aa(unsigned char *buf, int vn, const double *p, int segs) {
    if (segs <= 0) return vn;
    return edge_aa_into((L3Vtx *)buf, vn,
                        p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7],
                        p[8], p[9], p[10], p[11], segs);
}

// ============================================================================
// 扇形（对应 fillPie）
// ============================================================================

// 分段数（0 = 不画：span <= 0）
L3_EXPORT int l3_pie_segs(double a0, double a1) {
    double span = a1 - a0;
    if (span >= 360.0) span = 359.999;
    if (span <= 0.0) return 0;
    int segs = (int)(span / 6.0);
    if (segs < 6) segs = 6;
    if (segs > 120) segs = 120;
    return segs;
}

// 扇体：segs*3 个顶点；soft != 0 时扇体内缩 0.5px 给 AA 边带让位
L3_EXPORT int l3_pie_body(unsigned char *out, double cx, double cy, double r,
                          double a0, double a1,
                          int cr, int cg, int cb, int ca, int soft) {
    double span = a1 - a0;
    if (span >= 360.0) span = 359.999;
    if (span <= 0.0) return 0;
    double fr = (double)cr / 255.0;
    double fg = (double)cg / 255.0;
    double fb = (double)cb / 255.0;
    double fa = (double)ca / 255.0;
    double rf = soft ? r - 0.5 : r;
    int segs = (int)(span / 6.0);
    if (segs < 6) segs = 6;
    if (segs > 120) segs = 120;
    double d2r = 3.14159265 / 180.0;
    L3Vtx *v = (L3Vtx *)out;
    for (int i = 0; i < segs; i++) {
        double p1 = a0 + span * (double)i / (double)segs;
        double p2 = a0 + span * (double)(i + 1) / (double)segs;
        L3Vtx *v0 = &v[i * 3];
        L3Vtx *v1 = &v[i * 3 + 1];
        L3Vtx *v2 = &v[i * 3 + 2];
        v0->x = (float)cx; v0->y = (float)cy;
        v0->r = (float)fr; v0->g = (float)fg; v0->b = (float)fb; v0->a = (float)fa;
        v1->x = (float)(cx + rf * cos(p1 * d2r));
        v1->y = (float)(cy + rf * sin(p1 * d2r));
        v1->r = (float)fr; v1->g = (float)fg; v1->b = (float)fb; v1->a = (float)fa;
        v2->x = (float)(cx + rf * cos(p2 * d2r));
        v2->y = (float)(cy + rf * sin(p2 * d2r));
        v2->r = (float)fr; v2->g = (float)fg; v2->b = (float)fb; v2->a = (float)fa;
    }
    return segs * 3;
}

// 扇边 AA：弧 segs 段 + 起始半径 1 段；soft == 0 返回 0
L3_EXPORT int l3_pie_rim(unsigned char *out, double cx, double cy, double r,
                         double a0, double a1,
                         int cr, int cg, int cb, int ca, int soft) {
    if (!soft) return 0;
    double span = a1 - a0;
    if (span >= 360.0) span = 359.999;
    if (span <= 0.0) return 0;
    double fr = (double)cr / 255.0;
    double fg = (double)cg / 255.0;
    double fb = (double)cb / 255.0;
    double fa = (double)ca / 255.0;
    double rf = r - 0.5;
    int segs = (int)(span / 6.0);
    if (segs < 6) segs = 6;
    if (segs > 120) segs = 120;
    double d2r = 3.14159265 / 180.0;
    L3Vtx *v = (L3Vtx *)out;
    int vn = 0;
    for (int i = 0; i < segs; i++) {
        double p1 = a0 + span * (double)i / (double)segs;
        double p2 = a0 + span * (double)(i + 1) / (double)segs;
        vn = push_aa_line_raw(v, vn,
                              cx + rf * cos(p1 * d2r), cy + rf * sin(p1 * d2r),
                              cx + rf * cos(p2 * d2r), cy + rf * sin(p2 * d2r),
                              fr, fg, fb, fa);
    }
    vn = push_aa_line_raw(v, vn, cx, cy,
                          cx + rf * cos(a0 * d2r), cy + rf * sin(a0 * d2r),
                          fr, fg, fb, fa);
    return vn;
}

// ============================================================================
// 九宫格蒙版顶点（对应 emitMask9）：恒 36 个顶点（9 块 × 4 顶点）
//   cr/cg/cb/ca 是当前绘制色（Leno 侧 getColorFloat 的原样值）
// ============================================================================
L3_EXPORT int l3_mask9_verts(unsigned char *out, int M,
                             double x, double y, double w, double h,
                             double r, double corner,
                             double cr, double cg, double cb, double ca) {
    int N = 2 * M + 2;
    double inv = 1.0 / (double)N;
    double ox = x + r - corner;
    double oy = y + r - corner;
    double midW = w - 2.0 * r;
    double midH = h - 2.0 * r;
    L3Vtx *verts = (L3Vtx *)out;
    int vn = 0;
    for (int cc = 0; cc <= 2; cc++) {
        double sx = 0.0;
        double sw2 = (double)M;
        if (cc == 1) { sx = (double)M; sw2 = 2.0; }
        if (cc == 2) { sx = (double)(M + 2); }
        double dx = ox;
        double dw2 = corner;
        if (cc == 1) { dx = x + r; dw2 = midW; }
        if (cc == 2) { dx = x + w - r; }
        for (int rr = 0; rr <= 2; rr++) {
            double sy = 0.0;
            double sh2 = (double)M;
            if (rr == 1) { sy = (double)M; sh2 = 2.0; }
            if (rr == 2) { sy = (double)(M + 2); }
            double dy = oy;
            double dh2 = corner;
            if (rr == 1) { dy = y + r; dh2 = midH; }
            if (rr == 2) { dy = y + h - r; }
            // 退化块压成 0 而不是跳过：索引表按「第 q 块 = 顶点 4q..4q+3」固定映射
            if (dw2 <= 0.0) dw2 = 0.0;
            if (dh2 <= 0.0) dh2 = 0.0;
            double u0 = sx * inv;
            double u1 = (sx + sw2) * inv;
            double v0 = sy * inv;
            double v1 = (sy + sh2) * inv;
            L3Vtx *a = &verts[vn];
            a[0].x = (float)dx;          a[0].y = (float)dy;
            a[0].u = (float)u0;          a[0].v = (float)v0;
            a[1].x = (float)(dx + dw2);  a[1].y = (float)dy;
            a[1].u = (float)u1;          a[1].v = (float)v0;
            a[2].x = (float)(dx + dw2);  a[2].y = (float)(dy + dh2);
            a[2].u = (float)u1;          a[2].v = (float)v1;
            a[3].x = (float)dx;          a[3].y = (float)(dy + dh2);
            a[3].u = (float)u0;          a[3].v = (float)v1;
            for (int k = 0; k < 4; k++) {
                a[k].r = (float)cr;
                a[k].g = (float)cg;
                a[k].b = (float)cb;
                a[k].a = (float)ca;
            }
            vn += 4;
        }
    }
    return vn;
}

// ============================================================================
// 文字批处理顶点/索引（对应 flushTexBatch 的填充循环）
//   entries：连续的条目（每条 9 个 f32：dx,dy,dw,dh,alpha,u0,v0,u1,v1）
//   verts  ：count*4 个 L3Vtx（128 字节/条）；idx：count*6 个 i32（24 字节/条）
// ============================================================================
L3_EXPORT void l3_tex_batch_verts(unsigned char *vertsBuf, unsigned char *idxBuf,
                                  const unsigned char *entriesBuf, int count) {
    L3Vtx *v = (L3Vtx *)vertsBuf;
    int *idx = (int *)idxBuf;
    const float *e = (const float *)entriesBuf;
    for (int k = 0; k < count; k++) {
        const float *t = e + (size_t)k * 9u;
        float dx = t[0], dy = t[1], dw = t[2], dh = t[3], alpha = t[4];
        float eu0 = t[5], ev0 = t[6], eu1 = t[7], ev1 = t[8];
        int vi = k * 4;
        L3Vtx *q = &v[vi];
        q[0].x = dx;      q[0].y = dy;      q[0].r = 1.0f; q[0].g = 1.0f; q[0].b = 1.0f; q[0].a = alpha; q[0].u = eu0; q[0].v = ev0;
        q[1].x = dx + dw; q[1].y = dy;      q[1].r = 1.0f; q[1].g = 1.0f; q[1].b = 1.0f; q[1].a = alpha; q[1].u = eu1; q[1].v = ev0;
        q[2].x = dx + dw; q[2].y = dy + dh; q[2].r = 1.0f; q[2].g = 1.0f; q[2].b = 1.0f; q[2].a = alpha; q[2].u = eu1; q[2].v = ev1;
        q[3].x = dx;      q[3].y = dy + dh; q[3].r = 1.0f; q[3].g = 1.0f; q[3].b = 1.0f; q[3].a = alpha; q[3].u = eu0; q[3].v = ev1;
        int ioff = k * 6;
        idx[ioff + 0] = vi;
        idx[ioff + 1] = vi + 1;
        idx[ioff + 2] = vi + 2;
        idx[ioff + 3] = vi;
        idx[ioff + 4] = vi + 2;
        idx[ioff + 5] = vi + 3;
    }
}

// ============================================================================
// 圆角线性渐变（对应 fillGradientRoundedRect）
//   与 Leno 版的区别：Leno 是**逐行**分配 6 顶点 + 调一次 SDL_RenderGeometry
//   （高度 200 ⇒ 200 次分配 + 200 次提交）；C 版一次把全部行的四边形都写进
//   调用方缓冲（每行 6 顶点 = 192 字节），Leno 侧只做**一次** SDL_RenderGeometry。
//   顶点顺序、颜色插值（_mixC 的整数截断 + _rgbaF）与 Leno 逐字节一致。
//   返回四边形数；返回 -1 表示缓冲不够（max_quads 应 >= (int)(h/step)+2）
// ============================================================================

// 两色线性插值（与 Leno _mixC 同口径：0..1 夹取，通道 int 截断）
static uint32_t mix_color(uint32_t a, uint32_t b, double t) {
    if (t < 0.0) t = 0.0;
    if (t > 1.0) t = 1.0;
    int ar = (int)((a >> 16) & 0xFFu);
    int ag = (int)((a >> 8) & 0xFFu);
    int ab = (int)(a & 0xFFu);
    int aa = (int)((a >> 24) & 0xFFu);
    int br = (int)((b >> 16) & 0xFFu);
    int bg = (int)((b >> 8) & 0xFFu);
    int bb = (int)(b & 0xFFu);
    int ba = (int)((b >> 24) & 0xFFu);
    int rr = (int)((double)ar + ((double)br - (double)ar) * t);
    int gg = (int)((double)ag + ((double)bg - (double)ag) * t);
    int bl = (int)((double)ab + ((double)bb - (double)ab) * t);
    int al = (int)((double)aa + ((double)ba - (double)aa) * t);
    return ((uint32_t)al << 24) | ((uint32_t)rr << 16) | ((uint32_t)gg << 8) | (uint32_t)bl;
}

// 颜色 → 0..1 浮点分量（alpha 乘 alpha_scale，与 Leno _rgbaF 同口径）
static void rgba_f(uint32_t c, double alpha_scale,
                   double *r, double *g, double *b, double *a) {
    int aa = (int)((c >> 24) & 0xFFu);
    int rr = (int)((c >> 16) & 0xFFu);
    int gg = (int)((c >> 8) & 0xFFu);
    int bb = (int)(c & 0xFFu);
    if (alpha_scale < 1.0) aa = (int)((double)aa * alpha_scale);
    *r = (double)rr / 255.0;
    *g = (double)gg / 255.0;
    *b = (double)bb / 255.0;
    *a = (double)aa / 255.0;
}

L3_EXPORT int l3_grad_rounded_quads(unsigned char *out, int max_quads,
                                    double x, double y, double w, double h,
                                    double rad, uint32_t c1, uint32_t c2,
                                    int dir, double alpha_scale) {
    if (w <= 0.0 || h <= 0.0) return 0;
    if (rad > w * 0.5) rad = w * 0.5;
    if (rad > h * 0.5) rad = h * 0.5;
    if (rad <= 0.5) return 0;        // 调用方自行退回 fillGradientRect
    // 行高：矮控件逐像素；高控件 2px（与 Leno 一致；C 侧单次提交，保留它是为了像素一致）
    double step = 1.0;
    if (h > 200.0) step = 2.0;
    double yy = y;
    L3Vtx *v = (L3Vtx *)out;
    int qn = 0;
    while (yy < y + h) {
        if (qn >= max_quads) return -1;
        double hh = step;
        if (yy + hh > y + h) hh = y + h - yy;
        double inset = 0.0;
        double mid = yy + hh * 0.5;
        if (mid < y + rad) {
            double d = (y + rad) - mid;
            double qv = rad * rad - d * d;
            if (qv < 0.0) qv = 0.0;
            inset = rad - sqrt(qv);
        } else if (mid > y + h - rad) {
            double d2 = mid - (y + h - rad);
            double q2 = rad * rad - d2 * d2;
            if (q2 < 0.0) q2 = 0.0;
            inset = rad - sqrt(q2);
        }
        if (inset < 0.0) inset = 0.0;
        double rx = x + inset;
        double rw = w - 2.0 * inset;
        if (rw > 0.5) {
            double t0 = (yy - y) / h;
            double t1 = (yy + hh - y) / h;
            if (t1 > 1.0) t1 = 1.0;
            uint32_t mc1, mc2;
            int d = dir;
            if (dir == 1) {
                double lt = (rx - x) / w;
                double rt = (rx + rw - x) / w;
                mc1 = mix_color(c1, c2, lt);
                mc2 = mix_color(c1, c2, rt);
                d = 1;
            } else {
                mc1 = mix_color(c1, c2, t0);
                mc2 = mix_color(c1, c2, t1);
                d = 0;
            }
            double r1, g1, b1, a1, r2, g2, b2, a2;
            rgba_f(mc1, alpha_scale, &r1, &g1, &b1, &a1);
            rgba_f(mc2, alpha_scale, &r2, &g2, &b2, &a2);
            double x2 = rx + rw;
            double y2 = yy + hh;
            L3Vtx *q = &v[qn * 6];
            // 6 顶点：① 左上、② 右上、③ 右下、④ 左上、⑤ 右下、⑥ 左下；uv 全 0
            float xs[6] = { (float)rx, (float)x2, (float)x2, (float)rx, (float)x2, (float)rx };
            float ys[6] = { (float)yy, (float)yy, (float)y2, (float)yy, (float)y2, (float)y2 };
            for (int k = 0; k < 6; k++) {
                q[k].x = xs[k];
                q[k].y = ys[k];
                q[k].u = 0.0f;
                q[k].v = 0.0f;
            }
            // 颜色分配（与 Leno 相同：dir=1 左列 c1 右列 c2；dir=0 上排 c1 下排 c2）
            int leftC1[3] = { 0, 3, 5 };
            int rightC2[3] = { 1, 2, 4 };
            int topC1[3] = { 0, 1, 3 };
            int bottomC2[3] = { 2, 4, 5 };
            if (d == 1) {
                for (int k = 0; k < 3; k++) {
                    L3Vtx *p = &q[leftC1[k]];
                    p->r = (float)r1; p->g = (float)g1; p->b = (float)b1; p->a = (float)a1;
                    L3Vtx *p2 = &q[rightC2[k]];
                    p2->r = (float)r2; p2->g = (float)g2; p2->b = (float)b2; p2->a = (float)a2;
                }
            } else {
                for (int k = 0; k < 3; k++) {
                    L3Vtx *p = &q[topC1[k]];
                    p->r = (float)r1; p->g = (float)g1; p->b = (float)b1; p->a = (float)a1;
                    L3Vtx *p2 = &q[bottomC2[k]];
                    p2->r = (float)r2; p2->g = (float)g2; p2->b = (float)b2; p2->a = (float)a2;
                }
            }
            qn++;
        }
        yy += step;
    }
    return qn;
}

// ============================================================================
// AA 线段批处理（对应 flushBatches 的连续斜线段循环）
//   lines[4*count] f32 = x1,y1,x2,y2 ...；从 start 起消费连续满足 lineAA 的线段
//   （abs(dy)<0.01 或 abs(dx)<0.01 视为轴对齐 ⇒ 留给 SDL_RenderLine，与原口径一致）
//   每条 6 顶点（8 f32）写进 out；返回消费条数（写出顶点数 = 返回值*6）
// ============================================================================
static int line_aa_ok(double x1, double y1, double x2, double y2) {
    double ex = 0.01;
    if ((y2 - y1) < ex && (y1 - y2) < ex) return 0;   // 横线
    if ((x2 - x1) < ex && (x1 - x2) < ex) return 0;   // 竖线
    return 1;
}

L3_EXPORT int l3_aa_lines_run(unsigned char *out, const float *lines,
                              int start, int count, double cr, double cg, double cb, double ca) {
    if (start < 0) start = 0;
    if (count < 0) count = 0;
    int i = start;
    L3Vtx *v = (L3Vtx *)out;
    int vn = 0;
    while (i < count) {
        const float *t = lines + (size_t)i * 4u;
        double x1 = (double)t[0];
        double y1 = (double)t[1];
        double x2 = (double)t[2];
        double y2 = (double)t[3];
        if (!line_aa_ok(x1, y1, x2, y2)) break;
        vn = push_aa_line_raw(v, vn, x1, y1, x2, y2, cr, cg, cb, ca);
        i++;
    }
    return i - start;
}

// ============================================================================
// 三角形 AA 填充（对应 triFillAA：主体 3 顶点 + 三条内缩边 AA 带）
//   p[0..17] = x0,y0,x1,y1,x2,y2, r0,g0,b0,a0, r1,g1,b1,a1, r2,g2,b2,a2
//   bodyOut：3 顶点（96 字节）；rimOut：最多 24*3*6=432 顶点（13824 字节）
//   blendOk：调用方 bxBlend == BLEND（非 BLEND 不做 AA 边带，与原逻辑一致）
//   返回主体顶点数（0 = 退化不画）；边带顶点数写进 *rimCount
// ============================================================================
L3_EXPORT int l3_tri_fill(unsigned char *bodyOut, unsigned char *rimOut,
                          const double *p, int blendOk, int grad, int *rimCount) {
    *rimCount = 0;
    double x0 = p[0], y0 = p[1], x1 = p[2], y1 = p[3], x2 = p[4], y2 = p[5];
    double r0 = p[6], g0 = p[7], b0 = p[8], a0 = p[9];
    double r1 = p[10], g1 = p[11], b1 = p[12], a1 = p[13];
    double r2 = p[14], g2 = p[15], b2 = p[16], a2 = p[17];
    // 内心 = (a·A + b·B + c·C)/(a+b+c)（a/b/c 是对边长度）；内切圆半径 = 2·面积 / 周长
    double la = sqrt((x2 - x1) * (x2 - x1) + (y2 - y1) * (y2 - y1));
    double lb = sqrt((x0 - x2) * (x0 - x2) + (y0 - y2) * (y0 - y2));
    double lc = sqrt((x1 - x0) * (x1 - x0) + (y1 - y0) * (y1 - y0));
    double per = la + lb + lc;
    if (per <= 0.0) return 0;
    double ix = (la * x0 + lb * x1 + lc * x2) / per;
    double iy = (la * y0 + lb * y1 + lc * y2) / per;
    double rin = fabs((x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0)) / per;
    // 2026-12-16：原阈值 rin > 4.0 让小三角（TreeView/ComboBox/Menu 的 size=5 箭头，rin≈3.1）
    //   完全不做 AA ⇒ 用户在浅色底上看到明显锯齿。现放开到 rin > 0.75（内缩 0.5px 后仍留主体；
    //   更小的退化三角内缩会把主体缩没 ⇒ 仍保持硬边）。
    int soft = blendOk && rin > 0.75;
    double k = soft ? (rin - 0.5) / rin : 1.0;
    double sx0 = ix + (x0 - ix) * k, sy0 = iy + (y0 - iy) * k;
    double sx1 = ix + (x1 - ix) * k, sy1 = iy + (y1 - iy) * k;
    double sx2 = ix + (x2 - ix) * k, sy2 = iy + (y2 - iy) * k;
    L3Vtx *bv = (L3Vtx *)bodyOut;
    bv[0].u = 0.0f; bv[0].v = 0.0f;
    bv[1].u = 0.0f; bv[1].v = 0.0f;
    bv[2].u = 0.0f; bv[2].v = 0.0f;
    bv[0].x = (float)sx0; bv[0].y = (float)sy0;
    bv[0].r = (float)r0; bv[0].g = (float)g0; bv[0].b = (float)b0; bv[0].a = (float)a0;
    bv[1].x = (float)sx1; bv[1].y = (float)sy1;
    bv[1].r = (float)r1; bv[1].g = (float)g1; bv[1].b = (float)b1; bv[1].a = (float)a1;
    bv[2].x = (float)sx2; bv[2].y = (float)sy2;
    bv[2].r = (float)r2; bv[2].g = (float)g2; bv[2].b = (float)b2; bv[2].a = (float)a2;
    if (!soft) return 3;
    int segPer = 1;
    if (grad) {
        double longest = la;
        if (lb > longest) longest = lb;
        if (lc > longest) longest = lc;
        segPer = (int)(longest / 6.0);
        if (segPer < 4) segPer = 4;
        if (segPer > 24) segPer = 24;
    }
    L3Vtx *rv = (L3Vtx *)rimOut;
    int vn = 0;
    vn = edge_aa_into(rv, vn, sx0, sy0, sx1, sy1, r0, g0, b0, a0, r1, g1, b1, a1, segPer);
    vn = edge_aa_into(rv, vn, sx1, sy1, sx2, sy2, r1, g1, b1, a1, r2, g2, b2, a2, segPer);
    vn = edge_aa_into(rv, vn, sx2, sy2, sx0, sy0, r2, g2, b2, a2, r0, g0, b0, a0, segPer);
    *rimCount = vn;
    return 3;
}

// ============================================================================
// 线性渐变矩形（对应 fillGradientRect）：写 6 个顶点到 out（192 字节）
//   dir = 0 竖向（c1 在上、c2 在下）；dir = 1 横向（c1 在左、c2 在右）
// ============================================================================
L3_EXPORT void l3_grad_rect_verts(unsigned char *out,
                                  double x, double y, double w, double h,
                                  uint32_t c1, uint32_t c2, int dir, double alpha_scale) {
    L3Vtx *v = (L3Vtx *)out;
    double r1, g1, b1, a1, r2, g2, b2, a2;
    rgba_f(c1, alpha_scale, &r1, &g1, &b1, &a1);
    rgba_f(c2, alpha_scale, &r2, &g2, &b2, &a2);
    double x2 = x + w;
    double y2 = y + h;
    // ① 左上、② 右上、③ 右下、④ 左上、⑤ 右下、⑥ 左下（两个三角形 = 6 顶点）
    float xs[6] = { (float)x, (float)x2, (float)x2, (float)x, (float)x2, (float)x };
    float ys[6] = { (float)y, (float)y, (float)y2, (float)y, (float)y2, (float)y2 };
    for (int k = 0; k < 6; k++) {
        v[k].x = xs[k];
        v[k].y = ys[k];
        v[k].u = 0.0f;
        v[k].v = 0.0f;
    }
    if (dir == 1) {
        // 横向：左列 c1、右列 c2 ⇒ 左列 0,3,5；右列 1,2,4
        int lc1[3] = { 0, 3, 5 };
        int rc2[3] = { 1, 2, 4 };
        for (int k = 0; k < 3; k++) {
            L3Vtx *p1 = &v[lc1[k]];
            p1->r = (float)r1; p1->g = (float)g1; p1->b = (float)b1; p1->a = (float)a1;
            L3Vtx *p2 = &v[rc2[k]];
            p2->r = (float)r2; p2->g = (float)g2; p2->b = (float)b2; p2->a = (float)a2;
        }
    } else {
        // 竖向：上排 c1、下排 c2 ⇒ 上排 0,1,3；下排 2,4,5
        int tc1[3] = { 0, 1, 3 };
        int bc2[3] = { 2, 4, 5 };
        for (int k = 0; k < 3; k++) {
            L3Vtx *p1 = &v[tc1[k]];
            p1->r = (float)r1; p1->g = (float)g1; p1->b = (float)b1; p1->a = (float)a1;
            L3Vtx *p2 = &v[bc2[k]];
            p2->r = (float)r2; p2->g = (float)g2; p2->b = (float)b2; p2->a = (float)a2;
        }
    }
}

// ============================================================================
// 裁剪交集（对应 pushClipRect 的 SDL_Rect 求交）：cur/rect/out 都是 4 个 i32 (x,y,w,h)
//   返回 0 = 交集与 cur 完全一致（不写 out）；1 = 收紧（已写 out）
// ============================================================================
L3_EXPORT int l3_clip_intersect(const int *cur, const int *rect, int *out) {
    int cx = cur[0], cy = cur[1], cw = cur[2], ch = cur[3];
    int rx = rect[0], ry = rect[1], rw = rect[2], rh = rect[3];
    int ix = rx > cx ? rx : cx;
    int iy = ry > cy ? ry : cy;
    int ix2 = rx + rw;
    if (ix2 > cx + cw) ix2 = cx + cw;
    int iy2 = ry + rh;
    if (iy2 > cy + ch) iy2 = cy + ch;
    int iw = ix2 - ix;
    if (iw < 0) iw = 0;
    int ih = iy2 - iy;
    if (ih < 0) ih = 0;
    if (ix == cx && iy == cy && iw == cw && ih == ch) return 0;
    out[0] = ix; out[1] = iy; out[2] = iw; out[3] = ih;
    return 1;
}

// ============================================================================
// 圆角回退几何（fillRoundedGeom / drawRoundedGeom）
//   只在 r>256 / 非 BLEND 等回退路径使用（主路径是 SDF 蒙版）；顶点/折线生成
//   同样下沉，让 sdl_renderer.leno 不再保留任何 Leno 顶点循环
// ============================================================================

// 四角三角扇顶点（无 AA 回退）；返回顶点数（4*3*segs）
L3_EXPORT int l3_rr_fan_verts(unsigned char *out, double x, double y, double w, double h,
                              double r, double cr, double cg, double cb, double ca) {
    if (r <= 0.0) return 0;
    if (r > w * 0.5) r = w * 0.5;
    if (r > h * 0.5) r = h * 0.5;
    int segs = 16;
    if (r > 32.0) segs = 32;
    if (r > 64.0) segs = 48;
    double fr = r + 0.5;                 // 外扩 0.5px 消除与边框线的亚像素缝隙
    double half_pi = 1.57079633;
    int v_per_corner = 3 * segs;
    L3Vtx *verts = (L3Vtx *)out;
    for (int ci = 0; ci <= 3; ci++) {
        double cx = 0.0, cy = 0.0, sa = 0.0;
        switch (ci) {
            case 0: cx = x + r;          cy = y + r;          sa = half_pi * 2.0; break;  // 左上 π→3π/2
            case 1: cx = x + w - r;      cy = y + r;          sa = half_pi * 3.0; break;  // 右上 3π/2→2π
            case 2: cx = x + w - r;      cy = y + h - r;      sa = 0.0;           break;  // 右下 0→π/2
            case 3: cx = x + r;          cy = y + h - r;      sa = half_pi;        break;  // 左下 π/2→π
        }
        double step = half_pi / (double)segs;
        for (int i = 0; i < segs; i++) {
            double a1 = sa + step * (double)i;
            double a2 = sa + step * (double)(i + 1);
            int vi = ci * v_per_corner + i * 3;
            verts[vi].x = (float)cx; verts[vi].y = (float)cy;
            verts[vi].r = (float)cr; verts[vi].g = (float)cg;
            verts[vi].b = (float)cb; verts[vi].a = (float)ca;
            verts[vi].u = 0.0f; verts[vi].v = 0.0f;
            verts[vi + 1].x = (float)(cx + fr * cos(a1));
            verts[vi + 1].y = (float)(cy + fr * sin(a1));
            verts[vi + 1].r = (float)cr; verts[vi + 1].g = (float)cg;
            verts[vi + 1].b = (float)cb; verts[vi + 1].a = (float)ca;
            verts[vi + 1].u = 0.0f; verts[vi + 1].v = 0.0f;
            verts[vi + 2].x = (float)(cx + fr * cos(a2));
            verts[vi + 2].y = (float)(cy + fr * sin(a2));
            verts[vi + 2].r = (float)cr; verts[vi + 2].g = (float)cg;
            verts[vi + 2].b = (float)cb; verts[vi + 2].a = (float)ca;
            verts[vi + 2].u = 0.0f; verts[vi + 2].v = 0.0f;
        }
    }
    return 4 * v_per_corner;
}

// 1px 圆角折线点列（无 AA 回退，SDL_RenderLines 口径：每点 2 个 f32 = 8 字节）
//   四角各 (segs+1) 点 + 1 个闭合左直边点；返回点数 total
L3_EXPORT int l3_rr_ring_pts(unsigned char *out, double x, double y,
                             double w, double h, double r) {
    if (r <= 0.0) return 0;
    if (r > w * 0.5) r = w * 0.5;
    if (r > h * 0.5) r = h * 0.5;
    int segs = 16;
    if (r > 32.0) segs = 32;
    if (r > 64.0) segs = 64;
    int pts = segs + 1;
    int total = 4 * pts + 1;
    double half_pi = 1.57079633;
    float *buf = (float *)out;
    for (int ci = 0; ci <= 3; ci++) {
        double cx = 0.0, cy = 0.0, sa = 0.0;
        switch (ci) {
            case 0: cx = x + r;          cy = y + r;          sa = half_pi * 2.0; break;
            case 1: cx = x + w - r;      cy = y + r;          sa = half_pi * 3.0; break;
            case 2: cx = x + w - r;      cy = y + h - r;      sa = 0.0;           break;
            case 3: cx = x + r;          cy = y + h - r;      sa = half_pi;        break;
        }
        double step = half_pi / (double)segs;
        for (int i = 0; i <= segs; i++) {
            double a = sa + step * (double)i;
            int off = (ci * pts + i) * 2;
            buf[off]     = (float)(cx + r * cos(a));
            buf[off + 1] = (float)(cy + r * sin(a));
        }
    }
    // 闭合左直边：左下弧终点 (x, y+h-r) → 左上弧起点 (x, y+r)
    int last = (4 * pts) * 2;
    buf[last]     = (float)x;
    buf[last + 1] = (float)(y + r);
    return total;
}

// ============================================================================
// 编辑器文本工具（sdl_edit / sdl_edit_text，2026-12-16 第四批）
// ============================================================================

// 行首空白（空格/Tab）长度 —— 返回字节数（空白全是 1 字节 ASCII，等价字符数）
L3_EXPORT int l3_leading_ws(const char *s, int n) {
    int i = 0;
    while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
    return i;
}

// ---- 非 ASCII 码点宽度表（Font.charWidth 与 wrap_line 共用）----
// 开放寻址哈希表：cp -> double width（missing 返回 -1.0；宽度不可能为负）
typedef struct { int cp; double w; } L3Cpw;
typedef struct { int cap; int cnt; L3Cpw *a; } L3CpwTable;

static unsigned int l3_cpw_hash(int cp) {
    return (unsigned int)cp * 2654435761u;
}

static int l3_cpw_slot(L3CpwTable *t, int cp, int *found) {
    unsigned int m = (unsigned int)t->cap - 1u;
    unsigned int idx = l3_cpw_hash(cp) & m;
    for (;;) {
        int k = t->a[idx].cp;
        if (k == cp) { *found = 1; return (int)idx; }
        if (k < 0) { *found = 0; return (int)idx; }
        idx = (idx + 1u) & m;
    }
}

static void l3_cpw_insert_raw(L3CpwTable *t, int cp, double w) {
    unsigned int m = (unsigned int)t->cap - 1u;
    unsigned int idx = l3_cpw_hash(cp) & m;
    while (t->a[idx].cp >= 0) idx = (idx + 1u) & m;
    t->a[idx].cp = cp;
    t->a[idx].w = w;
}

static void l3_cpw_ensure_cap(L3CpwTable *t) {
    if (t->cap == 0) {
        t->cap = 64;
        t->a = (L3Cpw *)malloc((size_t)t->cap * sizeof(L3Cpw));
        if (!t->a) { t->cap = 0; return; }
        for (int i = 0; i < t->cap; i++) { t->a[i].cp = -1; t->a[i].w = 0.0; }
        return;
    }
    if ((t->cnt + 1) * 10 < t->cap * 7) return;
    int oldCap = t->cap;
    L3Cpw *oldA = t->a;
    t->cap = oldCap * 2;
    t->a = (L3Cpw *)malloc((size_t)t->cap * sizeof(L3Cpw));
    if (!t->a) { t->a = oldA; t->cap = oldCap; return; }
    for (int i = 0; i < t->cap; i++) { t->a[i].cp = -1; t->a[i].w = 0.0; }
    for (int i = 0; i < oldCap; i++) {
        if (oldA[i].cp >= 0) l3_cpw_insert_raw(t, oldA[i].cp, oldA[i].w);
    }
    free(oldA);
}

L3_EXPORT void *l3_cpw_new(void) {
    L3CpwTable *t = (L3CpwTable *)malloc(sizeof(L3CpwTable));
    if (!t) return NULL;
    t->cap = 0; t->cnt = 0; t->a = NULL;
    return (void *)t;
}

L3_EXPORT void l3_cpw_free(void *h) {
    if (!h) return;
    L3CpwTable *t = (L3CpwTable *)h;
    if (t->a) free(t->a);
    free(t);
}

L3_EXPORT double l3_cpw_get(void *h, int cp) {
    if (!h) return -1.0;
    L3CpwTable *t = (L3CpwTable *)h;
    if (t->cap == 0) return -1.0;
    int found = 0;
    int idx = l3_cpw_slot(t, cp, &found);
    if (!found) return -1.0;
    return t->a[idx].w;
}

L3_EXPORT void l3_cpw_set(void *h, int cp, double w) {
    if (!h || cp < 0) return;
    L3CpwTable *t = (L3CpwTable *)h;
    l3_cpw_ensure_cap(t);
    if (t->cap == 0) return;
    int found = 0;
    int idx = l3_cpw_slot(t, cp, &found);
    if (!found) t->cnt++;
    t->a[idx].cp = cp;
    t->a[idx].w = w;
}

// 换行（对应 sdl_edit.wrap_line；完整 UTF-8 路径，2026-12-16）
//   s/n      : UTF-8 字节与字节数
//   asciiW   : f64[128] 宽度表（与 Font.chWAscii 同步；-1 = 尚未测量）
//   cpw      : l3_cpw_new() 的码点宽度表（非 ASCII）；NULL 视为全缺
//   outBreaks: i32[]，写入每段结束的**字符下标**（不含），至少 n+1 空间
// 返回：
//   >= 0   : 段数
//   -1     : 非法 UTF-8 序列（Leno 字符串不会出现；调用方兜底）
//   -2     : outCap 不足
//   -(b+3) : 第 b 个 ASCII 字节宽度未测
//   -(cp+1000) : 码点 cp 非 ASCII 宽度未测（cp ≥ 128；不与此前码冲突）
L3_EXPORT int l3_wrap_line(const char *s, int n, const double *asciiW, void *cpw,
                           double maxW, int *outBreaks, int outCap) {
    const unsigned char *u = (const unsigned char *)s;
    double curW = 0.0;
    int segStart = 0;
    int qn = 0;
    int ci = 0;
    int i = 0;
    while (i < n) {
        unsigned char c = u[i];
        int cp = 0;
        int len = 1;
        if (c < 0x80) {
            cp = c; len = 1;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < n) {
            cp = ((c & 0x1F) << 6) | (u[i + 1] & 0x3F); len = 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < n) {
            cp = ((c & 0x0F) << 12) | ((u[i + 1] & 0x3F) << 6) | (u[i + 2] & 0x3F); len = 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < n) {
            cp = ((c & 0x07) << 18) | ((u[i + 1] & 0x3F) << 12)
               | ((u[i + 2] & 0x3F) << 6) | (u[i + 3] & 0x3F); len = 4;
        } else {
            return -1;
        }
        double cw = 0.0;
        if (cp < 128) {
            cw = asciiW[cp];
            if (cw < 0.0) return -(cp + 3);
        } else {
            cw = l3_cpw_get(cpw, cp);
            if (cw < 0.0) return -(cp + 1000);
        }
        if (curW + cw > maxW && ci > segStart) {
            if (qn >= outCap) return -2;
            outBreaks[qn++] = ci;
            segStart = ci;
            curW = cw;
        } else {
            curW = curW + cw;
        }
        i += len;
        ci++;
    }
    if (segStart < ci) {
        if (qn >= outCap) return -2;
        outBreaks[qn++] = ci;
    }
    if (qn == 0) {
        if (outCap <= 0) return -2;
        outBreaks[qn++] = 0;
    }
    return qn;
}
