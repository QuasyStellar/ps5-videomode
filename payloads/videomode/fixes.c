/* videomode fixes: idempotent, best-effort, no mode applied.
 * 1   kernel: pclk whitelist + mode-id gate
 * 1d  kernel: VSync polarity
 * 2   AvControl: EDID max TMDS -> 340 MHz
 * 3   AvControl: bandwidth bypass for 1440p>60
 * 5   Home shortcut
 * Log: /data/videomode.log */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdarg.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <sys/stat.h>
#include <ps5/kernel.h>
#include <ps5/klog.h>

#define LOG_PATH "/data/videomode.log"

#define VMSPACE_VM_PMAP 0x1D8ULL
#define PMAP_PM_PML4    0x20ULL
#define PMAP_PM_CR3     0x28ULL
#define PAMASK          0x000FFFFFFFFFF000ULL
#define PTE_RW          0x0000000000000002ULL
#define PTE_XO          (1ULL << 58) /* Sony execute-only bit on kernel text leaves */
#define PTE_P           0x1ULL
#define PTE_US          0x4ULL
#define PTE_PWT         0x08ULL
#define PTE_PCD         0x10ULL
#define PTE_NX          0x8000000000000000ULL
#define PTE_PS          0x80ULL

#define ENTRY_LEN       0x98
#define AV_MODETAB      0x4DA730ULL




/* Home shortcut (best-effort). No dlopen/pthread. */
extern int sceUserServiceInitialize(void *);
extern int sceAppInstUtilInitialize(void);
extern int sceAppInstUtilTerminate(void);
extern int sceAppInstUtilAppInstallTitleDir(const char *title_id, const char *dir, const void *reserved);


/* ---- log ---- */
static int g_log = -1;
static void out(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    klog_puts(buf);
    if (g_log >= 0) (void)write(g_log, buf, (size_t)n);
}

static void hexstr(const uint8_t *b, int len, char *s, size_t cap) {
    static const char *hx = "0123456789abcdef";
    size_t j = 0;
    for (int i = 0; i < len && j + 2 < cap; i++) {
        s[j++] = hx[(b[i] >> 4) & 0xf];
        s[j++] = hx[b[i] & 0xf];
    }
    if (cap) s[j < cap ? j : cap - 1] = '\0';
}

static int starts_with(const char *s, const char *pfx) {
    while (*pfx) { if (*s++ != *pfx++) return 0; }
    return 1;
}


/* ---- kernel R/W ---- */
static int read_kernel(uint64_t va, uint8_t *buf, int len) {
    return kernel_copyout((intptr_t)va, buf, (size_t)len);
}
static int write_kernel(uint64_t va, const uint8_t *buf, int len) {
    return kernel_copyin(buf, (intptr_t)va, (size_t)len);
}

static uint64_t g_dmap = 0;
static uint64_t g_kcr3 = 0;
static uint64_t g_ktext = 0;

static int discover_dmap(uint64_t *out_dmap, uint64_t *out_cr3) {
    uint64_t proc0 = 0, vmspace = 0, pmap = 0, pml4 = 0, cr3 = 0;
    proc0 = (uint64_t)kernel_get_proc(0);
    if (!proc0) return -1;
    if (kernel_copyout((intptr_t)(proc0 + KERNEL_OFFSET_PROC_P_VMSPACE), &vmspace, 8) != 0 || !vmspace)
        return -2;
    if (kernel_copyout((intptr_t)(vmspace + VMSPACE_VM_PMAP), &pmap, 8) != 0 || !pmap)
        return -3;
    if (kernel_copyout((intptr_t)(pmap + PMAP_PM_PML4), &pml4, 8) != 0) return -4;
    if (kernel_copyout((intptr_t)(pmap + PMAP_PM_CR3), &cr3, 8) != 0) return -5;
    *out_dmap = pml4 - cr3;
    *out_cr3 = cr3;
    return 0;
}

static const char *pte_flags(uint64_t e) {
    static char s[8];
    s[0] = (e & 1) ? 'P' : '-';
    s[1] = (e & 2) ? 'W' : 'R';
    s[2] = (e & 4) ? 'U' : 'S';
    s[3] = (e & 0x80) ? 'L' : '-';
    s[4] = (e & PTE_NX) ? 'X' : 'x';
    s[5] = '\0';
    return s;
}

/* Walk VA in pmap (cr3_pa) to leaf PTE. */
static int walk_leaf(const char *name, uint64_t cr3_pa, uint64_t va,
                     uint64_t *out_entry, uint64_t *out_slot, int *out_level) {
    uint64_t table = cr3_pa & PAMASK;
    static const char *lvl[4] = { "PML4E", "PDPTE", "PDE", "PTE" };
    for (int lv = 0; lv < 4; lv++) {
        int sh = 39 - lv * 9;
        uint64_t idx = (va >> sh) & 0x1ffULL;
        uint64_t slot = g_dmap + (table & PAMASK) + idx * 8;
        uint64_t e = 0;
        if (kernel_copyout((intptr_t)slot, &e, 8) != 0) {
            out("%s walk L%d read failed slot=0x%llx\n", name, lv, (unsigned long long)slot);
            return -10;
        }
        out("%s %s idx=%llu slot=0x%llx entry=0x%016llx [%s]\n",
            name, lvl[lv], (unsigned long long)idx,
            (unsigned long long)slot, (unsigned long long)e, pte_flags(e));
        if (!(e & 1)) { out("%s: not present at L%d\n", name, lv); return -11; }
        if (e & 0x80) {
            if (lv != 1 && lv != 2) { out("%s: PS at unexpected L%d\n", name, lv); return -12; }
            *out_entry = e; *out_slot = slot; *out_level = lv;
            return 0;
        }
        if (lv == 3) { *out_entry = e; *out_slot = slot; *out_level = lv; return 0; }
        table = e;
    }
    return -13;
}

static int restore_pte(const char *name, uint64_t slot, uint64_t orig, const char *why) {
    uint64_t rb = 0;
    int rc = kernel_copyin(&orig, (intptr_t)slot, 8);
    int rrc = kernel_copyout((intptr_t)slot, &rb, 8);
    out("%s %s restore rc=%d rb=0x%016llx\n", name, why, rc, (unsigned long long)rb);
    if (rrc != 0 || rb != orig) {
        out("%s %s restore VERIFY FAILED\n", name, why);
        return -1;
    }
    return rc != 0 ? -1 : 0;
}

/* ---- proc / AvControl ---- */
#define PROC_NAME_OFF_1000_11XX 0x5DCu
static uint32_t proc_name_off(void) {
    uint32_t fw = kernel_get_fw_version() & 0xffff0000u;
    if (fw >= 0x12000000u) return 0x5E4u;
    if (fw >= 0x10000000u) return 0x5DCu;
    if (fw >= 0x7000000u)  return 0x5D4u;
    if (fw >= 0x6000000u)  return 0x5C4u;
    return 0x59Cu;
}

