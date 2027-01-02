// player_core.c — LenoPlayer 原生内核：FFmpeg（解封装/解码，静态链接）+ miniaudio（音频输出）
//
// 设计（2026-12-31 / LenoPlayer v0.1）：
//   · 一个媒体一个 LP 句柄；内部 2 个线程：
//       demux 线程：av_read_frame → 音频包当场解码→重采样→音频环形缓冲；视频包进队列
//       video 线程：取视频包→解码→swscale 成 RGBA→按音频母时钟（无音频/无设备时用墙钟）
//                  定帧/丢帧→发布到最新帧槽（双缓冲拷贝）
//     ma_device 回调从环形缓冲取 f32 立体声 48k 数据并累加已播放帧数 = 音频时钟
//   · 失败/无音频设备时自动退回「墙钟 + 不解码音频」，保证无头环境也能播视频/测状态
//   · 所有对外 API 线程安全；事件用 poll 队列（ended / error），不回调 Leno 闭包
//     （遵守 Leno 跨线程值拷贝规则）
//   · 帧输出：RGBA 字节序 [R,G,B,A]，紧排 pitch = w*4；Leno 侧用
//     SDL_PIXELFORMAT_ABGR8888 纹理上传（小端内存字节正好是 R,G,B,A）

#ifdef _WIN32
#define _CRT_SECURE_NO_WARNINGS
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdatomic.h>
#include <ctype.h>
#include <math.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#endif

#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/channel_layout.h>
#include <libavutil/display.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersrc.h>
#include <libavfilter/buffersink.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>

#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"

#ifdef _WIN32
#define LP_API __declspec(dllexport)
#else
#define LP_API __attribute__((visibility("default")))
#endif

#define LP_STOPPED 0
#define LP_PLAYING 1
#define LP_PAUSED  2
#define LP_ENDED   3

#define LP_EVT_ENDED 1
#define LP_EVT_ERROR 2

#define LP_OUT_RATE 48000
#define LP_OUT_CH   2

// ==================== 平台线程/锁兼容层 ====================
#ifdef _WIN32
typedef CRITICAL_SECTION lp_mutex_t;
typedef CONDITION_VARIABLE lp_cond_t;
typedef HANDLE lp_thread_t;
typedef DWORD (WINAPI *lp_thread_fn)(LPVOID);

#define LP_THREAD_FN(name) static DWORD WINAPI name(LPVOID argv)
#define LP_THREAD_ARG() LpPlayer* p = (LpPlayer*)argv
#define LP_THREAD_RETURN return 0

static void lp_mutex_init(lp_mutex_t* m) { InitializeCriticalSection(m); }
static void lp_mutex_lock(lp_mutex_t* m) { EnterCriticalSection(m); }
static void lp_mutex_unlock(lp_mutex_t* m) { LeaveCriticalSection(m); }
static void lp_mutex_destroy(lp_mutex_t* m) { DeleteCriticalSection(m); }
static void lp_cond_init(lp_cond_t* c) { InitializeConditionVariable(c); }
static void lp_cond_destroy(lp_cond_t* c) { (void)c; }
static void lp_cond_broadcast(lp_cond_t* c) { WakeAllConditionVariable(c); }
static void lp_cond_wait(lp_cond_t* c, lp_mutex_t* m) { SleepConditionVariableCS(c, m, INFINITE); }
static void lp_cond_wait_ms(lp_cond_t* c, lp_mutex_t* m, int ms) { SleepConditionVariableCS(c, m, (DWORD)ms); }
static void lp_sleep_ms(int ms) { Sleep((DWORD)ms); }
static int64_t lp_now_ms(void) { return (int64_t)GetTickCount64(); }
static int lp_thread_start(lp_thread_t* t, lp_thread_fn fn, void* arg) {
    *t = CreateThread(NULL, 0, fn, arg, 0, NULL);
    return *t ? 0 : -1;
}
static void lp_thread_join(lp_thread_t* t) {
    if (*t) { WaitForSingleObject(*t, INFINITE); CloseHandle(*t); *t = NULL; }
}
static INIT_ONCE g_lp_net_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK lp_net_init_cb(PINIT_ONCE once, PVOID param, PVOID* ctx) {
    (void)once; (void)param; (void)ctx;
    av_log_set_level(AV_LOG_ERROR);
    avformat_network_init();
    return TRUE;
}
static void lp_ensure_net_init(void) {
    InitOnceExecuteOnce(&g_lp_net_once, lp_net_init_cb, NULL, NULL);
}
#else
typedef pthread_mutex_t lp_mutex_t;
typedef pthread_cond_t lp_cond_t;
typedef pthread_t lp_thread_t;
typedef void* (*lp_thread_fn)(void*);

#define LP_THREAD_FN(name) static void* name(void* argv)
#define LP_THREAD_ARG() LpPlayer* p = (LpPlayer*)argv
#define LP_THREAD_RETURN return NULL

static void lp_mutex_init(lp_mutex_t* m) { pthread_mutex_init(m, NULL); }
static void lp_mutex_lock(lp_mutex_t* m) { pthread_mutex_lock(m); }
static void lp_mutex_unlock(lp_mutex_t* m) { pthread_mutex_unlock(m); }
static void lp_mutex_destroy(lp_mutex_t* m) { pthread_mutex_destroy(m); }
static void lp_cond_init(lp_cond_t* c) { pthread_cond_init(c, NULL); }
static void lp_cond_destroy(lp_cond_t* c) { pthread_cond_destroy(c); }
static void lp_cond_broadcast(lp_cond_t* c) { pthread_cond_broadcast(c); }
static void lp_cond_wait(lp_cond_t* c, lp_mutex_t* m) { pthread_cond_wait(c, m); }
static void lp_cond_wait_ms(lp_cond_t* c, lp_mutex_t* m, int ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += (long)ms * 1000000L;
    ts.tv_sec += ts.tv_nsec / 1000000000L;
    ts.tv_nsec %= 1000000000L;
    pthread_cond_timedwait(c, m, &ts);
}
static void lp_sleep_ms(int ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}
static int64_t lp_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
static int lp_thread_start(lp_thread_t* t, lp_thread_fn fn, void* arg) {
    return pthread_create(t, NULL, fn, arg) == 0 ? 0 : -1;
}
static void lp_thread_join(lp_thread_t* t) { pthread_join(*t, NULL); }
static pthread_once_t g_lp_net_once = PTHREAD_ONCE_INIT;
static void lp_net_init_cb(void) {
    av_log_set_level(AV_LOG_ERROR);
    avformat_network_init();
}
static void lp_ensure_net_init(void) {
    pthread_once(&g_lp_net_once, lp_net_init_cb);
}
#endif

// ==================== 全局错误 ====================
static char g_last_error[512] = "";

static void lp_set_global_error(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_last_error, sizeof(g_last_error), fmt, ap);
    va_end(ap);
}

// ==================== 结构体 ====================
typedef struct LpSubCue {
    double start;
    double end;
    char* text;
    int align;      // 小键盘对齐 1~9（ASS \anN，默认 2=底部居中）
    float posx;     // \pos(x,y) 归一化到 0~1；-1 = 未指定
    float posy;
    float fsize;    // \fsN / PlayResY（画面高度比例）；0 = 未指定
    int color;      // 0xRRGGBB；-1 = 未指定
    int bold;       // 0 / 1
} LpSubCue;

typedef struct LpPlayer {
    AVFormatContext* fmt;
    int astream;
    int vstream;
    AVCodecContext* adec;
    AVCodecContext* vdec;
    AVFrame* aframe;
    AVFrame* vframe;
    struct SwsContext* sws;
    struct SwrContext* swr;
    double duration;
    double start_base;
    double tbase_a;
    double tbase_v;
    double drop_until_a;
    double drop_until_v;
    double last_vpts;
    int has_audio;
    int has_video;
    int audio_out_ok;
    int width;              // 显示宽（旋转后）
    int height;             // 显示高（旋转后）
    int vw_src;             // 编码宽（旋转前）
    int vh_src;             // 编码高（旋转前）
    int rotation;           // 0 / 90 / 180 / 270（顺时针，来自 display matrix）
    int initialized;
    int eof_reached;
    char err[512];
    char meta_title[256];
    char meta_artist[256];
    char meta_album[256];

    // 多音轨
    int audio_streams[32];
    int audio_count;
    char audio_names[32][160];
    int audio_rate;
    int audio_channels;
    atomic_int audio_track_cur;
    atomic_int audio_track_req;    // -1 = 没有待切换

    // 多视频轨
    int video_streams[16];
    int video_rots[16];
    int video_count;
    char video_names[16][128];
    atomic_int video_track_cur;
    atomic_int video_track_req;    // -1 = 没有待切换
    lp_mutex_t vdec_lock;          // 保护 vdec 的换轨与解码线程访问

    // 外挂字幕（SRT）
    lp_mutex_t sub_lock;
    LpSubCue* subs;
    int sub_count;
    int sub_cap;
    int sub_track;                 // 当前内嵌字幕轨索引；-1 = 无/外挂字幕
    int sub_stream_count;
    int sub_streams[16];
    char sub_track_names[16][128];
    char* src_path;                // 打开时的源路径/请求头（内嵌字幕预解码时重开用）
    char* src_headers;

    // 状态机
    lp_mutex_t lock;
    lp_cond_t cond;
    atomic_int state;
    atomic_int stop_flag;
    atomic_int seek_req;
    atomic_int loop_mode;
    atomic_int volume_milli;
    atomic_int flush_gen;
    atomic_int preview_active;  // 未播放/暂停时解码一帧画面（打开预览 / seek 预览）
    atomic_int preview_done;
    atomic_int rate_milli;      // 请求的倍速×1000
    double seek_target;
    double clock_base;
    double cur_rate;            // 当前生效倍速（受 lock 保护）
    double wall_base;
    int64_t wall_start_ms;

    // 音频变速滤镜（atempo：源 48k 立体声 f32 → 输出同格式）
    AVFilterGraph* fgraph;
    AVFilterContext* fsrc;
    AVFilterContext* fsink;
    AVFilterContext* fatempo;
    AVFrame* ffrm;
    int64_t fpts;
    double fgraph_rate;

    // 音频环形缓冲（f32 立体声 48k 交错）
    lp_mutex_t ring_lock;
    lp_cond_t ring_cond;
    float* ring;
    int ring_cap;
    int ring_r;
    int ring_w;
    int ring_count;
    atomic_int audio_eof;
    atomic_ullong frames_played;

    // 音频设备
    ma_device device;
    int device_inited;
    int device_running;

    // 视频包队列（NULL 作为 EOF 哨兵）
    lp_mutex_t pktq_lock;
    lp_cond_t pktq_cond;
    AVPacket** pktq;
    int pktq_cap;
    int pktq_r;
    int pktq_w;
    int pktq_count;
    atomic_int video_eof;

    // 最新视频帧
    lp_mutex_t frame_lock;
    uint8_t* frame_buf;
    int frame_cap;
    int frame_w;
    int frame_h;
    double frame_pts;
    atomic_ullong frame_seq;

    // 临时缓冲（仅各自线程使用）
    uint8_t* vtmp;
    int vtmp_cap;
    uint8_t* vtmp2;
    int vtmp2_cap;
    float* atmp;
    int atmp_cap;

    // 事件
    lp_mutex_t evt_lock;
    int events[32];
    int evt_r;
    int evt_w;
    int evt_count;

    lp_thread_t th_demux;
    lp_thread_t th_video;
    int th_demux_started;
    int th_video_started;
} LpPlayer;

static int lp_open_decoder(LpPlayer* p, AVStream* st, AVCodecContext** out);
static int lp_select_audio_track(LpPlayer* p, int idx);
static int lp_select_video_track(LpPlayer* p, int idx);
static int lp_stream_rotation(AVStream* st);
static void lp_audio_setup_swr(LpPlayer* p);
static void lp_sub_clear_locked(LpPlayer* p);
static void lp_strip_sub_tags(char* s);
static int lp_extract_embedded_subs(LpPlayer* p, int track_idx);
static AVDictionary* lp_build_open_opts(const char* path, const char* headers);

// ==================== 基础工具 ====================
static void lp_format_av_error(int code, char* out, size_t n) {
    char tmp[128];
    av_strerror(code, tmp, sizeof(tmp));
    snprintf(out, n, "%s", tmp);
}

static void lp_push_event(LpPlayer* p, int code) {
    lp_mutex_lock(&p->evt_lock);
    if (p->evt_count < 32) {
        p->events[p->evt_w] = code;
        p->evt_w = (p->evt_w + 1) % 32;
        p->evt_count++;
    }
    lp_mutex_unlock(&p->evt_lock);
}

