# Static recompiler

Translates the Gekko (PowerPC 750CL) machine code in `main.dol` into portable C, then links it with a
host runtime into a native executable. This is the route toward a PC / Linux / Steam Deck build.

## Status: milestone 4 done (Mission 1 is playable, with sound)

- **Milestone 1:** all of `main.dol` translates to C with 0 untranslated instructions. It compiles with
  clang 19 with no errors or warnings, and `sfa --selftest` passes 5/5.
- **Milestone 2:** `__start` → `OSInit` → `main` runs from recompiled code, and the Dolphin OS banner prints.
- **Milestone 2b:** the game runs its threaded main loop at 60 Hz, starts CRI's ADX threads and loads files
  from the disc ([docs/boot_trace.md](../docs/boot_trace.md)).
- **Milestone 3:** `sfa` opens a window and renders the game's GX output with OpenGL, including code from
  the REL modules. With a button press (keyboard, a game controller, or `--auto-press`) it gets through:
  - the health-and-safety warning, the Sofdec logo and the "NOW LOADING…" screen
  - the **3D title screen** (Arwings in the hangar) and the **STAR FOX ASSAULT logo**
  - save-file creation on the emulated memory card, the **NAME ENTRY** and **CONTROLLER SETTING** screens
  - the **Mission 1 briefing** ("Mission 1: Take Out Oikonny"), loading `m9.rel`, `fpc/s_01_01.fpc` and the map data.
- **Milestone 4:** audio, and the game reaches **Mission 1 gameplay** ("01 — A New Enemy — Fortuna").
  - It shows the Arwing in combat with the fleet, the full HUD, wingman tags and the pause menu.
  - Music and sound effects play through SDL. The audio device pulls from a ring buffer kept about
    100 ms ahead; clock drift between the game and the sound card is absorbed by nudging the read rate
    (±0.5%, interpolated) instead of dropping chunks, and a stall that empties it fades out and refills
    before resuming. (Before, a queue that started empty and dropped whole chunks past 150 ms crackled.)
  - Flight stages run at 60 fps and hold it through comm scenes (`SFA_FPS=1`: 59.8–60 frames/s); ground
    stages run at a steady 30, their own rate. GX commands run on their own thread (see *GX thread*);
    before that, GX work on the game's thread pushed some frames past 16.7 ms when comm portraits were on
    screen, and the frame rate dipped to about 40–50.
  - Models are lit with the real GX lighting model (per-vertex lights, attenuation and diffuse functions).
  - The 3D comm portraits (Falco, Slippy, …) and the Arwing's shadow render through EFB-to-texture copies.
- **System font:** the SDK reads the console's boot-ROM font (`OSInitFont`/`OSLoadFont`). `__OSReadROM` is HLE and
  serves it from `user/GF7E01/ipl.bin` (your own IPL dump), else from font files in `user/fonts/`, else from the
  replacement fonts compiled into the program: `recomp/fonts/font_western.bin` and `font_japanese.bin`, which the
  Dolphin project generated from Droid Sans (Apache License 2.0, text in `recomp/fonts/font-licenses.txt`, shipped
  with every release package). `tools/embed_fonts.cmake` turns them into C arrays at build time. So players need
  only a disc image. The comm subtitles and menu text are drawn with it.
- All text renders: menus, file and level select, pop-up messages, the mission briefing and the comm subtitles.

### Other missions

`--stage=N` starts stage N of the game's stage table instead of Mission 1, and
`python recomp/tools/mission_test.py` runs each mission that way with `--auto-press` and frame dumps,
then writes a log and a contact sheet per mission to `build/GF7E01/missions/`.
- **How it works:** the stage table at `0x80223560` has 20-byte records (byte 0 = mission − 1, byte 5 =
  play type); the first stages of missions 1–10 are 0, 5, 9, 11, 15, 19, 20, 24, 27 and 29. The game's
  set-current-stage function `fn_8001D5B4` copies a record into the game info at `0x802A2B60` (`+0x13C`
  stage, `+0x140` mission, `+0x13F` play type, which picks the gameplay module: `m8` or `m9`). An entry
  hook there turns the first request for stage 0 into stage N, and the game does the rest itself: the
  mission's own briefing, its gameplay module and the stage start.
