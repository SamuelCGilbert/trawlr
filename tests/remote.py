#!/usr/bin/env python3
"""End-to-end test of [[remote]] (Nextcloud / WebDAV) indexing, incremental
oc:etag polling, saved index persistence, and streaming --fetch downloads
against a real trawlrd + trawlr CLI.

    python3 tests/remote.py
"""
import base64
import http.server
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse

HERE = os.path.dirname(os.path.abspath(__file__))
BIN = os.path.join(HERE, "..", "target", "release")
fails = 0


def ok(what):
    print(f"  ok   {what}")


def bad(what):
    global fails
    fails += 1
    print(f"  FAIL {what}")


def check(cond, what):
    if cond:
        ok(what)
    else:
        bad(what)


def call_sock(sock_path, req):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(15)
    s.connect(sock_path)
    s.sendall((json.dumps(req) + "\n").encode())
    f = s.makefile("rb")
    try:
        while True:
            line = f.readline()
            if not line:
                return None
            obj = json.loads(line)
            if "event" not in obj:
                return obj
    finally:
        s.close()


class MockNextcloud:
    def __init__(self):
        self.lock = threading.Lock()
        self.root_etag = "root-1"
        self.videos_etag = "vid-1"
        self.docs_etag = "doc-1"
        self.docs_extra = False
        self.propfind_paths = []
        self.deleted = []
        self.expected_auth = "Basic " + base64.b64encode(b"Alice Smith:app-pass-123").decode()

        outer = self

        class Handler(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, fmt, *args):
                pass

            def _check_auth(self):
                if self.headers.get("Authorization") != outer.expected_auth:
                    self.send_response(401)
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return False
                return True

            def do_PROPFIND(self):
                if not self._check_auth():
                    return
                cl = int(self.headers.get("Content-Length", "0"))
                if cl:
                    self.rfile.read(cl)
                depth = self.headers.get("Depth", "1")
                base = "/remote.php/dav/files/Alice%20Smith"
                with outer.lock:
                    outer.propfind_paths.append((self.path, depth))
                    re = outer.root_etag
                    ve = outer.videos_etag
                    de = outer.docs_etag
                    extra = outer.docs_extra

                if self.path == f"{base}/":
                    if depth == "0":
                        body = (
                            f'<?xml version="1.0"?><d:multistatus xmlns:d="DAV:">'
                            f'<d:response><d:href>{base}/</d:href><d:propstat><d:prop>'
                            f'<d:getetag>"{re}"</d:getetag></d:prop>'
                            f'<d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>'
                            f'</d:multistatus>'
                        )
                    else:
                        body = (
                            f'<?xml version="1.0"?><d:multistatus xmlns:d="DAV:">'
                            f'<d:response><d:href>{base}/</d:href><d:propstat><d:prop>'
                            f'<d:resourcetype><d:collection/></d:resourcetype><d:getetag>"{re}"</d:getetag></d:prop>'
                            f'<d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>'
                            f'<d:response><d:href>{base}/Videos/</d:href><d:propstat><d:prop>'
                            f'<d:resourcetype><d:collection/></d:resourcetype><d:getetag>"{ve}"</d:getetag></d:prop>'
                            f'<d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>'
                            f'<d:response><d:href>{base}/Docs/</d:href><d:propstat><d:prop>'
                            f'<d:resourcetype><d:collection/></d:resourcetype><d:getetag>"{de}"</d:getetag></d:prop>'
                            f'<d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>'
                            f'</d:multistatus>'
                        )
                elif self.path == f"{base}/Videos/":
                    body = (
                        f'<?xml version="1.0"?><d:multistatus xmlns:d="DAV:">'
                        f'<d:response><d:href>{base}/Videos/</d:href><d:propstat><d:prop>'
                        f'<d:resourcetype><d:collection/></d:resourcetype><d:getetag>"{ve}"</d:getetag></d:prop>'
                        f'<d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>'
                        f'<d:response><d:href>{base}/Videos/clip.mp4</d:href><d:propstat><d:prop>'
                        f'<d:getcontentlength>19</d:getcontentlength>'
                        f'<d:getlastmodified>Sat, 26 Dec 2026 17:27:00 GMT</d:getlastmodified>'
                        f'<d:getetag>"c1"</d:getetag></d:prop>'
                        f'<d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>'
                        f'</d:multistatus>'
                    )
                elif self.path == f"{base}/Docs/":
                    extra_xml = ""
                    if extra:
                        extra_xml = (
                            f'<d:response><d:href>{base}/Docs/budget.pdf</d:href><d:propstat><d:prop>'
                            f'<d:getcontentlength>1234</d:getcontentlength>'
                            f'<d:getlastmodified>Sat, 26 Dec 2026 17:27:00 GMT</d:getlastmodified>'
                            f'<d:getetag>"b1"</d:getetag></d:prop>'
                            f'<d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>'
                        )
                    body = (
                        f'<?xml version="1.0"?><d:multistatus xmlns:d="DAV:">'
                        f'<d:response><d:href>{base}/Docs/</d:href><d:propstat><d:prop>'
                        f'<d:resourcetype><d:collection/></d:resourcetype><d:getetag>"{de}"</d:getetag></d:prop>'
                        f'<d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>'
                        f'<d:response><d:href>{base}/Docs/readme.md</d:href><d:propstat><d:prop>'
                        f'<d:getcontentlength>5</d:getcontentlength>'
                        f'<d:getlastmodified>Sat, 26 Dec 2026 17:27:00 GMT</d:getlastmodified>'
                        f'<d:getetag>"r1"</d:getetag></d:prop>'
                        f'<d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>'
                        f'{extra_xml}</d:multistatus>'
                    )
                else:
                    self.send_response(404)
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return

                raw = body.encode()
                self.send_response(207)
                self.send_header("Content-Type", "application/xml; charset=utf-8")
                self.send_header("Content-Length", str(len(raw)))
                self.end_headers()
                self.wfile.write(raw)

            def do_DELETE(self):
                if not self._check_auth():
                    return
                base = "/remote.php/dav/files/Alice%20Smith"
                code = 404
                with outer.lock:
                    outer.deleted.append(self.path)
                    if self.path == f"{base}/Docs/budget.pdf" and outer.docs_extra:
                        outer.docs_extra = False
                        outer.root_etag += "-d"
                        outer.docs_etag += "-d"
                        code = 204
                    elif self.path == f"{base}/Docs/locked.txt":
                        code = 423
                self.send_response(code)
                self.send_header("Content-Length", "0")
                self.end_headers()

            def do_HEAD(self):
                if not self._check_auth():
                    return
                if self.path.endswith("/Videos/clip.mp4"):
                    raw = b"binary-video-stream"
                    self.send_response(200)
                    self.send_header("Content-Length", str(len(raw)))
                    self.send_header("Accept-Ranges", "bytes")
                    self.send_header("Last-Modified", "Sat, 26 Dec 2026 17:27:00 GMT")
                    self.end_headers()
                else:
                    self.send_response(404)
                    self.send_header("Content-Length", "0")
                    self.end_headers()

            def do_GET(self):
                if not self._check_auth():
                    return
                if self.path.endswith("/Videos/clip.mp4"):
                    raw = b"binary-video-stream"
                    rng = self.headers.get("Range")
                    if rng and rng.startswith("bytes="):
                        spec = rng[6:].split(",")[0].strip()
                        a, b = spec.split("-", 1)
                        start = int(a) if a else 0
                        end = int(b) if b else len(raw) - 1
                        end = min(end, len(raw) - 1)
                        part = raw[start : end + 1]
                        self.send_response(206)
                        self.send_header("Content-Length", str(len(part)))
                        self.send_header("Content-Range", f"bytes {start}-{end}/{len(raw)}")
                        self.send_header("Accept-Ranges", "bytes")
                        self.send_header("Last-Modified", "Sat, 26 Dec 2026 17:27:00 GMT")
                        self.end_headers()
                        self.wfile.write(part)
                    else:
                        self.send_response(200)
                        self.send_header("Content-Length", str(len(raw)))
                        self.send_header("Accept-Ranges", "bytes")
                        self.send_header("Last-Modified", "Sat, 26 Dec 2026 17:27:00 GMT")
                        self.end_headers()
                        self.wfile.write(raw)
                else:
                    self.send_response(404)
                    self.send_header("Content-Length", "0")
                    self.end_headers()

        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.port = self.server.server_address[1]
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()

    def close(self):
        self.server.shutdown()
        self.server.server_close()


