# Tony Hawk's Underground for Switch: status (2026-12-28)

Static recompilation of the American GameCube version (GTDE52, rev 0) with a deko3d renderer. The
runtime and renderer come from the Path of Radiance port. Left out on purpose: save states,
the CRT filter with its handheld/docked settings.

## Install
`build/switch/thug-nx.nro` and your own disc image (.iso or .rvz) go to `sdmc:/switch/thug-nx/`.
Start it in application mode (hold R over a game), not from the album. Saves: `saves/` in there.
Hold Minus: settings; tap it while playing: next camera angle. L + R + Plus: restart.
Never publish: `out/`, `build/`, `ryu/`, `run/` (generated code and game data).

## Build
- Code: `tools/gen_game.sh game.iso` (see README). After a change of HOOK/NATIVE names: `python3 tools/patch_units.py names out/generated`.
- Switch: `make -C switch game -j6`. Test build: `... TEST=1 [DEKO_DEBUG=d]`, it reads `env.txt`.
- PC (reference renderer): `ninja -C build/host -j6 fepor-rt-host fepor-queue-test`

## Test
- `tools/run.sh` PC, `tools/ryu.sh` Ryujinx with its own profile in `ryu/` (`NRO=thug-nx` for the
  release build, `MENU=1` shows every settings tab). `tools/pad.py` makes button scripts.
- Free skate: `'a@60..400/40 down@1000 a@1050..6000/70'`.
- Load a skater: `'a@60..400/40 down@1000 down@1040 a@1100 a@1250 x@1450 down@1530 a@1600 a@1800 a@2000'`
  with a card folder that has a save.

## Checked
- PC: films, menus, story start, free skate, save and load a skater, soft reset, sound.
- Ryujinx: free skate docked, settings menu, release NRO in handheld (films only).
- Real Switch, handheld, build of 27 Dec 23:28: GPU 5-8 ms, menus 53-60 fps, New Jersey 29.5-60 fps, bound by the
  game's own thread.
- Ryujinx, 28 Dec: 4:3 and 16:9, Switch button pictures, settings tabs, release NRO.
- Real Switch, 28 Dec (clips): spine transfers with ZL/ZR.
- NOT checked: an acid drop, later levels, driving, the rail and goal editors, zoom (ZR) and reset (ZL) in create-a-skater.
- PC and Ryujinx, 28 Dec: create-a-park L raises, ZL lowers, R zooms in, ZR zooms out, help line and loading picture say so; create-a-skater
  L/R rotate; the title picture fills 16:9; the menu cursor moves after quitting free skate.

- Real Switch, handheld, build of 28 Dec 00:09 (native skinning): 82% of frames at 60 fps, 16% at 30; game thread still the limit.
- Real Switch, build of 28 Dec 03:49: about 96% of refreshes at 60 fps, 34-47 in wide New Jersey views; the GX decoder thread was the limit there, not the graphics chip.
- PC, 28 Dec: 2 players split screen, each controller moves its own skater, motor commands per controller.
- PC, 28 Dec: flip, grab, grind, spin, off the board and on again; free skate ran in 15 levels, also the secret ones (pictures looked at: nj ny sj ru vn hn sc2).

## Findings
- Speed on the console (log of 28 Dec 17:57, named with `tools/pclog.py` and the .elf of that build): in the slow views the game's own thread
  is 93% busy, the decoder and the renderer wait 38% of the time. No function of the game has more than 4%. "guest lr" is sampled in the
  interrupt poll and favours code that asks for interrupts: trust the "pc" lines. A new compiler profile (28 Dec, 9 levels) gained nothing,
  because it did not fit the trimmed code (see "Round of 28 Dec, evening").
- Material lists: the game calls a list of some 30 register writes before every piece. `MaterialLists` in gx.cpp remembers for about 900
  lists what each changes, by the registers before it (97% known); `FEPOR_MATERIAL_CHECK=1` runs them the slow way too and compares.
