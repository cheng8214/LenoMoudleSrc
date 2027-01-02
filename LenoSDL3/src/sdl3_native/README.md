# LenoSDL3 / src / sdl3_native —— CPU 侧渲染辅助原生层

模块自带的原生库：把 `sdl_renderer.leno` 里**纯 CPU 计算**的热点（圆角 SDF 蒙版生成、
AA 线段/扇形/三角边顶点填充、文字批处理顶点、圆角渐变顶点、像素块填充）用 C 实现。
**不链接 SDL3、不碰任何 SDL 句柄**；纹理创建/上传/SDL_RenderGeometry 提交仍在 Leno 侧。
**2026-12-16 起全面接入**：`sdl_renderer.leno` 直接调用本层，Leno 侧对应实现与回退代码已删除；
缺库时调用抛「LenoSDL3：sdl3_native 未加载（…）」（`available()` / `loadError()` 保留作诊断）。

## 为什么是独立 DLL 而不是改 SDL3 源码（2026-12-14 决定）

- `sdl3/` 是上游原样拷贝（见 `../README.md`），改了就成 fork：升 SDL3 要重放补丁，
  win/linux/android 三端都得重编；新增公开符号要登记 SDL3 的 dynapi 表
  （`sdl3/src/dynapi/SDL_dynapi_procs.h` + `SDL_dynapi.sym`），用户换成官方 SDL3.dll 还会缺符号
- 这些算法不需要 SDL 内部状态，SDK 公开 API 足够
- 沿用本仓 `image_native.dll` / `crypto_native.dll` / `zlib_native.dll` 的模块自有原生库模式

## 构建

```bat
cd LenoMoudleSrc\LenoSDL3\src\sdl3_native
build_dll.bat      :: → ../../lib/win/sdl3_native.dll
```
```sh
sh build_so.sh     # → ../../lib/linux/sdl3_native.so（Linux 机器上编）
```
```sh
./build_dylib.sh   # macOS：→ ../../lib/mac/sdl3_native.dylib（arm64+x86_64 universal；由 ../build_mac.sh 调用）
```
产物随后同步到 `Leno/build/leno_module/LenoSDL3/lib/<platform>/`（`leno.toml` 的
`[native-libs.sdl3_native]` 声明了 win 键；Linux 产物编出后再补 linux 键）。

**macOS 专用的三份源文件**（只出现在 `build_dylib.sh`，Windows / Linux 不编）：
`hidpi_titlebar.c`（HiDPI backingScaleFactor / 原生标题栏 / 缩放，arm64 走 `objc_msgSend` 结构体返回）、
`callback_wx_workarounds.c`（ARM64 W^X：`NSOpenPanel` 取目录 + curl 收包）、
`curl_variadic_wrappers.c`（ARM64 变参 libcurl 固定签名包装，与 LenoWeb 共用同一 libcurl 实例）。
2027-01-03 起从 LenoLang 仓 `build/leno_module/*/native/macos/` 挪回本仓统一维护。

## 口径（重要）

- Leno 的 `float` 是 double；本文件所有中间运算都用 `double`，**只在写入顶点缓冲（f32 字段）
  和像素缓冲（u32）时截断** —— 与 Leno 侧写内存的时机一致 ⇒ 输出**逐字节相同**
- 顶点 = 8 个 f32（SDL_Vertex：x,y,r,g,b,a,u,v，32 字节）
- 像素 = RGBA8888（u32 = `(r<<24)|(g<<16)|(b<<8)|a`，小端内存 [A,B,G,R]）
- 导出符号统一 `l3_` 前缀，避免和 `SDL3.dll` 的 `SDL_*` 冲突
- ⚠ Leno 的 clib 调用上限 **12 个实参**（`FFI_MAX_ARGS`）；参数多的函数把数值打包成
  指针数组传（如 `l3_edge_aa` 的 `p[12]`）。2026-12-14 起超限在语义阶段报编译错误
  （此前能编过、运行期只报「内存反序列化失败(6)」——顺带修的 Leno 编译器 bug）

## 导出函数（与 `lib/sdl3_native.leno` 的 clib 声明一一对应）

