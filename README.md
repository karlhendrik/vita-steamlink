# Steam Link for PS Vita

An experimental loader that runs Valve's **Android Steam Link** streaming client
(`libmain.so`, armeabi-v7a) natively on a PS Vita. Nothing is emulated. The Android
`.so` files run as they are on the Vita's ARM CPU. Their Android, NDK and JNI calls go
to Vita implementations, built on [so_util](https://github.com/Rinnegatamante/so_util),
[FalsoJNI](https://github.com/v-atamanenko/FalsoJNI) and the
[soloader-boilerplate](https://github.com/v-atamanenko/soloader-boilerplate).

**Valve's client is not included.** You must take the libraries from a Steam Link APK
you downloaded yourself (see below).

## Status

Work in progress. It is not yet a good way to play.

- LAN discovery, PIN pairing and starting a stream from a Steam PC all work.
- Video: H.264 is decoded by the Vita's hardware decoder (`sceAvcdec`) straight
  into GXM textures. The player's UI is drawn on top by the GXM renderer.
- Audio works (Opus).
- Controls: the Vita appears to the client as a standard gamepad.
- Known problems: the frame rate is low and the video sometimes stutters. This is
  being worked on.
- No HEVC, AV1, Wi-Fi Direct or Internet (relay) streaming.

## Requirements

- A PS Vita or PS TV with HENkaku/Ensō and [kubridge](https://github.com/bythos14/kubridge)
  (`kubridge.skprx` in `ur0:tai/config.txt` under `*KERNEL`).
- A PC running Steam with Remote Play enabled, on the same LAN.
- The Steam Link Android APK (tested with 1.4.9).

## Install

1. Install `steamlink.vpk` with VitaShell.
2. From the APK's `lib/armeabi-v7a/` folder, copy these files to `ux0:data/steamlink/`:
   - `libmain.so`
   - `libc++_shared.so`
   - `libh264bitstream.so`
   - `libhevcbitstream.so`
   - `libobuparse.so`
3. Start **Steam Link**. On the first run it shows a PIN (it is also written to
   `ux0:data/steamlink/pin.txt`). Enter that PIN in Steam on the PC. Pairing is saved.

### `ux0:data/steamlink/args.txt` (optional)

One option per line, passed to the client. Examples:

```
--server
<PC IP address>
--framerate
30
--bitrate
10000
--captureres
960x544
```

- `--server <ip>`: skip discovery and use this PC.
- `--framerate`, `--bitrate` (kbit/s), `--captureres WxH`: stream settings.
- `--sl-video-test`: run the decoder self-test on `ux0:data/steamlink/test.h264`
  instead of streaming. It logs timings and exits.
- `--sl-video-copy`, `--sl-video-rgba`: force the decoder's fallback output modes.

The log is written to `ux0:data/steamlink/log.txt` (rewritten on every run).

## Build

With [VitaSDK](https://vitasdk.org) (the softfp toolchain), or with its Docker image:

```
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j8          # build/steamlink.vpk, build/eboot.bin
# or
docker run --rm -v "$PWD":/work -w /work vitasdk/vitasdk-softfp:latest \
    sh -c 'cmake -B build && cmake --build build -j8'
```

`-DPSVITAIP=<vita ip>` lets the `send` target upload `eboot.bin` over vitacompanion FTP.

## Layout

- `source/sl/`: the Steam Link shims.
  - `sl_video.c`: AMediaCodec on `sceAvcdec`, and drawing.
  - `sl_net.c`: sockets and epoll.
  - `sl_pair.c`: discovery and pairing through libmain's own CServerManager.
  - `sl_input.c`: controls.
  - `sl_libc.c`: bionic odds and ends.
  - `sl_sdl_table.c`: imports resolved to the Vita's SDL3.
- `source/reimpl/`: bionic and pthread reimplementations from the boilerplate.
- `docs/`: notes, including what we learned from VitaRPS5.

## Credits

- Valve for Steam Link. This project contains none of Valve's code or binaries.
- TheFloW (so_util), Rinnegatamante, and Volodymyr Atamanenko (soloader-boilerplate,
  FalsoJNI), plus all of their contributors.
- The VitaSDK team and the SDL3 Vita port.
- [VitaRPS5](https://github.com/mauricio-gg/vitaki-vitarps5) (solidEm, built on Chiaki):
  we studied its streaming setup and took ideas only, no code. See
  `docs/learned-from-vitarps5.md`.

## License

MIT (see `LICENSE`), as in the original boilerplate. Steam and Steam Link are
trademarks of Valve Corporation. This project is not affiliated with Valve.
