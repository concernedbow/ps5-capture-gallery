/* WebM (VP9 + Opus) to MP4, on the console.
 *
 * MODE_H264 re-encodes to H.264 + AAC, which every phone and app accepts.
 * MODE_COPY only changes the container: instant and lossless, but the result
 * is still VP9 and iOS Photos won't take it. */
#include "app.h"

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>

/* Every codec thread holds on to whole frames, so more of them costs memory
 * the console may not give a payload. */
#define DECODE_THREADS 4
#define ENCODE_THREADS 8

typedef struct {
    ConvertOpts opts;
    ConvertCtl *ctl;
    AVFormatContext *in, *out;
    AVStream *vin, *ain, *vout, *aout;
    AVCodecContext *vdec, *venc, *adec, *aenc;
    struct SwsContext *sws;
    ToneMapper *tm;
    SwrContext *swr;
    AVAudioFifo *fifo;
    AVFrame *frame, *sdr, *scaled, *pcm;
    AVPacket *pkt, *enc_pkt;
    int64_t origin;    /* start of the input, in AV_TIME_BASE */
    int64_t last_vpts;
    int64_t audio_pts; /* samples sent to the encoder; <0 until audio starts */
    int64_t audio_in;  /* samples taken from the decoder, same timeline */
} Conv;

static AVCodecContext *open_decoder(AVStream *st, int threads)
{
    const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
    AVCodecContext *c = codec ? avcodec_alloc_context3(codec) : NULL;
    if (!c) return NULL;
    c->thread_count = threads;
    c->pkt_timebase = st->time_base;
    if (avcodec_parameters_to_context(c, st->codecpar) < 0 || avcodec_open2(c, codec, NULL) < 0)
        avcodec_free_context(&c);
    return c;
}

static int drain(Conv *cv, AVCodecContext *enc, AVStream *st)
{
    int r;
    while ((r = avcodec_receive_packet(enc, cv->enc_pkt)) == 0) {
        cv->enc_pkt->stream_index = st->index;
        av_packet_rescale_ts(cv->enc_pkt, enc->time_base, st->time_base);
        if ((r = av_interleaved_write_frame(cv->out, cv->enc_pkt)) < 0) return r;
    }
    return r == AVERROR(EAGAIN) || r == AVERROR_EOF ? 0 : r;
}

static AVFrame *new_picture(int w, int h)
{
    AVFrame *f = av_frame_alloc();
    if (!f) return NULL;
    f->format = AV_PIX_FMT_YUV420P;
    f->width = w;
    f->height = h;
    if (av_frame_get_buffer(f, 0) < 0) av_frame_free(&f);
    return f;
}

