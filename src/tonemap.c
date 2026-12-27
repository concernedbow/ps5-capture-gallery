/* HDR to SDR. Screenshots go through tonemap_nits() pixel by pixel. Video uses
 * the same maths baked into a 3D table that is applied straight to 10 bit
 * 4:2:0 frames, which is fast enough for 4K. */
#include "app.h"

#include <libavutil/frame.h>
#include <libavutil/pixdesc.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>

#define SDR_WHITE 203.0f /* nits, BT.2408 reference white */
#define PEAK 1000.0f
#define KNEE 0.4f

float pq_to_nits(float v)
{
    float p = powf(v < 0 ? 0 : v, 1.0f / 78.84375f);
    float num = p - 0.8359375f;
    if (num <= 0) return 0;
    return 10000.0f * powf(num / (18.8515625f - 18.6875f * p), 1.0f / 0.1593017578125f);
}

void bt2020_to_bt709(float c[3])
{
    float r = c[0], g = c[1], b = c[2];
    c[0] = 1.6605f * r - 0.5876f * g - 0.0728f * b;
    c[1] = -0.1246f * r + 1.1329f * g - 0.0083f * b;
    c[2] = -0.0182f * r - 0.1006f * g + 1.1187f * b;
}

void tonemap_nits(float c[3])
{
    float m = 0;
    for (int i = 0; i < 3; i++) {
        c[i] = c[i] > 0 ? c[i] / SDR_WHITE : 0; /* false for NaN too */
        if (c[i] > m) m = c[i];
    }
    if (m > KNEE) {
        /* Unchanged below the knee, then a shoulder that reaches 1.0 at PEAK. */
        const float top = (PEAK / SDR_WHITE - KNEE) / (1 - KNEE);
        float u = (m - KNEE) / (1 - KNEE);
        float mapped = u >= top ? 1.0f : KNEE + (1 - KNEE) * u * (1 + u / (top * top)) / (1 + u);
        for (int i = 0; i < 3; i++) c[i] *= mapped / m;
    }
    for (int i = 0; i < 3; i++) {
        float v = c[i];
        v = v <= 0.0031308f ? v * 12.92f : 1.055f * powf(v, 1 / 2.4f) - 0.055f;
        c[i] = v > 1 ? 1 : v;
    }
}

bool frame_is_hdr(const AVFrame *f)
{
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(f->format);
    if (!d || d->comp[0].depth < 10) return false;
    if (f->color_trc == AVCOL_TRC_SMPTE2084 || f->color_trc == AVCOL_TRC_ARIB_STD_B67) return true;
    /* VP9 itself has no transfer field, so a file may only say "BT.2020". */
    return f->color_trc == AVCOL_TRC_UNSPECIFIED && f->colorspace == AVCOL_SPC_BT2020_NCL;
}

#define NY 65
#define NC 33

struct ToneMapper {
    float lut[NC][NC][NY][3]; /* [cr][cb][y], 8 bit code values out */
    int threads;
    pthread_t tid[32];
    pthread_mutex_t lock;
    pthread_cond_t start, done;
    unsigned gen;
    int next_row, rows, pending;
    bool quit;
    const AVFrame *src;
    AVFrame *dst;
};

static void hlg_to_nits(float c[3])
{
    float lum = 0;
    static const float w[3] = {0.2627f, 0.6780f, 0.0593f};
    for (int i = 0; i < 3; i++) {
        float v = c[i] < 0 ? 0 : c[i];
        c[i] = v <= 0.5f ? v * v / 3 : (expf((v - 0.55991073f) / 0.17883277f) + 0.28466892f) / 12;
        lum += w[i] * c[i];
    }
    float gain = lum > 0 ? 1000.0f * powf(lum, 0.2f) : 0;
    for (int i = 0; i < 3; i++) c[i] *= gain;
}

static void build_lut(ToneMapper *t, bool hlg)
{
    for (int r = 0; r < NC; r++)
        for (int b = 0; b < NC; b++)
            for (int y = 0; y < NY; y++) {
                float yy = (y * 1024.0f / (NY - 1) - 64) / 876;
                float cb = (b * 1024.0f / (NC - 1) - 512) / 896;
                float cr = (r * 1024.0f / (NC - 1) - 512) / 896;
                float c[3] = {yy + 1.4746f * cr, yy - 0.16455f * cb - 0.57135f * cr,
                              yy + 1.8814f * cb};
                if (hlg) hlg_to_nits(c);
                else for (int i = 0; i < 3; i++) c[i] = pq_to_nits(c[i] > 1 ? 1 : c[i]);
                bt2020_to_bt709(c);
                tonemap_nits(c);
                float Y = 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
                float *o = t->lut[r][b][y];
                o[0] = 16 + 219 * Y;
                o[1] = 128 + 224 * (c[2] - Y) / 1.8556f;
                o[2] = 128 + 224 * (c[0] - Y) / 1.5748f;
            }
}

