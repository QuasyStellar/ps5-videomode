/* avseld: daemon on TCP 9094, reuses the avsel engine. Log: /data/avseld.log */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <ifaddrs.h>
#include <ps5/kernel.h>
#include <ps5/klog.h>

/* ps5-payload-sdk kernel_copyin/kernel_copyout share a global pipe/rw_pair in
 * libkernel: concurrent calls from several threads corrupt each other's data
 * (garbage cfg reads, wrong write targets -> panics). Serialize them. */
static pthread_mutex_t g_kio_mx = PTHREAD_MUTEX_INITIALIZER;
static int32_t km_copyin(const void *u, intptr_t k, size_t n) {
    pthread_mutex_lock(&g_kio_mx);
    int32_t r = kernel_copyin(u, k, n);
    pthread_mutex_unlock(&g_kio_mx);
    return r;
}
static int32_t km_copyout(intptr_t k, void *u, size_t n) {
    pthread_mutex_lock(&g_kio_mx);
    int32_t r = kernel_copyout(k, u, n);
    pthread_mutex_unlock(&g_kio_mx);
    return r;
}
static uint32_t km_fwver(void) {
    pthread_mutex_lock(&g_kio_mx);
    uint32_t r = kernel_get_fw_version();
    pthread_mutex_unlock(&g_kio_mx);
    return r;
}
static uint64_t km_get_proc(int pid) {
    pthread_mutex_lock(&g_kio_mx);
    uint64_t r = (uint64_t)kernel_get_proc(pid);
    pthread_mutex_unlock(&g_kio_mx);
    return r;
}
static int km_dlh(pid_t pid, const char *name, uint32_t *h) {
    pthread_mutex_lock(&g_kio_mx);
    int r = kernel_dynlib_handle(pid, name, h);
    pthread_mutex_unlock(&g_kio_mx);
    return r;
}
static intptr_t km_dlmap(pid_t pid, uint32_t h) {
    pthread_mutex_lock(&g_kio_mx);
    intptr_t r = kernel_dynlib_mapbase_addr(pid, h);
    pthread_mutex_unlock(&g_kio_mx);
    return r;
}
#define kernel_copyin km_copyin
#define kernel_copyout km_copyout
#define kernel_get_fw_version km_fwver
#define kernel_get_proc km_get_proc
#define kernel_dynlib_handle km_dlh
#define kernel_dynlib_mapbase_addr km_dlmap

/* Firmware profile table; the rest of patches.c is included below. */
#define AVSEL_PROFILE_ONLY
#include "patches.c"
#undef AVSEL_PROFILE_ONLY

#include "avsel.c"

typedef struct { char _pad[45]; char message[3075]; } notify_req_t;
int sceKernelSendNotificationRequest(int, notify_req_t *, size_t, int);

static void notify_ps5(const char *msg) {
    notify_req_t req;
    memset(&req, 0, sizeof req);
    snprintf(req.message, sizeof req.message, "%s", msg);
    (void)sceKernelSendNotificationRequest(0, &req, sizeof req, 0);
}

#define DPORT        9094
#define DLOG_PATH    "/data/avseld.log"
#define AUTOLOAD_PATH "/data/av_autoload"

enum {
    E_OK = 0, E_ARG, E_EDID, E_TMDS, E_NOT_ADVERTISED, E_UNSUPPORTED,
    E_KERNEL, E_APPLY, E_PERSIST, E_BUSY
};

static const char *ecode(int c) {
    switch (c) {
    case E_OK: return "OK";
    case E_ARG: return "E_ARG";
    case E_EDID: return "E_EDID";
    case E_TMDS: return "E_TMDS";
    case E_NOT_ADVERTISED: return "E_NOT_ADVERTISED";
    case E_UNSUPPORTED: return "E_UNSUPPORTED";
    case E_KERNEL: return "E_KERNEL";
    case E_APPLY: return "E_APPLY";
    case E_PERSIST: return "E_PERSIST";
    case E_BUSY: return "E_BUSY";
    default: return "E_KERNEL";
    }
}

static struct edid_info g_ei;
static pthread_mutex_t g_eimx = PTHREAD_MUTEX_INITIALIZER;

static void dlog(const char *fmt, ...);

/* The monitor may be off (or HDMI still coming up) when the payload starts:
 * read_edid() failing at boot is not fatal, every list/apply retries once. */
static void edid_retry(void) {
    struct edid_info e;

    if (g_ei.valid) return;
    if (read_edid(&e) != 0) return;
    pthread_mutex_lock(&g_eimx);
    g_ei = e;
    pthread_mutex_unlock(&g_eimx);
    dlog("edid: retry ok (%s tmds=%u)", e.name, e.max_tmds_mhz);
}
static volatile int g_busy;
static volatile sig_atomic_t g_stop;
static int g_wake[2] = { -1, -1 };
static int g_srv = -1;
static volatile int g_clients;
#define MAX_CLIENTS 8
static pthread_t g_listener;

static void server_request_stop(void);


static void dlog(const char *fmt, ...) {
    char b[512];
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n >= (int)sizeof b) n = (int)sizeof b - 1;
    if (n >= (int)sizeof b - 1) n = (int)sizeof b - 1;
    b[n++] = '\n';
    b[n] = '\0';
    klog_puts(b);
    pthread_mutex_lock(&g_logmx);
    if (g_log >= 0) { (void)write(g_log, b, (size_t)n); fsync(g_log); }
    pthread_mutex_unlock(&g_logmx);
}


static int send_all(int fd, const char *p, size_t n) {
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w <= 0) return -1;
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static void sendf(int fd, const char *fmt, ...) {
    char b[1024];
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n >= (int)sizeof b) n = (int)sizeof b - 1;
    (void)send_all(fd, b, (size_t)n);
}

static int read_line(int fd, char *buf, int cap) {
    int n = 0, over = 0;
    for (;;) {
        char c;
        ssize_t r = read(fd, &c, 1);
        if (r <= 0) return -1;
        if (c == '\n') break;
        if (c == '\r') continue;
        if (n < cap - 1) buf[n++] = c;
        else over = 1;
    }
    while (n > 0 && (buf[n - 1] == ' ' || buf[n - 1] == '\t')) n--;
    buf[n] = '\0';
    return over ? -2 : n;
}

static int parse_hex_u32(const char **pp, uint32_t *out) {
    const char *p = *pp;
    uint32_t v = 0;
    int n = 0;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
    for (;;) {
        int d;
        char c = *p;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else break;
        v = (v << 4) | (uint32_t)d;
        p++;
        n++;
    }
    if (!n) return -1;
    *pp = p;
    *out = v;
    return 0;
}