static bool open_h264(Conv *cv, const AVFrame *f)
{
    int threads = platform_cpu_count();
    int w = f->width, h = f->height;
    if (cv->opts.max_height && h > cv->opts.max_height) {
        w = (int)((int64_t)w * cv->opts.max_height / h);
        h = cv->opts.max_height;
    }
    w &= ~1;
    h &= ~1;
    AVCodecContext *c = cv->venc = avcodec_alloc_context3(avcodec_find_encoder_by_name("libx264"));
    if (!c) return false;
    bool hdr = frame_is_hdr(f) && f->format == AV_PIX_FMT_YUV420P10;
    c->width = w;
    c->height = h;
    c->pix_fmt = AV_PIX_FMT_YUV420P;
    c->sample_aspect_ratio = f->sample_aspect_ratio;
    c->time_base = (AVRational){1, 90000};
    c->framerate = av_guess_frame_rate(cv->in, cv->vin, NULL);
    if (c->framerate.num <= 0) c->framerate = (AVRational){60, 1};
    c->gop_size = (int)(2 * av_q2d(c->framerate) + 0.5);
    c->max_b_frames = 2;
    c->thread_count = FFMIN(threads, ENCODE_THREADS);
    c->color_range = AVCOL_RANGE_MPEG;
    if (hdr || f->colorspace == AVCOL_SPC_UNSPECIFIED) {
        c->colorspace = AVCOL_SPC_BT709;
        c->color_primaries = AVCOL_PRI_BT709;
        c->color_trc = AVCOL_TRC_BT709;
    } else {
        c->colorspace = f->colorspace;
        c->color_primaries = f->color_primaries;
        c->color_trc = f->color_trc;
    }
    if (cv->out->oformat->flags & AVFMT_GLOBALHEADER) c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    av_opt_set(c->priv_data, "preset", "veryfast", 0);
    av_opt_set(c->priv_data, "crf", "20", 0);
    av_opt_set(c->priv_data, "profile", "high", 0);
    /* Fewer queued frames: a 4K one is 12 MB. */
    av_opt_set(c->priv_data, "x264-params", "rc-lookahead=10:sync-lookahead=0", 0);
    if (avcodec_open2(c, c->codec, NULL) < 0) return false;

    if (hdr) {
        cv->tm = tonemapper_new(threads, f->color_trc == AVCOL_TRC_ARIB_STD_B67);
        cv->sdr = new_picture(f->width, f->height);
        if (!cv->tm || !cv->sdr) return false;
    }
    if ((!hdr && f->format != AV_PIX_FMT_YUV420P) || w != f->width || h != f->height ||
        (!hdr && f->color_range == AVCOL_RANGE_JPEG)) {
        struct SwsContext *s = cv->sws = sws_alloc_context();
        cv->scaled = new_picture(w, h);
        if (!s || !cv->scaled) return false;
        av_opt_set_int(s, "srcw", f->width, 0);
        av_opt_set_int(s, "srch", f->height, 0);
        av_opt_set_int(s, "src_format", hdr ? AV_PIX_FMT_YUV420P : f->format, 0);
        av_opt_set_int(s, "dstw", w, 0);
        av_opt_set_int(s, "dsth", h, 0);
        av_opt_set_int(s, "dst_format", AV_PIX_FMT_YUV420P, 0);
        av_opt_set_int(s, "src_range", !hdr && f->color_range == AVCOL_RANGE_JPEG, 0);
        av_opt_set_int(s, "sws_flags", SWS_BICUBIC, 0);
        av_opt_set_int(s, "threads", threads, 0);
        if (sws_init_context(s, NULL, NULL) < 0) return false;
    }
    cv->vout = avformat_new_stream(cv->out, NULL);
    if (!cv->vout || avcodec_parameters_from_context(cv->vout->codecpar, c) < 0) return false;
    cv->vout->time_base = c->time_base;
    cv->vout->avg_frame_rate = c->framerate;
    return true;
}

static bool open_aac(Conv *cv)
{
    if (!cv->ain) return true;
    cv->adec = open_decoder(cv->ain, 1);
    AVCodecContext *c = cv->aenc = avcodec_alloc_context3(avcodec_find_encoder(AV_CODEC_ID_AAC));
    if (!cv->adec || !c) return false;
    c->sample_rate = 48000;
    c->sample_fmt = AV_SAMPLE_FMT_FLTP;
    c->ch_layout = (AVChannelLayout)AV_CHANNEL_LAYOUT_STEREO;
    c->bit_rate = 192000;
    c->time_base = (AVRational){1, c->sample_rate};
    if (cv->out->oformat->flags & AVFMT_GLOBALHEADER) c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (avcodec_open2(c, c->codec, NULL) < 0) return false;
    if (swr_alloc_set_opts2(&cv->swr, &c->ch_layout, c->sample_fmt, c->sample_rate,
                            &cv->adec->ch_layout, cv->adec->sample_fmt, cv->adec->sample_rate, 0,
                            NULL) < 0 || swr_init(cv->swr) < 0)
        return false;
    cv->fifo = av_audio_fifo_alloc(c->sample_fmt, 2, 48000);
    cv->pcm = av_frame_alloc();
    cv->aout = avformat_new_stream(cv->out, NULL);
    if (!cv->fifo || !cv->pcm || !cv->aout ||
        avcodec_parameters_from_context(cv->aout->codecpar, c) < 0)
        return false;
    cv->aout->time_base = c->time_base;
    return true;
}

static int encode_audio(Conv *cv, bool flush)
{
    AVCodecContext *c = cv->aenc;
    while (av_audio_fifo_size(cv->fifo) >= (flush ? 1 : c->frame_size)) {
        AVFrame *f = cv->pcm;
        av_frame_unref(f);
        f->nb_samples = FFMIN(c->frame_size, av_audio_fifo_size(cv->fifo));
        f->format = c->sample_fmt;
        f->sample_rate = c->sample_rate;
        int r = av_channel_layout_copy(&f->ch_layout, &c->ch_layout);
        if (r < 0 || (r = av_frame_get_buffer(f, 0)) < 0) return r;
        if (av_audio_fifo_read(cv->fifo, (void **)f->data, f->nb_samples) < f->nb_samples)
            return AVERROR(ENOMEM);
        f->pts = cv->audio_pts;
        cv->audio_pts += f->nb_samples;
        if ((r = avcodec_send_frame(c, f)) < 0 || (r = drain(cv, c, cv->aout)) < 0) return r;
    }
    if (!flush) return 0;
    int r = avcodec_send_frame(c, NULL);
    return r < 0 ? r : drain(cv, c, cv->aout);
}