- Animations: about 270 pieces a picture from the audio memory, each with an interrupt. `request_audio_memory` copies them at once;
  `FEPOR_PIECE_CHECK=1` compares (one wrong per level load is the check's own: the buffer is used again).
- Layers in one plane (windows on walls) need the same depth to the last bit: gx.cpp and all vertex shaders use the same fused arithmetic.
- Clamped textures: smaller levels are made on the CPU so that the edge texels stay pure (`upload_clamped`).
- Textures of one frame beyond the 16 MB staging memory go to blocks of their own (`staging()`), before they were drawn white.
- A script called as a menu callback must not end in `Goto` to another script: the caller's rest is lost (dead menu after quitting).
- Tricks start from events that `f_800bff04` sends BEFORE it fills the pad (`f_8017cdf4`): change the buttons for both
  (`skater_input` in thug.cpp). Z also needs its pressure byte, 0x19. L is L1, R is R1.
- Compiler profile: `cmake -S switch/runtime -B build/pgo -G Ninja -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_CXX_FLAGS=-fprofile-generate
  -DFEPOR_HOST_OPT=-O2 -DUNIT_DIR=$PWD/build/switch/trim` (the trimmed code, as the Switch build compiles it), build fepor-queue-test, `tools/tour.sh LEVEL SECONDS PAD` for each level, then `llvm-profdata merge -o
  out/pgo/thug.profdata run/prof/*.profraw`. switch/Makefile uses it when it exists (PGO=0: not). Same scene in Ryujinx:
  33/47/52/56 fps without, 40/52/54/60 with. Redo it after larger changes.
- `tools/level.sh NAME LEVEL SECONDS EVERY PAD`: any level on the PC (nj ny fl sd hi vc sj ru se vn hn sc sc2 dj ph sk5ed). `L30` in PAD:
  30 frames after the skater can move. Ryujinx: `LEVEL=ny tools/ryu.sh`.
- spec_keys.txt has the shaders of all levels (tours, second path: 0.02% of draws or less were new).
- FEPOR_WIDE=0 starts in 4:3 (16:9 is the default now), FEPOR_SKIP=0/1/2 sets the skipped films on the PC.
- Animation data is read from ARAM in many small DMAs with busy waits: `intr_soon()` delivers the interrupt at once.
- The game animates vertex colours without flushing the cache by address. Models caught changing are
  marked `restless` in gx.cpp and packed every frame. A model's first change can show one stale frame or so.
- Some draws have no vertices. They are skipped and not counted.
- Texture uploads count towards a command chunk (`kUploadDraws`): too many in one crashed at level load.
- std::thread::detach does not work with this libc: it ends the program.
- The log says "efb: poke ... ignored" once per run; not looked into, nothing visible.
- Films are VID1 (Factor 5); ffmpeg cannot read them. The recompiled decoder managed 17 fps in Ryujinx. Its block steps are
  native now (`vid_*` in native.cpp, checked bit for bit with `FEPOR_NATIVE_CHECK=211`): 30 fps, about 60% of the time idle.
- Gameplay in Ryujinx (docked, this PC): about 18 to 55 fps, lowest just after a level loads and in wide town views.
- The game leaves exponential fog of strength zero on for nearly every draw. It sent everything to the slow generic
  shaders; `fog_state()` in gx.cpp now treats it as no fog. In the log, `spec N/0` must equal the number of draws.
- Loading pictures are written pixel by pixel with GXPokeARGB. hw.cpp collects them (`send_pokes`), `on_poke` shows them
  as one textured rectangle. Depth pokes are still ignored.
- Open: "gx: command 0x.. is not valid here" 8 times at once on the console (level select), never seen in Ryujinx.
- 16:9 is the game's own option (Options, display). thug.cpp makes text 3/4 as wide then; pictures (titles, score
  box) are still stretched. Tests: `FEPOR_WIDE=1` (PC) or `WIDE=1 tools/ryu.sh`.
- thug.cpp also holds the PS2 layout: `skater_pad` changes the pad for everything but the objects RailEditor and
  GoalEditor; button characters in text follow it, except menu ones (`\m`) and tool help ("= Rotate"...).