static int lp_interrupt_cb(void* opaque) {
    LpPlayer* p = (LpPlayer*)opaque;
    return atomic_load(&p->stop_flag) || atomic_load(&p->seek_req);
}

static void lp_copy_meta(char* dst, size_t n, AVDictionary* md, const char* key) {
    if (!dst || n == 0) return;
    dst[0] = '\0';
    if (!md) return;
    AVDictionaryEntry* e = av_dict_get(md, key, NULL, 0);
    if (e && e->value) snprintf(dst, n, "%s", e->value);
}

static void lp_ring_clear(LpPlayer* p) {
    lp_mutex_lock(&p->ring_lock);
    p->ring_r = 0;
    p->ring_w = 0;
    p->ring_count = 0;
    lp_cond_broadcast(&p->ring_cond);
    lp_mutex_unlock(&p->ring_lock);
}

static void lp_wake_all(LpPlayer* p) {
    lp_mutex_lock(&p->lock);
    lp_cond_broadcast(&p->cond);
    lp_mutex_unlock(&p->lock);
    lp_mutex_lock(&p->ring_lock);
    lp_cond_broadcast(&p->ring_cond);
    lp_mutex_unlock(&p->ring_lock);
    lp_mutex_lock(&p->pktq_lock);
    lp_cond_broadcast(&p->pktq_cond);
    lp_mutex_unlock(&p->pktq_lock);
}

static void lp_pktq_clear(LpPlayer* p) {
    lp_mutex_lock(&p->pktq_lock);
    while (p->pktq_count > 0) {
        AVPacket* pk = p->pktq[p->pktq_r];
        p->pktq_r = (p->pktq_r + 1) % p->pktq_cap;
        p->pktq_count--;
        if (pk) av_packet_free(&pk);
    }
    p->pktq_r = p->pktq_w = 0;
    lp_cond_broadcast(&p->pktq_cond);
    lp_mutex_unlock(&p->pktq_lock);
}

// 当前播放位置（秒）：有可用音频设备且有音轨 → 音频母时钟；否则墙钟
// 两者都乘上当前倍速 cur_rate（播放 2x 时媒体时间每秒走 2 秒）
static double lp_wall_pos_locked(LpPlayer* p) {
    double t = p->wall_base;
    if (atomic_load(&p->state) == LP_PLAYING) {
        double rate = p->cur_rate > 0.0 ? p->cur_rate : 1.0;
        t += (double)(lp_now_ms() - p->wall_start_ms) / 1000.0 * rate;
    }
    return t;
}

static double lp_clock_now(LpPlayer* p) {
    if (p->has_audio && p->audio_out_ok) {
        lp_mutex_lock(&p->lock);
        double base = p->clock_base;
        double rate = p->cur_rate > 0.0 ? p->cur_rate : 1.0;
        lp_mutex_unlock(&p->lock);
        unsigned long long fp = atomic_load(&p->frames_played);
        return base + ((double)fp / (double)LP_OUT_RATE) * rate;
    }
    lp_mutex_lock(&p->lock);
    double t = lp_wall_pos_locked(p);
    lp_mutex_unlock(&p->lock);
    return t;
}

static void lp_request_seek(LpPlayer* p, double target) {
    if (target < 0) target = 0;
    if (p->duration > 0 && target > p->duration) target = p->duration;
    // 先清环形缓冲再重置计数：避免回调在两者之间消费旧数据使时钟偏前
    lp_ring_clear(p);
    lp_mutex_lock(&p->lock);
    p->seek_target = target;
    p->clock_base = target;
    p->wall_base = target;
    p->wall_start_ms = lp_now_ms();
    atomic_store(&p->frames_played, 0ULL);
    atomic_store(&p->seek_req, 1);
    // 未在播放时 seek：解出目标位置的一帧做画面预览
    if (atomic_load(&p->state) != LP_PLAYING && p->has_video) {
        atomic_store(&p->preview_done, 0);
        atomic_store(&p->preview_active, 1);
    }
    lp_cond_broadcast(&p->cond);
    lp_mutex_unlock(&p->lock);
    lp_mutex_lock(&p->pktq_lock);
    lp_cond_broadcast(&p->pktq_cond);
    lp_mutex_unlock(&p->pktq_lock);
}

static void lp_set_state(LpPlayer* p, int st) {
    lp_mutex_lock(&p->lock);
    atomic_store(&p->state, st);
    lp_cond_broadcast(&p->cond);
    lp_mutex_unlock(&p->lock);
    lp_mutex_lock(&p->ring_lock);
    lp_cond_broadcast(&p->ring_cond);
    lp_mutex_unlock(&p->ring_lock);
    lp_mutex_lock(&p->pktq_lock);
    lp_cond_broadcast(&p->pktq_cond);
    lp_mutex_unlock(&p->pktq_lock);
}

// ==================== 音频输出回调 ====================
static void lp_audio_cb(ma_device* dev, void* output, const void* input, ma_uint32 nframes) {
    (void)input;
    LpPlayer* p = (LpPlayer*)dev->pUserData;
    float* out = (float*)output;
    int vol = atomic_load(&p->volume_milli);
    float v = (float)vol / 1000.0f;
    ma_uint32 got = 0;

    lp_mutex_lock(&p->ring_lock);
    while (got < nframes && p->ring_count > 0) {
        out[got * 2] = p->ring[p->ring_r * 2] * v;
        out[got * 2 + 1] = p->ring[p->ring_r * 2 + 1] * v;
        p->ring_r++;
        if (p->ring_r >= p->ring_cap) p->ring_r = 0;
        p->ring_count--;
        got++;
    }
    lp_cond_broadcast(&p->ring_cond);
    lp_mutex_unlock(&p->ring_lock);

    if (got < nframes) {
        memset(out + got * 2, 0, (size_t)(nframes - got) * 2 * sizeof(float));
    }
    if (got > 0) {
        atomic_fetch_add(&p->frames_played, (unsigned long long)got);
        // 播完最后一段且已到 EOF ⇒ 叫醒 demux 线程做收尾判定
        if (atomic_load(&p->audio_eof)) {
            lp_mutex_lock(&p->lock);
            lp_cond_broadcast(&p->cond);
            lp_mutex_unlock(&p->lock);
        }
    }
}

// ==================== 音频解码/入环 ====================
static int lp_ring_push(LpPlayer* p, const float* data, int frames, int gen) {
    int off = 0;
    while (off < frames) {
        if (atomic_load(&p->stop_flag)) return 0;
        if (atomic_load(&p->flush_gen) != gen) return 0;
        if (atomic_load(&p->seek_req)) return 0;
        // 预览阶段也允许预填充音频环（暂停/停止下先垫一段，恢复播放更顺）
        if (atomic_load(&p->state) != LP_PLAYING && !atomic_load(&p->preview_active)) return 0;

        lp_mutex_lock(&p->ring_lock);
        if (p->ring_count >= p->ring_cap) {
            lp_cond_wait_ms(&p->ring_cond, &p->ring_lock, 30);
            lp_mutex_unlock(&p->ring_lock);
            continue;
        }
        int space = p->ring_cap - p->ring_count;
        int n = frames - off;
        if (n > space) n = space;
        int first = p->ring_cap - p->ring_w;
        if (first > n) first = n;
        memcpy(p->ring + (size_t)p->ring_w * 2, data + (size_t)off * 2,
               (size_t)first * 2 * sizeof(float));
        if (n > first) {
            memcpy(p->ring, data + (size_t)(off + first) * 2,
                   (size_t)(n - first) * 2 * sizeof(float));
        }
        p->ring_w = (p->ring_w + n) % p->ring_cap;
        p->ring_count += n;
        off += n;
        lp_mutex_unlock(&p->ring_lock);
    }
    return 1;
}

// ==================== 音频倍速（avfilter atempo，保持音高的变速）====================
static void lp_filter_destroy(LpPlayer* p) {
    if (p->fgraph) avfilter_graph_free(&p->fgraph);
    p->fgraph = NULL;
    p->fsrc = NULL;
    p->fsink = NULL;
    p->fatempo = NULL;
    p->fgraph_rate = 0.0;
    p->fpts = 0;
}

static int lp_filter_build(LpPlayer* p, double rate) {
    lp_filter_destroy(p);
    AVFilterGraph* g = avfilter_graph_alloc();
    if (!g) return 0;
    const AVFilter* abuf = avfilter_get_by_name("abuffer");
    const AVFilter* atempo = avfilter_get_by_name("atempo");
    const AVFilter* asink = avfilter_get_by_name("abuffersink");
    if (!abuf || !atempo || !asink) { avfilter_graph_free(&g); return 0; }
    AVFilterContext* src = avfilter_graph_alloc_filter(g, abuf, "src");
    AVFilterContext* tmp = avfilter_graph_alloc_filter(g, atempo, "atempo");
    AVFilterContext* sink = avfilter_graph_alloc_filter(g, asink, "sink");
    if (!src || !tmp || !sink) { avfilter_graph_free(&g); return 0; }
    if (av_opt_set_int(src, "sample_rate", LP_OUT_RATE, 0) < 0
        || av_opt_set(src, "sample_fmt", "flt", 0) < 0
        || av_opt_set(src, "channel_layout", "stereo", 0) < 0
        || av_opt_set(src, "time_base", "1/48000", 0) < 0
        || avfilter_init_str(src, NULL) < 0) {
        avfilter_graph_free(&g);
        return 0;
    }
    char opts[48];
    snprintf(opts, sizeof(opts), "tempo=%.4f", rate);
    if (avfilter_init_str(tmp, opts) < 0 || avfilter_init_str(sink, NULL) < 0) {
        avfilter_graph_free(&g);
        return 0;
    }
    if (avfilter_link(src, 0, tmp, 0) < 0 || avfilter_link(tmp, 0, sink, 0) < 0
        || avfilter_graph_config(g, NULL) < 0) {
        avfilter_graph_free(&g);
        return 0;
    }
    p->fgraph = g;
    p->fsrc = src;
    p->fatempo = tmp;
    p->fsink = sink;
    p->fgraph_rate = rate;
    p->fpts = 0;
    return 1;
}

static int lp_filter_drain_sink(LpPlayer* p, int gen) {
    if (!p->fsink) return 1;
    for (;;) {
        if (atomic_load(&p->stop_flag) || atomic_load(&p->flush_gen) != gen
            || atomic_load(&p->seek_req)) {
            return 0;
        }
        AVFrame* out = av_frame_alloc();
        if (!out) return 1;
        int r = av_buffersink_get_frame(p->fsink, out);
        if (r < 0) { av_frame_free(&out); return 1; }
        int n = out->nb_samples;
        int ok = 1;
        if (n > 0 && out->data[0]) ok = lp_ring_push(p, (const float*)out->data[0], n, gen);
        av_frame_free(&out);
        if (!ok) return 0;
    }
}

static int lp_filter_push(LpPlayer* p, const float* data, int frames, int gen) {
    double want;
    lp_mutex_lock(&p->lock);
    want = p->cur_rate;
    lp_mutex_unlock(&p->lock);
    if (want < 0.5) want = 0.5;
    if (want > 2.0) want = 2.0;
    if (want > 0.999 && want < 1.001) {
        if (p->fgraph) lp_filter_destroy(p);
        return lp_ring_push(p, data, frames, gen);
    }
    if (!p->fgraph || p->fgraph_rate != want) {
        if (!lp_filter_build(p, want)) return lp_ring_push(p, data, frames, gen);
    }
    if (!p->ffrm) {
        p->ffrm = av_frame_alloc();
        if (!p->ffrm) return 1;
    }
    av_frame_unref(p->ffrm);
    p->ffrm->nb_samples = frames;
    p->ffrm->format = AV_SAMPLE_FMT_FLT;
    p->ffrm->sample_rate = LP_OUT_RATE;
    av_channel_layout_default(&p->ffrm->ch_layout, 2);
    p->ffrm->pts = p->fpts;
    p->fpts += frames;
    if (av_frame_get_buffer(p->ffrm, 0) < 0) return 1;
    memcpy(p->ffrm->data[0], data, (size_t)frames * 2 * sizeof(float));
    p->ffrm->linesize[0] = frames * 2 * 4;
    int rc = av_buffersrc_add_frame_flags(p->fsrc, p->ffrm, 0);
    av_frame_unref(p->ffrm);
    if (rc < 0) return 1;
    return lp_filter_drain_sink(p, gen);
}