static int find_avcontrol(pid_t *out_pid, char *out_name, size_t out_cap) {
    uint32_t noff = proc_name_off();
    uint64_t p = 0;
    if (kernel_copyout(KERNEL_ADDRESS_ALLPROC, &p, 8) != 0 || !p) {
        out("PHASE3: KERNEL_ADDRESS_ALLPROC unreadable, fallback to proc0\n");
        p = (uint64_t)kernel_get_proc(0);
    }
    out("proc scan start=%#llx name_off=%#x\n", (unsigned long long)p, noff);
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
            if (out_cap) snprintf(out_name, out_cap, "%s", name);
            out("found pid=%d name='%s' proc=%#llx\n", (int)pid, name, (unsigned long long)p);
            return 0;
        }
        if (kernel_copyout((intptr_t)p, &next, 8) != 0 || next == p) break;
        p = next;
    }
    out("SceSysAvControl not found in allproc\n");
    return -2;
}

static int proc_cr3(pid_t pid, uint64_t *out_cr3) {
    uint64_t proc = (uint64_t)kernel_get_proc(pid);
    if (!proc) return -1;
    uint64_t vmspace = 0, pmap = 0, cr3 = 0;
    if (kernel_copyout((intptr_t)(proc + KERNEL_OFFSET_PROC_P_VMSPACE), &vmspace, 8) != 0 || !vmspace) return -2;
    if (kernel_copyout((intptr_t)(vmspace + VMSPACE_VM_PMAP), &pmap, 8) != 0 || !pmap) return -3;
    if (kernel_copyout((intptr_t)(pmap + PMAP_PM_CR3), &cr3, 8) != 0 || !cr3) return -4;
    *out_cr3 = cr3;
    return 0;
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
        if (chunk > len - off) chunk = len - off;
        uint64_t pa = 0;
        int rc = user_va_to_pa(cr3_pa, cur_va, &pa);
        if (rc != 0) return rc;
        rc = kernel_copyout((intptr_t)(g_dmap + pa), buf + off, (size_t)chunk);
        if (rc != 0) return -60;
        off += chunk;
    }
    return 0;
}

static int write_user_range(const char *name, uint64_t cr3_pa, uint64_t va, const uint8_t *buf, int len) {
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
        rc = walk_leaf(name, cr3_pa, cur_va, &entry, &slot, &level);
        if (rc != 0) return rc;
        if (entry & 0x80) {
            if (level == 2) pa = (entry & 0x000FFFFFC0000000ULL) | (cur_va & 0x3FFFFFFFULL);
            else if (level == 1) pa = (entry & 0x000FFFFFFFE00000ULL) | (cur_va & 0x1FFFFFULL);
            else return -12;
        } else {
            pa = (entry & PAMASK) | (cur_va & 0xFFFULL);
        }
        out("%s pa=0x%llx\n", name, (unsigned long long)pa);
        orig_entry = entry;
        if (!(entry & PTE_RW)) {
            uint64_t rw_entry = entry | PTE_RW, rbk = 0;
            rc = kernel_copyin(&rw_entry, (intptr_t)slot, 8);
            if (rc != 0) return -40;
            if (kernel_copyout((intptr_t)slot, &rbk, 8) != 0 || !(rbk & PTE_RW)) {
                (void)restore_pte(name, slot, orig_entry, "toggle-failed");
                return -41;
            }
            out("%s toggled RW\n", name);
            toggled = 1;
        }
        rc = kernel_copyin(buf + off, (intptr_t)(g_dmap + pa), (size_t)chunk);
        memset(rb2, 0, sizeof rb2);
        rbrc = (rc == 0 && chunk <= (int)sizeof rb2)
                   ? kernel_copyout((intptr_t)(g_dmap + pa), rb2, (size_t)chunk) : -1;
        ok = (rc == 0 && rbrc == 0 && memcmp(rb2, buf + off, (size_t)chunk) == 0);
        if (toggled) {
            if (restore_pte(name, slot, orig_entry, "post-write") != 0) return -52;
        }
        if (rc != 0) return -50;
        if (rbrc != 0) return -51;
        if (!ok) return -53;
        out("%s chunk ok off=%d len=%d\n", name, off, chunk);
        off += chunk;
    }
    return 0;
}

/* Phase 1: pclk whitelist + mode-id gate (C.1/C.2b/C.3). */
typedef struct {
    const char *name;
    uint64_t rva;
    uint8_t orig[8];
    uint8_t patch[8];
    int len;
    uint64_t slot;
    uint64_t orig_pte;
    int toggled;
    int applied;
} kpatch_t;

static const uint8_t c1_orig[]  = { 0x55, 0x48, 0x89, 0xe5, 0xb0, 0x01 };
static const uint8_t c1_patch[] = { 0xb0, 0x01, 0xc3, 0x90, 0x90, 0x90 };
static const uint8_t c2_orig[]  = { 0x0f, 0x83, 0xaa, 0x00, 0x00, 0x00 };
static const uint8_t c2_patch[] = { 0x0f, 0x83, 0x2e, 0x03, 0x00, 0x00 };
static const uint8_t c3_orig[]  = { 0x41, 0x83, 0x7e, 0x0c, 0x4a };
static const uint8_t c3_patch[] = { 0x41, 0x83, 0x7e, 0x0c, 0x4c };

static kpatch_t g_kpatches[] = {
    /* rva = va - dump base 0xFFFFFFFFD0030000; runtime va = g_ktext + rva */
    { "C.1_pclk", 0x0067CB20ULL, {0}, {0}, 6, 0, 0, 0, 0 },
    { "C.2b_gate",0x0067CEA2ULL, {0}, {0}, 6, 0, 0, 0, 0 },
    { "C.3_mode", 0x002C90D6ULL, {0}, {0}, 5, 0, 0, 0, 0 },
};
#define N_KPATCHES (int)(sizeof(g_kpatches) / sizeof(g_kpatches[0]))