- **All ten missions run:** each ran 3 minutes from the first stage without a crash, with correct
  rendering, HUD, radar, pause map, briefings and wingman comms: the flight missions (1 Fortuna, 5, 8
  Orbital Gate, 10 Aparoid tunnel) and the on-foot/ground ones (2 Katina, 3, 4, 6, 7 Corneria, 9).
  (Swapping the stage later, when the stage starts, isn't enough: the gameplay module is already chosen,
  so ground missions ran Mission 1's flight module and crashed.)
- **Only first stages start cold:** a mission's later parts and boss stages take their resource list
  from RAM that the earlier parts fill in (the stage table points outside the DOL's read-only data), so
  `--stage` on them crashes at once and the runtime warns. Reaching them needs real progress through the
  mission.
- **Auto-play:** while a stage part is being played (state 16 of the state machine), `--auto-press` stops
  tapping START (which paused the game half the time) and plays instead: A every half second, stick
  forward with a slow left-right sweep. Results screens and story scenes between parts get the menu taps
  again (before, play mode stayed on and runs sat on the first results screen). Mission 1 then flies on
  to Oikonny's flagship.
- **Whole-game check (v0.2.1):** every mission run from its first stage with `--auto-press`,
  `SFA_AUTO_CHARGE=1` and `SFA_CLEAR_PART=30`, 8 minutes each, on Windows (hidden desktop, real
  rendering) and Linux (`--no-video`). No crashes or fatal errors in either. Between them the runs played
  every stage of the story's next-part chain (table at `0x8021CF38`): 0, 2–15 and 18–22, and 24–31,
  including each mission's last part. They also carried on into later missions on their own (2→3→4,
  6→7, 8→9→10). Stages 1, 16, 17 and 23 are in the stage table but not in that chain. Not covered: the
  scenes after a boss when it is "cleared" this way (the boss never dies, so the cutscene waits), the
  ending, VS mode and the bonus games.
- **Also seen working:** the full opening cinematic (fleet battle, subtitles), Mission 1's story intro
  (General Pepper's briefing and the in-engine cutscene), and the attract demo's 4-player split-screen
  VS matches.
- **Threads:** the game starts a streaming worker thread over and over (more than 120 in 4 minutes).
  Exited threads used to keep their host thread and table slot until the 64-slot table ran out ("too
  many guest threads"); now `OSExitThread` marks the thread and it ends once it switches away.

### Memory card

`card.c` reimplements the 20 `CARD*` functions the game uses (everything except `CARDInit`).
- **Slot A** is a 59-block card, and slot B reports no card.
- **Saves** are standard `.gci` files (64-byte directory entry + data, compatible with Dolphin and save
  tools) in `user/GF7E01/card_a/`, which git ignores. The game's own save is
  `GF7E01-starfox.dat.gci` (5 blocks).
- **`CARDGetStatus`** computes the banner and icon offsets the way the SDK's `__CARDUpdateIconOffsets` does.
- **Async calls** complete immediately and call their callback.

### Audio (milestone 4)

`ax.c` is an HLE of the DSP's AX microcode. The SDK's AX library stays recompiled on the CPU side.
- **AI DMA** (`runtime.c`): the audio interface plays each 0x280-byte buffer (160 stereo frames at 32 kHz,
  5 ms) in real time, sends it to an SDL audio device, then raises AIDINT (interrupt 5). That runs
  `__AXOutAiCallback`, the game's sound engine (NU Sound) and CRI ADX streaming.
- **Mailbox:** `__AXOutNewFrame` mails `0xBABE0180` plus a command-list address. The fake DSP executes
  the list and answers `0xDCD10001` with a DSP interrupt (`__AXDSPResumeCallback`).
- **Command list:** studio setup, surround buffer, voice list (`2`), process voices (`3`), aux A/B
  send/return (`4`/`5`), compressor, final output (`0xE`), end (`0xF`).
- **Voices** (`AXPB`, 0xF4 bytes):
  - per-millisecond parameter updates
  - DSP-ADPCM, PCM16 and PCM8 from ARAM, with loop and end handling (restoring the loop ADPCM context
    for non-stream voices)
  - pitch resampling, the volume envelope and the one-pole low-pass filter
  - mixing into main, aux A and aux B with volume ramps.

  Positions, ADPCM history, envelopes and `state` are written back, so the game sees playback progress.
  That's what lets the streamed mission music keep loading, which was what blocked the Mission 1 load.
- **Idle sleep** also wakes for the next AI buffer, so audio interrupts keep their 200 Hz pace.

### Performance

`SFA_PROFILE=1` samples which guest function runs every millisecond and times the GX stages. A Mission 1
frame has about 20,000 small draws (fleet, lasers, particles, HUD).
- **The fixes that got it to 25–29 fps:**
  - compile the runtime optimized (`CMakeLists.txt` now defaults to RelWithDebInfo *before* `project()`;
    clang on Windows otherwise picks Debug and `-O0`)
  - read debug environment variables once
  - hash texture contents at most once per frame
  - decode XF transform/channel/texgen setup once per draw
  - batch by render-state serial number instead of comparing whole states.
- **Frame buffer pool:** frames go back to a small pool with their vertex and batch arrays, so a new frame
  reuses memory that is already allocated and paged in instead of growing ~17 MB of vertices from zero.
  Batching fell to about a sixth of its cost.
- **Vertex fast paths:** attributes are read through host pointers resolved once per span (not byte by
  byte through guest-memory checks), fixed-point scales are precomputed multipliers, the per-draw XF setup
  is reused until an XF light or register write bumps a serial, and a channel's color and alpha halves share
  their per-light terms when their light setup matches. Vertex cost fell from about 120 to 72 ns per vertex.
- **Render state:** a BP write invalidates the render state only when the value changes (or the register
  acts as a command: TLUT loads, the EFB copy, TEV color writes), and decoded vertex formats are cached per
  VAT until a CP register changes. Only about 2% of draws rebuild the state.
- **Where the time goes now** (Mission 1, per 10 s of wall time): about 3.5 million draws; vertices
  2.1–2.3 s, waiting on EFB-to-texture copies about 0.8 s, batching about 0.3 s, and the guest idles about
  32%. The "state" figure (about 0.6 s) is mostly the profiler's own clock reads. (Earlier figures in this
  history were per 10,000 profiler samples, about 19 s of wall time, not per 10 s.)
- **GX thread:** like the real GPU, GX commands run on their own thread. The game's thread only appends
  pipe bytes to an 8 MB ring (and records display lists itself, which must happen in program order); the
  GX thread parses and executes them: vertex transform, batching, EFB copies and frame submission. The game sees GX progress only through the PE token register,
  which it polls, and `GXDrawDone`, which now waits until everything queued has run. `SFA_GX_SYNC=1`
  runs the commands on the game's thread as before.
- **EFB copies on the GPU:** an EFB-to-texture copy used to stop the pipeline: the GX thread waited while
  the renderer drew everything so far and read the rectangle back, then encoded it into RAM, where it was
  decoded and uploaded again. Mission 1 makes two every frame (the comm portrait and the Arwing's shadow),
  so in busy scenes the game spent up to 43% of its time waiting and dropped to 45-52 fps on an i5-1135G7
  laptop (Iris Xe). Now a copy is a marker in the frame: the renderer converts the rectangle into a texture
  of its own with a small shader (same format conversion and rounding as before), and texture lookups at
  the destination use it. Guest RAM there isn't written; if the CPU later stores something else at that
  address (its hash changes), memory wins again. The same stretch now holds 58-60 fps. `SFA_EFB_READBACK=1`
  brings back the read-back path, for a game that reads copies with the CPU.
- **Mission 10, part 1 (the heaviest flight stage):** the first ~40 s after the stage starts run at 30 fps.
  That stretch is the in-engine story scene (Star Wolf joins, no HUD), and the game draws its cutscenes at
  30: during it the guest idles about half the time and the GX thread is a third busy. Once "Mission
  Start" shows, it holds 60 fps on an i5-1135G7 with about 9,000 draws and 43,000 vertices a frame. Per
  10 s there: GX thread busy about 4.8 s (vertices 2.9 s, state 0.7 s, batching 0.35 s), renderer about
  1 s, guest about 50% busy, and GXDrawDone waits under 0.2 s. A CPU about 1.7 times slower per core (the
  Steam Deck is roughly that) would push the GX thread past 16.7 ms a frame here, so that is where the
  Deck dips.
- **Guest code overhead, from an instruction-level profile (`SFA_PROFILE_NATIVE=1`):**
  - **`ldexp`:** 6-7% of the game thread's time went to the C library `ldexp`, called on every quantized
    paired-single load and store for a power-of-two scale. `pow2i()` builds that value from its exponent
    bits instead (exact for these exponents).
  - **Indirect calls (`bctrl`):** each binary-searched all 7,694 functions (`find_func`, 1.7%); a 4,096-entry
    direct-mapped cache now answers repeats, and is cleared whenever a REL module is linked or unlinked.
  - **SDK call tracing:** it stops once its log is full, instead of costing a call on every SDK function.
  - **Measured:** together, in Mission 2 at 30 fps, alternating with v0.2.7: the game thread was busy 18.9-20.0%
    against 21.0-22.0%, about 9% less.
  - **Fixed-address guest RAM:** guest RAM is mapped at host address `0x200000000000` (`PPC_MEM_HOST`), so its
    base is a constant: with a global pointer, every guest access reloaded it, since a byte store may alias
    anything. That gave about 3-7%, within the noise of the measurement.
  - **Where the time goes now:** about 70% of the generated code's time is in guest memory accesses (loads 40%,
    stores 20%, paired-single loads/stores 10%), then compares, float and integer ops (5-8% each).
  - **The biggest lever was the compiler:** see *Linux and Steam Deck* below.
- **Vertex work on worker threads:** reading vertices (indexed lookups into the game's arrays, mostly
  memory latency) and transforming them was most of that GX thread time. Now `draw()` only copies a
  draw's vertex bytes, snapshots what reading and transforming them needs (read context: vertex format,
  array bases and strides, default matrix indices; the XF setup; the matrix memory, about 1.5 KB, when it
  changed), reserves the output vertices in the frame and publishes a job. Up to 4 worker threads (CPU
  count minus 3) take jobs while the GX thread goes on with the commands.
  - **When the workers must be done:** the workers read the game's arrays a little later than the GX thread
    would have. The game may only reuse an array once the GPU is past its draws, which it learns through
    GXDrawDone and PE tokens, so the GX thread finishes all jobs before reporting either. It also finishes
    them before handing over a frame or growing `f->verts`.
  - **Same output:** the arithmetic per vertex is unchanged. `SFA_GX_VERIFY=1` redoes each frame on one
    thread and compares: 250 million vertices in Mission 10 matched exactly.
  - **Measured in Mission 10, same build:** `SFA_GX_DEFER=0` (the old inline path) against the default,
    alternating runs. GX thread time per frame fell by 40-60% (6.5 to 3.9 ms, 11.8 to 7.0 ms, 24.4 to
    10.4 ms at matching points), and its vertex time from 3.4 s to 0.55 s per 10 s. Batching went up
    from about 0.4 to 0.9 s, which covers the byte copy and publishing jobs.
  - **Settings:** `SFA_GX_WORKERS=n` sets the number of workers (0 = the GX thread does the jobs itself).
  - **A race, fixed after v0.2.7:** the job counters used to reset to 0 for each batch. A worker that had read
    them just before a reset could win a claim on job numbers that weren't published yet in the new batch,
    and crash on a job that wasn't filled in: 3-6 of 40 boots on Linux, in the intro. Job numbers now only
    grow (compared by difference, so they may wrap), and each job carries its frame. After the fix, 0 of
    40 boots crashed.
- **60 fps option (launcher "Frame rate", or `SFA_60FPS=1`; `SFA_60FPS=0` turns it off):**
  - **How the game sets its rate:** one target frame rate at `0x80385AF4` controls it: 60 in flight, 30
    set while an on-foot stage loads and for in-engine cutscenes; menus run at 60. Once a frame,
    `fn_8003AEB0` derives the frame period from it (`0x80385B04`, in VI units of 0x444: the VI callback
    `fn_8000DE20` pays down a budget at `0x80385B40` each retrace, and the main loop waits while it is
    positive) and the time-step constants the game code reads. Each frame then advances game time by
    one step.
  - **What the hook does:** an entry hook there sets the rate to 60. Measured in Mission 2: the game clock
    (`0x802A2D3C`, a float in seconds) advanced exactly frames / 60, so at a full 60 fps the game runs at
    normal speed. Cutscenes, subtitles and the HUD looked right.
  - **When 60 can't be held:** since game time is per frame, a PC that can't hold 60 would run the game
    in slow motion. So while a part or a VS match is played (state 16 or 22, after its first 5 s, which have loading
    hitches and shader compiles) the hook counts frames per second. Below 54 for 2 s, it gives the
    game its own rate back and retries after 20 s, doubling the wait after each failure up to 160 s; a
    new stage starts over at 20 s.
  - **On-foot missions hold 60 on an i5-1135G7:** Mission 2 ran at 59-60 fps for most of a 2-minute run
    (52-57 in its busiest stretch), with the guest idle about half the time. At 30 fps the guest is
    idle 68-75% (8-10 ms of work a frame). Earlier figures of 17-23 ms came from runs while the laptop
    was busy with other work. `SFA_FPS_LOG=1` logs rate changes and fallbacks.
  - **Late frames aren't held for a whole retrace:** the game's frame end (`fn_801759C0`) always waits
    for the next retrace after swapping buffers, so on the console a frame 1 ms late is shown as a
    30 fps frame. `VIWaitForRetrace` is HLE'd: from those call sites, when a retrace has already
    passed since the last swap, the wait is skipped (elsewhere it runs the SDK's loop). Game time is
    unchanged, since the main loop paces frames by its retrace budget (0x80385B40). With every frame
    slowed by 4 ms (`SFA_FRAME_SLOW_MS=4`, testing) Mission 2 held 53-59 fps instead of 49-51.
    `SFA_ELASTIC_VI=0` turns it off; `SFA_NO_FALLBACK=1` (testing) keeps 60 regardless.
  - **Tried without gain** (Mission 2 at 30 fps, alternating runs; the difference was smaller than the
    spread between runs):
    - `restrict` on the generated functions' context pointer, so guest stores through `uint8_t*` no
      longer force register reloads.
    - Batching the write-gather pipe's ring updates (2,500-8,000 writes a frame, each with locked atomics).
- **Shader cache:** every TEV setup the game uses is appended to `user/shaders.bin` (a header, then
  `GxTevConfig` records) the first time it's built. At start, the renderer builds the saved ones in the
  background, up to 6 ms a frame, during the logos and menus. A file whose header doesn't match is
  started over, and `SFA_SHADER_CACHE=0` turns the cache off.
  - **Measured in Mission 1:** the first run saved 44 setups (9 KB), including the 28 that used to
    compile at once when Mission 1's effects first show (a 77 ms frame). On the second run 43 were
    built during the logos, and none were compiled during play.
- **Curve lengths (`fn_800FA400`), Mission 1's biggest hitch:** when a part starts, the game measures the
  lengths of its fleet's flight paths, cubic Bézier curves summed over 1,000 steps each: 542 curves at
  the start of part 1 and 679 at part 3.
  - **Before:** recompiled, each step called a vector subtract and a vector length through Ctx and guest
    memory, which took 25-42 ms in one frame (85-114 ms frames, the same moments every run).
  - **The replacement:** an HLE in `hle.c` does the same float operations in the same order (every
    rounding to single, every fused multiply-add, the rsqrt and three Newton steps of `fn_8015ECE4`). It
    is built twice: plain, and with the FMA instruction, chosen with CPUID (the library `fma()` call keeps
    the CPU from overlapping steps).
  - **Same output:** `SFA_CURVE_VERIFY=1` also runs the game's own helpers for every call and compares bits;
    no differences in 2,000 curves checked.
  - **After:** the bursts take 11.7 ms and 15.0 ms, and the longest frames there are 34-40 ms.
  - **Measuring it:** `SFA_PROFILE` reports each burst (`[curve]`). `SFA_STALL_MS=n` lowers the `[stall]`
    threshold, and stall lines now give each sample's caller (the guest's lr) and the frame's texture uploads.
    `SFA_PROBE=<addr>` with `SFA_COUNT_CALLS` and `SFA_PROBE_ARGS=1` counts a function's calls per second
    and the range of its `f1` argument.
- **Remaining hitches:** loading screens, and new textures: about 48 at once near Mission 1's first
  effects still coincided with an 80 ms frame. Texture decoding itself is minor (about 2 ms a second).
  Matrices change about every 18 draws (about 6,000 matrix loads a second), so it needs per-draw matrix
  snapshots in a buffer the shader indexes, not one uniform set per batch.

### Display lists built at run time

`GXBeginDisplayList` points the CPU FIFO (PI `0xCC00300C`–`0x3014`) at a RAM buffer while the GPU FIFO
(CP `0x20`/`0x22`) stays put. While those differ, pipe writes are **recorded** into RAM at the PI write
pointer instead of executed. Reading `0x3014` (as `GXEndDisplayList` does) pads the list to 32 bytes with
NOPs, like the write-gather pipe draining. Before this, recorded lists held stale memory. That's what left
the dynamic menu text, the title logo and other generated UI pieces blank.

### REL modules

The 22 `.rel` level modules (every module except `m009`, which the game never loads) are translated
together with `main.dol`. That's 2,282 functions, 52 of them code that dtk left as gaps, with 0
untranslated instructions.
- **Addresses:** each module's code gets a virtual address range (`0x90000000 + n × 4 MB`), so its functions
  have unique names (`f_91400104` is `m4:_prolog`) and its internal branches resolve when the C is generated.
- **Relocations:** the 59,585 code relocations become runtime expressions. `ADDR16_HA/HI/LO` immediates read
  `g_rel[module].sec[section] + addend`, and DOL targets fold to constants. `REL24`/`REL14` branches become
  direct C calls into the DOL, the module itself, or the module it imports (m2/m3/m5 → m4,
  mb02/mb10a → m8). Note that `ADDR16` relocations point at the 16-bit field, i.e. instruction + 2.
- **Jump tables:** read through the 4,966 data relocations. The `switch` maps the runtime `CTR` back to
  generated addresses.
- **Linking:** the SDK's own `OSLink`/`Link`/`Relocate` run unchanged. `OSNotifyLink`/`OSNotifyUnlink` are
  HLE hooks that recognise the module (by ID and section sizes) and record its real section addresses. After
  that, `rt_call`/`rt_jump` map pointers into the module (vtables, `_prolog`, callbacks) to its generated
  functions.
- **Calls into unlinked modules:** leaving a stage, `fn_8001B098` unlinks the gameplay module (`m9` in
  Mission 1) and frees it, and its caller `fn_8003CE84` then calls a function pointer into it anyway. The
  console runs the old code from the freed memory. So an unlinked module keeps its section addresses, and
  an address no linked module covers maps to the module linked there most recently (unlinked ranges
  overlap, since modules share the heap). Before this, finishing Mission 1 or a game over stopped with
  "indirect call to unknown address".
- **The FPU's non-IEEE mode:** `OSInit` calls `PPCSetFpNonIEEEMode`, so the game always runs with FPSCR
  NI set: a float result too small for a normal number (a denormal) becomes 0, and denormal operands count
  as 0. Game code relies on it. Mission 1's final boss, after losing its wings, steers toward a point by
  normalizing (target − position). As it arrives, the squared distance (~1e-39) must become 0, so the
  distance is 0 and the step is skipped. Kept as a denormal, `PSVECNormalize`'s Newton step overflowed
  to infinity: the boss's position went to −inf, then NaN, so it was never drawn, and the debris it sheds
  inherited NaN positions, never landed, never expired, and piled up by the thousand.
  `PPCSetFpNonIEEEMode` is now HLE: it sets NI and turns on the host's equivalent on every host thread
  that runs guest code (x86: MXCSR flush-to-zero and denormals-are-zero, which also cover the
  double-to-single conversions the generated code rounds through; AArch64: FPCR FZ). Besides fixing the
  boss, it removes slow denormal arithmetic: Mission 1's first stage ran about 50% faster in a like-for-like
  test.

### Graphics and input (milestone 3)

| Piece | How | Where |
|---|---|---|
| **Command processor** | Bytes written to the write-gather pipe (`0xCC008000`) are parsed as soon as a command is complete. It handles CP/XF/BP register loads (with the BP mask register), indexed XF loads, `CALL_DL` display lists from guest memory, and all 8 primitive types. | `gx.c` |
| **Vertices** | Every attribute (matrix indices, position, normal/NBT, two colors, eight texcoords) in direct, 8-bit and 16-bit indexed modes, all component formats and color formats. They're transformed on the CPU: position matrix, perspective/orthographic projection and viewport, written as clip-space vertices so GL still clips and interpolates with perspective correction. Texcoords go through the texgen source row and texture matrix (ST/STQ). | `gx.c` |
| **Textures** | I4, I8, IA4, IA8, RGB565, RGB5A3, RGBA8, CI4, CI8, CI14X2 (TLUT loads into a TMEM model) and CMPR. Decoded to RGBA8 and cached by address/format/size/palette, then re-decoded when the source bytes' hash changes (checked once per frame). | `gx.c` |
| **Texcoord scale** | The setup unit's per-texcoord sizes (SU_SSIZE/SU_TSIZE, BP `0x30`–`0x3F`) are applied: a texcoord is rescaled by its SU size over the bound texture's size. This matters for `GXSetTexCoordScaleManually`, which the system-font text uses to send texel coordinates (the font sheet is drawn as CI4 with an RGB5A3 alpha-ramp palette). | `gx.c` |
| **TEV** | Full: up to 16 stages with every color/alpha combiner input, bias/scale/clamp/subtract and compare modes, the TEV color registers and konst colors (BP `0xE0`–`0xE7`, split by bit 23), konst selectors, swap tables, both raster color channels and 8 texture maps. The alpha compare uses both references and its logic op. Each distinct configuration becomes a generated GLSL fragment shader, compiled once and cached. | `gx.c`, `video.c` |
| **Render state** | Blend factors/subtract, color/alpha write masks, depth test/function/write, scissor. | `gx.c`, `video.c` |
| **Render-to-texture** | An EFB copy to texture is recorded as a marker in the frame (ordered with the clears) and an entry mapping the destination address to a renderer texture. At the marker, the render thread runs a small shader pass that box-filters the rectangle if half-scale is set and converts it into what the requested copy format (R4/I4, R8/I8, RA4/IA4, RA8/IA8, RGB565, RGB5A3, RGBA8, A8, R8, G8, B8, RG8, GB8; YUV intensity when set) decodes to, so nothing waits. Texture lookups at the destination use that texture while guest RAM there is unchanged. With `SFA_EFB_READBACK=1` the copy instead ends a frame *segment* that the renderer draws and reads back, and the guest encodes it into RAM, tiled like textures. Mission 1 uses copies for the 3D comm portraits (69×65 RGBA8) and the Arwing shadow silhouette (160×160 RG8). | `gx.c`, `video.c` |
| **Lighting** | GX per-vertex lighting for both color channels (color and alpha separately). Normals are decoded (s8/s16/float, including the NBT index form) and transformed by the normal matrix (XF `0x400`). Ambient plus up to 8 lights from XF `0x600`: color, position, direction, spot (angle/distance) or specular attenuation, and the none/sign/clamp diffuse functions, multiplied by the material color from a register or the vertex. | `gx.c` |
| **Frames** | Each frame's batches are built on the guest threads and handed to a **render thread** that owns the SDL window and an OpenGL 3.3 core context. It draws into a 640×528 EFB framebuffer and scales the XFB-copy rectangle into the window. EFB clears requested by copies are applied in order. | `video.c` |
| **Input** | Which controller inputs and keys work each GameCube control is in `controls.c` (the start screen's **Change controls** page, saved in `user/controls.cfg`; L and R also have a light press, analog 200 without the click, for controllers with plain-button triggers; a trigger that goes to the click at once, as a button or key does, is first half pressed for 40 ms, since `fn_8007E8BC`, the control types that shoot with R, fires the blaster on the half press and only charges it on the click; testing: `SFA_FAKE_PAD=1`, `SFA_FAKE_PAD_TAP=<button>`). Up to four SDL game controllers (Steam Deck included), one per port: each takes the lowest free port when it's connected and keeps it until unplugged; its player light shows the number. Port 1 also takes the keyboard. Ports without a controller read as unplugged, so VS mode's 2-4 player split screen works with real controllers. The start screen lists the controllers in that order. The controller subsystem starts on the render thread, which reads the events (on Windows, Xbox controllers' input arrives as messages for a window of the thread that started it). Layouts in `user/gamecontrollerdb.txt` (the community list) are added at startup, and a joystick SDL has no layout for gets the usual one (buttons 0-3 face, 4-7 shoulders and triggers, 8/9 select/start, axes 0-3 the sticks, hat 0 the D-pad). `--auto-press` taps START and A every 4 seconds for unattended testing; `SFA_FAKE_PADS=N[:S]` makes ports 2..N act as connected controllers (tapping A in menus from S seconds, moving and firing in a stage) and `SFA_PAD_LOG=1` logs every input change with the frame number. | `video.c`, `hle.c`, `launcher.c` |
| **VS bots** | The game has no computer opponents in VS (its attract-mode matches are a pre-rendered movie), so `bots.c` plays empty ports like a person would: it reads the players from memory and works a stand-in controller. Found from RAM snapshots of matches: each player object is the first argument of `fn_8007FE88` (the per-player update; an entry hook records it), with its port at +0x1FA, facing at +0x60 and position at +0x70; scores are bytes at 0x802A2E63. On foot the stick's x turns and its y walks; A fires. A bot chases the nearest opponent (height counts extra), fires when lined up, presses A to come back after a defeat, and finds its way with a map it learns during the match: every step any player takes between 8 x 6 x 8 cells is a walkable link, searched breadth-first; spots where a bot fell to its death are avoided. Stuck for a second it wanders off; standing still for 3 s it leaves that target for 6 s. Bots are added in the game: on the character-select screen (`m2:fn_6_2BE4` runs there; an entry hook notes it), Z on any controller or the keyboard puts a bot in the next empty slot (a port with no controller) and hands its character choice to that person: their left/right step the bot's character, A picks it and then their left/right set its handicap and A takes it (Z again picks a random character, and such a bot takes its handicap as it is; 20 s without a choice: random too), and meanwhile their own slot gets none of those presses (nor the rest of the press that ends the choice). A bot follows its slot's step on the screen: the screen object (`fn_6_2BE4`'s argument) keeps a slot per port at +0x2DC, 0x3C bytes each, whose first word is the step (1 empty, 3 joining, 8 choosing a character, 9 picked, 10 handicap, 11 ready; +0x11 is the character). It presses a button once its slot has been at a step for 0.15 s (a press during a step's animation is lost) and again if the step hasn't changed 0.6 s later: A to join, the steps right (0.2 s each), A to pick, A to take the handicap as it is. (It used to count its own presses and keep them 1.5 s apart, which made the handicap and ready steps lag.) Duplicates are allowed. L takes out the bot being chosen for, or else the last one added: a slot whose controller just goes away stays filled, so the bot backs out of it with B, a step at a time (ready, handicap, character, empty), pressing B only while its slot is at one of those three steps, since one B too many backs the whole screen out to stage select. Bots stay for rematches; backing out of the character screen (it closes after a person's B rather than START) takes them out. Elsewhere in the menus bots press nothing, and on the character screen they press B only to leave. In a match a bot picks the target nearest by the way there (over the learned map; another floor with no known way up comes last); when that way is much longer than the straight line (a wall in between) it walks round instead of shooting. It fires (a tap every 200 ms) when facing the target within 12 degrees; firing at someone for 2.5 s without their health (+0xDE, 480 full, 60 a hit) going down means the shots don't land, so it leaves them for 5 s. Turning hard for 1.5 s without the facing changing, it backs off and jumps (B). **Weapons and items:** a player's weapon in hand is the byte at +0x200, the ammo of weapon w the s16 at +0x21A+2w (-1 unlimited, 0 not carried), and D-pad up/down steps to the next/previous carried weapon; the weapon table is at 0x8022BB20 (0x24 bytes each: +4 ammo per pickup, +6 start, +8 most). Items are a group headed at game info (0x802A2B60) +0x184 (kind u16 at +0x168, position at +0x80; kinds 0-10 give weapons, 14-16 health), taken within 3 units. Measured per second of lined-up fire, the Gatling gun held (50-65 damage) and blaster taps (45) hit best for bots, the Homing Launcher (23) is kept for targets over 120 away, and charged blaster shots (12), the heavy gun (25), sniper rifles and rockets (none) are left alone. So a bot walks (along the learned map) to health when hurt, or to a Gatling or Homing Launcher it is short of, when nobody is within 45 or the item is nearer than its opponent, gives up after 12 s, and switches with the D-pad to the best weapon for the range. Hit within the last 1.5 s, it jumps every 0.6-1.6 s and keeps firing (strafing with L was tried: its shots hardly landed and it was hit more). `SFA_BOTS_NO_ITEMS`, `SFA_BOTS_GIVE=w:ammo,...`, `SFA_BOTS_WEAPON`, `SFA_BOTS_FIRE=tap|hold|charge` and `SFA_BOTS_NO_DODGE=1|<ports>` are for tests. **Arwings and Landmasters:** the vehicles' updates (Arwing `fn_8004AE38`, Landmaster `fn_8002D590` (built by `fn_8002C0E8`), two used outside VS `fn_800514B8` and `fn_80055A4C`, r3 = the vehicle) are hooked to keep track of them; like players they keep a matrix at +0x40 (rows left, up, forward) and the position at +0x70, and a player aboard keeps their own object with the vehicle at +0xF0 (Z next to one gets in). A third of the bots like the Arwing and a third the Landmaster (the other kind when the map has none of that one); they go for a free one nearby just after appearing or when nobody is close, and fly or drive it. Which kinds a map's random spawn points make is a bit mask in its stage-table entry (byte 6, kept at 0x802A2E46: 2 Landmaster, 4 Arwing; the spawner is `m0:fn_4_2C7C`); of the maps a new save unlocks, only Katina Outpost has Landmasters. A Landmaster's hull keeps a player about 13 units off its middle, so a bot presses Z from 18 while still walking up. The Arwing: the stick's x turns, its y pitches (up = nose down), towards a height above the target (high over the buildings when far), flying on past a target too close to turn onto, climbing away after flying into something, firing when lined up and holding A for a charged shot when roughly ahead; all Arwings fly at one speed (no button boosts), so a flying bot that hasn't closed in on its target for 5 s while over 120 away leaves it for 8 s and takes someone else. The Landmaster, measured: the stick's x turns it on the spot (about 170 degrees a second), its y drives (20-27 units a second forward, slower back), A fires the cannon ahead, B boosts, R or L hovers. A driving bot goes after players on the ground (not Arwings), straight at them when close on the same level and otherwise along the learned map, fires when lined up within about 7 degrees and 160 units, leaves a target its shells don't hurt, and when it runs into something backs off and hovers forward (twice in 6 s: backs off further and drives off another way for 2.5 s). Tested on all 16 VS maps (43-58: stage-table byte 2 is the menu's map index, which the VS menu keeps at 0x802A2E40 with the vehicle flags at +6 and turns into the stage with `fn_8001E43C`). **One person against bots** sees only their own view, over the whole screen with a one-player HUD: the camera objects' update `fn_8003ED3C` (port at +0x114) draws only player n's view while 0x80385D38 is n, but only updates that one camera, and on foot players aim with their camera, so the views are laid out in an entry hook instead (+0x24C = that value so the game keeps the layout; target rectangle +0x250..+0x25C, zoom +0x260, draw flag +0x264, current rectangle +0x6C..+0x78): the person's over the whole screen, the bots' in a small rectangle past the picture's edge. The bots' views are still drawn by the game, though, and cost as much as the person's (with three bots the game thread was busy all the time and held about 53 fps with the 60 fps option). The draw (`fn_8003CA20`, from `fn_8003ED3C`) walks a list of draw passes (next at +0x18, order +0xD, flags +6, callback +0x2C); for a bot's view a skip hook does that walk itself with only the passes flagged 2 as well as 1 (players and vehicles: `fn_80077F1C`, `fn_8004AC68`, `fn_8002BF4C`, `fn_80044A18`). Those have to stay: skipping the whole draw cut the bots' hits to about a third, since drawing a player also places the model their shots start from. With it, all six maps a new save unlocks held 59.9 fps at the 60 fps option with widescreen on (the game thread idle 50-76% of the time, no fallback to 30), and the bots hit as often as before (`SFA_VS_DRAW_HIDDEN=1` draws those views in full, for comparison). A match opens with a fly-over of the map drawn by a fifth camera (port 4 at +0x114); while 0x80385D38 is set the game draws only that player's camera, which left the fly-over black until A skipped it, so 0x80385D38 is set only once a player's camera has been updated in the match. After a match the results screen (game state 25) quits on START from the winner's controller only, so when a bot won nobody could leave it: from the end of a match until the next character screen, a person's START is pressed by the bots too. The sniper scope is drawn by `fn_801020C8` from a table at 0x8025CDF0 that has a one-player layout (+0x50, centered at 320,224) and a split screen's (+0x450, smaller, centered at 160,112 plus the view's corner from 0x802D7E28/0x802D7E38); VS (0x802A2B60 +0x13D = 1) takes the split screen's, which put the scope in the middle of the top-left quarter of a one-view screen, so while one view fills the screen a skip hook runs it with +0x13D 0, +0x13F at most 1 and +0x153 (players) 1, then puts them back. `SFA_VS_SPLIT=1` keeps the split screen (so does netplay). `SFA_BOTS=234` (testing) starts with those ports as bots, `SFA_BOTS_FLY=1` / `SFA_BOTS_DRIVE=1` / `SFA_BOTS_NO_VEHICLES=1` send every bot for an Arwing / a Landmaster / neither, `SFA_BOTS_DEBUG=1` logs Z presses, scores, all damage taken and each bot's view and the character each player plays; `SFA_BOTS_STEPS=<n>` makes every bot step n characters and `SFA_BOTS_L_AT=<ms>,...` presses L for player 1 that long after the character screen opens (testing). Tested on Katina Outpost. | `bots.c` |
| **Story pilots** | Story missions can be played as Falco, Slippy or Krystal. Before each story mission with a part on foot, the game waits on a picker drawn over the window (Fox, Falco, Slippy, Krystal or Random; left/right and A or START; the last choice is kept in `user/story_pilot.cfg`), and that mission's parts on foot use the pick. The character goes in the game info at +0x143 (0x802A2CA3, where VS mode keeps each port's character); the character's story packs (per-character table at 0x80229120: story models +0x4C, `nud`/`tex_pack_62`-`64`; motions +0x58, set 1, `mot_pack_0X_2`; voice +0x64) are on the disc but never loaded by the game itself, so they're read from the disc right before the mission's own bundle packs, with the story motion buffer raised to VS's size. They go first because the boss parts take the last model pack off and put another there (`fn_80017064`); the result screen, which keeps only the first of the mission's packs (`fn_80016ED0`), keeps the pilot's too. Packs the mission has itself are left out (Slippy's in Mission 3, Krystal's models in 6 and 9). A pack that doesn't fit leaves that player as Fox. Parts riding on an Arwing's wing ask for Fox by number, which is replaced as the player is made (`fn_80079250`). Their models go to the last 320 KB of the 32 MB the runtime maps (`STORY_PILOT_ROOM`), as Mission 9's own packs leave room for one pilot only. The packs and their order are bossman-CT's finding (sfassault-recomp, MIT). Cutscenes and radio lines are still Fox's. `SFA_STORY_CHAR=<0-3>` (testing) skips the picker and plays every mission as that character; `SFA_NO_PILOT_PICKER=1` skips it (Fox). | `hle.c`, `video.c` |
| **Draw distance** | Besides the side planes, the draw functions cull an object farther from the camera than a cull distance (0x80385DD4; `fn_80068C7C` compares the squared distance with (that + the bounding sphere's radius)^2), and what isn't drawn can't be locked onto either, so enemy Arwings and Landmasters chasing a player on foot vanished at a distance (GitHub issue 6). `fn_80071E58` fills a per-view table (0x802BD060) with the stage's view distance times a scale, and `fn_80072930` copies the view's entry into the cull distance before each view is drawn: in Mission 2's first part it is 302-769 units by area, while the gameplay camera's far plane is 50,000. The start screen's "Draw distance: Far" multiplies it by 3 right after that copy (a skip hook); there about a quarter of the culling tests in the closer areas were objects past the game's distance and within 3 times it. `SFA_DRAW_DISTANCE=<factor>` sets the factor (testing), `SFA_DRAW_DISTANCE_LOG=1` counts those tests. | `hle.c`, `launcher.c` |
| **Story co-op** (test, on hold) | Held back until Mission 3 works: the start screen's row is hidden (`SHOW_COOP` in `launcher.c`), and only `SFA_COOP=1` turns it on, for tests. With it on, a second player on controller 2 joins the story's on-foot parts, the screen split side by side (`coop.c`). When the story's on-foot modules (m8, m9) create player 1 (`fn_800796A4`), player 2 is created beside it on port 1, and the camera setup (`fn_8003E968`) gets port 2's bit and a player count of 2, which the game lays out as two 318x446 views. Flight parts are made by the same module (m9): there player 1's Arwing is built first (`fn_80050F24`) and its camera set to follow it (`fn_800433EC(port, vehicle)`), so player 2 gets an Arwing of its own the same way, 20 units to the side, and camera 2 follows it. Player 2 picks a pilot after player 1 (the picker's "Player 2: choose your pilot", read from controller 2; kept as `choice2` in `user/story_pilot.cfg`; `SFA_COOP_CHAR` sets it for tests), loaded and drawn as player 1's other pilots are. A mission's next part keeps its players, but its stage setup (`fn_8001D5B4`, wrapped by a skip hook) makes the story one player again, so port 2, the count and the camera count go back right after it, and at the first update player 2 is moved beside player 1 and camera 2 follows it again; at the mission's results (state 19) it's one player again. Two views of a big room overflowed the game's display-list buffer (3 MB, half a frame each; measured 1.70 MB a frame in Mission 2's second part), which corrupted the frame's list of display lists and crashed: the runtime maps the whole 32 MB window (the game is still told 24 MB) and, with co-op on, gives the display-list system 8 MB in the top 8 MB the game doesn't use (`fn_80174078`, a skip hook at boot). Camera 2 is kept on with camera 1's object flags while a part is played (off in closing scenes, where two full-screen views overflow the display lists) and follows player 2 like a VS player on foot (`fn_80040EFC`). Game info keeps 0x48 bytes per port (+0x14 lives, +0x18/+0x1A health and most): player 2 gets player 1's lives, and its health bar's fill (`fn_800FC718`, placed without the port's HUD offset in story mode) is moved onto its own view. The story only brings back player 1 after a death, so player 2, 4 s after its death (`fn_80083C70` sets state 0x13), loses a life and reappears beside player 1 through the player's own put-on-foot method (`fn_80078B9C`). In flight, either Arwing shot down makes the game retry from its checkpoint (one life from the shared count), and that retry deletes every Arwing with its pilot (`fn_8003CE84` on game info +0x188's group): when the retry makes player 1 again, player 2 and an Arwing are made again too, after any pilot left behind is deleted (`fn_8003CFD0`) and the players' motion sets (four slots at 0x802C4410, two per player) not held by the new player 1 are let go; tested with four retries in a row in Mission 1, and in Missions 5 and 10 (all three of Mission 10's parts, its last two reached by clearing the ones before). Mission 3 stays one player (its player is a stage object of its own, `fn_800AC9B8`, and the players `fn_800796A4` makes are frozen stand-ins there), and so do the parts riding on an Arwing's wing (made by another module, m10). (The stage table's "Missions 11 and 12", stages 32 and 33, aren't story missions: they have no module and a placeholder name, and crash with co-op off too.) Settings (resolution, anti-aliasing, textures, 16:9, 60 fps) apply as usual; 16:9 widens both views. | `coop.c`, `hle.c` |
| **Start screen look** | The start screen (`launcher.c`, SDL's 2D renderer) is drawn like a cockpit display, all in code (no game art): cards and buttons with the top-left and bottom-right corners cut at 45 degrees (`chamfer`, `panel`: `rrect` draws radius 9 and up that way, smaller shapes stay round) and thin cyan frames, amber for the selected control, titles slanted (`g_shear`: each glyph as two triangles with the top moved right), and a background of cyan warp stars, a scrolling grid, corner marks and, on the main page, a radar under the controllers panel. `SFA_LAUNCHER_SCRIPT=<keys>` saves a screenshot per step to `build/GF7E01/launcher_NN.bmp`. | `launcher.c` |
| **File mods** | `user/mods/<mod>/` mirrors the disc's files (the `files` folder of an extracted disc; a mod may also keep them under its own `files/`): each file there replaces the disc's file of the same path, at any size, with no rebuilt disc image. The game finds its files through the disc's file table (FST: name, offset and size of each), which it reads from the disc at boot, so `dvd.c` serves a rewritten copy of it in which each replaced file has the mod file's size and a new offset past the end of the disc (aligned to 32 KB, below 4 GB), and reads there come from the mod file; the disc itself is unchanged. The start screen's **Mods** page (`mods.c`, `launcher.c`) lists the mod folders, turns each on or off and orders them (a mod lower in the list wins when two change one file); `user/mods.cfg` keeps that (`on <folder>` / `off <folder>` lines, in order), and a folder seen for the first time is on, at the end. The game's code is recompiled into the program, so `.dol` and `.rel` files in a mod are left out. `[mods]` lines in the log list what each mod replaced. `SFA_NO_MODS=1` turns every mod off for a run. | `dvd.c`, `mods.c` |
| **Instant aim** | In VS online this player's view is drawn turned by the inputs still on their way, so the control delay isn't seen when aiming; only the picture changes, never the game's memory (`aim.c`, `gx_turn` in `gx.c`). | `aim.c`, `bots.c`, `gx.c` |
| **Netplay** | Local-network play, Dolphin-style lockstep (`netplay.c`): every player runs the whole game from their own disc and only controller input crosses the network. A PADRead is a frame: each machine's own controller (its port 1) is sent to the others for a frame 3 frames later and PADRead waits until it has every player's input for the frame. The start screen's **LAN** page hosts (2-4 players; shows this machine's addresses) or joins by address; a star over TCP port 47820, the host relaying. Before the game boots the host sends its 60 fps setting and its memory card saves; joiners play on a copy of them (`user/netplay/card_a`). About once a second every copy compares a sampled hash of RAM; a mismatch or a lost connection shows a notice on screen. This needs **deterministic time** (`threads.c`): normally the time base, decrementer, retrace and audio DMA follow the host clock, so the same input played out a little differently each run (two replays of one recorded VS match differed in RAM within seconds). In netplay (or with `SFA_DETERMINISTIC=1`) the guest sees a virtual time base that advances 3 ticks per loop back-edge (counted through the safepoint budget, and readable between safepoints so tight loops like AIInit's audio-clock calibration see it move) and jumps to the next timed event when no thread is runnable; interrupts land at the same point of execution every run, and the host only paces it. With it, two replays (and a Windows and a Linux build) matched in all 24 MB of RAM at every 10th frame from boot into a VS match. The story pilot picker is off in netplay. Testing: `SFA_NETPLAY_HOST=<players>` / `SFA_NETPLAY_JOIN=<address>` connect without the start screen, `SFA_NETPLAY_DELAY=<frames>` sets the input delay; `SFA_INPUT_RECORD` / `SFA_INPUT_REPLAY=<file>` record and replay every PADRead, `SFA_RAM_HASH=<file>` (with `SFA_RAM_HASH_EVERY`) hashes each MB of RAM per call, `SFA_RAM_DUMP_AT=<prefix>:<call>,...` dumps RAM. **Online rooms** (internet play, under way): `server/room_server.py` (Python 3, standard library only, TCP port 47821; `server/setup-server.sh` installs it as a systemd service on a Linux server, `server/SERVER-SETUP.txt` walks through an Oracle Cloud Always Free one) keeps rooms: public ones are listed (lowest ping first) and Quick Match joins the fullest open one or makes one; a private room is joined by its 5-letter code; only players of the same version see or join each other's rooms, and a room's host can remove players. When the host starts, the server gives each player its port and an input delay from everyone's ping to it, then passes the game's netplay messages between the room's players: every player has one connection, to the server (`g_relay`), so nobody opens a port, and if anyone leaves the match ends for all. The client side is in `netplay.c` (`netplay_room_*`, state in `NetRooms`, `runtime.h`). **In the game's menu** (`online.c`): the VS Number of Players screen gets an **Online** row under 4 Players (hidden for now, until the room server is online: `SFA_ONLINE=1` shows it). The game's screen (module m2) knows only three rows: it draws the highlight with `fn_800A1160(0x1002002B, 88, 96 + 57 * row)` every frame (the cursor row is the byte at 0x802995F0) and the row's description with `fn_800A8774` right after (0x94 bytes on), so the Online row is drawn over the picture, choosing it keeps the game's cursor on row 2 while skip hooks leave out its highlight and description, and the moves and A that act on the Online row are taken out of PADRead's input. A opens the room screens over the paused game (as the story pilot picker does): Quick Match, Browse Rooms, Create Room (public or private, 2-4 players), Join with Code, the player's name (`user/online.cfg`), and the room (the host starts or removes players). Typing works for the code and name (letters type instead of pressing buttons there), and Up/Down picks each letter on a controller. When the host starts, the server gives each player a ticket and every game restarts with it (`updater_relaunch`; `SFA_ROOM=ticket`, `SFA_ROOM_TICKET`), since every copy must start from the same state; once all are back the match starts as above, from the host's settings and saves (a game that can't get back plays offline). **A view each**: in a network game every machine shows its own player over the whole screen, in the host's aspect ratio (16:9 or 21:9) when the room's host has widescreen on (its aspect setting goes to everyone with its 60 fps setting: widescreen widens the game's own camera, so all copies must match; the restart keeps the window fullscreen or its size). The copies must stay identical, and the game keeps per-view data such as screen positions in memory, so the game runs exactly as in a split screen whose every view is the whole screen: `bots.c` lays every player's view out as the whole screen (rectangle and zoom), they're all drawn and widened alike (`hle.c` `wide_view`), and 0x80385D38 names this machine's player (one view's HUD). Only the drawing differs: each view's update adds the display lists it draws (its 3D and its HUD) to the frame's four lists of them, whose entries come from one end of a buffer, so `bots.c` notes the range of entries each view made and, as the frame is sent (`GXCallDisplayList` from `fn_801751BC`), has `gx.c` (`gx_hide`) record the other views' draws without drawing them. Two copies in a match then differ in 4 words of RAM (0x80385D38 and each camera's +0x24C copy of it). SFA_NET_SOLO=<player> shows that view without netplay (testing); SFA_FRAME_DEBUG=1 logs a VS frame's clears, copies and scissor writes. Testing: `SFA_MENU_DEBUG=1`, `SFA_ONLINE_KEYS=<keys>` (the restarted game's `--auto-keys`), `SFA_ONLINE_DUMP=1`, `SFA_ONLINE_ENV=K=V|K=V`, `SFA_ONLINE_NAME=<name>`; `--dump-frames` also saves the window now and then while an overlay is drawn (`window_*.bmp`, `overlay_*.bmp`). Testing: `SFA_ROOM_SERVER=<address>[:<port>]`, `SFA_ROOM=create[:<max>]|private[:<max>]|quick|join:<code>|list`, `SFA_ROOM_START=<players>` (a room's host starts once that many are in), `SFA_ROOM_NAME=<name>`; `SFA_NETPLAY_DELAY` overrides the server's delay when every player sets it. | `netplay.c`, `threads.c`, `launcher.c` |
| **Internal resolution** | The start screen's **Resolution** switch (1x, 2x, 3x, 4x, Auto; saved as `res=` in `user/launcher.cfg`, `SFA_RES_SCALE=<n>` overrides it, 0 = Auto) draws the EFB at that many times the console's 640x528; Auto picks enough for the window's height at startup (800p Deck: 2x, 1080p: 3x). Only the GL side grows: the framebuffer and depth buffer, viewport and scissor, and the EFB-copy textures (the copy shader reads the scaled EFB, and the guest samples copies with normalized coordinates, so they stay sharp); presenting blits the scaled XFB rectangle. The guest still sees 640x528 everywhere, and `SFA_EFB_READBACK` copies read every n-th pixel. 4x held the same 30 fps as 1x in a Mission 2 run on the test PC. | `video.c`, `launcher.c` |
| **Widescreen** | The start screen's **Aspect ratio** switch (`widescreen=` in `user/launcher.cfg`: 0 4:3, 1 16:9, 2 21:9; `SFA_WIDESCREEN=0/1/2`): perspective views that cover the whole screen see `wide_factor()` as far sideways (4/3 for 16:9, 7/4 for 21:9; gx.c scales the projection's x terms by its inverse; views into part of the screen, such as render-to-texture, keep theirs), the EFB is that much wider (`g_xn` = 12, 16 or 21 times the resolution scale, so the extra view gets its own pixels) and the picture is shown 16:9 or 21:9 (an ultrawide window up to 2.5:1, such as 2560x1080 or 3440x1440, is filled). In 16:9, 2D (orthographic) drawing such as the HUD and menus is stretched sideways, as in Dolphin's widescreen hack; in 21:9 it keeps its 16:9 shape, centered, so the HUD and menus aren't stretched further and the extra width is all 3D. The game decides what to draw from two 4:3 views, which are widened at their source so nothing pops in at the left and right edges: the camera's horizontal angle (+0x14, binary angle) and height/width (+0x20), with the sin/cos the cull test uses (`fn_800182F0`; a hook on `fn_8015F068`), and the graphics library's projection, built by `fn_801803D0` (angle, shape, near, far) and its lens-shift variant `fn_80180598` (cutscene shots only): for the gameplay camera (called from `fn_8003D9D4`) and the cutscene camera (`fn_800ACF04`) the angle is widened to `wide_factor()` the tangent and the shape kept, and gx.c then leaves that projection alone. In a VS match (state 22) the split screen's views (640 x 222 for two players, 318 x 222 for three or four) are shown that much wider too, so they are widened the same way (before, they kept 4:3: stretched sideways, with objects culled at their sides); other views narrower than 632 pixels keep 4:3, as do the bots' hidden 64-pixel views. `SFA_WIDE_CAMERA=0` turns the source widening off. **Culling margin** (in 4:3 too): models whose bounding spheres are smaller than the model vanished at the sides as the camera turned (whole hull sections of the Great Fox on its VS map, while still on screen). Two culls are widened past the picture by `SFA_CULL_MARGIN` degrees (default 25, 0 = the game's own): the graphics library's view planes, built at 0x802FA0F0 by `fn_801803D0` (planes are columns: x row 0, y row 1, z row 2; turned outwards in an entry hook on `fn_80174E28`, which it calls right after; parts are tested against them in `fn_801626CC` and its like), and the game's own object test (`fn_80068C7C` and its like: the camera's half-angle sine and cosine at +0x94..+0xA0, rewritten when `fn_800182F0` calls `fn_8015F068` again, returning to 0x800184C8). The picture is unchanged; on Katina Outpost and the Great Fox map VS still held 60 fps. Testing: `SFA_P1_TURN=<x>` makes player 1 turn on the spot in a VS match, `SFA_BOTS_IDLE=1` keeps bots still, `SFA_DUMP_EVERY=<n>` / `SFA_DUMP_SKIP=<n>` save every n-th frame of a VS match with `--dump-frames` (400 at most), and `SFA_PROJ_DEBUG=1` logs the projection's callers and the library's planes. | `gx.c`, `hle.c`, `video.c`, `launcher.c` |
| **Anti-aliasing, texture filtering** | The **Anti-aliasing** switch (Off, 2x, 4x, 8x; `msaa=`, `SFA_MSAA=<samples>`) draws into a multisampled EFB that is resolved into the plain one before every EFB copy, readback and present. Textures the game samples with a mip filter and a max LOD above 0 get GL-made mipmaps and 16x anisotropic filtering (`SFA_ANISO=<n>`, 0 off); before, every texture was sampled from its full-size level only. The window is asked for a plain (non-multisampled) default framebuffer; if the driver still makes it multisampled (an antialiasing override in the NVIDIA control panel, for instance), the picture is drawn into it as a textured quad instead of blitted, since a single-sampled FBO can't be blitted into a multisampled one (`GL_INVALID_OPERATION`, which left the window black). | `video.c`, `gx.c` |
| **HD texture packs** | Each texture the game loads gets its Dolphin name, `tex1_<w>x<h>[_m]_<XXH64 of the base level>[_<XXH64 of the palette entries it uses>]_<format>` (checked against a Dolphin 5 dump: every name matched). A PNG of that name anywhere under `user/GF7E01/textures/` replaces it, at any size; the `_m` mark is matched either way, and palette textures also match Dolphin's `$` (any texture hash) names. `SFA_DUMP_TEXTURES=1` (or `dump_textures=1` in `user/launcher.cfg`) saves every texture to `user/GF7E01/dump/textures/`; `SFA_TEXTURE_PACK=0` ignores packs. The PNG reader and writer (with their own inflate) and XXH64 are in `texpack.c`, so there are no new libraries. EFB copies (render-to-texture) aren't replaced. | `texpack.c`, `gx.c` |
| **Texture upscaling** | The start screen's **Textures** switch (Off, 2x, 4x; `tex_upscale=`, `SFA_TEX_UPSCALE=2/4`) runs every decoded texture through 2xBR (Hyllian's xBR level 2, written from its description; 4x is two passes) before upload: corners next to an edge blend toward the color across it. Textures under 8 pixels on a side (often ramps and lookup tables) are left alone, and big ones get a smaller factor so none passes 2048x2048 worth of pixels. A 128x128 texture takes about 6 ms at 4x. Texture-pack replacements and EFB copies aren't upscaled. | `texscale.c`, `gx.c` |
| **Diagnostics** | `--dump-frames` saves every 15th presented frame to `build/GF7E01/frames/*.bmp`. Files are named by frame number and older runs' files aren't removed, so empty the folder before a run you want to compare. `--no-video` runs headless. With `SFA_GX_DEBUG=1`, each new draw configuration, texture upload (with how many source bytes are non-zero), EFB-to-texture copy and ARAM DMA is logged, and decoded textures are saved to `build/GF7E01/textures/`. | `video.c`, `gx.c` |

Keyboard: arrows/WASD = control stick, Enter = START, Space/J = A, K/Backspace = B, L = X, I = Y,
Q/E = L/R, Z = Z, numpad 8/4/6/2 = C-stick.

### How the runtime provides the hardware

| Piece | How | Where |
|---|---|---|
| **Threads** | Each guest thread runs on its own host thread with its own `Ctx`, and a baton lets one run at a time. `OSSaveContext`/`OSLoadContext` are HLE: saving records the context a host thread owns, and loading hands the baton to its owner, starting a host thread the first time an `OSCreateThread` context is loaded. The SDK's own `SelectThread` does all scheduling. | `threads.c` |
| **Exceptions/interrupts** | The generator puts `RT_SAFEPOINT` on every loop back-edge (3,700+). When an interrupt or the decrementer is due and MSR[EE] is set, the runtime saves registers into the current `OSContext` (marked EXC) and calls the SDK's registered handler with the `__OSDispatchInterrupt` sequence. `OSLoadContext` of that context `longjmp`s back, like `rfi`, which also works when another thread later switches back to it. | `threads.c` |
| **Decrementer** | `mtdec`/`mfdec` become a host timer, so `OSAlarm` (timeouts, `OSSleepTicks`, DVD retries) works through the recompiled `DecrementerExceptionCallback`. | `threads.c` |
| **VI** | A 59.94 Hz retrace sets the VI interrupt bit and runs `__VIRetraceHandler`, which wakes `VIWaitForRetrace` sleepers and runs the game's retrace callbacks. | `runtime.c` |
| **Hardware registers** | `0xCC000000` is a register file, so reads return what was written. EXI/SI transfers complete instantly. The AI sample counter runs at 48 kHz. | `runtime.c` |
| **ARAM** | 16 MB with instant DMA and the ARAM interrupt. | `runtime.c` |
| **DSP** | A fake mailbox completes the SDK task loader's handshake (`0x8071FEED`, then "task init" `0xDCD10000` via the DSP interrupt). No microcode runs, so there's no audio yet. | `runtime.c` |
| **Disc drive (DI)** | The disc is read straight from a disc image (`.iso`/`.gcm`), or rebuilt virtually from an extracted disc like `orig/GF7E01` (`boot.bin`, `bi2.bin`, apploader, DOL, FST and all 960+ files at their FST offsets). The boot loader reads `boot.bin`, the DOL and the FST through the same layer, checks the disc ID is GF7E01 and that the DOL's size and CRC32 match the `main.dol` the code was translated from (the generator records them in `funcs.h`), and refuses another disc with a clear message. Read, disc-ID read, inquiry and status commands complete immediately with the DI interrupt, and the SDK's DVD driver runs unchanged. | `dvd.c`, `runtime.c` |
| **HLE overrides** | Console output, DSP boot, MMU setup, context switching, `GXDrawDone` (no GPU), `PADRead` (host input), `__OSReadROM` (system font), `OSNotifyLink`/`OSNotifyUnlink` and the `CARD` API. | `hle.c` |
| **Entry hooks** | An `entry NAME` line in `hle_overrides.txt` keeps the recompiled function but makes it call `rt_hook_XXXXXXXX(c)` first, so the runtime can watch or adjust its arguments. A `skip NAME` line makes it call `int rt_skip_XXXXXXXX(c)` first instead, and return at once when that gives nonzero (used to leave out the bots' hidden VS views). Used for `OSExitThread` (ending host threads), set-current-stage (`--stage`) and logging stage starts. | `hle.c`, `threads.c` |

The generator also emits **extra entry points** for calls into the middle of a function (8, all in
`__save_fpr`/`__restore_fpr`), and the timebase uses a high-resolution clock (`__AI_SRC_INIT` measures 1/48000 s).

## Next

1. **Performance:** a disk cache for compiled shaders (removes the first-time hitches), and GPU-side
   vertex transform if the Steam Deck needs more headroom.
2. **Performance:** the GX thread is now the limit in Mission 1's busiest scenes (about 11,800 small draws
   and 50,000 vertices a frame); a smaller vertex layout or GPU-side transform would lower it.
3. **Indirect textures** (the TEV indirect stages, BP `0x10`–`0x27`). Unused through the front end and Mission 1
   (0 of 27 million draws), so this waits until a later stage needs it.
4. **Steam Deck:** release packages exist (see *Release packages*); still to do: the windowed renderer
   on Linux and a test on the Deck itself (controls, fullscreen under gamescope, speed).
5. **Longer play:** later parts and bosses of each mission, VS mode menus and the bonus games are
   untested (they need real play, or menu scripts that wait for each menu to accept input).

### Debugging aids

- **Reaching later parts:** `SFA_CLEAR_PART=<seconds>[:<stop stage>]` marks each stage part cleared once it
  has been played that long (until the stop stage), so the game moves on through its own logic (state 16
  of the state machine `fn_8000ECC8`, outcome byte game info +0x142 = 7) with the state earlier parts
  build up. With `--stage=0 --auto-press` and `SFA_CLEAR_PART=20:4`, Mission 1's final boss is reached in
  about two minutes. `SFA_AUTO_CHARGE=1` makes `--auto-press` fire charged lock-on shots, which damage
  bosses. `SFA_GAME_STATES=1` logs the state machine's states.
- **Finding what a module does:** `SFA_COUNT_CALLS=<name prefix>` (e.g. `mb01b:`) counts calls to those
  functions and reports them every 10 s from the stop stage on. `SFA_PROBE=<hex address>` prints the
  object (`r3`) and vector arguments of every 997th call (`SFA_PROBE_EVERY=n`), and with `SFA_PROBE_NAN=1`
  (field `SFA_PROBE_FIELD`, default `0x80`) the first calls where that float has turned NaN, with what
  changed and the `+0x10` parent chain. `SFA_RAM_SNAPSHOTS=<seconds>` saves main RAM to
  `build/GF7E01/ram_NN.bin`. In a `-DRT_WATCH` build, `SFA_WATCH=<addr>:<len>` with `SFA_WATCH_NAN=1`
  reports writes of infinite floats with the guest call stack and FPRs. `SFA_VEC_DEBUG=1` logs
  `PSVECNormalize` inputs too small to normalize.
- **`SFA_LAUNCHER_SCRIPT=down,enter,…`** drives the start screen for testing: every 0.6 s it saves
  `build/GF7E01/launcher_NN.bmp` and presses the next key (`up down left right pgdn enter esc start`;
  anything else waits a step); it quits after the last one. Scripts use the built-in browser unless
  `SFA_LAUNCHER_DIALOG=1` is set too. With `SDL_VIDEODRIVER=offscreen` (Linux) it runs without a window;
  a stand-in `zenity` on `PATH` then tests the system-dialog path.
- **`--help`** lists the options. **`--fullscreen`** and **`--window=WxH`** set up the window; F11 or
  Alt+Enter toggles fullscreen.
- **`--dump-frames`, `--no-video`, `--auto-press`.**
- **`--auto-keys=start,w,down,a,…`** presses one button per 1.5 s step from launch (`w` waits), then
  hands over to `--auto-press`. Directions also move the stick. Menus ignore input for a moment after
  they appear, so fixed timing is fragile.
- **`--stage=N`** starts stage N instead of Mission 1 (the first stage of any of the ten missions), and
  **`recomp/tools/mission_test.py`** runs a list of missions and saves logs and contact sheets.
- **`SFA_GX_DEBUG=1`** logs draw configurations, textures (with how many source bytes are non-zero),
  TMEM preloads, EFB-to-texture copies and ARAM DMA, and saves decoded textures as images.
- **`SFA_GX_FRAMEDUMP=<n>`** lists every batch of frame *n*.
- **`SFA_PROFILE_NATIVE=1`** (Windows, with `SFA_PROFILE=1`) samples the instruction the game thread is
  running every millisecond. Every 10 s it prints the hottest source lines through the build's debug info,
  and a breakdown of the generated code by kind of guest operation.
- **Crash reports** include the host call stack: function and line on Windows, and offsets on Linux to
  resolve with `addr2line -f -e sfa <offset>`.
- **`SFA_PROFILE=1`** prints the hottest guest functions, the GX stage times, GX frames built and the
  EFB-to-texture copies (with the time spent waiting on them under `SFA_EFB_READBACK`), every 10 s of wall
  time. With `SFA_FPS=1` too, each frame that comes more than 80 ms late prints a `[stall]` line: how long
  the renderer spent on that frame, and which guest functions (and threads) were sampled during the gap,
  or how much of it the guest was idle. A `[prof] split` line gives, per 10 s, how long the GX thread
  worked, how long the renderer spent in its frames, and how long the guest waited in `GXDrawDone` or on
  a full GX ring. This shows which thread limits the frame rate.
- **`SFA_EFB_READBACK=1`** reads EFB-to-texture copies back into guest RAM (slow; the old path).
- **`SFA_GX_WORKERS=n`, `SFA_GX_DEFER=0`, `SFA_GX_VERIFY=1`:** the number of vertex worker threads, the old
  inline vertex path (for comparison), and checking the workers' output against one thread.
- **Crash reports:** a fatal error (`rt_fatal`) or a host crash (a signal on Linux, an unhandled
  exception on Windows) appends a report to `user/crash.log`: the message, build date, guest registers,
  current stage and the last 64 guest functions entered. Outside test runs it also shows an error box.
  When stdout isn't a terminal and it isn't a test run, all output goes to `user/sfa.log` (the last
  run), so runs started from Steam or a file manager leave a log too.
- **`SFA_FPS=1`** prints, every 5 s, the presented frame rate, the longest gap between frames and how
  many exceeded 50 ms, shader compiles, texture uploads, audio underruns and dropped samples, output
  samples that went past 16 bits, and how far the audio limiter turned the mix down.
- **Audio limiter:** the game's mix goes well past 16 bits in loud scenes (up to ~3x in Mission 1),
  and the console's DSP compressor, which the game turns on, brings it back down. `ax.c` stands in
  for that with a look-ahead limiter on the final mix: it eases the gain down over 1 ms before a loud
  peak and back up over ~150 ms. Without it, a fifth of the samples in Mission 1's loudest stretch
  were hard-clipped (heard as distortion). `SFA_AUDIO_LIMIT=0` turns it off, for comparison.
- **`SFA_AX_DEBUG=1`** logs AX frame and AI buffer counts. **`SFA_DUMP_AUDIO=1`** writes everything
  played to `build/GF7E01/audio.wav`.
- **`SFA_GX_TEXADDR=<hex>`** shows which code binds that texture address and which display list sets it.
- **Write watchpoint:** a build with `-DRT_WATCH=ON` (in its own build folder) and
  `SFA_WATCH=<hex addr>:<hex len>` logs every non-zero write to that range with the functions that made it.

## Build

```sh
python configure.py && ninja             # once: split the game (needs your disc in orig/GF7E01)
python recomp/tools/ppcrecomp.py         # writes build/GF7E01/recomp/*.c
cmake -S recomp -B build/GF7E01/cmake -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build/GF7E01/cmake
build/GF7E01/cmake/sfa --selftest        # run from the project root
```

On Windows with Visual Studio's bundled clang, also pass
`-DCMAKE_C_COMPILER=".../VC/Tools/Llvm/x64/bin/clang.exe" -DCMAKE_RC_COMPILER=".../llvm-rc.exe"`.

### The European disc (GF7P01)

The European disc is its own build of the game (a different `main.dol`, modules and data, the same source
with every address moved), so it is recompiled on its own into a second program, `sfa-eu`, from the same
runtime. Its text is in English, German, French, Spanish or Italian, chosen from the console's language
(`OSGetLanguage`, replaced in `hle.c`: the start screen's Language box when a European disc is chosen, or
`SFA_LANGUAGE=en/de/fr/es/it`). Unlike the USA disc, it keeps its menu, briefing and subtitle text as
pictures in a file per language (`fpc/select%d.fpc`, `ressc%d%d.fpc`, the movie and stage files), so
copying those files into the USA build can't translate it.

```sh
# once, with your European disc extracted to orig/GF7P01 (sys/ and files/):
dtk dol split config/GF7P01/config.yml build/GF7P01   # dtk's function list: config/GF7P01/**/symbols.txt
python recomp/tools/match_versions.py GF7P01          # pairs it with the US program: config/GF7P01/from_GF7E01.txt
python recomp/tools/ppcrecomp.py --version GF7P01     # build/GF7P01/recomp
cmake -S recomp -B build/GF7P01/cmake -G Ninja -DSFA_GAME=GF7P01   # (+ the compiler options above)
cmake --build build/GF7P01/cmake                      # sfa-eu
```

- **`match_versions.py`** aligns the two programs' function lists on fingerprints (each function's
  instructions with the address fields blanked): 5363 of the US program's 5375 functions and every
  module's pair up (4968 are identical apart from addresses). Then it walks each pair side by side: where
  both build an address (`lis` + `addi`/load, or r13/r2-relative) the two are the same variable, and where
  both call a function, the same function. 8124 data addresses pair up that way.