static void lp_filter_flush(LpPlayer* p, int gen) {
    if (!p->fgraph || !p->fsrc) return;
    int r = av_buffersrc_add_frame_flags(p->fsrc, NULL, 0);
    (void)r;
    lp_filter_drain_sink(p, gen);
}

static void lp_handle_audio_frame(LpPlayer* p, AVFrame* frame, int gen) {
    if (!p->swr) return;
    int max_out = swr_get_out_samples(p->swr, frame->nb_samples) + 64;
    if (max_out <= 0) return;
    int need = max_out * LP_OUT_CH;
    if (p->atmp_cap < need) {
        float* nb = (float*)realloc(p->atmp, (size_t)need * sizeof(float));
        if (!nb) return;
        p->atmp = nb;
        p->atmp_cap = need;
    }
    uint8_t* out[1] = { (uint8_t*)p->atmp };
    int got = swr_convert(p->swr, out, max_out,
                          (const uint8_t* const*)frame->data, frame->nb_samples);
    if (got <= 0) return;

    // seek 后丢掉目标时间点之前解出的帧（按帧首时间戳判断，允许 50ms 容差）
    int64_t ts = frame->pts;
    if (ts == AV_NOPTS_VALUE) ts = frame->best_effort_timestamp;
    if (ts != AV_NOPTS_VALUE && p->drop_until_a > 0.0) {
        double pts = (double)ts * p->tbase_a - p->start_base;
        if (pts + 0.05 < p->drop_until_a) return;
    }
    lp_filter_push(p, p->atmp, got, gen);
}

static void lp_audio_decode_packet(LpPlayer* p, AVPacket* pkt, int gen) {
    if (!p->adec || !p->aframe) return;
    if (avcodec_send_packet(p->adec, pkt) < 0) return;
    for (;;) {
        int rc = avcodec_receive_frame(p->adec, p->aframe);
        if (rc < 0) break;
        if (atomic_load(&p->stop_flag) || atomic_load(&p->flush_gen) != gen
            || atomic_load(&p->seek_req)) {
            av_frame_unref(p->aframe);
            break;
        }
        lp_handle_audio_frame(p, p->aframe, gen);
        av_frame_unref(p->aframe);
    }
}

static void lp_audio_drain(LpPlayer* p, int gen) {
    if (!p->adec || !p->aframe) return;
    avcodec_send_packet(p->adec, NULL);
    for (;;) {
        int rc = avcodec_receive_frame(p->adec, p->aframe);
        if (rc < 0) break;
        if (atomic_load(&p->stop_flag) || atomic_load(&p->flush_gen) != gen
            || atomic_load(&p->seek_req)) {
            av_frame_unref(p->aframe);
            break;
        }
        lp_handle_audio_frame(p, p->aframe, gen);
        av_frame_unref(p->aframe);
    }
    if (p->swr) {
        if (p->atmp_cap < 4096 * LP_OUT_CH) {
            float* nb = (float*)realloc(p->atmp, 4096 * LP_OUT_CH * sizeof(float));
            if (nb) { p->atmp = nb; p->atmp_cap = 4096 * LP_OUT_CH; }
        }
        if (p->atmp) {
            uint8_t* out[1] = { (uint8_t*)p->atmp };
            int got = swr_convert(p->swr, out, p->atmp_cap / LP_OUT_CH, NULL, 0);
            if (got > 0) lp_filter_push(p, p->atmp, got, gen);
            lp_filter_flush(p, gen);
        }
    }
}

// ==================== 视频包队列 ====================
static int lp_pktq_push(LpPlayer* p, AVPacket* pkt, int gen) {
    for (;;) {
        if (atomic_load(&p->stop_flag)) return 0;
        if (atomic_load(&p->flush_gen) != gen) return 0;
        if (atomic_load(&p->seek_req)) return 0;
        int playing = (atomic_load(&p->state) == LP_PLAYING);
        if (!playing && !atomic_load(&p->preview_active)) {
            // 暂停/预览结束：持包等待（不丢包，恢复播放时继续入队；seek/stop 时由上面的检查退出）
            lp_sleep_ms(5);
            continue;
        }
        lp_mutex_lock(&p->pktq_lock);
        if (p->pktq_count < p->pktq_cap) {
            p->pktq[p->pktq_w] = pkt;
            p->pktq_w = (p->pktq_w + 1) % p->pktq_cap;
            p->pktq_count++;
            lp_cond_broadcast(&p->pktq_cond);
            lp_mutex_unlock(&p->pktq_lock);
            return 1;
        }
        lp_cond_wait_ms(&p->pktq_cond, &p->pktq_lock, 25);
        lp_mutex_unlock(&p->pktq_lock);
    }
}

// 返回 1=取到（*out 可能为 NULL=EOF 哨兵）；0=超时/状态非播放；-1=停止/seek/换代
static int lp_pktq_pop(LpPlayer* p, AVPacket** out, int gen) {
    for (;;) {
        if (atomic_load(&p->stop_flag)) return -1;
        if (atomic_load(&p->flush_gen) != gen) return -1;
        if (atomic_load(&p->seek_req)) return -1;
        int playing = (atomic_load(&p->state) == LP_PLAYING);
        if (!playing && !atomic_load(&p->preview_active)) return 0;
        lp_mutex_lock(&p->pktq_lock);
        if (p->pktq_count > 0) {
            AVPacket* pk = p->pktq[p->pktq_r];
            p->pktq_r = (p->pktq_r + 1) % p->pktq_cap;
            p->pktq_count--;
            lp_cond_broadcast(&p->pktq_cond);
            lp_mutex_unlock(&p->pktq_lock);
            *out = pk;
            return 1;
        }
        lp_cond_wait_ms(&p->pktq_cond, &p->pktq_lock, 20);
        lp_mutex_unlock(&p->pktq_lock);
    }
}

// ==================== 视频解码/定帧/发布 ====================
// vdec 换轨与解码线程互斥：video 线程所有解码器调用都经下面三个小函数
static int lp_vdec_send(LpPlayer* p, AVPacket* pkt) {
    lp_mutex_lock(&p->vdec_lock);
    int rc = p->vdec ? avcodec_send_packet(p->vdec, pkt) : AVERROR(EINVAL);
    lp_mutex_unlock(&p->vdec_lock);
    return rc;
}

static int lp_vdec_recv(LpPlayer* p, AVFrame* fr) {
    lp_mutex_lock(&p->vdec_lock);
    int rc = p->vdec ? avcodec_receive_frame(p->vdec, fr) : AVERROR(EINVAL);
    lp_mutex_unlock(&p->vdec_lock);
    return rc;
}

static void lp_vdec_flush(LpPlayer* p) {
    lp_mutex_lock(&p->vdec_lock);
    if (p->vdec) avcodec_flush_buffers(p->vdec);
    lp_mutex_unlock(&p->vdec_lock);
}

static void lp_publish_frame(LpPlayer* p, const uint8_t* src, int w, int h, double pts) {
    size_t need = (size_t)w * (size_t)h * 4;
    lp_mutex_lock(&p->frame_lock);
    if ((size_t)p->frame_cap < need) {
        uint8_t* nb = (uint8_t*)realloc(p->frame_buf, need);
        if (nb) { p->frame_buf = nb; p->frame_cap = (int)need; }
    }
    if (p->frame_buf && (size_t)p->frame_cap >= need) {
        memcpy(p->frame_buf, src, need);
        p->frame_w = w;
        p->frame_h = h;
        p->frame_pts = pts;
        atomic_fetch_add(&p->frame_seq, 1);
    }
    lp_mutex_unlock(&p->frame_lock);
}

// 顺时针旋转 RGBA 像素（rot = 90 / 180 / 270）
static void lp_rotate_rgba(const uint8_t* src, uint8_t* dst, int sw, int sh, int rot) {
    if (rot == 180) {
        for (int y = 0; y < sh; y++) {
            const uint32_t* srow = (const uint32_t*)(src + (size_t)y * sw * 4);
            uint32_t* drow = (uint32_t*)(dst + (size_t)(sh - 1 - y) * sw * 4);
            for (int x = 0; x < sw; x++) drow[sw - 1 - x] = srow[x];
        }
    } else if (rot == 90) {
        int dw = sh;
        uint32_t* d = (uint32_t*)dst;
        for (int y = 0; y < sh; y++) {
            const uint32_t* srow = (const uint32_t*)(src + (size_t)y * sw * 4);
            int dx = sh - 1 - y;
            for (int x = 0; x < sw; x++) d[(size_t)x * dw + dx] = srow[x];
        }
    } else if (rot == 270) {
        int dw = sh;
        uint32_t* d = (uint32_t*)dst;
        for (int y = 0; y < sh; y++) {
            const uint32_t* srow = (const uint32_t*)(src + (size_t)y * sw * 4);
            int dy = sw - 1;
            for (int x = 0; x < sw; x++) d[(size_t)(dy - x) * dw + y] = srow[x];
        }
    }
}

static void lp_process_video_frame(LpPlayer* p, AVFrame* frame, int gen) {
    int w = frame->width;
    int h = frame->height;
    if (w <= 0 || h <= 0) return;

    int64_t ts = frame->pts;
    if (ts == AV_NOPTS_VALUE) ts = frame->best_effort_timestamp;
    double pts = p->last_vpts;
    if (ts != AV_NOPTS_VALUE) pts = (double)ts * p->tbase_v - p->start_base;
    if (pts < 0) pts = 0;
    p->last_vpts = pts;

    p->sws = sws_getCachedContext(p->sws, w, h, (enum AVPixelFormat)frame->format,
                                  w, h, AV_PIX_FMT_RGBA, SWS_BILINEAR, NULL, NULL, NULL);
    if (!p->sws) return;
    size_t need = (size_t)w * (size_t)h * 4;
    if ((size_t)p->vtmp_cap < need) {
        uint8_t* nb = (uint8_t*)realloc(p->vtmp, need);
        if (!nb) return;
        p->vtmp = nb;
        p->vtmp_cap = (int)need;
    }
    uint8_t* dst[4] = { p->vtmp, NULL, NULL, NULL };
    int dststride[4] = { w * 4, 0, 0, 0 };
    sws_scale(p->sws, (const uint8_t* const*)frame->data, frame->linesize,
              0, h, dst, dststride);

    if (p->drop_until_v > 0.0 && pts + 0.05 < p->drop_until_v) return;

    // 显示旋转（手机视频常见 display matrix 90/270）
    const uint8_t* out_src = p->vtmp;
    int out_w = w;
    int out_h = h;
    if (p->rotation == 90 || p->rotation == 270) {
        out_w = h;
        out_h = w;
    }
    if (p->rotation != 0) {
        size_t need2 = (size_t)out_w * (size_t)out_h * 4;
        if ((size_t)p->vtmp2_cap < need2) {
            uint8_t* nb2 = (uint8_t*)realloc(p->vtmp2, need2);
            if (!nb2) return;
            p->vtmp2 = nb2;
            p->vtmp2_cap = (int)need2;
        }
        lp_rotate_rgba(p->vtmp, p->vtmp2, w, h, p->rotation);
        out_src = p->vtmp2;
    }

    // 预览模式（未播放/暂停时的打开首帧 / seek 预览）：不走时钟，立即发布
    if (atomic_load(&p->state) != LP_PLAYING && atomic_load(&p->preview_active)) {
        lp_publish_frame(p, out_src, out_w, out_h, pts);
        atomic_store(&p->preview_done, 1);
        atomic_store(&p->preview_active, 0);
        lp_mutex_lock(&p->lock);
        lp_cond_broadcast(&p->cond);
        lp_mutex_unlock(&p->lock);
        lp_mutex_lock(&p->pktq_lock);
        lp_cond_broadcast(&p->pktq_cond);
        lp_mutex_unlock(&p->pktq_lock);
        return;
    }

    // 按音频母时钟（或墙钟）定帧：未到点小睡，晚太多就丢
    for (;;) {
        if (atomic_load(&p->stop_flag)) return;
        if (atomic_load(&p->flush_gen) != gen) return;
        if (atomic_load(&p->seek_req)) return;
        int st = atomic_load(&p->state);
        if (st != LP_PLAYING) {
            if (atomic_load(&p->preview_active)) return;  // 转预览：丢这帧
            if (st == LP_PAUSED) return;                  // 暂停：丢这帧，避免卡住解码线程
            if (st == LP_ENDED || st == LP_STOPPED) return;
            lp_sleep_ms(5);
            continue;
        }
        double now = lp_clock_now(p);
        if (now >= pts - 0.012) {
            if (now - pts > 0.08) return;   // 迟到超过 80ms：丢帧保同步
            break;
        }
        lp_sleep_ms(3);
    }
    lp_publish_frame(p, out_src, out_w, out_h, pts);
}