- Free skate on the PC: `'a@60..280/40 b@340..560/50 down@680 a@800..1400/70 b@1700..2600/90'`. `FEPOR_TEXT_LOG=1` lists button
  texts, `FEPOR_CAMERA=97` presses the camera button. The pause menu's own camera script hangs outside that menu.
- `FEPOR_NATIVE_ONLY=mark_seen FEPOR_NATIVE_CHECK=29` compares only that native function.
- Button scripts must go through `tools/pad.py` first: `"$(python3 tools/pad.py 'a@60..400/40 ...')"`.

## Round of 28 Dec, morning
- L1/R1 and L2/R2 are separate. The scripts still have the PS2 triggers: `find_trigger` asks for them as the PS2 does. Transfers want
  L1 + R1 in the GameCube code: `with_either()` gives it L2 or R2 (the PS2 manual: either one). `zl`/`zr` in pad scripts.
- Controllers: ports 1 and 2 (si.cpp, input.cpp), `P2|` in pad scripts. `port_of()` in thug.cpp finds the port of a skater's buttons
  through the game's servers. `FEPOR_PORT_LOG=1`. Handheld Joy-Cons and controller No. 1 are both player 1. Only player 1 has
  the settings and the restart. No custom layout and no GameCube pictures any more.
- Rumble: until now motor commands were only logged. `pad_motor` -> `Rumble` in input.cpp. `FEPOR_TRACE=rumble`.
- 16:9 is locked: `load_script` swaps the names of the 4:3 and letterbox scripts for the 16:9 one. "Screen Mode" stays in the game's options.
- Lit alpha: with lighting on, opacity comes from the channel too (material x ambient). It was taken as 1: menu clouds (5% and 2%) were solid.
- Skater's shadow: the clip offset (BP 59) moves the viewport as well as the clip box. The shadow is drawn mid-screen and copied from the corner.
- Loading: reads waited for the graphics thread while the game held it at a breakpoint; now they go on (`gx_held()`), read-ahead 8.
- World geometry (16-bit normals) and the shadow pass use the packed path in map.vert. `FEPOR_MAP_CHECK=1 FEPOR_GPU_MAP=1` with
  fepor-queue-test compares it with the CPU decoder. `FEPOR_FORMATS=a:b` counts formats, `FEPOR_OPS=file` lists every command.
- The profile needs `FEPOR_GPU_MAP=1` (tour.sh sets it), else it trains a path the console does not use.
- Console log: PC samples cover the 20 s BEFORE the line. "gpu busy" includes waiting, "gpu-v23 work" does not.
- `tools/qb.py` reads scripts, `tools/fn.py` prints a generated function.
- The passes over all meshes of a scene (`f_80077630`) prefetch: tools/patch_units.py puts `ahead()` in. Gain not measured (needs the console).
- Checked 28 Dec 07:45: queue test with map check in nj ny sc2 hn, two players and two emulated pads in Ryujinx (motors opened without error),
  release NRO boots in Ryujinx. NOT checked: anything of this round on the console, felt rumble, single sideways Joy-Cons.
- Ryujinx: the decoder thread sleeps ~86% of the time in New Jersey now. The console's next limit should be the game thread (flat profile).
- 2 players get a round blob as shadow; that is the game.

## Round of 28 Dec, UI and films
- 16:9 UI: `draw_text`, `draw_sprite` and `place_corner` (GXPosition3f) in thug.cpp shrink flat pictures to 3/4 width towards one point.
  `find_places()` walks the script elements once per frame and picks the point by name: menus 320, score box left, cash and goals right,
  full-width rows stay. New oddities on a screen: `FEPOR_2D_LOG=60` + `tools/names2d.py LOG FRAME QBDIR` lists every piece with its names.
- "Screen Mode" is out of the options: `load_script` turns that line into a call of `nullscript` (an empty `else` hangs the game).
- Words: `this_console()` turns "Nintendo GameCube" into "Nintendo Switch" and "Memory Card" into "microSD" and drops "in Slot A", in scripts and the program's messages.
- Films: this game draws them with 6 TEV stages (not 5), all are 4:3 without bars of their own. `correct_viewport` enlarges them evenly to
  the full width; 1/8 is cut at the top and bottom. `FEPOR_FILMS=bird,dc` plays films on the PC.
