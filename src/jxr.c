/* HDR screenshots are JPEG XR, which no browser shows. jxrlib decodes them and
 * tonemap.c brings them down to SDR. */
#include "app.h"

#include <libavutil/frame.h>
#include <stdlib.h>
#include <string.h>

#include <JXRGlue.h>

typedef enum { HALF, FLOAT, FIX16, FIX32, PQ10, U8_RGB, U8_BGR, U16_RGB } Layout;

typedef struct {
    const GUID *guid;
    Layout layout;
    int bytes; /* per pixel */
} Format;

static const Format formats[] = {
    {&GUID_PKPixelFormat64bppRGBAHalf, HALF, 8},
    {&GUID_PKPixelFormat64bppRGBHalf, HALF, 8},
    {&GUID_PKPixelFormat48bppRGBHalf, HALF, 6},
    {&GUID_PKPixelFormat128bppRGBAFloat, FLOAT, 16},
    {&GUID_PKPixelFormat128bppRGBFloat, FLOAT, 16},
    {&GUID_PKPixelFormat96bppRGBFloat, FLOAT, 12},
    {&GUID_PKPixelFormat64bppRGBAFixedPoint, FIX16, 8},
    {&GUID_PKPixelFormat64bppRGBFixedPoint, FIX16, 8},
    {&GUID_PKPixelFormat48bppRGBFixedPoint, FIX16, 6},
    {&GUID_PKPixelFormat128bppRGBAFixedPoint, FIX32, 16},
    {&GUID_PKPixelFormat128bppRGBFixedPoint, FIX32, 16},
    {&GUID_PKPixelFormat96bppRGBFixedPoint, FIX32, 12},
    {&GUID_PKPixelFormat32bppRGB101010, PQ10, 4},
    {&GUID_PKPixelFormat24bppRGB, U8_RGB, 3},
    {&GUID_PKPixelFormat32bppRGBA, U8_RGB, 4},
    {&GUID_PKPixelFormat24bppBGR, U8_BGR, 3},
    {&GUID_PKPixelFormat32bppBGR, U8_BGR, 4},
    {&GUID_PKPixelFormat32bppBGRA, U8_BGR, 4},
    {&GUID_PKPixelFormat48bppRGB, U16_RGB, 6},
    {&GUID_PKPixelFormat64bppRGBA, U16_RGB, 8},
};

static float half_to_float(uint16_t h)
{
    uint32_t e = (h >> 10) & 31, m = h & 1023;
    float v = e == 0 ? (float)m / 16777216.0f : e == 31 ? 65504.0f : 0;
    if (e > 0 && e < 31) {
        uint32_t bits = ((e + 112) << 23) | (m << 13);
        memcpy(&v, &bits, 4);
    }
    return h >> 15 ? -v : v;
}

static void convert_row(const uint8_t *s, uint8_t *d, int w, const Format *f, const float *pq)
{
    for (int x = 0; x < w; x++, s += f->bytes, d += 3) {
        float c[3];
        uint16_t u16[3];
        int16_t i16[3];
        int32_t i32[3];
        uint32_t v;
        switch (f->layout) {
        case U8_RGB: memcpy(d, s, 3); continue;
        case U8_BGR: d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; continue;
        case U16_RGB:
            memcpy(u16, s, 6);
            for (int i = 0; i < 3; i++) d[i] = (uint8_t)(u16[i] >> 8);
            continue;
        case PQ10:
            memcpy(&v, s, 4);
            c[0] = pq[(v >> 20) & 1023];
            c[1] = pq[(v >> 10) & 1023];
            c[2] = pq[v & 1023];
            bt2020_to_bt709(c);
            break;
        /* The rest is scRGB: linear BT.709 where 1.0 is 80 nits. */
        case HALF:
            memcpy(u16, s, 6);
            for (int i = 0; i < 3; i++) c[i] = half_to_float(u16[i]) * 80;
            break;
        case FLOAT:
            memcpy(c, s, 12);
            for (int i = 0; i < 3; i++) c[i] *= 80;
            break;
        case FIX16:
            memcpy(i16, s, 6);
            for (int i = 0; i < 3; i++) c[i] = i16[i] / 8192.0f * 80;
            break;
        case FIX32:
            memcpy(i32, s, 12);
            for (int i = 0; i < 3; i++) c[i] = i32[i] / 16777216.0f * 80;
            break;
        }
        tonemap_nits(c);
        for (int i = 0; i < 3; i++) d[i] = (uint8_t)(c[i] * 255 + 0.5f);
    }
}

AVFrame *jxr_decode(const char *path)
{
    PKCodecFactory *factory = NULL;
    PKImageDecode *dec = NULL;
    uint8_t *pixels = NULL;
    AVFrame *out = NULL;
    const Format *f = NULL;

    if (PKCreateCodecFactory(&factory, WMP_SDK_VERSION) != WMP_errSuccess) return NULL;
    if (factory->CreateDecoderFromFile(path, &dec) != WMP_errSuccess) goto done;
    for (size_t i = 0; i < sizeof formats / sizeof *formats; i++)
        if (IsEqualGUID(formats[i].guid, &dec->guidPixFormat)) f = &formats[i];
    PKPixelInfo info = {.pGUIDPixFmt = &dec->guidPixFormat};
    if (!f || PixelFormatLookup(&info, LOOKUP_FORWARD) != WMP_errSuccess) goto done;

    I32 w = 0, h = 0;
    dec->GetSize(dec, &w, &h);
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192) goto done;
    CWMImageInfo *ii = &dec->WMP.wmiI;
    dec->WMP.wmiSCP.uAlphaMode = 0;
    ii->cfColorFormat = info.cfColorFormat;
    ii->bdBitDepth = info.bdBitDepth;
    ii->cBitsPerUnit = info.cbitUnit;
    ii->cThumbnailWidth = ii->cROIWidth = ii->cWidth;
    ii->cThumbnailHeight = ii->cROIHeight = ii->cHeight;
    ii->cROILeftX = ii->cROITopY = 0;
    ii->bSkipFlexbits = FALSE;
    ii->oOrientation = O_NONE;
    ii->cPostProcStrength = 0;

    PKRect rect = {0, 0, w, h};
    pixels = malloc((size_t)w * (size_t)h * (size_t)f->bytes);
    if (!pixels || dec->Copy(dec, &rect, pixels, (U32)(w * f->bytes)) != WMP_errSuccess) goto done;

    out = av_frame_alloc();
    if (!out) goto done;
    out->format = AV_PIX_FMT_RGB24;
    out->width = w;
    out->height = h;
    if (av_frame_get_buffer(out, 0) < 0) {
        av_frame_free(&out);
        goto done;
    }
    float pq[1024];
    if (f->layout == PQ10)
        for (int i = 0; i < 1024; i++) pq[i] = pq_to_nits(i / 1023.0f);
    for (int y = 0; y < h; y++)
        convert_row(pixels + (size_t)y * w * f->bytes, out->data[0] + (ptrdiff_t)y * out->linesize[0],
                    w, f, pq);
done:
    free(pixels);
    if (dec) dec->Release(&dec);
    if (factory) factory->Release(&factory);
    return out;
}
