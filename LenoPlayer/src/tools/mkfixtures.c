// mkfixtures.c — 生成 LenoPlayer 测试用的小媒体（wav / flac / 带音轨的 mp4）
// 用法：mkfixtures <out_dir>
// 依赖 LenoPlayer 的静态 FFmpeg 构建（编码器：pcm_s16le / flac / mpeg4 / aac）
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
#include <libavutil/display.h>
#include <libavutil/channel_layout.h>
#include <libavutil/imgutils.h>

typedef struct {
    AVPacket** items;
    int count;
    int cap;
} PktList;

static void pl_add(PktList* l, AVPacket* pk) {
    if (l->count == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 16;
        l->items = (AVPacket**)realloc(l->items, sizeof(AVPacket*) * (size_t)l->cap);
    }
    l->items[l->count++] = pk;
}

static int write_sine_wav(const char* path, int rate, int seconds) {
    FILE* f = fopen(path, "wb");
    if (!f) return -1;
    int samples = rate * seconds;
    int data_bytes = samples * 2;
    unsigned char hdr[44] = {0};
    memcpy(hdr, "RIFF", 4);
    unsigned int riff_size = (unsigned int)(36 + data_bytes);
    memcpy(hdr + 4, &riff_size, 4);
    memcpy(hdr + 8, "WAVEfmt ", 8);
    unsigned int fmt_size = 16; memcpy(hdr + 16, &fmt_size, 4);
    unsigned short pcm = 1; memcpy(hdr + 20, &pcm, 2);
    unsigned short ch = 1; memcpy(hdr + 22, &ch, 2);
    unsigned int sr = (unsigned int)rate; memcpy(hdr + 24, &sr, 4);
    unsigned int byte_rate = (unsigned int)(rate * 2); memcpy(hdr + 28, &byte_rate, 4);
    unsigned short align = 2; memcpy(hdr + 32, &align, 2);
    unsigned short bits = 16; memcpy(hdr + 34, &bits, 2);
    memcpy(hdr + 36, "data", 4);
    unsigned int ds = (unsigned int)data_bytes; memcpy(hdr + 40, &ds, 4);
    fwrite(hdr, 1, 44, f);
    for (int i = 0; i < samples; i++) {
        double t = (double)i / rate;
        short s = (short)(sin(2.0 * M_PI * 440.0 * t) * 0.28 * 32767.0);
        fwrite(&s, 2, 1, f);
    }
    fclose(f);
    return 0;
}

static int write_flac(const char* path, int rate, int seconds) {
    AVFormatContext* oc = NULL;
    if (avformat_alloc_output_context2(&oc, NULL, "flac", path) < 0) return -1;
    const AVCodec* c = avcodec_find_encoder(AV_CODEC_ID_FLAC);
    if (!c) { avformat_free_context(oc); return -1; }
    AVCodecContext* enc = avcodec_alloc_context3(c);
    enc->sample_rate = rate;
    av_channel_layout_default(&enc->ch_layout, 1);
    enc->sample_fmt = c->sample_fmts ? c->sample_fmts[0] : AV_SAMPLE_FMT_S16;
    if (avcodec_open2(enc, c, NULL) < 0) { avcodec_free_context(&enc); avformat_free_context(oc); return -1; }
    AVStream* st = avformat_new_stream(oc, NULL);
    avcodec_parameters_from_context(st->codecpar, enc);
    st->time_base = (AVRational){1, enc->sample_rate};
    if (avio_open(&oc->pb, path, AVIO_FLAG_WRITE) < 0) { avcodec_free_context(&enc); avformat_free_context(oc); return -1; }
    avformat_write_header(oc, NULL);
    int total = rate * seconds;
    int pos = 0;
    int fs = enc->frame_size > 0 ? enc->frame_size : 4096;
    while (pos < total) {
        int n = fs; if (pos + n > total) n = total - pos;
        AVFrame* fr = av_frame_alloc();
        fr->nb_samples = n;
        fr->format = enc->sample_fmt;
        av_channel_layout_copy(&fr->ch_layout, &enc->ch_layout);
        fr->sample_rate = enc->sample_rate;
        av_frame_get_buffer(fr, 0);
        for (int i = 0; i < n; i++) {
            double t = (double)(pos + i) / rate;
            float v = (float)(sin(2.0 * M_PI * 550.0 * t) * 0.25);
            if (enc->sample_fmt == AV_SAMPLE_FMT_S16) ((int16_t*)fr->data[0])[i] = (int16_t)(v * 32767.0f);
            else if (enc->sample_fmt == AV_SAMPLE_FMT_S32) ((int32_t*)fr->data[0])[i] = (int32_t)(v * 2147483647.0);
            else ((float*)fr->data[0])[i] = v;
        }
        fr->pts = pos;
        avcodec_send_frame(enc, fr);
        av_frame_free(&fr);
        AVPacket* pk = av_packet_alloc();
        while (avcodec_receive_packet(enc, pk) == 0) {
            av_packet_rescale_ts(pk, (AVRational){1, enc->sample_rate}, st->time_base);
            pk->stream_index = st->index;
            av_interleaved_write_frame(oc, pk);
        }
        av_packet_free(&pk);
        pos += n;
    }
    avcodec_send_frame(enc, NULL);
    AVPacket* pk = av_packet_alloc();
    while (avcodec_receive_packet(enc, pk) == 0) {
        av_packet_rescale_ts(pk, (AVRational){1, enc->sample_rate}, st->time_base);
        pk->stream_index = st->index;
        av_interleaved_write_frame(oc, pk);
    }
    av_packet_free(&pk);
    av_write_trailer(oc);
    avio_closep(&oc->pb);
    avcodec_free_context(&enc);
    avformat_free_context(oc);
    return 0;
}

