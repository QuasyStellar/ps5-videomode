# ps5-videomode

Video output resolution and refresh rate for PS5, controlled from the console
itself. One payload: kernel/AvControl fixes, the `avseld` daemon (TCP 9094) and
a web UI (TCP 9096). The mode list comes from the monitor's EDID, the refresh
rate is computed for any value you enter - no preset whitelist.

![UI](assets/screenshot.png)

The UI follows the console language (ru/en); the screenshot uses English.

## Prerequisite

Run [Byepervisor Reborn Loader](https://github.com/QuasyStellar/Byepervisor-Reborn-Loader) first. Exits if XO bit set.

## Features

- any refresh rate at 2560x1440 / 1920x1080 / 1280x720
- mode list from EDID, the live mode is highlighted
- manual `WxH@Hz` entry
- 20 s rollback after apply, one button to keep
- optional autoload of the saved mode on payload start
- read-only diagnostics: `regs`, `entry <slot>`, `dcfg`, `log [n]`

## Build

Requires [ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk).

```sh
export PS5_PAYLOAD_SDK=/path/to/ps5-payload-sdk
cd payloads/videomode && make
```

Output: `payloads/videomode/videomode.elf`.

## Use

Load the ELF with your payload loader, then open `http://<console-ip>:9096` or
talk to the daemon on port 9094 (one text command per connection):

- `list` - modes reported by the monitor plus the live one
- `status` - saved spec and live `mode` / `pclk` / `refresh`
- `apply WxH@Hz [force] [noarm]` - set mode (alias `set`); success arms 20 s rollback
- `keep` - accept the current mode
- `autoload on|off|status` - re-apply the saved mode on start (off by default)
- `log [n]` - tail of `/data/avseld.log`
- `regs`, `entry <slot>`, `dcfg` - diagnostics
- `quit` - stop the daemon

## Limits

- Resolutions: **2560x1440, 1920x1080, 1280x720** only. Refresh rate is free.
- Below 340 MHz, 1440p is retimed by the bridge to 2720x1481 (only pixel clock changes).
- Only the pixel clock reaches the monitor; `apply` reports console-side state.

## Layout

- `payloads/videomode` - the single ELF (`main.c`, `fixes.c`, `web.c`).
- `payloads/avsel` - mode engine and daemon.
- `payloads/avweb` - HTTP server and page.

## License

[GNU General Public License v3.0](LICENSE)
