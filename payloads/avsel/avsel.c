/* avsel: timing engine. Writes the target record into both mode tables
 * (kernel ktext+0x13AFD70 and AvControl 0x4DA730), then re-applies through
 * RegMgr VIDEOOUT/mode. */
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>
#include <ps5/kernel.h>
#include <ps5/klog.h>

#include "edid.h"

extern int sceRegMgrSetInt(int reg_id, int value);
extern int sceRegMgrGetInt(int reg_id, int *value);
extern int sceVideoOutOpen(int userId, int busType, int index, const void *param);
extern int sceVideoOutClose(int handle);
extern int sceVideoOutGetHdmiRawEdid_(void *buf, unsigned long size);
extern int rename(const char *oldpath, const char *newpath);

#define LOG_PATH       "/data/avsel.log"
#define CONF_PATH      "/data/avconf.txt"
#define CONF_TMP       "/data/avconf.tmp"
#define EDID_SIZE      0x201

#define KERNEL_MODETAB 0x13AFD70ULL
#define AV_MODETAB     0x4DA730ULL
#define ENTRY_LEN      0x98
#define PERDISP_RVA    0x1A6DDB0ULL
#define PERDISP_CFG    0x54ULL
#define CFG_LEN        0x54

#define REG_VIDEOOUT   0x0A030000
#define MODE_1080P     0x08u
#define MODE_720P      0x02u
#define MODE_1440P     0x43u

#define ENUM_1440      6
#define ENUM_1080      0
#define ENUM_720       2

#define POLL_MS        200
#define OTHER_POLLS    30
#define APPLY_POLLS    75
#define ROLLBACK_POLLS 50

#define VMSPACE_VM_PMAP 0x1D8ULL
#define PMAP_PM_PML4    0x20ULL
#define PMAP_PM_CR3     0x28ULL
#define PAMASK          0x000FFFFFFFFFF000ULL
#define PTE_RW          0x0000000000000002ULL

/* ---- targets (v1) ---- */
typedef struct {
    uint32_t w, h;
    float f;
    uint32_t slot;      /* DCE mode-id the system uses for this resolution */
    uint32_t src_id;    /* stock id in the kernel table (used when blob == NULL) */
    const uint8_t *blob;/* embedded 0x98 record, copied byte-for-byte */
    int enum_target;
    uint32_t src_id2;   /* fallback source id (0 = none) */
    int force_implied;  /* target is out of EDID range by design */
    int synth;          /* rewrite pclk fields for a synthesized refresh */
    int cvt_rb;         /* generate full VESA CVT-RB timing (h/v blanking too) */
    int cvt_time;       /* keep the 60 Hz vertical blank TIME, grow vtot */
} target_t;

static const target_t g_targets[] = {
    /* Internal synth bases only (no user-facing frequency whitelist). */
    { 2560, 1440, 0.0f, 0x43, 0x43, 0, ENUM_1440, 0, 0, 1, 0, 0 },
    { 1920, 1080, 0.0f, 0x08, 0x2e, 0, ENUM_1080, 0, 0, 1, 0, 0 },
    { 1280,  720, 0.0f, 0x02, 0x2c, 0, ENUM_720,  0, 0, 1, 0, 0 },
};
#define N_TARGETS (int)(sizeof g_targets / sizeof g_targets[0])

static int g_log = -1;
static uint64_t g_ktext, g_dmap, g_kcr3, g_ucr3;

/* ---- manual log (no stdio) ---- */
typedef struct { char b[1200]; size_t n; } lb_t;
static lb_t g_lb;

static void lb_init(lb_t *l) { l->n = 0; }
static void lb_ch(lb_t *l, char c) { if (l->n + 1 < sizeof l->b) l->b[l->n++] = c; }
static void lb_s(lb_t *l, const char *s) { while (*s) lb_ch(l, *s++); }
static void lb_hex2(lb_t *l, unsigned v) {
    static const char hx[] = "0123456789abcdef";
    lb_ch(l, hx[(v >> 4) & 0xf]);
    lb_ch(l, hx[v & 0xf]);
}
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
static void lb_f6(lb_t *l, float f) {
    uint32_t ip, fr;
    char t[6];
    if (f < 0.0f) { lb_ch(l, '-'); f = -f; }
    ip = (uint32_t)f;
    fr = (uint32_t)((f - (float)ip) * 1000000.0f + 0.5f);
    if (fr >= 1000000u) { ip++; fr -= 1000000u; }
    lb_dec(l, ip);
    lb_ch(l, '.');
    for (int i = 5; i >= 0; i--) { t[i] = (char)('0' + fr % 10); fr /= 10; }
    for (int i = 0; i < 6; i++) lb_ch(l, t[i]);
}
static void lb_bytes(lb_t *l, const uint8_t *b, int n) {
    for (int i = 0; i < n; i++) {
        if (i) lb_ch(l, ' ');
        lb_hex2(l, b[i]);
    }
}