/* Parses "WxH@F[ force][ rb][ cvt][ mode=0xNN]"; *why: 1=malformed, 2=no such row. */
static const target_t *lookup_spec(const char *s, int *out_force, target_t *out, int *why) {
    const char *p = s;
    const struct fw_patch_profile *prof;
    target_t rows[N_TARGETS];
    uint32_t w = 0, h = 0, want_slot = 0;
    float f = 0.0f;
    int force = 0, rb = 0, cvt = 0, has_slot = 0;

    *why = 2;
    while (*p == ' ' || *p == '\t') p++;
    if (parse_u32(&p, &w) != 0 || (*p != 'x' && *p != 'X')) { *why = 1; return 0; }
    p++;
    if (parse_u32(&p, &h) != 0 || *p != '@') { *why = 1; return 0; }
    p++;
    if (parse_float(&p, &f) != 0) { *why = 1; return 0; }
    if (!(f >= 15.0f) || f > 240.0f) { *why = 1; return 0; }
    for (;;) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        if (starts_with(p, "force")) { force = 1; p += 5; }
        else if (starts_with(p, "rb")) { rb = 1; p += 2; }
        else if (starts_with(p, "cvt")) { cvt = 1; p += 3; }
        else if (starts_with(p, "mode=")) {
            p += 5;
            if (parse_hex_u32(&p, &want_slot) != 0) { *why = 1; return 0; }
            has_slot = 1;
        }
        else { *why = 1; return 0; }
    }
    prof = patch_profile();
    if (!prof) return 0;
    for (int k = 0; k < N_TARGETS; k++)
        if (target_get(prof, k, &rows[k]) != 0) return 0;
    for (int k = 0; k < N_TARGETS; k++) {
        const target_t *t = &rows[k];
        float d = f - t->f;
        if (d < 0.0f) d = -d;
        if (t->w == w && t->h == h && d < 0.02f &&
            (!has_slot || t->slot == want_slot)) {
            *out = *t;
            out->cvt_rb = rb; out->cvt_time = cvt;
            out->slot_fixed = has_slot;
            *out_force = force || t->force_implied;
            return out;
        }
    }
    /* No exact table row: build from a same-resolution base so any Hz works. */
    if (f > 0.0f && f <= 500.0f) {
        const target_t *synth = 0;
        const target_t *plain = 0;
        for (int k = 0; k < N_TARGETS; k++) {
            const target_t *t = &rows[k];
            if (t->w != w || t->h != h || t->blob || !t->src_id) continue;
            if (has_slot && t->slot != want_slot) continue;
            if (t->synth) {
                if (!synth || (t->src_id == t->slot && synth->src_id != synth->slot))
                    synth = t;
            } else if (!plain || t->f > plain->f) {
                plain = t;
            }
        }
        {
            const target_t *base = synth ? synth : plain;
            if (base) {
                *out = *base;
                out->f = f;
                out->cvt_rb = rb; out->cvt_time = cvt;
                out->force_implied = 0;
                out->slot_fixed = has_slot;
                *out_force = force;
                return out;
            }
        }
    }
    if (w >= 400u && w <= 7680u && h >= 300u && h <= 4320u) {
        const target_t *base = 0;
        uint32_t best = 0;
        for (int k = 0; k < N_TARGETS; k++) {
            const target_t *t = &rows[k];
            uint32_t d;
            if (t->blob || !t->src_id) continue;
            if (has_slot && t->slot != want_slot) continue;
            d = t->h > h ? t->h - h : h - t->h;
            if (!base || d < best) { base = t; best = d; }
        }
        if (base) {
            *out = *base;
            out->w = w; out->h = h; out->f = f;
            out->cvt_rb = rb; out->cvt_time = cvt;
            out->force_implied = 0;
            out->custom = 1;
            out->slot_fixed = has_slot;
            *out_force = force;
            return out;
        }
    }
    return 0;
}


/* TMDS budget in kHz; 2160p with HDMI 2.1 FRL (Max_FRL_Rate>=4) may use FRL pixel clock up to 4K120. */
static uint32_t pclk_budget_khz(const struct edid_info *ei, const target_t *t) {
    uint32_t b = ei->max_tmds_mhz * 1000u;
    if ((t->h >= 2160u || t->custom) && ei->hf_vsdb && ei->hf_max_rate >= 4u && b < 1200000u) b = 1200000u;
    return b;
}

static int edid_has_mode(const struct edid_info *ei, uint32_t w, uint32_t h, float f) {
    if (!ei->valid) return 0;
    for (int i = 0; i < ei->n_modes; i++) {
        const struct edid_mode *m = &ei->modes[i];
        float d = m->refresh - f;
        if (d < 0.0f) d = -d;
        if (m->hactive == w && m->vactive == h && d <= 0.1f) return 1;
    }
    return 0;
}