- Speed: sound is mixed on core 1 (`Dsp::Impl::work`, `FEPOR_AX_THREAD=0/1`); the game's bit-by-bit sqrtf (593 calls in the code) is one instruction.
- Checked: PC and Ryujinx only. A single all-blue film picture was seen once, before films were recognised; not seen again in about 100 captures.

## Round of 28 Dec, sizes in KB and bigger parks
- 1 memory card block = 8 KB; saves fill whole blocks. `add_text` in thug.cpp turns "N blocks" into N x 8 KB, or MB from 1000 KB up.
- The game has 32 MiB of memory (`kMem1Size`), the console had 24. `make_region` enlarges three heaps for the larger pools: "Park Editor",
  "Script", "FrontEnd". A pool that does not fit returns null and overwrites low memory: "indirect branch ... not in dispatch table" later on.
- Parks end at the first of: 2480 pieces (`kMostPieces`), nodes, components, vectors, or the memory that playing needs (`park_limit`; the
  formula there is measured). Random pieces of all sizes: 800. 1x1 pieces: 1934. Least free memory when playing those: 779 and 471 KB.
- Save: over 15000 bytes (about 1230 pieces) a park is packed to 4 bytes per piece, flag 0x5034 at +0xA. The file is the same size; the
  original game cannot read a packed one. Smaller parks are written as before.
- `can_place` allows overlap and uneven ground, on the grid. `place_at_cursor` refuses the same piece twice in one place. Delete takes the newest.
- "Big fence" (hidden set "Floors") is not in the game's save table. Players cannot select it.
- Tests: `FEPOR_PARK_FILL=n` fills a park (`FEPOR_PARK_SMALL=1`: only 1x1 pieces; `FEPOR_PARK_LOG=1`: a line per frame) and logs a checksum,
  the same after saving and loading. Main menu to Create-a-Park: 5 times down. Rebuilding a full park takes 70 ms per piece on the PC.
- Checked on the PC and in Ryujinx, not on the console.

## Faster saving (28 Dec)

- The time went into the scripts, not the card: each message stayed 20 frames and then until 3 seconds were over. `shorter_wait()` in
  `load_script` changes `mem_card_message_pause` 3 -> 0 seconds and `create_dialog_box_with_wait` 20 -> 6 frames.
- `save_to_card()` (SaveToMemoryCard, 8012fbb0) waits for the .gci to be written (at most 5 s) and returns false if that failed, so the game
  shows "Save failed!". Before, it said "Save Successful" while the write was still waiting in the background.
- PC, in game frames: save 160 -> 35, save list 100 -> 20, load 60 -> 25. Checked: new save, overwrite, reload, 1,934-piece park, folder that
  cannot be written; new save in Ryujinx. Not measured on a real Switch: the game thread stands still during the write there.

## Round of 28 Dec, native feel

- The bigger parks round had a side effect: with 32 MiB the game takes the console for a developer's (free arena over 24 MB, `f_80014c28`):
  debug menus, all levels open, no intro films, no bedroom at the start. `find_console` in thug.cpp sets it back. `FEPOR_DEVELOPER=1` on the PC keeps it.
- Scripts of our own: `switch/runtime/scripts/port.qs`, compiled by `tools/qbc.py` into `port_scripts.h`. `load_script` renames the game's
  script `x` to `port_x` where we define `x`. `LaunchScriptDebugger` is the bridge to C++ (`port_command`).
- Autosave (story): after goals and when a level is left, not after "Do you want to save now?" was answered (`save_asked`); not inside a chain of lessons. It needs a story that was saved or
  loaded once. Corner text only. Setting in the Saves tab. "Save Game" overwrites the known file at once, "Save As New" asks for a name.
