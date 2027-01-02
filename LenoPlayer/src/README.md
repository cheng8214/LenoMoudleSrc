# LenoPlayer 原生内核（player_core）

LenoPlayer 模块（`D:\CLeno\Leno\build\leno_module\LenoPlayer`）的原生 C 层：
**FFmpeg 8.0（LGPL 静态构建）解封装/解码 + miniaudio 音频输出**，编译成一个动态库
（`player_core.dll` / `player_core.so`，发布版 `-O2 -s` 去调试符号：Windows ≈11 MB、Linux ≈12 MB，无第三方运行期依赖）。

## 文件

| 文件 | 说明 |
|---|---|
| `player_core.c` | 内核实现（导出 `lp_*` C API，见下） |
| `ffmpeg/include/`、`ffmpeg/lib/*.a` | FFmpeg 8.0 头文件与静态库（由 `build_ffmpeg_win.sh` 产出） |
| `ffmpeg-src/` | FFmpeg 8.0 源码（release/8.0，Gitee 镜像浅克隆；体积大，不入库） |
| `build_ffmpeg_win.sh` | 构建 FFmpeg 静态库（Git Bash + MinGW gcc，约 3-4 分钟） |
| `build_dll.bat` | 链接发布版 `player_core.dll`（`-O2 -s`）并复制到 `../lib/win/` 与 Leno 模块目录 |
| `build_linux.sh` | 一键构建 Linux 发布版 `player_core.so`（FFmpeg 静态 + openssl + `-Wl,-Bsymbolic`） |
| `build_dylib.sh` | 一键构建 macOS 发布版 `player_core.dylib`（FFmpeg 8.0 静态 + Secure Transport，Universal arm64+x86_64） |
| `tools/mkfixtures.c` | 生成测试夹具（wav / flac / mp4），见下 |

## 构建（Windows）

```bat
:: 1. 准备 FFmpeg 静态库（首次或改解码器列表时；Git Bash 里跑）
cd /d D:\CLeno\LenoMoudleSrc\LenoPlayer\src
bash build_ffmpeg_win.sh

:: 2. 编译 player_core.dll（需 MinGW gcc；miniaudio.h 取自 ../LenoMusic/src）
build_dll.bat
```

```bat
:: 3.（可选）重新生成测试夹具 → Leno 仓库的 LenoPlayer/test/fixtures/
gcc -O2 -o mkfixtures.exe tools\mkfixtures.c -Iffmpeg/include -Lffmpeg/lib ^
  -Wl,--start-group -lavformat -lavcodec -lswscale -lswresample -lavutil -Wl,--end-group ^
  -lws2_32 -lsecur32 -lncrypt -lcrypt32 -lbcrypt -lwinmm -lole32 -lm -static-libgcc ^
  -DWINVER=0x0601 -D_WIN32_WINNT=0x0601
mkfixtures.exe D:\CLeno\Leno\build\leno_module\LenoPlayer\test\fixtures
```

## 构建（Linux）

```bash
cd LenoPlayer/src
# 需要 libssl-dev（HTTPS 流）；无 root 可 apt-get download libssl-dev && dpkg-deb -x ... ~/deps/libssl
bash build_linux.sh
# 产物：player_core.so → ../lib/linux/player_core.so（并复制到 Leno 模块目录）
# 验证：cd ~/Leno && ./build/leno build/leno_module/LenoPlayer/test/test_player.leno
```

## 构建（macOS）

```bash
cd LenoPlayer/src
# 默认从 release/8.0 静态构建 Universal Binary (arm64 + x86_64)，TLS 走系统 Security.framework（零 Homebrew 依赖）
./build_dylib.sh
# 仅构建 Apple Silicon：
ARCHS="arm64" ./build_dylib.sh
# 产物：../lib/mac/player_core.dylib
```

也可在仓库根目录通过 `./build_all_mac.sh --with-player` 与其余模块统一构建并生成校验清单。

## 内核模型

- **两个内部线程**（均以原子标志 + 条件变量驱动，Leno 侧零回调）：
  - `demux`：`av_read_frame` → 音频包当场解码 + swresample 成 f32 立体声 48k 进环形缓冲（2 秒容量）；
    视频包进有界包队列（60 个，EOF 放 NULL 哨兵）。负责 `av_seek_frame` + 冲刷解码器。
  - `video`：取包 → `avcodec_receive_frame` → `swscale` 成 RGBA → 按音频母时钟（无音频/无设备时用墙钟）
    定帧（早到等、迟到 >80ms 丢帧）→ 发布到「最新帧槽」（`frame_buf`，拷出即用）。
- **音频输出**：`ma_device`（miniaudio，f32/2ch/48k）回调从环形缓冲取数据并累加已播放帧数
  = 音频时钟。设备打不开时自动退回墙钟且不解码音频（无头测试可跑）。
- **倍速**：`setRate(0.5~2.0)` 用 FFmpeg `avfilter` 的 `atempo`（保持音高）处理音频帧；
  切换时把时钟对齐到当前媒体位置并触发一次内部 seek 重新解码，帧输出/视频定帧自动按倍速推进。
- **预览帧**：打开后 / 暂停时 `seek` 会进入预览模式（`preview_active`），demux 预读若干包、
  音频顺带预填环形缓冲，video 线程解出目标位置第一帧就立即发布，然后两个线程停回等待。
