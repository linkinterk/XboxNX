#!/usr/bin/env python3
"""Un GitHub de mentira para tests/enviar_test.c: guarda lo que le mandan en
build-test/github. python3 github_falso.py <puerto>"""
import base64, http.server, json, os, sys, time
D = "build-test/github"
os.makedirs(D, exist_ok=True)
vistos = set()
def modo():
    try: return open(D + "/modo").read().strip()
    except OSError: return ""
class H(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def di(self, code, obj):
        b = json.dumps(obj, indent=2).encode()
        self.send_response(code); self.send_header("Content-Length", str(len(b))); self.end_headers(); self.wfile.write(b)
    def auth(self):
        if modo() == "caido": self.connection.close(); return False
        if modo() == "401" or not self.headers.get("Authorization", "").startswith("Bearer github_pat_"):
            self.di(401, {"message": "Bad credentials"}); return False
        return True
    def do_GET(self):
        if not self.auth(): return
        if self.path == "/user": return self.di(200, {"login": "ana-9", "id": 1, "private": False})
        if self.path == "/repos/ana-9/XboxNX-registros" and modo() != "sin_repo":
            return self.di(200, {"id": 2, "name": "XboxNX-registros", "private": modo() != "publico", "owner": {"login": "ana-9"}})
        self.di(404, {"message": "Not Found"})
    def do_PUT(self):
        n = int(self.headers["Content-Length"]); b = b""
        while len(b) < n:
            c = self.rfile.read(min(65536, n - len(b)))
            if not c: return
            b += c
        if not self.auth(): return
        if modo() == "lento": time.sleep(5)
        if modo() == "sin_permiso": return self.di(403, {"message": "Resource not accessible by personal access token"})
        assert self.path.startswith("/repos/ana-9/XboxNX-registros/contents/"), self.path
        if modo() == "repetido" and not self.path.endswith("_b.txt"): return self.di(422, {"message": "sha wasn't supplied"})
        t = base64.b64decode(json.loads(b)["content"], validate=True)
        t.decode("utf-8")
        open(D + "/ultimo", "wb").write(t)
        k = int(open(D + "/cuantos").read()) if os.path.exists(D + "/cuantos") else 0
        open(D + "/cuantos", "w").write(str(k + 1))
        self.di(201, {"content": {"path": self.path}})
http.server.ThreadingHTTPServer(("127.0.0.1", int(sys.argv[1])), H).serve_forever()
