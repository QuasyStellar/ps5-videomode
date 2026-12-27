/* avsel: timing engine; writes both mode tables (kernel and AvControl copies) and re-applies via RegMgr VIDEOOUT. */
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>
#include <ps5/kernel.h>
#include <ps5/klog.h>
#include <pthread.h>

#include "edid.h"

extern int sceRegMgrSetInt(int reg_id, int value);
extern int sceRegMgrGetInt(int reg_id, int *value);
extern int sceVideoOutOpen(int userId, int busType, int index, const void *param);
extern int sceVideoOutClose(int handle);
extern int sceVideoOutGetHdmiRawEdid_(void *buf, unsigned long size);
extern int rename(const char *oldpath, const char *newpath);

#define CONF_PATH      "/data/avconf.txt"
#define CONF_TMP       "/data/avconf.tmp"
#define EDID_SIZE      0x201

#define ENTRY_MAX      0x200
#define CFG_READ_LEN   0x40

#define POLL_MS        200
#define OTHER_POLLS    30
#define APPLY_POLLS    75
#define ROLLBACK_POLLS 50

#define PAMASK          0x000FFFFFFFFFF000ULL
#define PTE_RW          0x0000000000000002ULL

typedef struct {
    uint32_t w, h;
    float f;
    uint32_t slot;      /* DCE mode-id the system uses for this resolution */
    uint32_t src_id;    /* stock id in the kernel table (used when blob == NULL) */
    const uint8_t *blob;/* embedded mode-table record, copied byte-for-byte */
    int enum_target;
    uint32_t src_id2;   /* fallback source id (0 = none) */
    int force_implied;  /* target is out of EDID range by design */
    int synth;          /* rewrite pclk fields for a synthesized refresh */
    int cvt_rb;         /* generate full VESA CVT-RB timing (h/v blanking too) */
    int cvt_time;       /* keep the 60 Hz vertical blank TIME, grow vtot */
    int custom;         /* geometry differs from the base slot: synthesize from w/h */
    int slot_fixed;     /* caller pinned the system slot via mode=0xNN */
} target_t;

/* Internal synth bases only; firmware ids come from fw_patch_profile.targets. */
static const target_t g_targets[] = {
    { .w = 2560, .h = 1440, .synth = 1 },
    { .w = 1920, .h = 1080, .synth = 1 },
    { .w = 1280, .h =  720, .synth = 1 },
    { .w = 3840, .h = 2160, .synth = 1 },
};
#define N_TARGETS (int)(sizeof g_targets / sizeof g_targets[0])

static int target_get(const struct fw_patch_profile *p, int k, target_t *t) {
    if (!p || k < 0 || k >= N_TARGETS ||
        k >= (int)(sizeof p->targets / sizeof p->targets[0]))
        return -1;
    *t = g_targets[k];
    t->slot = p->targets[k].slot;
    t->src_id = p->targets[k].src_id;
    t->src_id2 = p->targets[k].src_id2;
    t->enum_target = (int)p->targets[k].enum_id;
    return 0;
}

static int g_log = -1;
static pthread_mutex_t g_logmx = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_ktext, g_dmap, g_kcr3, g_ucr3;

typedef struct { char b[1200]; size_t n; } lb_t;
static lb_t g_lb;