static int phase1_c123b(void) {
    int failures = 0;
    int mismatches = 0;
    memcpy(g_kpatches[0].orig, c1_orig, 6); memcpy(g_kpatches[0].patch, c1_patch, 6);
    memcpy(g_kpatches[1].orig, c2_orig, 6); memcpy(g_kpatches[1].patch, c2_patch, 6);
    memcpy(g_kpatches[2].orig, c3_orig, 5); memcpy(g_kpatches[2].patch, c3_patch, 5);

    out("=== PHASE 1: C.1/C.2b/C.3 kernel patches ===\n");
    for (int i = 0; i < N_KPATCHES; i++) {
        kpatch_t *p = &g_kpatches[i];
        uint8_t cur[8];
        char hs[32];
        uint64_t entry = 0, slot = 0;
        uint64_t va = g_ktext + p->rva;
        int level = -1, rc;
        if (read_kernel(va, cur, p->len) != 0) {
            out("%s read FAIL va=0x%llx\n", p->name, (unsigned long long)va);
            mismatches++;
            continue;
        }
        hexstr(cur, p->len, hs, sizeof(hs));
        out("%s va=0x%llx rva=0x%llx cur=%s\n", p->name,
            (unsigned long long)va, (unsigned long long)p->rva, hs);
        if (memcmp(cur, p->patch, (size_t)p->len) == 0) { out("%s already patched\n", p->name); continue; }
        if (memcmp(cur, p->orig, (size_t)p->len) != 0) {
            out("%s MISMATCH (expected orig/patch)\n", p->name);
            mismatches++;
            continue;
        }
        rc = walk_leaf(p->name, g_kcr3, va, &entry, &slot, &level);
        if (rc != 0) { out("%s walk FAIL rc=%d\n", p->name, rc); failures++; continue; }
        p->slot = slot; p->orig_pte = entry;
        if (!(entry & PTE_RW)) {
            uint64_t rw_entry = entry | PTE_RW, rb = 0;
            rc = kernel_copyin(&rw_entry, (intptr_t)slot, 8);
            if (rc != 0) { out("%s PTE toggle FAIL rc=%d\n", p->name, rc); failures++; continue; }
            if (kernel_copyout((intptr_t)slot, &rb, 8) != 0 || !(rb & PTE_RW)) {
                out("%s PTE verify FAIL\n", p->name);
                (void)restore_pte(p->name, slot, entry, "toggle-fail");
                failures++; continue;
            }
            p->toggled = 1;
            out("%s PTE toggled RW\n", p->name);
        }
        rc = write_kernel(va, p->patch, p->len);
        if (rc != 0) { out("%s write FAIL rc=%d\n", p->name, rc); failures++; continue; }
        memset(cur, 0, sizeof(cur));
        if (read_kernel(va, cur, p->len) != 0 || memcmp(cur, p->patch, (size_t)p->len) != 0) {
            out("%s readback FAIL\n", p->name);
            failures++; continue;
        }
        hexstr(cur, p->len, hs, sizeof(hs));
        out("%s patched readback=%s\n", p->name, hs);
        p->applied = 1;
    }

    /* restore PTEs */
    for (int i = 0; i < N_KPATCHES; i++) {
        kpatch_t *p = &g_kpatches[i];
        if (p->toggled) {
            if (restore_pte(p->name, p->slot, p->orig_pte, "post-patch") != 0) failures++;
            else { p->toggled = 0; out("%s PTE restored\n", p->name); }
        }
    }

    out("phase1: applied=%d mismatches=%d failures=%d\n",
        (g_kpatches[0].applied?1:0)+(g_kpatches[1].applied?1:0)+(g_kpatches[2].applied?1:0),
        mismatches, failures);
    return (failures == 0 && mismatches == 0) ? 0 : -1;
}

/* Phase 1d: VSync polarity, cave-first, VA = ktext + RVA. */
typedef struct {
    const char *name;
    uint64_t rva;
    const uint8_t *orig;
    const uint8_t *patch;
    int len;
} kpatch_rva_def_t;

static const uint8_t pol_v1_orig[] = {
    0x55,0x48,0x89,0xe5,                         /* push rbp; mov rbp,rsp */
    0x48,0x8b,0x05,0x1d,0xe2,0x1c,0x02,         /* mov rax,[rip+0x21ce21d] */
    0xc1,0xe7,0x07,                               /* shl edi,7 */
    0x81,0xe6,0xff,0x7f,0x00,0x00,               /* and esi,0x7fff */
    0x81,0xc7,0x26,0x50,0x00,0x00,               /* add edi,0x5026 */
    0x48,0x63,0xcf,                               /* movsxd rcx,edi */
    0x89,0x34,0x88,                               /* mov [rax+rcx*4],esi */
    0x5d,0xc3                                     /* pop rbp; ret */
};
static const uint8_t pol_v1_patch[] = {
    0xe9,0x6b,0xca,0x25,0x00,                   /* jmp V2h (0xcb39b0) */
    0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,
    0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,
    0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,
    0x90,0x90
};
static const uint8_t pol_v2h_orig[73] = {
    0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,
    0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,
    0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,
    0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,
    0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,
    0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,
    0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,
    0x90,0x90,0x90
};
static const uint8_t pol_v2h_patch[] = {
    0x53,                                           /* push rbx */
    0x89,0xfb,                                     /* mov ebx,edi (port) */
    0x83,0xfb,0x02,                                 /* cmp ebx,2 */
    0x73,0x23,                                     /* jae .write (bounds check) */
    0x48,0x8d,0x05,0xf1,0xa3,0xdb,0x00,           /* lea rax,[rip+0xdba3f1] (base_A) */
    0x69,0xcb,0x78,0x05,0x00,0x00,                 /* imul ecx,ebx,0x578 */
    0x48,0x8b,0x84,0x08,0x68,0x03,0x00,0x00,       /* mov rax,[rax+rcx+0x368] (table_entry) */
    0x48,0x85,0xc0,                                 /* test rax,rax */
    0x74,0x09,                                     /* je .write */
    0x80,0x78,0x04,0x8f,                           /* cmp byte ptr [rax+4],0x8f */
    0x75,0x03,                                     /* jne .write */
    0x83,0xce,0x01,                                 /* or esi,1 (force V+) */
    /* .write: */
    0x48,0x8b,0x05,0x86,0x17,0xf7,0x01,           /* mov rax,[rip+0x1f71786] (mmio_base) */
    0xc1,0xe3,0x07,                                 /* shl ebx,7 */
    0x81,0xe6,0xff,0x7f,0x00,0x00,                 /* and esi,0x7fff */
    0x81,0xc3,0x26,0x50,0x00,0x00,                 /* add ebx,0x5026 */
    0x48,0x63,0xcb,                                 /* movsxd rcx,ebx */
    0x89,0x34,0x88,                                 /* mov [rax+rcx*4],esi */
    0x5b,                                           /* pop rbx */
    0xc3                                            /* ret */
};

static const kpatch_rva_def_t g_pol_patches[] = {
    { "POL.V2h_vsync_handler", 0x00CB39B0ULL, pol_v2h_orig, pol_v2h_patch, 73 },
    { "POL.V1_vsync_entry",    0x00A56F40ULL, pol_v1_orig,  pol_v1_patch,  34 },
};
#define N_POL_PATCHES (int)(sizeof(g_pol_patches) / sizeof(g_pol_patches[0]))

