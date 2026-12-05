#!/usr/bin/env python3
"""
测试 HTTP Server - 用于接收设备上报的 in/out POST 请求
启动: python3 test_http_server.py [端口号, 默认8080]
"""

import os
import sys
import json
import tempfile
from http.server import HTTPServer, BaseHTTPRequestHandler
from urllib.parse import urlparse, parse_qs
import cgi
import io

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8080


class RequestHandler(BaseHTTPRequestHandler):
    def do_POST(self):
        print(f"\n{'='*60}")
        print(f"[{self.log_date_time_string()}] POST {self.path}")
        print(f"{'='*60}")

        # 解析 URL 中的 query 参数
        parsed = urlparse(self.path)
        path = parsed.path
        params = parse_qs(parsed.query)
        if params:
            print("\n[Query Parameters]:")
            for k, v in params.items():
                val = v[0]
                if len(val) > 500:
                    val = val[:500] + "...(truncated)"
                print(f"  {k} = {val}")

        # 解析 Content-Type
        content_type = self.headers.get('Content-Type', '')
        content_length = int(self.headers.get('Content-Length', 0))
        print(f"\n[Headers]:")
        print(f"  Content-Type: {content_type}")
        print(f"  Content-Length: {content_length}")
        for k, v in self.headers.items():
            if k.lower() not in ('content-type', 'content-length'):
                print(f"  {k}: {v}")

        if 'multipart/form-data' in content_type:
            # 解析 multipart form-data
            body = self.rfile.read(content_length)
            environ = {
                'REQUEST_METHOD': 'POST',
                'CONTENT_TYPE': content_type,
                'CONTENT_LENGTH': str(content_length),
            }
            fp = io.BytesIO(body)
            headers = {}
            for k, v in self.headers.items():
                headers[k] = v

            form = cgi.FieldStorage(fp=fp, environ=environ, keep_blank_values=True)
            print(f"\n[Form Fields]:")
            for field in form.keys():
                item = form[field]
                if item.filename:
                    # 这是一个文件上传字段
                    file_data = item.file.read()
                    size = len(file_data)
                    print(f"  {field}: filename='{item.filename}', size={size} bytes")
                    # 保存文件到临时目录
                    save_dir = "/tmp/test_uploads"
                    os.makedirs(save_dir, exist_ok=True)
                    save_path = os.path.join(save_dir, item.filename)
                    with open(save_path, 'wb') as f:
                        f.write(file_data)
                    print(f"    -> saved to {save_path}")
                else:
                    val = item.value
                    if len(val) > 500:
                        val = val[:500] + "...(truncated)"
                    print(f"  {field} = {val}")
        elif 'application/json' in content_type:
            body = self.rfile.read(content_length).decode('utf-8', errors='replace')
            print(f"\n[Body (JSON)]:")
            try:
                obj = json.loads(body)
                print(json.dumps(obj, indent=2, ensure_ascii=False))
            except:
                print(body)
        else:
            body = self.rfile.read(content_length).decode('utf-8', errors='replace')
            print(f"\n[Body]:")
            print(body[:2000])

        # 发送响应
        self.send_response(200)
        self.send_header('Content-Type', 'application/json; charset=utf-8')
        self.end_headers()
        rsp = json.dumps({"code": 0, "msg": "ok"}, ensure_ascii=False)
        self.wfile.write(rsp.encode('utf-8'))
        print(f"\n[Response]: 200 OK")
        print(f"{'='*60}\n")

    def do_GET(self):
        print(f"\n[GET] {self.path}")
        self.send_response(200)
        self.send_header('Content-Type', 'text/plain; charset=utf-8')
        self.end_headers()
        self.wfile.write(b"Test server is running. Use POST to send data.\n")

    def log_message(self, format, *args):
        # 静默默认日志，我们用自己的打印
        pass


if __name__ == '__main__':
    server = HTTPServer(('192.168.31.199', PORT), RequestHandler)
    print(f"Test HTTP Server started on http://192.168.31.199:{PORT}")
    print(f"Listening for POST /hc/file/hc/upload/inout ...")
    print(f"Uploaded files will be saved to /tmp/test_uploads/")
    print(f"Press Ctrl+C to stop.\n")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\nServer stopped.")
        server.server_close()
