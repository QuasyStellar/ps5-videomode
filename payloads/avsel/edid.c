#include "edid.h"

#include <string.h>

static const uint8_t k_magic[8] = {0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};

struct vic_entry {
    uint8_t code;
    uint16_t h, v;
    float refresh;
};

static const struct vic_entry k_vics[] = {
    {1, 640, 480, 59.94f},    {2, 720, 480, 59.94f},    {3, 720, 480, 59.94f},
    {4, 1280, 720, 59.94f},   {5, 1920, 1080, 59.94f},  {6, 720, 480, 59.94f},
    {7, 720, 480, 59.94f},    {16, 1920, 1080, 59.94f}, {17, 720, 576, 50.0f},
    {18, 720, 576, 50.0f},    {19, 1280, 720, 50.0f},   {20, 1920, 1080, 50.0f},
    {21, 720, 576, 50.0f},    {22, 720, 576, 50.0f},    {31, 1920, 1080, 50.0f},
    {32, 1920, 1080, 24.0f},  {33, 1920, 1080, 25.0f},  {34, 1920, 1080, 30.0f},
    {63, 1920, 1080, 120.0f}, {64, 1920, 1080, 100.0f}, {93, 3840, 2160, 24.0f},
    {94, 3840, 2160, 25.0f},  {95, 3840, 2160, 30.0f},  {96, 3840, 2160, 50.0f},
    {97, 3840, 2160, 60.0f},  {98, 4096, 2160, 24.0f},  {99, 4096, 2160, 25.0f},
    {100, 4096, 2160, 30.0f}, {101, 4096, 2160, 50.0f}, {102, 4096, 2160, 60.0f},
    {103, 3840, 2160, 100.0f}, {104, 3840, 2160, 120.0f},
};

static const struct vic_entry *vic_lookup(uint8_t code)
{
    for (size_t i = 0; i < sizeof(k_vics) / sizeof(k_vics[0]); i++)
        if (k_vics[i].code == code)
            return &k_vics[i];
    return NULL;
}

static void mode_add(struct edid_info *out, const struct edid_mode *m)
{
    if (out->n_modes < (int)(sizeof(out->modes) / sizeof(out->modes[0])))
        out->modes[out->n_modes++] = *m;
}

static void vic_add(struct edid_info *out, uint8_t code)
{
    const struct vic_entry *v;
    struct edid_mode m;

    if (out->n_vics < (int)sizeof(out->vics))
        out->vics[out->n_vics++] = code;
    v = vic_lookup(code);
    if (!v)
        return;
    memset(&m, 0, sizeof(m));
    m.hactive = v->h;
    m.vactive = v->v;
    m.refresh = v->refresh;
    m.vic = code;
    mode_add(out, &m);
}

/* 18-byte detailed timing descriptor; returns 0 when pclk == 0. */
static int dtd_decode(const uint8_t *d, struct edid_mode *m)
{
    uint32_t ha, hb, va, vb, hfp, hsw, vfp, vsw;
    uint32_t pclk = (uint32_t)(d[0] | (d[1] << 8)) * 10;

    if (!pclk)
        return 0;
    memset(m, 0, sizeof(*m));
    ha = (uint32_t)d[2] | ((uint32_t)(d[4] >> 4) << 8);
    hb = (uint32_t)d[3] | ((uint32_t)(d[4] & 0x0f) << 8);
    va = (uint32_t)d[5] | ((uint32_t)(d[7] >> 4) << 8);
    vb = (uint32_t)d[6] | ((uint32_t)(d[7] & 0x0f) << 8);
    hfp = (uint32_t)d[8] | ((uint32_t)((d[11] >> 6) & 3) << 8);
    hsw = (uint32_t)d[9] | ((uint32_t)((d[11] >> 4) & 3) << 8);
    vfp = (uint32_t)(d[10] >> 4) | ((uint32_t)((d[11] >> 2) & 3) << 4);
    vsw = (uint32_t)(d[10] & 0x0f) | ((uint32_t)(d[11] & 3) << 4);

    m->pclk_khz = pclk;
    m->hactive = ha;
    m->vactive = va;
    m->htotal = ha + hb;
    m->vtotal = va + vb;
    m->hfp = hfp;
    m->hsw = hsw;
    m->hbp = m->htotal - ha - hfp - hsw;
    m->vfp = vfp;
    m->vsw = vsw;
    m->vbp = m->vtotal - va - vfp - vsw;
    m->hsync_pos = (d[17] & 0x04) ? 1 : 0;
    m->vsync_pos = (d[17] & 0x02) ? 1 : 0;
    if (m->htotal && m->vtotal)
        m->refresh = (float)((double)pclk * 1000.0 / ((double)m->htotal * m->vtotal));
    m->from_dtd = 1;
    return 1;
}

static void name_text(const uint8_t *d, char *dst, size_t dstsz)
{
    size_t n = 0, start = 0, end;

    while (n < 13 && n + 1 < dstsz && d[5 + n] != 0x0a && d[5 + n] != 0)
        n++;
    end = n;
    while (end && (d[5 + end - 1] == ' ' || d[5 + end - 1] == '\t'))
        end--;
    while (start < end && (d[5 + start] == ' ' || d[5 + start] == '\t'))
        start++;
    memcpy(dst, d + 5 + start, end - start);
    dst[end - start] = 0;
}