- **`ppcrecomp.py --version`** gives each European function its US twin's name, so `hle_overrides.txt`,
  the SDK names and the runtime's hooks apply unchanged (a hook keeps its US address in its name:
  `rt_hook_8003E968`). A function only this disc has is named `pal_fn_...`.
- **`port_runtime.py`** (run by the build) copies `recomp/runtime` with each US address in it (`0x8...`
  literals and `f_8...` names) replaced by the European one (`version_map.py`): a function's, a variable's,
  an address inside a known object at the same offset, a return address inside a function that grew by
  the matching call. Anything else stops the build with a list. The disc ID and region come from the build
  (`RT_GAME_ID`, `RT_GAME_REGION`, `RT_GAME_PAL`): saves go to `user/GF7P01/`.
- **PAL video:** a European console's boot ROM leaves the video interface on in PAL mode, which VIInit
  reads back; started as NTSC, VIConfigure refused the game's switch to EURGB60 (its 60 Hz mode). The
  runtime sets the display config register (0xCC002002) and the TV mode at 0x800000CC to PAL for this disc.
  The game then asks the console's 60 Hz setting (`OSGetEuRgb60Mode`, from SRAM, which isn't emulated:
  50 Hz). At 50 Hz it ran with PAL's frame rates (25/50) while frames are shown at 60, so 10-20% too fast;
  the runtime answers 60 Hz (a `GF7P01:` line in `hle_overrides.txt`, for that version only), so it uses
  EURGB60, the USA disc's timing (30/60, and the 60 fps option applies).
