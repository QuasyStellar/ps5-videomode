# Porting ps5-videomode to another firmware

Firmware-specific addresses, patch sites and bytes, plus the mode-id/enum/HBC tables, are kept
in one table: `struct fw_patch_profile g_fw_profiles[]` in `payloads/avsel/patches.c`. Selecting
a firmware (`patch_profile()`, matched against `kernel_get_fw_version() & 0xffff0000`) drives
every consumer:

- `payloads/videomode/fixes.c` - kernel / AvControl patches applied at start (phase 1 kernel
  pclk / mode-id gates, phase 1d VSync polarity hooks, phase 2 EDID max TMDS, phase 3 bandwidth
  bypass, phase 5 Home shortcut).
- `payloads/avsel/avsel.c` - mode engine: writes the kernel and AvControl mode tables and
  re-applies the mode through RegMgr.
- `payloads/avsel/avseld.c` - daemon (port 9094, rollback watchdog, autoload, status/entry/dcfg
  diagnostics, raw OTG readback).
- `payloads/avsel/patches.c` - profile table plus profile-selected runtime patches (AvControl
  refresh enum, kernel MonitorInfo flags, EDID copies, in-game `libSceVideoOut`, HBC label).

`patch_profile()` returns `NULL` for an unknown firmware. In that case `fixes.c` skips kernel and
AvControl patches with a clear log line (the Home shortcut step still runs), `patches.c` does
not start its keeper threads or apply patches, `avseld.c` returns `E_UNSUPPORTED` for apply, and
the daemon still starts and serves its listener (`list` responds; `status` reports `E_KERNEL`
because the mode cfg cannot be read). Do not invent values for an untested firmware: leave it
unmatched until its profile is derived.

Everything below documents the reference firmware. When porting, dump the new firmware's
kernel text and the running `SceSysAvControl` / `libSceVideoOut`, run the payload with the
reference constants, read `/data/videomode.log` and `/data/avseld.log` - every check logs `FAIL` /
`MISMATCH` when the expected bytes are not there, so nothing is written blindly.

## 1. Firmware profile (`payloads/avsel/patches.c`)

`struct fw_patch_site` describes one patch site (`name`, `rva`/VA, expected `orig` bytes,
patched `patch` bytes, `len`). Patch arrays and byte blobs are defined next to the table and
referenced from the profile entry.

