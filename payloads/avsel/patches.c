/* Firmware-specific patches (kernel text patches, mode tables, MonitorInfo,
 * EDID copies, in-game libSceVideoOut, HBC Settings label). Included by
 * avseld.c (profile-only first, then the rest) and fixes.c (profile-only).
 * To add another firmware, add one entry to g_fw_profiles (docs/PORTING.md). */

#ifndef AVSEL_FW_PROFILE_DEFINED
#define AVSEL_FW_PROFILE_DEFINED

/* One kernel/AvControl patch site: expected orig bytes and patched bytes. */
struct fw_patch_site {
    const char *name;
    uint64_t rva;            /* kernel text RVA (AvControl sites use a direct VA) */
    const uint8_t *orig;
    const uint8_t *patch;
    int len;
};

/* Firmware display mode ids; order matches the resolution rows in avsel.c. */
enum {
    FW_RES_1440 = 0,
    FW_RES_1080,
    FW_RES_720,
    FW_RES_2160,
    FW_RES_COUNT
};

struct fw_target_ids {
    uint32_t slot;
    uint32_t src_id;
    uint32_t src_id2;
    uint32_t enum_id;     /* SceAvControlVideoOutMode.resolution value */
};

struct fw_mode_alias {
    uint32_t mode;        /* DCE mode id */
    uint32_t enum_id;     /* SceAvControlVideoOutMode.resolution value */
};

struct fw_refresh_enum {
    float f;
    uint32_t enum_id;     /* SceAvControlRefreshRate value */
};

struct fw_patch_profile {
    uint32_t fw_min, fw_max;      /* kernel_get_fw_version() & 0xffff0000, [min, max) */
    uint64_t authid;              /* kernel_set_ucred_authid() value */

    /* mode table and active cfg layout */
    uint32_t entry_len;           /* mode table entry stride */
    uint32_t mode_id_max;         /* valid mode ids are < mode_id_max */
    uint64_t perdisp_cfg;         /* offset of active cfg inside perdisp block */
    struct fw_target_ids targets[FW_RES_COUNT];
    const struct fw_mode_alias *mode_aliases;
    int n_mode_aliases;
    const struct fw_refresh_enum *refresh_enums;
    int n_refresh_enums;

    /* kernel data addresses (RVA from KERNEL_ADDRESS_TEXT_BASE) */
    uint64_t kernel_modetab_rva;  /* mode table, entry_len stride */
    uint64_t perdisp_rva;         /* per-display cfg block, cfg at perdisp_cfg */
    uint64_t side_table_rva;      /* side_table[mode_id], u32 */
    uint64_t otg_base_ptr_rva;    /* pointer to OTG MMIO base */
    uint64_t mon_global_rva;      /* SceAvControlMonitorInfo global */

    /* kernel struct offsets */
    uint32_t proc_name_off;       /* struct proc p_comm */
    uint32_t vm_pmap_off;         /* struct vmspace vm_pmap */
    uint32_t pmap_pml4_off;       /* struct pmap pm_pml4 */
    uint32_t pmap_cr3_off;        /* struct pmap pm_cr3 */

    /* kernel text patch sites (phase 1 / 1d) */
    const struct fw_patch_site *kpatches;
    int n_kpatches;
    const struct fw_patch_site *pol_patches;
    int n_pol_patches;

    /* MonitorInfo capability flag bytes */
    uint16_t mon_flag_off[3];
    uint8_t  mon_flag_mask;

    /* AvControl */
    uint64_t av_modetab_va;       /* mode table copy, entry_len stride */
    uint64_t av_bw_va;            /* bandwidth reject site (phase 3) */
    const uint8_t *av_bw_orig;
    const uint8_t *av_bw_new;
    int av_bw_len;
    uint64_t vo_refresh_va[4];    /* SceAvControlVideoOutMode.refreshRate (struct+0x10) */
    uint64_t edid_copies[2];      /* AvControl EDID base blocks */
    uint32_t reg_videoout;        /* RegMgr registry key of the display mode */

    /* in-game libSceVideoOut */
    uint32_t vo_site1_off;        /* IsOutputSupported mode-15 branch */
    uint32_t vo_site2_off;        /* ConfigureOutput prologue */
    uint8_t vo_o1[10];            /* IsOutputSupported orig bytes */
    uint8_t vo_n1[10];            /* IsOutputSupported patched bytes */
    uint8_t vo_o2[8];             /* ConfigureOutput orig prologue */

    /* Settings label patch: Hermes HBC bundle in SceShellUI */
    const uint8_t *hbc_magic;     /* bundle header magic */
    const uint8_t *hbc_stock;     /* stock function prefix */
    uint32_t hbc_stock_len;
    const uint8_t *hbc_patched;   /* patched function bytes */
    uint32_t hbc_patched_len;
    uint64_t hbc_fn27269_off;     /* refresh enum -> label function, screen A */
    uint64_t hbc_fn27346_off;     /* same function, screen B */
    uint32_t hbc_file_len;        /* HBC fileLength at bundle header +0x20 */
};

/* Reference firmware patch sites. */
static const uint8_t g_1040_c1_orig[]  = { 0x55, 0x48, 0x89, 0xe5, 0xb0, 0x01 };
static const uint8_t g_1040_c1_patch[] = { 0xb0, 0x01, 0xc3, 0x90, 0x90, 0x90 };
static const uint8_t g_1040_c2_orig[]  = { 0x0f, 0x83, 0xaa, 0x00, 0x00, 0x00 };
static const uint8_t g_1040_c2_patch[] = { 0x0f, 0x83, 0x2e, 0x03, 0x00, 0x00 };
static const uint8_t g_1040_c3_orig[]  = { 0x41, 0x83, 0x7e, 0x0c, 0x4a };
static const uint8_t g_1040_c3_patch[] = { 0x41, 0x83, 0x7e, 0x0c, 0x4c };

static const struct fw_patch_site g_1040_kpatches[] = {
    { "C.1_pclk",  0x0067CB20ULL, g_1040_c1_orig, g_1040_c1_patch, 6 },
    { "C.2b_gate", 0x0067CEA2ULL, g_1040_c2_orig, g_1040_c2_patch, 6 },
    { "C.3_mode",  0x002C90D6ULL, g_1040_c3_orig, g_1040_c3_patch, 5 },
};

