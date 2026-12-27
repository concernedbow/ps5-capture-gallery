/* Thumbnails and browser friendly versions of screenshots, cached as JPEG. */
#include "app.h"

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <utime.h>

#define CACHE_LIMIT (1024ull << 20)
#define MAX_RUNNING 2 /* a decoded 4K frame is large, so keep this low */

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t freed = PTHREAD_COND_INITIALIZER;
static char running[MAX_RUNNING][700]; /* output paths being made */

static AVFrame *decode_still(const char *path, enum AVCodecID codec_id)
{
    AVFrame *frame = NULL;
    AVPacket *pkt = NULL;
    AVCodecContext *c = NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    rewind(f);
    if (size <= 0 || size > 256 << 20) goto done;
    pkt = av_packet_alloc();
    c = avcodec_alloc_context3(avcodec_find_decoder(codec_id));
    if (!pkt || !c || av_new_packet(pkt, (int)size) < 0) goto done;
    if (fread(pkt->data, 1, (size_t)size, f) != (size_t)size) goto done;
    c->thread_count = 1;
    if (avcodec_open2(c, NULL, NULL) < 0 || avcodec_send_packet(c, pkt) < 0) goto done;
    avcodec_send_packet(c, NULL);
    frame = av_frame_alloc();
    if (frame && avcodec_receive_frame(c, frame) < 0) av_frame_free(&frame);
done:
    fclose(f);
    av_packet_free(&pkt);
    avcodec_free_context(&c);
    return frame;
}

static AVFrame *decode_video_frame(const char *path)
{
    AVFormatContext *fmt = NULL;
    AVCodecContext *c = NULL;
    const AVCodec *codec = NULL;
    AVPacket *pkt = av_packet_alloc();
    AVFrame *frame = av_frame_alloc();
    bool ok = false, eof = false;
    if (!pkt || !frame || avformat_open_input(&fmt, path, NULL, NULL) < 0) goto done;
    if (avformat_find_stream_info(fmt, NULL) < 0) goto done;
    int vi = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
    if (vi < 0 || !codec) goto done;
    c = avcodec_alloc_context3(codec);
    if (!c || avcodec_parameters_to_context(c, fmt->streams[vi]->codecpar) < 0) goto done;
    c->thread_count = 2;
    c->thread_type = FF_THREAD_SLICE; /* frame threads only add delay here */
    if (avcodec_open2(c, codec, NULL) < 0) goto done;
    /* The first frame is often black, so aim a little way in. */
    if (fmt->duration > 0) {
        int64_t at = fmt->duration / 4 < 3 * AV_TIME_BASE ? fmt->duration / 4 : 3 * AV_TIME_BASE;
        if (fmt->start_time != AV_NOPTS_VALUE) at += fmt->start_time;
        av_seek_frame(fmt, -1, at, AVSEEK_FLAG_BACKWARD);
    }
    while (!ok) {
        int r = avcodec_receive_frame(c, frame);
        if (r == 0) {
            ok = true;
        } else if (r != AVERROR(EAGAIN) || eof) {
            break;
        } else if (av_read_frame(fmt, pkt) < 0) {
            eof = true;
            avcodec_send_packet(c, NULL);
        } else {
            if (pkt->stream_index == vi) avcodec_send_packet(c, pkt);
            av_packet_unref(pkt);
        }
    }
    if (ok && frame->color_trc == AVCOL_TRC_UNSPECIFIED) frame->color_trc = c->color_trc;
    if (ok && frame_is_hdr(frame) && frame->format == AV_PIX_FMT_YUV420P10) {
        AVFrame *sdr = av_frame_alloc();
        ToneMapper *tm = tonemapper_new(1, frame->color_trc == AVCOL_TRC_ARIB_STD_B67);
        if (sdr && tm) {
            sdr->format = AV_PIX_FMT_YUV420P;
            sdr->width = frame->width;
            sdr->height = frame->height;
            if (av_frame_get_buffer(sdr, 0) == 0) {
                tonemapper_run(tm, frame, sdr);
                FFSWAP(AVFrame *, frame, sdr);
            }
        }
        tonemapper_free(tm);
        av_frame_free(&sdr);
    }
done:
    if (!ok) av_frame_free(&frame);
    av_packet_free(&pkt);
    avcodec_free_context(&c);
    avformat_close_input(&fmt);
    return frame;
}