LP_THREAD_FN(video_thread_main) {
    LP_THREAD_ARG();
    if (!p->vdec || !p->vframe) return 0;

    int seen_gen = atomic_load(&p->flush_gen);
    int eof_sent = 0;

    while (!atomic_load(&p->stop_flag)) {
        int gen = atomic_load(&p->flush_gen);
        if (gen != seen_gen) {
            lp_vdec_flush(p);
            seen_gen = gen;
            eof_sent = 0;
            lp_mutex_lock(&p->lock);
            double d = p->clock_base;
            p->drop_until_v = d;
            lp_mutex_unlock(&p->lock);
            continue;
        }
        if (atomic_load(&p->state) != LP_PLAYING && !atomic_load(&p->preview_active)) {
            lp_mutex_lock(&p->lock);
            if (!atomic_load(&p->stop_flag) && atomic_load(&p->flush_gen) == seen_gen
                && atomic_load(&p->state) != LP_PLAYING && !atomic_load(&p->preview_active)) {
                lp_cond_wait_ms(&p->cond, &p->lock, 25);
            }
            lp_mutex_unlock(&p->lock);
            continue;
        }

        AVPacket* pkt = NULL;
        int r = lp_pktq_pop(p, &pkt, gen);
        if (r <= 0) continue;
        // 自动变量 pkt 用完后释放；哨兵 NULL 触发解码器 flush
        if (pkt != NULL) {
            int rc = lp_vdec_send(p, pkt);
            av_packet_free(&pkt);
            if (rc < 0 && rc != AVERROR(EAGAIN)) {
                continue;
            }
        } else {
            if (!eof_sent) {
                lp_vdec_send(p, NULL);
                eof_sent = 1;
            }
        }

        for (;;) {
            if (atomic_load(&p->stop_flag)) break;
            if (atomic_load(&p->flush_gen) != gen) break;
            if (atomic_load(&p->seek_req)) break;
            int rc = lp_vdec_recv(p, p->vframe);
            if (rc == AVERROR(EAGAIN)) break;
            if (rc == AVERROR_EOF) {
                if (eof_sent && !atomic_load(&p->video_eof)) {
                    atomic_store(&p->video_eof, 1);
                    lp_mutex_lock(&p->lock);
                    lp_cond_broadcast(&p->cond);
                    lp_mutex_unlock(&p->lock);
                }
                break;
            }
            if (rc < 0) break;
            lp_process_video_frame(p, p->vframe, gen);
            av_frame_unref(p->vframe);
            if (atomic_load(&p->state) != LP_PLAYING && !atomic_load(&p->preview_active)) break;
        }
    }
    return 0;
}

// ==================== demux 线程 ====================
static void lp_do_seek(LpPlayer* p, double target) {
    int64_t ts = (int64_t)((target + p->start_base) * AV_TIME_BASE);
    int rc = av_seek_frame(p->fmt, -1, ts, AVSEEK_FLAG_BACKWARD);
    if (rc < 0) rc = av_seek_frame(p->fmt, -1, ts, 0);

    if (p->adec) avcodec_flush_buffers(p->adec);
    // 待切换音轨 / 视频轨：在 seek 冲刷前换解码器（新解码器打开成功才替换，失败保留原轨）
    int req = atomic_load(&p->audio_track_req);
    if (req >= 0) {
        atomic_store(&p->audio_track_req, -1);
        if (req != atomic_load(&p->audio_track_cur)) {
            if (!lp_select_audio_track(p, req)) {
                snprintf(p->err, sizeof(p->err), "切换音轨失败");
                lp_push_event(p, LP_EVT_ERROR);
            }
        }
    }
    int vreq = atomic_load(&p->video_track_req);
    if (vreq >= 0) {
        atomic_store(&p->video_track_req, -1);
        if (vreq != atomic_load(&p->video_track_cur)) {
            if (!lp_select_video_track(p, vreq)) {
                snprintf(p->err, sizeof(p->err), "切换视频轨失败");
                lp_push_event(p, LP_EVT_ERROR);
            }
        }
    }
    if (p->adec) avcodec_flush_buffers(p->adec);
    if (p->swr) swr_init(p->swr);
    lp_filter_destroy(p);
    if (p->aframe) av_frame_unref(p->aframe);
    p->drop_until_a = target;
    p->drop_until_v = target;
    p->last_vpts = target;
    p->eof_reached = 0;

    lp_pktq_clear(p);
    lp_ring_clear(p);
    atomic_store(&p->audio_eof, 0);
    atomic_store(&p->video_eof, 0);
    atomic_fetch_add(&p->flush_gen, 1);   // 令 video 线程自行 flush 解码器

    lp_mutex_lock(&p->lock);
    atomic_store(&p->seek_req, 0);
    lp_cond_broadcast(&p->cond);
    lp_mutex_unlock(&p->lock);
    lp_wake_all(p);
}

// EOF 收尾：等音频播完 + 视频放完，决定循环或结束
static void lp_demux_end_wait(LpPlayer* p) {
    // 预览模式（未播放/暂停）走到 EOF：等视频线程冲刷完（或首帧已出）就收工
    if (atomic_load(&p->state) != LP_PLAYING) {
        while (!atomic_load(&p->stop_flag) && !atomic_load(&p->seek_req)) {
            if (!atomic_load(&p->preview_active)) return;
            if (atomic_load(&p->video_eof)) {
                atomic_store(&p->preview_active, 0);
                lp_wake_all(p);
                return;
            }
            lp_mutex_lock(&p->lock);
            lp_cond_wait_ms(&p->cond, &p->lock, 15);
            lp_mutex_unlock(&p->lock);
        }
        return;
    }
    for (;;) {
        if (atomic_load(&p->stop_flag)) return;
        if (atomic_load(&p->seek_req)) return;
        if (atomic_load(&p->state) != LP_PLAYING) return;

        int audio_done = 1;
        if (p->has_audio && p->audio_out_ok) {
            lp_mutex_lock(&p->ring_lock);
            int empty = (p->ring_count == 0);
            lp_mutex_unlock(&p->ring_lock);
            audio_done = atomic_load(&p->audio_eof) && empty;
        } else if (p->has_audio && !p->audio_out_ok) {
            // 无设备：音频不参与，按墙钟走完时长
            double pos = lp_clock_now(p);
            audio_done = (p->duration <= 0.0) ? 1 : (pos >= p->duration - 0.02);
        }
        int video_done = p->has_video ? (atomic_load(&p->video_eof) != 0) : 1;

        if (audio_done && video_done) {
            if (atomic_load(&p->loop_mode)) {
                lp_request_seek(p, 0.0);
                return;
            }
            lp_mutex_lock(&p->lock);
            if (atomic_load(&p->state) == LP_PLAYING) {
                atomic_store(&p->state, LP_ENDED);
                lp_cond_broadcast(&p->cond);
            }
            lp_mutex_unlock(&p->lock);
            lp_push_event(p, LP_EVT_ENDED);
            if (p->audio_out_ok && p->device_inited && p->device_running) {
                ma_device_stop(&p->device);
                p->device_running = 0;
            }
            return;
        }
        lp_mutex_lock(&p->lock);
        lp_cond_wait_ms(&p->cond, &p->lock, 10);
        lp_mutex_unlock(&p->lock);
    }
}

LP_THREAD_FN(demux_thread_main) {
    LP_THREAD_ARG();
    while (!atomic_load(&p->stop_flag)) {
        if (atomic_load(&p->seek_req)) {
            double tgt;
            lp_mutex_lock(&p->lock);
            tgt = p->seek_target;
            lp_mutex_unlock(&p->lock);
            lp_do_seek(p, tgt);
            continue;
        }
        int st = atomic_load(&p->state);
        if (st != LP_PLAYING && !atomic_load(&p->preview_active)) {
            lp_mutex_lock(&p->lock);
            if (!atomic_load(&p->stop_flag) && !atomic_load(&p->seek_req)
                && atomic_load(&p->state) == st && !atomic_load(&p->preview_active)) {
                lp_cond_wait_ms(&p->cond, &p->lock, 30);
            }
            lp_mutex_unlock(&p->lock);
            continue;
        }
        if (p->eof_reached) {
            lp_demux_end_wait(p);
            continue;
        }

        int gen = atomic_load(&p->flush_gen);
        AVPacket* pkt = av_packet_alloc();
        if (!pkt) { lp_sleep_ms(5); continue; }
        int rc = av_read_frame(p->fmt, pkt);
        if (rc < 0) {
            av_packet_free(&pkt);
            if (atomic_load(&p->seek_req) || atomic_load(&p->stop_flag)) continue;
            if (rc == AVERROR(EAGAIN)) { lp_sleep_ms(5); continue; }
            if (rc == AVERROR_EXIT) continue;

            // EOF 或读取错误：冲刷音频解码器并给视频队列放 EOF 哨兵
            p->eof_reached = 1;
            lp_audio_drain(p, gen);
            atomic_store(&p->audio_eof, 1);
            if (p->has_video) {
                if (!lp_pktq_push(p, NULL, gen)) {
                    // 队列被 seek/停止打断：恢复 eof 状态让循环重来
                    p->eof_reached = 0;
                    atomic_store(&p->audio_eof, 0);
                }
            }
            if (rc != AVERROR_EOF && rc != AVERROR_EXIT) {
                char eb[128];
                lp_format_av_error(rc, eb, sizeof(eb));
                snprintf(p->err, sizeof(p->err), "读取出错: %s", eb);
                lp_push_event(p, LP_EVT_ERROR);
            }
            continue;
        }

        if (pkt->stream_index == p->astream) {
            if (p->has_audio && p->audio_out_ok) {
                lp_audio_decode_packet(p, pkt, gen);
            }
            av_packet_free(&pkt);
        } else if (pkt->stream_index == p->vstream) {
            if (!lp_pktq_push(p, pkt, gen)) {
                av_packet_free(&pkt);
            }
        } else {
            av_packet_free(&pkt);
        }
    }
    return 0;
}

// ==================== 打开/关闭 ====================
static void lp_free_player(LpPlayer* p) {
    if (!p) return;
    if (p->th_demux_started || p->th_video_started) {
        atomic_store(&p->stop_flag, 1);
        lp_wake_all(p);
        if (p->th_demux_started) {
            lp_thread_join(&p->th_demux);
            p->th_demux_started = 0;
        }
        if (p->th_video_started) {
            lp_thread_join(&p->th_video);
            p->th_video_started = 0;
        }
    }
    if (p->device_inited) {
        if (p->device_running) { ma_device_stop(&p->device); p->device_running = 0; }
        ma_device_uninit(&p->device);
        p->device_inited = 0;
    }
    lp_pktq_clear(p);
    free(p->pktq); p->pktq = NULL;
    free(p->ring); p->ring = NULL;
    free(p->frame_buf); p->frame_buf = NULL;
    free(p->vtmp); p->vtmp = NULL;
    free(p->vtmp2); p->vtmp2 = NULL;
    free(p->atmp); p->atmp = NULL;
    lp_filter_destroy(p);
    if (p->ffrm) { av_frame_free(&p->ffrm); }
    if (p->sws) { sws_freeContext(p->sws); p->sws = NULL; }
    if (p->swr) { swr_free(&p->swr); }
    if (p->aframe) { av_frame_free(&p->aframe); }
    if (p->vframe) { av_frame_free(&p->vframe); }
    if (p->adec) avcodec_free_context(&p->adec);
    if (p->vdec) avcodec_free_context(&p->vdec);
    free(p->src_path); p->src_path = NULL;
    free(p->src_headers); p->src_headers = NULL;
    if (p->fmt) avformat_close_input(&p->fmt);
    lp_mutex_lock(&p->sub_lock);
    for (int i = 0; i < p->sub_count; i++) free(p->subs[i].text);
    free(p->subs);
    p->subs = NULL;
    p->sub_count = 0;
    p->sub_cap = 0;
    lp_mutex_unlock(&p->sub_lock);
    lp_mutex_destroy(&p->sub_lock);
    lp_mutex_destroy(&p->vdec_lock);
    lp_mutex_destroy(&p->lock);
    lp_mutex_destroy(&p->ring_lock);
    lp_mutex_destroy(&p->pktq_lock);
    lp_mutex_destroy(&p->frame_lock);
    lp_mutex_destroy(&p->evt_lock);
    lp_cond_destroy(&p->cond);
    lp_cond_destroy(&p->ring_cond);
    lp_cond_destroy(&p->pktq_cond);
    free(p);
}

