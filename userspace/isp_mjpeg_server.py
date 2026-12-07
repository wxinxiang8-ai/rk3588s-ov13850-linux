#!/usr/bin/env python3
"""Serve the ISP's NV12 output as a shared, continuous MJPEG preview.

V4L2 capture stays open across browser connections. FFmpeg only resizes and
JPEG-encodes; exposure, white balance and image processing stay with RKAIQ/ISP.
Requires Python's standard library, v4l2-ctl and FFmpeg.
"""

from __future__ import annotations

import argparse
import json
import signal
import subprocess
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlsplit


PAGE = """<!doctype html>
<html lang="zh-CN"><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>OV13850 实时预览</title>
<style>
body{margin:0;background:#14171b;color:#ecf0f4;font-family:system-ui,sans-serif}
main{max-width:1080px;margin:auto;padding:20px}
header{display:flex;align-items:center;justify-content:space-between;gap:12px}
h1{font-size:21px;font-weight:600}#status{color:#9ed8ae;font-size:14px}
img{display:block;width:100%;height:auto;background:#000;border-radius:8px}
a{color:#b8d7ff;display:inline-block;margin-top:16px;font-size:14px}
</style><main><header><h1>OV13850 实时预览</h1><span id="status">正在连接…</span>
</header><img src="/stream.mjpg" alt="摄像头实时画面">
<a href="/snapshot.jpg" target="_blank" rel="noopener">打开当前快照</a></main>
<script>
async function update(){try{const r=await fetch('/status.json',{cache:'no-store'});
const s=await r.json();document.getElementById('status').textContent=
s.live?'实时画面':'等待画面…';}catch(e){document.getElementById('status').textContent='连接中断';}}
update();setInterval(update,2000);
</script></html>""".encode("utf-8")


class Frames:
    def __init__(self) -> None:
        self.condition = threading.Condition()
        self.jpeg = b""
        self.sequence = 0
        self.updated = 0.0
        self.error = ""
        self.stopped = False

    def publish(self, jpeg: bytes) -> None:
        with self.condition:
            self.jpeg = jpeg
            self.sequence += 1
            self.updated = time.monotonic()
            self.condition.notify_all()

    def next(self, previous: int) -> tuple[int, bytes]:
        with self.condition:
            self.condition.wait_for(
                lambda: self.sequence > previous or self.stopped, timeout=5
            )
            if self.sequence <= previous or self.stopped:
                raise TimeoutError("No new camera frame")
            return self.sequence, self.jpeg


class PreviewServer(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, address: tuple[str, int], frames: Frames) -> None:
        self.frames = frames
        super().__init__(address, Handler)


class Handler(BaseHTTPRequestHandler):
    server: PreviewServer

    def reply(self, body: bytes, content_type: str, status: int = 200) -> None:
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self) -> None:
        path = urlsplit(self.path).path
        try:
            if path in ("/", "/index.html"):
                self.reply(PAGE, "text/html; charset=utf-8")
            elif path == "/status.json":
                frames = self.server.frames
                with frames.condition:
                    age = time.monotonic() - frames.updated if frames.updated else None
                    status = {
                        "live": age is not None and age < 3 and not frames.stopped,
                        "frames": frames.sequence,
                        "frame_age_seconds": age,
                        "error": frames.error,
                    }
                self.reply(json.dumps(status).encode(), "application/json")
            elif path in ("/snapshot.jpg", "/stream.mjpg"):
                try:
                    sequence, jpeg = self.server.frames.next(0)
                except TimeoutError:
                    self.reply(b"Camera is not ready\n", "text/plain", 503)
                    return
                if path == "/snapshot.jpg":
                    self.reply(jpeg, "image/jpeg")
                    return
                self.send_response(200)
                self.send_header("Cache-Control", "no-store")
                self.send_header("Content-Type", "multipart/x-mixed-replace; boundary=frame")
                self.end_headers()
                while True:
                    header = f"--frame\r\nContent-Type: image/jpeg\r\nContent-Length: {len(jpeg)}\r\n\r\n"
                    self.wfile.write(header.encode("ascii") + jpeg + b"\r\n")
                    self.wfile.flush()
                    sequence, jpeg = self.server.frames.next(sequence)
            else:
                self.send_error(404)
        except (BrokenPipeError, ConnectionResetError, TimeoutError):
            pass


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--device", required=True)
    parser.add_argument("--bind", default="0.0.0.0")
    parser.add_argument("--port", type=int, default=8080)
    args = parser.parse_args()
    frames = Frames()
    server = PreviewServer((args.bind, args.port), frames)
    capture = None
    encoder = None

    def shutdown(*_: object) -> None:
        with frames.condition:
            frames.stopped = True
            frames.condition.notify_all()
        threading.Thread(target=server.shutdown, daemon=True).start()

    signal.signal(signal.SIGTERM, shutdown)
    signal.signal(signal.SIGINT, shutdown)
    try:
        subprocess.run(
            ["v4l2-ctl", "-d", args.device,
             "--set-fmt-video=width=2112,height=1568,pixelformat=NV12"],
            check=True,
        )
        capture = subprocess.Popen(
            ["v4l2-ctl", "-d", args.device, "--stream-mmap=4", "--stream-poll",
             "--stream-count=0", "--stream-to=-"], stdout=subprocess.PIPE,
            stdin=subprocess.DEVNULL,
        )
        assert capture.stdout is not None
        encoder = subprocess.Popen(
            ["ffmpeg", "-nostdin", "-hide_banner", "-loglevel", "warning",
             "-f", "rawvideo", "-pixel_format", "nv12", "-video_size", "2112x1568",
             "-framerate", "15", "-color_range", "pc", "-colorspace", "smpte170m",
             "-i", "pipe:0", "-an", "-vf", "scale=1056:784:flags=fast_bilinear",
             "-c:v", "mjpeg", "-q:v", "5", "-threads", "2",
             "-f", "image2pipe", "pipe:1"],
            stdin=capture.stdout, stdout=subprocess.PIPE,
        )
        capture.stdout.close()
        assert encoder.stdout is not None

        def read_jpegs() -> None:
            buffer = bytearray()
            warmup = 15
            try:
                while not frames.stopped:
                    chunk = encoder.stdout.read1(65536)
                    if not chunk:
                        raise RuntimeError("Camera capture or JPEG encoder ended")
                    buffer.extend(chunk)
                    while True:
                        start = buffer.find(b"\xff\xd8")
                        end = buffer.find(b"\xff\xd9", start + 2) if start >= 0 else -1
                        if end < 0:
                            break
                        jpeg = bytes(buffer[start:end + 2])
                        del buffer[:end + 2]
                        if warmup:
                            warmup -= 1
                        else:
                            frames.publish(jpeg)
                    if len(buffer) > 8 * 1024 * 1024:
                        raise RuntimeError("Invalid JPEG encoder output")
            except Exception as exc:
                if not frames.stopped:
                    frames.error = str(exc)
                    print(frames.error, flush=True)
                    shutdown()

        threading.Thread(target=read_jpegs, daemon=True).start()
        print(f"ISP preview on {args.bind}:{args.port}; capture={args.device}", flush=True)
        server.serve_forever(poll_interval=0.25)
    finally:
        with frames.condition:
            frames.stopped = True
            frames.condition.notify_all()
        server.server_close()
        for process in (encoder, capture):
            if process is not None:
                if process.poll() is None:
                    process.terminate()
                try:
                    process.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
    return 1 if frames.error else 0


if __name__ == "__main__":
    raise SystemExit(main())
