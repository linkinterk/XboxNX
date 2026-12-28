#!/usr/bin/env python3
"""Un GitHub de mentira para tests/enviar_test.c: lo que habría en la rama queda
en build-test/github/arbol. python3 github_falso.py <puerto>"""
import base64, hashlib, http.server, json, os, shutil, sys, threading, time
D = "build-test/github"
os.makedirs(D, exist_ok=True)
R = "/repos/ana-9/XboxNX-registros"
blobs, trees, commits, rama = {}, {}, {}, {"main": None}
cuenta = 0
lock = threading.Lock()
def modo():
    try: return open(D + "/modo").read().strip()
    except OSError: return ""
def sha(b): return hashlib.sha1(b).hexdigest()
def mover(c):
    global cuenta
    rama["main"] = c
    cuenta += 1
    shutil.rmtree(D + "/arbol", ignore_errors=True)
    os.makedirs(D + "/arbol")
    for n, s in trees[commits[c]["tree"]].items():
        open(D + "/arbol/" + n, "wb").write(blobs[s])
    open(D + "/cuantos", "w").write(str(cuenta))
class H(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    def log_message(self, *a): pass
    def di(self, code, obj):
        b = json.dumps(obj, indent=2).encode()
        self.send_response(code); self.send_header("Content-Length", str(len(b))); self.end_headers(); self.wfile.write(b)
    def auth(self):
        if modo() == "caido": self.close_connection = True; self.connection.close(); return False
        if modo() == "401" or not self.headers.get("Authorization", "").startswith("Bearer github_pat_"):
            self.di(401, {"message": "Bad credentials"}); return False
        return True
    def do_GET(self):
        if not self.auth(): return
        if self.path == "/user": return self.di(200, {"login": "ana-9", "id": 1, "private": False})
        if modo() == "sin_repo": return self.di(404, {"message": "Not Found"})
        if self.path == R:
            return self.di(200, {"id": 2, "name": "XboxNX-registros", "private": modo() != "publico", "owner": {"login": "ana-9"}, "default_branch": "main"})
        if self.path == R + "/git/trees/main":
            if not rama["main"]: return self.di(409, {"message": "Git Repository is empty."})
            t = commits[rama["main"]]["tree"]
            return self.di(200, {"sha": t, "tree": [{"path": n, "mode": "100644", "type": "blob", "sha": s, "size": len(blobs[s])} for n, s in trees[t].items()]})
        self.di(404, {"message": "Not Found"})
    def todo(self):
        n = int(self.headers["Content-Length"]); b = b""
        while len(b) < n:
            c = self.rfile.read(min(65536, n - len(b)))
            if not c: return
            b += c
        if not self.auth(): return
        if modo() == "lento": time.sleep(5)
        if modo() == "lento_captura": time.sleep(0.3)
        if modo() == "sin_permiso": return self.di(403, {"message": "Resource not accessible by personal access token"})
        j = json.loads(b)
        with lock:
            if self.command == "PUT" and self.path.startswith(R + "/contents/"):
                assert not rama["main"]
                d = base64.b64decode(j["content"], validate=True); s = sha(b"b" + d); blobs[s] = d
                t = sha(b"t" + s.encode()); trees[t] = {self.path.split("/")[-1]: s, "vieja.txt": s}
                c = sha(b"c" + t.encode()); commits[c] = {"tree": t, "parents": []}; mover(c)
                return self.di(201, {"content": {"path": self.path}})
            if self.command == "POST" and not rama["main"]: return self.di(409, {"message": "Git Repository is empty."})
            if self.path == R + "/git/blobs":
                d = base64.b64decode(j["content"], validate=True); s = sha(b"b" + d); blobs[s] = d
                return self.di(201, {"sha": s, "url": "x"})
            if self.path == R + "/git/trees":
                assert "base_tree" not in j
                t = {e["path"]: e["sha"] for e in j["tree"]}
                assert t and all(s in blobs for s in t.values())
                s = sha(b"t" + json.dumps(t).encode()); trees[s] = t
                return self.di(201, {"sha": s, "tree": [{"path": n, "sha": x} for n, x in t.items()]})
            if self.path == R + "/git/commits":
                assert j["tree"] in trees and j["parents"] == []
                s = sha(b"c" + b); commits[s] = j
                return self.di(201, {"sha": s, "node_id": "x", "tree": {"sha": j["tree"]}})
            if self.command == "PATCH" and self.path == R + "/git/refs/heads/main":
                assert j["force"] is True and j["sha"] in commits
                mover(j["sha"])
                return self.di(200, {"ref": "refs/heads/main", "object": {"sha": j["sha"]}})
        self.di(404, {"message": "Not Found"})
    do_POST = do_PUT = do_PATCH = todo
http.server.ThreadingHTTPServer(("127.0.0.1", int(sys.argv[1])), H).serve_forever()