static bool write_jpeg(const AVFrame *src, int max_side, const char *path)
{
    int w = src->width, h = src->height, side = w > h ? w : h;
    if (side > max_side) {
        w = (int)((int64_t)w * max_side / side);
        h = (int)((int64_t)h * max_side / side);
        if (w < 1) w = 1;
        if (h < 1) h = 1;
    }
    bool ok = false, thumb = max_side <= 640;
    struct SwsContext *sws = NULL;
    AVCodecContext *c = avcodec_alloc_context3(avcodec_find_encoder(AV_CODEC_ID_MJPEG));
    AVFrame *dst = av_frame_alloc();
    AVPacket *pkt = av_packet_alloc();
    FILE *f = NULL;
    if (!c || !dst || !pkt) goto done;
    dst->format = AV_PIX_FMT_YUVJ420P;
    dst->width = w;
    dst->height = h;
    if (av_frame_get_buffer(dst, 0) < 0) goto done;
    sws = sws_getContext(src->width, src->height, src->format, w, h, dst->format,
                         (side > max_side ? SWS_AREA : SWS_BICUBIC) | SWS_ACCURATE_RND, NULL, NULL,
                         NULL);
    if (!sws) goto done;
    /* JPEG is always BT.601 full range, HD video usually isn't. */
    int from = src->colorspace == AVCOL_SPC_BT709 ? SWS_CS_ITU709
             : src->colorspace == AVCOL_SPC_BT2020_NCL ? SWS_CS_BT2020
             : src->colorspace == AVCOL_SPC_UNSPECIFIED && src->height >= 720 &&
               src->color_range != AVCOL_RANGE_JPEG ? SWS_CS_ITU709 : SWS_CS_ITU601;
    bool full = src->color_range == AVCOL_RANGE_JPEG || src->format == AV_PIX_FMT_YUVJ420P ||
                src->format == AV_PIX_FMT_YUVJ422P || src->format == AV_PIX_FMT_YUVJ444P;
    sws_setColorspaceDetails(sws, sws_getCoefficients(from), full,
                             sws_getCoefficients(SWS_CS_ITU601), 1, 0, 1 << 16, 1 << 16);
    if (sws_scale(sws, (const uint8_t *const *)src->data, src->linesize, 0, src->height, dst->data,
                  dst->linesize) <= 0)
        goto done;
    c->width = w;
    c->height = h;
    c->pix_fmt = dst->format;
    c->color_range = AVCOL_RANGE_JPEG;
    c->time_base = (AVRational){1, 25};
    c->flags |= AV_CODEC_FLAG_QSCALE;
    c->thread_count = 1;
    dst->quality = c->global_quality = FF_QP2LAMBDA * (thumb ? 5 : 2);
    if (avcodec_open2(c, c->codec, NULL) < 0 || avcodec_send_frame(c, dst) < 0 ||
        avcodec_receive_packet(c, pkt) < 0)
        goto done;
    f = fopen(path, "wb");
    if (f) {
        ok = fwrite(pkt->data, 1, (size_t)pkt->size, f) == (size_t)pkt->size;
        ok = fclose(f) == 0 && ok;
    }
done:
    sws_freeContext(sws);
    avcodec_free_context(&c);
    av_frame_free(&dst);
    av_packet_free(&pkt);
    return ok;
}

static bool make(const Item *it, int max_side, const char *path)
{
    AVFrame *f = it->kind == KIND_VIDEO ? decode_video_frame(it->path)
               : !strcmp(it->ext, "jxr") ? jxr_decode(it->path)
               : decode_still(it->path, !strcmp(it->ext, "png") ? AV_CODEC_ID_PNG
                                                                : AV_CODEC_ID_MJPEG);
    if (!f) return false;
    char part[720];
    snprintf(part, sizeof part, "%s.part", path);
    bool ok = write_jpeg(f, max_side, part) && rename(part, path) == 0;
    if (!ok) unlink(part);
    av_frame_free(&f);
    return ok;
}

bool image_get(const Item *it, int max_side, char *path, size_t path_size)
{
    char dir[300];
    snprintf(dir, sizeof dir, "%s/images", g_data_root);
    snprintf(path, path_size, "%s/%s-%llx-%d.jpg", dir, it->id,
             (unsigned long long)it->mtime ^ (it->size << 20), max_side);
    if (file_exists(path)) return true;

    /* Wait for a free slot, and for anyone already making this very image. */
    int slot;
    pthread_mutex_lock(&lock);
    for (;;) {
        bool busy = false;
        slot = -1;
        for (int i = 0; i < MAX_RUNNING; i++) {
            if (!running[i][0]) slot = i;
            else if (!strcmp(running[i], path)) busy = true;
        }
        if (!busy && slot >= 0) break;
        pthread_cond_wait(&freed, &lock);
    }
    snprintf(running[slot], sizeof running[slot], "%s", path);
    pthread_mutex_unlock(&lock);

    bool ok = file_exists(path);
    if (!ok) {
        static atomic_uint made;
        make_dirs(dir);
        if (atomic_fetch_add(&made, 1) % 200 == 0) trim_dir(dir, CACHE_LIMIT);
        ok = make(it, max_side, path);
    }
    pthread_mutex_lock(&lock);
    running[slot][0] = 0;
    pthread_cond_broadcast(&freed);
    pthread_mutex_unlock(&lock);
    return ok;
}
