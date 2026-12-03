# Learned from VitaRPS5 (vitaki-vitarps5)

Source: https://github.com/mauricio-gg/vitaki-vitarps5 (commit e0a2fe8, 2026-10-30), by solidEm
(mauricio-gg). It descends from Chiaki (Florian Märkl), via AAGaming's Vita port and ywnico's vitaki-fork.
License: AGPL-3.0 with an OpenSSL exception (`LICENSES/AGPL-3.0-only-OpenSSL.txt`, SPDX
`LicenseRef-AGPL-3.0-only-OpenSSL`). `vita/src/video.c` keeps a GPL-3.0-or-later Moonlight Embedded
header (Copyright 2016 Ilya Zhuravlev). `vita/src/main.c` and `util.c` carry TheFloW and Rinnegatamante headers.
We took ideas and numbers only. No code was copied. Credit them if any of this ends up in our code.
Paths below are relative to the vitarps5 tree (`.tmp/vitarps5`). Its own design doc,
`docs/design/streaming.md`, explains each item in detail.

## a. Decoder (sceVideodec / sceAvcdec)
- Public path for streams up to 1280x720 (3600 MBs): `video.c:1088-1172`.
  - `hwAvc.horizontal/vertical = ROUND16(w/h)` (540 becomes 544). `numOfStreams = 1`. `video.c:1103-1107`
  - `numOfRefFrames`: 8 at 540p (`REF_FRAMES`, `include/video.h:37`), 5 at 720p (higher fails), 4 at 1080p (`include/video_geometry.h:25-54`).
  - Library memory: `sceVideodecQueryMemSize` -> `ROUND_UP(256 KiB)` -> `sceKernelAllocMemBlock(USER_CDRAM_RW, opt.attr=4, align 256 KiB)`
    -> `sceCodecEngineOpenUnmapMemBlock` -> `sceCodecEngineAllocMemoryFromUnmapMemBlock` -> `sceVideodecInitLibraryWithUnmapMem`. `video.c:1118-1165`
  - Decoder frame memory: `sceAvcdecQueryDecoderMemSize` -> CDRAM_RW block, 1 MiB alignment, `opt.attr=4` -> `sceAvcdecCreateDecoder`. `video.c:1187-1237`
- 1080p uses the "Internal" path (the same calls VitaIPTV and wiliwili use): `sceVideodecSetConfigInternal(2)`, `sceAvcdecSetDecodeMode(0x80)`,
  `*Internal` query/init/create, then `sceAvcdecDecodeAuInternal` + `sceAvcdecDecodeGetPictureWithWorkPictureInternal`. `video.c:1013-1086`, `1433-1460`
  - These settings are process-wide and cannot be reset. 1080p is forced to 30 fps (the decoder tops out near 42 fps). `host.c:194-206`
- The decoder writes RGBA8888 straight into a vita2d texture: `pixelType = SCE_AVCDEC_PIXELFORMAT_RGBA8888` (`video.c:1262`),
  `pPicture[0] = vita2d_texture_get_datap(frame_texture)` (`video.c:961`, set again before every decode at `1625`). No YUV texture, no CPU copy.
- 2 output textures (`frame_texture` + `last_good_texture`, `SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR`). They swap pointers and never memcpy. `video.c:943-980`, `348-360`
- No low-delay mode call. Before each decode, `sceAvcdecDecodeAvailableSize(decoder)` is checked and any unit bigger than that is dropped (`video.c:1595-1610`).
  - Units are padded with 64 zero bytes (`DECODE_SLOT_PAD`, `video.c:602`).
- `au.pts.lower = frame_seq` and is read back from the output picture to measure frames held in the decoder (`video.c:1629-1632`).
  - "Decoder pull": if the decoder holds more frames than a set floor, it makes 1 extra `sceAvcdecDecode` call with `es.pBuf=NULL, size=0` to take a held picture out (`video.c:1507-1548`).
- SPS rewrite: the PS5 sends `max_num_ref_frames=9`. At 720p and 1080p this and `max_dec_frame_buffering` are lowered to the decoder's ref count, or no pictures come out (`sps_rewrite.c`, `video.c` `rewrite_sps_for_decoder`).
- Decode errors: a negative return withdraws any unclaimed picture (`video.c:1646-1658`). It does not request an IDR itself.
  - IDR requests come from the receiver: `lib/src/videoreceiver.c:239` (100 ms cooldown, 1000 ms timeout, `:49-51`).
  - They are triggered by `fec_failed` (`:715`), a missing reference (`:821-860`), and 3 consecutive missing references, which resets refs and skips frames (`:658-679`).
  - Corrupt frames are still decoded, so the decoder's reference state stays in step.
  - The screen holds the last good frame for up to 8 corrupt frames (`FREEZE_MAX_STREAK`, `video.c:234`).