- **Either program takes either disc:** `sfa` finds or is given a European disc, or the start screen's
  Browse… picks one ("Ready to play (Europe)"), and it runs `sfa-eu` next to it on that disc with its own
  options plus `--play` (and the other way round). Packages hold both programs (`package.py
  --eu-build-dir`), and updates replace both.

Tested on Windows: the European disc boots to the title (the Nintendo Europe health warning, the European
letter set in name entry) and into Mission 1 in German (menus, the briefing, the radio subtitles) and in
French and Italian; its game clock keeps pace with the frames shown (30/60 rates); `sfa` with the
European disc runs `sfa-eu`; the USA build still plays Mission 2. (The blue square that flashes in the
radio window's portrait slot as it opens is the game's own: the USA disc does it too.)

### Linux and Steam Deck

Build with clang, which the release packages use. gcc works too, but its code for the generated sources is
much slower: in Mission 2 (headless, alternating runs on an i5-1135G7) the game's code was busy 27.7-29.3%
of the time built with gcc 14 against 16.5-17.4% with clang 19. On the Steam Deck that is the difference
between holding 60 fps on foot or not. On Debian or Ubuntu:

```sh
sudo apt-get install build-essential clang cmake ninja-build pkg-config libsdl2-dev
CC=clang cmake -S recomp -B build/linux-clang -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build/linux-clang
build/linux-clang/sfa --selftest         # run from the project root
```

