#!/usr/bin/env python3
"""Serve web/index.html with a fake PS5 Download Manager API, to work on the page without a PS5.

Downloads progress by themselves; the file manager works on an in-memory tree.
Usage: python tools/mock_server.py [port]   (default port 8130)
http://localhost:8130 is the page of a phone or PC, http://127.0.0.1:8130 the one on the TV.
"""
import json
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse

ROOT = Path(__file__).resolve().parent.parent
PAGE = ROOT / "web" / "index.html"
START = time.time()
LOCK = threading.Lock()
GB = 1024 ** 3

TREE = {
    "/data": {"dir": True},
    "/data/ps5dm": {"dir": True},
    "/data/games": {"dir": True},
    "/data/games/backup-saves.zip": {"dir": False, "size": 12 * GB},
    "/data/homebrew": {"dir": True},
    "/data/homebrew/store.pkg": {"dir": False, "size": 48 * 1024 ** 2},
    "/data/homebrew/store-update.pkg": {"dir": False, "size": 12 * 1024 ** 2},
    "/data/readme.txt": {"dir": False, "size": 2048},
    "/mnt/usb0": {"dir": True},
    "/mnt/usb0/backup": {"dir": True},
    "/mnt/usb0/games": {"dir": True},
    "/mnt/usb0/games/big-game.pkg": {"dir": False, "size": int(60.1 * GB)},
}
DOWNLOADS = [
    {"id": 1, "name": "my-homebrew.zip", "host": "files.example.org", "dir": "/data/games", "state": "running",
     "size": int(25.69 * GB), "done": int(3.1 * GB), "speed": 0, "avg": 0, "eta": -1, "conns": 8, "active": 4,
     "accepted": 4, "refused": 4, "ranges": True, "insecure": False, "cert_error": False, "error": ""},
    {"id": 2, "name": "OBS-Studio-30.2.3-Windows.zip", "host": "github.com", "dir": "/data", "state": "done",
     "size": 158525553, "done": 158525553, "speed": 0, "avg": 18_400_000, "eta": -1, "conns": 8, "active": 0,
     "accepted": 8, "refused": 0, "ranges": True, "insecure": False, "cert_error": False, "error": ""},
    {"id": 3, "name": "", "host": "example.org", "dir": "/data", "state": "failed", "size": -1, "done": 0, "speed": 0,
     "avg": 0, "eta": -1, "conns": 8, "active": 0, "accepted": 0, "refused": 0, "ranges": False, "insecure": False,
     "cert_error": False, "page_error": True, "error": "the link opens a web page, not a file"},
]
JOB = None


def make_png(r, g, b):
    import struct, zlib
    w, h = 64, 64
    row = b"\x00" + bytes([r, g, b]) * w
    raw = zlib.compress(row * h)
    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xffffffff)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) + chunk(b"IDAT", raw) + chunk(b"IEND", b"")


MOCK_ICONS = {
    "PPSA01001": make_png(46, 125, 242),
    "CUSA00001": make_png(34, 160, 110),
}


def pkg(path, name, kind, size, title_id="CUSA00000", version="01.00", has_icon=False):
    return {"path": path, "name": name, "title_id": title_id,
            "content_id": f"UP0000-{title_id}_00-0000000000000000", "version": version,
            "kind": kind, "size": size, "has_icon": has_icon}


FOUND = [pkg("/data/homebrew/store.pkg", "Homebrew Store", "game", 48 * 1024 ** 2, "HB0000001", "01.00", False),
         pkg("/data/homebrew/store-update.pkg", "Homebrew Store", "update", 12 * 1024 ** 2, "HB0000001", "01.05", False),
         pkg("smb://192.168.18.157/GAMES/Astraea/base.pkg", "Astraea: Veil of Cygnus", "game", 24 * GB, "PPSA01001", "01.000.000", True),
         pkg("smb://192.168.18.157/GAMES/Astraea/update.pkg", "Astraea: Veil of Cygnus", "update", 2 * GB, "PPSA01001", "01.040.000", True),
         pkg("smb://192.168.18.157/GAMES/Astraea/dlc1.pkg", "Astraea: Expansion Pass", "dlc", 400 * 1024 ** 2, "PPSA01001", "01.000.000", True),
         pkg("/mnt/usb0/games/big-game.pkg", "Big Game", "game", int(60.1 * GB), "CUSA00001", "01.00", True)]