static int write_mp4(const char* path) {
    const int W = 160, H = 120, FPS = 10, SECS = 3, RATE = 44100;
    AVFormatContext* oc = NULL;
    if (avformat_alloc_output_context2(&oc, NULL, "mp4", path) < 0) return -1;
    const AVCodec* vc = avcodec_find_encoder(AV_CODEC_ID_MPEG4);
    const AVCodec* ac = avcodec_find_encoder(AV_CODEC_ID_AAC);
    if (!vc || !ac) { avformat_free_context(oc); return -1; }

    AVCodecContext* venc = avcodec_alloc_context3(vc);
    venc->width = W; venc->height = H;
    venc->pix_fmt = AV_PIX_FMT_YUV420P;
    venc->time_base = (AVRational){1, FPS};
    venc->framerate = (AVRational){FPS, 1};
    venc->gop_size = 10;
    venc->max_b_frames = 0;
    venc->bit_rate = 250000;
    if (avcodec_open2(venc, vc, NULL) < 0) return -1;

    AVCodecContext* aenc = avcodec_alloc_context3(ac);
    aenc->sample_rate = RATE;
    av_channel_layout_default(&aenc->ch_layout, 1);
    aenc->sample_fmt = ac->sample_fmts[0];
    aenc->bit_rate = 64000;
    aenc->time_base = (AVRational){1, RATE};
    if (avcodec_open2(aenc, ac, NULL) < 0) return -1;

    AVStream* vst = avformat_new_stream(oc, NULL);
    avcodec_parameters_from_context(vst->codecpar, venc);
    vst->time_base = venc->time_base;
    AVStream* ast = avformat_new_stream(oc, NULL);
    avcodec_parameters_from_context(ast->codecpar, aenc);
    ast->time_base = aenc->time_base;

    if (!(oc->oformat->flags & AVFMT_NOFILE)) {
        if (avio_open(&oc->pb, path, AVIO_FLAG_WRITE) < 0) return -1;
    }
    av_dict_set(&oc->metadata, "title", "Leno 演示片", 0);
    av_dict_set(&oc->metadata, "artist", "LenoPlayer", 0);
    av_dict_set(&oc->metadata, "album", "测试夹具", 0);
    if (avformat_write_header(oc, NULL) < 0) return -1;

    PktList list = {0};

    // 视频帧：随时间变化的彩条（便于测试校验像素变化）
    for (int i = 0; i < FPS * SECS; i++) {
        AVFrame* fr = av_frame_alloc();
        fr->format = venc->pix_fmt;
        fr->width = W; fr->height = H;
        fr->pts = i;
        av_frame_get_buffer(fr, 32);
        for (int y = 0; y < H; y++) {
            uint8_t* yrow = fr->data[0] + y * fr->linesize[0];
            for (int x = 0; x < W; x++) {
                int bar = (x + i * 16) % 160;
                yrow[x] = (bar < 53) ? (uint8_t)70 : ((bar < 106) ? (uint8_t)150 : (uint8_t)220);
            }
        }
        for (int y = 0; y < H / 2; y++) {
            memset(fr->data[1] + y * fr->linesize[1], 128, (size_t)(W / 2));
            memset(fr->data[2] + y * fr->linesize[2], 128, (size_t)(W / 2));
        }
        venc->time_base = (AVRational){1, FPS};
        avcodec_send_frame(venc, fr);
        av_frame_free(&fr);
        AVPacket* pk = av_packet_alloc();
        while (avcodec_receive_packet(venc, pk) == 0) {
            av_packet_rescale_ts(pk, (AVRational){1, FPS}, vst->time_base);
            pk->stream_index = vst->index;
            pl_add(&list, pk);
            pk = av_packet_alloc();
        }
        av_packet_free(&pk);
    }
    avcodec_send_frame(venc, NULL);
    for (;;) {
        AVPacket* pk = av_packet_alloc();
        if (avcodec_receive_packet(venc, pk) != 0) { av_packet_free(&pk); break; }
        av_packet_rescale_ts(pk, (AVRational){1, FPS}, vst->time_base);
        pk->stream_index = vst->index;
        pl_add(&list, pk);
    }

    // 音频帧：aac 1024 样本/帧
    int fs = aenc->frame_size > 0 ? aenc->frame_size : 1024;
    int total = RATE * SECS;
    for (int pos = 0; pos < total; pos += fs) {
        int n = total - pos; if (n > fs) n = fs;
        AVFrame* fr = av_frame_alloc();
        fr->nb_samples = n;
        fr->format = aenc->sample_fmt;
        av_channel_layout_copy(&fr->ch_layout, &aenc->ch_layout);
        fr->sample_rate = RATE;
        av_frame_get_buffer(fr, 0);
        if (aenc->sample_fmt == AV_SAMPLE_FMT_FLTP) {
            float* d = (float*)fr->data[0];
            for (int i = 0; i < n; i++) {
                double t = (double)(pos + i) / RATE;
                d[i] = (float)(sin(2.0 * M_PI * 660.0 * t) * 0.25);
            }
        }
        fr->pts = pos;
        avcodec_send_frame(aenc, fr);
        av_frame_free(&fr);
        AVPacket* pk = av_packet_alloc();
        while (avcodec_receive_packet(aenc, pk) == 0) {
            av_packet_rescale_ts(pk, (AVRational){1, RATE}, ast->time_base);
            pk->stream_index = ast->index;
            pl_add(&list, pk);
            pk = av_packet_alloc();
        }
        av_packet_free(&pk);
    }
    avcodec_send_frame(aenc, NULL);
    for (;;) {
        AVPacket* pk = av_packet_alloc();
        if (avcodec_receive_packet(aenc, pk) != 0) { av_packet_free(&pk); break; }
        av_packet_rescale_ts(pk, (AVRational){1, RATE}, ast->time_base);
        pk->stream_index = ast->index;
        pl_add(&list, pk);
    }

    // 按 dts 交错写入
    for (;;) {
        int best = -1;
        for (int i = 0; i < list.count; i++) {
            if (!list.items[i]) continue;
            if (best < 0) { best = i; continue; }
            int si = list.items[i]->stream_index;
            AVStream* s1 = oc->streams[si];
            AVStream* s2 = oc->streams[list.items[best]->stream_index];
            int64_t a = av_rescale_q(list.items[i]->dts,
                                     s1->time_base, (AVRational){1, 1000000});
            int64_t b = av_rescale_q(list.items[best]->dts,
                                     s2->time_base, (AVRational){1, 1000000});
            if (a < b) best = i;
        }
        if (best < 0) break;
        av_interleaved_write_frame(oc, list.items[best]);
        av_packet_free(&list.items[best]);
    }
    free(list.items);
    av_write_trailer(oc);
    if (!(oc->oformat->flags & AVFMT_NOFILE)) avio_closep(&oc->pb);
    avcodec_free_context(&venc);
    avcodec_free_context(&aenc);
    avformat_free_context(oc);
    return 0;
}