static void lb_init(lb_t *l) { l->n = 0; }
static void lb_ch(lb_t *l, char c) { if (l->n + 1 < sizeof l->b) l->b[l->n++] = c; }
static void lb_s(lb_t *l, const char *s) { while (*s) lb_ch(l, *s++); }
static void lb_hex(lb_t *l, uint64_t v) {
    static const char hx[] = "0123456789abcdef";
    int sh = 60, started = 0;
    lb_s(l, "0x");
    for (; sh >= 0; sh -= 4) {
        unsigned d = (unsigned)((v >> sh) & 0xf);
        if (d || started || sh == 0) { lb_ch(l, hx[d]); started = 1; }
    }
}
static void lb_dec(lb_t *l, uint64_t v) {
    char t[20];
    int i = 0;
    if (!v) { lb_ch(l, '0'); return; }
    while (v) { t[i++] = (char)('0' + (v % 10)); v /= 10; }
    while (i) lb_ch(l, t[--i]);
}
static void o_begin(void) { pthread_mutex_lock(&g_logmx); lb_init(&g_lb); }
static void o_s(const char *s) { lb_s(&g_lb, s); }
static void o_hex(uint64_t v) { lb_hex(&g_lb, v); }
static void o_dec(uint64_t v) { lb_dec(&g_lb, v); }
static void o_end(void) {
    g_lb.b[g_lb.n] = '\0';
    klog_puts(g_lb.b);
    if (g_log >= 0) {
        (void)write(g_log, g_lb.b, g_lb.n);
        (void)write(g_log, "\n", 1);
        fsync(g_log);
    }
    pthread_mutex_unlock(&g_logmx);
}

static uint32_t rd32(const uint8_t *b, uint32_t off) {
    uint32_t v; memcpy(&v, b + off, 4); return v;
}
static void wr32(uint8_t *b, uint32_t off, uint32_t v) { memcpy(b + off, &v, 4); }
static float rdf32(const uint8_t *b, uint32_t off) {
    float v; memcpy(&v, b + off, 4); return v;
}
static void wrf32(uint8_t *b, uint32_t off, float v) { memcpy(b + off, &v, 4); }

static int starts_with(const char *s, const char *pfx) {
    while (*pfx) { if (*s++ != *pfx++) return 0; }
    return 1;
}

static int discover_dmap(uint64_t *out_dmap, uint64_t *out_cr3) {
    const struct fw_patch_profile *prof = patch_profile();
    uint64_t proc0 = (uint64_t)kernel_get_proc(0);
    uint64_t vmspace = 0, pmap = 0, pml4 = 0, cr3 = 0;
    if (!prof) return -1;
    if (!proc0) return -1;
    if (kernel_copyout((intptr_t)(proc0 + KERNEL_OFFSET_PROC_P_VMSPACE), &vmspace, 8) != 0 || !vmspace) return -2;
    if (kernel_copyout((intptr_t)(vmspace + prof->vm_pmap_off), &pmap, 8) != 0 || !pmap) return -3;
    if (kernel_copyout((intptr_t)(pmap + prof->pmap_pml4_off), &pml4, 8) != 0) return -4;
    if (kernel_copyout((intptr_t)(pmap + prof->pmap_cr3_off), &cr3, 8) != 0) return -5;
    *out_dmap = pml4 - cr3;
    *out_cr3 = cr3;
    return 0;
}

static int proc_cr3(uint64_t proc, uint64_t *out_cr3) {
    const struct fw_patch_profile *prof = patch_profile();
    uint64_t vmspace = 0, pmap = 0, cr3 = 0;
    if (!prof || !proc) return -1;
    if (kernel_copyout((intptr_t)(proc + KERNEL_OFFSET_PROC_P_VMSPACE), &vmspace, 8) != 0 || !vmspace) return -2;
    if (kernel_copyout((intptr_t)(vmspace + prof->vm_pmap_off), &pmap, 8) != 0 || !pmap) return -3;
    if (kernel_copyout((intptr_t)(pmap + prof->pmap_cr3_off), &cr3, 8) != 0 || !cr3) return -4;
    *out_cr3 = cr3;
    return 0;
}

static int find_avcontrol(pid_t *out_pid, uint64_t *out_proc) {
    const struct fw_patch_profile *prof = patch_profile();
    uint32_t noff;
    if (!prof) return -2;
    noff = prof->proc_name_off;
    uint64_t p = 0;
    if (kernel_copyout(KERNEL_ADDRESS_ALLPROC, &p, 8) != 0 || !p)
        p = (uint64_t)kernel_get_proc(0);
    for (int i = 0; i < 4096 && p; i++) {
        char name[32];
        pid_t pid = 0;
        uint64_t next = 0;
        memset(name, 0, sizeof name);
        (void)kernel_copyout((intptr_t)(p + noff), name, sizeof name);
        name[31] = '\0';
        (void)kernel_copyout((intptr_t)(p + KERNEL_OFFSET_PROC_P_PID), &pid, 4);
        if (starts_with(name, "SceSysAvControl") || starts_with(name, "AvControl")) {
            *out_pid = pid;
            *out_proc = p;
            return 0;
        }
        if (kernel_copyout((intptr_t)p, &next, 8) != 0 || next == p) break;
        p = next;
    }
    return -2;
}