static int phase1d_polarity(void) {
    int failures = 0;
    int mismatches = 0;
    int applied = 0;

    out("=== PHASE 1d: V_SYNC polarity (+V, reg 0x5026) ===\n");
    for (int i = 0; i < N_POL_PATCHES; i++) {
        const kpatch_rva_def_t *p = &g_pol_patches[i];
        uint64_t va = g_ktext + p->rva;
        uint8_t cur[80];
        char hs[176];
        uint64_t entry = 0, slot = 0, orig_pte = 0;
        int level = -1, rc, toggled = 0;

        if (p->len > (int)sizeof(cur)) { out("%s too large\n", p->name); failures++; continue; }
        if (read_kernel(va, cur, p->len) != 0) {
            out("%s read FAIL va=0x%llx rva=0x%llx\n", p->name,
                (unsigned long long)va, (unsigned long long)p->rva);
            mismatches++; continue;
        }
        hexstr(cur, p->len, hs, sizeof(hs));
        out("%s va=0x%llx rva=0x%llx cur=%s\n", p->name,
            (unsigned long long)va, (unsigned long long)p->rva, hs);
        if (memcmp(cur, p->patch, (size_t)p->len) == 0) { out("%s already patched\n", p->name); continue; }
        if (memcmp(cur, p->orig, (size_t)p->len) != 0) {
            out("%s MISMATCH (expected orig/patch)\n", p->name);
            mismatches++; continue;
        }
        rc = walk_leaf(p->name, g_kcr3, va, &entry, &slot, &level);
        if (rc != 0) { out("%s walk FAIL rc=%d\n", p->name, rc); failures++; continue; }
        orig_pte = entry;
        if (!(entry & PTE_RW)) {
            uint64_t rw_entry = entry | PTE_RW, rb = 0;
            rc = kernel_copyin(&rw_entry, (intptr_t)slot, 8);
            if (rc != 0) { out("%s PTE toggle FAIL rc=%d\n", p->name, rc); failures++; continue; }
            if (kernel_copyout((intptr_t)slot, &rb, 8) != 0 || !(rb & PTE_RW)) {
                out("%s PTE verify FAIL\n", p->name);
                (void)restore_pte(p->name, slot, entry, "toggle-fail");
                failures++; continue;
            }
            toggled = 1;
            out("%s PTE toggled RW\n", p->name);
        }
        rc = write_kernel(va, p->patch, p->len);
        if (rc != 0) {
            out("%s write FAIL rc=%d\n", p->name, rc);
            if (toggled) (void)restore_pte(p->name, slot, orig_pte, "write-fail");
            failures++; continue;
        }
        memset(cur, 0, sizeof(cur));
        if (read_kernel(va, cur, p->len) != 0 || memcmp(cur, p->patch, (size_t)p->len) != 0) {
            out("%s readback FAIL\n", p->name);
            if (toggled) (void)restore_pte(p->name, slot, orig_pte, "readback-fail");
            failures++; continue;
        }
        hexstr(cur, p->len, hs, sizeof(hs));
        out("%s patched readback=%s\n", p->name, hs);
        applied++;
        if (toggled) {
            if (restore_pte(p->name, slot, orig_pte, "post-patch") != 0) failures++;
            else out("%s PTE restored\n", p->name);
        }
    }

    out("phase1d: applied=%d mismatches=%d failures=%d\n", applied, mismatches, failures);
    return (failures == 0 && mismatches == 0) ? 0 : -1;
}

/* Phase 2: bump HDMI VSDB max TMDS to 340 MHz in AvControl's EDID copy. */
#define CHUNK     65536u
#define CARRY     16u

typedef struct { uint64_t va; } pend_t;

static uint64_t g_av_cr3 = 0;
static uint64_t g_maps, g_scanned, g_read_err;
static int g_edid_patched, g_edid_skipped;
static uint64_t g_last_progress;
static pend_t g_pend[256];
static int g_npend;
static uint64_t g_run_start, g_run_end, g_run_flags;
static int g_run_active;
static uint8_t g_carry[32];
static size_t g_carry_n;
static uint8_t g_scanbuf[32 + CHUNK];
static uint8_t g_edid_copy[512];
static uint8_t g_edid_rb[512];

static int blk_is_header(const uint8_t *b) {
    return b[0] == 0x00 && b[1] == 0xFF && b[2] == 0xFF && b[3] == 0xFF &&
           b[4] == 0xFF && b[5] == 0xFF && b[6] == 0xFF && b[7] == 0x00;
}
static int blk_is_cta(const uint8_t *b) {
    return b[0] == 0x02 && b[1] == 0x03 && b[2] >= 4 && b[2] <= 128;
}
static void blk_fix_checksum(uint8_t *b) {
    unsigned sum = 0;
    for (int i = 0; i < 127; i++) sum += b[i];
    b[127] = (uint8_t)(0u - (sum & 0xffu));
}
static int cta_find(const uint8_t *b, int want_tag, int *out_pos, int *out_len) {
    int pos = 4;
    while (pos < 128) {
        int hdr = b[pos], tag = hdr >> 5, len = hdr & 31;
        if (len == 0) break;
        if (pos + 1 + len > 128) return -1;
        if (tag == want_tag) { *out_pos = pos; *out_len = len; return 0; }
        pos += 1 + len;
    }
    return -1;
}

static void process_edid_candidate(uint64_t va) {
    uint64_t avail;
    uint32_t copy_len;
    int nblk, changed = 0, tmds = 0, ok = 0;
    unsigned sum = 0;

    if (va < g_run_start || va >= g_run_end) return;
    avail = g_run_end - va;
    if (avail < 256) return;
    if (read_user_range(g_av_cr3, va, g_edid_copy, 256) != 0) return;
    if (!blk_is_header(g_edid_copy) || g_edid_copy[8] != 1 ||
        (g_edid_copy[9] != 3 && g_edid_copy[9] != 4) || (g_edid_copy[10] == 0 && g_edid_copy[11] == 0))
        return;
    for (int i = 0; i < 128; i++) sum += g_edid_copy[i];
    if (sum % 256u != 0) return;

    copy_len = 256;
    if (avail >= 512 && read_user_range(g_av_cr3, va + 256, g_edid_copy + 256, 256) == 0 &&
        (blk_is_header(g_edid_copy + 256) || blk_is_cta(g_edid_copy + 256) || g_edid_copy[256] == 0x70))
        copy_len = 512;
    nblk = (int)(copy_len / 128);

    for (int i = 1; i < nblk; i++) {
        uint8_t *b = g_edid_copy + i * 128;
        int pos, len, last;
        if (!blk_is_cta(b)) continue;
        if (cta_find(b, 3, &pos, &len) != 0 || len < 7) continue;
        if (!(b[pos + 1] == 0x03 && b[pos + 2] == 0x0c && b[pos + 3] == 0x00)) continue; /* not HDMI VSDB */
        /* CTA-861: max TMDS clock is VSDB data[6] (data starts after the tag byte). */
        last = pos + 1 + 6;
        tmds = b[last] * 5;
        if (b[last] < 0x44) {
            out("edid: va=0x%llx blk=%d max_tmds=%dMHz -> 340MHz\n",
                (unsigned long long)va, i, tmds);
            b[last] = 0x44;
            blk_fix_checksum(b);
            changed = 1;
            tmds = 340;
        } else {
            out("edid: va=0x%llx blk=%d max_tmds=%dMHz already ok\n",
                (unsigned long long)va, i, tmds);
        }
    }

    if (!changed) return;
    /* selfcheck: header still intact, changed CTA checksum ok */
    if (!blk_is_header(g_edid_copy)) { g_edid_skipped++; return; }
    for (int i = 1; i < nblk; i++) {
        uint8_t *b = g_edid_copy + i * 128;
        if (!blk_is_cta(b)) continue;
        unsigned s = 0; for (int j = 0; j < 128; j++) s += b[j];
        if (s % 256u != 0) { out("edid: selfcheck FAIL va=0x%llx blk=%d\n", (unsigned long long)va, i); g_edid_skipped++; return; }
    }

    if (write_user_range("edid", g_av_cr3, va, g_edid_copy, (int)copy_len) == 0) {
        memset(g_edid_rb, 0, sizeof g_edid_rb);
        if (read_user_range(g_av_cr3, va, g_edid_rb, (int)copy_len) == 0 &&
            memcmp(g_edid_rb, g_edid_copy, copy_len) == 0)
            ok = 1;
    }
    out("edidpatch va=0x%llx tmds=%d ok=%d\n", (unsigned long long)va, tmds, ok);
    if (ok) g_edid_patched++; else g_edid_skipped++;
}