// 生成双音轨 mp4：音轨0 = 44100Hz 单声道 440Hz（lang=chi），音轨1 = 22050Hz 单声道 880Hz（lang=eng）
static int write_multi_audio(const char* path) {
    const int SECS = 2;
    const int RATES[2] = { 44100, 22050 };
    const double FREQ[2] = { 440.0, 880.0 };
    const char* LANG[2] = { "chi", "eng" };
    AVFormatContext* oc = NULL;
    if (avformat_alloc_output_context2(&oc, NULL, "mp4", path) < 0) return -1;
    const AVCodec* ac = avcodec_find_encoder(AV_CODEC_ID_AAC);
    if (!ac) { avformat_free_context(oc); return -1; }
    AVCodecContext* enc[2] = { NULL, NULL };
    AVStream* st[2] = { NULL, NULL };
    for (int k = 0; k < 2; k++) {
        enc[k] = avcodec_alloc_context3(ac);
        enc[k]->sample_rate = RATES[k];
        av_channel_layout_default(&enc[k]->ch_layout, 1);
        enc[k]->sample_fmt = ac->sample_fmts ? ac->sample_fmts[0] : AV_SAMPLE_FMT_FLTP;
        enc[k]->bit_rate = 64000;
        enc[k]->time_base = (AVRational){1, RATES[k]};
        if (avcodec_open2(enc[k], ac, NULL) < 0) return -1;
        st[k] = avformat_new_stream(oc, NULL);
        avcodec_parameters_from_context(st[k]->codecpar, enc[k]);
        st[k]->time_base = enc[k]->time_base;
        av_dict_set(&st[k]->metadata, "language", LANG[k], 0);
    }
    if (!(oc->oformat->flags & AVFMT_NOFILE)) {
        if (avio_open(&oc->pb, path, AVIO_FLAG_WRITE) < 0) return -1;
    }
    if (avformat_write_header(oc, NULL) < 0) return -1;
    PktList list = {0};
    for (int k = 0; k < 2; k++) {
        int fs = enc[k]->frame_size > 0 ? enc[k]->frame_size : 1024;
        int total = RATES[k] * SECS;
        for (int pos = 0; pos < total; pos += fs) {
            int n = total - pos; if (n > fs) n = fs;
            AVFrame* fr = av_frame_alloc();
            fr->nb_samples = n;
            fr->format = enc[k]->sample_fmt;
            av_channel_layout_copy(&fr->ch_layout, &enc[k]->ch_layout);
            fr->sample_rate = RATES[k];
            av_frame_get_buffer(fr, 0);
            if (enc[k]->sample_fmt == AV_SAMPLE_FMT_FLTP) {
                float* d = (float*)fr->data[0];
                for (int i = 0; i < n; i++) {
                    double t = (double)(pos + i) / RATES[k];
                    d[i] = (float)(sin(2.0 * M_PI * FREQ[k] * t) * 0.22);
                }
            }
            fr->pts = pos;
            avcodec_send_frame(enc[k], fr);
            av_frame_free(&fr);
            AVPacket* pk = av_packet_alloc();
            while (avcodec_receive_packet(enc[k], pk) == 0) {
                av_packet_rescale_ts(pk, (AVRational){1, RATES[k]}, st[k]->time_base);
                pk->stream_index = st[k]->index;
                pl_add(&list, pk);
                pk = av_packet_alloc();
            }
            av_packet_free(&pk);
        }
        avcodec_send_frame(enc[k], NULL);
        for (;;) {
            AVPacket* pk = av_packet_alloc();
            if (avcodec_receive_packet(enc[k], pk) != 0) { av_packet_free(&pk); break; }
            av_packet_rescale_ts(pk, (AVRational){1, RATES[k]}, st[k]->time_base);
            pk->stream_index = st[k]->index;
            pl_add(&list, pk);
        }
    }
    for (;;) {
        int best = -1;
        for (int i = 0; i < list.count; i++) {
            if (!list.items[i]) continue;
            if (best < 0) { best = i; continue; }
            AVStream* s1 = oc->streams[list.items[i]->stream_index];
            AVStream* s2 = oc->streams[list.items[best]->stream_index];
            int64_t a = av_rescale_q(list.items[i]->dts, s1->time_base, (AVRational){1, 1000000});
            int64_t b = av_rescale_q(list.items[best]->dts, s2->time_base, (AVRational){1, 1000000});
            if (a < b) best = i;
        }
        if (best < 0) break;
        av_interleaved_write_frame(oc, list.items[best]);
        av_packet_free(&list.items[best]);
    }
    free(list.items);
    av_write_trailer(oc);
    if (!(oc->oformat->flags & AVFMT_NOFILE)) avio_closep(&oc->pb);
    avcodec_free_context(&enc[0]);
    avcodec_free_context(&enc[1]);
    avformat_free_context(oc);
    return 0;
}