static int daemon_conf_save(const target_t *t, int force) {
    lb_t l;
    uint32_t fi = (uint32_t)(t->f * 100.0f + 0.5f);
    uint32_t ip = fi / 100, fr = fi % 100;
    char tmp[80];
    int fd;

    lb_init(&l);
    lb_dec(&l, t->w); lb_ch(&l, 'x'); lb_dec(&l, t->h); lb_ch(&l, '@');
    lb_dec(&l, ip);
    if (fr) {
        lb_ch(&l, '.');
        if (fr < 10) lb_ch(&l, '0');
        lb_dec(&l, fr);
    }
    if (force) { lb_ch(&l, ' '); lb_s(&l, "force"); }
    if (t->cvt_rb) { lb_ch(&l, ' '); lb_s(&l, "rb"); }
    if (t->cvt_time) { lb_ch(&l, ' '); lb_s(&l, "cvt"); }
    if (t->slot_fixed) {
        static const char hx[] = "0123456789abcdef";
        lb_s(&l, " mode=0x");
        lb_ch(&l, hx[(t->slot >> 4) & 0xf]);
        lb_ch(&l, hx[t->slot & 0xf]);
    }
    lb_ch(&l, '\n');
    memcpy(tmp, l.b, l.n);

    fd = open(CONF_TMP, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return -1;
    if (write(fd, tmp, l.n) != (ssize_t)l.n) { close(fd); return -1; }
    fsync(fd);
    close(fd);
    if (rename(CONF_TMP, CONF_PATH) != 0) return -1;
    dlog("conf_save: %s", tmp);
    return 0;
}

#include "patches.c"

static int daemon_apply(const target_t *t, int forced, int save_conf) {
    const struct fw_patch_profile *prof;
    struct edid_info ei;
    uint8_t src[ENTRY_MAX], ent[ENTRY_MAX];
    uint8_t bak_k[ENTRY_MAX], bak_a[ENTRY_MAX], got[ENTRY_MAX];
    uint64_t kslot_va, aslot_va, side_va = 0;
    uint32_t htot, vtot, tmds_check, src_p0, src_p54, src_p58, used_src = 0;
    uint32_t side_old = 0;
    int side_saved = 0;
    uint32_t cur_mode = 0, cur_pclk = 0;
    uint32_t last_mode = 0, last_pclk = 0;
    float cur_refresh = 0.0f, last_refresh = 0.0f;
    int enum_prev, enum_other, rc, set_rc, pass = 0;
    int other_changed = 0, retried = 0;
    int hact, vact, elen;

    prof = patch_profile();
    if (!prof) {
        dlog("apply: no firmware profile for fw=0x%08x, skip kernel/AvControl patches",
             kernel_get_fw_version());
        return E_UNSUPPORTED;
    }
    if (prof->entry_len == 0 || prof->entry_len > ENTRY_MAX) return E_UNSUPPORTED;
    elen = (int)prof->entry_len;

    edid_retry();
    pthread_mutex_lock(&g_eimx);
    ei = g_ei;
    pthread_mutex_unlock(&g_eimx);
    if (!ei.valid || (!ei.max_tmds_mhz && !ei.hf_vsdb)) return E_EDID;

    if (    cfg_get(&cur_mode, &cur_pclk, &cur_refresh) != 0) return E_KERNEL;
    enum_prev = mode_to_enum(cur_mode);
    if (enum_prev < 0) {
        /* Unknown mode id (e.g. 2160p): the registry keeps the live enum. */
        int v = -1;
        if (sceRegMgrGetInt(prof->reg_videoout, &v) == 0 && v >= 0 && v != 19) enum_prev = v;
    }
    if (enum_prev < 0) return E_APPLY;

    if (target_source(t, src, &used_src) != 0) return E_KERNEL;
    hact = (int)rd32(src, 0x08) - (int)rd32(src, 0x0C);
    vact = (int)rd32(src, 0x1C) - (int)rd32(src, 0x20);
    htot = rd32(src, 0x04) + 1;
    vtot = rd32(src, 0x18) + 1;
    if (((!t->custom && (hact != (int)t->w || vact != (int)t->h))) || !htot || !vtot) {
        dlog("apply: timing mismatch hact=%d vact=%d want=%ux%u used_src=0x%x src0=%08x %08x %08x %08x",
             hact, vact, (unsigned)t->w, (unsigned)t->h, used_src,
             rd32(src,0), rd32(src,4), rd32(src,8), rd32(src,0xc));
        return E_UNSUPPORTED;
    }

    int use_edid_timing = 0;
    uint32_t edid_hfp = 0, edid_hsw = 0, edid_hbp = 0, edid_vfp = 0, edid_vsw = 0, edid_vbp = 0;

    for (int i = 0; i < ei.n_modes; i++) {
        const struct edid_mode *m = &ei.modes[i];
        float df = m->refresh - t->f;
        if (df < 0.0f) df = -df;
        if (m->from_dtd && m->hactive == t->w && m->vactive == t->h && df <= 0.02f) {
            if (m->htotal > 0 && m->vtotal > 0 && m->pclk_khz > 0 &&
                m->htotal >= m->hactive + m->hfp + m->hsw &&
                m->vtotal >= m->vactive + m->vfp + m->vsw) {
                htot = m->htotal;
                vtot = m->vtotal;
                tmds_check = m->pclk_khz;
                edid_hfp = m->hfp; edid_hsw = m->hsw; edid_hbp = m->hbp;
                edid_vfp = m->vfp; edid_vsw = m->vsw; edid_vbp = m->vbp;

                use_edid_timing = 1;
                dlog("EDID DTD timing used for %ux%u@%.2f: htot=%u vtot=%u pclk=%u (keep +0x40)",
                     (unsigned)t->w, (unsigned)t->h, (double)t->f, htot, vtot, tmds_check);
                break;
            }
        }
    }
    if (!use_edid_timing) {
        if (t->custom) {
            double tb = 0.000460;
            double v;
            htot = t->w + 160u;
            if (htot < 601u) htot = 601u;
            if (t->cvt_time) {
                uint32_t vt0 = rd32(src, 0x18) + 1;
                uint32_t va0 = rd32(src, 0x1C) - rd32(src, 0x20);
                float fs = rdf32(src, 0x2C);
                if (vt0 > va0 && fs > 1.0f)
                    tb = (double)(vt0 - va0) / ((double)fs * (double)vt0);
            }
            v = (double)t->h / (1.0 - tb * (double)t->f);
            vtot = (uint32_t)v;
            if ((double)vtot < v) vtot++;
            if (vtot < t->h + 16u) vtot = t->h + 16u;
        } else if (t->cvt_rb) {
            double v;
            htot = t->w + 160u;
            v = (double)t->h / (1.0 - 0.000460 * (double)t->f);
            vtot = (uint32_t)v;
            if ((double)vtot < v) vtot++;
            if (vtot < t->h + 16u) vtot = t->h + 16u;
        } else if (t->cvt_time) {
            uint32_t vtot_base = rd32(src, 0x18) + 1;
            uint32_t vact_base = rd32(src, 0x1C) - rd32(src, 0x20);
            float fsrc = rdf32(src, 0x2C);
            double t60 = (double)(vtot_base - vact_base) /
                         ((fsrc > 1.0f ? (double)fsrc : 60.0) * (double)vtot_base);
            double den = 1.0 - t60 * (double)t->f;
            double v = (double)t->h / den;
            vtot = (uint32_t)v;
            if ((double)vtot < v) vtot++;
        } else if (!edid_has_mode(&ei, t->w, t->h, t->f)) {
            /* Non-EDID refresh: keep the source slot's pixel clock/horizontal
             * timing (known-good link rate) and scale vtotal instead of hsync. */
            uint32_t spclk = rd32(src, 0x54);
            float sf = rdf32(src, 0x2C);
            if (spclk && sf > 1.0f && t->f <= sf &&
                (double)spclk <= (double)pclk_budget_khz(&ei, t) + 0.5) {
                double vv = (double)spclk * 1000.0 / ((double)htot * (double)t->f);
                uint32_t v = (uint32_t)(vv + 0.5);
                if (v >= t->h + 16u && v <= 5001u && t->w <= htot - 11u) vtot = v;
            }
        }
        tmds_check = (uint32_t)((double)htot * (double)vtot * (double)t->f / 1000.0 + 0.5);
    }

    if (tmds_check > pclk_budget_khz(&ei, t) && !forced) return E_TMDS;
    if (!(t->f >= (float)ei.range_min_v && t->f <= (float)ei.range_max_v) && !forced)
        return E_NOT_ADVERTISED;

    src_p0 = rd32(src, 0x00);
    src_p54 = rd32(src, 0x54);
    src_p58 = rd32(src, 0x58);

    {
        pid_t pid = 0;
        uint64_t proc = 0;
        if (find_avcontrol(&pid, &proc) != 0 || proc_cr3(proc, &g_ucr3) != 0)
            return E_KERNEL;
    }

    kslot_va = g_ktext + prof->kernel_modetab_rva + (uint64_t)t->slot * (uint64_t)elen;
    aslot_va = prof->av_modetab_va + (uint64_t)t->slot * (uint64_t)elen;

    if (read_kernel_entry(kslot_va, bak_k, elen) != 0 ||
        read_user_range(g_ucr3, aslot_va, bak_a, elen) != 0)
        return E_KERNEL;
    if (t->synth) {
        side_va = g_ktext + prof->side_table_rva + (uint64_t)t->slot * 4u;
        side_saved = read_kernel_entry(side_va, (uint8_t *)&side_old, 4) == 0;
        if (!side_saved) dlog("side_table read FAIL slot=0x%02x", (unsigned)t->slot);
    }

    memcpy(ent, src, (size_t)elen);
    if (t->synth) {
        uint32_t p54, p58, p0;
        uint32_t hfp, hsw, hbp, vfp, vsw, vbp;
        int unit10;
        if (use_edid_timing) {
            hfp = edid_hfp; hsw = edid_hsw; hbp = edid_hbp;
            vfp = edid_vfp; vsw = edid_vsw; vbp = edid_vbp;
        } else if (t->cvt_rb) {
            hfp = 48u; hsw = 32u; hbp = 80u; vfp = 6u; vsw = 8u;
            vbp = vtot > t->h + vfp + vsw ? vtot - t->h - vfp - vsw : 0u;
        } else if (t->custom) {
            hfp = 48u; hsw = 32u; hbp = 80u; vfp = 3u;
            vsw = (t->w * 9u == t->h * 16u) ? 5u : (t->w * 10u == t->h * 16u) ? 6u : 10u;
            vbp = vtot > t->h + vfp + vsw ? vtot - t->h - vfp - vsw : 0u;
        } else {
            uint32_t hb_hs = rd32(src, 0x0C);
            uint32_t hs = rd32(src, 0x14);
            uint32_t vb_vs = rd32(src, 0x20);
            uint32_t vs = rd32(src, 0x28);
            hfp = htot - rd32(src, 0x08);
            hsw = hs;
            hbp = hb_hs > hsw ? hb_hs - hsw : 0u;
            vsw = vs;
            vfp = vtot > t->h + vb_vs ? vtot - t->h - vb_vs : 0u;
            vbp = vb_vs > vsw ? vb_vs - vsw : 0u;
        }
        /* Below 340 MHz the HDMI bridge re-times 1440p to 2720x1481 itself, so
         * write that geometry and vary only the pixel clock. */
        if (!t->custom && t->w == 2560u && t->h == 1440u &&
            (uint32_t)((double)htot * (double)vtot * (double)t->f / 1000.0 + 0.5) < 340000u) {
            htot = 2720u; vtot = 1481u;
            hfp = 48u; hsw = 32u; hbp = 80u;
            vfp = 3u; vsw = 5u; vbp = 33u;
            tmds_check = (uint32_t)((double)htot * (double)vtot * (double)t->f / 1000.0 + 0.5);
        }
        if (tmds_check > pclk_budget_khz(&ei, t) && !forced) return E_TMDS;
        p54 = tmds_check;
        p58 = p54 * 10u;
        unit10 = p0_is_10khz(src);
        p0 = unit10 ? (p54 + 5u) / 10u : p54;
        {
            uint32_t r50 = (uint32_t)((double)t->f * 50.0 + 0.5);
            uint32_t vb = vbp + vsw;
            int bad = htot < 601u || htot > 12001u || vtot < 401u || vtot > 5001u ||
                      t->w < 400u || t->w > htot - 11u || t->h < 300u || t->h > vtot - 11u ||
                      vb < 10u || vb > (vtot - 1u) / 2u ||
                      r50 < 750u || r50 > 12000u || p0 < 2000u || p0 > 2560000u;
            if (bad) {
                dlog("apply: timing out of range %ux%u@%.2f htot=%u vtot=%u vb=%u p0=%u r50=%u",
                     (unsigned)t->w, (unsigned)t->h, (double)t->f,
                     (unsigned)htot, (unsigned)vtot, (unsigned)vb,
                     (unsigned)p0, (unsigned)r50);
                return E_UNSUPPORTED;
            }
        }
        wr32(ent, 0x04, htot - 1u);
        wr32(ent, 0x08, htot - hfp);
        wr32(ent, 0x0C, hbp + hsw);
        wr32(ent, 0x14, hsw);
        wr32(ent, 0x18, vtot - 1u);
        wr32(ent, 0x1C, vtot - vfp);
        wr32(ent, 0x20, vbp + vsw);
        wr32(ent, 0x28, vsw);
        /* v_fp_total: stock entries hold 0; check_otg_msa_override needs it
         * clean, and the source slot may still carry a stale value. */
        wr32(ent, 0x44, 0);
        wr32(ent, 0x00, p0);
        wr32(ent, 0x54, p54);
        wr32(ent, 0x58, p58);
        wrf32(ent, 0x2C, t->f);
        /* +0x50 = 1 makes the kernel take another timing branch and the picture
         * rolls; always clear it. */
        wr32(ent, 0x50, 0);
        src_p0 = p0; src_p54 = p54; src_p58 = p58;
    } else {
        float sf = rdf32(src, 0x2C);
        float d = sf - t->f;
        if (d < 0.0f) d = -d;
        if (d > 0.001f) wrf32(ent, 0x2C, t->f);
    }

    if (write_kernel_entry("kernel", kslot_va, ent, elen) != 0) {
        (void)write_kernel_entry("kernel_undo", kslot_va, bak_k, elen);
        return E_KERNEL;
    }
    if (write_user_range("av", g_ucr3, aslot_va, ent, elen) != 0) {
        (void)write_kernel_entry("kernel_undo", kslot_va, bak_k, elen);
        (void)write_user_range("av_undo", g_ucr3, aslot_va, bak_a, elen);
        return E_KERNEL;
    }
    memset(got, 0, sizeof got);
    if (read_kernel_entry(kslot_va, got, elen) != 0 || memcmp(got, ent, (size_t)elen) != 0) {
        (void)write_kernel_entry("kernel_undo", kslot_va, bak_k, elen);
        (void)write_user_range("av_undo", g_ucr3, aslot_va, bak_a, elen);
        return E_KERNEL;
    }
    memset(got, 0, sizeof got);
    if (read_user_range(g_ucr3, aslot_va, got, elen) != 0 || memcmp(got, ent, (size_t)elen) != 0) {
        (void)write_kernel_entry("kernel_undo", kslot_va, bak_k, elen);
        (void)write_user_range("av_undo", g_ucr3, aslot_va, bak_a, elen);
        return E_KERNEL;
    }
    if (t->synth && side_saved) {
        /* OTG timing side value (0x6d8b10 copies it to MMIO[0x5047]); it must
         * track the new vertical timing, not stay at the old slot value. */
        uint32_t vb = vtot - (uint32_t)t->h;
        uint32_t side = rd32(ent, 0x20);
        if (side < 1u) side = rd32(src, 0x20);
        if (side < 1u) side = 1u;
        if (write_kernel_entry("side", side_va, (uint8_t *)&side, 4) != 0) {
            dlog("side_table write FAIL slot=0x%02x", (unsigned)t->slot);
            (void)write_kernel_entry("kernel_undo", kslot_va, bak_k, elen);
            (void)write_user_range("av_undo", g_ucr3, aslot_va, bak_a, elen);
            return E_KERNEL;
        }
        dlog("side_table[0x%02x]=%u (vblank=%u)", (unsigned)t->slot, side, vb);
    }
    dlog("write: ok, readback ok (slot=0x%02x src=0x%02x pclk=%u refresh=%.6f)",
         (unsigned)t->slot, (unsigned)used_src, tmds_check, (double)t->f);

    enum_other = (t->enum_target == (int)prof->targets[FW_RES_1440].enum_id)
                     ? (int)prof->targets[FW_RES_1080].enum_id
                     : (int)prof->targets[FW_RES_1440].enum_id;
    set_rc = sceRegMgrSetInt(prof->reg_videoout, enum_other);
    dlog("reapply: set_other=%d rc=%d", enum_other, set_rc);
    if (enum_other != enum_prev) {
        for (int i = 1; i <= OTHER_POLLS; i++) {
            uint32_t m, p;
            float r;
            sleep_ms(POLL_MS);
            if (cfg_get(&m, &p, &r) != 0) break;
            if (m != cur_mode) { other_changed = 1; dlog("reapply: other i=%d mode=0x%02x", i, (unsigned)m); break; }
        }
        if (other_changed) { dlog("settle 1200ms"); sleep_ms(1200); }
    }

    set_rc = sceRegMgrSetInt(prof->reg_videoout, t->enum_target);
    dlog("reapply: set_target=%d rc=%d", t->enum_target, set_rc);
    for (int i = 1; i <= APPLY_POLLS; i++) {
        uint32_t m, p;
        float r, fd;
        int32_t d0, d54, d58;
        sleep_ms(POLL_MS);
        if (cfg_get(&m, &p, &r) != 0) break;
        last_mode = m; last_pclk = p; last_refresh = r;
        if (i == 1 || i % 10 == 0)
            dlog("reapply: poll i=%d mode=0x%02x pclk=%u refresh=%.6f", i, (unsigned)m, p, (double)r);
        d0 = (int32_t)p - (int32_t)src_p0; if (d0 < 0) d0 = -d0;
        d54 = (int32_t)p - (int32_t)src_p54; if (d54 < 0) d54 = -d54;
        d58 = (int32_t)p - (int32_t)(src_p58 / 100u); if (d58 < 0) d58 = -d58;
        fd = r - t->f; if (fd < 0.0f) fd = -fd;
        {
            uint32_t cht = 0, cvt = 0, cha = 0, cva = 0;
            int gm = cfg_geom(&cht, &cvt, &cha, &cva) == 0;
            if ((m == t->slot || mode_to_enum(m) == t->enum_target) &&
                (d0 <= 1 || d54 <= 1 || d58 <= 1) && fd <= 0.05f &&
                (!gm || (cht == htot - 1u && cvt == vtot - 1u &&
                         cha == t->w && cva == t->h))) {
                pass = 1;
                dlog("reapply: reached i=%d mode=0x%02x pclk=%u refresh=%.6f geom=%ux%u %ux%u",
                     i, (unsigned)m, p, (double)r, (unsigned)cha, (unsigned)cva,
                     (unsigned)t->w, (unsigned)t->h);
                break;
            }
        }
        if (i == 25 && !retried) {
            retried = 1;
            set_rc = sceRegMgrSetInt(prof->reg_videoout, t->enum_target);
            dlog("retry set_target=%d rc=%d", t->enum_target, set_rc);
        }
    }

    if (pass) {
        dlog("RESULT PASS mode=0x%02x pclk=%u refresh=%.6f", (unsigned)last_mode, last_pclk, (double)last_refresh);
        patches_on_apply(t->f);
        if (save_conf && daemon_conf_save(t, forced) != 0)
            dlog("warning: applied but not saved");
        if (save_conf) {
            char nmsg[128];
            snprintf(nmsg, sizeof nmsg, "Video mode: %ux%u@%gHz", t->w, t->h, (double)t->f);
            notify_ps5(nmsg);
        }
        return E_OK;
    }

    dlog("ROLLBACK: restoring backup (slot=0x%02x)", (unsigned)t->slot);
    rc = write_kernel_entry("kernel_bak", kslot_va, bak_k, elen);
    dlog("ROLLBACK: kernel rc=%d", rc);
    rc = write_user_range("av_bak", g_ucr3, aslot_va, bak_a, elen);
    dlog("ROLLBACK: av rc=%d", rc);
    if (side_saved) {
        rc = write_kernel_entry("side_bak", side_va, (uint8_t *)&side_old, 4);
        dlog("ROLLBACK: side rc=%d", rc);
    }
    set_rc = sceRegMgrSetInt(prof->reg_videoout, enum_prev);
    dlog("ROLLBACK: set_prev=%d rc=%d", enum_prev, set_rc);
    for (int i = 1; i <= ROLLBACK_POLLS; i++) {
        uint32_t m, p;
        float r;
        sleep_ms(POLL_MS);
        if (cfg_get(&m, &p, &r) != 0) break;
        if (m == cur_mode) { dlog("ROLLBACK: settled i=%d mode=0x%02x pclk=%u", i, (unsigned)m, p); break; }
    }
    dlog("RESULT FAIL reason=apply");
    return E_APPLY;
}

struct litem { char spec[48]; char kind[10]; char label[20]; int cur; };
static struct litem g_items[200];
static int g_nitems;
static pthread_mutex_t g_itemsmx = PTHREAD_MUTEX_INITIALIZER;

static void list_add(const char *spec, const char *kind, const char *label, int cur) {
    if (g_nitems >= (int)(sizeof g_items / sizeof g_items[0])) return;
    snprintf(g_items[g_nitems].spec, sizeof g_items[g_nitems].spec, "%s", spec);
    snprintf(g_items[g_nitems].kind, sizeof g_items[g_nitems].kind, "%s", kind);
    snprintf(g_items[g_nitems].label, sizeof g_items[g_nitems].label, "%s", label);
    g_items[g_nitems].cur = cur;
    g_nitems++;
}

static void fmt_spec(char *buf, size_t n, uint32_t w, uint32_t h, float f) {
    uint32_t fi = (uint32_t)(f * 100.0f + 0.5f);
    uint32_t ip = fi / 100, fr = fi % 100;
    if (fr && (fr % 10) == 0) snprintf(buf, n, "%ux%u@%u.%u", w, h, ip, fr / 10);
    else if (fr) snprintf(buf, n, "%ux%u@%u.%02u", w, h, ip, fr);
    else snprintf(buf, n, "%ux%u@%u", w, h, ip);
}

static int supported_res(uint32_t w, uint32_t h) {
    return w >= 400u && w <= 7680u && h >= 300u && h <= 4320u;
}

static void list_build(const struct edid_info *ei, uint32_t cmode, float crefresh) {
    const struct fw_patch_profile *prof = patch_profile();
    uint32_t cw = 0, ch = 0;
    int have_cur = mode_geom(prof, cmode, &cw, &ch);
    g_nitems = 0;
    if (ei->valid) {
        for (int k = 0; k < ei->n_modes; k++) {
            const struct edid_mode *m = &ei->modes[k];
            char spec[64], label[20];
            float fd;
            int dup = 0;
            if (!supported_res(m->hactive, m->vactive) || m->refresh <= 0.0f) continue;
            fmt_spec(spec, sizeof spec, m->hactive, m->vactive, m->refresh);
            for (int j = 0; j < g_nitems; j++)
                if (!strcmp(g_items[j].spec, spec)) { dup = 1; break; }
            if (dup) continue;
            snprintf(label, sizeof label, "%ux%u", m->hactive, m->vactive);
            fd = crefresh - m->refresh; if (fd < 0.0f) fd = -fd;
            list_add(spec, "edid", label,
                     have_cur && m->hactive == cw && m->vactive == ch && fd <= 0.06f);
        }
    }
}

static void cmd_list(int fd) {
    struct edid_info ei;
    uint32_t m = 0, p = 0;
    float r = 0.0f;

    edid_retry();
    pthread_mutex_lock(&g_eimx);
    ei = g_ei;
    pthread_mutex_unlock(&g_eimx);
    (void)cfg_get(&m, &p, &r);
    pthread_mutex_lock(&g_itemsmx);
    list_build(&ei, m, r);
    sendf(fd, "OK\nCOUNT %d\n", g_nitems);
    for (int k = 0; k < g_nitems; k++)
        sendf(fd, "%s|%s|%s|%s\n",
              g_items[k].spec, g_items[k].kind, g_items[k].label,
              g_items[k].cur ? "*" : "-");
    pthread_mutex_unlock(&g_itemsmx);
}

/* Current output spec straight from the kernel cfg. */
static int live_spec(char *out, size_t cap, int force) {
    const struct fw_patch_profile *p = patch_profile();
    uint32_t m = 0, pclk = 0, w = 0, h = 0;
    float r = 0.0f;

    if (!p || cfg_get(&m, &pclk, &r) != 0 || r <= 0.0f) return 0;
    {
        uint32_t cht = 0, cvt = 0;
        if (cfg_geom(&cht, &cvt, &w, &h) != 0 || !w || !h) {
            if (!mode_geom(p, m, &w, &h)) return 0;
        }
    }
    if (force) snprintf(out, cap, "%ux%u@%.2f force", w, h, (double)r);
    else snprintf(out, cap, "%ux%u@%.2f", w, h, (double)r);
    return 1;
}

static void cmd_status(int fd) {
    uint32_t m = 0, p = 0;
    float r = 0.0f;
    char spec[64] = "-", live[64] = "-";
    uint32_t lw = 0, lh = 0;
    const struct fw_patch_profile *prof = patch_profile();
    if (cfg_get(&m, &p, &r) != 0) { sendf(fd, "ERR E_KERNEL\n"); return; }
    (void)live_spec(live, sizeof live, 1);
    if (prof && r > 0.0f) {
        uint32_t cht = 0, cvt = 0;
        if (cfg_geom(&cht, &cvt, &lw, &lh) != 0 || !lw || !lh)
            (void)mode_geom(prof, m, &lw, &lh);
    }
    {
        int confd = open(CONF_PATH, O_RDONLY);
        if (confd >= 0) {
            char b[80];
            int n = (int)read(confd, b, sizeof b - 1);
            close(confd);
            if (n > 0) {
                b[n] = '\0';
                for (int i = 0; i < n; i++) if (b[i] == '\r' || b[i] == '\n') b[i] = '\0';
                snprintf(spec, sizeof spec, "%s", b);
            }
        }
    }
    sendf(fd, "OK spec=%s live=%s w=%u h=%u mode=0x%02x pclk=%u refresh=%.2f%s\n",
          spec, live, (unsigned)lw, (unsigned)lh, (unsigned)m, p, (double)r,
          g_busy ? " applying=1" : "");
}

static void cmd_regs(int fd) {
    static const uint32_t regs[] = {
        0x5024, 0x5026, 0x5047, 0x5048, 0x5049, 0x4FF0, 0x4FF1, 0x4FF2, 0x4FF3
    };
    const struct fw_patch_profile *prof = patch_profile();
    enum { NREG = (int)(sizeof regs / sizeof regs[0]) };
    uint32_t v[2][NREG];
    uint64_t base = 0;
    int rc;
    if (!prof) { sendf(fd, "ERR E_KERNEL\n"); return; }
    rc = kernel_copyout((intptr_t)(g_ktext + prof->otg_base_ptr_rva), &base, 8);
    dlog("regs: base=0x%llx rc=%d", (unsigned long long)base, rc);
    if (rc != 0 || !base) {
        sendf(fd, "ERR E_KERNEL rc=%d\n", rc != 0 ? -1 : -2);
        return;
    }
    for (int p = 0; p < 2; p++) {
        for (int i = 0; i < NREG; i++) {
            uint64_t va = base + (uint64_t)(p * 0x80 + regs[i]) * 4u;
            if (kernel_copyout((intptr_t)va, &v[p][i], 4) != 0) {
                dlog("regs: read FAIL port=%d reg=0x%x", p, (unsigned)regs[i]);
                sendf(fd, "ERR E_KERNEL rc=%d\n", -(2 + p * NREG + i));
                return;
            }
        }
    }
    sendf(fd, "OK base=0x%llx\n", (unsigned long long)base);
    for (int p = 0; p < 2; p++)
        sendf(fd, "P%d 5024=0x%08x 5026=0x%08x 5047=0x%08x 5048=0x%08x 5049=0x%08x "
                  "4FF0=%u 4FF1=%u 4FF2=%u 4FF3=0x%08x\n",
              p, v[p][0], v[p][1], v[p][2], v[p][3], v[p][4],
              v[p][5], v[p][6], v[p][7], v[p][8]);
    for (int p = 0; p < 2; p++)
        sendf(fd, "pol P%d H=%d V=%d\n", p, (int)(v[p][0] & 1u), (int)(v[p][1] & 1u));
}

static void cmd_entry(int fd, const char *arg) {
    const struct fw_patch_profile *prof = patch_profile();
    uint8_t e[ENTRY_MAX];
    unsigned slot = 0xffffffffu;
    if (!arg || sscanf(arg, "%x", &slot) != 1 || slot > 0x4f) { sendf(fd, "ERR E_ARG\n"); return; }
    if (!prof || prof->entry_len == 0 || prof->entry_len > ENTRY_MAX) {
        sendf(fd, "ERR E_KERNEL\n");
        return;
    }
    memset(e, 0, sizeof e);
    if (read_kernel_entry(g_ktext + prof->kernel_modetab_rva + (uint64_t)slot * prof->entry_len,
                          e, (int)prof->entry_len) != 0) {
        sendf(fd, "ERR E_KERNEL\n");
        return;
    }
    sendf(fd, "OK slot=0x%02x htot=%u hfp=%u hsw=%u hbp=%u vtot=%u vfp=%u vsw=%u vbp=%u "
              "pclk=%u p54=%u p58=%u ref=%.4f f38=%u f40=%#x f44=%#x f50=%u\n",
          slot, rd32(e, 0x04) + 1u, rd32(e, 0x04) + 1u - rd32(e, 0x08), rd32(e, 0x14),
          rd32(e, 0x0c) - rd32(e, 0x14), rd32(e, 0x18) + 1u,
          rd32(e, 0x18) + 1u - rd32(e, 0x1c), rd32(e, 0x28),
          rd32(e, 0x20) - rd32(e, 0x28), rd32(e, 0x00), rd32(e, 0x54), rd32(e, 0x58),
          (double)rdf32(e, 0x2c), rd32(e, 0x38), rd32(e, 0x40), rd32(e, 0x44), rd32(e, 0x50));
}


static int autoload_enabled(void) {
    char b[8];
    int fd = open(AUTOLOAD_PATH, O_RDONLY);
    int n;
    if (fd < 0) return 0;
    n = (int)read(fd, b, sizeof b - 1);
    close(fd);
    if (n <= 0) return 0;
    b[n] = '\0';
    return b[0] == '1';
}

static int autoload_set(int on) {
    char b[2];
    int fd = open(AUTOLOAD_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    b[0] = on ? '1' : '0';
    b[1] = '\n';
    if (write(fd, b, 2) != 2) { close(fd); return -1; }
    close(fd);
    return 0;
}

static void cmd_autoload(int fd, const char *arg) {
    if (!arg || !*arg || !strcmp(arg, "status")) {
        sendf(fd, "OK autoload=%d\n", autoload_enabled() ? 1 : 0);
        return;
    }
    if (!strcmp(arg, "on")) { sendf(fd, autoload_set(1) == 0 ? "OK autoload=1\n" : "ERR E_PERSIST\n"); return; }
    if (!strcmp(arg, "off")) { sendf(fd, autoload_set(0) == 0 ? "OK autoload=0\n" : "ERR E_PERSIST\n"); return; }
    sendf(fd, "ERR E_ARG\n");
}

/* ---- rollback watchdog (web UI confirms at 15s, so give it room) ---- */
#define WD_MS 20000
static volatile int g_wd_armed;
static volatile unsigned g_wd_gen;
static volatile unsigned g_keep_gen;

struct wd_job { unsigned gen; char spec[64]; };

static void wd_cancel(void) {
    if (!g_wd_armed) return;
    __sync_add_and_fetch(&g_wd_gen, 1);
    g_wd_armed = 0;
    dlog("watchdog: cancelled");
}

static void *wd_thread(void *p) {
    struct wd_job *j = p;
    int tries = 0;

    for (int i = 0; i < WD_MS / 100; i++) {
        if (j->gen != g_wd_gen || !g_wd_armed) { free(j); return 0; }
        sleep_ms(100);
    }
    if (j->gen != g_wd_gen || !g_wd_armed) { free(j); return 0; }
    while (!__sync_bool_compare_and_swap(&g_busy, 0, 1)) {
        if (++tries > 50) {
            dlog("watchdog: busy, rollback skipped");
            if (j->gen == g_wd_gen) g_wd_armed = 0;
            free(j);
            return 0;
        }
        sleep_ms(100);
    }
    if (j->gen != g_wd_gen || !g_wd_armed) {
        __sync_lock_release(&g_busy);
        free(j);
        return 0;
    }
    dlog("watchdog: rolling back to %s", j->spec);
    {
        target_t tl;
        int forced = 0, why = 0;
        const target_t *t = lookup_spec(j->spec, &forced, &tl, &why);
        int rc = t ? daemon_apply(t, 1, 1) : E_UNSUPPORTED;
        dlog("watchdog: rollback rc=%d", rc);
    }
    if (j->gen == g_wd_gen) g_wd_armed = 0;
    __sync_lock_release(&g_busy);
    free(j);
    return 0;
}

static void wd_arm(const char *spec, unsigned keep_start) {
    struct wd_job *j;
    pthread_t th;

    wd_cancel();
    if (g_keep_gen != keep_start) return;
    j = malloc(sizeof *j);
    if (!j) return;
    j->gen = __sync_add_and_fetch(&g_wd_gen, 1);
    snprintf(j->spec, sizeof j->spec, "%s", spec);
    g_wd_armed = 1;
    if (g_keep_gen != keep_start) {
        g_wd_armed = 0;
        free(j);
        return;
    }
    dlog("watchdog: armed prev=%s", j->spec);
    if (pthread_create(&th, 0, wd_thread, j) != 0) {
        if (j->gen == g_wd_gen) g_wd_armed = 0;
        free(j);
        return;
    }
    pthread_detach(th);
}

/* Previous conf spec, so a failed experiment can be rolled back. */
static int conf_read_spec(char *out, size_t cap) {
    int fd = open(CONF_PATH, O_RDONLY);
    int n;
    if (fd < 0) return 0;
    n = (int)read(fd, out, cap - 1);
    close(fd);
    if (n <= 0) return 0;
    out[n] = '\0';
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' ||
                     out[n - 1] == ' ' || out[n - 1] == '\t'))
        out[--n] = '\0';
    return n > 0;
}