static void edid_finalize_run(void) {
    if (!g_run_active) return;
    for (int i = 0; i < g_npend; i++) process_edid_candidate(g_pend[i].va);
    g_npend = 0;
    g_run_active = 0;
}

static int is_edid_candidate_known(uint64_t va) {
    for (int i = 0; i < g_npend; i++) if (g_pend[i].va == va) return 1;
    return 0;
}
static void edid_hit(uint64_t va) {
    if (is_edid_candidate_known(va)) return;
    if (g_npend < (int)(sizeof g_pend / sizeof g_pend[0])) g_pend[g_npend++].va = va;
    else out("edid: pending overflow\n");
}
static void edid_scan_bytes(const uint8_t *b, size_t total, uint64_t base_va) {
    for (size_t i = 0; i + 8 <= total; i++) {
        if (b[i] == 0x00 && b[i+1] == 0xFF && b[i+2] == 0xFF && b[i+3] == 0xFF &&
            b[i+4] == 0xFF && b[i+5] == 0xFF && b[i+6] == 0xFF && b[i+7] == 0x00)
            edid_hit(base_va + i);
    }
}
static void edid_feed(uint64_t va, uint64_t pa, uint32_t size) {
    size_t total = 0;
    for (uint32_t off = 0; off < size; off += CHUNK) {
        uint32_t chunk = (size - off < CHUNK) ? (size - off) : CHUNK;
        g_scanned += chunk;
        if (kernel_copyout((intptr_t)(g_dmap + pa + off), g_scanbuf + g_carry_n, chunk) != 0) {
            g_read_err++;
            g_carry_n = 0;
            return;
        }
        total = g_carry_n + chunk;
        edid_scan_bytes(g_scanbuf, total, va + off - g_carry_n);
        g_carry_n = (total >= CARRY) ? CARRY : total;
        memcpy(g_carry, g_scanbuf + total - g_carry_n, g_carry_n);
        if (g_scanned - g_last_progress >= 64u * 1024u * 1024u) {
            g_last_progress = g_scanned;
            out("edid progress scanned_mb=%llu maps=%llu hits=%d\n",
                (unsigned long long)(g_scanned / (1024*1024)),
                (unsigned long long)g_maps, g_npend);
        }
    }
}
static void edid_add_page(uint64_t va, uint32_t size, uint64_t entry, uint64_t pa) {
    uint64_t flags = (entry & 0xFFFULL & ~0x60ULL) | (entry & PTE_NX);
    int safe = (entry & PTE_US) && !(entry & PTE_PWT) && !(entry & PTE_PCD) && pa;
    if (size == 0x1000u && (entry & 0x80ULL)) safe = 0;
    if (size == 0x200000u && (entry & 0x1000ULL)) safe = 0;
    if (!safe) { edid_finalize_run(); return; }
    if (g_run_active && va == g_run_end && flags == g_run_flags) {
        g_run_end = va + size;
        edid_feed(va, pa, size);
        return;
    }
    edid_finalize_run();
    g_run_active = 1; g_run_start = va; g_run_end = va + size; g_run_flags = flags; g_carry_n = 0;
    edid_feed(va, pa, size);
}

static int edid_walk_maps(void) {
    static uint64_t pml4[512], pdpt[512], pd[512], pt[512];
    if (kernel_copyout((intptr_t)(g_dmap + (g_av_cr3 & PAMASK)), pml4, sizeof pml4) != 0) return -1;
    for (uint64_t i4 = 0; i4 < 256; i4++) {
        uint64_t e4 = pml4[i4];
        if (!(e4 & PTE_P) || !(e4 & PTE_US)) continue;
        if (kernel_copyout((intptr_t)(g_dmap + (e4 & PAMASK)), pdpt, sizeof pdpt) != 0) continue;
        for (uint64_t i3 = 0; i3 < 512; i3++) {
            uint64_t e3 = pdpt[i3];
            uint64_t va3 = (i4 << 39) | (i3 << 30);
            if (!(e3 & PTE_P) || !(e3 & PTE_US)) continue;
            if (e3 & PTE_PS) { edid_finalize_run(); g_maps++; continue; }
            if (kernel_copyout((intptr_t)(g_dmap + (e3 & PAMASK)), pd, sizeof pd) != 0) continue;
            for (uint64_t i2 = 0; i2 < 512; i2++) {
                uint64_t e2 = pd[i2];
                uint64_t va2 = va3 | (i2 << 21);
                if (!(e2 & PTE_P) || !(e2 & PTE_US)) continue;
                if (e2 & PTE_PS) { edid_add_page(va2, 0x200000u, e2, e2 & 0x000FFFFFFFE00000ULL); continue; }
                if (kernel_copyout((intptr_t)(g_dmap + (e2 & PAMASK)), pt, sizeof pt) != 0) continue;
                for (uint64_t i1 = 0; i1 < 512; i1++) {
                    uint64_t e1 = pt[i1];
                    uint64_t va1 = va2 | (i1 << 12);
                    if (!(e1 & PTE_P) || !(e1 & PTE_US)) continue;
                    edid_add_page(va1, 0x1000u, e1, e1 & PAMASK);
                }
            }
        }
    }
    edid_finalize_run();
    return 0;
}

static int phase2_edid_tmds(void) {
    out("=== PHASE 2: EDID max_tmds -> 340MHz (0x44) ===\n");
    g_maps = g_scanned = g_read_err = 0;
    g_edid_patched = g_edid_skipped = 0;
    g_last_progress = 0;
    g_npend = 0;
    g_run_active = 0;
    g_carry_n = 0;
    if (edid_walk_maps() != 0) {
        out("edid: walk_maps FAIL\n");
        return -1;
    }
    out("edid: scanned_mb=%llu maps=%llu read_err=%llu patched=%d skipped=%d\n",
        (unsigned long long)(g_scanned / (1024*1024)), (unsigned long long)g_maps,
        (unsigned long long)g_read_err, g_edid_patched, g_edid_skipped);
    /* Not fatal if no EDID found/patched: bw_bypass + mode apply still help. */
    return 0;
}