static int push_silence(Conv *cv, int64_t samples)
{
    uint8_t *data[2] = {0};
    int line;
    while (samples > 0) {
        int n = (int)FFMIN(samples, 48000);
        if (av_samples_alloc(data, &line, 2, n, AV_SAMPLE_FMT_FLTP, 0) < 0) return AVERROR(ENOMEM);
        av_samples_set_silence(data, 0, n, 2, AV_SAMPLE_FMT_FLTP);
        int r = av_audio_fifo_write(cv->fifo, (void **)data, n);
        av_freep(&data[0]);
        if (r < n || (r = encode_audio(cv, false)) < 0) return AVERROR(ENOMEM);
        samples -= n;
        cv->audio_in += n;
    }
    return 0;
}

static int on_audio(Conv *cv, const AVFrame *f) /* NULL drains the resampler */
{
    int max = f ? swr_get_out_samples(cv->swr, f->nb_samples) : swr_get_out_samples(cv->swr, 0);
    uint8_t *data[2] = {0};
    int line, r;
    if (f && f->pts != AV_NOPTS_VALUE) {
        int64_t at = av_rescale_q(f->pts, cv->ain->time_base, (AVRational){1, 48000}) -
                     av_rescale_q(cv->origin, AV_TIME_BASE_Q, (AVRational){1, 48000});
        if (cv->audio_pts < 0) cv->audio_pts = cv->audio_in = at > 0 ? at : 0;
        /* Fill real gaps so sound stays with the picture; ignore jitter. */
        if (at - cv->audio_in > 2400 && (r = push_silence(cv, at - cv->audio_in)) < 0) return r;
    }
    if (max <= 0) return 0;
    if (cv->audio_pts < 0) cv->audio_pts = cv->audio_in = 0;
    if (av_samples_alloc(data, &line, 2, max, AV_SAMPLE_FMT_FLTP, 0) < 0) return AVERROR(ENOMEM);
    int n = swr_convert(cv->swr, data, max, f ? (const uint8_t **)f->extended_data : NULL,
                        f ? f->nb_samples : 0);
    r = n < 0 ? n : av_audio_fifo_write(cv->fifo, (void **)data, n);
    av_freep(&data[0]);
    if (r < 0) return r;
    cv->audio_in += n;
    return encode_audio(cv, false);
}

static int on_video(Conv *cv, AVFrame *f)
{
    AVFrame *pic = f;
    if (cv->tm) {
        if (f->format != AV_PIX_FMT_YUV420P10 || f->width != cv->sdr->width ||
            f->height != cv->sdr->height)
            return AVERROR_INVALIDDATA;
        if (av_frame_make_writable(cv->sdr) < 0) return AVERROR(ENOMEM);
        tonemapper_run(cv->tm, f, cv->sdr);
        pic = cv->sdr;
    }
    if (cv->sws) {
        if (av_frame_make_writable(cv->scaled) < 0) return AVERROR(ENOMEM);
        int r = sws_scale_frame(cv->sws, cv->scaled, pic);
        if (r < 0) return r;
        pic = cv->scaled;
    }
    if (pic->width != cv->venc->width || pic->height != cv->venc->height) return AVERROR_INVALIDDATA;
    int64_t pts = f->best_effort_timestamp;
    if (pts == AV_NOPTS_VALUE) return 0;
    pts = av_rescale_q(pts, cv->vin->time_base, cv->venc->time_base) -
          av_rescale_q(cv->origin, AV_TIME_BASE_Q, cv->venc->time_base);
    if (pts <= cv->last_vpts) return 0;
    pic->pts = cv->last_vpts = pts;
    pic->pict_type = AV_PICTURE_TYPE_NONE;
    int r = avcodec_send_frame(cv->venc, pic);
    return r < 0 ? r : drain(cv, cv->venc, cv->vout);
}

