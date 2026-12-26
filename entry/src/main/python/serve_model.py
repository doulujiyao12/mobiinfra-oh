#!/usr/bin/env python3
"""Simple HTTP server for model files with a recursive /api/files JSON endpoint.
Supports nested directories (e.g. CANN .omc multi-gear bundles like
gear_1/.../SubGraph_0.weight and gear_64/.../SubGraph_0.weight).
"""
import os
import json
from http.server import HTTPServer, SimpleHTTPRequestHandler

SKIP_FILES = {'serve_model.py'}
SKIP_DIRS = {'__pycache__', 'atc_cache', 'logs', '.git'}


def collect_files(root='.'):
    files = []
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = sorted(
            d for d in dirnames
            if d not in SKIP_DIRS and not d.startswith('.') and not d.startswith('kernel_meta_temp')
        )
        for fname in sorted(filenames):
            if fname.startswith('.') or fname in SKIP_FILES:
                continue
            full = os.path.join(dirpath, fname)
            if not os.path.isfile(full):
                continue
            rel = os.path.relpath(full, root).replace(os.sep, '/')
            files.append({'name': rel, 'size': os.path.getsize(full)})
    return files


class ModelHandler(SimpleHTTPRequestHandler):
    def do_GET(self):
        if self.path == '/api/files':
            files = collect_files('.')
            data = json.dumps(files).encode('utf-8')
            self.send_response(200)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(data)))
            self.send_header('Access-Control-Allow-Origin', '*')
            self.end_headers()
            self.wfile.write(data)
        else:
            super().do_GET()

    def end_headers(self):
        self.send_header('Access-Control-Allow-Origin', '*')
        super().end_headers()


if __name__ == '__main__':
    port = 9123
    print(f'Serving model files on 0.0.0.0:{port}')
    print(f'File list API: http://0.0.0.0:{port}/api/files')
    print('Files:')
    files = collect_files('.')
    total = 0
    for item in files:
        s = item['size']
        total += s
        if s >= 1073741824:
            print(f"  {item['name']}: {s/1073741824:.2f} GB")
        else:
            print(f"  {item['name']}: {s/1048576:.1f} MB")
    print(f'Total: {total/1073741824:.2f} GB ({len(files)} files)')
    HTTPServer(('0.0.0.0', port), ModelHandler).serve_forever()