static void cmd_dcfg(int fd) {
    const struct fw_patch_profile *prof = patch_profile();
    uint8_t b[0x60];
    uint64_t va;
    if (!prof) { sendf(fd, "ERR E_KERNEL\n"); return; }
    va = g_ktext + prof->perdisp_rva + prof->perdisp_cfg;

    if (kernel_copyout((intptr_t)va, b, sizeof b) != 0) { sendf(fd, "ERR E_KERNEL\n"); return; }
    sendf(fd, "OK va=0x%llx\n", (unsigned long long)va);
    for (int off = 0; off < 0x60; off += 16)
        sendf(fd, "%02x: %08x %08x %08x %08x\n", (unsigned)off,
              rd32(b, off), rd32(b, off + 4), rd32(b, off + 8), rd32(b, off + 12));
}

/* Tail of the daemon log: no UART on the console, this is the debug channel. */
static void cmd_log(int fd, const char *arg) {
    char b[4096];
    int n = 40, fdlog, cnt = 0, start;
    ssize_t r;
    off_t sz;

    if (arg && *arg) {
        int v = atoi(arg);

        if (v > 0 && v <= 400) n = v;
    }
    fdlog = open(DLOG_PATH, O_RDONLY);
    if (fdlog < 0) { sendf(fd, "ERR E_ARG\n"); return; }
    sz = lseek(fdlog, 0, SEEK_END);
    if (sz > (off_t)sizeof b - 1) (void)lseek(fdlog, sz - (sizeof b - 1), SEEK_SET);
    else (void)lseek(fdlog, 0, SEEK_SET);
    r = read(fdlog, b, sizeof b - 1);
    close(fdlog);
    if (r <= 0) { sendf(fd, "OK\n"); return; }
    b[r] = '\0';
    start = (int)r;
    for (int i = (int)r - 1; i >= 0 && cnt < n; i--) {
        if (b[i] == '\n' && i < (int)r - 1) { cnt++; start = i + 1; }
    }
    if (cnt < n) start = 0;
    sendf(fd, "OK\n%s", b + start);
}