/* Sends one packet (NULL flushes) and handles whatever comes out. */
static int decode(Conv *cv, AVCodecContext *dec, AVPacket *pkt, bool video)
{
    int r = avcodec_send_packet(dec, pkt);
    if (r < 0 && r != AVERROR_EOF && r != AVERROR_INVALIDDATA) return r; /* skip damaged packets */
    while (!cv->ctl->cancel && (r = avcodec_receive_frame(dec, cv->frame)) == 0) {
        r = video ? on_video(cv, cv->frame) : on_audio(cv, cv->frame);
        av_frame_unref(cv->frame);
        if (r < 0) return r;
    }
    return r == AVERROR(EAGAIN) || r == AVERROR_EOF || r == AVERROR_INVALIDDATA ? 0 : r;
}

static void progress(Conv *cv, const AVPacket *pkt)
{
    if (pkt->pts == AV_NOPTS_VALUE || cv->in->duration <= 0) return;
    int64_t us = av_rescale_q(pkt->pts, cv->in->streams[pkt->stream_index]->time_base,
                              AV_TIME_BASE_Q) - cv->origin;
    int64_t p = us * 1000 / cv->in->duration;
    if (p > cv->ctl->permille) cv->ctl->permille = p > 999 ? 999 : (int)p;
}

static bool begin_file(Conv *cv, const char *dst)
{
    AVDictionary *o = NULL;
    av_dict_set(&o, "movflags", "+faststart", 0);
    bool ok = avio_open(&cv->out->pb, dst, AVIO_FLAG_WRITE) >= 0 &&
              avformat_write_header(cv->out, &o) >= 0;
    av_dict_free(&o);
    return ok;
}

static AVStream *copy_stream(Conv *cv, AVStream *in)
{
    if (!in) return NULL;
    AVStream *st = avformat_new_stream(cv->out, NULL);
    if (!st || avcodec_parameters_copy(st->codecpar, in->codecpar) < 0) return NULL;
    st->codecpar->codec_tag = 0;
    st->time_base = in->time_base;
    st->avg_frame_rate = in->avg_frame_rate;
    return st;
}

static const char *run_copy(Conv *cv, const char *dst)
{
    cv->vout = copy_stream(cv, cv->vin);
    cv->aout = copy_stream(cv, cv->ain);
    if (!cv->vout || (cv->ain && !cv->aout) || !begin_file(cv, dst))
        return "This clip can't be repackaged. Try the H.264 option.";
    int r;
    while (!cv->ctl->cancel && (r = av_read_frame(cv->in, cv->pkt)) >= 0) {
        AVStream *in = cv->in->streams[cv->pkt->stream_index];
        AVStream *out = in == cv->vin ? cv->vout : in == cv->ain ? cv->aout : NULL;
        if (!out) {
            av_packet_unref(cv->pkt);
            continue;
        }
        progress(cv, cv->pkt);
        int64_t off = av_rescale_q(cv->origin, AV_TIME_BASE_Q, in->time_base);
        if (cv->pkt->pts != AV_NOPTS_VALUE) cv->pkt->pts -= off;
        if (cv->pkt->dts != AV_NOPTS_VALUE) cv->pkt->dts -= off;
        av_packet_rescale_ts(cv->pkt, in->time_base, out->time_base);
        cv->pkt->stream_index = out->index;
        cv->pkt->pos = -1;
        if (av_interleaved_write_frame(cv->out, cv->pkt) < 0) return "Writing the MP4 failed.";
    }
    return av_write_trailer(cv->out) < 0 ? "Writing the MP4 failed." : NULL;
}