static void o_begin(void) { lb_init(&g_lb); }
static void o_s(const char *s) { lb_s(&g_lb, s); }
static void o_hex(uint64_t v) { lb_hex(&g_lb, v); }
static void o_dec(uint64_t v) { lb_dec(&g_lb, v); }
static void o_f6(float f) { lb_f6(&g_lb, f); }
static void o_bytes(const uint8_t *b, int n) { lb_bytes(&g_lb, b, n); }
static void o_end(void) {
    g_lb.b[g_lb.n] = '\0';
    klog_puts(g_lb.b);
    if (g_log >= 0) {
        (void)write(g_log, g_lb.b, g_lb.n);
        (void)write(g_log, "\n", 1);
        fsync(g_log);
    }
}

/* ---- misc ---- */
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

static uint32_t proc_name_off(void) {
    uint32_t fw = kernel_get_fw_version() & 0xffff0000u;
    if (fw >= 0x12000000u) return 0x5E4u;
    if (fw >= 0x10000000u) return 0x5DCu;
    if (fw >= 0x7000000u)  return 0x5D4u;
    if (fw >= 0x6000000u)  return 0x5C4u;
    return 0x59Cu;
}

static int discover_dmap(uint64_t *out_dmap, uint64_t *out_cr3) {
    uint64_t proc0 = (uint64_t)kernel_get_proc(0);
    uint64_t vmspace = 0, pmap = 0, pml4 = 0, cr3 = 0;
    if (!proc0) return -1;
    if (kernel_copyout((intptr_t)(proc0 + KERNEL_OFFSET_PROC_P_VMSPACE), &vmspace, 8) != 0 || !vmspace) return -2;
    if (kernel_copyout((intptr_t)(vmspace + VMSPACE_VM_PMAP), &pmap, 8) != 0 || !pmap) return -3;
    if (kernel_copyout((intptr_t)(pmap + PMAP_PM_PML4), &pml4, 8) != 0) return -4;
    if (kernel_copyout((intptr_t)(pmap + PMAP_PM_CR3), &cr3, 8) != 0) return -5;
    *out_dmap = pml4 - cr3;
    *out_cr3 = cr3;
    return 0;
}

static int proc_cr3(uint64_t proc, uint64_t *out_cr3) {
    uint64_t vmspace = 0, pmap = 0, cr3 = 0;
    if (!proc) return -1;
    if (kernel_copyout((intptr_t)(proc + KERNEL_OFFSET_PROC_P_VMSPACE), &vmspace, 8) != 0 || !vmspace) return -2;
    if (kernel_copyout((intptr_t)(vmspace + VMSPACE_VM_PMAP), &pmap, 8) != 0 || !pmap) return -3;
    if (kernel_copyout((intptr_t)(pmap + PMAP_PM_CR3), &cr3, 8) != 0 || !cr3) return -4;
    *out_cr3 = cr3;
    return 0;
}