The generated sources from `ppcrecomp.py` are the same on every platform, so a Windows checkout can be
built from WSL without regenerating. Tested in WSL Debian 13 (gcc 14, SDL2 2.32.4): the build has no
warnings, the self-test passes 5/5, and a 90 s headless run (`--no-video --auto-press`) boots into
Mission 1 with streamed music. The windowed renderer hasn't been tried on Linux yet.

For the Steam Deck, the binary needs glibc 2.34 or newer (its newest symbol is `GLIBC_2.34`) and
`libSDL2-2.0.so.0`, which SteamOS has. Copy `build/linux/sfa` (or a release package) to the Deck with your disc
image next to it. If it won't start there, build
inside Valve's Steam Runtime SDK or on the Deck itself.

### Updates

`updater.c`: `recomp/VERSION` holds the release version, compiled in as `SFA_VERSION`, shown on the start
screen and logged at boot. Bump it before each release, and tag the release `v` plus that version.
- **The check:** when the start screen opens (unless `check_updates=0` in `user/launcher.cfg`, or
  `SFA_NO_UPDATE_CHECK` is set), a background thread fetches the repository's releases from GitHub's API
  and picks the newest one above this version that has this platform's package. Pre-releases count. The
  download URL must be a GitHub release asset of this repository.
- **The offer:** a banner reads "Update available". Y, U or a click installs it.
- **Installing:**
  - It downloads into `user/update/` and checks the file against the size GitHub reports.
  - It unpacks with `tar`, which also reads `.zip` on Windows 10/11.
  - It moves the files over the program's. On Windows the running `sfa.exe` and `SDL2.dll` are renamed to
    `*.old` first, and removed at the next start; on Linux the old binary is unlinked.
  - It restarts with the same arguments (`execv`, or a new process on Windows).