static const char *run_h264(Conv *cv, const char *dst)
{
    static const char *failed = "The conversion failed part way through.";
    cv->vdec = open_decoder(cv->vin, FFMIN(platform_cpu_count(), DECODE_THREADS));
    if (!cv->vdec) return "This clip's video format isn't supported.";
    /* The encoder is set up from a real frame because the container doesn't
     * always say whether a clip is HDR. That needs the file read twice. */
    bool got = false, eof = false;
    while (!got && !cv->ctl->cancel) {
        int r = avcodec_receive_frame(cv->vdec, cv->frame);
        if (r == 0) {
            got = true;
        } else if (r != AVERROR(EAGAIN) || eof) {
            break;
        } else if (av_read_frame(cv->in, cv->pkt) < 0) {
            eof = true;
            avcodec_send_packet(cv->vdec, NULL);
        } else {
            if (cv->pkt->stream_index == cv->vin->index) avcodec_send_packet(cv->vdec, cv->pkt);
            av_packet_unref(cv->pkt);
        }
    }
    if (cv->ctl->cancel) return NULL;
    if (!got) return "No picture could be read from this clip.";
    if (cv->frame->color_trc == AVCOL_TRC_UNSPECIFIED) cv->frame->color_trc = cv->vdec->color_trc;
    if (!open_h264(cv, cv->frame)) return "The H.264 encoder couldn't start.";
    if (!open_aac(cv)) return "The sound in this clip isn't supported.";
    if (!begin_file(cv, dst)) return "The MP4 couldn't be created on the console.";
    av_frame_unref(cv->frame);
    avcodec_flush_buffers(cv->vdec);
    if (av_seek_frame(cv->in, -1, cv->origin, AVSEEK_FLAG_BACKWARD) < 0) return failed;

    while (!cv->ctl->cancel && av_read_frame(cv->in, cv->pkt) >= 0) {
        int r = 0;
        if (cv->pkt->stream_index == cv->vin->index) {
            progress(cv, cv->pkt);
            r = decode(cv, cv->vdec, cv->pkt, true);
        } else if (cv->ain && cv->pkt->stream_index == cv->ain->index) {
            r = decode(cv, cv->adec, cv->pkt, false);
        }
        av_packet_unref(cv->pkt);
        if (r < 0) return failed;
    }
    if (cv->ctl->cancel) return NULL;
    if (decode(cv, cv->vdec, NULL, true) < 0) return failed;
    if (avcodec_send_frame(cv->venc, NULL) < 0 || drain(cv, cv->venc, cv->vout) < 0) return failed;
    if (cv->ain && (decode(cv, cv->adec, NULL, false) < 0 || on_audio(cv, NULL) < 0 ||
                    encode_audio(cv, true) < 0))
        return failed;
    return av_write_trailer(cv->out) < 0 ? "Writing the MP4 failed." : NULL;
}

const char *convert_file(const char *src, const char *dst, ConvertOpts opts, ConvertCtl *ctl)
{
    Conv cv = {.opts = opts, .ctl = ctl, .last_vpts = -1, .audio_pts = -1};
    const char *err = "Not enough memory.";
    cv.frame = av_frame_alloc();
    cv.pkt = av_packet_alloc();
    cv.enc_pkt = av_packet_alloc();
    if (!cv.frame || !cv.pkt || !cv.enc_pkt) goto done;
    err = "This clip couldn't be opened.";
    if (avformat_open_input(&cv.in, src, NULL, NULL) < 0 ||
        avformat_find_stream_info(cv.in, NULL) < 0)
        goto done;
    int v = av_find_best_stream(cv.in, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    int a = av_find_best_stream(cv.in, AVMEDIA_TYPE_AUDIO, -1, v, NULL, 0);
    if (v < 0) goto done;
    cv.vin = cv.in->streams[v];
    cv.ain = a >= 0 ? cv.in->streams[a] : NULL;
    cv.origin = cv.in->start_time == AV_NOPTS_VALUE ? 0 : cv.in->start_time;
    if (avformat_alloc_output_context2(&cv.out, NULL, "mp4", dst) < 0) goto done;
    err = opts.mode == MODE_COPY ? run_copy(&cv, dst) : run_h264(&cv, dst);
done:
    avcodec_free_context(&cv.vdec);
    avcodec_free_context(&cv.venc);
    avcodec_free_context(&cv.adec);
    avcodec_free_context(&cv.aenc);
    sws_freeContext(cv.sws);
    swr_free(&cv.swr);
    tonemapper_free(cv.tm);
    if (cv.fifo) av_audio_fifo_free(cv.fifo);
    av_frame_free(&cv.frame);
    av_frame_free(&cv.sdr);
    av_frame_free(&cv.scaled);
    av_frame_free(&cv.pcm);
    av_packet_free(&cv.pkt);
    av_packet_free(&cv.enc_pkt);
    if (cv.out) {
        if (cv.out->pb && avio_closep(&cv.out->pb) < 0 && !err) err = "Writing the MP4 failed.";
        avformat_free_context(cv.out);
    }
    avformat_close_input(&cv.in);
    return err;
}