// 生成双视频轨 mp4：轨0 160x120、轨1 80x60（各 2 秒 10fps 条带画面，无音频）
static int write_multi_video(const char* path) {
    const int FPS = 10, SECS = 2;
    const int DIMS[2][2] = { {160, 120}, {80, 60} };
    AVFormatContext* oc = NULL;
    if (avformat_alloc_output_context2(&oc, NULL, "mp4", path) < 0) return -1;
    const AVCodec* vc = avcodec_find_encoder(AV_CODEC_ID_MPEG4);
    if (!vc) { avformat_free_context(oc); return -1; }
    AVCodecContext* enc[2] = { NULL, NULL };
    AVStream* st[2] = { NULL, NULL };
    for (int k = 0; k < 2; k++) {
        enc[k] = avcodec_alloc_context3(vc);
        enc[k]->width = DIMS[k][0];
        enc[k]->height = DIMS[k][1];
        enc[k]->pix_fmt = AV_PIX_FMT_YUV420P;
        enc[k]->time_base = (AVRational){1, FPS};
        enc[k]->framerate = (AVRational){FPS, 1};
        enc[k]->gop_size = 10;
        enc[k]->max_b_frames = 0;
        enc[k]->bit_rate = 200000;
        if (avcodec_open2(enc[k], vc, NULL) < 0) return -1;
        st[k] = avformat_new_stream(oc, NULL);
        avcodec_parameters_from_context(st[k]->codecpar, enc[k]);
        st[k]->time_base = enc[k]->time_base;
    }
    if (!(oc->oformat->flags & AVFMT_NOFILE)) {
        if (avio_open(&oc->pb, path, AVIO_FLAG_WRITE) < 0) return -1;
    }
    av_dict_set(&oc->metadata, "title", "多视频轨测试", 0);
    if (avformat_write_header(oc, NULL) < 0) return -1;
    PktList list = {0};
    for (int k = 0; k < 2; k++) {
        int W = DIMS[k][0], H = DIMS[k][1];
        for (int i = 0; i < FPS * SECS; i++) {
            AVFrame* fr = av_frame_alloc();
            fr->format = enc[k]->pix_fmt;
            fr->width = W; fr->height = H;
            fr->pts = i;
            av_frame_get_buffer(fr, 32);
            for (int y = 0; y < H; y++) {
                for (int x = 0; x < W; x++) {
                    int v = ((x + i * 8) / (W / 3)) % 3;
                    fr->data[0][y * fr->linesize[0] + x] =
                        (uint8_t)(k == 0 ? (v == 0 ? 70 : (v == 1 ? 150 : 220)) : (200 - v * 60));
                }
            }
            for (int y = 0; y < H / 2; y++) {
                memset(fr->data[1] + y * fr->linesize[1], k == 0 ? 128 : 100, (size_t)(W / 2));
                memset(fr->data[2] + y * fr->linesize[2], k == 0 ? 128 : 160, (size_t)(W / 2));
            }
            avcodec_send_frame(enc[k], fr);
            av_frame_free(&fr);
            AVPacket* pk = av_packet_alloc();
            while (avcodec_receive_packet(enc[k], pk) == 0) {
                av_packet_rescale_ts(pk, (AVRational){1, FPS}, st[k]->time_base);
                pk->stream_index = st[k]->index;
                pl_add(&list, pk);
                pk = av_packet_alloc();
            }
            av_packet_free(&pk);
        }
        avcodec_send_frame(enc[k], NULL);
        for (;;) {
            AVPacket* pk = av_packet_alloc();
            if (avcodec_receive_packet(enc[k], pk) != 0) { av_packet_free(&pk); break; }
            av_packet_rescale_ts(pk, (AVRational){1, FPS}, st[k]->time_base);
            pk->stream_index = st[k]->index;
            pl_add(&list, pk);
        }
    }
    for (;;) {
        int best = -1;
        for (int i = 0; i < list.count; i++) {
            if (!list.items[i]) continue;
            if (best < 0) { best = i; continue; }
            AVStream* s1 = oc->streams[list.items[i]->stream_index];
            AVStream* s2 = oc->streams[list.items[best]->stream_index];
            int64_t a = av_rescale_q(list.items[i]->dts, s1->time_base, (AVRational){1, 1000000});
            int64_t b = av_rescale_q(list.items[best]->dts, s2->time_base, (AVRational){1, 1000000});
            if (a < b) best = i;
        }
        if (best < 0) break;
        av_interleaved_write_frame(oc, list.items[best]);
        av_packet_free(&list.items[best]);
    }
    free(list.items);
    av_write_trailer(oc);
    if (!(oc->oformat->flags & AVFMT_NOFILE)) avio_closep(&oc->pb);
    avcodec_free_context(&enc[0]);
    avcodec_free_context(&enc[1]);
    avformat_free_context(oc);
    return 0;
}