static int lp_open_decoder(LpPlayer* p, AVStream* st, AVCodecContext** out) {
    const AVCodec* codec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!codec) return 0;
    AVCodecContext* dc = avcodec_alloc_context3(codec);
    if (!dc) return 0;
    if (avcodec_parameters_to_context(dc, st->codecpar) < 0) {
        avcodec_free_context(&dc);
        return 0;
    }
    dc->pkt_timebase = st->time_base;
    if (avcodec_open2(dc, codec, NULL) < 0) {
        avcodec_free_context(&dc);
        return 0;
    }
    *out = dc;
    return 1;
}

static void lp_audio_setup_swr(LpPlayer* p) {
    if (p->swr) swr_free(&p->swr);
    if (!p->adec) return;
    AVChannelLayout out_ch = AV_CHANNEL_LAYOUT_STEREO;
    int rc = swr_alloc_set_opts2(&p->swr, &out_ch, AV_SAMPLE_FMT_FLT, LP_OUT_RATE,
                                 &p->adec->ch_layout, p->adec->sample_fmt,
                                 p->adec->sample_rate, 0, NULL);
    if (rc < 0 || !p->swr || swr_init(p->swr) < 0) {
        if (p->swr) swr_free(&p->swr);
        p->swr = NULL;
    }
}

static int lp_select_audio_track(LpPlayer* p, int idx) {
    if (idx < 0 || idx >= p->audio_count) return 0;
    AVStream* st = p->fmt->streams[p->audio_streams[idx]];
    AVCodecContext* ndc = NULL;
    if (!lp_open_decoder(p, st, &ndc)) return 0;
    // 新解码器打开成功后再替换旧的（失败保留原音轨）
    if (p->adec) avcodec_free_context(&p->adec);
    p->adec = ndc;
    p->astream = p->audio_streams[idx];
    p->tbase_a = av_q2d(st->time_base);
    p->audio_rate = ndc->sample_rate;
    p->audio_channels = ndc->ch_layout.nb_channels;
    lp_audio_setup_swr(p);
    atomic_store(&p->audio_track_cur, idx);
    return 1;
}

static void lp_build_audio_track_name(LpPlayer* p, int slot, AVStream* st, unsigned stream_idx) {
    char title[80] = "";
    char lang[32] = "";
    AVDictionaryEntry* e = av_dict_get(st->metadata, "title", NULL, 0);
    if (e && e->value) snprintf(title, sizeof(title), "%s", e->value);
    e = av_dict_get(st->metadata, "language", NULL, 0);
    if (e && e->value) snprintf(lang, sizeof(lang), "%s", e->value);
    const char* codec = avcodec_get_name(st->codecpar->codec_id);
    int ch = st->codecpar->ch_layout.nb_channels;
    if (title[0]) snprintf(p->audio_names[slot], 160, "%s · %s %dch", title, codec, ch);
    else if (lang[0]) snprintf(p->audio_names[slot], 160, "%s · %s %dch", lang, codec, ch);
    else snprintf(p->audio_names[slot], 160, "音轨 %u · %s %dch", stream_idx + 1, codec, ch);
}

static int lp_stream_rotation(AVStream* st) {
    for (int si = 0; si < st->codecpar->nb_coded_side_data; si++) {
        AVPacketSideData* sd = &st->codecpar->coded_side_data[si];
        if (sd->type == AV_PKT_DATA_DISPLAYMATRIX && sd->data
            && sd->size >= (int)(9 * sizeof(int32_t))) {
            double theta = -round(av_display_rotation_get((const int32_t*)sd->data));
            theta -= 360.0 * floor(theta / 360.0 + 0.9 / 360.0);
            int r = ((int)llround(theta) % 360 + 360) % 360;
            return (r == 90 || r == 180 || r == 270) ? r : 0;
        }
    }
    return 0;
}

static void lp_build_video_track_name(LpPlayer* p, int slot, AVStream* st, unsigned stream_idx) {
    char title[64] = "";
    char lang[32] = "";
    AVDictionaryEntry* e = av_dict_get(st->metadata, "title", NULL, 0);
    if (e && e->value) snprintf(title, sizeof(title), "%s", e->value);
    e = av_dict_get(st->metadata, "language", NULL, 0);
    if (e && e->value) snprintf(lang, sizeof(lang), "%s", e->value);
    const char* codec = avcodec_get_name(st->codecpar->codec_id);
    int w = st->codecpar->width;
    int h = st->codecpar->height;
    if (title[0]) snprintf(p->video_names[slot], 128, "%s · %dx%d %s", title, w, h, codec);
    else if (lang[0]) snprintf(p->video_names[slot], 128, "%s · %dx%d %s", lang, w, h, codec);
    else snprintf(p->video_names[slot], 128, "视频轨 %u · %dx%d %s", stream_idx + 1, w, h, codec);
}

static int lp_select_video_track(LpPlayer* p, int idx) {
    if (idx < 0 || idx >= p->video_count) return 0;
    AVStream* st = p->fmt->streams[p->video_streams[idx]];
    AVCodecContext* ndc = NULL;
    if (!lp_open_decoder(p, st, &ndc)) return 0;
    int nw = ndc->width;
    int nh = ndc->height;
    int rot = p->video_rots[idx];
    lp_mutex_lock(&p->vdec_lock);
    if (p->vdec) avcodec_free_context(&p->vdec);
    p->vdec = ndc;
    p->vstream = p->video_streams[idx];
    p->tbase_v = av_q2d(st->time_base);
    p->vw_src = nw;
    p->vh_src = nh;
    p->rotation = rot;
    if (rot == 90 || rot == 270) {
        p->width = nh;
        p->height = nw;
    } else {
        p->width = nw;
        p->height = nh;
    }
    lp_mutex_unlock(&p->vdec_lock);
    atomic_store(&p->video_track_cur, idx);
    return 1;
}

static char* lp_build_header_string(const char* headers) {
    // Leno 传进来是 "\n" 分隔的 "Key: Value" 行；FFmpeg 的 headers 选项要 CRLF
    size_t n = strlen(headers);
    char* out = (char*)malloc(n * 2 + 8);
    if (!out) return NULL;
    size_t j = 0;
    for (size_t i = 0; i < n; i++) {
        char c = headers[i];
        if (c == '\r') continue;
        if (c == '\n') {
            out[j++] = '\r';
            out[j++] = '\n';
        } else {
            out[j++] = c;
        }
    }
    if (j > 0 && (out[j - 1] != '\n')) {
        out[j++] = '\r';
        out[j++] = '\n';
    }
    out[j] = '\0';
    return out;
}

static AVDictionary* lp_build_open_opts(const char* path, const char* headers) {
    AVDictionary* opts = NULL;
    if (headers && headers[0]) {
        char* hs = lp_build_header_string(headers);
        if (hs) {
            av_dict_set(&opts, "headers", hs, 0);
            free(hs);
        }
    }
    if (path && (strncmp(path, "http://", 7) == 0 || strncmp(path, "https://", 8) == 0)) {
        av_dict_set(&opts, "rw_timeout", "15000000", 0);
        av_dict_set(&opts, "reconnect", "1", 0);
        av_dict_set(&opts, "reconnect_streamed", "1", 0);
        av_dict_set(&opts, "reconnect_delay_max", "2", 0);
    }
    return opts;
}

static char* lp_strdup_simple(const char* s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char* d = (char*)malloc(n);
    if (d) memcpy(d, s, n);
    return d;
}

LP_API void* lp_open(const char* path, const char* headers) {
    if (!path || !path[0]) {
        lp_set_global_error("路径为空");
        return NULL;
    }
    lp_ensure_net_init();

    LpPlayer* p = (LpPlayer*)calloc(1, sizeof(LpPlayer));
    if (!p) { lp_set_global_error("内存不足"); return NULL; }
    p->astream = -1;
    p->vstream = -1;
    p->sub_track = -1;
    p->src_path = lp_strdup_simple(path);
    p->src_headers = (headers && headers[0]) ? lp_strdup_simple(headers) : NULL;

    lp_mutex_init(&p->lock);
    lp_cond_init(&p->cond);
    lp_mutex_init(&p->ring_lock);
    lp_cond_init(&p->ring_cond);
    lp_mutex_init(&p->pktq_lock);
    lp_cond_init(&p->pktq_cond);
    lp_mutex_init(&p->frame_lock);
    lp_mutex_init(&p->evt_lock);
    atomic_init(&p->state, LP_STOPPED);
    atomic_init(&p->stop_flag, 0);
    atomic_init(&p->seek_req, 0);
    atomic_init(&p->loop_mode, 0);
    atomic_init(&p->volume_milli, 1000);
    atomic_init(&p->flush_gen, 0);
    atomic_init(&p->audio_eof, 0);
    atomic_init(&p->frames_played, 0ULL);
    atomic_init(&p->video_eof, 0);
    atomic_init(&p->frame_seq, 0ULL);
    atomic_init(&p->preview_active, 0);
    atomic_init(&p->preview_done, 0);
    atomic_init(&p->rate_milli, 1000);
    atomic_init(&p->audio_track_cur, 0);
    atomic_init(&p->audio_track_req, -1);
    atomic_init(&p->video_track_cur, 0);
    atomic_init(&p->video_track_req, -1);
    lp_mutex_init(&p->sub_lock);
    lp_mutex_init(&p->vdec_lock);
    p->cur_rate = 1.0;

    p->ring_cap = LP_OUT_RATE * 2;   // 2 秒缓冲
    p->ring = (float*)calloc((size_t)p->ring_cap * 2, sizeof(float));
    p->pktq_cap = 60;
    p->pktq = (AVPacket**)calloc((size_t)p->pktq_cap, sizeof(AVPacket*));
    if (!p->ring || !p->pktq) {
        lp_set_global_error("内存不足");
        lp_free_player(p);
        return NULL;
    }

    AVDictionary* opts = lp_build_open_opts(path, headers);

    int rc = avformat_open_input(&p->fmt, path, NULL, &opts);
    av_dict_free(&opts);
    if (rc < 0) {
        char eb[128];
        lp_format_av_error(rc, eb, sizeof(eb));
        snprintf(g_last_error, sizeof(g_last_error), "打开失败: %s", eb);
        lp_free_player(p);
        return NULL;
    }
    p->fmt->interrupt_callback.callback = lp_interrupt_cb;
    p->fmt->interrupt_callback.opaque = p;

    rc = avformat_find_stream_info(p->fmt, NULL);
    if (rc < 0) {
        char eb[128];
        lp_format_av_error(rc, eb, sizeof(eb));
        snprintf(g_last_error, sizeof(g_last_error), "读取流信息失败: %s", eb);
        lp_free_player(p);
        return NULL;
    }
    lp_copy_meta(p->meta_title, sizeof(p->meta_title), p->fmt->metadata, "title");
    lp_copy_meta(p->meta_artist, sizeof(p->meta_artist), p->fmt->metadata, "artist");
    lp_copy_meta(p->meta_album, sizeof(p->meta_album), p->fmt->metadata, "album");

    // 收集音轨 / 视频轨（全部入表，支持切换；跳过 attached_pic 封面图）
    p->audio_count = 0;
    p->video_count = 0;
    for (unsigned i = 0; i < p->fmt->nb_streams; i++) {
        AVStream* st = p->fmt->streams[i];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            if (p->audio_count < 32) {
                int slot = p->audio_count;
                p->audio_streams[slot] = (int)i;
                lp_build_audio_track_name(p, slot, st, i);
                p->audio_count++;
            }
        } else if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            if (st->disposition & AV_DISPOSITION_ATTACHED_PIC) continue;
            if (p->video_count < 16) {
                int vslot = p->video_count;
                p->video_streams[vslot] = (int)i;
                p->video_rots[vslot] = lp_stream_rotation(st);
                lp_build_video_track_name(p, vslot, st, i);
                p->video_count++;
            }
        }
    }
    // 收集可解析的内嵌文本字幕轨（mov_text / subrip / ass / ssa / webvtt / text）
    p->sub_stream_count = 0;
    for (unsigned i = 0; i < p->fmt->nb_streams && p->sub_stream_count < 16; i++) {
        AVStream* st = p->fmt->streams[i];
        if (st->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE) continue;
        enum AVCodecID cid = st->codecpar->codec_id;
        if (cid != AV_CODEC_ID_MOV_TEXT && cid != AV_CODEC_ID_SUBRIP && cid != AV_CODEC_ID_SRT
            && cid != AV_CODEC_ID_ASS && cid != AV_CODEC_ID_SSA
            && cid != AV_CODEC_ID_WEBVTT && cid != AV_CODEC_ID_TEXT) {
            continue;
        }
        int slot = p->sub_stream_count++;
        p->sub_streams[slot] = (int)i;
        char t[64] = "";
        char lg[32] = "";
        AVDictionaryEntry* e = av_dict_get(st->metadata, "title", NULL, 0);
        if (e && e->value) snprintf(t, sizeof(t), "%s", e->value);
        e = av_dict_get(st->metadata, "language", NULL, 0);
        if (e && e->value) snprintf(lg, sizeof(lg), "%s", e->value);
        const char* cn = avcodec_get_name(cid);
        if (t[0]) snprintf(p->sub_track_names[slot], 128, "%s · %s", t, cn);
        else if (lg[0]) snprintf(p->sub_track_names[slot], 128, "%s · %s", lg, cn);
        else snprintf(p->sub_track_names[slot], 128, "字幕轨 %d · %s", slot + 1, cn);
    }

    // 选第一条能解码的音轨 / 视频轨
    for (int k = 0; k < p->audio_count; k++) {
        if (lp_select_audio_track(p, k)) break;
    }
    for (int k = 0; k < p->video_count; k++) {
        if (lp_select_video_track(p, k)) break;
    }
    p->has_audio = p->astream >= 0 && p->adec != NULL;
    p->has_video = p->vstream >= 0 && p->vdec != NULL;
    if (!p->has_audio && !p->has_video) {
        snprintf(g_last_error, sizeof(g_last_error), "没有可播放的音轨或视频轨");
        lp_free_player(p);
        return NULL;
    }

    if (p->fmt->start_time != AV_NOPTS_VALUE) {
        p->start_base = (double)p->fmt->start_time / (double)AV_TIME_BASE;
    } else {
        p->start_base = 0.0;
    }
    if (p->start_base < 0) p->start_base = 0.0;

    p->duration = 0.0;
    if (p->fmt->duration != AV_NOPTS_VALUE && p->fmt->duration > 0) {
        p->duration = (double)p->fmt->duration / (double)AV_TIME_BASE;
    } else {
        double maxd = 0.0;
        for (unsigned i = 0; i < p->fmt->nb_streams; i++) {
            AVStream* st = p->fmt->streams[i];
            if (st->duration != AV_NOPTS_VALUE && st->duration > 0) {
                double d = (double)st->duration * av_q2d(st->time_base);
                if (d > maxd) maxd = d;
            }
        }
        p->duration = maxd;
    }

    if (p->vdec) {
        p->vframe = av_frame_alloc();
    }
    if (p->adec) {
        p->aframe = av_frame_alloc();
        if (!p->swr) lp_audio_setup_swr(p);
    }
    if (p->has_audio) {
        // 音频设备打不开（无头/无设备）也允许继续：退回墙钟 + 不解码音频
        if (p->swr) {
            ma_device_config cfg = ma_device_config_init(ma_device_type_playback);
            cfg.playback.format = ma_format_f32;
            cfg.playback.channels = LP_OUT_CH;
            cfg.sampleRate = LP_OUT_RATE;
            cfg.dataCallback = lp_audio_cb;
            cfg.pUserData = p;
            if (ma_device_init(NULL, &cfg, &p->device) == MA_SUCCESS) {
                p->device_inited = 1;
                p->audio_out_ok = 1;
            } else {
                p->audio_out_ok = 0;
            }
        }
    }

    if (lp_thread_start(&p->th_demux, demux_thread_main, p) != 0) {
        snprintf(g_last_error, sizeof(g_last_error), "创建解码线程失败");
        lp_free_player(p);
        return NULL;
    }
    p->th_demux_started = 1;
    if (p->has_video) {
        if (lp_thread_start(&p->th_video, video_thread_main, p) != 0) {
            snprintf(g_last_error, sizeof(g_last_error), "创建视频线程失败");
            lp_free_player(p);
            return NULL;
        }
        p->th_video_started = 1;
    }
    p->initialized = 1;
    // 默认加载第一条内嵌文本字幕轨（有的话）
    if (p->sub_stream_count > 0) {
        lp_extract_embedded_subs(p, 0);
    }
    // 打开后先解出首帧做画面预览（未点播放也能看到画面）
    if (p->has_video) {
        atomic_store(&p->preview_done, 0);
        atomic_store(&p->preview_active, 1);
        lp_wake_all(p);
    }
    return p;
}

