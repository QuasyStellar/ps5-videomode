# ps5-videomode

Video output resolution and refresh rate for PS5, controlled
from the console: kernel/AvControl patches, the `avseld` daemon (TCP 9094) and
a web UI (TCP 9096). Firmware-specific addresses, patch sites and bytes plus
the mode-id/enum/HBC tables live in one `struct fw_patch_profile` table
(`g_fw_profiles[]` in `payloads/avsel/patches.c`).

![UI](assets/screenshot.png)

The UI follows the console language (ru/en); the screenshot uses English.

## Prerequisite

- Currently targets firmware **10.40** only; support for other firmware is
  added through the profile table (`docs/PORTING.md`).
- Run [Byepervisor Reborn Loader](https://github.com/QuasyStellar/Byepervisor-Reborn-Loader)
  first on every boot. The payload exits (with a notification) if the kernel XO
  bit is still set.

## Features

- any resolution `WxH` (400..7680 x 300..4320, e.g. 3440x1440, 2560x1080,
  3840x1600) and any refresh rate in 15..240 Hz:
  timing is built for the exact `WxH@Hz` from the monitor's EDID DTD when
  present, otherwise synthesized (source pixel clock/horizontal timing with
  scaled vtotal for non-EDID refresh, CVT-RB for custom geometry).
- 3840x2160 uses the system 4K slot (0x36); the 1.2 GHz HDMI 2.1 FRL budget
  applies to 2160p/custom geometry when the monitor HDMI Forum VSDB reports
  Max_FRL_Rate >= 4.
- mode list from the monitor EDID
- manual `WxH@Hz` entry for any geometry (asks before forcing
  past EDID/TMDS checks)
- rollback watchdog after `apply` (15 s in the web UI, 20 s in the daemon);
  `keep` confirms the mode
- optional autoload of the saved mode on payload start (off by default)
- 120 Hz capability for games: the kernel MonitorInfo flags and AvControl EDID
  copies advertise 120 Hz, and a running game's `libSceVideoOut` is patched
  while the output runs above 61 Hz, so 120 Hz games can run at any custom
  output refresh rate. The game patch is removed after stable <=61 Hz.
- Settings refresh label: a keeper patches the HBC bundle in `SceShellUI`
  periodically while the payload runs, extending the "current output signal"
  refresh label.
- installs the Home shortcut (`AVWB00001`) with the embedded monitor icon
- diagnostics: `regs`, `entry <slot>`, `dcfg`, `log [n]`

## Build

Requires [ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk).

```sh
export PS5_PAYLOAD_SDK=/path/to/ps5-payload-sdk
make -C payloads/videomode
```

Output: `payloads/videomode/videomode.elf`.

## Use

Load the ELF with your payload loader (after Byepervisor Reborn Loader). The
console notification shows the web UI URL; open `http://<console-ip>:9096`.
For scripting, talk to the daemon on TCP 9094 (one text command per
connection):

- `list` - modes reported by the monitor EDID
- `status` - saved `spec=`, live `live=<WxH@Hz> force`, `w` / `h` / `mode` /
  `pclk` / `refresh`, optional `applying=1`
- `apply WxH@Hz [force] [rb] [cvt] [mode=0xNN] [noarm]` - set mode (alias `set`);
  `force` bypasses EDID/TMDS checks, `rb` uses CVT-RB vertical blank, `cvt`
  keeps the source vertical blank time, `mode=0xNN` pins the system slot,
  `noarm` skips the rollback watchdog; success arms 20 s
- `keep` - accept the current mode (cancels rollback)
- `autoload on|off|status` - re-apply the saved mode on start (off by default)
- `log [n]` - tail of `/data/avseld.log`
- `regs`, `entry <slot>`, `dcfg` - diagnostics
- `quit` - stop the daemon process

The web UI exposes only `list`, `status`, `apply`, `keep` and `autoload`.
Both TCP ports bind all interfaces with no authentication; use only on a
trusted LAN.

## Limits

- Any `WxH` in 400..7680 x 300..4320; refresh rate is free in 15..240 Hz.
- 3840x2160 uses system slot 0x36 (fallback source 0x37); 1440p slot 0x43 falls back to source 0x44; 1080p/720p use distinct stock sources 0x2e/0x2c.
- The HBC label keeper only changes the current output-signal label; it does
  not add rows to the Settings frequency list.
- Below 340 MHz, 1440p is retimed by the bridge to 2720x1481 (pixel clock changes).
- `apply` reports console-side state (kernel/AvControl cfg); confirm the new mode is accepted by the display.
- Kernel/AvControl, MonitorInfo/EDID and HBC patches stay in memory until
  reboot; stopping the daemon does not revert them.

## Layout

- `payloads/videomode` - the single ELF (`main.c`, `fixes.c`, `web.c`), `Makefile`, Home-shortcut icon (`icon0.png`, `icon0.svg`) and renderer (`make_icon.py`).
- `payloads/avsel` - mode engine and daemon (`avsel.c`, `avseld.c`, `edid.c`),
  firmware profile table and patches (`patches.c`).
- `payloads/avweb` - HTTP server (`webcore.c`) and page (`page.c`).
- `docs/PORTING.md` - porting to another firmware.

## License

[GNU General Public License v3.0](LICENSE)