static int user_va_to_pa(uint64_t cr3_pa, uint64_t va, uint64_t *out_pa) {
    uint64_t table = cr3_pa & PAMASK;
    for (int lv = 0; lv < 4; lv++) {
        int sh = 39 - lv * 9;
        uint64_t idx = (va >> sh) & 0x1ffULL;
        uint64_t slot = g_dmap + (table & PAMASK) + idx * 8;
        uint64_t e = 0;
        if (kernel_copyout((intptr_t)slot, &e, 8) != 0) return -10;
        if (!(e & 1)) return -11;
        if (e & 0x80) {
            if (lv == 2) { *out_pa = (e & 0x000FFFFFFFE00000ULL) | (va & 0x1FFFFFULL); return 0; }   /* 2 MiB */
            if (lv == 1) { *out_pa = (e & 0x000FFFFFC0000000ULL) | (va & 0x3FFFFFFFULL); return 0; }   /* 1 GiB */
            return -12;
        }
        if (lv == 3) { *out_pa = (e & PAMASK) | (va & 0xFFFULL); return 0; }
        table = e;
    }
    return -13;
}

static int read_user_range(uint64_t cr3_pa, uint64_t va, uint8_t *buf, int len) {
    int off = 0;
    while (off < len) {
        uint64_t cur_va = va + (uint64_t)off;
        uint64_t page_end = (cur_va | 0xFFFULL) + 1ULL;
        int chunk = (int)(page_end - cur_va);
        uint64_t pa = 0;
        int rc;
        if (chunk > len - off) chunk = len - off;
        rc = user_va_to_pa(cr3_pa, cur_va, &pa);
        if (rc != 0) return rc;
        rc = kernel_copyout((intptr_t)(g_dmap + pa), buf + off, (size_t)chunk);
        if (rc != 0) return -20;
        off += chunk;
    }
    return 0;
}

static int walk_leaf(uint64_t cr3_pa, uint64_t va,
                     uint64_t *out_entry, uint64_t *out_slot, int *out_level) {
    uint64_t table = cr3_pa & PAMASK;
    for (int lv = 0; lv < 4; lv++) {
        int sh = 39 - lv * 9;
        uint64_t idx = (va >> sh) & 0x1ffULL;
        uint64_t slot = g_dmap + (table & PAMASK) + idx * 8;
        uint64_t e = 0;
        if (kernel_copyout((intptr_t)slot, &e, 8) != 0) return -10;
        if (!(e & 1)) return -11;
        if (e & 0x80) {
            if (lv != 1 && lv != 2) return -12;
            *out_entry = e; *out_slot = slot; *out_level = lv;
            return 0;
        }
        if (lv == 3) { *out_entry = e; *out_slot = slot; *out_level = lv; return 0; }
        table = e;
    }
    return -13;
}

static int restore_pte(const char *name, uint64_t slot, uint64_t orig) {
    uint64_t rb = 0;
    int rc = kernel_copyin(&orig, (intptr_t)slot, 8);
    int rrc = kernel_copyout((intptr_t)slot, &rb, 8);
    o_begin(); o_s(name); o_s(": pte_restore rc="); o_dec((uint64_t)(unsigned)rc);
    o_s(" ok="); o_dec((uint64_t)(rc == 0 && rrc == 0 && rb == orig)); o_end();
    if (rrc != 0 || rb != orig) return -1;
    return rc != 0 ? -1 : 0;
}