static void map_rows(ToneMapper *t, int cy0, int cy1)
{
    const AVFrame *s = t->src;
    AVFrame *d = t->dst;
    int w = s->width, h = s->height;
    for (int cy = cy0; cy < cy1; cy++) {
        const uint16_t *sy[2], *su, *sv;
        uint8_t *dy[2], *du, *dv;
        for (int k = 0; k < 2; k++) {
            int row = cy * 2 + k < h ? cy * 2 + k : h - 1;
            sy[k] = (const uint16_t *)(s->data[0] + (ptrdiff_t)row * s->linesize[0]);
            dy[k] = d->data[0] + (ptrdiff_t)row * d->linesize[0];
        }
        su = (const uint16_t *)(s->data[1] + (ptrdiff_t)cy * s->linesize[1]);
        sv = (const uint16_t *)(s->data[2] + (ptrdiff_t)cy * s->linesize[2]);
        du = d->data[1] + (ptrdiff_t)cy * d->linesize[1];
        dv = d->data[2] + (ptrdiff_t)cy * d->linesize[2];
        for (int cx = 0; cx < (w + 1) / 2; cx++) {
            int u = su[cx] & 1023, v = sv[cx] & 1023;
            int bi = u >> 5, ri = v >> 5;
            float bf = (u & 31) / 32.0f, rf = (v & 31) / 32.0f;
            const float (*col[4])[3] = {t->lut[ri][bi], t->lut[ri][bi + 1], t->lut[ri + 1][bi],
                                        t->lut[ri + 1][bi + 1]};
            float wt[4] = {(1 - rf) * (1 - bf), (1 - rf) * bf, rf * (1 - bf), rf * bf};
            int sum = 0;
            for (int k = 0; k < 4; k++) {
                int px = cx * 2 + (k & 1);
                if (px >= w) px = w - 1;
                int yv = sy[k >> 1][px] & 1023, yi = yv >> 4;
                float yf = (yv & 15) / 16.0f, o = 0.5f;
                for (int j = 0; j < 4; j++)
                    o += wt[j] * (col[j][yi][0] + yf * (col[j][yi + 1][0] - col[j][yi][0]));
                dy[k >> 1][px] = (uint8_t)o;
                sum += yv;
            }
            int yv = sum >> 2, yi = yv >> 4;
            float yf = (yv & 15) / 16.0f, ou = 0.5f, ov = 0.5f;
            for (int j = 0; j < 4; j++) {
                ou += wt[j] * (col[j][yi][1] + yf * (col[j][yi + 1][1] - col[j][yi][1]));
                ov += wt[j] * (col[j][yi][2] + yf * (col[j][yi + 1][2] - col[j][yi][2]));
            }
            du[cx] = (uint8_t)ou;
            dv[cx] = (uint8_t)ov;
        }
    }
}

static void work(ToneMapper *t) /* called with the lock held */
{
    while (t->next_row < t->rows) {
        int a = t->next_row, b = a + 16 < t->rows ? a + 16 : t->rows;
        t->next_row = b;
        pthread_mutex_unlock(&t->lock);
        map_rows(t, a, b);
        pthread_mutex_lock(&t->lock);
        t->pending -= b - a;
        if (t->pending == 0) pthread_cond_signal(&t->done);
    }
}

static void *worker(void *arg)
{
    ToneMapper *t = arg;
    unsigned seen = 0;
    pthread_mutex_lock(&t->lock);
    for (;;) {
        while (!t->quit && t->gen == seen) pthread_cond_wait(&t->start, &t->lock);
        if (t->quit) break;
        seen = t->gen;
        work(t);
    }
    pthread_mutex_unlock(&t->lock);
    return NULL;
}

ToneMapper *tonemapper_new(int threads, bool hlg)
{
    ToneMapper *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    build_lut(t, hlg);
    pthread_mutex_init(&t->lock, NULL);
    pthread_cond_init(&t->start, NULL);
    pthread_cond_init(&t->done, NULL);
    /* The caller works too, so one thread fewer is needed. */
    for (int i = 0; i < threads - 1 && i < 32; i++) {
        if (pthread_create(&t->tid[t->threads], NULL, worker, t) != 0) break;
        t->threads++;
    }
    return t;
}

void tonemapper_run(ToneMapper *t, const AVFrame *src, AVFrame *dst)
{
    pthread_mutex_lock(&t->lock);
    t->src = src;
    t->dst = dst;
    t->next_row = 0;
    t->rows = t->pending = (src->height + 1) / 2;
    t->gen++;
    pthread_cond_broadcast(&t->start);
    work(t);
    while (t->pending) pthread_cond_wait(&t->done, &t->lock);
    pthread_mutex_unlock(&t->lock);
    dst->color_range = AVCOL_RANGE_MPEG;
    dst->colorspace = AVCOL_SPC_BT709;
    dst->color_primaries = AVCOL_PRI_BT709;
    dst->color_trc = AVCOL_TRC_BT709;
}

void tonemapper_free(ToneMapper *t)
{
    if (!t) return;
    pthread_mutex_lock(&t->lock);
    t->quit = true;
    pthread_cond_broadcast(&t->start);
    pthread_mutex_unlock(&t->lock);
    for (int i = 0; i < t->threads; i++) pthread_join(t->tid[i], NULL);
    pthread_mutex_destroy(&t->lock);
    pthread_cond_destroy(&t->start);
    pthread_cond_destroy(&t->done);
    free(t);
}