| Field | Reference | Meaning / how to find it |
|---|---|---|
| `fw_min`, `fw_max` | `0x10400000`, `0x10410000` | `kernel_get_fw_version() & 0xffff0000` range `[min, max)` |
| `kernel_modetab_rva` | `0x13AFD70` | kernel mode table; `avsel.c`/`avseld.c` copy a source entry into a slot and back up the original. Find the code that returns the current display mode table (`0x4DA730` in AvControl is the same table); check `entry_usable` (`hact>=320`, `vact>=200`, `+0x00/+0x54/+0x58` non-zero) |
| `entry_len` | `0x98` | mode-table entry stride (kernel table and AvControl copy) |
| `mode_id_max` | `0x4a` | valid DCE mode IDs are `< mode_id_max`; used by `mode_geom()` before reading a table entry |
| `perdisp_rva` | `0x1A6DDB0` | per-display cfg block; active config is at `perdisp_cfg` (`+0x54`): `+0x0C` mode id (u32), `+0x10` pclk (kHz), `+0x38` refresh (float). `cfg_get()` reads it every poll; find the kernel function that fills the "current mode" struct (the same one that serves `sceVideoOutGetCurrentOutputMode`) |
| `perdisp_cfg` | `0x54` | offset of the active cfg inside the per-display block; inside that cfg: `+0x0C` mode id, `+0x10` pclk, `+0x38` refresh |
| `side_table_rva` | `0x1717760` | kernel `side_table[mode_id]` (u32, OTG timing side value consumed by `0x6d8b10` -> `MMIO[0x5047]`); written per slot when a synthesized mode changes vertical timing |
| `otg_base_ptr_rva` | `0x2C25168` | kernel pointer to the OTG MMIO base; `avseld` reads a register per port for `regs` diagnostics. Find the kernel code that writes OTG registers |
| `mon_global_rva` | `0x379e530` | kernel global `SceAvControlMonitorInfo` (0x3ac bytes). `GetMonitorInfo` (AvControl ioctl `0xc0088d0b`) ends in a kernel `memcpy(user, global, 0x3ac)`: find the handler and take the RIP-relative source address |
| `proc_name_off` | `0x5DC` | `struct proc` `p_comm` offset used by process scans (`SceSysAvControl`, `SceShellUI`, `eboot`) |
| `vm_pmap_off` | `0x1D8` | `struct vmspace` `vm_pmap` offset (`VMSPACE_VM_PMAP`) used for page-table walks |
| `pmap_pml4_off` | `0x20` | `struct pmap` `pm_pml4` offset |
| `pmap_cr3_off` | `0x28` | `struct pmap` `pm_cr3` offset |
| `kpatches`, `n_kpatches` | 3 sites (see below) | kernel text patches for phase 1; RVAs are relative to `KERNEL_ADDRESS_TEXT_BASE`, runtime target is `g_ktext + rva` |
| `pol_patches`, `n_pol_patches` | 2 sites (see below) | kernel text patches for phase 1d VSync polarity |
| `mon_flag_off[3]`, `mon_flag_mask` | `{0x78, 0x366, 0x368}`, `3` | MonitorInfo capability flag bytes OR-ed with the mask (all capability bits, not monitor-specific). Find them in the kernel EDID parser (Display Range Limits / max pixel clock checks) |
| `av_modetab_va` | `0x4DA730` | AvControl copy of the mode table (same `entry_len` stride as the kernel table) |
| `av_bw_va`, `av_bw_orig`, `av_bw_new`, `av_bw_len` | `0x45A765`, `49 8d bf 84 00 00 00` -> `e9 c4 01 00 00 90 90`, 7 | phase 3 bandwidth reject site in AvControl (high-refresh modes, `0x802a0012`): `lea rdi,[r15+0x84]` -> `jmp ...; nop; nop` |
| `vo_refresh_va[4]` | `0x4f0fd0`, `0x4f1210`, `0x200044980`, `0x200044bc0` | 4 `SceAvControlVideoOutMode.refreshRate` fields (struct `+0x10`); scan AvControl memory for the 8x u32 struct `{signalEncoding, signalRange, colorimetry, depth, refreshRate, resolution, contentType, reserved}` and keep the four with the current resolution (`0x0b` 1080p, `0x0f` 1440p, `0x09` 720p). `is_vo_mode_struct()` bounds the scan |
| `edid_copies[2]` | `0x2000046dd`, `0x7eedaf040` | AvControl EDID base blocks (`00 FF FF FF FF FF FF 00`); bump Display Range Limits descriptor (`00 00 00 fd`, byte 6 = maxV) to 120. `GetMonitorInfo` uses the kernel global, so the EDID patch is optional - test without it first |
| `reg_videoout` | `0x0A030000` | RegMgr registry key of the display mode (read/write to re-apply the mode) |
| `vo_site1_off`, `vo_site2_off` | `0x164dd`, `0x11da0` | host `libSceVideoOut.sprx` offsets: parse `_DYNAMIC` (`DT_SYMTAB` 6, `DT_STRTAB` 5, `DT_HASH` 4 -> `nchain`), look up `Nv8c-Kb+DUM` (`sceVideoOutIsOutputSupported`) and `w0hLuNarQxY` (`sceVideoOutConfigureOutput`); `site1` is the mode-15 branch, `site2` the prologue |
| `vo_o1[10]`, `vo_n1[10]`, `vo_o2[8]` | `b8 08 01 00 00 e9 19 01 00 00` -> `b8 01 00 00 00 e9 1f 01 00 00`; `55 48 89 e5 41 57 41 56` | expected/patched bytes at `vo_site1_off` and expected prologue at `vo_site2_off`. `IsOutputSupported(15)` forwards to an internal helper; the mode-15 branch returns `0x108` and `bextr` takes bit 8. `ConfigureOutput` prologue is replaced by a code cave stub (`cmp rsi,0xf; jne +3; xor eax,eax; ret; <orig 8 bytes>; jmp site+8`) |
| `hbc_fn27269_off`, `hbc_fn27346_off`, `hbc_file_len` | `0x4c470d`, `0x4c708f`, `0x4e089c` | Hermes HBC (`NPXS40008`, HBC v89) in `SceShellUI`: `fn#27269`/`fn#27346` refresh-enum-to-label functions and bundle `fileLength` at HBC `+0x20` |
| `hbc_magic`, `hbc_stock`, `hbc_stock_len`, `hbc_patched`, `hbc_patched_len` | 12-byte magic `c6 1f bc 03 c1 03 19 1f 59 00 00 00`; 12-byte stock prefix `6a 01 01 29 00 00 2e 02 00 04 34 02`; patched function 313 bytes | HBC bundle signature, stock/patched function bytes (`g_1040_hbc_magic`, `g_1040_hbc_stock`, `g_1040_hbc_patched`) next to the profile; must match the bundle version |
| `targets[FW_RES_COUNT]` | `{0x43,0x43,0x44,6}`, `{0x08,0x2e,0,0}`, `{0x02,0x2c,0,2}`, `{0x36,0x36,0x37,4}` | resolution rows in order 1440p, 1080p, 720p, 2160p (`FW_RES_1440`..`FW_RES_2160`): `slot` DCE mode id, `src_id` stock kernel-table source id, `src_id2` fallback source id (0 = none), `enum_id` host `SceAvControlVideoOutMode.resolution` index |
| `mode_aliases`, `n_mode_aliases` | `0x43/0x44->6`, `0x08/0x09/0x30/0x31->0`, `0x02/0x03/0x0c->2`, `0x0a/0x0b/0x1d/0x1e/0x1f/0x20/0x2f/0x32/0x33/0x34/0x35/0x36/0x37->4` | DCE mode id -> resolution enum mapping used by the engine (`mode_to_enum`/`live_spec`) |
| `refresh_enums`, `n_refresh_enums` | `23.98=1, 50=2, 59.94=3, 24=4, 30=5, 29.97=6, 25=7, 60=9, 48=10, 47.95=11, 100=12, 119.88=13, 120=14, 200=15, 239.76=16, 240=17, 70=31, 75=32, 80=33, 85=34, 89.91=35, 95=36, 11.99=20, 12=21, 14.99=22, 15=23, 119.89=30` | `{f, enum_id}` full `SceAvControlRefreshRate` table (0.35 Hz tolerance; no enum for 144/165 Hz) |
| `authid` | `0x4801000000000013` | ucred auth id passed to `kernel_set_ucred_authid()` before kernel helpers; check it in the SDK for the new firmware |