static int write_user_range(const char *name, uint64_t cr3_pa, uint64_t va,
                            const uint8_t *buf, int len) {
    int off = 0;
    while (off < len) {
        uint64_t cur_va = va + (uint64_t)off;
        uint64_t page_end = (cur_va | 0xFFFULL) + 1ULL;
        int chunk = (int)(page_end - cur_va);
        uint64_t entry = 0, slot = 0, orig_entry, pa = 0;
        int level = -1, toggled = 0, rc;
        uint8_t rb2[256];
        int rbrc, ok;

        if (chunk > len - off) chunk = len - off;
        if (chunk > (int)sizeof rb2) chunk = (int)sizeof rb2;
        rc = walk_leaf(cr3_pa, cur_va, &entry, &slot, &level);
        if (rc != 0) return rc;
        if (entry & 0x80) {
            if (level == 2) pa = (entry & 0x000FFFFFFFE00000ULL) | (cur_va & 0x1FFFFFULL);
            else if (level == 1) pa = (entry & 0x000FFFFFC0000000ULL) | (cur_va & 0x3FFFFFFFULL);
            else return -12;
        } else {
            pa = (entry & PAMASK) | (cur_va & 0xFFFULL);
        }

        orig_entry = entry;
        if (!(entry & PTE_RW)) {
            uint64_t rw_entry = entry | PTE_RW, rbk = 0;
            rc = kernel_copyin(&rw_entry, (intptr_t)slot, 8);
            o_begin(); o_s(name); o_s(": pte_set_rw va="); o_hex(cur_va);
            o_s(" rc="); o_dec((uint64_t)(unsigned)rc); o_end();
            if (rc != 0) return -40;
            if (kernel_copyout((intptr_t)slot, &rbk, 8) != 0 || !(rbk & PTE_RW)) {
                (void)restore_pte(name, slot, orig_entry);
                return -41;
            }
            toggled = 1;
        }

        rc = kernel_copyin(buf + off, (intptr_t)(g_dmap + pa), (size_t)chunk);
        memset(rb2, 0, sizeof rb2);
        rbrc = (rc == 0 && chunk <= (int)sizeof rb2)
                   ? kernel_copyout((intptr_t)(g_dmap + pa), rb2, (size_t)chunk) : -1;
        ok = (rc == 0 && rbrc == 0 && memcmp(rb2, buf + off, (size_t)chunk) == 0);
        if (toggled) {
            int rrc = restore_pte(name, slot, orig_entry);
            if (rrc != 0) return -52;
        }
        if (rc != 0) return -50;
        if (rbrc != 0) return -51;
        if (!ok) return -53;
        off += chunk;
    }
    return 0;
}

/* Write a kernel VA (mode table) through DMAP. No PTE RW toggle. */
static int write_kernel_entry(const char *name, uint64_t va, const uint8_t *buf, int len) {
    int off = 0;
    while (off < len) {
        uint64_t cur_va = va + (uint64_t)off;
        uint64_t page_end = (cur_va | 0xFFFULL) + 1ULL;
        int chunk = (int)(page_end - cur_va);
        uint64_t entry = 0, slot = 0, pa = 0;
        int level = -1, rc;
        uint8_t rb2[256];
        int rbrc, ok;

        if (chunk > len - off) chunk = len - off;
        if (chunk > (int)sizeof rb2) chunk = (int)sizeof rb2;
        rc = walk_leaf(g_kcr3, cur_va, &entry, &slot, &level);
        if (rc != 0) return rc;
        (void)slot;
        if (entry & 0x80) {
            if (level == 2) pa = (entry & 0x000FFFFFFFE00000ULL) | (cur_va & 0x1FFFFFULL);
            else if (level == 1) pa = (entry & 0x000FFFFFC0000000ULL) | (cur_va & 0x3FFFFFFFULL);
            else return -12;
        } else {
            pa = (entry & PAMASK) | (cur_va & 0xFFFULL);
        }

        rc = kernel_copyin(buf + off, (intptr_t)(g_dmap + pa), (size_t)chunk);
        memset(rb2, 0, sizeof rb2);
        rbrc = (rc == 0 && chunk <= (int)sizeof rb2)
                   ? kernel_copyout((intptr_t)(g_dmap + pa), rb2, (size_t)chunk) : -1;
        ok = (rc == 0 && rbrc == 0 && memcmp(rb2, buf + off, (size_t)chunk) == 0);
        if (rc != 0) {
            o_begin(); o_s(name); o_s(": k_dmap_write va="); o_hex(cur_va);
            o_s(" rc="); o_dec((uint64_t)(unsigned)rc); o_end();
            return -50;
        }
        if (rbrc != 0) return -51;
        if (!ok) return -53;
        off += chunk;
    }
    return 0;
}