- Every row of the pause menu needs its icon child, else the cursor's script jumps to nowhere (80044644).
- Names: `keyboard.cpp` (system keyboard, own thread). PC: `FEPOR_KEYBOARD=text`, empty = cancel.
- Users: `users.cpp`. The first user keeps `saves/` (`owner.txt`), others get `saves/user-<id>`.
- Loading pictures with a GameCube pad are recognised by hash and drawn anew (`loading_art.cpp`, `tools/bake_art.py`): Joy-Con or Pro. `FEPOR_PRO=1`.
- Card interrupts come at once: the game stands still 23 ms instead of 141 for a save (PC); 138 ms in Ryujinx.
- Loading, native.cpp: every script is packed again when loaded (`pack`), script names were searched one by one (`find_name`), audio memory
  was copied 16 KB at a time with waiting. `FEPOR_LOAD_CHECK=1` unpacks and compares: 4,500 scripts right, 0.01% larger than the game's.
  PC, one run each: first load 1.56 -> 1.21 s, second 0.49 -> 0.47 s.
- `loading_speed()` in runtime_main.cpp: CPU boost while `rt::loading`; it ends with the picture, at a film, or at a frame of over 300 draws.
  Ryujinx answers 4b59 (it reports no system version), so the boost itself has never run.
- Sound mixer and input thread moved from core 1 to core 2 (above the renderer): the GX decoder has core 1 nearly alone. Not measured.
- NOT checked on a console: all of this, above all the keyboard's answer, choosing a user, rumble strengths, boost, threads.
- The black loading picture that came up now and then (1 PC run of 3): at a GX breakpoint the CPU-written picture overtook older commands,
  which then drew over it. Such pictures now go through the command queue (`gx_slot_pokes` in hw.cpp).
- Corner texts: never destroy one while its script runs (crash). `corner_over()` stops drawing "Saving..." after 2 s, cutscenes freeze its
  script. "Autosave failed" comes after the next level has loaded (`NotSessionSpecific`). Checked with a read-only card, both ways.

## Round of 28 Dec, evening

- White surfaces for a moment: the texture table was emptied whole when it was full. Now the textures unused for longest go
  (`make_room`, render_textures.cpp). Checked in Ryujinx with a table of 1,900: no reset, nothing white.
- Music that stopped for good (also after making a skater): when the decoder is late by more than its 0.5 s buffer, the sound frame
  (`f_800fec80`) plays silence until the decoder takes its next block; if the buffer fills up first, each waits for the other.
  `music_frame` in thug.cpp goes on by itself; log line "music: goes on after". Forced on the PC: silent for good without it, 4 of 4 went on with it.