static void cmd_keep(int fd) {
    __sync_add_and_fetch(&g_keep_gen, 1);
    wd_cancel();
    sendf(fd, "OK\n");
}

static void cmd_apply(int fd, const char *arg) {
    int forced = 0, noarm = 0;
    target_t tl;
    const target_t *t;
    int rc, why = 0;
    char prev[64];
    char spec_arg[192];
    unsigned keep_start;
    int have_prev;

    if (!arg || !*arg) { sendf(fd, "ERR E_ARG\n"); return; }
    snprintf(spec_arg, sizeof spec_arg, "%s", arg);
    {
        char *q = strstr(spec_arg, " noarm");

        if (q) { noarm = 1; *q = '\0'; }
    }
    t = lookup_spec(spec_arg, &forced, &tl, &why);
    if (!t) { sendf(fd, why == 1 ? "ERR E_ARG\n" : "ERR E_UNSUPPORTED\n"); return; }
    {
        /* One apply at a time; a click while another apply/rollback is running
         * waits for it instead of failing (8 s cap). */
        int waited = 0;

        while (!__sync_bool_compare_and_swap(&g_busy, 0, 1)) {
            if (++waited > 80) { sendf(fd, "ERR E_BUSY\n"); return; }
            sleep_ms(100);
        }
    }
    have_prev = live_spec(prev, sizeof prev, 1);
    if (!have_prev) have_prev = conf_read_spec(prev, sizeof prev);
    if (!have_prev) {
        /* Live mode not expressible: roll back to the mode every sink shows
         * instead of leaving the user with no way back. */
        snprintf(prev, sizeof prev, "1920x1080@60 force");
        have_prev = 1;
        dlog("watchdog: live mode unknown, fallback prev=%s", prev);
    }
    wd_cancel();   /* a new apply supersedes the previous watchdog */
    keep_start = g_keep_gen;
    sendf(fd, "ACK\n");
    dlog("apply %s start (slot=0x%02x synth=%d rb=%d cvt=%d forced=%d)",
         arg, (unsigned)t->slot, t->synth, t->cvt_rb, t->cvt_time, forced);
    rc = daemon_apply(t, forced, 1);
    if (rc == E_OK && have_prev && !noarm && g_keep_gen == keep_start) wd_arm(prev, keep_start);
    __sync_lock_release(&g_busy);
    dlog("RESULT %s apply=%s %s", rc == E_OK ? "OK" : "FAIL", arg, ecode(rc));
}