static int read_kernel_entry(uint64_t va, uint8_t *buf, int len) {
    memset(buf, 0, (size_t)len);
    return kernel_copyout((intptr_t)va, buf, (size_t)len);
}

static int cfg_get(uint32_t *mode, uint32_t *pclk, float *refresh) {
    const struct fw_patch_profile *prof = patch_profile();
    uint8_t b[CFG_READ_LEN];
    uint64_t va;
    if (!prof) return -1;
    va = g_ktext + prof->perdisp_rva + prof->perdisp_cfg;
    if (kernel_copyout((intptr_t)va, b, sizeof b) != 0) return -1;
    *mode = rd32(b, 0x0C);
    *pclk = rd32(b, 0x10);
    *refresh = rdf32(b, 0x38);
    return 0;
}

static int cfg_geom(uint32_t *htot_m1, uint32_t *vtot_m1, uint32_t *hact, uint32_t *vact) {
    const struct fw_patch_profile *prof = patch_profile();
    uint8_t b[CFG_READ_LEN];
    uint64_t va;
    if (!prof) return -1;
    va = g_ktext + prof->perdisp_rva + prof->perdisp_cfg;
    if (kernel_copyout((intptr_t)va, b, sizeof b) != 0) return -1;
    *htot_m1 = rd32(b, 0x14);
    *vtot_m1 = rd32(b, 0x18);
    *hact = rd32(b, 0x1C);
    *vact = rd32(b, 0x20);
    return 0;
}

static int mode_to_enum_p(const struct fw_patch_profile *p, uint32_t mode) {
    if (!p || !p->mode_aliases) return -1;
    for (int i = 0; i < p->n_mode_aliases; i++)
        if (p->mode_aliases[i].mode == mode) return (int)p->mode_aliases[i].enum_id;
    return -1;
}

static int mode_to_enum(uint32_t mode) {
    return mode_to_enum_p(patch_profile(), mode);
}

static int res_for_mode(const struct fw_patch_profile *p, uint32_t mode, uint32_t *w, uint32_t *h) {
    int e = mode_to_enum_p(p, mode);
    int n = (int)(sizeof p->targets / sizeof p->targets[0]);
    if (!p || e < 0) return 0;
    for (int k = 0; k < N_TARGETS && k < n; k++)
        if ((int)p->targets[k].enum_id == e) { *w = g_targets[k].w; *h = g_targets[k].h; return 1; }
    return 0;
}
static void sleep_ms(int ms) {
    usleep((useconds_t)ms * 1000);
}


static int parse_u32(const char **p, uint32_t *out) {
    uint32_t v = 0;
    int n = 0;
    while (**p >= '0' && **p <= '9') { v = v * 10 + (uint32_t)(**p - '0'); (*p)++; n++; }
    if (!n) return -1;
    *out = v;
    return 0;
}

static int parse_float(const char **p, float *out) {
    uint32_t ip = 0, fr = 0, scale = 1;
    int n = 0;
    if (parse_u32(p, &ip) != 0) return -1;
    if (**p == '.') {
        (*p)++;
        while (**p >= '0' && **p <= '9' && scale < 1000000u) {
            fr = fr * 10 + (uint32_t)(**p - '0');
            scale *= 10;
            (*p)++;
            n++;
        }
        if (!n) return -1;
    }
    *out = (float)ip + (float)fr / (float)scale;
    return 0;
}