PKG_FREE = 42 * GB  # free on the console, for the installations
INSTALLS = [dict(pkg("/mnt/usb0/backup/old.pkg", "Old Homebrew", "game", 3 * GB), id=1, state="failed", time=int(START), got=0, total=0,
                 code=0x80b21104, error="space"),
            dict(pkg("/data/homebrew/store.pkg", "Homebrew Store", "game", 48 * 1024 ** 2), id=2, state="done", time=int(START), got=0,
                 total=0, code=0, error="")]
SCANNED = False
PHONE = 0
EXTRACTIONS = [
    {"id": 2, "time": int(START), "state": "done", "code": "", "error": "", "name": "my-homebrew.zip", "out": "/data/homebrew",
     "pkgs": ["/data/homebrew/store.pkg", "/data/homebrew/store-update.pkg"]},
    {"id": 1, "time": int(START) - 90000, "state": "failed", "code": "damaged", "error": "damaged: part2.rar", "name": "backup.part1.rar",
     "out": "/data/games", "pkgs": []},
]
HISTORY = [{"id": 1, "state": "done", "name": "store.pkg", "path": "/data/homebrew/store.pkg", "size": 48 * 1024 ** 2, "time": int(START)}]
CATCH = None
SETTINGS = {"limit": 0, "concurrent": 1, "favorites": ["/data/games"], "torbox": False, "smb": []}
SMB_NEXT = 1
TORBOX = []  # magnet links waiting for TorBox: adding, waiting (progress grows), then choose
NEXT_ID = 4
HISTORY_REV = 1
EXHIST_REV = 1
LOG = ["[12:00:00.000] main | PS5 Download Manager 0.1.0 (mock)"]