static void client_loop(int fd) {
    char line[192];
    for (;;) {
        const char *a;
        int rr = read_line(fd, line, sizeof line);
        if (rr == -2) { sendf(fd, "ERR E_ARG\n"); continue; }
        if (rr < 0) break;
        if (!strcmp(line, "list")) { cmd_list(fd); }
        else if (!strcmp(line, "status")) { cmd_status(fd); }
        else if (!strncmp(line, "autoload", 8) && (line[8] == ' ' || line[8] == '\t' || line[8] == '\0' || line[8] == 0)) {
            a = line + 8;
            while (*a == ' ' || *a == '\t') a++;
            cmd_autoload(fd, a);
        }
        else if ((!strncmp(line, "set", 3) && (line[3] == ' ' || line[3] == '\t' || line[3] == '\0')) ||
                 (!strncmp(line, "apply", 5) && (line[5] == ' ' || line[5] == '\t' || line[5] == '\0'))) {
            a = line;
            while (*a && *a != ' ' && *a != '\t') a++;
            while (*a == ' ' || *a == '\t') a++;
            cmd_apply(fd, a);
        }
        else if (!strcmp(line, "regs")) { cmd_regs(fd); }
        else if (!strncmp(line, "entry", 5) && (line[5] == ' ' || line[5] == '\t')) {
            a = line + 5;
            while (*a == ' ' || *a == '\t') a++;
            cmd_entry(fd, a);
        }
        else if (!strcmp(line, "keep")) { cmd_keep(fd); }
        else if (!strcmp(line, "dcfg")) { cmd_dcfg(fd); }
        else if (!strncmp(line, "log", 3) && (line[3] == '\0' || line[3] == ' ' || line[3] == '\t')) {
            a = line + 3;
            while (*a == ' ' || *a == '\t') a++;
            cmd_log(fd, a);
        }
        else if (!strcmp(line, "quit")) { sendf(fd, "OK\n"); server_request_stop(); break; }
        else { sendf(fd, "ERR E_ARG\n"); }
    }
    close(fd);
}