LP_API void lp_close(void* h) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p) return;
    lp_free_player(p);
}

// ==================== 外挂字幕（SRT）====================
static void lp_sub_clear_locked(LpPlayer* p) {
    for (int i = 0; i < p->sub_count; i++) {
        free(p->subs[i].text);
        p->subs[i].text = NULL;
    }
    p->sub_count = 0;
}

static void lp_cue_style_defaults(LpSubCue* c) {
    c->align = 2;
    c->posx = -1.0f;
    c->posy = -1.0f;
    c->fsize = 0.0f;
    c->color = -1;
    c->bold = 0;
}

// 解析 ASS 覆盖标签（在 {...} 里）：\anN / 旧 \aN / \pos(x,y) / \fsN / \c&HBBGGRR& / \1c... / \bN
static void lp_parse_style(const char* s, double resx, double resy, LpSubCue* c) {
    if (!s || !c) return;
    if (resx <= 0.0) resx = 384.0;
    if (resy <= 0.0) resy = 288.0;
    int inBrace = 0;
    for (const char* q = s; *q; q++) {
        if (*q == '{') { inBrace = 1; continue; }
        if (*q == '}') { inBrace = 0; continue; }
        if (!inBrace || *q != '\\') continue;
        const char* t = q + 1;
        if (t[0] == 'a' && t[1] == 'n' && t[2] >= '1' && t[2] <= '9') {
            c->align = t[2] - '0';
            q = t + 2;
            continue;
        }
        if (t[0] == 'a' && t[1] >= '1' && t[1] <= '9'
            && !(t[2] >= '0' && t[2] <= '9')) {
            int a = t[1] - '0';
            int m = 0;
            if (a <= 3) m = a;
            else if (a >= 5 && a <= 7) m = a + 2;
            else if (a == 9) m = 4;
            if (m) c->align = m;
            q = t + 1;
            continue;
        }
        if (strncmp(t, "pos(", 4) == 0) {
            char* end = NULL;
            double x = strtod(t + 4, &end);
            if (end && *end == ',') {
                char* end2 = NULL;
                double y = strtod(end + 1, &end2);
                if (end2 && end2 > end + 1) {
                    c->posx = (float)(x / resx);
                    c->posy = (float)(y / resy);
                    q = end2 - 1;
                    continue;
                }
            }
        }
        if (t[0] == 'f' && t[1] == 's') {
            char* end = NULL;
            double fs = strtod(t + 2, &end);
            if (end && end > t + 2 && fs > 0.0) {
                c->fsize = (float)(fs / resy);
                q = end - 1;
                continue;
            }
        }
        if (t[0] == 'b' && t[1] >= '0' && t[1] <= '9'
            && !(t[2] >= '0' && t[2] <= '9')) {
            c->bold = (t[1] != '0') ? 1 : 0;
            q = t + 1;
            continue;
        }
        if (t[0] == 'c' || (t[0] == '1' && t[1] == 'c')) {
            const char* p = t + ((t[0] == '1') ? 2 : 1);
            if (*p == '&') {
                p++;
                if (*p == 'H' || *p == 'h') p++;
                unsigned int v = 0;
                int digits = 0;
                while (digits < 6) {
                    char ch = *p;
                    int hv = -1;
                    if (ch >= '0' && ch <= '9') hv = ch - '0';
                    else if (ch >= 'a' && ch <= 'f') hv = ch - 'a' + 10;
                    else if (ch >= 'A' && ch <= 'F') hv = ch - 'A' + 10;
                    if (hv < 0) break;
                    v = v * 16u + (unsigned int)hv;
                    p++;
                    digits++;
                }
                if (digits > 0) {
                    int bb = (int)((v >> 16) & 0xFF);
                    int gg = (int)((v >> 8) & 0xFF);
                    int rr = (int)(v & 0xFF);
                    c->color = (rr << 16) | (gg << 8) | bb;
                    q = p - 1;
                    continue;
                }
            }
        }
    }
}

static void lp_sub_add_locked(LpPlayer* p, double st, double en, const char* text,
                              const LpSubCue* stl) {
    if (!text || !text[0] || en <= st) return;
    if (p->sub_count == p->sub_cap) {
        int ncap = p->sub_cap ? p->sub_cap * 2 : 64;
        LpSubCue* nb = (LpSubCue*)realloc(p->subs, (size_t)ncap * sizeof(LpSubCue));
        if (!nb) return;
        p->subs = nb;
        p->sub_cap = ncap;
    }
    size_t L = strlen(text);
    char* t = (char*)malloc(L + 1);
    if (!t) return;
    memcpy(t, text, L + 1);
    LpSubCue* c = &p->subs[p->sub_count];
    if (stl) *c = *stl;
    else lp_cue_style_defaults(c);
    c->start = st;
    c->end = en;
    c->text = t;
    if (c->align < 1 || c->align > 9) c->align = 2;
    p->sub_count++;
}

static int lp_parse_ts(const char* s, const char* end, double* out) {
    int part[3] = { 0, 0, 0 };
    int n = 0;
    const char* q = s;
    while (q < end && n < 3) {
        while (q < end && (*q == ' ' || *q == '\t')) q++;
        if (q >= end || !isdigit((unsigned char)*q)) break;
        int v = 0;
        while (q < end && isdigit((unsigned char)*q)) { v = v * 10 + (*q - '0'); q++; }
        part[n++] = v;
        if (q < end && *q == ':') q++;
        else break;
    }
    if (n < 2) return 0;
    int h = 0, m = 0, sec = 0;
    if (n == 3) { h = part[0]; m = part[1]; sec = part[2]; }
    else { m = part[0]; sec = part[1]; }
    long ms = 0;
    if (q < end && (*q == ',' || *q == '.')) {
        q++;
        int mult = 100;
        while (q < end && isdigit((unsigned char)*q) && mult > 0) {
            ms += (*q - '0') * mult;
            mult /= 10;
            q++;
        }
    }
    *out = (double)h * 3600.0 + (double)m * 60.0 + (double)sec + (double)ms / 1000.0;
    return 1;
}

static void lp_strip_sub_tags(char* s) {
    char* r = s;
    char* w = s;
    int inBrace = 0;
    int inAngle = 0;
    while (*r) {
        if (*r == '{') { inBrace = 1; r++; continue; }
        if (*r == '}' && inBrace) { inBrace = 0; r++; continue; }
        if (*r == '<') { inAngle = 1; r++; continue; }
        if (*r == '>' && inAngle) { inAngle = 0; r++; continue; }
        if (!inBrace && !inAngle) *w++ = *r;
        r++;
    }
    *w = '\0';
}

static int lp_cue_cmp(const void* a, const void* b) {
    const LpSubCue* x = (const LpSubCue*)a;
    const LpSubCue* y = (const LpSubCue*)b;
    if (x->start < y->start) return -1;
    if (x->start > y->start) return 1;
    return 0;
}

static void lp_buf_append(char** buf, size_t* len, size_t* cap, const char* add) {
    if (!add || !add[0]) return;
    size_t al = strlen(add);
    if (*len + al + 2 > *cap) {
        size_t nc = (*len + al + 2) * 2;
        char* nb = (char*)realloc(*buf, nc);
        if (!nb) return;
        *buf = nb;
        *cap = nc;
    }
    if (*len > 0) (*buf)[(*len)++] = '\n';
    memcpy(*buf + *len, add, al + 1);
    *len += al;
}