### 1.1. Kernel text patch sites (`kpatches` and `pol_patches`)

`kpatches` (phase 1, `fixes.c`):

| Name | Reference RVA | Patch |
|---|---|---|
| `C.1_pclk` | `0x0067CB20` | `55 48 89 e5 b0 01` -> `b0 01 c3 90 90 90` (force pclk-limit check to return 1) |
| `C.2b_gate` | `0x0067CEA2` | `0f 83 aa 00 00 00` -> `0f 83 2e 03 00 00` (tv mode-id gate target) |
| `C.3_mode` | `0x002C90D6` | `41 83 7e 0c 4a` -> `... 4c` (accept 1440p mode coefficient) |

`pol_patches` (phase 1d, `fixes.c`):

| Name | Reference RVA | Length | Meaning |
|---|---|---|---|
| `POL.V2h_vsync_handler` | `0x00CB39B0` | 73 | VSync polarity handler shellcode (V+) |
| `POL.V1_vsync_entry` | `0x00A56F40` | 34 | VSync polarity entry (`jmp V2h`) |

The polarity shellcode embeds kernel-relative immediates (base of the kernel data globals; see
`g_1040_pol_v2h_patch` in `patches.c`). If the kernel text base or the order of globals changes,
regenerate the immediates: disassemble the patched call site and convert the original targets
relative to the site.

