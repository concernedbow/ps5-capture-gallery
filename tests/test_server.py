#!/usr/bin/env python3
"""Runs the PC build against generated captures. Needs ffmpeg, ffprobe and openssl."""
import http.client
import json
import os
import pathlib
import shutil
import socket
import ssl
import subprocess
import tempfile
import threading
import time
import unittest

ROOT = pathlib.Path(__file__).resolve().parent.parent
MEDIA = ROOT / "test-media"
PORT = 18690


def request(path, method="GET", headers=None, port=PORT, context=None):
    c = (http.client.HTTPSConnection("127.0.0.1", port, timeout=60, context=context) if context
         else http.client.HTTPConnection("127.0.0.1", port, timeout=60))
    c.request(method, path, headers=headers or {})
    r = c.getresponse()
    body = r.read()
    c.close()
    return r.status, r.headers, body


def raw(data):
    s = socket.create_connection(("127.0.0.1", PORT), timeout=10)
    s.sendall(data)
    out = b""
    try:
        while chunk := s.recv(65536):
            out += chunk
    except OSError:
        pass
    s.close()
    return out


def probe(data):
    with tempfile.NamedTemporaryFile(suffix=".mp4") as f:
        f.write(data)
        f.flush()
        out = json.loads(subprocess.check_output(
            ["ffprobe", "-v", "error", "-show_streams", "-show_format", "-count_frames", "-of", "json", f.name]))
        errors = subprocess.run(["ffmpeg", "-v", "error", "-i", f.name, "-f", "null", "-"],
                                capture_output=True, text=True).stderr
    return {s["codec_type"]: s for s in out["streams"]}, float(out["format"]["duration"]), errors


def pixels(data, w, h):
    return subprocess.run(["ffmpeg", "-v", "error", "-i", "pipe:", "-frames:v", "1", "-vf", f"scale={w}:{h}:flags=area",
                           "-f", "rawvideo", "-pix_fmt", "rgb24", "pipe:"], input=data, capture_output=True).stdout


