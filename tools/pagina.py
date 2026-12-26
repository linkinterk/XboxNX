#!/usr/bin/env python3
"""web/pasar.html -> source/recibir_pagina.h (la página va dentro del .nro).
Con --revisa: falla si el .h no es el de esa página."""
import pathlib, sys

raiz = pathlib.Path(__file__).resolve().parent.parent
lineas = [l.strip() for l in (raiz / "web/pasar.html").read_text("utf-8").splitlines()]
o = "/* De web/pasar.html, con tools/pagina.py: no se edita a mano. */\nstatic const char k_pagina[] =\n"
for l in lineas:
    if l:
        o += '    "' + l.replace("\\", "\\\\").replace('"', '\\"') + '\\n"\n'
o = o[:-1] + ";\n"
h = raiz / "source/recibir_pagina.h"
if "--revisa" in sys.argv:
    sys.exit(0 if h.exists() and h.read_text("utf-8") == o else "source/recibir_pagina.h está viejo: python3 tools/pagina.py")
h.write_text(o, "utf-8")