static void *client_thread(void *p) {
    int fd = (int)(intptr_t)p;
    client_loop(fd);
    __sync_fetch_and_sub(&g_clients, 1);
    return 0;
}

static void server_request_stop(void) {
    char c = 1;
    g_stop = 1;
    if (g_wake[1] >= 0) (void)write(g_wake[1], &c, 1);
}

static void on_term(int sig) {
    char c = 1;
    (void)sig;
    g_stop = 1;
    if (g_wake[1] >= 0) (void)write(g_wake[1], &c, 1);
}

static void *listener_thread(void *arg) {
    (void)arg;
    dlog("listener: enter");
    for (;;) {
        struct pollfd pfd[2];
        int r;
        pfd[0].fd = g_srv;
        pfd[0].events = POLLIN;
        pfd[0].revents = 0;
        pfd[1].fd = g_wake[0];
        pfd[1].events = POLLIN;
        pfd[1].revents = 0;
        r = poll(pfd, 2, -1);
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (g_stop || (pfd[1].revents & POLLIN)) break;
        if (pfd[0].revents & POLLIN) {
            struct sockaddr_in ca;
            socklen_t cl = sizeof ca;
            int c = accept(g_srv, (struct sockaddr *)&ca, &cl);
            if (c >= 0) {
                struct timeval tv = { 5, 0 };
                pthread_t th;

                (void)setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
                if (__sync_fetch_and_add(&g_clients, 1) >= MAX_CLIENTS) {
                    __sync_fetch_and_sub(&g_clients, 1);
                    close(c);
                } else if (pthread_create(&th, 0, client_thread, (void *)(intptr_t)c) == 0) {
                    pthread_detach(th);
                } else {
                    __sync_fetch_and_sub(&g_clients, 1);
                    close(c);
                }
            }
        }
    }
    /* Keep the listening socket open until the process exits (g_stop): a second
     * instance must not bind while old keeper/rollback threads are still alive
     * (double payload -> concurrent HBC writes -> panic). OS closes it on _exit. */
    if (g_srv >= 0 && !g_stop) { close(g_srv); g_srv = -1; }
    dlog("listener: exit stop=%d", (int)g_stop);
    return 0;
}