How to derive kernel patch sites: find each site by its `orig` byte pattern in the new kernel
text (pattern search), check the surrounding function, and only adopt a patch when the meaning
matches (for example an early return of the pclk check). If a pattern matches several sites,
narrow it with the neighbouring bytes.

### 1.2. Values outside the profile

The profile carries the firmware-specific addresses, patch sites/bytes, table layouts, DCE mode
ids/aliases, enum mappings, the refresh-enum table, the HBC bytes, and the ucred auth id. What
stays in code is the field layout inside a mode-table entry (`+0x00`/`+0x54`/`+0x58` clocks,
`+0x20` sync-polarity side value, geometry offsets) and inside the per-display cfg (`+0x0c` mode
id, `+0x10` pclk, `+0x38` refresh). Verify those against the new kernel/AvControl dump; if they
differ, extend the profile rather than hard-coding another firmware range.

### 1.3. Settings label patch (Hermes HBC, `NPXS40008` in `SceShellUI` memory)

`hbc_keeper_thread()` in `patches.c` extends the Settings "current output signal" frequency label:

- Decrypted HBC (`hbc_file_len` bytes, reference: `0x4e089c`) sits in `SceShellUI` memory; scan the
  process page tables for `hbc_magic` with `fileLength@0x20 == hbc_file_len`.
- `fn#27269` @ HBC `+hbc_fn27269_off` (`hbc_patched_len` = 313 B) maps the refresh enum to a
  string; it only knows the 12 enum members present in the HBC. The patch rewrites the whole
  function (same length) to numeric comparisons: keeps stock mappings and adds `32 -> "75"`,
  `12 -> "100"` (string ids 2974 and 1242 already exist in the HBC string table).
- Write via `write_user_range()` in chunks of <= 256 bytes (its readback buffer is 256 B), verify
  by readback. `SceShellUI` re-decrypts the bundle when Settings opens, so the keeper re-applies
  the bytes every second. A second copy of the function (`fn#27346` @ `+hbc_fn27346_off`) has a
  different environment index (5) and is not patched. The keeper validates the stock/patched
  prefix before writing and saves/restores the 313 bytes around a failed write.
- HBC has a 20-byte SHA-1 footer at the end; the live buffer is patched after decryption, so the
  footer is not rewritten (re-decrypt restores the stock bundle anyway).
- Burned-in `SceAvControlRefreshRate` values are shared by HBC (`SoundScreen.RefreshRate`) and
  the native enum (`1,4,7,6,5,11,10,2,3,9,13,14`), which is why numeric comparisons are safe.

### Custom geometry