## b. Drawing
- vita2d, initialised with `vita2d_init_advanced_with_msaa(default, SCE_GXM_MULTISAMPLE_4X)` (`ui.c:609-614`).
- One textured quad per frame: `vita2d_draw_texture_part_scale(tex, ox, oy, 0,0, src_w, src_h, sx, sy)` after a black fill (`video.c:1920-1948`).
- Bilinear filtering is used only when the texture is bigger than the screen (720p/1080p downscale) (`video.c:929-960`).
- The decoder's RGBA output is sampled directly. No YUV->RGB shader, no CPU copy.

## c. Frame pacing / threads
- Threads: recv (Takion) -> SPSC `decode_queue[4]` (256 KiB slots, `video.c:597-600`) -> "VitaDecode" thread -> `frame_ready_for_display` flag -> UI thread draws.
- When the queue is full, the producer waits up to 10 ms (`chiaki_cond_timedwait`), then drops the oldest frame (`video.c:1873-1882`).
- UI thread: `vita2d_set_vblank_wait(false)` while streaming (`ui.c:946-948`). If no new frame is ready it sleeps 1 ms (`sceKernelDelayThread(1000)`, `ui.c:949-950`).
  - Each new frame does `start_drawing`, draw, `end_drawing`, `vita2d_wait_rendering_done()`, `vita2d_swap_buffers()` (`video.c:2199-2211`).
  - There is no local frame pacing: every decoded frame is presented once, and only the newest frame is ever shown.
- Decode does not block on display. The UI takes `mtx` only for a short "claim" step (flag + pointer swap). It never holds the lock while drawing or waiting on the GPU.

## d. Thread priorities / affinity (lower number = higher priority)
- `chiaki_thread_create` creates every thread with priority `0x10000100` (default), stack `0x10000` (`lib/src/thread.c:71-72`).
  - Each thread then sets its own priority and core:
- Takion recv: prio 64, `SCE_KERNEL_CPU_MASK_USER_0` (`lib/src/takion.c:65`, `:1602-1603`).
- VitaDecode: prio 64, `USER_1` (`include/video.h:41`, `video.c:2320-2321`).
- VitaAudio (sceAudioOutOutput): prio 64, `USER_2` (`include/audio.h:12`, `audio.c:227-228`). Opus decode still runs on the recv thread.
- Feedback (input) sender: prio 65, no pin (`lib/src/feedbacksender.c:31`, `:455`).
- Input poll thread: prio 96, affinity mask 0 = any core (`include/host_input.h:11`, `host_input.c:425-426`).
- Mic 128 (`mic.c:19`). Log thread 0x40 (`logging.c:355`). Config writer and PSN worker 176. UI/main thread: default.

## e. Network
- `sceNetInit` pool is 8 MiB (`static char memory[8*1024*1024]`, `main.c:84-94`). With 4 MiB the pool ran out (ENOBUFS) under sustained streaming.
- `SO_RCVBUF` = `SO_SNDBUF` = 512 KiB (`TAKION_A_RWND 0x80000`, `takion.c:51`; setsockopt at `:400`, `:420`, `:524`, `:544`).
  - The actual value is read back and logged. An A/B test with 256 KiB gave 4x more freezes.
- Recv loop: one blocking recv, then up to 256 non-blocking reads (`TAKION_RECV_DRAIN_MAX`, `takion.c:81`, loop `:1789`). Buffer is 1500 bytes per packet.
  - ENOBUFS is treated as temporary: retry after 5 ms. The session gives up only after more than 400 errors in a row and at least 1.5 s.
- No Wi-Fi power-save / `sceWlan` / `scePowerSetConfigurationMode` calls anywhere in the tree. `sceNetCtl` is used only for RSSI and IP.
- FEC: Reed-Solomon (Jerasure, Cauchy) over each frame's source and parity units (`lib/src/frameprocessor.c:315-382`, `lib/src/fec.c`).
  - A gap is held 24 ms for late packets before it is reported (`videoreceiver.c:15-17`).
- Loss reports go every 200 ms (`congestioncontrol.c:5`). Reported loss = `lost + recovered/4`, capped at 10%. This stops FEC-recovered loss from pushing the bitrate down.
- MTU comes from the Senkusha probe. If the probe fails, 1454 in and out is used (`lib/src/session.c:707-718`).
- Defaults asked of the PS5: 540p, 30 fps (`config.c:49-50`). Start bitrate comes from "Latency Mode" (`latency_policy.c:7-12`):
  - Steps: 1500 / 2500 / 3500 / 4500 / 6000 (default) / 10000 kbps.
  - Remote/PSN play is capped at 3500 kbps (`host_constants.h:5`).
  - `video_profile_auto_downgrade = true` (`host.c:393-394`).

