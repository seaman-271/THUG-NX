# Third-party notices

THUG-NX is licensed under GPL-2.0-or-later (see [LICENSE](LICENSE)). It builds on the following work:

- **[PathofRadiance-NX](https://github.com/seaman-271/PathofRadiance-NX)** (GPL-2.0): the runtime, renderer and
  build scripts started as copies of its files.
- **[fepor-recomp](https://github.com/haegemonia76/fepor-recomp)** (GPL-2.0-or-later, commit
  `a95fa20f4b5bc9f940b438731de314ff0563d3cd`, version 0.3.5), by haegemonia76 and contributors. These files come
  from it, some with changes:
  - `switch/include/fepor/ppc.h` and `switch/include/fepor/dispatch.h`
  - `switch/third_party/fepor/fp.cpp` (`fres`/`frsqrte`, from Dolphin's `Common/FloatUtils.cpp`, Copyright 2018
    Dolphin Emulator Project, GPL-2.0-or-later)
  - `switch/third_party/fepor/guest_shim.cpp`

  The game code that it generates comes from the player's own disc and is never part of this repository.
- **Noto Sans** (SIL Open Font License 1.1, Copyright 2022 The Noto Project Authors): the letters in
  `switch/render/menu_font.h` and `switch/render/button_font.h`.
- **SMAA** (Jimenez et al., www.iryoku.com/smaa): `switch/render/shaders/smaa_*.frag` and `smaa_tables.cpp` are written after its method.
- **deko3d** and **libnx** (zlib and ISC licences), **devkitA64** and **uam** (devkitPro): needed to build, not
  included here.