// 解析内嵌文本字幕轨（mov_text / subrip / ass / ssa / webvtt / text）：整轨解码进 cues
static int lp_extract_embedded_subs(LpPlayer* p, int track_idx) {
    if (!p || track_idx < 0 || track_idx >= p->sub_stream_count || !p->src_path) return -1;
    int target = p->sub_streams[track_idx];
    AVDictionary* opts = lp_build_open_opts(p->src_path, p->src_headers);
    AVFormatContext* fmt = NULL;
    int rc = avformat_open_input(&fmt, p->src_path, NULL, &opts);
    av_dict_free(&opts);
    if (rc < 0 || !fmt) return -1;
    if (avformat_find_stream_info(fmt, NULL) < 0 || target >= (int)fmt->nb_streams) {
        avformat_close_input(&fmt);
        return -1;
    }
    AVStream* st = fmt->streams[target];
    const AVCodec* codec = avcodec_find_decoder(st->codecpar->codec_id);
    AVCodecContext* dc = codec ? avcodec_alloc_context3(codec) : NULL;
    if (!codec || !dc) {
        if (dc) avcodec_free_context(&dc);
        avformat_close_input(&fmt);
        return -1;
    }
    if (avcodec_parameters_to_context(dc, st->codecpar) < 0
        || avcodec_open2(dc, codec, NULL) < 0) {
        avcodec_free_context(&dc);
        avformat_close_input(&fmt);
        return -1;
    }
    dc->pkt_timebase = st->time_base;
    double tb = av_q2d(st->time_base);
    double base0 = 0.0;
    if (fmt->start_time != AV_NOPTS_VALUE && fmt->start_time > 0) {
        base0 = (double)fmt->start_time / (double)AV_TIME_BASE;
    }
    // 脚本分辨率（ASS \pos/\fs 用）：来自流 extradata 里的 [Script Info] PlayResX/Y，缺省 384x288
    double resx = 384.0, resy = 288.0;
    if (st->codecpar->extradata && st->codecpar->extradata_size > 0) {
        int es = st->codecpar->extradata_size;
        char* eh = (char*)malloc((size_t)es + 1);
        if (eh) {
            memcpy(eh, st->codecpar->extradata, (size_t)es);
            eh[es] = '\0';
            char* pxx = strstr(eh, "PlayResX:");
            if (pxx) {
                double v = atof(pxx + 9);
                if (v > 0.0) resx = v;
            }
            char* pyy = strstr(eh, "PlayResY:");
            if (pyy) {
                double v = atof(pyy + 9);
                if (v > 0.0) resy = v;
            }
            free(eh);
        }
    }

    LpSubCue* cues = NULL;
    int count = 0, cap = 0;
    AVPacket* pkt = av_packet_alloc();
    while (pkt && av_read_frame(fmt, pkt) >= 0) {
        if (pkt->stream_index == target) {
            AVSubtitle sub;
            memset(&sub, 0, sizeof(sub));
            int got = 0;
            if (avcodec_decode_subtitle2(dc, &sub, &got, pkt) >= 0 && got) {
                char* text = NULL;
                size_t tlen = 0, tcap = 0;
                LpSubCue stl;
                lp_cue_style_defaults(&stl);
                for (unsigned ri = 0; ri < sub.num_rects; ri++) {
                    AVSubtitleRect* rect = sub.rects ? sub.rects[ri] : NULL;
                    if (!rect) continue;
                    const char* raw = NULL;
                    if (rect->type == SUBTITLE_ASS && rect->ass) {
                        const char* q = rect->ass;
                        int commas = 0;
                        while (*q && commas < 8) {
                            if (*q == ',') commas++;
                            q++;
                        }
                        raw = q;
                    } else if (rect->type == SUBTITLE_TEXT && rect->text) {
                        raw = rect->text;
                    }
                    if (!raw || !raw[0]) continue;
                    lp_parse_style(raw, resx, resy, &stl);
                    char clean[4096];
                    size_t o = 0;
                    for (size_t k = 0; raw[k] && o + 2 < sizeof(clean); k++) {
                        if (raw[k] == '\\' && (raw[k + 1] == 'N' || raw[k + 1] == 'n')) {
                            clean[o++] = '\n';
                            k++;
                        } else if (raw[k] == '\\' && raw[k + 1] == 'h') {
                            clean[o++] = ' ';
                            k++;
                        } else {
                            clean[o++] = raw[k];
                        }
                    }
                    clean[o] = '\0';
                    lp_strip_sub_tags(clean);
                    char* q2 = clean;
                    while (*q2 == ' ' || *q2 == '\t' || *q2 == '\n') q2++;
                    size_t l2 = strlen(q2);
                    while (l2 > 0 && (q2[l2 - 1] == '\n' || q2[l2 - 1] == ' '
                                      || q2[l2 - 1] == '\t')) {
                        q2[--l2] = '\0';
                    }
                    if (l2 > 0) lp_buf_append(&text, &tlen, &tcap, q2);
                }
                if (text && tlen > 0) {
                    double base = 0.0;
                    if (sub.pts != AV_NOPTS_VALUE) {
                        base = (double)sub.pts / (double)AV_TIME_BASE;
                    } else if (pkt->pts != AV_NOPTS_VALUE) {
                        base = (double)pkt->pts * tb;
                    }
                    double s_sec = base + (double)sub.start_display_time / 1000.0;
                    double e_sec = base + (double)sub.end_display_time / 1000.0;
                    if (e_sec <= s_sec && pkt->duration > 0) {
                        e_sec = s_sec + (double)pkt->duration * tb;
                    }
                    s_sec -= base0;
                    e_sec -= base0;
                    if (s_sec < 0.0) s_sec = 0.0;
                    if (e_sec <= s_sec) e_sec = s_sec + 2.0;
                    if (count == cap) {
                        int nc = cap ? cap * 2 : 32;
                        LpSubCue* nb = (LpSubCue*)realloc(cues, (size_t)nc * sizeof(LpSubCue));
                        if (nb) { cues = nb; cap = nc; }
                    }
                    if (count < cap) {
                        char* t = (char*)malloc(tlen + 1);
                        if (t) {
                            memcpy(t, text, tlen + 1);
                            cues[count] = stl;
                            cues[count].start = s_sec;
                            cues[count].end = e_sec;
                            cues[count].text = t;
                            if (cues[count].align < 1 || cues[count].align > 9) cues[count].align = 2;
                            count++;
                        }
                    }
                    free(text);
                } else {
                    free(text);
                }
                avsubtitle_free(&sub);
            } else if (got) {
                avsubtitle_free(&sub);
            }
        }
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    avcodec_free_context(&dc);
    avformat_close_input(&fmt);

    if (count > 1) qsort(cues, (size_t)count, sizeof(LpSubCue), lp_cue_cmp);
    for (int i = 0; i < count; i++) {
        if (cues[i].end <= cues[i].start) {
            if (i + 1 < count && cues[i + 1].start > cues[i].start) {
                cues[i].end = cues[i + 1].start;
            } else {
                cues[i].end = cues[i].start + 5.0;
            }
        }
    }

    lp_mutex_lock(&p->sub_lock);
    lp_sub_clear_locked(p);
    free(p->subs);
    p->subs = cues;
    p->sub_count = count;
    p->sub_cap = cap;
    p->sub_track = track_idx;
    lp_mutex_unlock(&p->sub_lock);
    return count;
}

// ==================== 播放控制 ====================
LP_API int lp_play(void* h) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p || !p->initialized) return 0;
    int st = atomic_load(&p->state);
    if (st == LP_PLAYING) return 1;
    if (st == LP_ENDED) {
        lp_request_seek(p, 0.0);
    }
    lp_mutex_lock(&p->lock);
    if (st == LP_PAUSED || st == LP_STOPPED) {
        p->wall_start_ms = lp_now_ms();   // 从暂停/停止恢复：墙钟从现在继续
    }
    atomic_store(&p->preview_active, 0);
    atomic_store(&p->state, LP_PLAYING);
    lp_cond_broadcast(&p->cond);
    lp_mutex_unlock(&p->lock);
    lp_mutex_lock(&p->ring_lock);
    lp_cond_broadcast(&p->ring_cond);
    lp_mutex_unlock(&p->ring_lock);
    lp_mutex_lock(&p->pktq_lock);
    lp_cond_broadcast(&p->pktq_cond);
    lp_mutex_unlock(&p->pktq_lock);
    if (p->audio_out_ok && p->device_inited && !p->device_running) {
        if (ma_device_start(&p->device) == MA_SUCCESS) p->device_running = 1;
    }
    return 1;
}

LP_API int lp_pause(void* h) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p || !p->initialized) return 0;
    if (atomic_load(&p->state) != LP_PLAYING) return 1;
    lp_mutex_lock(&p->lock);
    if (atomic_load(&p->state) == LP_PLAYING) {
        if (!(p->has_audio && p->audio_out_ok)) {
            p->wall_base = lp_wall_pos_locked(p);
        }
        atomic_store(&p->state, LP_PAUSED);
        lp_cond_broadcast(&p->cond);
    }
    lp_mutex_unlock(&p->lock);
    // 停设备（在锁外，避免回调里取锁造成互等）；音频时钟随之停住
    if (p->audio_out_ok && p->device_inited && p->device_running) {
        ma_device_stop(&p->device);
        p->device_running = 0;
    }
    lp_wake_all(p);
    return 1;
}

LP_API int lp_stop(void* h) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p || !p->initialized) return 0;
    lp_mutex_lock(&p->lock);
    p->wall_base = 0.0;
    p->wall_start_ms = lp_now_ms();
    atomic_store(&p->state, LP_STOPPED);
    lp_cond_broadcast(&p->cond);
    lp_mutex_unlock(&p->lock);
    if (p->audio_out_ok && p->device_inited && p->device_running) {
        ma_device_stop(&p->device);
        p->device_running = 0;
    }
    lp_request_seek(p, 0.0);
    lp_wake_all(p);
    return 1;
}

LP_API int lp_seek(void* h, double sec) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p || !p->initialized) return 0;
    lp_request_seek(p, sec);
    return 1;
}

LP_API int lp_state(void* h) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p) return LP_STOPPED;
    return atomic_load(&p->state);
}

LP_API int lp_set_loop(void* h, int loop) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p) return 0;
    atomic_store(&p->loop_mode, loop ? 1 : 0);
    return 1;
}

LP_API int lp_set_volume(void* h, double vol) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p) return 0;
    if (vol < 0.0) vol = 0.0;
    if (vol > 1.0) vol = 1.0;
    atomic_store(&p->volume_milli, (int)(vol * 1000.0 + 0.5));
    return 1;
}

LP_API double lp_get_volume(void* h) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p) return 0.0;
    return (double)atomic_load(&p->volume_milli) / 1000.0;
}

LP_API double lp_position(void* h) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p) return 0.0;
    double pos = lp_clock_now(p);
    if (pos < 0.0) pos = 0.0;
    if (p->duration > 0.0 && pos > p->duration) pos = p->duration;
    return pos;
}

LP_API double lp_duration(void* h) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p) return 0.0;
    return p->duration;
}

LP_API int lp_has_audio(void* h) {
    LpPlayer* p = (LpPlayer*)h;
    return p ? (p->has_audio ? 1 : 0) : 0;
}

LP_API int lp_has_video(void* h) {
    LpPlayer* p = (LpPlayer*)h;
    return p ? (p->has_video ? 1 : 0) : 0;
}

LP_API int lp_width(void* h) {
    LpPlayer* p = (LpPlayer*)h;
    return p ? p->width : 0;
}

LP_API int lp_height(void* h) {
    LpPlayer* p = (LpPlayer*)h;
    return p ? p->height : 0;
}

// 1 = 正在等数据（播放中且音频环快空、还没到 EOF）——网络流给 UI 转圈用
LP_API int lp_buffering(void* h) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p || atomic_load(&p->state) != LP_PLAYING) return 0;
    if (!(p->has_audio && p->audio_out_ok)) return 0;
    if (atomic_load(&p->audio_eof)) return 0;
    lp_mutex_lock(&p->ring_lock);
    int cnt = p->ring_count;
    lp_mutex_unlock(&p->ring_lock);
    return cnt < LP_OUT_RATE / 3 ? 1 : 0;   // 低于 1/3 秒算在缓冲
}

// 倍速（0.5 ~ 2.0，保持音高）：重新定位到当前位置后按新速度继续
LP_API int lp_set_rate(void* h, double rate) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p || !p->initialized) return 0;
    if (rate < 0.5) rate = 0.5;
    if (rate > 2.0) rate = 2.0;
    if (fabs(rate - p->cur_rate) < 0.0005) return 1;
    int st = atomic_load(&p->state);
    double pos;
    if (st == LP_ENDED) {
        pos = 0.0;
    } else {
        pos = lp_clock_now(p);
    }
    lp_mutex_lock(&p->lock);
    p->cur_rate = rate;
    atomic_store(&p->rate_milli, (int)(rate * 1000.0 + 0.5));
    lp_mutex_unlock(&p->lock);
    lp_request_seek(p, pos);
    return 1;
}