static int open_vo_handle(void) {
    static const int cands[][3] = { { 0xFF, 0, 0 }, { 0, 0, 0 } };
    for (size_t i = 0; i < sizeof cands / sizeof cands[0]; i++) {
        int h = sceVideoOutOpen(cands[i][0], cands[i][1], cands[i][2], 0);
        if (h >= 0 && h != (int)0xFFFFFFFF) return h;
    }
    return -1;
}

static int read_edid(struct edid_info *ei) {
    uint8_t blob[EDID_SIZE];
    int rc, handle = -1;

    memset(blob, 0, sizeof blob);
    rc = sceVideoOutGetHdmiRawEdid_(blob, EDID_SIZE);
    if (rc != 0) {
        handle = open_vo_handle();
        if (handle < 0) return -1;
        memset(blob, 0, sizeof blob);
        rc = sceVideoOutGetHdmiRawEdid_(blob, EDID_SIZE);
    }
    if (handle >= 0) sceVideoOutClose(handle);
    if (rc != 0) return -2;
    if (edid_parse(blob, sizeof blob, ei) != 0 || !ei->valid) return -3;
    return 0;
}

/* Stock 1080p/720p records store +0x00 in 10 kHz units; 1440p in kHz. */
static int p0_is_10khz(const uint8_t *e) {
    uint32_t p0 = rd32(e, 0x00), p54 = rd32(e, 0x54);
    uint32_t d1, d10, p0x10;
    if (!p0 || !p54) return 0;
    d1 = p0 > p54 ? p0 - p54 : p54 - p0;
    p0x10 = p0 * 10u;
    d10 = p0x10 > p54 ? p0x10 - p54 : p54 - p0x10;
    return d10 < d1;
}

static int entry_usable(const uint8_t *e) {
    uint32_t h0 = rd32(e, 0x08), h1 = rd32(e, 0x0C);
    uint32_t v0 = rd32(e, 0x1C), v1 = rd32(e, 0x20);
    if (h0 <= h1 || v0 <= v1) return 0;
    return h0 - h1 >= 320u && v0 - v1 >= 200u &&
           (rd32(e, 0x00) || rd32(e, 0x54) || rd32(e, 0x58));
}

static int mode_geom(const struct fw_patch_profile *p, uint32_t mode, uint32_t *w, uint32_t *h) {
    uint8_t e[ENTRY_MAX];
    if (!p || !p->entry_len || p->entry_len > ENTRY_MAX) return 0;
    if (mode && mode < p->mode_id_max &&
        read_kernel_entry(g_ktext + p->kernel_modetab_rva +
                          (uint64_t)mode * p->entry_len, e, (int)p->entry_len) == 0 &&
        entry_usable(e)) {
        *w = rd32(e, 0x08) - rd32(e, 0x0C);
        *h = rd32(e, 0x1C) - rd32(e, 0x20);
        return 1;
    }
    return res_for_mode(p, mode, w, h);
}

static int target_source(const target_t *t, uint8_t *ent, uint32_t *used) {
    const struct fw_patch_profile *prof = patch_profile();
    uint32_t ids[2];
    if (!prof || prof->entry_len == 0 || prof->entry_len > ENTRY_MAX) return -1;
    if (t->blob) {
        memcpy(ent, t->blob, prof->entry_len);
        *used = 0;
        return 0;
    }
    ids[0] = t->src_id;
    ids[1] = t->src_id2;
    for (int k = 0; k < 2; k++) {
        if (!ids[k]) continue;
        if (read_kernel_entry(g_ktext + prof->kernel_modetab_rva +
                              (uint64_t)ids[k] * prof->entry_len,
                              ent, (int)prof->entry_len) != 0) continue;
        if (!entry_usable(ent)) continue;
        if (!t->custom &&
            (rd32(ent, 0x08) - rd32(ent, 0x0C) != t->w ||
             rd32(ent, 0x1C) - rd32(ent, 0x20) != t->h)) continue;
        *used = ids[k];
        return 0;
    }
    return -1;
}