static int server_start(void) {
    int s, one = 1;
    struct sockaddr_in sa;

    s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    (void)setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    sa.sin_port = htons(DPORT);
    if (bind(s, (struct sockaddr *)&sa, sizeof sa) != 0 || listen(s, 8) != 0) {
        close(s);
        return -1;
    }
    g_srv = s;
    return 0;
}

static int start_listener(void) {
    return pthread_create(&g_listener, 0, listener_thread, 0) == 0 ? 0 : -1;
}

int avseld_entry(void) {
    struct edid_info ei;
    const struct fw_patch_profile *prof = patch_profile();

    kernel_set_proc_rootdir(getpid(), kernel_get_root_vnode());
    if (prof) kernel_set_ucred_authid(getpid(), prof->authid);

    g_log = open(DLOG_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    g_ktext = (uint64_t)KERNEL_ADDRESS_TEXT_BASE;
    if (!prof) {
        dlog("avseld: no firmware profile for fw=0x%08x, kernel/AvControl patches disabled",
             kernel_get_fw_version());
    } else if (discover_dmap(&g_dmap, &g_kcr3) != 0) {
        dlog("FATAL dmap");
        return 1;
    }
    if (read_edid(&ei) != 0) {
        /* Monitor asleep / HDMI not up yet: serve anyway, retry on demand. */
        dlog("WARN edid unavailable at start");
        memset(&ei, 0, sizeof ei);
    }
    g_ei = ei;
    dlog("avseld v1 port=%d uid=%u start ktext=0x%llx edid=%s tmds=%u range=%u..%u",
         DPORT, (unsigned)getuid(),
         (unsigned long long)g_ktext, ei.name, ei.max_tmds_mhz,
         ei.range_min_v, ei.range_max_v);

    signal(SIGPIPE, SIG_IGN);

    if (pipe(g_wake) != 0) { dlog("FATAL pipe"); return 1; }

    {
        struct sigaction sa_term;
        memset(&sa_term, 0, sizeof sa_term);
        sa_term.sa_handler = on_term;
        sigemptyset(&sa_term.sa_mask);
        (void)sigaction(SIGTERM, &sa_term, 0);
    }

    if (server_start() != 0) { dlog("FATAL bind/listen"); return 1; }
    dlog("listening on 0.0.0.0:%d", DPORT);

    if (start_listener() != 0) { dlog("FATAL listener thread"); return 1; }
    dlog("listener thread running");

    if (!autoload_enabled()) {
        dlog("autoload: disabled");
    } else if (__sync_bool_compare_and_swap(&g_busy, 0, 1)) {
        int cfd = open(CONF_PATH, O_RDONLY);
        if (cfd < 0) {
            dlog("autoload: no conf, stock");
        } else {
            char b[128];
            int n = (int)read(cfd, b, sizeof b - 1);
            close(cfd);
            if (n > 0) {
                target_t tl;
                int forced = 0, why = 0;
                const target_t *t;
                b[n] = '\0';
                for (int i = 0; i < n; i++) if (b[i] == '\r' || b[i] == '\n') b[i] = '\0';
                t = lookup_spec(b, &forced, &tl, &why);
                if (!t) {
                    dlog("autoload: conf not understood (%s): FAIL", b);
                } else {
                    int rc = daemon_apply(t, forced, 0);
                    if (rc == E_OK) dlog("autoload %s: RESULT OK", b);
                    else dlog("autoload %s: RESULT FAIL %s", b, ecode(rc));
                }
            }
        }
        __sync_lock_release(&g_busy);
    }

    patches_start();

    /* Main never returns: it waits for the listener, and only quit/SIGTERM
     * sets g_stop. An unexpected listener death is restarted, not absorbed. */
    for (;;) {
        (void)pthread_join(g_listener, 0);
        if (g_stop) break;
        dlog("listener exited unexpectedly, restarting");
        sleep_ms(100);
        if (g_srv < 0 && server_start() != 0) { dlog("FATAL rebind"); break; }
        if (start_listener() != 0) { dlog("FATAL listener thread"); break; }
    }

    dlog("shutdown");
    /* An apply/rollback writes the kernel table and the AvControl copy; exit
     * only between them and the two tables stay out of sync. */
    for (int i = 0; i < 600 && g_busy; i++) sleep_ms(50);
    if (g_busy) dlog("shutdown: apply still busy, exiting anyway");
    close(g_wake[0]);
    close(g_wake[1]);
    _exit(g_stop ? 0 : 1);
}

#ifndef AVSELD_NO_MAIN
int main(void) { return avseld_entry(); }
#endif