// 生成带内嵌 mov_text 字幕的 mp4：2 秒 160x120 视频（无音频）+ 两条中文字幕
static int write_embedded_sub(const char* path) {
    const int W = 160, H = 120, FPS = 10, SECS = 2;
    AVFormatContext* oc = NULL;
    if (avformat_alloc_output_context2(&oc, NULL, "mp4", path) < 0) return -1;
    const AVCodec* vc = avcodec_find_encoder(AV_CODEC_ID_MPEG4);
    const AVCodec* sc = avcodec_find_encoder(AV_CODEC_ID_MOV_TEXT);
    if (!vc || !sc) { avformat_free_context(oc); return -1; }
    AVCodecContext* venc = avcodec_alloc_context3(vc);
    venc->width = W; venc->height = H;
    venc->pix_fmt = AV_PIX_FMT_YUV420P;
    venc->time_base = (AVRational){1, FPS};
    venc->framerate = (AVRational){FPS, 1};
    venc->gop_size = 10;
    venc->max_b_frames = 0;
    venc->bit_rate = 200000;
    if (avcodec_open2(venc, vc, NULL) < 0) return -1;
    AVCodecContext* senc = avcodec_alloc_context3(sc);
    senc->time_base = (AVRational){1, 1000};
    {
        static const char* ass_hdr =
            "[Script Info]\n"
            "ScriptType: v4.00+\n"
            "PlayResX: 384\n"
            "PlayResY: 288\n"
            "[V4+ Styles]\n"
            "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, Encoding\n"
            "Style: Default,Arial,16,&Hffffff,&Hffffff,&H0,&H0,0,0,0,0,100,100,0,0,1,1,0,2,10,10,10,0\n"
            "[Events]\n"
            "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n";
        senc->subtitle_header = (uint8_t*)av_strdup(ass_hdr);
        senc->subtitle_header_size = (int)strlen(ass_hdr) + 1;
    }
    if (avcodec_open2(senc, sc, NULL) < 0) return -1;

    AVStream* vst = avformat_new_stream(oc, NULL);
    avcodec_parameters_from_context(vst->codecpar, venc);
    vst->time_base = venc->time_base;
    AVStream* sst = avformat_new_stream(oc, NULL);
    avcodec_parameters_from_context(sst->codecpar, senc);
    sst->time_base = (AVRational){1, 1000};
    av_dict_set(&sst->metadata, "language", "chi", 0);

    if (!(oc->oformat->flags & AVFMT_NOFILE)) {
        if (avio_open(&oc->pb, path, AVIO_FLAG_WRITE) < 0) return -1;
    }
    av_dict_set(&oc->metadata, "title", "内嵌字幕演示", 0);
    if (avformat_write_header(oc, NULL) < 0) return -1;
    PktList list = {0};

    for (int i = 0; i < FPS * SECS; i++) {
        AVFrame* fr = av_frame_alloc();
        fr->format = venc->pix_fmt;
        fr->width = W; fr->height = H;
        fr->pts = i;
        av_frame_get_buffer(fr, 32);
        for (int y = 0; y < H; y++) {
            uint8_t* row = fr->data[0] + y * fr->linesize[0];
            for (int x = 0; x < W; x++) {
                int band = (y * 3) / H;
                row[x] = (band == 0) ? 80 : ((band == 1) ? 160 : 220);
            }
        }
        for (int y = 0; y < H / 2; y++) {
            memset(fr->data[1] + y * fr->linesize[1], 128, (size_t)(W / 2));
            memset(fr->data[2] + y * fr->linesize[2], 128, (size_t)(W / 2));
        }
        avcodec_send_frame(venc, fr);
        av_frame_free(&fr);
        AVPacket* pk = av_packet_alloc();
        while (avcodec_receive_packet(venc, pk) == 0) {
            av_packet_rescale_ts(pk, (AVRational){1, FPS}, vst->time_base);
            pk->stream_index = vst->index;
            pl_add(&list, pk);
            pk = av_packet_alloc();
        }
        av_packet_free(&pk);
    }
    avcodec_send_frame(venc, NULL);
    for (;;) {
        AVPacket* pk = av_packet_alloc();
        if (avcodec_receive_packet(venc, pk) != 0) { av_packet_free(&pk); break; }
        av_packet_rescale_ts(pk, (AVRational){1, FPS}, vst->time_base);
        pk->stream_index = vst->index;
        pl_add(&list, pk);
    }

    // 字幕事件：200~1200ms "内嵌字幕第一句"；1400~2000ms "内嵌字幕第二句\\N第二行"
    const char* cueAss[2] = {
        "0,0,Default,,0,0,0,,内嵌字幕第一句",
        "0,0,Default,,0,0,0,,{\\an8}内嵌字幕第二句\\N第二行"
    };
    int cueStart[2] = { 200, 1400 };
    int cueDur[2] = { 1000, 600 };
    for (int c = 0; c < 2; c++) {
        AVSubtitleRect rect;
        memset(&rect, 0, sizeof(rect));
        rect.type = SUBTITLE_ASS;
        rect.ass = (char*)cueAss[c];
        AVSubtitleRect* rects[1] = { &rect };
        AVSubtitle sub;
        memset(&sub, 0, sizeof(sub));
        sub.num_rects = 1;
        sub.rects = rects;
        sub.start_display_time = 0;
        sub.end_display_time = cueDur[c];
        sub.pts = (int64_t)cueStart[c] * 1000;
        uint8_t sbuf[4096];
        int slen = avcodec_encode_subtitle(senc, sbuf, sizeof(sbuf), &sub);
        if (slen <= 0) { fprintf(stderr, "encode subtitle failed %d\n", slen); return -1; }
        AVPacket* pk = av_packet_alloc();
        av_new_packet(pk, slen);
        memcpy(pk->data, sbuf, (size_t)slen);
        pk->stream_index = sst->index;
        pk->pts = pk->dts = cueStart[c];
        pk->duration = cueDur[c];
        pl_add(&list, pk);
    }

    for (;;) {
        int best = -1;
        for (int i = 0; i < list.count; i++) {
            if (!list.items[i]) continue;
            if (best < 0) { best = i; continue; }
            AVStream* s1 = oc->streams[list.items[i]->stream_index];
            AVStream* s2 = oc->streams[list.items[best]->stream_index];
            int64_t a = av_rescale_q(list.items[i]->dts, s1->time_base, (AVRational){1, 1000000});
            int64_t b = av_rescale_q(list.items[best]->dts, s2->time_base, (AVRational){1, 1000000});
            if (a < b) best = i;
        }
        if (best < 0) break;
        av_interleaved_write_frame(oc, list.items[best]);
        av_packet_free(&list.items[best]);
    }
    free(list.items);
    av_write_trailer(oc);
    if (!(oc->oformat->flags & AVFMT_NOFILE)) avio_closep(&oc->pb);
    avcodec_free_context(&venc);
    avcodec_free_context(&senc);
    avformat_free_context(oc);
    return 0;
}