/* Phase 3: skip the bandwidth block that rejects 1440p75/80 (0x802a0012). */
static const uint8_t av_bw_orig[7] = {
    0x49, 0x8d, 0xbf, 0x84, 0x00, 0x00, 0x00 /* lea rdi,[r15+0x84] */
};
static const uint8_t av_bw_new[7] = {
    0xe9, 0xc4, 0x01, 0x00, 0x00, 0x90, 0x90 /* jmp 0x45a92e; nop; nop */
};
#define AV_BW_VA 0x45A765ULL

static int phase3_bw_bypass(void) {
    uint8_t cur[16];
    char hs[32];
    int rc;
    out("=== PHASE 3: AvControl bw_bypass @ 0x%llx ===\n", (unsigned long long)AV_BW_VA);

    rc = read_user_range(g_av_cr3, AV_BW_VA, cur, (int)sizeof(av_bw_orig));
    if (rc != 0) { out("bw_bypass read FAIL rc=%d\n", rc); return -1; }
    hexstr(cur, (int)sizeof(av_bw_orig), hs, sizeof(hs));
    out("bw_bypass cur=%s\n", hs);

    if (memcmp(cur, av_bw_new, sizeof(av_bw_new)) == 0) {
        out("bw_bypass already patched\n");
        return 0;
    }
    if (memcmp(cur, av_bw_orig, sizeof(av_bw_orig)) != 0) {
        out("bw_bypass MISMATCH (not orig, not patched)\n");
        return -2;
    }
    rc = write_user_range("bw_bypass", g_av_cr3, AV_BW_VA, av_bw_new, (int)sizeof(av_bw_new));
    if (rc != 0) { out("bw_bypass write FAIL rc=%d\n", rc); return -3; }
    memset(cur, 0, sizeof(cur));
    if (read_user_range(g_av_cr3, AV_BW_VA, cur, (int)sizeof(av_bw_new)) != 0 ||
        memcmp(cur, av_bw_new, sizeof(av_bw_new)) != 0) {
        out("bw_bypass readback FAIL\n");
        return -4;
    }
    hexstr(cur, (int)sizeof(av_bw_new), hs, sizeof(hs));
    out("bw_bypass patched readback=%s\n", hs);
    return 0;
}

#define SHORTCUT_TITLE_ID "AVWB00001"
#define SHORTCUT_BASE_DIR "/user/app/" SHORTCUT_TITLE_ID
#define SHORTCUT_SCE_SYS  SHORTCUT_BASE_DIR "/sce_sys"

static const char g_param_json[] =
    "{\n"
    "    \"titleId\": \"AVWB00001\",\n"
    "    \"applicationCategoryType\": 65536,\n"
    "    \"deeplinkUri\": \"http://127.0.0.1:9096/\",\n"
    "    \"localizedParameters\": {\n"
    "        \"defaultLanguage\": \"en-US\",\n"
    "        \"en-US\": {\n"
    "            \"titleName\": \"Video Mode\"\n"
    "        }\n"
    "    }\n"
    "}\n";