- **显示旋转**：读取 `AV_PKT_DATA_DISPLAYMATRIX`（手机竖拍常见 90/270），`swscale` 转 RGBA 后
  在 C 侧按顺时针 90/180/270 旋转再发布；`width()/height()` 输出显示尺寸。
- **状态机**：`0 STOPPED / 1 PLAYING / 2 PAUSED / 3 ENDED`；`LOOP` 在收尾时回 0 重播；
  事件队列（`pollEvent`）：`1 ENDED / 2 ERROR`。
- **seek**：重置时钟基准与环形缓冲，demux 线程 `av_seek_frame(BACKWARD)` + 冲刷音频解码器/变速滤镜，
  `flush_gen+1` 让 video 线程自行 `avcodec_flush_buffers`；丢弃目标时间点之前解出的帧（50ms 容差）。
- **网络**：`http(s)://` 自动带 `rw_timeout=15s`、重连选项；请求头用 `headers` 选项传（CRLF 拼接）。

## 导出 API（`lp_*`）

| 函数 | 说明 |
|---|---|
| `int lp_version()` | 内核版本（当前 1） |
| `const char* lp_last_error()` | 最近一次 `lp_open` 失败的全局错误 |
| `void* lp_open(path, headers)` | 打开本地文件 / URL（headers 为 `\n` 分隔 `Key: Value`，可传 NULL）；失败返回 NULL |
| `void lp_close(h)` | 停止线程/设备并释放 |
| `lp_play / lp_pause / lp_stop / lp_seek(h, sec)` | 播放控制；`lp_play` 在 ENDED 后会自动从 0 重播 |
| `int lp_state(h)` | 0/1/2/3 |
| `lp_set_loop / lp_set_volume / lp_get_volume` | 循环；音量 0~1（内部 0~1000 毫度） |
| `lp_set_rate(h, r) / lp_get_rate(h)` | 倍速 0.5~2.0（atempo 保持音高）；切换=按当前位置重定位 |
| `lp_meta_title / lp_meta_artist / lp_meta_album` | 容器元数据（没有返回空串） |
| `lp_rotation(h)` | 显示旋转角度（顺时针 0/90/180/270，来自 display matrix） |
| `lp_audio_track_count / lp_audio_track / lp_audio_track_name / lp_set_audio_track` | 多音轨枚举与切换（按当前位置重定位，新解码器成功才替换） |
| `lp_video_track_count / lp_video_track / lp_video_track_name / lp_set_video_track` | 多视频轨枚举与切换（vdec 换轨与解码线程用 vdec_lock 互斥；同步更新显示尺寸与旋转） |
| `lp_audio_sample_rate / lp_audio_channels` | 当前音轨采样率 / 声道数 |
| `lp_subtitle_load / lp_subtitle_count / lp_subtitle_text_at / lp_subtitle_align_at / lp_subtitle_clear` | 外挂 SRT 字幕：加载（返回条数）、查询当前时刻文本与对齐（小键盘 1~9）、清空 |
| `lp_subtitle_posx_at / posy_at / fsize_at / color_at / bold_at` | 字幕样式子集：`\pos` 归一化坐标、`\fsN/PlayResY`、主色 `0xRRGGBB`、粗体 0/1（未指定 -1 / -1 / 0 / -1 / 0） |
| `lp_subtitle_track_count / lp_subtitle_track / lp_subtitle_track_name / lp_set_subtitle_track` | 内嵌文本字幕轨（movtext/subrip/ass/ssa/webvtt/text）：整轨解码进字幕表、切换/关闭 |
| `double lp_position / lp_duration` | 秒（位置 = 音频时钟 / 墙钟，夹在 [0, duration]） |
| `lp_has_audio / lp_has_video / lp_width / lp_height` | 流信息（附带封面图流 `AV_DISPOSITION_ATTACHED_PIC` 不算视频） |
| `int lp_buffering(h)` | 播放中且音频环 < 1/3 秒（未到 EOF）→ 1 |
| `i64 lp_frame_seq(h)` | 帧序号，每发布一帧 +1 |
| `double lp_frame_pts(h)` | 最新帧时间戳（秒，片头对齐 0） |
| `int lp_frame_copy(h, dst, cap)` | 把最新帧 RGB**A** 字节拷贝到 `dst`（紧排 `w*h*4`），返回字节数 |
| `int lp_poll_event(h)` | 取一条事件（0 无 / 1 ENDED / 2 ERROR） |
| `const char* lp_error(h)` | 播放期错误文本 |

帧格式：`AV_PIX_FMT_RGBA` 输出，内存字节序 `[R,G,B,A]`，与小端下
`SDL_PIXELFORMAT_ABGR8888` 一致（LenoSDL3 已补常量）。

## 测试

Leno 侧测试与夹具在 `D:\CLeno\Leno\build\leno_module\LenoPlayer\test\`：
`test_player.leno` 覆盖打开失败、wav 播放/暂停/seek/结束/重播/循环、flac、mp3（含内嵌封面）、
mp4 帧输出与 seek/播完；夹具 `sine_2s.wav` / `tone_2s.flac` / `clip_3s.mp4` 由 `mkfixtures` 生成，
`song.mp3` 拷自 LenoMusic 示例。

## 许可证

- FFmpeg 8.0：**LGPL 2.1+**（configure 未开 GPL 组件）；本目录提供源码获取与构建脚本
  （`build_ffmpeg_win.sh` + `ffmpeg-src/`），满足动态分发/重链接要求。
- miniaudio：MIT / public domain（取自 `LenoMoudleSrc/LenoMusic/src/miniaudio.h`）。