static void cta_parse(const uint8_t *x, struct edid_info *out)
{
    unsigned int dtd_off = x[2], i = 4;
    int j;

    while (i < dtd_off && i < 127) {
        unsigned int hdr = x[i], tag, ln;
        const uint8_t *data;

        if (hdr == 0)
            break;
        tag = (hdr >> 5) & 7;
        ln = hdr & 0x1f;
        if (i + 1 + ln > 128)
            ln = 128 - i - 1;
        data = x + i + 1;

        if (tag == 2) {
            unsigned int k = 0;
            while (k < ln) {
                unsigned int code = data[k] & 0x7f;
                if (code == 0 && k + 1 < ln)
                    code = data[++k] & 0x7f; /* CTA extended VIC */
                if (code)
                    vic_add(out, (uint8_t)code);
                k++;
            }
        } else if (tag == 3 && ln >= 3) {
            uint32_t oui = (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
                           ((uint32_t)data[2] << 16);
            if (oui == 0x000c03) {
                /* HDMI VSDB: byte6 = Max_TMDS_Character_Rate*5; absent/zero -> 165 MHz default */
                if (ln >= 7 && data[6])
                    out->max_tmds_mhz = (uint32_t)data[6] * 5;
                else if (!out->max_tmds_mhz)
                    out->max_tmds_mhz = 165;
            } else if (oui == 0xc45dd8 && ln >= 8) {
                /* HDMI Forum VSDB: data[4] = Max_TMDS_Character_Rate*5,
                   data[7][3:0] = Max_FRL_Rate (data starts at the OUI). */
                out->hf_vsdb = 1;
                if (data[4])
                    out->max_tmds_mhz = (uint32_t)data[4] * 5;
                out->hf_max_rate = (uint32_t)(data[7] & 0x0f);
            }
        } else if (tag == 7 && ln >= 1 && data[0] == 0x0e) {
            /* YCbCr 4:2:0 VIC list */
            unsigned int k = 1;
            while (k < ln) {
                unsigned int code = data[k] & 0x7f;
                if (code)
                    vic_add(out, (uint8_t)code);
                k++;
            }
        }
        i += 1 + ln;
    }

    for (j = (int)dtd_off; j + 18 <= 127; j += 18) {
        struct edid_mode m;
        if (dtd_decode(x + j, &m))
            mode_add(out, &m);
    }
}

int edid_parse(const uint8_t *blob, size_t len, struct edid_info *out)
{
    const uint8_t *b;
    size_t off;
    int k, exts;

    if (!blob || !out)
        return -1;
    memset(out, 0, sizeof(*out));

    if (len >= 128 && !memcmp(blob, k_magic, sizeof(k_magic))) {
        off = 0;
    } else if (len >= 129 && !memcmp(blob + 1, k_magic, sizeof(k_magic))) {
        off = 1;
    } else {
        return -1;
    }
    if (len - off < 128)
        return -1;

    b = blob + off;
    out->valid = 1; /* header matched; checksum is not enforced */

    for (k = 0; k < 8; k++) {
        uint8_t b0 = b[38 + 2 * k], b1 = b[39 + 2 * k];
        uint32_t h, v;
        struct edid_mode m;

        if (b0 == 0x00 || b0 == 0x01)
            continue;
        h = ((uint32_t)b0 + 31) * 8;
        /* EDID 1.3 standard timing: 00 = 16:10, 01 = 4:3, 10 = 5:4, 11 = 16:9. */
        switch (b1 >> 6) {
        case 0: v = h * 10 / 16; break;
        case 1: v = h * 3 / 4; break;
        case 2: v = h * 4 / 5; break;
        default: v = h * 9 / 16; break;
        }
        memset(&m, 0, sizeof(m));
        m.hactive = h;
        m.vactive = v;
        m.refresh = (float)((b1 & 0x3f) + 60);
        mode_add(out, &m);
    }

    for (k = 0; k < 4; k++) {
        const uint8_t *d = b + 54 + 18 * k;
        struct edid_mode m;

        if (dtd_decode(d, &m)) {
            mode_add(out, &m);
        } else if (d[3] == 0xfd) {
            out->range_min_v = d[5];
            out->range_max_v = d[6];
            out->range_min_h = d[7];
            out->range_max_h = d[8];
        } else if (d[3] == 0xfc && !out->name[0]) {
            name_text(d, out->name, sizeof(out->name));
        }
    }

    exts = b[126];
    for (k = 0; k < exts; k++) {
        size_t eoff = (size_t)128 * (size_t)(k + 1);
        const uint8_t *x;

        if (off + eoff + 128 > len)
            break;
        x = b + eoff;
        if (x[0] == 0x02)
            cta_parse(x, out);
    }
    return 0;
}

uint32_t edid_cvt_rb_pclk_khz(uint32_t hactive, uint32_t vactive,
                              uint32_t refresh_num, uint32_t refresh_den)
{
    uint64_t htotal, vtotal, blank, next, pclk_khz;

    if (!refresh_den || !refresh_num)
        return 0;
    htotal = (uint64_t)hactive + 160; /* CVT-RB hblank */
    vtotal = vactive;
    /* vertical blank = 460 us, rounded up to whole lines (CVT-RB v1) */
    for (;;) {
        blank = (460ULL * vtotal * refresh_num + 1000000ULL * refresh_den - 1) /
                (1000000ULL * refresh_den);
        next = (uint64_t)vactive + blank;
        if (next == vtotal)
            break;
        vtotal = next;
    }
    pclk_khz = htotal * vtotal * refresh_num / (refresh_den * 1000ULL);
    return (uint32_t)((pclk_khz / 250ULL) * 250ULL); /* CVT-RB 0.25 MHz step */
}
