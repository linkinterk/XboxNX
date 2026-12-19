# Where nx/vk comes from

`vkr.c`, `vkr.h`, `vkr_thread.h`, `vkr_selftest.c`, `embed_spv.cmake`,
`CMakeLists.txt` and `shaders/` are SSX3NX's Vulkan renderer core
(`src/vk/` of SSX3NX, sBananz/SSX3NX, with changes of our own made before it
came here on 2026-12-05), GPL-3.0. SSX3NX's README credits its Switch
renderer work to OpenTrickyNX (DevCrashDay, GPL-3.0-only) and its NV2A
semantics to xemu (LGPL-2.1-or-later). `../../tools/gen_vsh_shaders.py` comes
from the same commit.

h2nx's changes to these files are marked `h2nx:`. The front end that
drives the core from this toolkit's back-end interface (`nx/src/nx_vk_backend.c`)
is h2nx's own; it follows SSX3NX's `src/vk/vkr_backend.c` where the two
toolkits agree.

`shaders/xbox.frag`'s indirect texture stages (bump environment, the
dot-product and dependent-read modes, `stage_fetch`; added 2026-12-07) follow
the rules of xemu's `hw/xbox/nv2a/pgraph/glsl/psh.c` (LGPL-2.1-or-later):
which earlier stage each reads, how a texel becomes a signed vector
(`sign1`/`sign2`/`sign3`, the dot mappings), and the reflection vector. The
GLSL is written here for this shader's own layout (stacked cube faces,
uniform block), not copied.

## En XboxNX

`vkr.c`, `vkr.h`, `vkr_thread.h` vienen de h2nx (`nx/vk/`, dukeflywalker/h2nx,
GPL-3.0), copiados el 2026-12-19; el único cambio es `#include "log_vkr.h"`.
Los `*_spv.h`, `spec_frag_gen.h`, `pipe_list_gen.h` y `vsh_progs_gen.h` son
los que genera su CMakeLists.txt (glslc sobre sus `shaders/`), sin programas
de vértices de ningún juego (`VSH_PROGS_N 0`). `../gpu_vk.c` es de XboxNX.