// 生成手机竖拍风格夹具：编码尺寸 80x120（横着存），display matrix 90°（顺时针旋转后显示为 120x80）
// 四个象限纯色：存储 TL=红 TR=绿 BL=蓝 BR=白 → 顺时针转 90° 后显示：
//   显示 TL=蓝 TR=红 BL=白 BR=绿
static int write_rot90(const char* path) {
    const int W = 80, H = 120, FPS = 10, N = 12;
    AVFormatContext* oc = NULL;
    if (avformat_alloc_output_context2(&oc, NULL, "mp4", path) < 0) return -1;
    const AVCodec* vc = avcodec_find_encoder(AV_CODEC_ID_MPEG4);
    if (!vc) { avformat_free_context(oc); return -1; }
    AVCodecContext* venc = avcodec_alloc_context3(vc);
    venc->width = W; venc->height = H;
    venc->pix_fmt = AV_PIX_FMT_YUV420P;
    venc->time_base = (AVRational){1, FPS};
    venc->framerate = (AVRational){FPS, 1};
    venc->gop_size = N;
    venc->max_b_frames = 0;
    venc->bit_rate = 200000;
    if (avcodec_open2(venc, vc, NULL) < 0) return -1;
    AVStream* vst = avformat_new_stream(oc, NULL);
    avcodec_parameters_from_context(vst->codecpar, venc);
    vst->time_base = venc->time_base;
    AVPacketSideData* sd = av_packet_side_data_new(&vst->codecpar->coded_side_data,
                                                   &vst->codecpar->nb_coded_side_data,
                                                   AV_PKT_DATA_DISPLAYMATRIX,
                                                   9 * sizeof(int32_t), 0);
    if (!sd) return -1;
    av_display_rotation_set((int32_t*)sd->data, 90.0);

    if (!(oc->oformat->flags & AVFMT_NOFILE)) {
        if (avio_open(&oc->pb, path, AVIO_FLAG_WRITE) < 0) return -1;
    }
    if (avformat_write_header(oc, NULL) < 0) return -1;

    // 象限颜色（BT.601 limited 近似）：红/绿/蓝/白
    const uint8_t qY[4] = { 82, 145, 41, 235 };
    const uint8_t qU[4] = { 90, 54, 240, 128 };
    const uint8_t qV[4] = { 240, 34, 110, 128 };

    for (int i = 0; i < N; i++) {
        AVFrame* fr = av_frame_alloc();
        fr->format = venc->pix_fmt;
        fr->width = W; fr->height = H;
        fr->pts = i;
        av_frame_get_buffer(fr, 32);
        for (int y = 0; y < H; y++) {
            for (int x = 0; x < W; x++) {
                int q = (y >= H / 2 ? 2 : 0) + (x >= W / 2 ? 1 : 0);
                fr->data[0][y * fr->linesize[0] + x] = qY[q];
            }
        }
        for (int y = 0; y < H / 2; y++) {
            for (int x = 0; x < W / 2; x++) {
                int q = (y >= H / 4 ? 2 : 0) + (x >= W / 4 ? 1 : 0);
                fr->data[1][y * fr->linesize[1] + x] = qU[q];
                fr->data[2][y * fr->linesize[2] + x] = qV[q];
            }
        }
        avcodec_send_frame(venc, fr);
        av_frame_free(&fr);
        AVPacket* pk = av_packet_alloc();
        while (avcodec_receive_packet(venc, pk) == 0) {
            av_packet_rescale_ts(pk, (AVRational){1, FPS}, vst->time_base);
            pk->stream_index = vst->index;
            av_interleaved_write_frame(oc, pk);
        }
        av_packet_free(&pk);
    }
    avcodec_send_frame(venc, NULL);
    for (;;) {
        AVPacket* pk = av_packet_alloc();
        if (avcodec_receive_packet(venc, pk) != 0) { av_packet_free(&pk); break; }
        av_packet_rescale_ts(pk, (AVRational){1, FPS}, vst->time_base);
        pk->stream_index = vst->index;
        av_interleaved_write_frame(oc, pk);
    }
    av_write_trailer(oc);
    if (!(oc->oformat->flags & AVFMT_NOFILE)) avio_closep(&oc->pb);
    avcodec_free_context(&venc);
    avformat_free_context(oc);
    return 0;
}

