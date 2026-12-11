# CLAUDE.md

This file guides Claude Code (claude.ai/code) when working in this repository.

## Project

ESP32-Mezz-Audio: audio mezzanines on the ESP32-S31 base board (the same base board as ESP32-Mezz-Chargeur and the uStrainScope). The firmware was restarted on 2026-12-11 from a copy of `ESP32-Mezz-Chargeur/Firmware` (read-only for Claude); the first audio prototype (old ESP32-WROOM-32E base board, ST7796S screen, ADS1261 code from the Jauges project) was replaced. Its A2DP sink lives on in `AudioOut.cpp` / `BtAudio.cpp`.

There are **two audio mezzanines**, chosen at build time (`menuconfig > Mezz Audio > Audio mezzanine`):

1. **PCM5122 (current work).** Adafruit PCM5122 I2S DAC, product 6421, plugged straight into J5 of the base board. Hardware mode (MOD1/MOD2 open, no I2C), DAC secondary ("CLK Dir Set" jumper open). J5: WSEL IO43, DIN IO44, BCK IO45, MCK IO46, XSMT (mute) IO47, **Lout IO48** (never drive it: 2.1 Vrms ground-centred, about -3 V peaks; the user cut that link on 2026-12-11; the firmware still disables the pad), Rout not wired. With MCK present the PCM5122 PLL is off (datasheet SLAS763C 8.3.6.3): best jitter. Line output only (1 kOhm load or more).
2. **PCM1794A (later, don't start without being asked).** KiCad project in `Hardware/`: PCM1794A (hardware control), 22.5792 MHz and 24.576 MHz oscillators selected by the S31 (`CLK_22p5792en`, `CLK_24p5760en`) that clock the PCM directly; `REFCLK`, `MUTE`, `RSTn`, `OPA1622en`; OPA1612 filter / OPA1622 headphone amplifier; `Mic` on the jack. Keep everything about it. Choosing it in menuconfig stops the build: its `Dac` driver is not written.

Planned modes (user, 2026-12-11), not written yet: demos (Bad Apple, etc., no Bluetooth), speaker (MP3 / Bluetooth from the phone), web radio over WiFi.

**Priority: the best possible audio quality** (Bluetooth codec, decoding, clocks, DAC settings). UI speed comes second, but the UI must stay fluid.

Code comments are in English (`//` sentences). Log, console and screen messages and commit messages are mostly in French. Work on `main` (user's choice).

## Build

Target: **ESP32-S31 only** (ESP32-S31-WROOM-3-N16R16V, 16 MB flash, PSRAM), ER-TFT043A1-1 800x480 RGB panel (ST7701S + CST3240). ESP-IDF master v6.3-dev, commit `c5e7775671`, same as the Chargeur.

```bash
idf.py --no-configdep -B build-s31 -D SDKCONFIG=sdkconfig.s31 build
idf.py --no-configdep -B build-s31 -D SDKCONFIG=sdkconfig.s31 -p <port> flash monitor
idf.py --no-configdep -B build-s31 -D SDKCONFIG=sdkconfig.s31 menuconfig
```

- **`--no-configdep` is required** (VS Code tasks have it). The configdep wrapper makes one folder per Kconfig word; `CONFIG_BT_SMP_SLAVE_CON_PARAMS_UPD_ENABLE` gives a folder `con`, a reserved name on Windows and on the NTFS Data disk, and the build of the `bt` component fails.
- `sdkconfig.s31` is the configuration of record and is committed on purpose. Bluetooth part: Bluedroid, BR/EDR only, A2DP, controller and Bluedroid pinned to core 0, Bluedroid allocations in PSRAM first.
- Partition table: nvs, phy_init, **8 MB** factory app (Bluetooth pushed the app to ~4 MB).

## Firmware state (2026-12-11)

Base board code from the Chargeur, unchanged: `LcdDriverS31.cpp`, `GuiEngine.cpp` (LVGL on core 1, Game of Life, Setting and Wifi screens, base board battery protection), `FuelGauge.cpp` (MAX17055), `SdCard.cpp`, `MyWifi.cpp` (SNTP at boot, driver released after use), `WifiScreen.cpp`, `ESP32.cpp`, `Console.cpp`, `lib/UI/` (SquareLine project `SQ_UI.spj`, export listed by hand in `main/CMakeLists.txt`, `ui_init_psram()` instead of `ui_init()`), `lib/LvProfiler/`. Read the Chargeur `CLAUDE.md` for their details; the conventions below still apply.

Audio (new):
- `Dac.h`: interface of the mezzanine DAC (`Dac_init`, `Dac_setSampleRate` with the I2S stopped, `Dac_mute`). One implementation built: `DacPcm5122.cpp` (no-op, hardware mode).
- `AudioOut.cpp`: 16-bit stereo PCM -> 128 KB stream buffer in PSRAM (200 ms prebuffer) -> writer task `audio_out` (core 0, priority 15) -> I2S0 master, Philips, **32-bit slots** (16-bit samples sent bit-exact, << 16), BCK 64 fs, **APLL clock, MCLK 512 fs** (the default S31 source, the 40 MHz XTAL, needs a fractional divider: jitter), DMA 8 x 256 frames, zeros on underrun, DAC soft-muted (XSMT) around clock changes. **Drift correction** (2026-12-11): a slow PI loop keeps the mean buffer level at 200 ms by moving the APLL sigma-delta fraction (`clk_ll_apll_set_config`, steps of about 1.5 ppm, +-300 ppm, slew 2 ppm/s) while the I2S runs: bit-exact, no resampling. `i2s_channel_tune_rate` is not usable: it needs the channel disabled. A fast loop (KP 10 ppm/ms) chased the source's bursts and swung -300..+90 ppm; now KP 0.5, KI 0.001, mean over 10 s: -20..+25 ppm with the PC as source. `audio drift [auto|ppm]` forces an offset for tests; `audio status` shows the output rate measured on the crystal and the longest gap between PCM arrivals. **Volume in fixed point (Q31)**, light on core 0. A2DP packets skipped by the PC (`BT_APPL: Sequence numbers error`, 11 a minute, then buffer underruns) came from the user's headset streaming from the **same PC adapter**, not from the board: A/B test without the headset, volume 70 %, double vs fixed point, 4 x 2 min: 0 loss each. When testing with the PC as source, check that no other Bluetooth audio device is streaming from it. Sample-rate changes and flushes are requests applied by the writer task between two writes. `AudioOut_write` never blocks and keeps whole frames. Test tone (-12 dBFS). Refuses to start while the I2S pins in `Config.h` are -1.
- `BtAudio.cpp`: A2DP sink, SBC only, "Just Works" pairing (IO capability none), visible while no source is connected, name `CONFIG_AUDIO_BT_DEVICE_NAME` ("Mezz-Audio"), CoD Audio/Video HiFi. Callbacks run in the BTC task and only store state and post requests; commands to the stack are sent by the `bt_app` task (core 0), never from the BTC task (each command is a message to that task's own queue). **AVRCP** (initialised before A2DP): target for the absolute volume (0..127, applied by `AudioOut_setVolume` in 32 bits: 127 = unity, bit-exact; below, log scale over 50 dB with a per-sample ramp, no dither: the 32-bit rounding is about -186 dBFS), controller for title / artist / album (on track change) and play status (every 1 s while playing, interpolated in `BtAudio_getStatus`). **Signal**: RSSI in dBm of the received packets, averaged every 200 ms, read **inside the closed controller** through undocumented symbols found by disassembling `libbredr_app.a` (`r_olc_acl_rx_listener_register` with an IRAM callback reading bytes 6, 7, 10 of the rx descriptor; `g_olc_acl_env`, `r_olc_pwr_ctrl_cfg_get`, `olc_acl_tx_power_read` for `bt diag`); layout written in `BtAudio.cpp`. **Re-check it after any IDF update** (link errors or absurd values = layout changed). Why: the standard HCI Read RSSI (`esp_bt_gap_read_rssi_delta`, still read) is on BR/EDR only the gap to the controller's golden range, -56..-30 dBm on the S31, so 0 dB nearly always (the user saw 0 dB far from the phone; measured -42..-51 dBm at about 1 m); the dBm vendor command (`esp_bt_gap_read_acl_real_rssi`, 0xFD91, `CONFIG_BT_CLASSIC_ENABLE_POWER_CTRL_VSC`) is refused by the S31 controller ("Illegal Command"); keep that option off: it also disables the TX power API. **TX power**: `CONFIG_BT_CTRL_BR_EDR_DYNAMIC_TX_PWR_EN=y`; the chip supports -18..+18 dBm, the default ACL range is -13..+4 dBm (`CONFIG_BT_CTRL_BR_EDR_TX_PWR_ACL_MIN/MAX`); `bt tx min max` changes it for new connections, not saved.
- Start-up: `init_end` (core 1) mounts the µSD, then starts `audio_init` on core 0 (`AudioOut_init`, `BtAudio_init`) and waits for it, then the WiFi.
- Console: `audio [status|tone [Hz]|stop]`, `bt [status|signal [s]|tx [min max]|diag]` (signal: RSSI in dBm, min / mean / max; diag: golden range, power control, our TX power). Scripts driving the console must answer the linenoise probe `ESC[6n` (e.g. with `ESC[1;1R`), or the REPL does not read the commands, and must open the port **without resetting the board** (pyserial: set `dtr=True`, `rts=False` before `open()`; the default open resets the S31 and drops the Bluetooth link).
- **Home screen: the audio feed** (`AudioScreen.cpp`, built in code, kept for the whole run): source and state (BLUETOOTH / SON TEST; ATTENTE, LECTURE, PAUSE), connected device name (read with `esp_bt_gap_read_remote_name`) and its signal (RSSI in dBm + 4 bars: -60, -70, -80), a track card (title, artist / album, position bar, volume), source quality on the Codec row (SBC bitpool, bit rate at the negotiated max bitpool from the A2DP frame-length formula, 16 bits / rate, rating in colour: basse < 230 kb/s, moyenne, haute >= 320 (bitpool 53 at 44.1 kHz = 328), très haute >= 450 (SBC XQ class); the bitpool really used per frame is unknown until the app decodes the frames itself, with the AAC work), sample rate with DAC and I2S, real MCLK and its ppm error, buffer fill, underruns and dropped bytes, peak VU meters L/R in dBFS (50 ms, peak hold 1.5 s). Refreshed only while displayed; texts every 200 ms and only when they change. Texts from the phone are UTF-8 mapped to the Latin-1 fonts (`latin1_only`: typographic quotes and dashes to ASCII, other scripts and emoji to `?`). A press opens Setting; Setting's Back button comes back here. **A long press starts the Game of Life** (kept from the Chargeur, no longer the home screen); a press on the game goes back to the audio screen.
- `lib/Config/Config.h`: audio pins per mezzanine.

Next steps for quality (2026-12-11, not started; one at a time, the user decides): AAC + SBC with a high bitpool through the external-codec path (`CONFIG_BT_A2DP_USE_EXTERNAL_CODEC`, `CONFIG_BT_A2DP_CODEC_AAC_ENABLED`, decoders from `espressif/esp_audio_codec`, like the IDF example `a2dp_sink_stream_aac`; LDAC / aptX are impossible: the IDF vendor-codec support is source-only).

Known issue (2026-12-11, for later): when pairing, the Pixel 6 Pro (Android 17) asks for access to the contacts, even with AVRCP and the AV / HiFi class of device; other audio devices do not ask. Not investigated yet (leads: the SDP records Bluedroid publishes, e.g. AVRCP browsing or a PBAP/HFP-related record; the phone's own policy).

Verified on hardware (2026-12-11): Bluetooth Classic on the S31 with this IDF commit (Pixel 6 Pro connects, SBC joint stereo bitpool 53, 44.1 kHz). Not verified yet: WiFi + Bluetooth coexistence during the SNTP sync, the RSSI read with a phone connected.

## Conventions and pitfalls (from the Chargeur, still valid)

- **Main internal SRAM is the bottleneck of the UI speed.** Bluetooth Classic takes 52 KB of it (controller, DMA-capable). The LVGL render buffer went from 72 to 32 lines (115 -> 51 KB) on 2026-12-11: with 72 lines the controller init failed (`r_orca_ems_env_init malloc pool failed`, then a crash inside the controller's own deinit) and the board rebooted in a loop. Boot log: about 112 KB free before Bluetooth, 55 KB after with AVRCP and the `bt_app` task (33 KB DMA). `BtAudio` logs both.
- Interrupts attach to the core that installs them: display, touch, PPA, SDMMC and WiFi on core 1; I2S and Bluetooth on core 0.
- LVGL is not thread-safe: other tasks post requests that an LVGL timer handles.
- LVGL 9.6: `lv_obj_set_hidden` / `lv_obj_set_clickable` rather than `lv_obj_add_flag`; `sizeof(lv_color_t)` is 3.
- **Security.** No network service; WiFi only for SNTP. Console without authentication over USB. While no source is connected, anybody in Bluetooth range can pair and play audio. No eFuse burnt.

## Working with the user

- If you are not sure of something (a pin, an ESP-IDF API, a datasheet value), say "I do not know" or say plainly that it is unverified. Check the datasheets in `Datasheets/`, the KiCad files or the code first.
- `ESP32-Mezz-Chargeur` is read-only for Claude.