| 函数 | 对应 Leno 实现 | 说明 |
|---|---|---|
| `l3_version()` | — | 版本探测（=1） |
| `l3_rr_mask_size(M, lw)` / `l3_rr_mask(out, M, lw)` | `rrMask` | N×N 覆盖率蒙版（实心 / 描边环 lw>0） |
| `l3_line_tex(out, W, H)` | `lineTex` | AA 线段 1D 剖面纹理 |
| `l3_pixel_fill / fill_span / fill_rect` | `PixelBuffer.fill/fillSpan/fillRect` | 像素块填充（含越界裁剪口径） |
| `l3_push_aa_line(buf, vn, …)` | `pushAALine` | 追加一条 AA 线段（6 顶点） |
| `l3_edge_aa(buf, vn, p, segs)` | `edgeAA` | 一条边拆 segs 段渐变 AA（`p[0..11]`：坐标+颜色） |
| `l3_pie_segs` / `l3_pie_body` / `l3_pie_rim` | `fillPie` | 扇形主体 / 扇边 AA |
| `l3_mask9_verts(out, …)` | `emitMask9` | 九宫格拉伸蒙版顶点（恒 36 顶点） |
| `l3_tex_batch_verts(v, idx, entries, n)` | `flushTexBatch` | 文字批处理顶点 + 固定索引 |
| `l3_grad_rounded_quads(out, maxq, …)` | `fillGradientRoundedRect` | 一次生成全部行的圆角渐变四边形（调用方一次 RenderGeometry） |
| `l3_aa_lines_run(out, lines, start, n, …)` | `flushBatches` 斜线段段 | 连续斜线段一次生成全部 AA 顶点（取代逐条 `push_aa_line` 调用）；返回消费条数（2026-12-16 第二批） |
| `l3_tri_fill(bodyOut, rimOut, p, blendOk, grad, rimCountOut)` | `triFillAA` | 内心/内缩/segPer/三条边带全在 C；`p[18]` 参数块（f64）（第二批） |
| `l3_grad_rect_verts(out, x,y,w,h, c1,c2,dir,alpha)` | `fillGradientRect` | 6 顶点线性渐变（第二批；随之删掉 Leno 的 `_rgbaF`/`_setVertColor`） |
| `l3_clip_intersect(cur, rect, out)` | `pushClipRect` | SDL_Rect 交集（4×i32）；返回 0 相同 / 1 收紧（第二批） |
| `l3_rr_fan_verts(out, x,y,w,h, r, cr,cg,cb,ca)` | `fillRoundedGeom` | 圆角回退三角扇顶点（r>256 / 非 BLEND；返回 16/32/48 段对应顶点数）（第三批） |
| `l3_rr_ring_pts(out, x,y,w,h, r)` | `drawRoundedGeom` | 圆角回退 1px 折线点列（每点 2×f32；返回总点数，含闭合点）（第三批） |
| `l3_leading_ws(str8 s, n)` | `sdl_edit_text.leading_ws` | 行首空格/Tab 字节数（第四批；缩进参考线每帧每可见行调用） |
| `l3_wrap_line(str8 s, n, asciiW, cpw, maxW, outBreaks, cap)` | `sdl_edit.wrap_line` | 完整 UTF-8 换行（C 扫字节解码 + ASCII/码点宽度表；输出每段结束**字符下标**）。旧 Leno `wrap_line` / `wrap_line_slow` / `wrap_line_by_char` 已删除（第四批） |
| `l3_cpw_new/free/get/set` | `Font.charWidth` / `Font.cpwPtr` | 非 ASCII 码点宽度表（C 开放寻址哈希，Font 与 wrap_line 共用）（第四批） |

## 实测（2026-12-14，本机 Windows x64，模块 `test/bench_native_rr.leno` / `test/bench_native_verts.leno`）

全部 `eq=true`（与 Leno 实现逐字节一致）：

| 场景 | Leno | DLL | 加速 |
|---|---:|---:|---:|
| rrMask M=16 lw=0（N=34） | 25 µs | 3 µs | 8.8× |
| rrMask M=32 lw=0（卡片） | 79 µs | 8 µs | 10.0× |
| rrMask M=32 lw=1（描边环） | 71 µs | 11 µs | 6.4× |
| rrMask M=64 lw=0 | 273 µs | 25 µs | 10.8× |
| rrMask M=128 lw=0 | 1022 µs | 89 µs | 11.5× |
| rrMask M=256 lw=0 | 3894 µs | 326 µs | 11.9× |
| rrMask M=249 lw=2（描边环） | 2911 µs | 399 µs | 7.3× |
| PixelBuffer.fillRect 512×512 | 1300 µs | 33 µs | 38.9× |
| PixelBuffer.fillSpan 400px | 2.1 µs | 0.3 µs | 6.0× |
| pushAALine（单条） | 1.0 µs | 0.2 µs | 4.2× |
| edgeAA（24 段渐变） | 24.5 µs | 0.8 µs | 31.1× |
| fillPie 扇体（120 段） | 11.2 µs | 1.0 µs | 10.8× |
| fillPie 扇边 AA（120 段） | 53.4 µs | 1.6 µs | 33.7× |
| emitMask9（36 顶点） | 2.8 µs | 0.3 µs | 9.5× |
| flushTexBatch 顶点+索引（300 条） | 100.8 µs | 1.9 µs | 53.3× |
| 圆角渐变 56 行（竖） | 66.3 µs | 1.3 µs | 49.7× |
| 圆角渐变 320×320（横，160 行） | 196.2 µs | 3.8 µs | 51.8× |

> 圆角渐变只量了**顶点生成**：Leno 版还要逐行 malloc + 逐行 `RenderGeometry`（160 次提交）；
> 接入后 C 版一次生成整段顶点、单次提交，端到端收益比表中更大。