static const unsigned char g_icon0_png[] = {
0x89,0x50,0x4e,0x47,0x0d,0x0a,0x1a,0x0a,0x00,0x00,0x00,0x0d,0x49,0x48,0x44,0x52,
0x00,0x00,0x02,0x00,0x00,0x00,0x02,0x00,0x08,0x02,0x00,0x00,0x00,0x7b,0x1a,0x43,
0xad,0x00,0x00,0x05,0x41,0x49,0x44,0x41,0x54,0x78,0xda,0xed,0xdc,0x41,0x8a,0x2b,
0x21,0x14,0x86,0xd1,0xdf,0xa6,0x10,0xc4,0xfd,0x2f,0x55,0x04,0x47,0xd9,0x40,0x26,
0xa1,0x2b,0x89,0x86,0x73,0x86,0x6f,0x78,0xcb,0xeb,0x57,0xf5,0x02,0x9d,0x00,0x00,
0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xc0,0xeb,0x8a,0x11,0x1c,0x67,0xcc,0x65,
0x08,0xec,0xa9,0xb7,0x6a,0x08,0x02,0x80,0x7b,0x1f,0x25,0x40,0x00,0x70,0xef,0xa3,
0x04,0x08,0x00,0xae,0x7e,0x64,0x80,0x7d,0xfc,0x19,0x81,0xdb,0x1f,0x9c,0x67,0x5f,
0x00,0x58,0x15,0xf0,0x29,0xe0,0x0b,0x00,0xb7,0x3f,0x38,0xe1,0x02,0x80,0xdd,0x00,
0xe7,0x5c,0x00,0xb0,0x15,0xe0,0xb4,0x0b,0x00,0xf6,0x01,0x9c,0x79,0x01,0xc0,0x26,
0x80,0x93,0x2f,0x00,0xd8,0x01,0x70,0xfe,0x05,0x00,0x00,0x01,0xc0,0xeb,0x0f,0xd8,
0x02,0x01,0xc0,0xb9,0x07,0xbb,0x20,0x00,0x00,0x08,0x80,0x57,0x1e,0xb0,0x11,0x86,
0x20,0x00,0x00,0x08,0x00,0x00,0x02,0xe0,0x6b,0x17,0xec,0x05,0x02,0x00,0x80,0x00,
0x00,0x20,0x00,0xbe,0x73,0xc1,0x76,0x20,0x00,0x00,0x08,0x00,0x00,0x02,0x00,0x80,
0x00,0x00,0x90,0x24,0x97,0x11,0x9c,0xae,0xb7,0x6a,0x08,0xc4,0xcf,0xb6,0xf8,0x02,
0x00,0x40,0x00,0x00,0x10,0x00,0x00,0x04,0x00,0x00,0x01,0x00,0x10,0x00,0x00,0x04,
0x00,0x00,0x01,0x00,0x40,0x00,0x00,0x10,0x00,0x00,0x04,0x00,0x00,0x01,0x00,0x40,
0x00,0x00,0x10,0x00,0x00,0x04,0x00,0x00,0x01,0x00,0x40,0x00,0x00,0x10,0x00,0x00,
0x04,0x00,0x00,0x01,0x00,0x40,0x00,0x00,0x10,0x00,0x00,0x04,0x00,0x00,0x01,0x00,
0x40,0x00,0x00,0x10,0x00,0x00,0x04,0x00,0x00,0x01,0x00,0x40,0x00,0x00,0x04,0x00,
0x00,0x01,0x00,0x40,0x00,0x00,0x10,0x00,0x00,0x04,0x00,0x00,0x01,0x00,0x40,0x00,
0x00,0x10,0x00,0x00,0x04,0x00,0x00,0x01,0x00,0x40,0x00,0x00,0x10,0x00,0x00,0x04,
0x00,0x00,0x01,0x00,0x40,0x00,0x00,0x10,0x00,0x00,0x04,0x00,0x00,0x01,0x00,0x40,
0x00,0x00,0x10,0x00,0x00,0x04,0x00,0x00,0x01,0x00,0x40,0x00,0x00,0x04,0x00,0x00,
0x01,0x00,0x40,0x00,0x00,0x10,0x00,0x00,0x04,0x00,0x00,0x01,0x00,0x40,0x00,0x00,
0x10,0x00,0x00,0x04,0x00,0x00,0x01,0x00,0x40,0x00,0x00,0x10,0x00,0x00,0x04,0x00,
0x00,0x01,0x00,0x40,0x00,0x00,0x10,0x00,0x00,0x04,0x00,0x00,0x01,0x00,0x40,0x00,
0x00,0x10,0x00,0x00,0x04,0x00,0x00,0x01,0x00,0x40,0x00,0x00,0x04,0xc0,0x08,0x00,
0x04,0x00,0x00,0x01,0x00,0x40,0x00,0x00,0x10,0x00,0x00,0x04,0x00,0x00,0x01,0x00,
0x40,0x00,0x00,0x10,0x00,0x00,0x04,0x00,0x00,0x01,0x00,0x40,0x00,0x00,0x10,0x00,
0x00,0x04,0x00,0x00,0x01,0x00,0x40,0x00,0x00,0x10,0x00,0x00,0x04,0x00,0x00,0x01,
0x00,0x40,0x00,0x00,0x10,0x00,0x00,0x04,0x00,0x00,0x01,0x00,0x40,0x00,0x00,0x04,
0x00,0x00,0x01,0x00,0x40,0x00,0x00,0x10,0x00,0x00,0x04,0x00,0x00,0x01,0x00,0x40,
0x00,0x00,0x10,0x00,0x00,0x04,0x00,0x00,0x01,0x00,0x40,0x00,0x00,0x10,0x00,0x00,
0x04,0x00,0x00,0x01,0x00,0x40,0x00,0x00,0x10,0x00,0x00,0x04,0x00,0x00,0x01,0x00,
0x40,0x00,0x00,0x10,0x00,0x00,0x04,0x00,0x00,0x01,0x00,0x40,0x00,0x00,0x04,0x00,
0x00,0x01,0x00,0x40,0x00,0x00,0x10,0x00,0x00,0x04,0x00,0x00,0x01,0x00,0x40,0x00,
0x00,0x10,0x00,0x00,0x04,0x00,0x00,0x01,0x00,0x40,0x00,0x00,0xd8,0xc4,0x65,0x04,
0xa7,0x1b,0x73,0x19,0x02,0xe0,0x0b,0x00,0x00,0x01,0x00,0x40,0x00,0x00,0x10,0x00,
0x00,0x04,0xe0,0x4b,0x7a,0xab,0x86,0x00,0xb6,0x43,0x00,0x00,0x10,0x00,0x00,0x04,
0xc0,0x77,0x2e,0xd8,0x0b,0x04,0x00,0x00,0x01,0x00,0x40,0x00,0x7c,0xed,0x82,0x8d,
0x40,0x00,0x00,0x10,0x00,0xaf,0x3c,0x60,0x17,0x10,0x00,0xe7,0x1e,0x6c,0x01,0x02,
0x00,0x80,0x00,0x78,0xfd,0x01,0xe7,0x1f,0x01,0xb0,0x03,0xe0,0xe4,0x23,0x00,0x36,
0x01,0x9c,0x79,0x01,0xc0,0x3e,0x80,0xd3,0x2e,0x00,0xd8,0x0a,0x70,0xce,0x05,0x00,
0xbb,0x01,0x4e,0xf8,0x6f,0x2a,0x46,0xb0,0xa7,0x31,0x97,0x21,0xe0,0xea,0xc7,0x17,
0x80,0x6d,0x01,0xe7,0x19,0x5f,0x00,0x3e,0x05,0xc0,0xd5,0x8f,0x00,0x28,0x01,0xb8,
0xf7,0x11,0x00,0x25,0x00,0xf7,0x3e,0x02,0x00,0xef,0x69,0xa4,0xab,0x8d,0xf8,0x11,
0x18,0x00,0x01,0x00,0x40,0x00,0x20,0xfe,0x27,0x1a,0x04,0x00,0x00,0x01,0x00,0x40,
0x00,0x00,0x10,0x00,0x00,0x04,0x00,0x00,0x01,0x00,0x40,0x00,0x00,0x10,0x00,0x00,
0x04,0x00,0x00,0x01,0x00,0x40,0x00,0x00,0x10,0x00,0x00,0x04,0x00,0x00,0x01,0x00,
0x40,0x00,0x00,0x10,0x00,0x00,0x01,0x30,0x02,0x00,0x01,0x00,0x40,0x00,0x00,0x10,
0x00,0x00,0x04,0x00,0x00,0x01,0x00,0x40,0x00,0x00,0x10,0x00,0x00,0x04,0x00,0x00,
0x01,0x00,0x40,0x00,0x00,0x10,0x00,0x00,0x04,0x00,0x00,0x01,0x00,0x40,0x00,0x00,
0x10,0x00,0x00,0x04,0x00,0x00,0x01,0x00,0xe0,0x1f,0x2e,0x23,0xe0,0x76,0x63,0xae,
0xa7,0xff,0xde,0x5b,0x35,0x1c,0xd3,0x63,0x1f,0xc5,0x08,0xf8,0xc0,0xe5,0xc5,0x5d,
0x64,0x00,0x01,0xc0,0xd5,0x2f,0x03,0x10,0xbf,0x01,0xe0,0xf6,0x37,0x70,0x10,0x00,
0x5c,0x46,0xc6,0x0e,0x02,0x80,0x6b,0xc8,0xf0,0x41,0x00,0x70,0x01,0x79,0x04,0x20,
0x00,0x00,0x08,0x00,0xde,0x3d,0x3d,0x08,0x04,0x00,0x00,0x01,0x00,0x6f,0x9d,0x1e,
0x07,0x02,0x00,0x80,0x00,0x00,0x20,0x00,0x00,0x08,0x00,0x00,0x02,0x00,0x80,0x00,
0x00,0x20,0x00,0x00,0x08,0x00,0xf1,0xf7,0xe8,0xf1,0x38,0x10,0x00,0x00,0x04,0x00,
0x6f,0x9d,0x78,0x10,0x08,0x00,0x00,0x02,0x80,0x77,0x4f,0x3c,0x02,0x04,0x00,0x17,
0x10,0x86,0x8f,0x00,0xe0,0x1a,0xc2,0xd8,0x11,0x00,0x5c,0x46,0x06,0x6e,0xe0,0xdc,
0xa0,0x18,0x01,0xf1,0x87,0xe9,0x5d,0xfd,0x08,0x00,0xc8,0x80,0xab,0x1f,0x00,0x00,
0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
0x00,0x00,0x00,0xe0,0x4c,0x0f,0x2b,0xe2,0xa3,0xf5,0x05,0xff,0xcc,0xb9,0x00,0x00,
0x00,0x00,0x49,0x45,0x4e,0x44,0xae,0x42,0x60,0x82
};