## f. Input
- Its own thread polls every 2 ms (`ms_per_loop = 2`, sleep for whatever is left of the 2 ms, `host_input.c:444`, `:886-893`).
- Each pass reads `sceCtrlPeekBufferPositive` (`:537`), `sceTouchPeek` on both touch pads (`:574`) and `sceMotionGetState` (`:577`).
- Setup: `SCE_CTRL_MODE_ANALOG_WIDE` (`:435-436`), touch sampling started, touch force enabled (`:451-454`).
- Stick: `(raw-128)*2*0x7F`, deadband 512 (about 2 ADC counts) (`host_input.c:124`, `:586-593`). Motion deadbands: accel 0.004 G, gyro 0.002 rad/s.
- `chiaki_session_set_controller_state_ts` is called every poll (`:860`).
  - The feedback sender sends only on change, at most every 8 ms (125/s), plus a keep-alive every 200 ms (`feedbacksender.c:11-12`, `:531-542`).
- L2/R2 default (custom preset 1, `controller.c:46-68`): the rear touch pad is a 6x3 grid. Left 3 columns = L2, right 3 = R2.
  - The trigger is fully pressed (`l2_state = 0xff`) while a finger is down.
  - Front touch = touchpad. L+Square = L3. R+Circle = R3. Select+Start = PS.
  - Older presets put L2/R2 on rear-touch quadrants or front-touch arcs (`controller.c:152-241`).
- Exit combo: hold L+R+Start for 500 polls, about 1 s (`host_input.c:498-546`).

## g. Screen fit
- `video_geometry_compute` (`include/video_geometry.h:60-87`): the texture is the decoder size, never smaller than 960x544.
  - Aspect-fit: `scale = min(960/w, 544/h, 1.0)`, centred and rounded to whole pixels.
  - 960x540 is drawn 1:1 at y=2 (2 px bars). 1280x720 is scaled to 960x540.
- "Fill Screen" option (`stretch_video`): scales x and y separately to 960x544 (`video.c:1936-1940`).

## h. Clocks / other tricks
- `scePowerSetArmClockFrequency(444)`, `GpuClock(222)`, `BusClock(222)`, `GpuXbarClock(166)` at startup (`main.c:54-57`).
- `_newlib_heap_size_user = 64 MiB` (`main.c:142`). Load `SCE_SYSMODULE_AVCDEC` (`main.c:132`).
- No per-frame allocations: queue slots, textures and audio buffers are allocated once per session.
- Audio has its own thread with a 4-buffer rotation. Playback starts with a 30 ms cushion. Anything queued beyond 100 ms is dropped.
  - Lost frames are filled with Opus PLC, up to 5 frames per gap (streaming.md section 6).

## i. License / credit
- AGPL-3.0 (+ OpenSSL exception). We must not copy code into an MIT/other-licensed project. Facts and numbers are fine to reuse.
- Credit: "Ideas from VitaRPS5 by solidEm (mauricio-gg), based on Chiaki (Florian Märkl), AAGaming, ywnico."

## Apply to steamlink-vita
1. Decoder setup: ROUND16 sizes, 8 ref frames at 540p (5 at 720p), CDRAM_RW blocks with `attr=4`, alignment 256 KiB (lib) / 1 MiB (frames).
2. Decode RGBA8888 straight into a vita2d texture (2 textures, pointer swap). Draw one scaled quad.
3. Check `sceAvcdecDecodeAvailableSize` and add 64-byte padding. Pass a frame number in `pts` to detect frames held in the decoder. Make an empty-AU call to take a held picture out.
4. Rewrite the SPS ref count if the host stream declares more refs than the decoder was created with (watch for "no output" pictures).
5. Use 3 pinned threads at prio 64 (recv USER_0, decode USER_1, audio USER_2). Input at 96, polled every 2 ms with Peek.
6. Use a small decode queue (4) that waits up to 10 ms, then drops the oldest frame. Ask the host for an IDR on loss, rate-limited to 1 per 100 ms.
7. UI thread: vblank wait off while streaming. Present each new frame at once. Sleep 1 ms when idle.
8. `sceNetInit` pool 8 MiB, `SO_RCVBUF` 512 KiB, a drain loop after each blocking recv, and ENOBUFS treated as temporary.
9. Clocks 444/222/222/166. Ask the host for 540p30 at about 6 Mbps by default and add a lower-bitrate option.
10. L2/R2 on rear touch halves by default. Stick deadband about 2 ADC counts.