static int find_avcontrol(pid_t *out_pid, uint64_t *out_proc) {
    uint32_t noff = proc_name_off();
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
            if (lv == 2) { *out_pa = (e & 0x000FFFFFC0000000ULL) | (va & 0x3FFFFFFFULL); return 0; }
            if (lv == 1) { *out_pa = (e & 0x000FFFFFFFE00000ULL) | (va & 0x1FFFFFULL); return 0; }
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
        rc = walk_leaf(cr3_pa, cur_va, &entry, &slot, &level);
        if (rc != 0) return rc;
        if (entry & 0x80) {
            if (level == 2) pa = (entry & 0x000FFFFFC0000000ULL) | (cur_va & 0x3FFFFFFFULL);
            else if (level == 1) pa = (entry & 0x000FFFFFFFE00000ULL) | (cur_va & 0x1FFFFFULL);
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
        rc = walk_leaf(g_kcr3, cur_va, &entry, &slot, &level);
        if (rc != 0) return rc;
        (void)slot;
        if (entry & 0x80) {
            if (level == 2) pa = (entry & 0x000FFFFFC0000000ULL) | (cur_va & 0x3FFFFFFFULL);
            else if (level == 1) pa = (entry & 0x000FFFFFFFE00000ULL) | (cur_va & 0x1FFFFFULL);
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

/* ---- per-display cfg ---- */
static int cfg_get(uint32_t *mode, uint32_t *pclk, float *refresh) {
    uint8_t b[CFG_LEN];
    uint64_t va = g_ktext + PERDISP_RVA + PERDISP_CFG;
    if (kernel_copyout((intptr_t)va, b, sizeof b) != 0) return -1;
    *mode = rd32(b, 0x0C);
    *pclk = rd32(b, 0x10);
    *refresh = rdf32(b, 0x38);
    return 0;
}

static int mode_to_enum(uint32_t mode) {
    if (mode == 0x43u || mode == 0x44u) return ENUM_1440;
    if (mode == 0x08u || mode == 0x09u) return ENUM_1080;
    if (mode == 0x02u) return ENUM_720;
    return -1;
}

static void sleep_ms(int ms) {
    usleep((useconds_t)ms * 1000);
}

/* ---- config file ---- */
typedef struct {
    target_t tv;
    const target_t *t;
    int force;
    int rb;
    int cvt;
    int ok;
} conf_t;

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

static conf_t conf_parse_line(const char *raw) {
    conf_t c;
    const char *p = raw;
    uint32_t w = 0, h = 0;
    float f = 0.0f;
    int force = 0, rb = 0, cvt = 0;

    memset(&c, 0, sizeof c);
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '#' || *p == '\0') {
        o_begin(); o_s("conf: empty/comment"); o_end();
        return c;
    }
    if (parse_u32(&p, &w) != 0 || (*p != 'x' && *p != 'X')) goto bad;
    p++;
    if (parse_u32(&p, &h) != 0 || *p != '@') goto bad;
    p++;
    if (parse_float(&p, &f) != 0) goto bad;
    for (;;) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        if (starts_with(p, "force")) { force = 1; p += 5; }
        else if (starts_with(p, "rb")) { rb = 1; p += 2; }
        else if (starts_with(p, "cvt")) { cvt = 1; p += 3; }
        else goto bad;
    }

    o_begin(); o_s("conf: "); o_dec(w); o_s("x"); o_dec(h); o_s("@"); o_f6(f);
    o_s(" force="); o_dec((uint64_t)force); o_s(" rb="); o_dec((uint64_t)rb);
    o_s(" cvt="); o_dec((uint64_t)cvt); o_end();
    for (int k = 0; k < N_TARGETS; k++) {
        const target_t *t = &g_targets[k];
        float d = f - t->f;
        if (d < 0.0f) d = -d;
        if (t->cvt_rb == rb && t->cvt_time == cvt && t->w == w && t->h == h && d < 0.02f) {
            c.tv = *t; c.t = &c.tv; c.force = force; c.rb = rb; c.cvt = cvt; c.ok = 1;
            return c;
        }
    }
    if (f > 0.0f && f <= 500.0f) {
        for (int k = 0; k < N_TARGETS; k++) {
            const target_t *t = &g_targets[k];
            if (t->w != w || t->h != h || t->blob || !t->src_id) continue;
            c.tv = *t; c.tv.f = f; c.tv.force_implied = 0;
            c.tv.cvt_rb = rb; c.tv.cvt_time = cvt;
            c.t = &c.tv; c.force = force; c.rb = rb; c.cvt = cvt; c.ok = 1;
            return c;
        }
    }
    o_begin(); o_s("conf: no base for resolution"); o_end();
    return c;

bad:
    o_begin(); o_s("conf: bad line"); o_end();
    return c;
}

static conf_t conf_load(void) {
#ifdef SELECT_SPEC
    o_begin(); o_s("conf: build-time spec="); o_s(SELECT_SPEC); o_end();
    return conf_parse_line(SELECT_SPEC);
#else
    conf_t c;
    char buf[256];
    int fd, n, i;

    memset(&c, 0, sizeof c);
    fd = open(CONF_PATH, O_RDONLY);
    if (fd < 0) { o_begin(); o_s("conf: missing"); o_end(); return c; }
    n = (int)read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) { o_begin(); o_s("conf: empty"); o_end(); return c; }
    buf[n] = '\0';
    for (i = 0; i < n; i++) if (buf[i] == '\r' || buf[i] == '\n') buf[i] = '\0';
    return conf_parse_line(buf);
#endif
}

#if !defined(SELECT_SPEC) || defined(SAVE_CONF_ON_PASS)
static void conf_save(const target_t *t, int force) {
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
    lb_ch(&l, '\n');
    memcpy(tmp, l.b, l.n);

    fd = open(CONF_TMP, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) { o_begin(); o_s("conf_save: open tmp failed"); o_end(); return; }
    if (write(fd, tmp, l.n) != (ssize_t)l.n) {
        close(fd);
        o_begin(); o_s("conf_save: write failed"); o_end();
        return;
    }
    fsync(fd);
    close(fd);
    if (rename(CONF_TMP, CONF_PATH) != 0) {
        o_begin(); o_s("conf_save: rename failed"); o_end();
        return;
    }
    o_begin(); o_s("conf_save: "); o_s(tmp); o_end();
}

#endif

