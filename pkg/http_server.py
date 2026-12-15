#!/usr/bin/env python3
"""pkg/http_server.py — 软件源 HTTP 仓库测试服务器

供包管理器下载进程 (dl_main.c) 连接 10.0.2.2:80 获取软件包。
QEMU 用户网络中 10.0.2.2 = 宿主机。

用法: python3 pkg/http_server.py [port]
默认端口 80 (需 root)。
"""
import http.server
import socketserver
import sys
import os

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 80
ROOT = os.path.join(os.path.dirname(__file__), "repo")

class RepoHandler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        path = self.path.lstrip("/")
        filepath = os.path.join(ROOT, path)
        if not os.path.isfile(filepath):
            self.send_error(404, "Not Found")
            return
        with open(filepath, "rb") as f:
            data = f.read()
        self.send_response(200)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def log_message(self, fmt, *args):
        sys.stderr.write("[http_server] %s\n" % (fmt % args))

def main():
    os.makedirs(ROOT, exist_ok=True)
    # 创建一个测试包
    test_pkg = os.path.join(ROOT, "hello-2.12.tar.gz")
    if not os.path.exists(test_pkg):
        with open(test_pkg, "wb") as f:
            f.write(b"MIMICRY-TEST-PACKAGE-CONTENT")
    socketserver.TCPServer.allow_reuse_address = True
    with socketserver.TCPServer(("0.0.0.0", PORT), RepoHandler) as httpd:
        print(f"[http_server] serving on port {PORT}, root={ROOT}")
        httpd.serve_forever()

if __name__ == "__main__":
    main()