static const uint8_t g_1040_pol_v1_orig[] = {
    0x55,0x48,0x89,0xe5,                         /* push rbp; mov rbp,rsp */
    0x48,0x8b,0x05,0x1d,0xe2,0x1c,0x02,         /* mov rax,[rip+0x21ce21d] */
    0xc1,0xe7,0x07,                               /* shl edi,7 */
    0x81,0xe6,0xff,0x7f,0x00,0x00,               /* and esi,0x7fff */
    0x81,0xc7,0x26,0x50,0x00,0x00,               /* add edi,0x5026 */
    0x48,0x63,0xcf,                               /* movsxd rcx,edi */
    0x89,0x34,0x88,                               /* mov [rax+rcx*4],esi */
    0x5d,0xc3                                     /* pop rbp; ret */
};
static const uint8_t g_1040_pol_v1_patch[] = {
    0xe9,0x6b,0xca,0x25,0x00,                   /* jmp V2h (0xcb39b0) */
    0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,
    0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,
    0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,
    0x90,0x90
};
static const uint8_t g_1040_pol_v2h_orig[] = {
    0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,
    0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,
    0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,
    0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,
    0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,
    0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,
    0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,
    0x90,0x90,0x90
};
static const uint8_t g_1040_pol_v2h_patch[] = {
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

static const struct fw_patch_site g_1040_pol_patches[] = {
    { "POL.V2h_vsync_handler", 0x00CB39B0ULL, g_1040_pol_v2h_orig, g_1040_pol_v2h_patch, 73 },
    { "POL.V1_vsync_entry",    0x00A56F40ULL, g_1040_pol_v1_orig,  g_1040_pol_v1_patch,  34 },
};

static const uint8_t g_1040_av_bw_orig[7] = {
    0x49, 0x8d, 0xbf, 0x84, 0x00, 0x00, 0x00 /* lea rdi,[r15+0x84] */
};
static const uint8_t g_1040_av_bw_new[7] = {
    0xe9, 0xc4, 0x01, 0x00, 0x00, 0x90, 0x90 /* jmp 0x45a92e; nop; nop */
};

/* Reference firmware DCE mode-id -> SceAvControlVideoOutMode.resolution map. */
static const struct fw_mode_alias g_1040_mode_aliases[] = {
    { 0x43, 6 }, { 0x44, 6 },
    { 0x08, 0 }, { 0x09, 0 }, { 0x30, 0 }, { 0x31, 0 },
    { 0x02, 2 }, { 0x03, 2 }, { 0x0c, 2 },
    { 0x0a, 4 }, { 0x0b, 4 }, { 0x1d, 4 }, { 0x1e, 4 }, { 0x1f, 4 },
    { 0x20, 4 }, { 0x2f, 4 }, { 0x32, 4 }, { 0x33, 4 }, { 0x34, 4 },
    { 0x35, 4 }, { 0x36, 4 }, { 0x37, 4 },
};

/* Reference firmware SceAvControlRefreshRate enum values. */
static const struct fw_refresh_enum g_1040_refresh_enums[] = {
    { 11.99f, 20 }, { 12.0f, 21 }, { 14.99f, 22 }, { 15.0f, 23 },
    { 23.98f, 1 }, { 24.0f, 4 }, { 25.0f, 7 },
    { 29.97f, 6 }, { 30.0f, 5 }, { 47.95f, 11 }, { 48.0f, 10 },
    { 50.0f, 2 }, { 59.94f, 3 }, { 60.0f, 9 },
    { 70.0f, 31 }, { 75.0f, 32 }, { 80.0f, 33 }, { 85.0f, 34 },
    { 89.91f, 35 }, { 95.0f, 36 }, { 100.0f, 12 },
    { 119.88f, 13 }, { 119.89f, 30 }, { 120.0f, 14 },
    { 200.0f, 15 }, { 239.76f, 16 }, { 240.0f, 17 },
};

/* Reference firmware Hermes HBC bundle: magic, stock function prefix, patched fn. */
static const uint8_t g_1040_hbc_magic[12] = { 0xc6,0x1f,0xbc,0x03,0xc1,0x03,0x19,0x1f,0x59,0x00,0x00,0x00 };
static const uint8_t g_1040_hbc_stock[12] = { 0x6a,0x01,0x01,0x29,0x00,0x00,0x2e,0x02,0x00,0x04,0x34,0x02 };
static const uint8_t g_1040_hbc_patched[313] = {
    0x6a,0x01,0x01,0x6c,0x02,0x01,0xbb,0x7b,0x00,0x00,0x00,0x02,0x01,0x6c,0x02,0x04,
    0xbb,0x71,0x00,0x00,0x00,0x02,0x01,0x6c,0x02,0x07,0xbb,0x6d,0x00,0x00,0x00,0x02,
    0x01,0x6c,0x02,0x06,0xbb,0x69,0x00,0x00,0x00,0x02,0x01,0x6c,0x02,0x05,0xbb,0x5f,
    0x00,0x00,0x00,0x02,0x01,0x6c,0x02,0x02,0xbb,0x5b,0x00,0x00,0x00,0x02,0x01,0x6c,
    0x02,0x03,0xbb,0x57,0x00,0x00,0x00,0x02,0x01,0x6c,0x02,0x09,0xbb,0x4d,0x00,0x00,
    0x00,0x02,0x01,0x6c,0x02,0x0d,0xbb,0x49,0x00,0x00,0x00,0x02,0x01,0x6c,0x02,0x0e,
    0xbb,0x3f,0x00,0x00,0x00,0x02,0x01,0x6c,0x02,0x20,0xbb,0x3b,0x00,0x00,0x00,0x02,
    0x01,0x6c,0x02,0x0c,0xbb,0x37,0x00,0x00,0x00,0x02,0x01,0x71,0x00,0xff,0x00,0x5a,
    0x00,0x71,0x00,0xd7,0x03,0x5a,0x00,0x71,0x00,0x9f,0x0f,0x5a,0x00,0x71,0x00,0x5f,
    0x0d,0x5a,0x00,0x71,0x00,0x6a,0x10,0x5a,0x00,0x71,0x00,0x96,0x0e,0x5a,0x00,0x71,
    0x00,0xc1,0x06,0x5a,0x00,0x71,0x00,0x9e,0x0b,0x5a,0x00,0x71,0x00,0xda,0x04,0x5a,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
};

static const struct fw_patch_profile g_fw_profiles[] = {
    {   /* reference profile */
        .fw_min             = 0x10400000u,
        .fw_max             = 0x10410000u,
        .authid             = 0x4801000000000013ULL,
        .entry_len          = 0x98u,
        .mode_id_max        = 0x4au,
        .perdisp_cfg        = 0x54ULL,
        .targets            = {
            { 0x43, 0x43, 0x44, 6 },
            { 0x08, 0x2e, 0, 0 },
            { 0x02, 0x2c, 0, 2 },
            { 0x36, 0x36, 0x37, 4 },
        },
        .mode_aliases       = g_1040_mode_aliases,
        .n_mode_aliases     = (int)(sizeof g_1040_mode_aliases / sizeof g_1040_mode_aliases[0]),
        .refresh_enums      = g_1040_refresh_enums,
        .n_refresh_enums    = (int)(sizeof g_1040_refresh_enums / sizeof g_1040_refresh_enums[0]),
        .kernel_modetab_rva = 0x13AFD70ULL,
        .perdisp_rva        = 0x1A6DDB0ULL,
        .side_table_rva     = 0x1717760ULL,
        .otg_base_ptr_rva   = 0x2C25168ULL,
        .mon_global_rva     = 0x379e530ULL,
        .proc_name_off      = 0x5DCu,
        .vm_pmap_off        = 0x1D8u,
        .pmap_pml4_off      = 0x20u,
        .pmap_cr3_off       = 0x28u,
        .kpatches           = g_1040_kpatches,
        .n_kpatches         = (int)(sizeof g_1040_kpatches / sizeof g_1040_kpatches[0]),
        .pol_patches        = g_1040_pol_patches,
        .n_pol_patches      = (int)(sizeof g_1040_pol_patches / sizeof g_1040_pol_patches[0]),
        .mon_flag_off       = { 0x78, 0x366, 0x368 },
        .mon_flag_mask      = 3,
        .av_modetab_va      = 0x4DA730ULL,
        .av_bw_va           = 0x45A765ULL,
        .av_bw_orig         = g_1040_av_bw_orig,
        .av_bw_new          = g_1040_av_bw_new,
        .av_bw_len          = 7,
        .vo_refresh_va      = { 0x4f0fd0ULL, 0x4f1210ULL, 0x200044980ULL, 0x200044bc0ULL },
        .edid_copies        = { 0x2000046ddULL, 0x7eedaf040ULL },
        .reg_videoout       = 0x0A030000u,
        .vo_site1_off       = 0x164dd,
        .vo_site2_off       = 0x11da0,
        .vo_o1              = { 0xb8,0x08,0x01,0x00,0x00,0xe9,0x19,0x01,0x00,0x00 },
        .vo_n1              = { 0xb8,0x01,0x00,0x00,0x00,0xe9,0x1f,0x01,0x00,0x00 },
        .vo_o2              = { 0x55,0x48,0x89,0xe5,0x41,0x57,0x41,0x56 },
        .hbc_magic          = g_1040_hbc_magic,
        .hbc_stock          = g_1040_hbc_stock,
        .hbc_stock_len      = (uint32_t)sizeof g_1040_hbc_stock,
        .hbc_patched        = g_1040_hbc_patched,
        .hbc_patched_len    = (uint32_t)sizeof g_1040_hbc_patched,
        .hbc_fn27269_off    = 0x4c470dULL,
        .hbc_fn27346_off    = 0x4c708fULL,
        .hbc_file_len       = 0x4e089cu,
    },
};

static const struct fw_patch_profile *patch_profile(void) {
    uint32_t fw = kernel_get_fw_version() & 0xffff0000u;
    for (size_t i = 0; i < sizeof g_fw_profiles / sizeof g_fw_profiles[0]; i++)
        if (fw >= g_fw_profiles[i].fw_min && fw < g_fw_profiles[i].fw_max) return &g_fw_profiles[i];
    return 0;
}

#endif /* AVSEL_FW_PROFILE_DEFINED */

#ifndef AVSEL_PROFILE_ONLY

static volatile int g_game_seen;

/* SceAvControlRefreshRate enum values from the firmware profile; 0 = none. */
static uint32_t refresh_enum_of(const struct fw_patch_profile *p, float f) {
    float best = 0.35f;
    uint32_t e = 0;
    if (!p || !p->refresh_enums) return 0;
    for (int i = 0; i < p->n_refresh_enums; i++) {
        float d = f - p->refresh_enums[i].f; if (d < 0.0f) d = -d;
        if (d < best) { best = d; e = p->refresh_enums[i].enum_id; }
    }
    return e;
}

static int is_vo_mode_struct(const uint32_t v[8]) {
    if (v[0] < 1 || v[0] > 4) return 0;
    if (v[1] < 1 || v[1] > 2) return 0;
    if (v[2] > 0x20 || v[3] > 0x40) return 0;
    if (!(v[4] <= 40 || v[4] == 0xffffffffu)) return 0;
    if (v[5] > 0x80) return 0;
    if (!(v[6] <= 4 || v[6] == 255)) return 0;
    if (!(v[7] == 0 || v[7] == 0xffffffffu)) return 0;
    return 1;
}

static void patch_refresh_enum(const struct fw_patch_profile *p, float f) {
    uint32_t e = refresh_enum_of(p, f);
    int quiet = 0, total = 0;
    if (!e || !g_ucr3) return;
    for (int round = 0; round < 20 && quiet < 4; round++) {
        int changed = 0;
        for (int i = 0; i < 4; i++) {
            uint32_t v[8];
            if (read_user_range(g_ucr3, p->vo_refresh_va[i] - 0x10ULL, (uint8_t *)v, sizeof v) != 0) continue;
            if (!is_vo_mode_struct(v)) continue;
            uint32_t old = v[4], rb = 0;
            if (old == e) continue;
            if (write_user_range("rfr", g_ucr3, p->vo_refresh_va[i], (const uint8_t *)&e, 4) == 0 &&
                read_user_range(g_ucr3, p->vo_refresh_va[i], (uint8_t *)&rb, 4) == 0 && rb == e) {
                dlog("refresh_enum: %llx %u->%u (round %d)",
                     (unsigned long long)p->vo_refresh_va[i], old, e, round);
                changed = 1;
                total++;
            }
        }
        if (changed) quiet = 0; else quiet++;
        usleep(150000);
    }
    dlog("refresh_enum done: patched=%d quiet=%d", total, quiet);
}

/* AvControl rewrites the cached mode structs after a switch; keep the enum in line
 * with the kernel cfg, only while that cfg is a mode/refresh we know. */
static void *rr_keeper_thread(void *arg) {
    uint32_t last_bad[4] = { 0, 0, 0, 0 };
    (void)arg;
    while (!g_stop) {
        uint32_t mode = 0, pclk = 0, e = 0;
        float refresh = 0.0f;
        const struct fw_patch_profile *p = patch_profile();
        if (g_busy || !p) { sleep_ms(150); continue; }
        if (cfg_get(&mode, &pclk, &refresh) != 0 || mode_to_enum(mode) < 0) { sleep_ms(150); continue; }
        e = refresh_enum_of(p, refresh);
        if (!e) { sleep_ms(150); continue; }
        if (g_ucr3) {
            for (int i = 0; i < 4; i++) {
                uint32_t v[8], rb = 0;
                if (read_user_range(g_ucr3, p->vo_refresh_va[i] - 0x10ULL, (uint8_t *)v, sizeof v) != 0) continue;
                if (!is_vo_mode_struct(v)) continue;
                uint32_t old = v[4];
                if (old == e) { last_bad[i] = 0; continue; }
                if (write_user_range("rrk", g_ucr3, p->vo_refresh_va[i], (const uint8_t *)&e, 4) == 0 &&
                    read_user_range(g_ucr3, p->vo_refresh_va[i], (uint8_t *)&rb, 4) == 0 && rb == e) {
                    if (last_bad[i] != old)
                        dlog("rr_keeper: %llx %u->%u", (unsigned long long)p->vo_refresh_va[i], old, e);
                    last_bad[i] = old;
                }
            }
        }
        sleep_ms(150);
    }
    return 0;
}

/* High refresh capability: OR the flag bits in the kernel MonitorInfo global,
 * byte by byte so a concurrent EDID parse is not clobbered. */
static void patch_monitor_info(const struct fw_patch_profile *p, float f) {
    uint64_t va = g_ktext + p->mon_global_rva;
    (void)f;
    int need = 0;
    uint8_t old[3] = {0,0,0}, cur = 0;
    for (int i = 0; i < 3; i++) {
        if (kernel_copyout((intptr_t)(va + p->mon_flag_off[i]), &old[i], 1) != 0 ||
            (old[i] & p->mon_flag_mask) != p->mon_flag_mask) need = 1;
    }
    if (!need) { dlog("moninfo: already patched"); return; }
    {
        int fd = open("/data/moninfo_backup.bin", O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (fd >= 0) { (void)write(fd, old, 3); close(fd); }
    }
    for (int i = 0; i < 3; i++) {
        if (kernel_copyout((intptr_t)(va + p->mon_flag_off[i]), &cur, 1) != 0) { dlog("moninfo: read FAIL"); continue; }
        uint8_t nv = (uint8_t)(cur | p->mon_flag_mask);
        if (nv == cur) continue;
        if (kernel_copyin(&nv, (intptr_t)(va + p->mon_flag_off[i]), 1) == 0 &&
            kernel_copyout((intptr_t)(va + p->mon_flag_off[i]), &cur, 1) == 0 && cur == nv)
            dlog("moninfo: %x %02x->%02x ok", p->mon_flag_off[i], old[i], nv);
        else dlog("moninfo: %x write/verify FAIL", p->mon_flag_off[i]);
    }
}

/* EDID copies in AvControl: bump the Display Range Limits maxV to 120 (base block only). */
static void patch_edid_copies(const struct fw_patch_profile *p, float f) {
    (void)f;
    if (!g_ucr3) return;
    for (int i = 0; i < 2; i++) {
        uint8_t e[128], rb[128];
        uint64_t va = p->edid_copies[i];
        if (read_user_range(g_ucr3, va, e, sizeof e) != 0) { dlog("edid: %llx read FAIL", (unsigned long long)va); continue; }
        if (memcmp(e, "\x00\xff\xff\xff\xff\xff\xff\x00", 8) != 0) { dlog("edid: %llx no sig", (unsigned long long)va); continue; }
        int changed = 0;
        for (int k = 0; k < 4; k++) {
            uint8_t *d = e + 0x36 + k * 18;
            if (d[0] == 0 && d[1] == 0 && d[3] == 0xfd && d[6] < 120) { d[6] = 120; changed = 1; }
        }
        if (!changed) continue;
        e[127] = 0;
        unsigned s = 0;
        for (int j = 0; j < 127; j++) s += e[j];
        e[127] = (uint8_t)((256 - (s & 0xff)) & 0xff);
        if (write_user_range("edid", g_ucr3, va, e, sizeof e) == 0 &&
            read_user_range(g_ucr3, va, rb, sizeof rb) == 0 && memcmp(rb, e, sizeof e) == 0)
            dlog("edid: %llx maxV->120 readback=ok", (unsigned long long)va);
        else dlog("edid: %llx write FAIL", (unsigned long long)va);
    }
}

/* ---- in-game libSceVideoOut (IsOutputSupported(15)=1, ConfigureOutput(15)=0) ---- */

static int vo_list_eboot(const struct fw_patch_profile *prof, pid_t *pids, int max) {
    uint32_t noff = prof->proc_name_off;
    uint64_t p = 0; int n = 0;
    if (kernel_copyout(KERNEL_ADDRESS_ALLPROC, &p, 8) != 0 || !p)
        p = (uint64_t)kernel_get_proc(0);
    for (int i = 0; i < 4096 && p && n < max; i++) {
        char name[32]; pid_t pid = 0; uint64_t next = 0;
        memset(name, 0, sizeof name);
        (void)kernel_copyout((intptr_t)(p + noff), name, sizeof name);
        name[31] = '\0';
        (void)kernel_copyout((intptr_t)(p + KERNEL_OFFSET_PROC_P_PID), &pid, 4);
        if (starts_with(name, "eboot")) pids[n++] = pid;
        if (kernel_copyout((intptr_t)p, &next, 8) != 0 || next == p) break;
        p = next;
    }
    return n;
}

static void vo_backup(const char *path, pid_t pid, uint64_t base, const uint8_t *bytes, int len) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    (void)write(fd, &pid, sizeof pid);
    (void)write(fd, &base, 8);
    (void)write(fd, bytes, (size_t)len);
    close(fd);
}

static void vo_patch_game_locked(pid_t pid, const struct fw_patch_profile *p) {
    uint32_t h = 0;
    uint64_t proc = (uint64_t)kernel_get_proc(pid);
    uint64_t base = 0, cr3 = 0;
    if (!proc) return;
    if (kernel_dynlib_handle(pid, "libSceVideoOut.sprx", &h) != 0 || !h) return;
    intptr_t mb = kernel_dynlib_mapbase_addr(pid, h);
    if (mb <= 0) return;
    base = (uint64_t)mb;
    if (proc_cr3(proc, &cr3) != 0) return;

    uint8_t cur1[10];
    uint64_t s1 = base + p->vo_site1_off;
    if (read_user_range(cr3, s1, cur1, 10) == 0 && memcmp(cur1, p->vo_o1, 10) == 0) {
        vo_backup("/data/vo_patch_backup.bin", pid, base, p->vo_o1, 10);
        int rc = write_user_range("vo1", cr3, s1, p->vo_n1, 10);
        uint8_t rb[10];
        int rrc = read_user_range(cr3, s1, rb, 10);
        int ok = (rc == 0 && rrc == 0 && memcmp(rb, p->vo_n1, 10) == 0);
        if (!ok) (void)write_user_range("vo1_undo", cr3, s1, p->vo_o1, 10);
        dlog("vo: IsOutputSupported patch pid=%d base=0x%llx rc=%d verify=%d%s",
             (int)pid, (unsigned long long)base, rc, ok, ok ? "" : " (rolled back)");
    }

    uint8_t cur2[8];
    uint64_t s2 = base + p->vo_site2_off;
    if (read_user_range(cr3, s2, cur2, 8) == 0 && memcmp(cur2, p->vo_o2, 8) == 0) {
        uint64_t caveva = 0;
        uint8_t pg[0x1000];
        for (uint64_t pa = base; pa < base + 0x60000ULL && !caveva; pa += 0x1000) {
            if (read_user_range(cr3, pa, pg, 0x1000) != 0) continue;
            for (int o = 0; o + 24 <= 0x1000; o++) {
                int ok = 1;
                for (int i2 = 0; i2 < 24; i2++)
                    if (pg[o+i2] != 0xcc && pg[o+i2] != 0x00 && pg[o+i2] != 0x90) { ok = 0; break; }
                if (ok) { caveva = pa + (uint64_t)o; break; }
            }
        }
        if (!caveva) { dlog("vo: no cave pid=%d", (int)pid); return; }
        uint8_t sc[32]; int k = 0;
        sc[k++] = 0x48; sc[k++] = 0x83; sc[k++] = 0xfe; sc[k++] = 0x0f; /* cmp rsi,0xf */
        sc[k++] = 0x75; sc[k++] = 0x03; sc[k++] = 0x31; sc[k++] = 0xc0; sc[k++] = 0xc3;
        sc[k++] = 0x55; sc[k++] = 0x48; sc[k++] = 0x89; sc[k++] = 0xe5;
        sc[k++] = 0x41; sc[k++] = 0x57; sc[k++] = 0x41; sc[k++] = 0x56;
        sc[k++] = 0xe9; int32_t relpos = k; k += 4;
        int32_t rj = (int32_t)((base + p->vo_site2_off + 8ULL) - (caveva + (uint64_t)k));
        memcpy(sc + relpos, &rj, 4);
        int rc = write_user_range("sc", cr3, caveva, sc, k);
        uint8_t rb[32];
        int rrc = read_user_range(cr3, caveva, rb, k);
        if (rc != 0 || rrc != 0 || memcmp(rb, sc, k) != 0) { dlog("vo: cave write FAIL pid=%d", (int)pid); return; }
        uint8_t jmp[8] = {0xe9,0,0,0,0,0x90,0x90,0x90};
        int32_t r = (int32_t)(caveva - (s2 + 5));
        memcpy(jmp + 1, &r, 4);
        vo_backup("/data/voconf_backup.bin", pid, base, p->vo_o2, 8);
        rc = write_user_range("site", cr3, s2, jmp, 8);
        uint8_t rb2[8];
        int rrc2 = read_user_range(cr3, s2, rb2, 8);
        int ok2 = (rc == 0 && rrc2 == 0 && memcmp(rb2, jmp, 8) == 0);
        if (!ok2) (void)write_user_range("site_undo", cr3, s2, p->vo_o2, 8);
        dlog("vo: ConfigureOutput patch pid=%d cave=0x%llx rc=%d verify=%d%s",
             (int)pid, (unsigned long long)caveva, rc, ok2, ok2 ? "" : " (rolled back)");
    }
}

/* Freeze the game process while its code is patched (SIGSTOP/SIGCONT);
 * a live thread must not run half-written instructions. */
static void vo_patch_game_locked(pid_t pid, const struct fw_patch_profile *p);
static void vo_unpatch_game_locked(pid_t pid, const struct fw_patch_profile *p);
static int vo_freeze(pid_t pid) {
    int rc = kill(pid, SIGSTOP);
    if (rc == 0) sleep_ms(5);
    return rc == 0;
}
static void vo_thaw(pid_t pid) {
    (void)kill(pid, SIGCONT);
}
/* Cheap pre-check so the process is only frozen when a write is actually needed. */
static int vo_check(pid_t pid, const struct fw_patch_profile *p, int *need_patch, int *need_unpatch) {
    uint64_t proc = (uint64_t)kernel_get_proc(pid);
    uint32_t h = 0;
    uint64_t base = 0, cr3 = 0;
    *need_patch = *need_unpatch = 0;
    static pid_t dbg_pid;
    if (!proc) { if (dbg_pid != pid) { dbg_pid = pid; dlog("vo: pid=%d no proc", (int)pid); } return -1; }
    if (kernel_dynlib_handle(pid, "libSceVideoOut.sprx", &h) != 0 || !h) {
        if (dbg_pid != pid) { dbg_pid = pid; dlog("vo: pid=%d no lib handle h=%u", (int)pid, (unsigned)h); }
        return -1;
    }
    intptr_t mb = kernel_dynlib_mapbase_addr(pid, h);
    if (mb <= 0) { if (dbg_pid != pid) { dbg_pid = pid; dlog("vo: pid=%d mapbase=%lld h=%u", (int)pid, (long long)mb, (unsigned)h); } return -1; }
    base = (uint64_t)mb;
    if (proc_cr3(proc, &cr3) != 0) { if (dbg_pid != pid) { dbg_pid = pid; dlog("vo: pid=%d no cr3 base=0x%llx", (int)pid, (unsigned long long)base); } return -1; }
    uint8_t c1[10], c2[8];
    int r1 = read_user_range(cr3, base + p->vo_site1_off, c1, 10);
    int r2 = read_user_range(cr3, base + p->vo_site2_off, c2, 8);
    if (dbg_pid != pid) { dbg_pid = pid; dlog("vo: pid=%d base=0x%llx cr3=0x%llx r1=%d r2=%d c1=%02x%02x%02x c2=%02x%02x", (int)pid, (unsigned long long)base, (unsigned long long)cr3, r1, r2, c1[0], c1[1], c1[2], c2[0], c2[1]); }
    if (r1 == 0) {
        if (memcmp(c1, p->vo_o1, 10) == 0) *need_patch = 1;
        else if (memcmp(c1, p->vo_n1, 10) == 0) *need_unpatch = 1;
    }
    if (r2 == 0) {
        if (memcmp(c2, p->vo_o2, 8) == 0) *need_patch = 1;
        else if (c2[0] == 0xe9) *need_unpatch = 1;
    }
    return 0;
}
/* Do NOT SIGSTOP the game here: an external launcher stops/resumes it while
 * patching at launch; our SIGCONT would resume it mid-write -> panic. */
static void vo_patch_game(pid_t pid, const struct fw_patch_profile *p) {
    int np = 0, nu = 0;
    if (vo_check(pid, p, &np, &nu) != 0 || !np) return;
    vo_patch_game_locked(pid, p);
}
static void vo_unpatch_game(pid_t pid, const struct fw_patch_profile *p) {
    int np = 0, nu = 0;
    if (vo_check(pid, p, &np, &nu) != 0 || !nu) return;
    vo_unpatch_game_locked(pid, p);
}

/* Restore the original libSceVideoOut bytes when the output is low refresh,
 * so the game-facing capability follows the actual refresh. */
static void vo_unpatch_game_locked(pid_t pid, const struct fw_patch_profile *p) {
    uint32_t h = 0;
    uint64_t proc = (uint64_t)kernel_get_proc(pid);
    uint64_t base = 0, cr3 = 0;
    if (!proc) return;
    if (kernel_dynlib_handle(pid, "libSceVideoOut.sprx", &h) != 0 || !h) return;
    intptr_t mb = kernel_dynlib_mapbase_addr(pid, h);
    if (mb <= 0) return;
    base = (uint64_t)mb;
    if (proc_cr3(proc, &cr3) != 0) return;
    uint8_t cur[10];
    if (read_user_range(cr3, base + p->vo_site1_off, cur, 10) == 0 && memcmp(cur, p->vo_n1, 10) == 0) {
        int rc = write_user_range("vo1_u", cr3, base + p->vo_site1_off, p->vo_o1, 10);
        dlog("vo: IsOutputSupported unpatched pid=%d rc=%d", (int)pid, rc);
    }
    uint8_t cur2[8];
    if (read_user_range(cr3, base + p->vo_site2_off, cur2, 8) == 0 && cur2[0] == 0xe9) {
        int rc = write_user_range("vo2_u", cr3, base + p->vo_site2_off, p->vo_o2, 8);
        dlog("vo: ConfigureOutput unpatched pid=%d rc=%d", (int)pid, rc);
    }
}

static void *vo_keeper_thread(void *arg) {
    (void)arg;
    int low_run = 0;
    while (!g_stop) {
        const struct fw_patch_profile *p = patch_profile();
        uint32_t mode = 0, pclk = 0;
        float refresh = 0.0f;
        if (g_busy || !p) { sleep_ms(500); continue; }
        if (cfg_get(&mode, &pclk, &refresh) != 0) { sleep_ms(500); continue; }
        if (!(refresh >= 20.0f && refresh <= 300.0f)) { sleep_ms(100); continue; }
        int hfr = (refresh > 61.0f);
        if (hfr) low_run = 0;
        else if (low_run < 100) low_run++;
        /* Patch fast; unpatch a live game only after 1 s of stable low refresh. */
        if (hfr || low_run >= 10) {
            pid_t pids[16];
            int n = vo_list_eboot(p, pids, 16);
            g_game_seen = n > 0;
            for (int i = 0; i < n; i++) {
                if (hfr) vo_patch_game(pids[i], p);
                else vo_unpatch_game(pids[i], p);
            }
        }
        sleep_ms(hfr ? 25 : 100);
    }
    return 0;
}


/* ---- Settings UI: refresh label patch (Hermes HBC bundle) ---- */
#define HBC_MAGIC_LEN 12u
#define HBC_BUF_MAX   512u
static uint8_t g_hbc_scanbuf[65536];

static int hbc_scan_phys(const struct fw_patch_profile *prof, uint64_t cr3_pa,
                         uint64_t pa, uint64_t va, uint64_t size, uint64_t *out_va) {
    uint32_t slen;
    if (!prof->hbc_magic || !prof->hbc_stock || !prof->hbc_patched ||
        prof->hbc_stock_len == 0 || prof->hbc_stock_len > HBC_MAGIC_LEN ||
        prof->hbc_patched_len < prof->hbc_stock_len)
        return -1;
    slen = prof->hbc_stock_len;
    for (uint64_t o = 0; o < size; o += sizeof g_hbc_scanbuf) {
        uint64_t n = size - o;
        if (n > sizeof g_hbc_scanbuf) n = sizeof g_hbc_scanbuf;
        if (kernel_copyout((intptr_t)(g_dmap + pa + o), g_hbc_scanbuf, (size_t)n) != 0) continue;
        for (uint64_t k = 0; k + HBC_MAGIC_LEN <= n; k++)
            if (!memcmp(g_hbc_scanbuf + k, prof->hbc_magic, HBC_MAGIC_LEN)) {
                uint64_t cva = va + o + k;
                uint8_t hd[0x24], fn12[HBC_MAGIC_LEN];
                if (read_user_range(cr3_pa, cva, hd, sizeof hd) == 0 &&
                    rd32(hd, 0x20) == prof->hbc_file_len &&
                    read_user_range(cr3_pa, cva + prof->hbc_fn27269_off, fn12, HBC_MAGIC_LEN) == 0 &&
                    (memcmp(fn12, prof->hbc_stock, slen) == 0 ||
                     memcmp(fn12, prof->hbc_patched, slen) == 0)) { *out_va = cva; return 0; }
            }
    }
    return -1;
}

static int hbc_scan(const struct fw_patch_profile *prof, uint64_t cr3_pa, uint64_t *out_va) {
    uint64_t pm = cr3_pa & PAMASK;
    for (uint64_t i4 = 0; i4 < 256; i4++) {
        uint64_t e4;
        if (kernel_copyout((intptr_t)(g_dmap + pm + i4 * 8), &e4, 8) != 0 || !(e4 & 1) || (e4 & 0x80)) continue;
        uint64_t t4 = e4 & PAMASK;
        for (uint64_t i3 = 0; i3 < 512; i3++) {
            uint64_t e3;
            if (g_stop || g_game_seen) return -1;
            if (kernel_copyout((intptr_t)(g_dmap + t4 + i3 * 8), &e3, 8) != 0 || !(e3 & 1) || (e3 & 0x80)) continue;
            uint64_t t3 = e3 & PAMASK;
            for (uint64_t i2 = 0; i2 < 512; i2++) {
                uint64_t e2;
                if (kernel_copyout((intptr_t)(g_dmap + t3 + i2 * 8), &e2, 8) != 0 || !(e2 & 1)) continue;
                uint64_t va2 = (i4 << 39) | (i3 << 30) | (i2 << 21);
                if (e2 & 0x80) {
                    if (hbc_scan_phys(prof, cr3_pa, e2 & 0x000FFFFFFFE00000ULL, va2, 0x200000ULL, out_va) == 0) return 0;
                    continue;
                }
                uint64_t t2 = e2 & PAMASK;
                for (uint64_t i1 = 0; i1 < 512; i1++) {
                    uint64_t e1;
                    if (g_stop || g_game_seen) return -1;
                    if (kernel_copyout((intptr_t)(g_dmap + t2 + i1 * 8), &e1, 8) != 0 || !(e1 & 1) || (e1 & 0x80)) continue;
                    if (hbc_scan_phys(prof, cr3_pa, e1 & PAMASK, va2 | (i1 << 12), 4096, out_va) == 0) return 0;
                }
            }
        }
    }
    return -1;
}

static pid_t hbc_find_shellui(const struct fw_patch_profile *prof) {
    uint32_t noff = prof->proc_name_off;
    uint64_t p = 0;
    if (kernel_copyout(KERNEL_ADDRESS_ALLPROC, &p, 8) != 0 || !p) p = (uint64_t)kernel_get_proc(0);
    for (int i = 0; i < 4096 && p; i++) {
        char name[32]; pid_t pid = 0; uint64_t next = 0;
        memset(name, 0, sizeof name);
        (void)kernel_copyout((intptr_t)(p + noff), name, sizeof name);
        name[31] = 0;
        (void)kernel_copyout((intptr_t)(p + KERNEL_OFFSET_PROC_P_PID), &pid, 4);
        if (starts_with(name, "SceShellUI")) return pid;
        if (kernel_copyout((intptr_t)p, &next, 8) != 0 || next == p) break;
        p = next;
    }
    return -1;
}

static uint64_t hbc_hint_read(void) {
    uint64_t v = 0;
    int fd = open("/data/hbc_va.bin", O_RDONLY);
    if (fd >= 0) { if (read(fd, &v, 8) != 8) v = 0; close(fd); }
    return v;
}
static void hbc_hint_write(uint64_t v) {
    int fd = open("/data/hbc_va.bin", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) { (void)write(fd, &v, 8); close(fd); }
}
static void *hbc_keeper_thread(void *arg) {
    (void)arg;
    uint64_t va_cache = 0;
    int hint_tried = 0;
    int last_state = -1;
    int scan_wait = 1;
    dlog("hbc: keeper start");
    while (!g_stop) {
        const struct fw_patch_profile *p = patch_profile();
        if (!p) { sleep_ms(1000); continue; }
        if (!p->hbc_magic || !p->hbc_stock || !p->hbc_patched ||
            p->hbc_stock_len == 0 || p->hbc_stock_len > HBC_MAGIC_LEN ||
            p->hbc_patched_len < p->hbc_stock_len || p->hbc_patched_len > HBC_BUF_MAX) {
            sleep_ms(1000); continue;
        }
        if (g_busy) { sleep_ms(500); continue; }
        pid_t pid = hbc_find_shellui(p);
        uint64_t proc = pid > 0 ? (uint64_t)kernel_get_proc(pid) : 0;
        uint64_t cr3 = 0;
        if (!proc || proc_cr3(proc, &cr3) != 0) { sleep_ms(1000); continue; }
        {
            pid_t gp[4];
            if (vo_list_eboot(p, gp, 4) > 0) { sleep_ms(500); continue; } /* game running: do not scan */
        }
        uint8_t h[HBC_MAGIC_LEN];
        if (!va_cache && !hint_tried) { hint_tried = 1; va_cache = hbc_hint_read(); }
        if (!va_cache || read_user_range(cr3, va_cache, h, HBC_MAGIC_LEN) != 0 ||
            memcmp(h, p->hbc_magic, HBC_MAGIC_LEN) != 0) {
            va_cache = 0;
            dlog("hbc: scanning pid=%d cr3=0x%llx", (int)pid, (unsigned long long)cr3);
            if (hbc_scan(p, cr3, &va_cache) != 0) {
                dlog("hbc: scan not found");
                if (scan_wait < 15) scan_wait += 2;
                sleep_ms(scan_wait * 1000);
                continue;
            }
            scan_wait = 1;
            hbc_hint_write(va_cache);
            {
                uint8_t hd[0x28];
                if (read_user_range(cr3, va_cache, hd, sizeof hd) == 0)
                    dlog("hbc: bundle at 0x%llx (pid %d) hdr=%02x%02x%02x%02x.. len=%02x%02x%02x%02x",
                         (unsigned long long)va_cache, (int)pid, hd[0],hd[1],hd[2],hd[3],
                         hd[0x20],hd[0x21],hd[0x22],hd[0x23]);
                else dlog("hbc: bundle at 0x%llx (pid %d) hdr read FAIL", (unsigned long long)va_cache, (int)pid);
            }
        }
        const uint64_t hbc_offs[1] = { p->hbc_fn27269_off }; /* 27346 has env idx 5, skipped */
        int all_patched = 1;
        for (int fi = 0; fi < 1; fi++) {
            uint8_t fn[HBC_MAGIC_LEN];
            uint64_t fva = va_cache + hbc_offs[fi];
            int plen = (int)p->hbc_patched_len;
            int slen = (int)p->hbc_stock_len;
            if (read_user_range(cr3, fva, fn, HBC_MAGIC_LEN) != 0) {
                /* ShellUI freed/re-decrypted the bundle: drop the cached VA and rescan. */
                if (last_state != 3) dlog("hbc: fn read FAIL va=0x%llx (rescan)", (unsigned long long)fva);
                last_state = 3;
                all_patched = 0; va_cache = 0; sleep_ms(200);
                break;
            }
            uint8_t cur[HBC_BUF_MAX];
            int crc = read_user_range(cr3, fva, cur, plen);
            int is_patched = crc == 0 && memcmp(cur, p->hbc_patched, (size_t)plen) == 0;
            int is_stock = crc == 0 && memcmp(cur, p->hbc_stock, (size_t)slen) == 0;
            int is_patched_prefix = crc == 0 && memcmp(cur, p->hbc_patched, (size_t)slen) == 0;
            if (is_patched) continue;
            all_patched = 0;
            if (!is_stock && !is_patched_prefix) {
                if (last_state != 2) {
                    dlog("hbc: fn unknown off=0x%llx %02x%02x%02x%02x",
                         (unsigned long long)hbc_offs[fi], cur[0], cur[1], cur[2], cur[3]);
                    last_state = 2;
                }
                continue;
            }
            if (!vo_freeze(pid)) { /* ShellUI must not run half-written bytecode */
                dlog("hbc: freeze FAIL pid=%d (rescan)", (int)pid);
                va_cache = 0; sleep_ms(200);
                break;
            }
            /* Re-read under freeze before writing anything. */
            {
                uint8_t m[HBC_MAGIC_LEN], fn2[HBC_MAGIC_LEN];
                int okhdr = read_user_range(cr3, va_cache, m, HBC_MAGIC_LEN) == 0 &&
                            memcmp(m, p->hbc_magic, HBC_MAGIC_LEN) == 0 &&
                            read_user_range(cr3, fva, fn2, HBC_MAGIC_LEN) == 0 &&
                            (memcmp(fn2, p->hbc_stock, (size_t)slen) == 0 ||
                             memcmp(fn2, p->hbc_patched, (size_t)slen) == 0);
                if (!okhdr) {
                    vo_thaw(pid);
                    dlog("hbc: post-freeze check FAIL va=0x%llx (rescan)", (unsigned long long)va_cache);
                    va_cache = 0; sleep_ms(200);
                    break;
                }
            }
            uint8_t saved[HBC_BUF_MAX];
            if (read_user_range(cr3, fva, saved, plen) != 0) {
                vo_thaw(pid);
                dlog("hbc: save FAIL off=0x%llx (rescan)", (unsigned long long)hbc_offs[fi]);
                va_cache = 0; sleep_ms(200);
                break;
            }
            int rc = 0;
            for (int o = 0; o < plen && rc == 0; o += 256) {
                int n = plen - o;
                if (n > 256) n = 256; /* write_user_range readback is 256-byte capped */
                rc = write_user_range("hbc", cr3, fva + (uint64_t)o, p->hbc_patched + o, n);
            }
            uint8_t rb[HBC_BUF_MAX];
            int rrc = read_user_range(cr3, fva, rb, plen);
            int ok = rc == 0 && rrc == 0 && memcmp(rb, p->hbc_patched, (size_t)plen) == 0;
            int restored = 1;
            if (!ok) {
                int urc = 0;
                for (int o = 0; o < plen && urc == 0; o += 256) {
                    int n = plen - o;
                    if (n > 256) n = 256;
                    urc = write_user_range("hbc_undo", cr3, fva + (uint64_t)o, saved + o, n);
                }
                uint8_t rb2[HBC_BUF_MAX];
                int vrc = read_user_range(cr3, fva, rb2, plen);
                restored = urc == 0 && vrc == 0 && memcmp(rb2, saved, (size_t)plen) == 0;
            }
            vo_thaw(pid);
            dlog("hbc: fn patch off=0x%llx rc=%d verify=%d restored=%d",
                 (unsigned long long)hbc_offs[fi], rc, ok, restored);
            last_state = ok ? 0 : 4;
        }
        if (all_patched && last_state != 1) {
            uint8_t rb[HBC_BUF_MAX];
            int rrc = read_user_range(cr3, va_cache + p->hbc_fn27269_off, rb, (int)p->hbc_patched_len);
            dlog("hbc: present va=0x%llx verify=%d", (unsigned long long)va_cache,
                 rrc == 0 && memcmp(rb, p->hbc_patched, p->hbc_patched_len) == 0);
            last_state = 1;
        }
        sleep_ms(1000);
    }
    return 0;
}

static void patches_on_apply(float f) {
    const struct fw_patch_profile *p = patch_profile();
    if (!p) { dlog("patches: no profile for fw %08x", kernel_get_fw_version()); return; }
    patch_refresh_enum(p, f);
    patch_monitor_info(p, f);
    patch_edid_copies(p, f);
}

static void patches_start(void) {
    static pthread_t rr_th, vo_th, hbc_th;
    const struct fw_patch_profile *p = patch_profile();
    if (!p) {
        dlog("patches: no firmware profile for fw %08x, kernel/AvControl/HV patches disabled",
             kernel_get_fw_version());
        return;
    }
    patch_monitor_info(p, 120.0f);
    patch_edid_copies(p, 120.0f);
    (void)pthread_create(&rr_th, 0, rr_keeper_thread, 0);
    (void)pthread_create(&vo_th, 0, vo_keeper_thread, 0);
    (void)pthread_create(&hbc_th, 0, hbc_keeper_thread, 0);
}

#endif /* AVSEL_PROFILE_ONLY */