/* ---- EDID ---- */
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

/* Base entry for a target: verified template or a stock id from the kernel table. */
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
    uint32_t hact = rd32(e, 0x08) - rd32(e, 0x0C);
    uint32_t vact = rd32(e, 0x1C) - rd32(e, 0x20);
    return hact >= 320 && vact >= 200 &&
           (rd32(e, 0x00) || rd32(e, 0x54) || rd32(e, 0x58));
}

/* Copy the source record; fall back to src_id2 when the primary id is empty. */
static int target_source(const target_t *t, uint8_t *ent, uint32_t *used) {
    uint32_t ids[2];
    if (t->blob) {
        memcpy(ent, t->blob, ENTRY_LEN);
        *used = 0;
        return 0;
    }
    ids[0] = t->src_id;
    ids[1] = t->src_id2;
    for (int k = 0; k < 2; k++) {
        if (!ids[k]) continue;
        if (read_kernel_entry(g_ktext + KERNEL_MODETAB + (uint64_t)ids[k] * ENTRY_LEN,
                              ent, ENTRY_LEN) != 0) continue;
        if (!entry_usable(ent)) continue;
        *used = ids[k];
        return 0;
    }
    return -1;
}

int main(void) {
    struct edid_info ei;
    conf_t conf;
    const target_t *t;
    uint8_t src[ENTRY_LEN], ent[ENTRY_LEN];
    uint8_t bak_k[ENTRY_LEN], bak_a[ENTRY_LEN], got[ENTRY_LEN];
    uint64_t kslot_va, aslot_va;
    uint32_t htot, vtot, tmds_check;
    uint32_t src_p0 = 0, src_p54 = 0, src_p58 = 0, used_src = 0;
    uint32_t last_mode = 0, last_pclk = 0;
    float last_refresh = 0.0f;
    uint32_t cur_mode = 0, cur_pclk = 0;
    float cur_refresh = 0.0f;
    int enum_prev, enum_other, rc, set_rc, pass = 0, forced = 0;
    int other_changed = 0, retried = 0;
    int hact, vact;

    kernel_set_ucred_authid(getpid(), 0x4801000000000013ULL);
    kernel_set_proc_rootdir(getpid(), kernel_get_root_vnode());

    g_log = open(LOG_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (g_log < 0) klog_puts("avsel: open log failed\n");

    g_ktext = (uint64_t)KERNEL_ADDRESS_TEXT_BASE;
    o_begin(); o_s("avsel v1 start ktext="); o_hex(g_ktext); o_end();

    if (discover_dmap(&g_dmap, &g_kcr3) != 0) {
        o_begin(); o_s("RESULT FAIL reason=dmap"); o_end();
        if (g_log >= 0) close(g_log);
        return 1;
    }
    rc = cfg_get(&cur_mode, &cur_pclk, &cur_refresh);
    if (rc != 0) {
        o_begin(); o_s("RESULT FAIL reason=cfg-read"); o_end();
        if (g_log >= 0) close(g_log);
        return 1;
    }
    o_begin(); o_s("start cfg mode="); o_hex(cur_mode); o_s(" pclk="); o_dec(cur_pclk);
    o_s(" refresh="); o_f6(cur_refresh); o_end();
    enum_prev = mode_to_enum(cur_mode);
    if (enum_prev < 0) {
        o_begin(); o_s("RESULT FAIL reason=unknown-mode mode="); o_hex(cur_mode); o_end();
        if (g_log >= 0) close(g_log);
        return 1;
    }

    if (read_edid(&ei) != 0) {
        o_begin(); o_s("RESULT FAIL reason=edid"); o_end();
        if (g_log >= 0) close(g_log);
        return 1;
    }
    o_begin(); o_s("EDID name="); o_s(ei.name); o_s(" max_tmds="); o_dec(ei.max_tmds_mhz);
    o_s(" range=v"); o_dec(ei.range_min_v); o_s(".."); o_dec(ei.range_max_v);
    o_s(" h"); o_dec(ei.range_min_h); o_s(".."); o_dec(ei.range_max_h); o_end();
    if (!ei.valid || !ei.max_tmds_mhz) {
        o_begin(); o_s("RESULT FAIL reason=edid-tmds"); o_end();
        if (g_log >= 0) close(g_log);
        return 1;
    }

    conf = conf_load();
    if (!conf.ok) {
        o_begin(); o_s("RESULT FAIL reason=unsupported"); o_end();
        if (g_log >= 0) close(g_log);
        return 1;
    }
    t = conf.t;
    forced = conf.force || t->force_implied;
    o_begin(); o_s("target: "); o_dec(t->w); o_s("x"); o_dec(t->h); o_s("@");
    o_f6(t->f); o_s(" slot="); o_hex(t->slot); o_s(" src="); o_hex(t->src_id);
    o_s(" enum="); o_dec((uint64_t)t->enum_target); o_end();

    if (target_source(t, src, &used_src) != 0) {
        o_begin(); o_s("RESULT FAIL reason=source-read id="); o_hex(t->src_id); o_end();
        if (g_log >= 0) close(g_log);
        return 1;
    }
    hact = (int)rd32(src, 0x08) - (int)rd32(src, 0x0C);
    vact = (int)rd32(src, 0x1C) - (int)rd32(src, 0x20);
    htot = rd32(src, 0x04) + 1;
    vtot = rd32(src, 0x18) + 1;
    if (t->cvt_rb) {
        htot = t->w + 160u;   /* CVT-RB: hblank 160 = 48+32+80 */
        vtot = t->h + 23u;    /* CVT-RB: vblank  23 = 9+8+6   */
    } else if (t->cvt_time) {
        /* Keep the 60 Hz vertical blank TIME: vtot = vactive/(1 - t60*F). */
        uint32_t vtot_base = rd32(src, 0x18) + 1;
        uint32_t vact_base = rd32(src, 0x1C) - rd32(src, 0x20);
        double t60, den, v;
        t60 = (double)(vtot_base - vact_base) / (60.0 * (double)vtot_base);
        den = 1.0 - t60 * (double)t->f;
        v = (double)t->h / den;
        vtot = (uint32_t)v;
        if ((double)vtot < v) vtot++;
        o_begin(); o_s("generated: cvt vblank_us="); o_f6((float)(t60 * 1000000.0));
        o_s(" vtot="); o_dec(vtot); o_end();
    }
    if (hact != (int)t->w || vact != (int)t->h || !htot || !vtot) {
        o_begin(); o_s("RESULT FAIL reason=bad-source hact="); o_dec((uint64_t)(unsigned)hact);
        o_s(" vact="); o_dec((uint64_t)(unsigned)vact);
        o_s(" htot="); o_dec(htot); o_s(" vtot="); o_dec(vtot); o_end();
        if (g_log >= 0) close(g_log);
        return 1;
    }
    tmds_check = (uint32_t)((double)htot * (double)vtot * (double)t->f / 1000.0 + 0.5);
    if ((t->cvt_rb || t->cvt_time) && tmds_check > 340000u) {
        o_begin(); o_s("WARN budget pclk="); o_dec(tmds_check);
        o_s(" > 340000 (not rejected)"); o_end();
    }

    src_p0 = rd32(src, 0x00);
    src_p54 = rd32(src, 0x54);
    src_p58 = rd32(src, 0x58);
    o_begin(); o_s("source: id=");
    if (used_src) o_hex(used_src); else o_s("embedded");
    o_s(" p0="); o_dec(src_p0);
    o_s(" p54="); o_dec(src_p54); o_s(" p58="); o_dec(src_p58);
    o_s(" htot="); o_dec(htot); o_s(" vtot="); o_dec(vtot);
    o_s(" refresh="); o_f6(rdf32(src, 0x2C)); o_end();
    if (t->synth) {
        o_begin(); o_s("source: base="); o_hex(used_src); o_s("(live) htot=");
        o_dec(htot); o_s(" vtot="); o_dec(vtot); o_end();
    }
    o_begin(); o_s("validate: tmds_check="); o_dec(tmds_check);
    o_s(" tmds_mhz="); o_dec(ei.max_tmds_mhz);
    o_s(" forced="); o_dec((uint64_t)forced); o_end();
    {
        uint32_t tk = ei.max_tmds_mhz * 1000u;
        uint64_t r10 = tk ? (((uint64_t)tmds_check * 1000u + tk / 2u) / tk) : 0;
        o_begin(); o_s("budget: tmds="); o_dec(tk); o_s(" pclk="); o_dec(tmds_check);
        o_s(" ratio="); o_dec(r10 / 10u); o_s("."); o_dec(r10 % 10u); o_s("%"); o_end();
    }
    if (tmds_check > ei.max_tmds_mhz * 1000u) {
        if (!forced) {
            o_begin(); o_s("RESULT FAIL reason=tmds"); o_end();
            if (g_log >= 0) close(g_log);
            return 1;
        }
        o_begin(); o_s("tmds exceeded but forced: "); o_dec(tmds_check);
        o_s(" > "); o_dec((uint64_t)ei.max_tmds_mhz * 1000u); o_end();
    }
    if (!(t->f >= (float)ei.range_min_v && t->f <= (float)ei.range_max_v)) {
        if (!forced) {
            o_begin(); o_s("RESULT FAIL reason=not-advertised refresh="); o_f6(t->f);
            o_s(" range="); o_dec(ei.range_min_v); o_s(".."); o_dec(ei.range_max_v); o_end();
            if (g_log >= 0) close(g_log);
            return 1;
        }
        o_begin(); o_s("not advertised, forced refresh="); o_f6(t->f); o_end();
    }

    {
        pid_t pid = 0;
        uint64_t proc = 0;
        if (find_avcontrol(&pid, &proc) != 0 || proc_cr3(proc, &g_ucr3) != 0) {
            o_begin(); o_s("RESULT FAIL reason=avcontrol"); o_end();
            if (g_log >= 0) close(g_log);
            return 1;
        }
        o_begin(); o_s("avcontrol pid="); o_dec((uint64_t)(uint32_t)pid);
        o_s(" cr3="); o_hex(g_ucr3); o_end();
    }

    kslot_va = g_ktext + KERNEL_MODETAB + (uint64_t)t->slot * ENTRY_LEN;
    aslot_va = AV_MODETAB + (uint64_t)t->slot * ENTRY_LEN;

    if (read_kernel_entry(kslot_va, bak_k, ENTRY_LEN) != 0 ||
        read_user_range(g_ucr3, aslot_va, bak_a, ENTRY_LEN) != 0) {
        o_begin(); o_s("RESULT FAIL reason=backup-read"); o_end();
        if (g_log >= 0) close(g_log);
        return 1;
    }
    o_begin(); o_s("backup kernel="); o_bytes(bak_k, ENTRY_LEN); o_end();
    o_begin(); o_s("backup av="); o_bytes(bak_a, ENTRY_LEN); o_end();

    memcpy(ent, src, ENTRY_LEN);
    if (t->synth) {
        /* Synthesized refresh: keep the source geometry, write honest pclk in
         * the source's own +0x00 scale, +0x54 in kHz and +0x58 in 100 Hz. */
        uint32_t p54 = tmds_check;              /* htotal*vtotal*F / 1000 */
        uint32_t p58 = p54 * 10u;
        int unit10 = p0_is_10khz(src);
        uint32_t p0 = unit10 ? p54 / 10u : p54;
        if (t->cvt_rb) {
            /* Identified 0x98 fields: +0x04 htot-1, +0x08 hactive+hback+hsync,
             * +0x0C hback+hsync, +0x14 hsync, +0x18 vtot-1,
             * +0x1C vactive+vback+vsync, +0x20 vback+vsync, +0x28 vsync. */
            wr32(ent, 0x04, htot - 1u);
            wr32(ent, 0x08, t->w + 80u + 32u);
            wr32(ent, 0x0C, 80u + 32u);
            wr32(ent, 0x14, 32u);
            wr32(ent, 0x18, vtot - 1u);
            wr32(ent, 0x1C, t->h + 6u + 8u);
            wr32(ent, 0x20, 6u + 8u);
            wr32(ent, 0x28, 8u);
            o_begin(); o_s("generated: cvt-rb htot="); o_dec(htot);
            o_s(" vtot="); o_dec(vtot); o_s(" hf=48 hs=32 hb=80 vf=9 vs=8 vb=6");
            o_end();
        } else if (t->cvt_time) {
            /* Same blanks as the base record; only vtot/vfront grow. */
            uint32_t hb_hs = rd32(src, 0x0C);
            uint32_t hs = rd32(src, 0x14);
            uint32_t vb_vs = rd32(src, 0x20);
            uint32_t vs = rd32(src, 0x28);
            uint32_t hf = htot - rd32(src, 0x08);
            wr32(ent, 0x04, htot - 1u);
            wr32(ent, 0x08, htot - hf);
            wr32(ent, 0x0C, hb_hs);
            wr32(ent, 0x14, hs);
            wr32(ent, 0x18, vtot - 1u);
            wr32(ent, 0x1C, t->h + vb_vs);
            wr32(ent, 0x20, vb_vs);
            wr32(ent, 0x28, vs);
            o_begin(); o_s("generated: cvt htot="); o_dec(htot);
            o_s(" vtot="); o_dec(vtot); o_s(" hf="); o_dec(hf);
            o_s(" hs="); o_dec(hs); o_s(" hb="); o_dec(hb_hs - hs);
            o_s(" vs="); o_dec(vs); o_s(" vback+vsync="); o_dec(vb_vs); o_end();
        }
        /* v_fp_total: stock entries hold 0; check_otg_msa_override needs it
         * clean, and the source slot may still carry a stale value. */
        wr32(ent, 0x44, 0);
        wr32(ent, 0x00, p0);
        wr32(ent, 0x54, p54);
        wr32(ent, 0x58, p58);
        wrf32(ent, 0x2C, t->f);
        /* +0x50 flag50: 1 iff refresh has a fractional part (stock tables). */
        wr32(ent, 0x50, t->f != (float)(uint32_t)t->f ? 1u : 0u);
        src_p0 = p0;
        src_p54 = p54;
        src_p58 = p58;
        o_begin(); o_s("synthesized: from="); o_hex(used_src);
        o_s(" htot="); o_dec(htot); o_s(" vtot="); o_dec(vtot);
        o_s(" p0_unit="); o_s(unit10 ? "10kHz" : "kHz");
        o_s(" p0="); o_dec(p0); o_s(" p54="); o_dec(p54); o_s(" p58="); o_dec(p58);
        o_s(" refresh="); o_f6(t->f); o_end();
    } else {
        /* Stock copy: pclk fields are copied as-is; only +0x2C may be adjusted. */
        float sf = rdf32(src, 0x2C);
        float d = sf - t->f;
        int rewritten = 0;
        if (d < 0.0f) d = -d;
        if (d > 0.001f) { wrf32(ent, 0x2C, t->f); rewritten = 1; }
        o_begin(); o_s("entry: copied source byte-for-byte, +0x2C rewritten=");
        o_dec((uint64_t)rewritten); o_s(" src_refresh="); o_f6(sf);
        o_s(" target_refresh="); o_f6(t->f); o_end();
    }
    o_begin(); o_s("new entry="); o_bytes(ent, ENTRY_LEN); o_end();
    o_begin(); o_s("expect: p0="); o_dec(src_p0); o_s(" p54="); o_dec(src_p54);
    o_s(" p58="); o_dec(src_p58); o_s(" (any match ok), refresh="); o_f6(t->f); o_end();

    rc = write_kernel_entry("kernel", kslot_va, ent, ENTRY_LEN);
    if (rc != 0) {
        (void)write_kernel_entry("kernel_undo", kslot_va, bak_k, ENTRY_LEN);
        o_begin(); o_s("RESULT FAIL reason=write-kernel rc="); o_dec((uint64_t)(unsigned)rc); o_end();
        if (g_log >= 0) close(g_log);
        return 1;
    }
    rc = write_user_range("av", g_ucr3, aslot_va, ent, ENTRY_LEN);
    if (rc != 0) {
        (void)write_kernel_entry("kernel_undo", kslot_va, bak_k, ENTRY_LEN);
        o_begin(); o_s("RESULT FAIL reason=write-av rc="); o_dec((uint64_t)(unsigned)rc); o_end();
        if (g_log >= 0) close(g_log);
        return 1;
    }

    memset(got, 0, sizeof got);
    if (read_kernel_entry(kslot_va, got, ENTRY_LEN) != 0 || memcmp(got, ent, ENTRY_LEN) != 0) {
        (void)write_kernel_entry("kernel_undo", kslot_va, bak_k, ENTRY_LEN);
        (void)write_user_range("av_undo", g_ucr3, aslot_va, bak_a, ENTRY_LEN);
        o_begin(); o_s("RESULT FAIL reason=verify-kernel"); o_end();
        if (g_log >= 0) close(g_log);
        return 1;
    }
    memset(got, 0, sizeof got);
    if (read_user_range(g_ucr3, aslot_va, got, ENTRY_LEN) != 0 || memcmp(got, ent, ENTRY_LEN) != 0) {
        (void)write_kernel_entry("kernel_undo", kslot_va, bak_k, ENTRY_LEN);
        (void)write_user_range("av_undo", g_ucr3, aslot_va, bak_a, ENTRY_LEN);
        o_begin(); o_s("RESULT FAIL reason=verify-av"); o_end();
        if (g_log >= 0) close(g_log);
        return 1;
    }
    o_begin(); o_s("write: ok, readback ok (both tables)"); o_end();

    enum_other = (t->enum_target == ENUM_1440) ? ENUM_1080 : ENUM_1440;
    set_rc = sceRegMgrSetInt(REG_VIDEOOUT, enum_other);
    o_begin(); o_s("reapply: set_other="); o_dec((uint64_t)enum_other);
    o_s(" rc="); o_dec((uint64_t)(unsigned)set_rc); o_end();
    if (enum_other != enum_prev) {
        for (int i = 1; i <= OTHER_POLLS; i++) {
            uint32_t m, p;
            float r;
            sleep_ms(POLL_MS);
            if (cfg_get(&m, &p, &r) != 0) break;
            if (m != cur_mode) {
                other_changed = 1;
                o_begin(); o_s("reapply: other i="); o_dec((uint64_t)i);
                o_s(" mode="); o_hex(m); o_end();
                break;
            }
        }
        if (other_changed) {
            o_begin(); o_s("settle 1200ms (AvControl still applying)"); o_end();
            sleep_ms(1200);
        }
    } else {
        o_begin(); o_s("reapply: other skipped (same as current enum)"); o_end();
    }

    set_rc = sceRegMgrSetInt(REG_VIDEOOUT, t->enum_target);
    o_begin(); o_s("reapply: set_target="); o_dec((uint64_t)t->enum_target);
    o_s(" rc="); o_dec((uint64_t)(unsigned)set_rc); o_end();

    for (int i = 1; i <= APPLY_POLLS; i++) {
        uint32_t m, p;
        float r, fd;
        int32_t d0, d54, d58;
        sleep_ms(POLL_MS);
        if (cfg_get(&m, &p, &r) != 0) break;
        last_mode = m;
        last_pclk = p;
        last_refresh = r;
        if (i == 1 || i % 10 == 0)
            { o_begin(); o_s("reapply: poll i="); o_dec((uint64_t)i);
              o_s(" mode="); o_hex(m); o_s(" pclk="); o_dec(p);
              o_s(" refresh="); o_f6(r); o_end(); }
        d0 = (int32_t)p - (int32_t)src_p0; if (d0 < 0) d0 = -d0;
        d54 = (int32_t)p - (int32_t)src_p54; if (d54 < 0) d54 = -d54;
        d58 = (int32_t)p - (int32_t)(src_p58 / 100u); if (d58 < 0) d58 = -d58;
        fd = r - t->f; if (fd < 0.0f) fd = -fd;
        /* cfg.pclk inherits the source scale (10 kHz for 1080p/720p, kHz for
         * the 1440p patch), so any of p0/p54/p58/100 is accepted. */
        if (m == t->slot && (d0 <= 1 || d54 <= 1 || d58 <= 1) && fd <= 0.05f) {
            pass = 1;
            o_begin(); o_s("reapply: reached i="); o_dec((uint64_t)i);
            o_s(" mode="); o_hex(m); o_s(" pclk="); o_dec(p);
            o_s(" refresh="); o_f6(r); o_end();
            break;
        }
        if (i == 25 && !retried) {
            retried = 1;
            set_rc = sceRegMgrSetInt(REG_VIDEOOUT, t->enum_target);
            o_begin(); o_s("retry set_target="); o_dec((uint64_t)t->enum_target);
            o_s(" rc="); o_dec((uint64_t)(unsigned)set_rc); o_end();
        }
    }

    if (pass) {
        o_begin(); o_s("RESULT PASS mode="); o_hex(last_mode); o_s(" pclk="); o_dec(last_pclk);
        o_s(" refresh="); o_f6(last_refresh); o_s(" target="); o_dec(t->w); o_s("x");
        o_dec(t->h); o_s("@"); o_f6(t->f); o_end();
#if !defined(SELECT_SPEC)
        conf_save(t, forced);
#elif defined(SAVE_CONF_ON_PASS)
        /* Keep the force token: targets above the EDID v-range (e.g. 119.88)
         * would otherwise be rejected by the next plain avsel run. */
        conf_save(t, forced);
#else
        o_begin(); o_s("conf_save: skipped (build-time spec, no file write)"); o_end();
#endif
        if (g_log >= 0) close(g_log);
        return 0;
    }

    o_begin(); o_s("rollback: restoring backup in both tables"); o_end();
    rc = write_kernel_entry("kernel_bak", kslot_va, bak_k, ENTRY_LEN);
    o_begin(); o_s("rollback: kernel rc="); o_dec((uint64_t)(unsigned)rc); o_end();
    rc = write_user_range("av_bak", g_ucr3, aslot_va, bak_a, ENTRY_LEN);
    o_begin(); o_s("rollback: av rc="); o_dec((uint64_t)(unsigned)rc); o_end();

    set_rc = sceRegMgrSetInt(REG_VIDEOOUT, enum_prev);
    o_begin(); o_s("rollback: set_prev="); o_dec((uint64_t)enum_prev);
    o_s(" rc="); o_dec((uint64_t)(unsigned)set_rc); o_end();
    for (int i = 1; i <= ROLLBACK_POLLS; i++) {
        uint32_t m, p;
        float r;
        sleep_ms(POLL_MS);
        if (cfg_get(&m, &p, &r) != 0) break;
        if (m == cur_mode) {
            o_begin(); o_s("rolled back: i="); o_dec((uint64_t)i);
            o_s(" mode="); o_hex(m); o_s(" pclk="); o_dec(p);
            o_s(" refresh="); o_f6(r); o_end();
            break;
        }
        if (i == ROLLBACK_POLLS)
            { o_begin(); o_s("rolled back: FAIL i="); o_dec((uint64_t)i);
              o_s(" mode="); o_hex(m); o_end(); }
    }
    o_begin(); o_s("RESULT FAIL reason=reapply rolled back"); o_end();
    if (g_log >= 0) close(g_log);
    return 1;
}
