/* Writes HDR test screenshots: make_jxr half|pq WIDTH HEIGHT out.jxr
 * Left to right is black to 1000 nits grey, with a red band at the bottom. */
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <JXRGlue.h>

static uint16_t to_half(float f)
{
    uint32_t b;
    memcpy(&b, &f, 4);
    int e = (int)((b >> 23) & 255) - 112;
    return e <= 0 ? 0 : (uint16_t)((e << 10) | ((b >> 13) & 1023));
}

static uint32_t to_pq(float nits)
{
    float p = powf(nits / 10000, 0.1593017578125f);
    return (uint32_t)(powf((0.8359375f + 18.8515625f * p) / (1 + 18.6875f * p), 78.84375f) * 1023 + 0.5f);
}

int main(int argc, char **argv)
{
    if (argc != 5) return 2;
    int half = !strcmp(argv[1], "half"), w = atoi(argv[2]), h = atoi(argv[3]), bpp = half ? 8 : 4;
    uint8_t *px = calloc((size_t)w * h, bpp);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            float n = 1000.0f * x / (w - 1), c[3] = {n, n, n};
            if (y > h * 3 / 4) c[1] = c[2] = 0;
            uint8_t *p = px + ((size_t)y * w + x) * bpp;
            if (half) {
                uint16_t v[4] = {to_half(c[0] / 80), to_half(c[1] / 80), to_half(c[2] / 80), 0x3c00};
                memcpy(p, v, 8);
            } else {
                uint32_t v = to_pq(c[0]) << 20 | to_pq(c[1]) << 10 | to_pq(c[2]);
                memcpy(p, &v, 4);
            }
        }
    PKFactory *f = NULL;
    PKCodecFactory *cf = NULL;
    struct WMPStream *s = NULL;
    PKImageEncode *e = NULL;
    PKPixelFormatGUID fmt = half ? GUID_PKPixelFormat64bppRGBAHalf : GUID_PKPixelFormat32bppRGB101010;
    PKPixelInfo pi = {.pGUIDPixFmt = &fmt};
    CWMIStrCodecParam p = {0};
    if (PKCreateFactory(&f, PK_SDK_VERSION) || PKCreateCodecFactory(&cf, WMP_SDK_VERSION) ||
        f->CreateStreamFromFilename(&s, argv[4], "wb") ||
        cf->CreateCodec(&IID_PKImageWmpEncode, (void **)&e) || PixelFormatLookup(&pi, LOOKUP_FORWARD))
        return 1;
    p.cfColorFormat = YUV_444;
    p.bdBitDepth = BD_LONG;
    p.bfBitstreamFormat = FREQUENCY;
    p.olOverlap = OL_ONE;
    p.sbSubband = SB_ALL;
    p.uiDefaultQPIndex = 1;
    if (e->Initialize(e, s, &p, sizeof p)) return 1;
    e->WMP.wmiSCP.uiDefaultQPIndex = 1;
    if (e->SetPixelFormat(e, fmt) || e->SetSize(e, w, h) || e->SetResolution(e, 96, 96) ||
        e->WritePixels(e, h, px, w * bpp))
        return 1;
    e->Release(&e);
    return 0;
}
