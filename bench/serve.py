#!/usr/bin/env python3
"""支持 keep-alive 的静态文件服务器，用于下载压测（python -m http.server 是 HTTP/1.0，会关连接）。"""
import http.server, socketserver, sys, threading

ROOT = sys.argv[1]
PORT = int(sys.argv[2])
COUNT = {"accepts": 0, "requests": 0}
LOCK = threading.Lock()

class Handler(http.server.SimpleHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    def __init__(self, *a, **kw):
        super().__init__(*a, directory=ROOT, **kw)
    def log_message(self, *a):
        pass
    def do_GET(self):
        with LOCK:
            COUNT["requests"] += 1
        super().do_GET()

class Server(socketserver.ThreadingTCPServer):
    daemon_threads = True
    allow_reuse_address = True
    def get_request(self):
        conn, addr = super().get_request()
        with LOCK:
            COUNT["accepts"] += 1
            open("/tmp/accepts.txt", "w").write(str(COUNT["accepts"]))
        return conn, addr

with Server(("127.0.0.1", PORT), Handler) as httpd:
    print("ready", flush=True)
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        print(f"accepts={COUNT['accepts']} requests={COUNT['requests']}", flush=True)