def wait_remote_ready(sock, min_files=1):
    for _ in range(200):
        if os.path.exists(sock):
            try:
                st = call_sock(sock, {"op": "status"})
                rems = st.get("remotes", []) if st else []
                if st and st.get("state") == "ready" and rems and rems[0].get("state") == "ready" and rems[0].get("files", 0) >= min_files:
                    return st
            except OSError:
                pass
        time.sleep(0.05)
    return None


def main():
    srv = MockNextcloud()
    base = os.path.realpath(tempfile.mkdtemp(prefix="trawlr-remote-e2e-"))
    tree = os.path.join(base, "tree")
    local_nc = os.path.join(base, "local-nc")
    os.makedirs(tree)
    os.makedirs(os.path.join(local_nc, "Docs"))
    open(os.path.join(tree, "local_hello.txt"), "w").write("local")
    open(os.path.join(local_nc, "Docs", "readme.md"), "w").write("hello")

    pw_file = os.path.join(base, "nc.pass")
    open(pw_file, "w").write("app-pass-123\n")
    cfg = os.path.join(base, "config.toml")
    sock = os.path.join(base, "trawlrd.sock")
    db = os.path.join(base, "index.db")
    open(cfg, "w").write(
        f'roots = ["{tree}"]\n\n'
        f'[[remote]]\n'
        f'name = "Nextcloud"\n'
        f'kind = "nextcloud"\n'
        f'url = "http://127.0.0.1:{srv.port}"\n'
        f'username = "Alice Smith"\n'
        f'password_file = "{pw_file}"\n'
        f'local_path = "{local_nc}"\n'
        f'poll_interval_seconds = 0\n'
    )

    env = dict(os.environ, TRAWLRD_SOCKET=sock)
    log = open(os.path.join(base, "daemon.log"), "wb")
    d = subprocess.Popen(
        [os.path.join(BIN, "trawlrd"), "--user", "--config", cfg, "--socket", sock, "--db", db, "--no-watch"],
        stdout=log,
        stderr=log,
    )
    try:
        st = wait_remote_ready(sock, min_files=2)
        check(st is not None, "daemon started and synced remote Nextcloud")

        # Query remote file via protocol JSON and verify metadata fields.
        q = call_sock(sock, {"op": "query", "qid": 1, "q": "clip.mp4", "limit": 10})
        rows = q.get("rows", []) if q else []
        check(len(rows) == 1, f"found remote clip.mp4 ({len(rows)} rows)")
        if rows:
            r = rows[0]
            check(r.get("p") == "Nextcloud:/Videos", f"remote dir path = {r.get('p')!r}")
            check(r.get("remote") == "Nextcloud", f"row.remote = {r.get('remote')!r}")
            check(r.get("rpath") == "Videos/clip.mp4", f"row.rpath = {r.get('rpath')!r}")
            check(r.get("local") == os.path.join(local_nc, "Videos", "clip.mp4"), f"row.local = {r.get('local')!r}")
            check("/apps/files/files?dir=/Videos&scrollto=clip.mp4" in r.get("web", ""), f"row.web = {r.get('web')!r}")

        # CLI --status shows remote line.
        out = subprocess.check_output([os.path.join(BIN, "trawlr"), "--status"], env=env, text=True)
        check("Nextcloud:" in out and "2 files, 2 folders" in out, "trawlr --status prints remote summary")

        # CLI --fetch downloads exact bytes.
        fetched = os.path.join(base, "fetched.mp4")
        subprocess.check_call([os.path.join(BIN, "trawlr"), "--fetch", "Nextcloud:/Videos/clip.mp4", "-o", fetched], env=env)
        check(open(fetched, "rb").read() == b"binary-video-stream", "trawlr --fetch streamed exact file bytes")

        # CLI --stream mints a local HTTP Range streaming URL and serves 206 byte ranges.
        import urllib.request
        stream_url = subprocess.check_output([os.path.join(BIN, "trawlr"), "--stream", "Nextcloud:/Videos/clip.mp4"], env=env, text=True).strip()
        check(stream_url.startswith("http://127.0.0.1:") and stream_url.endswith("/clip.mp4"), f"trawlr --stream returned local URL ({stream_url})")
        req = urllib.request.Request(stream_url, headers={"Range": "bytes=7-11"})
        with urllib.request.urlopen(req, timeout=10) as resp:
            check(resp.status == 206 and resp.read() == b"video", "local stream proxy served exact HTTP 206 range")
        # Path traversal stream is rejected cleanly.
        bad_st = call_sock(sock, {"op": "stream", "remote": "Nextcloud", "path": "../etc/passwd"})
        check(bad_st is not None and bad_st.get("ok") is False, "path traversal stream rejected")

        # Traversal download is rejected cleanly.
        bad_dl = call_sock(sock, {"op": "download", "remote": "Nextcloud", "path": "../etc/passwd"})
        check(bad_dl is not None and bad_dl.get("ok") is False, "path traversal download rejected")

        # Restart daemon cleanly and verify saved etags skip full walk (Depth: 0 only!).
        d.terminate()
        d.wait(timeout=15)
        with srv.lock:
            srv.propfind_paths.clear()

        d = subprocess.Popen(
            [os.path.join(BIN, "trawlrd"), "--user", "--config", cfg, "--socket", sock, "--db", db, "--no-watch"],
            stdout=log,
            stderr=log,
        )
        st2 = wait_remote_ready(sock, min_files=2)
        check(st2 is not None, "restarted daemon loaded saved index + remote")
        time.sleep(0.2)
        with srv.lock:
            calls = list(srv.propfind_paths)
        check(len(calls) == 1 and calls[0][1] == "0", f"unchanged restart sent only 1 Depth:0 etag check ({calls})")

        # Mutate Docs only, trigger rescan, verify Videos was NOT walked and budget.pdf appeared!
        with srv.lock:
            srv.propfind_paths.clear()
            srv.root_etag = "root-2"
            srv.docs_etag = "doc-2"
            srv.docs_extra = True
        call_sock(sock, {"op": "rescan", "deep": False, "rebuild": False})
        st3 = wait_remote_ready(sock, min_files=3)
        check(st3 is not None, "rescan picked up newly added remote file")
        with srv.lock:
            walked = [p for p, dep in srv.propfind_paths if dep == "1"]
        check(any(p.endswith("/Docs/") for p in walked) and not any(p.endswith("/Videos/") for p in walked), f"incremental rescan skipped unchanged Videos/ ({walked})")
        q2 = call_sock(sock, {"op": "query", "qid": 2, "q": "budget.pdf", "limit": 5})
        check(q2 and q2.get("total") == 1, "new remote file budget.pdf searchable")

        # Deleting on the server: DELETE goes to the right URL, the daemon
        # re-checks the remote at once, and the file leaves the index.
        dl = call_sock(sock, {"op": "delete", "qid": 7, "remote": "Nextcloud", "path": "Docs/budget.pdf"})
        check(dl == {"ok": True, "qid": 7}, f"delete budget.pdf on the server ({dl})")
        with srv.lock:
            check(srv.deleted[-1:] == ["/remote.php/dav/files/Alice%20Smith/Docs/budget.pdf"], f"DELETE sent to the file's URL ({srv.deleted})")
        gone = False
        for _ in range(50):
            q3 = call_sock(sock, {"op": "query", "qid": 3, "q": "budget.pdf", "limit": 5})
            if q3 and q3.get("total") == 0:
                gone = True
                break
            time.sleep(0.1)
        check(gone, "deleted remote file left the index without waiting for a poll")
        again = call_sock(sock, {"op": "delete", "qid": 8, "remote": "Nextcloud", "path": "Docs/budget.pdf"})
        check(again and again.get("ok") is True, "deleting something already gone counts as done")
        locked = call_sock(sock, {"op": "delete", "qid": 9, "remote": "Nextcloud", "path": "Docs/locked.txt"})
        check(locked and locked.get("ok") is False and "locked" in locked.get("error", ""), f"a locked file reports why ({locked})")
        for bad_path in ["", "../etc/passwd", "/Docs"]:
            r = call_sock(sock, {"op": "delete", "remote": "Nextcloud", "path": bad_path})
            check(r and r.get("ok") is False, f"delete refuses path {bad_path!r}")
        with srv.lock:
            n = len(srv.deleted)
        check(n == 3, f"refused paths never reached the server ({n} DELETEs)")
    finally:
        d.terminate()
        try:
            d.wait(timeout=10)
        except Exception:
            d.kill()
        log.close()
        srv.close()
        shutil.rmtree(base, ignore_errors=True)

    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