`lookup_spec` accepts any `WxH@Hz` in `w=400..7680, h=300..4320, f=15..240`.
The requested geometry is always exact; only the borrowed system slot comes
from the height class (e.g. 3440x1440 -> 1440p slot, 2560x1080 -> 1080p slot),
with `target_t.custom` set, and `daemon_apply` synthesizes the timing: EDID DTD
when it matches `WxH@Hz`, otherwise CVT-RB (hblank 160, vblank 460 us, at
least 16 lines). Standard resolutions at a refresh not advertised by the EDID
keep the source slot's pixel clock and horizontal timing (avoiding hsync
changes) and scale vtotal to reach the requested Hz; when the target exceeds
the source refresh or the source pixel clock exceeds the monitor budget, pclk
is scaled with fixed totals instead. The same kernel/AvControl slot, side table and RegMgr re-apply
path are used, so a new firmware profile only needs the existing `targets[]`
rows. Before writing, timing fields are checked against the 0x2c90a0 bounds
(htotal 601..12001, vtotal 401..5001, active 400x300 minimum and <= totals-11,
vblank >= 10 lines and <= (vtot-1)/2, refresh*50 750..12000, p0 2000..2560000).
`rb` uses CVT-RB hblank 160 / vblank 460 us; `cvt` keeps the source vertical
blank time; default custom geometry uses hblank 160, vblank 460 us and CVT-RB
vsync (vfp 3, vsync 5/6/10 by 16:9/16:10/other aspect). `apply` PASS requires
cfg geometry (`htotal/vtotal/hactive/vactive`) to match the written timing. Targets whose `slot == src_id` have
a stock `src_id2` fallback so a custom geometry write does not make the
standard target unrestorable. `mode=0xNN` is persisted when explicitly given. When the target refresh exceeds
the source refresh or the source pixel clock exceeds the monitor budget, the
non-EDID refresh rule falls back to scaled pclk with fixed totals.

## 2. Adding a firmware profile

1. Add one entry to `g_fw_profiles[]` in `patches.c` with the new `fw_min`/`fw_max` and every
   field derived for that firmware (do not copy reference values unless verified). Add the kernel
   patch site arrays, byte blobs, target/mode-alias/refresh-enum tables and HBC byte arrays next
   to the existing `g_1040_*` ones and point the profile fields at them.
2. Find each kernel/AvControl site by its original bytes and function semantics (sections 1 and
   1.1); every phase checks `orig` bytes before writing and logs `MISMATCH` instead of writing.
3. Check the entry field layouts outside the profile (section 1.2) and the HBC bundle version
   (section 1.3); update the profile tables/HBC bytes if they differ.
4. Build: `PS5_PAYLOAD_SDK=... make -C payloads/videomode` with your toolchain on `PATH` (must
   pass with zero `-Wall -Wextra -Werror` warnings).
5. Run and read `/data/videomode.log` / `/data/avseld.log`: no phase may report `MISMATCH` or
   `FAIL`; unknown-firmware runs must log the no-profile skip line and leave the daemon serving.

## 3. Test checklist

1. `nc <console> 9094` -> `status` (saved spec, `live=<spec> force`, `w`/`h`/`mode`/`pclk`/`refresh`,
   optional `applying=1`), `list` (EDID mode list), `regs`/`entry`/`dcfg` (diagnostics).
2. `apply 1920x1080@60` and `apply 2560x1440@74.96` (+ `keep`) - stock modes still work.
3. `apply 1920x1080@120` (+ `keep`) -> `status` shows `refresh=120.00`; Settings ->
   Video Output Information: "Output signal" 120 (if the display/EDID supports it).
4. Game with 120 Hz: 120 Hz option answered OK, display frame ~8.33 ms.
5. Rollback: 20 s daemon watchdog restores the previous mode if `keep` is not sent.
6. Reboot -> enable autoload (`autoload on`; saved spec `/data/avconf.txt`, enable flag
   `/data/av_autoload`), load `videomode.elf`, repeat 1-4.

## 4. Safety

- Every patch checks the original bytes/structure before writing; keep that pattern for new
  firmware (no blind writes).
- `fixes.c` logs the original kernel bytes and the PTE RW toggle state, and restores the PTE RW
  bit before returning; the patched bytes stay in memory until reboot. `patches.c` writes
  `/data/moninfo_backup.bin`, `/data/vo_patch_backup.bin`, `/data/voconf_backup.bin`,
  `/data/hbc_va.bin`.
- The in-game `libSceVideoOut` patch is applied to the running game process (hot code patch). For
  new firmware prefer applying it before the game uses the library, or stop the process while
  writing.
- The capability patch (MonitorInfo/EDID) is not reverted when switching back to 60/75; it lasts
  until reboot.
