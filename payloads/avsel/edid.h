/* Minimal EDID 1.x / CTA-861 parser. No malloc, no stdio, no deps. */
#ifndef AVSEL_EDID_H
#define AVSEL_EDID_H

#include <stddef.h>
#include <stdint.h>

struct edid_mode {
    uint32_t pclk_khz;
    uint32_t hactive, vactive, htotal, vtotal;
    uint32_t hfp, hsw, hbp, vfp, vsw, vbp;
    float refresh;
    uint8_t from_dtd;
    uint8_t vic;
    uint8_t hsync_pos; /* 1 positive, 0 negative */
    uint8_t vsync_pos;
};

struct edid_info {
    int valid;
    char name[14];
    uint32_t max_tmds_mhz;
    uint32_t range_min_v, range_max_v, range_min_h, range_max_h;
    int hf_vsdb;
    uint32_t hf_max_rate;
    struct edid_mode modes[32];
    int n_modes;
    uint8_t vics[64];
    int n_vics;
};

/* blob is [u8 block_count][base 128][ext 128]... as returned by the console. */
int edid_parse(const uint8_t *blob, size_t len, struct edid_info *out);

/* CVT-RB v1 pixel clock in kHz for refresh_num/refresh_den Hz. */
uint32_t edid_cvt_rb_pclk_khz(uint32_t hactive, uint32_t vactive,
                              uint32_t refresh_num, uint32_t refresh_den);

#endif