- **Tools:** downloads use `curl`, or `wget` where there's no curl. Both run without the Steam runtime's
  `LD_PRELOAD`/`LD_LIBRARY_PATH`, so no libraries are added.
- **Tested end to end:** with `SFA_VERSION_OVERRIDE=0.2.0` and `SFA_UPDATE_TEST=1`, which allows the check in
  scripted runs, from a copy of each package. On Windows (curl) and Linux (wget) it found v0.2.8, installed
  it byte-identical to the release's program, and restarted into it.

### Release packages

`python recomp/tools/package.py` (on Windows) or `python3 recomp/tools/package.py` (on Linux, after the
Linux build) makes `dist/sfa-recomp-<platform>/` and a `.zip`/`.tar.gz` of it (about 11 MB). It holds the
executable (stripped on Linux; `SDL2.dll` on Windows), `sfa.sh` on Linux (starts fullscreen),
`font-licenses.txt` (for the built-in fonts) and `PLAY.txt` with the setup steps, controls and options. It
never contains game data: players put their own disc image next to the executable, and that's all.

**Start screen** (`launcher.c`): started without a disc on the command line, the program first shows a
launcher: a dark gradient with a slow starfield and a planet's glow, the title, a game disc card (the
disc, its status and Browse…), a Window/Fullscreen switch, and Play and Quit. It uses SDL's 2D renderer
and needs no files: text is drawn with the system font compiled into the program (Droid Sans: the IPL
font is Yay0-decompressed and its 2-bit sheet copied into an atlas at 1x, and at 3x upscaled with sharpened
edges for large text), and rounded shapes come from a generated disc texture. It works with the mouse
(hover highlights), the keyboard and a controller (a focus ring marks the selected control; button badges
in the footer). Browse… opens the system's file dialog on its own thread, so the screen keeps drawing:
Windows' Open dialog (`GetOpenFileName`), or on Linux `kdialog` (KDE, the Steam Deck's desktop) or
`zenity`, started without `LD_PRELOAD`/`LD_LIBRARY_PATH` so the Steam overlay and runtime stay out of it.
With a controller, in the Deck's Game Mode (gamescope), or when no dialog program exists, a built-in
browser opens instead (places: program folder, home, Desktop, Downloads, drives on Windows,
`/run/media/$USER` and `/media` on Linux), showing folders and `.iso`/`.gcm` files, an extracted disc
folder as one entry, and compressed images marked for conversion. A picked disc is checked at once (disc
ID GF7E01, and the DOL's size and CRC32), so a wrong disc is refused there with the reason. The choices are kept in `user/launcher.cfg`. `--play`, a disc on the command line, any testing
option or `SFA_NO_LAUNCHER=1` skips it; if no window can be opened, the program looks for the game as below.
Tested on Windows: picking the test ISO in the browser and pressing START boots from it, and a disc with one
changed DOL byte shows "different version of the game".

**Finding the game:** a disc image or extracted-disc folder named on the command line, or else, in the
current folder and then next to the executable: `orig/GF7E01/`, or any `.iso`/`.gcm` file whose disc ID
is GF7E01 (any file name). When it's found next to the executable, the program runs from there, so saves
go to that folder's `user/` too; a package runs from a shortcut, a file manager or Steam. Compressed
images (`.rvz`, `.wia`, `.gcz`, `.ciso`, `.wbfs`, NKit) can't be read; the program says to convert them
to ISO with Dolphin's Convert File. Tested on Windows and in WSL Debian with an image rebuilt from the
extracted disc: booted from the folder, from an image argument, from an image found in the current
folder and next to the packaged executable (into Mission 2), and a disc with one changed DOL byte was
refused.

The generated code is derived from the game's code, so it stays under `build/` and is never committed.
Regenerate it from your own dump.

## How the translation works

- **One C function per guest function:** `void f_XXXXXXXX(Ctx *c)`. Function boundaries come from
  decomp-toolkit's analysis (`config/GF7E01/symbols.txt`).
- **CPU state** (`runtime/ppc.h`): GPRs, FPRs as `{ps0, ps1}` paired-single pairs, CR, LR, CTR, XER.CA/SO,
  FPSCR, GQRs and other SPRs.
- **Memory:** guest RAM is a 24 MB buffer mirrored at `0x80000000`/`0xC0000000`, accessed big-endian
  through `rd*`/`wr*`. Hardware registers (`0xCC000000`, including the GX FIFO at `0xCC008000`) and the
  locked cache (`0xE0000000`) go to runtime slow paths.
- **Control flow:**
  - Branches inside a function become `goto`.
  - `bl` becomes a direct C call.
  - `blr` becomes `return`.
  - A `b` to another function becomes a tail call.
  - `bctr` becomes a `switch` over that function's jump-table targets (read from the 164 jump tables dtk found), falling back to `rt_jump`.
  - `bctrl` and `blrl` go through `rt_call`, which binary-searches the generated function table.
  - Conditional branches implement all BO/BI forms, including CTR decrement.
- **Floating point:**
  - Single-precision ops round through `float`.
  - `fmadd`-family ops use C `fma` (Gekko fuses them).
  - Single loads and ops write both paired-single slots.
  - All `ps_*` ops and quantized `psq_l`/`psq_st` (u8, s8, u16, s16, float with GQR scale) are supported.

## Known gaps (for later milestones)

- **Not booted yet (milestone 2):** needs the HLE SDK (OS init, heaps, threads, interrupts) and running `__start`/`main`.
- **REL modules (milestone 3):** the 22 `.rel` files are not translated yet. They also need an `OSLink` replacement.
- **Code that rewrites LR or the stack to change control flow** won't work as compiled code.
  This includes setjmp/longjmp, C++ exception unwinding (`ExPPC_*`) and thread context switches.
  These need runtime replacements once the game is observed to use them.
- **Approximations:** XER.OV/SO are not tracked, and FPSCR rounding modes are ignored. FP record forms
  (`Rc=1`) are rare and not modelled. `fres`/`frsqrte` return exact results, not hardware estimates.
- **Performance is untuned:** registers live in `Ctx`, so the compiler must reload them around memory accesses.