- Films: each picture stays 2 refreshes (`swapInterval_`), and the film clock flag is set now (`display_movie`). Log line "film: pictures after".
- `join_tiles` in thug.cpp: bars and frames are tiles up to 0.7 pixels apart or over each other; each takes the edge of its neighbour.
- `round_buttons`: the middles of L, R, ZL, ZR are at the height of A and B.
- Port 2 is reported as connected when a second controller is there; in handheld any outside controller is player 2. PC: `FEPOR_PAD2=from-to`.
- `port.qs`: keyboard of the game hidden (only the console's), start at the main menu, no "Camera Angle" line (Minus does it), save question back.
- Code layout: the console samples lie in 209 functions, but these were spread over 47 MB and 1,300 pages, while the processor keeps 48 page
  addresses at hand. `switch/hot_functions.ld` (made by `tools/hot_order.py` from a console log and its .elf) puts them side by side, the parts that
  the profile never saw go elsewhere, and loops are no longer unrolled (one hot function: 59 -> 20 KB). `HOT=0` turns the first two off.
  The program must begin with `.crt0`: without it first in that file, it crashes at once.
- Compiler profile: it was recorded from the untrimmed code, but the Switch build compiles the trimmed one, so clang dropped about 75% of it
  without a word. Recorded again from the trimmed code; build.log now shows "hash mismatch" lines (363 left, mostly small or replaced functions; the heaviest are in gx.cpp and frame_queue.cpp).
  New Jersey in Ryujinx, two runs each, share of time that the game thread works: 78-90% -> 41-53% at 130,000-180,000 draws in 2 s, ~60% -> ~35% at
  50,000-75,000 (old profile and layout -> new ones). Not measured on the console yet.
- "Unlock everything" (Minus menu, Game; settings.ini "unlock"; PC: `FEPOR_UNLOCK=1`): `global_flag` in thug.cpp answers yes for the unlock flags
  of the scripts, and sets none. Three story scripts get the true answer, or the ending would be left out. The Kona film stays locked: its flag
  is also the 4:3 picture. Story chapters and goals are not unlocked.
- A script's own name: +C8 of its object. A second controller in a PC script needs a press with `p2` in it, `p2@5000` or `p2|a@950`.
- `patch_units.py names` also takes back the name of a function that is no longer replaced.

## Round of 28 Dec, night

- Jittery films: the film player writes its pictures without telling the texture cache (`memory_written`), and the cache then compared only 9 spots of
  a plane (`hash_spots`). Dark credits match there while the picture differs: of 1,300 pictures 66 Y, 219 U and 62 V planes would have been taken for the
  old one. The console log says the same ("changed without a word"). Now `draw_film` copies the three planes at the draw (`film_copy`, 8 in turn) and `snapshot` compares every byte of them.
  The display holds each picture for 2 refreshes, so "sooner / after 3" in the log is when they arrive, not what is seen.
- Endless loop in the sound library at the second film (Ryujinx, also in the build before): a late sound frame drops voices, and the film player frees them again.
  `sound_frame` lets it drop none.
- Second player's choice of skater: `second_picks` (`pick_profile`) keeps the controllers apart while the second player chooses.
- Right stick: full range from 8% to 95% of the way (`read_device`), "Invert right stick" for each direction (settings.ini `invertx`, `inverty`; PC: `FEPOR_TURN=1`,
  script tokens `cu cd cl cr`).
- Hair: its soft ends wrote depth before what is behind them was drawn. gx.cpp now draws the solid part first and the ends after it without depth.
- Hints: `other_buttons` writes "\b3 = Accept" with room around it. A long line begins left of the 4:3 picture, which `hidden_side` took for hidden: `Place::shown`.
- Level change: the blocks (`fade_out_anchor`) are as wide as the screen. Create-a-park: the pieces of the bar are joined (`join_tiles`).
- Menus that build a skater stood still for about 80 ms: `unpack` (8000c45c) and `hide_under_clothes` (80078690) in native.cpp, both compared with the game's
  own over 100 times. Not measured on the console yet.
- SMAA rests when the GPU needs more than 15.4 ms for a frame and comes back under 11 ms (log: "SMAA rests / is back").

## Round of 28 Dec, late

- No music and no voices after the first save of a new story: `AppendDigitsToFilenameUntilNoClash` calls `DisableReset` for the menus, and that flag (8034e480)
  also refuses every start of music and streams (800ea1f0, 80015de4). `port_autosave_now` now calls `EnableReset` after it.
- Two players: a text's shadow is a copy on the stack with its own string; `place_of_text` finds the text it belongs to. The menu's title and list
  go to the left edge (`second_panel`), `box_icon` to the right one. Stats messages: `console_message_vmenu`, left edge.
- Wide views on the console (log of 28 Dec 23:11): the decoder works 94% of the time at 60,000 draws a second, the renderer 73%. Its samples sit on
  cache misses (display lists, `MeshEntry`, event slots) and on entering `exec`. Now `run_registers` does the small commands, `Meshes::follow` and
  `next_draw` ask for the next ones ahead, and textures get their few places compared every fourth time (`loose`: every time). No difference on the PC or in
  Ryujinx (0.12 us a draw), whose caches hide this: needs a console log. `FEPOR_MAP_CHECK` and `FEPOR_MATERIAL_CHECK`: nothing wrong.
- Leaving out small or hidden pieces is not worth it: in New Jersey's widest view 1% are outside and 1% under a pixel.
- fepor-queue-test needs `FEPOR_GPU_MAP=1` for the decoder path that the console uses.

## Round of 29 Dec

- 2 PLAYERS and STATS menus: `Place::flush` puts the orange pieces against the right edge, `kTitleSide` keeps the whole star at the left one, the bracket over the Air bar is gone
  in STATS. `FEPOR_WIDE=0` on the PC shows the game's own 4:3 picture to compare with.
- Console log of 29 Dec (stock clocks, "Docked settings in handheld" on, so 1920x1080): decoder about 21 ms, renderer 19 ms, GPU 19 ms a frame in the widest view, 41 fps.
  About half of the time in `on_draw` was shared reference counts that two cores change.
- Events go to the renderer in groups of 64 (`EventGroup`) that own the meshes, setups and states; the events have plain pointers. The renderer keeps a group while a run
  or the glow needs it (`holds_events`, `let_go` from 8 groups on). `add_triangles` writes to an array without branches.
- NO dynamic resolution, ever (user's rule, 29 Dec): the picture always has the size of the setting. A version that shrank it was removed the same day.
- `in_between.cpp` (30 fps to 60) is gone, this game never used it. Compiler profile trained again on nine levels.
- fepor-queue-test counted a copy too few when it stopped in the middle of a frame (`late_copies`).
- The tears in the demo film are in the film. `FEPOR_MAP_CHECK`: one draw in 10,000 or so has a colour 3% off; gx.cpp was not changed in this round.

## Round of 29 Dec, decoder
- Console log of 29 Dec 10:35 (New Jersey from the bridge, handheld, stock clocks): 38-40 fps, about 2,400 pieces a picture. The GX decoder
  thread needs 22.5 ms, the renderer 14, the graphics chip 14.2, the game 18. The decoder has to lose about 30% for 60 fps there.
- Cheaper per piece in gx.cpp: one shared `GxRenderState` per distinct state, found by a running sum over the registers (`state_part`,
  `FEPOR_STATE_CHECK=1`); material lists by effect; 64 vertex formats kept instead of 8; `feed` decodes in place; a 48-byte packed format for
  walls with 3-4 layers (`pack_twice`, `twice` in map.vert), which went through the CPU path before.
- PC, same New Jersey run with 14.2 million draws, one pair of runs: decoder 1,688 -> 1,370 ms (-19%). Not measured on the console.
- The new format was compared on screen: Ryujinx, game paused, format switched every 240 frames: 2 of 255 at most in New Jersey.
- queue-test "FAIL" with 2 copies missing was the test's own count at the stop (`miss_copy`).
- Next if this is not enough: share the decoder's work with the renderer's core, which is about 45% idle in that view.

## Round of 29 Dec, four cores (1.0.0)

- **Cores.** `four_cores()` (clock.cpp) asks the kernel for the core mask (`threads-v9` in the log). With all four (a
  forwarder that asks for them, e.g. a 4-core one from Sphaira) `help_core()` puts everything but the game (0), decoder (1)
  and renderer (2) on core 3. With three nothing moves. The 4-core layout is **untested**: Ryujinx gives mask 0x7.
- **Decoder split.** `runtime/src/relay.h`: the sink (`FrameSink`: textures, hashes, events, giving groups back) runs on a
  "gx helper" thread, core 3 or, with three cores, core 2 at a priority below the renderer. When the helper is 512 items
  behind, the decoder takes a part back. Tokens and draw done are passed on only after the helper has handled what is
  before them; so are waits for the graphics (`relay_idle`). `helper:` in the log. PC tests: on with `FEPOR_RELAY=1`.
  PC, decoder time per draw: nj -16%, sd -13%. Checked with ThreadSanitizer (gx, hw, relay, frame_queue).
- **Mesh store.** `render/mesh_store.h`: 16 MB for meshes that have been drawn over 8 pictures; found by `MapMesh::id`, so
  no compare, copy or `MeshInfo::build` when the camera turns (before, only 4-10% were reused in motion; now 52-87% come from the
  store). Joined draws may lie anywhere in it: indices are 32-bit when a run spans more than 65535 vertices. Paused
  pictures with and without the store: no pixel differs.
- Slow windows of the log at 11:33:45 were the game's own stops when changing screens, not a low rate.
- Pacing: the game works one picture ahead, and a late picture is shown at the next refresh. Below 60 the time of the
  decoder from break to break is what counts.
- Icon and version 1.0.0. New compiler profile, made with the helper on.