def tick():
    global HISTORY_REV, EXHIST_REV
    for d in DOWNLOADS:
        if d["state"] == "running":
            d["speed"] = 30 * 1024 * 1024 if d["active"] >= 4 else 9 * 1024 * 1024
            d["done"] = min(d["size"], d["done"] + d["speed"] // 2) if d["size"] > 0 else d["done"]
            d["avg"] = d["speed"] * 0.9
            d["eta"] = int((d["size"] - d["done"]) / d["speed"]) if d["size"] > 0 else -1
            if d["size"] > 0 and d["done"] >= d["size"]:
                d["state"] = "done"
                HISTORY.insert(0, {"id": d["id"], "state": "done", "name": d["name"], "path": f"{d['dir'].rstrip('/')}/{d['name']}",
                                   "size": d["size"], "time": int(time.time())})
                HISTORY_REV += 1
    running_cnt = sum(1 for x in DOWNLOADS if x["state"] == "running")
    for d in DOWNLOADS:
        if d["state"] == "queued" and running_cnt < SETTINGS.get("concurrent", 1):
            d["state"] = "running"
            d["size"] = d["size"] if d["size"] > 0 else 2 * GB
            d["name"] = d["name"] or "file.bin"
            running_cnt += 1
    for i in INSTALLS:
        if i["state"] == "installing":
            i["got"] = min(i["total"], i["got"] + i["total"] // 10)
            if i["got"] == i["total"]:
                i["state"] = "done"
                if i.get("delete_after"):
                    FOUND[:] = [f for f in FOUND if f["path"] != i["path"]]
                    TREE.pop(i["path"], None)
    if not any(i["state"] == "installing" for i in INSTALLS):
        for i in reversed(INSTALLS):
            if i["state"] == "waiting":
                i["state"], i["total"] = "installing", i["size"]
                break
    if CATCH and CATCH["state"] == "opening":
        CATCH.update(state="watching", left=120)
    elif CATCH and CATCH["state"] == "watching":
        CATCH["left"] -= 1
        CATCH["tried"] = CATCH.get("tried", 0) + 1
        if CATCH["left"] < 112:
            CATCH.update(state="choose", files=[{"size": 2 * GB, "name": "game.part1.rar", "host": "cdn.example.org"},
                                                {"size": 700 * 1024, "name": "installer.zip", "host": "ads.example.com"}])
    for j in TORBOX:
        if j["state"] == "adding":
            j.update(state="waiting", size=3 * GB)
        elif j["state"] == "waiting":
            j["progress"] = min(1.0, j["progress"] + 0.08)
            j["speed"] = 80 * 1024 * 1024
            if j["progress"] >= 1:
                j.update(state="choose", speed=0, files=[{"id": 0, "size": 2 * GB, "name": "game.part1.rar"},
                                                         {"id": 1, "size": GB, "name": "game.part2.rar"},
                                                         {"id": 2, "size": 1200, "name": "readme.txt"}])
    global JOB
    if JOB and JOB["state"] == "running":
        JOB["done"] = min(JOB["total"], JOB["done"] + max(1, JOB["total"] // 6))
        if JOB["done"] >= JOB["total"]:
            JOB["state"] = "done"
            finish_job(JOB)


def finish_job(job):
    for src in job["paths"]:
        name = src.rsplit("/", 1)[1]
        moved = {k: v for k, v in TREE.items() if k == src or k.startswith(src + "/")}
        if job["op"] in ("copy", "move"):
            for k, v in moved.items():
                TREE[job["to"] + "/" + name + k[len(src):]] = dict(v)
        if job["op"] in ("move", "delete"):
            for k in moved:
                TREE.pop(k, None)


def roots():
    out = [{"path": p, "free": 410 * GB if p == "/data" else 900 * GB, "total": 825 * GB if p == "/data" else 1000 * GB}
           for p in ("/data", "/mnt/usb0")]
    for s in SETTINGS["smb"]:
        out.append({"path": s["url"], "free": 1800 * GB, "total": 2000 * GB})
    return out


def listing(path):
    path = path.rstrip("/") or "/"
    if path not in TREE or not TREE[path]["dir"]:
        return None
    entries = []
    for k, v in TREE.items():
        if k != path and k.rsplit("/", 1)[0] == path:
            entries.append({"name": k.rsplit("/", 1)[1], "dir": v["dir"], "size": v.get("size", 0), "mtime": int(START)})
    entries.sort(key=lambda e: (not e["dir"], e["name"].lower()))
    return {"path": path, "root": path in ("/data", "/mnt/usb0") or any(s["url"] == path for s in SETTINGS["smb"]), "entries": entries}


class H(BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def send(self, code, body, ctype="application/json", extra=None):
        data = body if isinstance(body, bytes) else (json.dumps(body) if not isinstance(body, str) else body).encode()
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        for k, v in (extra or {}).items():
            self.send_header(k, v)
        self.end_headers()
        self.wfile.write(data)

    def body(self):
        n = int(self.headers.get("Content-Length") or 0)
        try:
            return json.loads(self.rfile.read(n) or b"{}")
        except ValueError:
            return {}

    def do_GET(self):
        global PHONE
        u = urlparse(self.path)
        q = parse_qs(u.query)
        with LOCK:
            tick()
            if u.path in ("/", "/index.html"):
                return self.send(200, PAGE.read_bytes(), "text/html; charset=utf-8")
            if u.path == "/api/state":
                if any(x in (self.headers.get("User-Agent") or "") for x in ("iPhone", "Android", "Mobile")):
                    PHONE = time.time()
                return self.send(200, {"version": "0.1.0", "build": 1, "lang": "pt", "uptime": int(time.time() - START),
                                       "roots_loaded": 121, "history_rev": HISTORY_REV, "exhist_rev": EXHIST_REV,
                                       "phone": time.time() - PHONE < 6, "address": f"http://192.168.100.14:{self.server.server_port}",
                                       "downloads": DOWNLOADS, "settings": SETTINGS, "catch": CATCH, "torbox": TORBOX,
                                       "job": JOB and {k: v for k, v in JOB.items() if k != "paths"}})
            if u.path == "/api/log":
                text = "\n".join(LOG) + "\n"
                return self.send(200, text, "text/plain", {"X-Log-Offset": str(len(text))})
            if u.path == "/api/history":
                return self.send(200, {"history": HISTORY})
            if u.path == "/api/extractions":
                return self.send(200, {"extractions": EXTRACTIONS})
            if u.path == "/api/pkg":
                found_list = [f for f in FOUND if SCANNED is True or f["path"].startswith(str(SCANNED).rstrip("/") + "/")] if SCANNED else []
                return self.send(200, {"installs": INSTALLS, "free": PKG_FREE, "margin": 512 * 1024 ** 2, "scanning": False, "scanned": bool(SCANNED), "found": found_list})
            if u.path.startswith("/api/pkg/icon/"):
                tid = u.path.split("/")[-1].removesuffix(".png")
                if tid in MOCK_ICONS:
                    return self.send(200, MOCK_ICONS[tid], "image/png")
                return self.send(404, "not found", "text/plain")
            if u.path == "/api/fs/roots":
                return self.send(200, {"roots": roots()})
            if u.path == "/api/fs/list":
                data = listing(q.get("path", [""])[0])
                return self.send(200, data) if data else self.send(409, {"ok": False, "error": "folder outside the allowed drives"})
            if u.path == "/api/fs/download":
                p = q.get("path", [""])[0].rstrip("/")
                entry = TREE.get(p)
                if not entry or entry.get("dir"):
                    return self.send(409, {"ok": False, "error": "file not found in the allowed drives"})
                name = p.rsplit("/", 1)[1]
                payload = f"mock content of {p}\n".encode()
                return self.send(200, payload, "application/octet-stream", {"Content-Disposition": f'attachment; filename="{name}"'})
        self.send(404, "not found", "text/plain")

    def do_DELETE(self):
        global HISTORY_REV, EXHIST_REV
        u = urlparse(self.path)
        q = parse_qs(u.query)
        with LOCK:
            if u.path == "/api/history":
                if q.get("mode", [""])[0] == "missing":
                    HISTORY[:] = [d for d in HISTORY if d.get("state") == "done"]
                else:
                    HISTORY.clear()
                HISTORY_REV += 1
            elif u.path == "/api/extractions":
                if q.get("mode", [""])[0] == "missing":
                    EXTRACTIONS[:] = [d for d in EXTRACTIONS if d.get("state") == "done"]
                else:
                    EXTRACTIONS.clear()
                EXHIST_REV += 1
            elif u.path.startswith("/api/smb/"):
                sid = int(u.path.rsplit("/", 1)[1])
                SETTINGS["smb"] = [s for s in SETTINGS["smb"] if s["id"] != sid]
            else:
                did = int(u.path.rsplit("/", 1)[1])
                kind = u.path.split("/")[2]
                items = {"history": HISTORY, "extractions": EXTRACTIONS, "pkg": INSTALLS, "torbox": TORBOX}.get(kind, DOWNLOADS)
                items[:] = [d for d in items if d["id"] != did]
                if kind == "history":
                    HISTORY_REV += 1
                elif kind == "extractions":
                    EXHIST_REV += 1
        self.send(200, {"ok": True})

    def do_POST(self):
        global NEXT_ID, JOB, SCANNED, CATCH, SMB_NEXT
        u = urlparse(self.path)
        b = self.body()
        with LOCK:
            parts = u.path.split("/")
            if u.path == "/api/downloads":
                if not str(b.get("url", "")).startswith(("http://", "https://")):
                    return self.send(400, {"ok": False, "error": "the link must start with http:// or https://"})
                DOWNLOADS.append({"id": NEXT_ID, "name": "", "host": urlparse(b["url"]).hostname or "?", "dir": b.get("dir", "/data"),
                                  "state": "queued", "size": -1, "done": 0, "speed": 0, "avg": 0, "eta": -1,
                                  "conns": b.get("connections", 8), "active": 0, "accepted": 0, "refused": 0, "ranges": True,
                                  "extract": bool(b.get("extract")),
                                  "insecure": bool(b.get("insecure")), "cert_error": False, "error": ""})
                if "/f/" in b["url"]:
                    DOWNLOADS[-1].update(state="failed", page_error=True, error="the link opens a web page, not a file")
                    CATCH = {"state": "opening", "download": NEXT_ID, "left": 0, "tried": 0, "error": "", "host": DOWNLOADS[-1]["host"], "files": []}
                NEXT_ID += 1
                return self.send(200, {"ok": True, "id": NEXT_ID - 1})
            if len(parts) == 5 and parts[2] == "downloads":
                d = next((x for x in DOWNLOADS if x["id"] == int(parts[3])), None)
                if not d:
                    return self.send(409, {"ok": False, "error": "no such download"})
                act = parts[4]
                if act == "pause":
                    d["state"], d["speed"], d["active"] = "paused", 0, 0
                elif act in ("resume", "retry", "url"):
                    d["state"], d["error"], d["cert_error"], d["active"] = "queued", "", False, 4
                elif act == "move":
                    direction = b.get("dir", "")
                    queued = [i for i, x in enumerate(DOWNLOADS) if x["state"] == "queued"]
                    idx_q = next((k for k, idx in enumerate(queued) if DOWNLOADS[idx]["id"] == d["id"]), -1)
                    if idx_q >= 0:
                        if direction == "top" and idx_q > 0:
                            item = DOWNLOADS.pop(queued[idx_q])
                            DOWNLOADS.insert(queued[0], item)
                        elif direction == "up" and idx_q > 0:
                            a, c = queued[idx_q - 1], queued[idx_q]
                            DOWNLOADS[a], DOWNLOADS[c] = DOWNLOADS[c], DOWNLOADS[a]
                        elif direction == "down" and idx_q + 1 < len(queued):
                            a, c = queued[idx_q], queued[idx_q + 1]
                            DOWNLOADS[a], DOWNLOADS[c] = DOWNLOADS[c], DOWNLOADS[a]
                return self.send(200, {"ok": True})
            if u.path == "/api/fs/mkdir":
                p = b.get("path", "")
                if p in TREE:
                    return self.send(409, {"ok": False, "error": "a file or folder with that name exists"})
                TREE[p] = {"dir": True}
                return self.send(200, {"ok": True})
            if u.path == "/api/fs/rename":
                src = b["path"]
                dst = src.rsplit("/", 1)[0] + "/" + b["name"]
                for k in [k for k in TREE if k == src or k.startswith(src + "/")]:
                    TREE[dst + k[len(src):]] = TREE.pop(k)
                return self.send(200, {"ok": True})
            if u.path in ("/api/fs/paste", "/api/fs/delete"):
                op = b.get("op", "delete")
                paths = b.get("from") or b.get("paths") or []
                JOB = {"op": op, "state": "running", "count": len(paths), "total": 6 * GB if op != "delete" else 12, "done": 0,
                       "current": paths[0].rsplit("/", 1)[1] if paths else "", "to": b.get("to", ""), "error": "", "paths": paths}
                return self.send(200, {"ok": True})
            if u.path == "/api/fs/extract":
                JOB = {"op": "extract", "state": "running", "count": 1, "queued": 0, "total": 6 * GB, "done": 0,
                       "current": b["path"].rsplit("/", 1)[1], "to": b.get("to", ""), "path": b["path"], "code": "", "error": "", "paths": []}
                return self.send(200, {"ok": True})
            if u.path == "/api/fs/archive/list":
                return self.send(200, {"entries": [{"name": "game/setup.pkg", "dir": False, "size": 4 * GB},
                                                    {"name": "game/readme.txt", "dir": False, "size": 1024}], "truncated": False})
            if u.path == "/api/pkg/scan":
                SCANNED = b.get("path") or True
                return self.send(200, {"ok": True})
            if u.path == "/api/pkg/check":
                known = next((f for f in FOUND if f["path"] == b["path"]), None)
                if not known:
                    return self.send(409, {"ok": False, "error": "this file is not a package the PS5 can install"})
                return self.send(200, dict(known, free=PKG_FREE, margin=512 * 1024 ** 2))
            if u.path == "/api/pkg/install":
                known = next((f for f in FOUND if f["path"] == b["path"]), None)
                if not known:
                    return self.send(409, {"ok": False, "error": "this file is not a package the PS5 can install"})
                if known["size"] + 512 * 1024 ** 2 > PKG_FREE:
                    return self.send(409, {"ok": False, "error": "not enough space on the PS5: needs %.2f GB, %.2f GB free" % (known["size"] / GB, PKG_FREE / GB)})
                INSTALLS.insert(0, dict(known, id=max([i["id"] for i in INSTALLS] or [0]) + 1, state="waiting", time=int(time.time()), got=0,
                                        total=0, code=0, error="", delete_after=bool(b.get("delete"))))
                return self.send(200, {"ok": True})
            if u.path == "/api/catch":
                CATCH = {"state": "opening", "download": b["download"], "left": 0, "tried": 0, "error": "", "host": "example.org", "files": []}
                return self.send(200, {"ok": True})
            if u.path == "/api/catch/cancel":
                CATCH = None
                return self.send(200, {"ok": True})
            if u.path == "/api/catch/pick":
                CATCH.update(state="added", files=[])
                return self.send(200, {"ok": True})
            if u.path == "/api/torbox/key":
                key = b.get("key", "")
                if key and len(key) < 8:
                    return self.send(400, {"ok": False, "error": "TorBox did not accept this key"})
                SETTINGS["torbox"] = bool(key)
                return self.send(200, {"ok": True})
            if u.path == "/api/torbox":
                if not SETTINGS["torbox"]:
                    return self.send(400, {"ok": False, "error": "a magnet link needs a TorBox key: save yours in the TorBox box"})
                link = b.get("link") or b.get("magnet", "")
                name = parse_qs(urlparse(link).query).get("dn", [""])[0] or link.rsplit("/", 1)[-1]
                TORBOX.append({"id": NEXT_ID, "name": name, "state": "adding", "progress": 0, "size": 0, "speed": 0, "error": "", "files": []})
                NEXT_ID += 1
                return self.send(200, {"ok": True})
            if u.path == "/api/torbox/pick":
                j = next((x for x in TORBOX if x["id"] == b.get("id")), None)
                for f in (j["files"] if j else []):
                    if f["id"] in b.get("files", []):
                        DOWNLOADS.append({"id": NEXT_ID, "name": f["name"], "host": "api.torbox.app", "dir": b.get("dir", "/data"),
                                          "state": "queued", "size": f["size"], "done": 0, "speed": 0, "avg": 0, "eta": -1, "conns": 4,
                                          "active": 0, "accepted": 0, "refused": 0, "ranges": True, "insecure": True, "cert_error": False, "error": ""})
                        NEXT_ID += 1
                TORBOX[:] = [x for x in TORBOX if x is not j]
                return self.send(200, {"ok": True})
            if u.path == "/api/smb":
                url = str(b.get("url", "")).rstrip("/")
                if not url.startswith("smb://") or url.count("/") < 3:
                    return self.send(400, {"ok": False, "error": "invalid smb:// URL (use smb://host/share)"})
                SETTINGS["smb"].append({"id": SMB_NEXT, "url": url, "user": b.get("user", ""), "has_pass": bool(b.get("pass")), "label": ""})
                TREE.setdefault(url, {"dir": True})
                TREE.setdefault(url + "/PS5-Game.pkg", {"dir": False, "size": 4 * GB})
                SMB_NEXT += 1
                return self.send(200, {"ok": True, "id": SMB_NEXT - 1})
            if u.path == "/api/settings":
                if "limit" in b:
                    SETTINGS["limit"] = b["limit"]
                if "concurrent" in b:
                    SETTINGS["concurrent"] = max(1, min(3, int(b["concurrent"])))
                return self.send(200, {"ok": True})
            if u.path == "/api/favorites":
                SETTINGS["favorites"] = [f for f in SETTINGS["favorites"] if f != b["path"]] + ([b["path"]] if b.get("on") else [])
                return self.send(200, {"ok": True})
            if u.path == "/api/fs/job/cancel":
                if JOB:
                    JOB["state"] = "cancelled"
                return self.send(200, {"ok": True})
            if u.path == "/api/exit":
                return self.send(200, {"ok": True})
        self.send(404, "not found", "text/plain")


def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8130
    print(f"mock PS5 Download Manager on http://127.0.0.1:{port}/")
    ThreadingHTTPServer(("127.0.0.1", port), H).serve_forever()


if __name__ == "__main__":
    main()