// 生成带内嵌 ASS 字幕的 mkv：视频 160x120 2s + 两条 ASS 字幕（第二条 {\an8} 顶部居中）
static int write_embedded_ass_mkv(const char* path) {
    const int W = 160, H = 120, FPS = 10, SECS = 2;
    static const char* ass_hdr =
        "[Script Info]\n"
        "ScriptType: v4.00+\n"
        "PlayResX: 384\n"
        "PlayResY: 288\n"
        "[V4+ Styles]\n"
        "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, Encoding\n"
        "Style: Default,Arial,16,&Hffffff,&Hffffff,&H0,&H0,0,0,0,0,100,100,0,0,1,1,0,2,10,10,10,0\n"
        "[Events]\n"
        "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n";
    AVFormatContext* oc = NULL;
    if (avformat_alloc_output_context2(&oc, NULL, "matroska", path) < 0) return -1;
    const AVCodec* vc = avcodec_find_encoder(AV_CODEC_ID_MPEG4);
    const AVCodec* sc = avcodec_find_encoder(AV_CODEC_ID_ASS);
    if (!vc || !sc) { avformat_free_context(oc); return -1; }
    AVCodecContext* venc = avcodec_alloc_context3(vc);
    venc->width = W; venc->height = H;
    venc->pix_fmt = AV_PIX_FMT_YUV420P;
    venc->time_base = (AVRational){1, FPS};
    venc->framerate = (AVRational){FPS, 1};
    venc->gop_size = 10;
    venc->max_b_frames = 0;
    venc->bit_rate = 200000;
    if (avcodec_open2(venc, vc, NULL) < 0) return -1;
    AVCodecContext* senc = avcodec_alloc_context3(sc);
    senc->time_base = (AVRational){1, 1000};
    senc->subtitle_header = (uint8_t*)av_strdup(ass_hdr);
    senc->subtitle_header_size = (int)strlen(ass_hdr) + 1;
    if (avcodec_open2(senc, sc, NULL) < 0) return -1;

    AVStream* vst = avformat_new_stream(oc, NULL);
    avcodec_parameters_from_context(vst->codecpar, venc);
    vst->time_base = venc->time_base;
    AVStream* sst = avformat_new_stream(oc, NULL);
    avcodec_parameters_from_context(sst->codecpar, senc);
    sst->time_base = (AVRational){1, 1000};
    av_dict_set(&sst->metadata, "language", "chi", 0);

    if (!(oc->oformat->flags & AVFMT_NOFILE)) {
        if (avio_open(&oc->pb, path, AVIO_FLAG_WRITE) < 0) return -1;
    }
    av_dict_set(&oc->metadata, "title", "MKV 内嵌 ASS 字幕演示", 0);
    if (avformat_write_header(oc, NULL) < 0) return -1;
    PktList list = {0};

    for (int i = 0; i < FPS * SECS; i++) {
        AVFrame* fr = av_frame_alloc();
        fr->format = venc->pix_fmt;
        fr->width = W; fr->height = H;
        fr->pts = i;
        av_frame_get_buffer(fr, 32);
        for (int y = 0; y < H; y++) {
            uint8_t* row = fr->data[0] + y * fr->linesize[0];
            for (int x = 0; x < W; x++) {
                int band = (x * 3) / W;
                row[x] = (band == 0) ? 90 : ((band == 1) ? 170 : 230);
            }
        }
        for (int y = 0; y < H / 2; y++) {
            memset(fr->data[1] + y * fr->linesize[1], 128, (size_t)(W / 2));
            memset(fr->data[2] + y * fr->linesize[2], 128, (size_t)(W / 2));
        }
        avcodec_send_frame(venc, fr);
        av_frame_free(&fr);
        AVPacket* pk = av_packet_alloc();
        while (avcodec_receive_packet(venc, pk) == 0) {
            av_packet_rescale_ts(pk, (AVRational){1, FPS}, vst->time_base);
            pk->stream_index = vst->index;
            pl_add(&list, pk);
            pk = av_packet_alloc();
        }
        av_packet_free(&pk);
    }
    avcodec_send_frame(venc, NULL);
    for (;;) {
        AVPacket* pk = av_packet_alloc();
        if (avcodec_receive_packet(venc, pk) != 0) { av_packet_free(&pk); break; }
        av_packet_rescale_ts(pk, (AVRational){1, FPS}, vst->time_base);
        pk->stream_index = vst->index;
        pl_add(&list, pk);
    }

    const char* cueAss[2] = {
        "0,0,Default,,0,0,0,,MKV 内嵌字幕一",
        "0,0,Default,,0,0,0,,{\\an8\\pos(192,36)\\fs24\\c&H0000FF&}MKV 顶部字幕\\N第二行"
    };
    int cueStart[2] = { 200, 1400 };
    int cueDur[2] = { 1000, 600 };
    for (int c = 0; c < 2; c++) {
        AVSubtitleRect rect;
        memset(&rect, 0, sizeof(rect));
        rect.type = SUBTITLE_ASS;
        rect.ass = (char*)cueAss[c];
        AVSubtitleRect* rects[1] = { &rect };
        AVSubtitle sub;
        memset(&sub, 0, sizeof(sub));
        sub.num_rects = 1;
        sub.rects = rects;
        sub.start_display_time = 0;
        sub.end_display_time = cueDur[c];
        sub.pts = (int64_t)cueStart[c] * 1000;
        uint8_t sbuf[4096];
        int slen = avcodec_encode_subtitle(senc, sbuf, sizeof(sbuf), &sub);
        if (slen <= 0) { fprintf(stderr, "encode ass subtitle failed %d\n", slen); return -1; }
        AVPacket* pk = av_packet_alloc();
        av_new_packet(pk, slen);
        memcpy(pk->data, sbuf, (size_t)slen);
        pk->stream_index = sst->index;
        pk->pts = pk->dts = cueStart[c];
        pk->duration = cueDur[c];
        pl_add(&list, pk);
    }

    for (;;) {
        int best = -1;
        for (int i = 0; i < list.count; i++) {
            if (!list.items[i]) continue;
            if (best < 0) { best = i; continue; }
            AVStream* s1 = oc->streams[list.items[i]->stream_index];
            AVStream* s2 = oc->streams[list.items[best]->stream_index];
            int64_t a = av_rescale_q(list.items[i]->dts, s1->time_base, (AVRational){1, 1000000});
            int64_t b = av_rescale_q(list.items[best]->dts, s2->time_base, (AVRational){1, 1000000});
            if (a < b) best = i;
        }
        if (best < 0) break;
        av_interleaved_write_frame(oc, list.items[best]);
        av_packet_free(&list.items[best]);
    }
    free(list.items);
    av_write_trailer(oc);
    if (!(oc->oformat->flags & AVFMT_NOFILE)) avio_closep(&oc->pb);
    avcodec_free_context(&venc);
    avcodec_free_context(&senc);
    avformat_free_context(oc);
    return 0;
}