static int mkdir_p(const char *path, mode_t mode) {
    char tmp[256];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(tmp)) return -1;
    memcpy(tmp, path, len + 1);
    if (tmp[len - 1] == '/') tmp[len - 1] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, mode) != 0 && errno != EEXIST) return -1;
            *p = '/';
        }
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) return -1;
    return 0;
}

static int write_file_if_missing(const char *path, const void *buf, size_t len) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0) {
        if (errno == EEXIST) return 0; /* already there */
        return -1;
    }
    if (write(fd, buf, len) != (ssize_t)len) { close(fd); return -2; }
    close(fd);
    return 1; /* created */
}

static void phase5_install_shortcut(void) {
    int rc, prio = 256;
    out("=== PHASE 5: install Home shortcut (best-effort) ===\n");

    if (mkdir_p(SHORTCUT_SCE_SYS, 0755) != 0) {
        out("shortcut WARN: mkdir_p %s failed errno=%d\n", SHORTCUT_SCE_SYS, errno);
        /* continue anyway; install may still work if dirs exist */
    }

    rc = write_file_if_missing(SHORTCUT_SCE_SYS "/param.json", g_param_json, sizeof(g_param_json) - 1);
    if (rc < 0) out("shortcut WARN: param.json write failed errno=%d\n", errno);
    else out("shortcut: param.json %s\n", rc == 0 ? "exists" : "created");

    {
      int ifd = open(SHORTCUT_SCE_SYS "/icon0.png", O_WRONLY | O_CREAT | O_TRUNC, 0644);
      rc = ifd < 0 ? -1 : (write(ifd, g_icon0_png, sizeof(g_icon0_png)) == (ssize_t)sizeof(g_icon0_png) ? 1 : -2);
      if (ifd >= 0) close(ifd);
    }
    if (rc < 0) out("shortcut WARN: icon0.png write failed errno=%d\n", errno);
    else out("shortcut: icon0.png %s\n", rc == 0 ? "exists" : "created");

    rc = sceUserServiceInitialize(&prio);
    out("shortcut: sceUserServiceInitialize(prio=%d) rc=0x%x\n", prio, rc);
    /* not fatal per investigation */

    rc = sceAppInstUtilInitialize();
    out("shortcut: sceAppInstUtilInitialize rc=0x%x\n", rc);
    if (rc != 0) {
        out("shortcut WARN: AppInstUtilInitialize failed, skip install\n");
        return;
    }

    rc = sceAppInstUtilAppInstallTitleDir(SHORTCUT_TITLE_ID, "/user/app/", 0);
    out("shortcut: sceAppInstUtilAppInstallTitleDir(%s,/user/app/) rc=0x%x\n", SHORTCUT_TITLE_ID, rc);

    rc = sceAppInstUtilTerminate();
    out("shortcut: sceAppInstUtilTerminate rc=0x%x\n", rc);
}

int videomode_run_fixes(void) {
    pid_t pid = 0;
    char name[64] = {0};
    int rc, overall = 0;

    kernel_set_ucred_authid(getpid(), 0x4801000000000013ULL);
    kernel_set_proc_rootdir(getpid(), kernel_get_root_vnode());

    g_log = open(LOG_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    out("videomode: fixes start (10.40)\n");

    g_ktext = (uint64_t)KERNEL_ADDRESS_TEXT_BASE;
    out("ktext=0x%llx\n", (unsigned long long)g_ktext);

    rc = discover_dmap(&g_dmap, &g_kcr3);
    out("discover_dmap rc=%d dmap=0x%llx kcr3=0x%llx\n", rc,
        (unsigned long long)g_dmap, (unsigned long long)g_kcr3);
    if (rc != 0) {
        out("fixes: dmap FAIL rc=%d (skip kernel/av patches)\n", rc);
        goto done;
    }

    /* Byepervisor this-boot check: the loader clears the XO bit (58) and sets
       RW on kernel text leaves before rest. Cold boot rebuilds page tables
       with bit58 set, so this reflects the CURRENT boot -- unlike /data
       marker files, which survive reboot and would false-positive.
       walk_leaf only reads page-table entries via kernel_copyout (data
       pages, not .text), so it is safe before the strike as well. */
    {
        uint64_t entry = 0, slot = 0;
        int level = -1;
        rc = walk_leaf("xo-check", g_kcr3, g_ktext, &entry, &slot, &level);
        if (rc != 0 || (entry & PTE_XO)) {
            out("fixes: XO bit58 still set on ktext leaf (entry=0x%llx) -- "
                "Byepervisor strike not active this boot, aborting\n",
                (unsigned long long)entry);
            return -1;
        }
        out("fixes: XO clear on ktext leaf level=%d (strike active)\n", level);
    }

    /* Phase 1: kernel c123b (idempotent, verified) */
    rc = phase1_c123b();
    if (rc != 0) {
        out("phase1 WARN rc=%d (continuing)\n", rc);
        overall = rc;
    }

    /* Phase 1d: V_SYNC polarity (idempotent, verified) */
    rc = phase1d_polarity();
    if (rc != 0) {
        out("phase1d WARN rc=%d (continuing)\n", rc);
        overall = overall ? overall : rc;
    }

    /* Find AvControl */
    if (find_avcontrol(&pid, name, sizeof(name)) != 0) {
        out("fixes: find_avcontrol FAIL (skip edid/bw_bypass)\n");
        goto shortcut;
    }
    out("avcontrol pid=%d name=%s\n", (int)pid, name);
    rc = proc_cr3(pid, &g_av_cr3);
    out("proc_cr3 rc=%d av_cr3=0x%llx\n", rc, (unsigned long long)g_av_cr3);
    if (rc != 0 || !g_av_cr3) {
        out("fixes: proc_cr3 FAIL (skip edid/bw_bypass)\n");
        goto shortcut;
    }

    /* Phase 2: EDID max_tmds patch (best effort) */
    rc = phase2_edid_tmds();
    if (rc != 0) out("phase2 WARN rc=%d\n", rc);

    /* Phase 3: bw_bypass (critical for 1440p>60, idempotent) */
    rc = phase3_bw_bypass();
    if (rc != 0) {
        out("phase3 WARN rc=%d\n", rc);
        overall = overall ? overall : rc;
    }

shortcut:
    /* Best-effort: install/update Home shortcut */
    phase5_install_shortcut();

done:
    out("fixes: done overall=%d\n", overall);
    if (g_log >= 0) { close(g_log); g_log = -1; }
    return 0;
}