LP_API double lp_get_rate(void* h) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p) return 1.0;
    lp_mutex_lock(&p->lock);
    double r = p->cur_rate;
    lp_mutex_unlock(&p->lock);
    return r;
}

LP_API const char* lp_meta_title(void* h) {
    LpPlayer* p = (LpPlayer*)h;
    return p ? p->meta_title : "";
}

LP_API const char* lp_meta_artist(void* h) {
    LpPlayer* p = (LpPlayer*)h;
    return p ? p->meta_artist : "";
}

LP_API const char* lp_meta_album(void* h) {
    LpPlayer* p = (LpPlayer*)h;
    return p ? p->meta_album : "";
}

// 显示旋转（顺时针 0/90/180/270）
LP_API int lp_rotation(void* h) {
    LpPlayer* p = (LpPlayer*)h;
    return p ? p->rotation : 0;
}

LP_API unsigned long long lp_frame_seq(void* h) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p) return 0;
    return (unsigned long long)atomic_load(&p->frame_seq);
}

LP_API double lp_frame_pts(void* h) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p) return 0.0;
    lp_mutex_lock(&p->frame_lock);
    double v = p->frame_pts;
    lp_mutex_unlock(&p->frame_lock);
    return v;
}

LP_API int lp_frame_copy(void* h, void* dst, int cap) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p || !dst || cap <= 0) return 0;
    int copied = 0;
    lp_mutex_lock(&p->frame_lock);
    if (p->frame_buf && p->frame_w > 0 && p->frame_h > 0) {
        size_t bytes = (size_t)p->frame_w * (size_t)p->frame_h * 4;
        if (bytes <= (size_t)cap) {
            memcpy(dst, p->frame_buf, bytes);
            copied = (int)bytes;
        }
    }
    lp_mutex_unlock(&p->frame_lock);
    return copied;
}

LP_API int lp_poll_event(void* h) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p) return 0;
    int ev = 0;
    lp_mutex_lock(&p->evt_lock);
    if (p->evt_count > 0) {
        ev = p->events[p->evt_r];
        p->evt_r = (p->evt_r + 1) % 32;
        p->evt_count--;
    }
    lp_mutex_unlock(&p->evt_lock);
    return ev;
}

LP_API const char* lp_error(void* h) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p) return "";
    return p->err;
}

LP_API const char* lp_last_error(void) {
    return g_last_error;
}

// ==================== 外挂字幕 / 多音轨 API ====================
LP_API int lp_subtitle_load(void* h, const char* path) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p || !path || !path[0]) return -1;
    FILE* f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 16 * 1024 * 1024) { fclose(f); return -1; }
    char* buf = (char*)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return -1; }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[rd] = '\0';

    char* cur = buf;
    if ((unsigned char)cur[0] == 0xEF && (unsigned char)cur[1] == 0xBB
        && (unsigned char)cur[2] == 0xBF) {
        cur += 3;
    }

    lp_mutex_lock(&p->sub_lock);
    lp_sub_clear_locked(p);
    p->sub_track = -1;
    int added = 0;
    while (*cur) {
        char* line = cur;
        char* nl = strchr(cur, '\n');
        if (nl) { *nl = '\0'; cur = nl + 1; } else { cur = line + strlen(line); }
        size_t ll = strlen(line);
        while (ll > 0 && (line[ll - 1] == '\r' || line[ll - 1] == ' '
                          || line[ll - 1] == '\t')) {
            line[--ll] = '\0';
        }
        char* arrow = strstr(line, "-->");
        if (!arrow) continue;
        double st = 0.0, en = 0.0;
        if (!lp_parse_ts(line, arrow, &st)) continue;
        char* after = arrow + 3;
        if (!lp_parse_ts(after, after + strlen(after), &en)) continue;

        size_t cap = 256;
        size_t len = 0;
        char* text = (char*)malloc(cap);
        if (!text) break;
        text[0] = '\0';
        for (;;) {
            if (!*cur) break;
            char* tl = cur;
            char* tn = strchr(cur, '\n');
            if (tn) { *tn = '\0'; cur = tn + 1; } else { cur = tl + strlen(tl); }
            size_t tlen = strlen(tl);
            while (tlen > 0 && (tl[tlen - 1] == '\r' || tl[tlen - 1] == ' '
                                || tl[tlen - 1] == '\t')) {
                tl[--tlen] = '\0';
            }
            if (tlen == 0) break;
            if (len + tlen + 2 > cap) {
                size_t ncap = (len + tlen + 2) * 2;
                char* nt = (char*)realloc(text, ncap);
                if (!nt) break;
                text = nt;
                cap = ncap;
            }
            if (len > 0) text[len++] = '\n';
            memcpy(text + len, tl, tlen);
            len += tlen;
            text[len] = '\0';
        }
        LpSubCue stl;
        lp_cue_style_defaults(&stl);
        lp_parse_style(text, 384.0, 288.0, &stl);
        lp_strip_sub_tags(text);
        char* s = text;
        while (*s == ' ' || *s == '\t' || *s == '\n') s++;
        size_t sl = strlen(s);
        while (sl > 0 && (s[sl - 1] == '\n' || s[sl - 1] == ' ' || s[sl - 1] == '\t')) {
            s[--sl] = '\0';
        }
        if (sl > 0 && en > st) {
            lp_sub_add_locked(p, st, en, s, &stl);
            added++;
        }
        free(text);
    }
    lp_mutex_unlock(&p->sub_lock);
    free(buf);
    return added;
}

LP_API int lp_subtitle_count(void* h) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p) return 0;
    lp_mutex_lock(&p->sub_lock);
    int n = p->sub_count;
    lp_mutex_unlock(&p->sub_lock);
    return n;
}

static int lp_sub_cue_index_locked(LpPlayer* p, double sec) {
    // 线性扫描：内嵌字幕可能重叠/乱序，数量通常很小（几十~几千）
    for (int i = 0; i < p->sub_count; i++) {
        if (sec >= p->subs[i].start && sec < p->subs[i].end) return i;
    }
    return -1;
}

// 返回 sec 时刻显示的字幕文本（多行用 \n 连接），没有则 ""。
// 返回的指针有效期到下次 subtitle_load / set_subtitle_track / clear / close 之前。
LP_API const char* lp_subtitle_text_at(void* h, double sec) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p) return "";
    const char* r = "";
    lp_mutex_lock(&p->sub_lock);
    int idx = lp_sub_cue_index_locked(p, sec);
    if (idx >= 0) r = p->subs[idx].text ? p->subs[idx].text : "";
    lp_mutex_unlock(&p->sub_lock);
    return r;
}

// 当前字幕的对齐（小键盘 1~9，ASS \anN；没有字幕时返回 0）
LP_API int lp_subtitle_align_at(void* h, double sec) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p) return 0;
    int r = 0;
    lp_mutex_lock(&p->sub_lock);
    int idx = lp_sub_cue_index_locked(p, sec);
    if (idx >= 0) r = p->subs[idx].align;
    lp_mutex_unlock(&p->sub_lock);
    return r;
}

// \pos(x,y) 归一化位置（0~1 画面比例）；没有指定或不在字幕时段返回 -1
LP_API double lp_subtitle_posx_at(void* h, double sec) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p) return -1.0;
    double r = -1.0;
    lp_mutex_lock(&p->sub_lock);
    int idx = lp_sub_cue_index_locked(p, sec);
    if (idx >= 0) r = (double)p->subs[idx].posx;
    lp_mutex_unlock(&p->sub_lock);
    return r;
}

LP_API double lp_subtitle_posy_at(void* h, double sec) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p) return -1.0;
    double r = -1.0;
    lp_mutex_lock(&p->sub_lock);
    int idx = lp_sub_cue_index_locked(p, sec);
    if (idx >= 0) r = (double)p->subs[idx].posy;
    lp_mutex_unlock(&p->sub_lock);
    return r;
}

// \fsN / PlayResY（画面高度比例）；没有指定返回 0
LP_API double lp_subtitle_fsize_at(void* h, double sec) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p) return 0.0;
    double r = 0.0;
    lp_mutex_lock(&p->sub_lock);
    int idx = lp_sub_cue_index_locked(p, sec);
    if (idx >= 0) r = (double)p->subs[idx].fsize;
    lp_mutex_unlock(&p->sub_lock);
    return r;
}

// 主色 0xRRGGBB；没有指定返回 -1
LP_API int lp_subtitle_color_at(void* h, double sec) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p) return -1;
    int r = -1;
    lp_mutex_lock(&p->sub_lock);
    int idx = lp_sub_cue_index_locked(p, sec);
    if (idx >= 0) r = p->subs[idx].color;
    lp_mutex_unlock(&p->sub_lock);
    return r;
}

// 粗体标记 0/1
LP_API int lp_subtitle_bold_at(void* h, double sec) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p) return 0;
    int r = 0;
    lp_mutex_lock(&p->sub_lock);
    int idx = lp_sub_cue_index_locked(p, sec);
    if (idx >= 0) r = p->subs[idx].bold;
    lp_mutex_unlock(&p->sub_lock);
    return r;
}

LP_API void lp_subtitle_clear(void* h) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p) return;
    lp_mutex_lock(&p->sub_lock);
    lp_sub_clear_locked(p);
    p->sub_track = -1;
    lp_mutex_unlock(&p->sub_lock);
}

LP_API int lp_subtitle_track_count(void* h) {
    LpPlayer* p = (LpPlayer*)h;
    return p ? p->sub_stream_count : 0;
}

LP_API int lp_subtitle_track(void* h) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p) return -1;
    lp_mutex_lock(&p->sub_lock);
    int t = p->sub_track;
    lp_mutex_unlock(&p->sub_lock);
    return t;
}

LP_API const char* lp_subtitle_track_name(void* h, int idx) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p || idx < 0 || idx >= p->sub_stream_count) return "";
    return p->sub_track_names[idx];
}

// idx < 0：关闭字幕；idx 有效：解码该内嵌字幕轨并替换当前字幕；返回字幕条数（<0 失败）
LP_API int lp_set_subtitle_track(void* h, int idx) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p || !p->initialized) return -1;
    if (idx < 0) {
        lp_mutex_lock(&p->sub_lock);
        lp_sub_clear_locked(p);
        p->sub_track = -1;
        lp_mutex_unlock(&p->sub_lock);
        return 1;
    }
    if (idx >= p->sub_stream_count) return -1;
    return lp_extract_embedded_subs(p, idx);
}

LP_API int lp_audio_track_count(void* h) {
    LpPlayer* p = (LpPlayer*)h;
    return p ? p->audio_count : 0;
}

LP_API int lp_audio_track(void* h) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p) return 0;
    return atomic_load(&p->audio_track_cur);
}

LP_API const char* lp_audio_track_name(void* h, int idx) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p || idx < 0 || idx >= p->audio_count) return "";
    return p->audio_names[idx];
}

LP_API int lp_set_audio_track(void* h, int idx) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p || !p->initialized) return 0;
    if (idx < 0 || idx >= p->audio_count) return 0;
    if (idx == atomic_load(&p->audio_track_cur) && p->adec) return 1;
    double pos = 0.0;
    if (atomic_load(&p->state) != LP_ENDED) pos = lp_clock_now(p);
    atomic_store(&p->audio_track_req, idx);
    lp_request_seek(p, pos);
    return 1;
}

LP_API int lp_video_track_count(void* h) {
    LpPlayer* p = (LpPlayer*)h;
    return p ? p->video_count : 0;
}

LP_API int lp_video_track(void* h) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p) return 0;
    return atomic_load(&p->video_track_cur);
}

LP_API const char* lp_video_track_name(void* h, int idx) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p || idx < 0 || idx >= p->video_count) return "";
    return p->video_names[idx];
}

LP_API int lp_set_video_track(void* h, int idx) {
    LpPlayer* p = (LpPlayer*)h;
    if (!p || !p->initialized) return 0;
    if (idx < 0 || idx >= p->video_count) return 0;
    if (idx == atomic_load(&p->video_track_cur) && p->vdec) return 1;
    double pos = 0.0;
    if (atomic_load(&p->state) != LP_ENDED) pos = lp_clock_now(p);
    atomic_store(&p->video_track_req, idx);
    lp_request_seek(p, pos);
    return 1;
}

LP_API int lp_audio_sample_rate(void* h) {
    LpPlayer* p = (LpPlayer*)h;
    return p ? p->audio_rate : 0;
}

LP_API int lp_audio_channels(void* h) {
    LpPlayer* p = (LpPlayer*)h;
    return p ? p->audio_channels : 0;
}

LP_API int lp_version(void) {
    return 1;
}

