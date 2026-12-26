#!/usr/bin/env python3
"""web/*.html -> source/*_pagina.h (las páginas van dentro del .nro).
Con --revisa: falla si un .h no es el de su página."""
import pathlib, sys

raiz = pathlib.Path(__file__).resolve().parent.parent
mal = []
for web, h, nombre in (("pasar", "recibir_pagina", "k_pagina"), ("insignia", "insignia_pagina", "k_insignia")):
    o = "/* De web/%s.html, con tools/pagina.py: no se edita a mano. */\nstatic const char %s[] =\n" % (web, nombre)
    for l in (raiz / ("web/%s.html" % web)).read_text("utf-8").splitlines():
        l = l.strip()
        if l:
            o += '    "' + l.replace("\\", "\\\\").replace('"', '\\"') + '\\n"\n'
    o = o[:-1] + ";\n"
    h = raiz / ("source/%s.h" % h)
    if "--revisa" not in sys.argv:
        h.write_text(o, "utf-8")
    elif not h.exists() or h.read_text("utf-8") != o:
        mal.append(h.name)
sys.exit("viejo: %s (python3 tools/pagina.py)" % ", ".join(mal) if mal else 0)