class Server(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not MEDIA.exists():
            subprocess.check_call([ROOT / "tests/make_fixtures.sh"])
        cls.data = tempfile.mkdtemp()
        cls.start()
        cls.items = cls.library()

    @classmethod
    def start(cls):
        cls.proc = subprocess.Popen([ROOT / "build/capture-gallery", MEDIA, cls.data, str(PORT)],
                                    env={**os.environ, "GALLERY_IP": "192.168.1.50"}, stdout=subprocess.DEVNULL)
        for _ in range(100):
            try:
                socket.create_connection(("127.0.0.1", PORT + 1), 1).close()
                return
            except OSError:
                time.sleep(0.05)
        raise RuntimeError("server didn't start")

    @classmethod
    def tearDownClass(cls):
        alive = cls.proc.poll() is None
        cls.proc.terminate()
        cls.proc.wait()
        shutil.rmtree(cls.data)
        assert alive, "the server crashed"

    @staticmethod
    def library():
        return {pathlib.PurePath(f"{i['titleId']}.{i['ext']}.{i['size']}").name: i
                for i in json.loads(request("/api/library?refresh=1")[2])["items"]}

    def find(self, ext, title=None, min_size=0):
        return next(i for i in self.items.values()
                    if i["ext"] == ext and i["size"] > min_size and (not title or i["title"] == title))

    def clip(self):
        return max((i for i in self.items.values() if i["ext"] == "webm"), key=lambda i: i["size"])

    def hdr_clip(self):
        return sorted((i for i in self.items.values() if i["ext"] == "webm"), key=lambda i: i["size"])[1]

    def convert(self, item, query, timeout=120):
        url = f"/api/convert/{item['id']}?{query}"
        status, _, body = request(url, "POST", {"X-Gallery": "1"})
        self.assertEqual(status, 200, body)
        seen = []
        for _ in range(timeout * 10):
            job = json.loads(request(url)[2])
            if job["state"] not in ("queued", "running"):
                return job, seen
            seen.append(job.get("progress", 0))
            time.sleep(0.1)
        self.fail("conversion never finished")

    def test_library(self):
        self.assertEqual(len(self.items), 8)
        self.assertEqual(self.find("png")["title"], 'Quote "Test" \u2122')
        self.assertEqual(self.find("mp4")["title"], "Another_Game")
        self.assertEqual(self.find("jpg")["titleId"], "PPSA01325")

    def test_file_and_ranges(self):
        it = self.find("jpg")
        whole = next(MEDIA.rglob("shot1.jpg")).read_bytes()
        url = f"/api/file/{it['id']}"
        status, headers, body = request(url + "?dl=1")
        self.assertEqual((status, body), (200, whole))
        self.assertRegex(headers["Content-Disposition"], r'filename="ASTRO\'s PLAYROOM 2026-12-\d\d [\d.]+\.jpg"')
        n = len(whole)
        for given, want in [("bytes=0-1", whole[:2]), ("bytes=100-", whole[100:]), ("bytes=-5", whole[-5:]),
                            ("bytes=10-99999999", whole[10:]), (f"bytes={n-1}-{n-1}", whole[-1:])]:
            status, headers, body = request(url, headers={"Range": given})
            self.assertEqual((status, body), (206, want), given)
            self.assertTrue(headers["Content-Range"].endswith(f"/{n}"))
        self.assertEqual(request(url, headers={"Range": f"bytes={n}-"})[0], 416)
        self.assertEqual(request(url, headers={"Range": "bytes=5-2"})[0], 200)
        status, headers, body = request(url, "HEAD")
        self.assertEqual((status, int(headers["Content-Length"]), body), (200, n, b""))
        self.assertEqual(request(url, headers={"If-None-Match": headers["ETag"]})[0], 304)

    def test_images(self):
        for it in self.items.values():
            status, headers, body = request(f"/api/thumb/{it['id']}")
            if it["size"] <= 5000:
                self.assertEqual(status, 503)
                continue
            self.assertEqual((status, headers["Content-Type"]), (200, "image/jpeg"), it)
            info = json.loads(subprocess.run(["ffprobe", "-v", "error", "-show_streams", "-of", "json", "pipe:"],
                                             input=body, capture_output=True).stdout)["streams"][0]
            self.assertEqual((info["width"], info["height"]), (480, 270))

    def test_hdr_screenshots(self):
        for it in (i for i in self.items.values() if i["ext"] == "jxr"):
            status, _, body = request(f"/api/jpeg/{it['id']}")
            self.assertEqual(status, 200)
            row = pixels(body, 10, 4)
            grey = [row[x * 3 : x * 3 + 3] for x in range(10)]
            level = [p[1] for p in grey]
            self.assertEqual(level, sorted(level))
            self.assertGreater(level[-1], 245)  # near 1000 nits is near white
            self.assertTrue(165 < level[1] < 215, level)  # 150 nits stays a light mid tone
            self.assertTrue(all(max(p) - min(p) < 6 for p in grey), "grey picked up a tint")
            red = row[3 * (3 * 10 + 5) :][:3]
            self.assertTrue(red[0] > 200 and red[1] < 40 and red[2] < 40, list(red))

    def test_convert_h264(self):
        it = self.clip()
        job, seen = self.convert(it, "mode=h264&height=720")
        self.assertEqual(job["state"], "done")
        self.assertEqual(seen, sorted(seen))
        status, headers, body = request(f"/api/mp4/{it['id']}?mode=h264&height=720&dl=1")
        self.assertEqual(status, 200)
        self.assertIn('.mp4"', headers["Content-Disposition"])
        streams, duration, errors = probe(body)
        v, a = streams["video"], streams["audio"]
        self.assertEqual(errors, "")
        self.assertEqual((v["codec_name"], v["pix_fmt"], v["width"], v["height"]), ("h264", "yuv420p", 1280, 720))
        self.assertEqual(int(v["nb_read_frames"]), 240)
        self.assertEqual((a["codec_name"], a["sample_rate"]), ("aac", "48000"))
        self.assertAlmostEqual(duration, 4, delta=0.1)
        self.assertAlmostEqual(float(v.get("start_time", 0)), float(a.get("start_time", 0)), delta=0.05)
        self.assertLess(body.index(b"moov"), body.index(b"mdat"))  # plays before it has all arrived

    def test_convert_hdr(self):
        it = self.hdr_clip()
        self.assertEqual(self.convert(it, "mode=h264&height=0")[0]["state"], "done")
        body = request(f"/api/mp4/{it['id']}?mode=h264&height=0")[2]
        streams, _, errors = probe(body)
        v = streams["video"]
        self.assertEqual(errors, "")
        self.assertEqual((v["pix_fmt"], v["color_transfer"], v["color_space"]), ("yuv420p", "bt709", "bt709"))
        row = pixels(body, 4, 1)
        dim, bright = row[0:3], row[9:12]
        self.assertTrue(155 < dim[1] < 200, list(row))  # 100 nits
        self.assertGreater(bright[1], 240)  # 1000 nits
        self.assertTrue(all(max(p) - min(p) < 6 for p in (dim, bright)), list(row))

    def test_convert_copy(self):
        it = self.clip()
        self.assertEqual(self.convert(it, "mode=copy")[0]["state"], "done")
        streams, duration, errors = probe(request(f"/api/mp4/{it['id']}?mode=copy")[2])
        self.assertEqual(errors, "")
        self.assertEqual((streams["video"]["codec_name"], streams["audio"]["codec_name"]), ("vp9", "opus"))
        self.assertEqual(int(streams["video"]["nb_read_frames"]), 240)
        self.assertAlmostEqual(duration, 4, delta=0.1)

    def test_convert_errors(self):
        broken = min((i for i in self.items.values() if i["ext"] == "webm"), key=lambda i: i["size"])
        job, _ = self.convert(broken, "mode=h264&height=0")
        self.assertEqual(job["state"], "failed")
        self.assertTrue(job["error"])
        clip = self.clip()["id"]
        self.assertEqual(request(f"/api/convert/{clip}?mode=h264&height=0", "POST")[0], 403)
        self.assertEqual(request(f"/api/convert/{clip}?mode=h264&height=5", "POST", {"X-Gallery": "1"})[0], 400)
        self.assertEqual(request(f"/api/convert/{self.find('mp4')['id']}", "POST", {"X-Gallery": "1"})[0], 400)
        self.assertEqual(request(f"/api/mp4/{clip}?mode=h264&height=1080")[0], 404)

    def test_cancel(self):
        url = f"/api/convert/{self.clip()['id']}?mode=h264&height=0"
        request(url, "POST", {"X-Gallery": "1"})
        request(url, "DELETE", {"X-Gallery": "1"})
        for _ in range(100):
            state = json.loads(request(url)[2])["state"]
            if state == "none":
                break
            time.sleep(0.1)
        self.assertEqual(state, "none")
        self.assertFalse(list(pathlib.Path(self.data, "mp4").glob("*.part")))

    def test_rejects(self):
        self.assertEqual(request("/api/library", headers={"Host": "evil.example.com"})[0], 403)
        self.assertEqual(request("/api/library", "DELETE", {"X-Gallery": "1"})[0], 405)
        for path in ("/../../etc/passwd", "/%2e%2e/%2e%2e/etc/passwd", "/api/file/..%2f..%2fetc", "/api/file/0123"):
            self.assertEqual(request(path)[0], 404, path)
        self.assertIn(b" 400 ", raw(b"GET /%zz HTTP/1.1\r\nHost: ps5\r\n\r\n"))
        self.assertIn(b" 400 ", raw(b"GET /%0 HTTP/1.1\r\nHost: ps5\r\n\r\n"))
        self.assertIn(b" 400 ", raw(b"POST / HTTP/1.1\r\nHost: ps5\r\nContent-Length: 4\r\n\r\nabcd"))
        self.assertEqual(raw(b"GET / HTTP/1.1\r\nX: " + b"a" * 20000 + b"\r\n\r\n"), b"")
        pipelined = raw(b"GET /api/ping HTTP/1.1\r\nHost: ps5\r\n\r\nGET /api/ping HTTP/1.0\r\nHost: ps5\r\n\r\n")
        self.assertEqual(pipelined.count(b"200 OK"), 2)

    def test_https(self):
        status, headers, der = request("/capture-gallery.crt")
        self.assertEqual((status, headers["Content-Type"]), (200, "application/x-x509-ca-cert"))
        pem = ssl.DER_cert_to_PEM_cert(der)
        text = subprocess.run(["openssl", "x509", "-noout", "-text"], input=pem, capture_output=True, text=True).stdout
        self.assertIn("X509v3 Name Constraints: critical", text)
        self.assertIn("IP:192.168.0.0/255.255.0.0", text)
        context = ssl.create_default_context(cadata=pem)
        self.assertEqual(request("/api/ping", port=PORT + 1, context=context)[2], b"ok")
        it = self.clip()
        body = request(f"/api/file/{it['id']}", port=PORT + 1, context=context)[2]
        self.assertEqual(body, max(MEDIA.rglob("clip.webm")).read_bytes())
        with self.assertRaises(ssl.SSLCertVerificationError):
            request("/api/ping", port=PORT + 1, context=ssl.create_default_context())
        self.assertEqual(pathlib.Path(self.data, "ca.key").stat().st_mode & 0o777, 0o600)

    def test_parallel_and_aborted(self):
        it = self.clip()
        want = max(MEDIA.rglob("clip.webm")).read_bytes()
        bad = []

        def get():
            if request(f"/api/file/{it['id']}")[2] != want:
                bad.append(1)

        def abort():
            s = socket.create_connection(("127.0.0.1", PORT))
            s.sendall(f"GET /api/file/{it['id']} HTTP/1.1\r\nHost: ps5\r\n\r\n".encode())
            s.recv(1000)
            s.close()

        threads = [threading.Thread(target=f) for f in [get, abort] * 12]
        [t.start() for t in threads]
        [t.join() for t in threads]
        self.assertFalse(bad)


class Cleanup(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        Server.data = self.dir.name
        self.mp4 = pathlib.Path(self.dir.name, "mp4")
        self.mp4.mkdir()

    def tearDown(self):
        Server.proc.terminate()
        Server.proc.wait()
        self.dir.cleanup()

    def add(self, name, hours_old, gb=0):
        path = self.mp4 / name
        with path.open("wb") as f:
            f.truncate(int(gb * 1e9) or 10)  # sparse, so it takes no real space
        t = time.time() - hours_old * 3600
        os.utime(path, (t, t))

    def names(self):
        return sorted(p.name for p in self.mp4.iterdir())

    def settings(self, query=None, headers={"X-Gallery": "1"}):
        status, _, body = request("/api/settings" + (f"?{query}" if query else ""), "POST" if query else "GET", headers)
        return status, json.loads(body)

    def test_expiry(self):
        captures = sorted((p, p.stat().st_mtime) for p in MEDIA.rglob("*"))
        for name, age in [("old.mp4", 25), ("recent.mp4", 23), ("future.mp4", -50)]:
            self.add(name, age)
        Server.start()  # cleans up on its own
        time.sleep(0.5)
        self.assertEqual(self.names(), ["future.mp4", "recent.mp4"])
        self.assertLess((self.mp4 / "future.mp4").stat().st_mtime, time.time() + 5)
        self.assertEqual(self.settings()[1], {"keepHours": 24, "maxGb": 5, "used": 20})
        self.add("busy.mp4.part", 100)
        self.assertEqual(self.settings("keepHours=6&maxGb=5")[0], 200)
        self.assertEqual(self.names(), ["busy.mp4.part", "future.mp4"])
        self.add("old.mp4", 1000)
        self.settings("keepHours=0&maxGb=5")  # no time limit
        self.assertIn("old.mp4", self.names())
        self.assertEqual(captures, sorted((p, p.stat().st_mtime) for p in MEDIA.rglob("*")))

    def test_size_limit(self):
        for name, age, gb in [("a.mp4", 3, 2), ("b.mp4", 2, 2), ("c.mp4", 1, 2)]:
            self.add(name, age, gb)
        Server.start()
        time.sleep(0.5)
        self.assertEqual(self.names(), ["b.mp4", "c.mp4"])
        self.settings("keepHours=24&maxGb=1")
        self.assertEqual(self.names(), ["c.mp4"])  # the newest stays though it's too big

    def test_settings_are_kept_and_checked(self):
        Server.start()
        self.assertEqual(self.settings("keepHours=72&maxGb=10")[0], 200)
        for bad in ("keepHours=-1&maxGb=5", "keepHours=x&maxGb=5", "keepHours=24&maxGb=0", "keepHours=24", "maxGb=5"):
            self.assertEqual(self.settings(bad)[0], 400, bad)
        self.assertEqual(self.settings("keepHours=1&maxGb=1", {})[0], 403)
        Server.proc.terminate()
        Server.proc.wait()
        Server.start()
        self.assertEqual(self.settings()[1], {"keepHours": 72, "maxGb": 10, "used": 0})

    def test_use_extends_life(self):
        Server.start()
        it = next(i for i in Server.library().values() if i["ext"] == "webm" and i["size"] > 1e6)
        url = f"/api/convert/{it['id']}?mode=copy"
        request(url, "POST", {"X-Gallery": "1"})
        while json.loads(request(url)[2])["state"] != "done":
            time.sleep(0.05)
        path = next(self.mp4.glob("*.mp4"))
        tags = []
        for _ in range(2):
            t = time.time() - 20 * 3600
            os.utime(path, (t, t))
            tags.append(request(f"/api/mp4/{it['id']}?mode=copy", headers={"Range": "bytes=0-9"})[1]["ETag"])
            self.assertLess(time.time() - path.stat().st_mtime, 60)
        self.assertEqual(*tags)


class Restart(unittest.TestCase):
    def test_certificate_survives(self):
        with tempfile.TemporaryDirectory() as Server.data:
            certs = []
            for _ in range(2):
                Server.start()
                certs.append(request("/capture-gallery.crt")[2])
                Server.proc.terminate()
                Server.proc.wait()
            self.assertEqual(*certs)


if __name__ == "__main__":
    unittest.main(verbosity=2)