int main(int argc, char** argv) {
    const char* dir = argc > 1 ? argv[1] : ".";
    char p[1024];
    snprintf(p, sizeof(p), "%s/sine_2s.wav", dir);
    if (write_sine_wav(p, 44100, 2) != 0) { fprintf(stderr, "wav failed\n"); return 1; }
    printf("wrote %s\n", p);
    snprintf(p, sizeof(p), "%s/tone_2s.flac", dir);
    if (write_flac(p, 44100, 2) != 0) { fprintf(stderr, "flac failed\n"); return 1; }
    printf("wrote %s\n", p);
    snprintf(p, sizeof(p), "%s/clip_3s.mp4", dir);
    if (write_mp4(p) != 0) { fprintf(stderr, "mp4 failed\n"); return 1; }
    printf("wrote %s\n", p);
    snprintf(p, sizeof(p), "%s/portrait_rot90.mp4", dir);
    if (write_rot90(p) != 0) { fprintf(stderr, "rot90 failed\n"); return 1; }
    printf("wrote %s\n", p);
    snprintf(p, sizeof(p), "%s/multi_audio.mp4", dir);
    if (write_multi_audio(p) != 0) { fprintf(stderr, "multi_audio failed\n"); return 1; }
    printf("wrote %s\n", p);
    snprintf(p, sizeof(p), "%s/embedded_sub.mp4", dir);
    if (write_embedded_sub(p) != 0) { fprintf(stderr, "embedded_sub failed\n"); return 1; }
    printf("wrote %s\n", p);
    snprintf(p, sizeof(p), "%s/multi_video.mp4", dir);
    if (write_multi_video(p) != 0) { fprintf(stderr, "multi_video failed\n"); return 1; }
    printf("wrote %s\n", p);
    snprintf(p, sizeof(p), "%s/embedded_sub.mkv", dir);
    if (write_embedded_ass_mkv(p) != 0) { fprintf(stderr, "embedded_sub.mkv failed\n"); return 1; }
    printf("wrote %s\n", p);
    return 0;
}
