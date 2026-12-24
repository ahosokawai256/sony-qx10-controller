#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
SONY DSC-QX10 / QX100 controller for Chromebook (Linux development environment)

- Python 3 standard library only. No pip install needed.
- Usage:
    1. Connect the Chromebook Wi-Fi to the camera SSID (DIRECT-XXXX:DSC-QX10).
       SSID/password are printed inside the camera battery cover.
    2. In the Chromebook Linux terminal:  python3 qx10_controller.py
    3. Open http://localhost:8765 in Chrome.
- The camera API endpoint is http://10.0.0.1:10000/sony/camera
  (Sony Camera Remote API / ScalarWebAPI, JSON-RPC over HTTP POST).
- Live view frames are parsed here and re-served as MJPEG, because the
  camera's live view stream is not a plain MJPEG stream a browser can show.
"""
import itertools
import json
import os
import socket
import sys
import threading
import urllib.parse
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

CAMERA_HOST = os.environ.get("QX_CAMERA_HOST", "10.0.0.1")
CAMERA_PORT = int(os.environ.get("QX_CAMERA_PORT", "10000"))
LISTEN_PORT = int(os.environ.get("QX_LISTEN_PORT", "8765"))
API_URL = f"http://{CAMERA_HOST}:{CAMERA_PORT}/sony/camera"

_id_counter = itertools.count(1)
_api_lock = threading.Lock()

ALLOWED_METHODS = {
    "getVersions", "getAvailableApiList", "getEvent",
    "startLiveview", "stopLiveview",
    "actTakePicture", "awaitTakePicture",
    "startMovieRec", "stopMovieRec",
    "actZoom", "setShootMode", "getShootMode",
    "setSelfTimer", "getSelfTimer",
    "setTouchAFPosition", "cancelTouchAFPosition",
    "actHalfPressShutter", "cancelHalfPressShutter",
    "setExposureCompensation", "getExposureCompensation",
    "getStorageInformation",
}


def camera_call(method, params=None, timeout=15):
    """Call one Camera Remote API method and return the decoded JSON."""
    if method not in ALLOWED_METHODS:
        raise ValueError(f"method not allowed: {method}")
    body = json.dumps({
        "method": method,
        "params": params if params is not None else [],
        "id": next(_id_counter),
        "version": "1.0",
    }).encode("utf-8")
    req = urllib.request.Request(API_URL, data=body, method="POST", headers={
        "Content-Type": "text/plain",
        "Accept": "*/*",
        "X-Requested-With": "com.sony.playmemories.mobile",
    })
    # Serialize API calls: the QX series handles one control client at a time.
    with _api_lock:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return json.loads(resp.read().decode("utf-8"))


def read_exact(stream, n):
    buf = b""
    while len(buf) < n:
        chunk = stream.read(n - len(buf))
        if not chunk:
            raise ConnectionError("live view stream closed")
        buf += chunk
    return buf


def liveview_frames(url):
    """Yield JPEG frames from the Sony live view stream.

    Frame layout: 8-byte common header, 128-byte payload header
    (start code 24 35 68 79, JPEG size in bytes 4-6 big-endian,
    padding size in byte 7), JPEG data, padding.
    """
    req = urllib.request.Request(url, headers={"Accept": "*/*"})
    with urllib.request.urlopen(req, timeout=10) as resp:
        stream = resp
        while True:
            common = read_exact(stream, 8)
            if common[0] != 0xFF:
                raise ConnectionError("invalid live view common header")
            payload = read_exact(stream, 128)
            if payload[:4] != b"\x24\x35\x68\x79":
                raise ConnectionError("invalid live view payload header")
            jpeg_size = int.from_bytes(payload[4:7], "big")
            padding_size = payload[7]
            jpeg = read_exact(stream, jpeg_size)
            if padding_size:
                read_exact(stream, padding_size)
            yield jpeg


PAGE = """<!DOCTYPE html>
<html lang="ja"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>DSC-QX10 コントローラ</title>
<style>
 body{font-family:sans-serif;background:#111;color:#eee;margin:16px}
 button{font-size:18px;padding:12px 20px;margin:4px;border-radius:8px;border:1px solid #555;background:#222;color:#eee;cursor:pointer}
 button:active{background:#444}
 #shutter{background:#b00;border-color:#f66;font-weight:bold}
 img#view{width:min(960px,100%);background:#000;display:block}
 img#photo{width:min(480px,100%);display:none;margin-top:8px}
 pre{background:#1c1c1c;padding:8px;white-space:pre-wrap;word-break:break-all;max-height:180px;overflow:auto}
 select{font-size:16px;padding:8px}
</style></head><body>
<h2>DSC-QX10 コントローラ</h2>
<p>先にChromebookのWi-FiをカメラのSSID（DIRECT-XXXX:DSC-QX10）に接続してください。接続中はインターネットは使えません。</p>
<div>
 <button onclick="connect()">接続確認＋ライブビュー開始</button>
 <button onclick="stopView()">ライブビュー停止</button>
</div>
<img id="view" alt="ライブビュー（クリックでタッチAF）">
<div>
 <button id="zoomout">ズーム −（長押し）</button>
 <button id="zoomin">ズーム ＋（長押し）</button>
 <button id="shutter" onclick="shoot()">シャッター</button>
</div>
<div>
 <label>セルフタイマー
  <select id="timer" onchange="callApi('setSelfTimer',[parseInt(this.value)])">
   <option value="0">OFF</option><option value="2">2秒</option><option value="10">10秒</option>
  </select></label>
 <button onclick="movie(true)">動画開始</button>
 <button onclick="movie(false)">動画停止</button>
</div>
<img id="photo" alt="撮影画像">
<p><a id="download" style="display:none;color:#8cf" download="qx10.jpg">撮影画像を保存</a></p>
<pre id="log"></pre>
<script>
const logEl=document.getElementById('log');
function log(m){logEl.textContent=(typeof m==='string'?m:JSON.stringify(m))+"\\n"+logEl.textContent;}
async function callApi(method,params=[]){
  try{
    const r=await fetch('/api/'+method,{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(params)});
    const j=await r.json(); log(method+': '+JSON.stringify(j)); return j;
  }catch(e){log(method+' エラー: '+e); return null;}
}
async function connect(){
  const v=await callApi('getVersions');
  if(!v||v.error){log('カメラに届いていません。Wi-Fi接続先を確認してください。');return;}
  document.getElementById('view').src='/liveview.mjpg?t='+Date.now();
}
async function stopView(){
  document.getElementById('view').removeAttribute('src');
  await callApi('stopLiveview');
}
async function shoot(){
  const j=await callApi('actTakePicture');
  const url=j&&j.result&&j.result[0]&&j.result[0][0];
  if(url){
    const proxied='/photo?url='+encodeURIComponent(url);
    const img=document.getElementById('photo'); img.src=proxied; img.style.display='block';
    const a=document.getElementById('download'); a.href=proxied; a.style.display='inline';
  }
}
async function movie(start){
  if(start){await callApi('setShootMode',['movie']); await callApi('startMovieRec');}
  else{await callApi('stopMovieRec'); await callApi('setShootMode',['still']);}
}
function holdZoom(id,dir){
  const b=document.getElementById(id);
  const start=e=>{e.preventDefault();callApi('actZoom',[dir,'start']);};
  const stop=()=>callApi('actZoom',[dir,'stop']);
  b.addEventListener('pointerdown',start);
  b.addEventListener('pointerup',stop);
  b.addEventListener('pointerleave',stop);
}
holdZoom('zoomin','in'); holdZoom('zoomout','out');
document.getElementById('view').addEventListener('click',e=>{
  const r=e.target.getBoundingClientRect();
  const x=Math.round((e.clientX-r.left)/r.width*100);
  const y=Math.round((e.clientY-r.top)/r.height*100);
  callApi('setTouchAFPosition',[x,y]);
});
</script></body></html>
"""


class Handler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):  # keep terminal quiet
        pass

    def send_bytes(self, data, content_type, status=200):
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        parsed = urllib.parse.urlparse(self.path)
        if parsed.path == "/":
            self.send_bytes(PAGE.encode("utf-8"), "text/html; charset=utf-8")
        elif parsed.path == "/liveview.mjpg":
            self.serve_liveview()
        elif parsed.path == "/photo":
            self.serve_photo(parsed)
        else:
            self.send_bytes(b"not found", "text/plain", 404)

    def do_POST(self):
        parsed = urllib.parse.urlparse(self.path)
        if not parsed.path.startswith("/api/"):
            self.send_bytes(b"not found", "text/plain", 404)
            return
        method = parsed.path[len("/api/"):]
        length = int(self.headers.get("Content-Length") or 0)
        raw = self.rfile.read(length) if length else b"[]"
        try:
            params = json.loads(raw.decode("utf-8") or "[]")
            result = camera_call(method, params)
            self.send_bytes(json.dumps(result).encode("utf-8"), "application/json")
        except Exception as e:
            body = json.dumps({"error": str(e)}).encode("utf-8")
            self.send_bytes(body, "application/json", 502)

    def serve_liveview(self):
        try:
            result = camera_call("startLiveview")
            url = result["result"][0]
        except Exception as e:
            self.send_bytes(f"liveview start failed: {e}".encode(), "text/plain", 502)
            return
        self.send_response(200)
        self.send_header("Content-Type", "multipart/x-mixed-replace; boundary=frame")
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        try:
            for jpeg in liveview_frames(url):
                self.wfile.write(b"--frame\r\nContent-Type: image/jpeg\r\n")
                self.wfile.write(f"Content-Length: {len(jpeg)}\r\n\r\n".encode())
                self.wfile.write(jpeg + b"\r\n")
                self.wfile.flush()
        except (ConnectionError, BrokenPipeError, OSError):
            pass

    def serve_photo(self, parsed):
        qs = urllib.parse.parse_qs(parsed.query)
        url = (qs.get("url") or [""])[0]
        target = urllib.parse.urlparse(url)
        # Only proxy images served by the camera itself.
        if target.hostname != CAMERA_HOST or target.scheme != "http":
            self.send_bytes(b"forbidden", "text/plain", 403)
            return
        try:
            with urllib.request.urlopen(url, timeout=30) as resp:
                data = resp.read()
            self.send_bytes(data, "image/jpeg")
        except Exception as e:
            self.send_bytes(f"photo fetch failed: {e}".encode(), "text/plain", 502)


def run_check():
    """Connectivity diagnosis: TCP reachability, then one API call."""
    print(f"[1/2] カメラ {CAMERA_HOST}:{CAMERA_PORT} へTCP接続を試します...")
    try:
        with socket.create_connection((CAMERA_HOST, CAMERA_PORT), timeout=5):
            print("      OK: カメラに届いています")
    except OSError as e:
        print(f"      NG: 届きません ({e})")
        print("      ChromebookのWi-FiがカメラのSSID（DIRECT-XXXX:DSC-QX10）に")
        print("      接続されているか、QX10の電源が入っているか確認してください。")
        return 1
    print("[2/2] Camera Remote API (getVersions) を呼びます...")
    try:
        result = camera_call("getVersions", timeout=5)
        print(f"      OK: 応答 {json.dumps(result, ensure_ascii=False)}")
        print("診断完了: コントローラ本体を起動できます。")
        return 0
    except Exception as e:
        print(f"      NG: API応答なし ({e})")
        print("      スマホのImaging Edge Mobile等、他のアプリがカメラに")
        print("      接続中だと競合します。他の接続を切ってから再試行してください。")
        return 1


if __name__ == "__main__":
    if "--check" in sys.argv:
        sys.exit(run_check())
    server = ThreadingHTTPServer(("0.0.0.0", LISTEN_PORT), Handler)
    print(f"QX10 controller: open http://localhost:{LISTEN_PORT} in Chrome")
    print(f"Camera API: {API_URL}  (Ctrl+C to stop)")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
