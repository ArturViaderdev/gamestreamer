"""Réplica mínima de Facebook Live Producer + API de vídeos para probar gamestream-facebook."""
import json, sys, time, re, os
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
# FAKE_BINDING=1 imita lo que vimos en Facebook: la emisión sólo se ata al directo si
# conecta (POST /api/connect) DESPUÉS de que se muestre la pantalla de configuración
BINDING = os.environ.get("FAKE_BINDING") == "1"
STATE = {"live": False, "signal_at": time.time() + (1e9 if BINDING else float(os.environ.get("FAKE_SIGNAL_DELAY", "6"))),
         "uploads": {}, "published": [], "setup_shown": False}
PAGE = r"""<!doctype html><html lang=es><body>
<div id=cookies><div role=button tabindex=0 onclick="this.parentNode.remove()">Rechazar cookies opcionales</div></div>
<div id=home><h1>¡Te damos la bienvenida de nuevo, Artur!</h1><p>Elige cómo quieres transmitir en directo.</p>
<div role=button tabindex=0 id=cfg>Configurar vídeo en directo</div><div role=button tabindex=0>Crear evento</div>
<div role=tab>En directo ahora</div><div role=tab>Transmisiones programadas</div><p id=nolive>No estás transmitiendo en directo.</p></div>
<div id=setup style="display:none"><h1>Crear vídeo en directo</h1>
<ol><li><div role=button tabindex=0>Conectar origen de vídeo</div></li><li><div role=button tabindex=0>Completar detalles de la publicación. Paso completado</div></li>
<li><div role=button tabindex=0 id=steplive>Transmitir</div></li></ol>
<h2>Selecciona un origen de vídeo</h2>
<div role=radiogroup><div role=button aria-pressed=false onclick="this.setAttribute('aria-pressed','true')">Cámara web</div>
<div role=button aria-pressed=true id=sw onclick="fetch('/api/reselect',{method:'POST'})">Software de streaming</div></div>
<p>Clave de streaming: FB-XXXX</p><div role=button tabindex=0>Copiar clave de streaming</div>
<div style="height:400px">Conecta el software de streaming para hacer streaming en directo</div>
<div id=area></div></div>
<div id=dlg></div>
<script>
async function st(){ return (await fetch('/api/state')).json(); }
document.getElementById('cfg').onclick = () => { document.getElementById('home').style.display='none';
  setTimeout(() => { document.getElementById('setup').style.display='block'; fetch('/api/setupshown',{method:'POST'}); render(); }, 4000); };   // carga lenta
async function render(){
  const s = await st(); const a = document.getElementById('area');
  if (s.live) { document.getElementById('home').style.display='none'; document.getElementById('setup').style.display='block'; }
  if (document.getElementById('setup').style.display === 'none') return;
  if (s.live) { a.innerHTML = '<span>EN DIRECTO</span><div role=button tabindex=0 id=end>Finalizar vídeo en directo</div>';
    document.getElementById('end').onclick = () => { document.getElementById('dlg').innerHTML =
      '<div role=dialog aria-label="¿Finalizar vídeo en directo?"><div role=button tabindex=0 id=ok>Finalizar</div><div role=button>Cancelar</div></div>';
      document.getElementById('ok').onclick = async () => { await fetch('/api/end',{method:'POST'}); document.getElementById('dlg').innerHTML=''; render(); }; };
  } else {
    const on = s.signal;
    a.innerHTML = '<div role=button tabindex=0>Atrás</div><div role=button tabindex=0 id=go aria-disabled=' + (on ? 'false' : 'true') + '>Transmitir</div>';
    document.getElementById('go').onclick = async () => { if (!on) return; await fetch('/api/golive',{method:'POST'}); render(); };
  }
}
render(); setInterval(() => { if (!document.getElementById('dlg').innerHTML) render(); }, 1000);
</script></body></html>"""
class H(BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def send(self, code, body, ctype="application/json"):
        b = body if isinstance(body, bytes) else body.encode()
        self.send_response(code); self.send_header("Content-Type", ctype); self.send_header("Content-Length", str(len(b))); self.end_headers(); self.wfile.write(b)
    def do_GET(self):
        if self.path.startswith("/live/producer"): return self.send(200, PAGE, "text/html; charset=utf-8")
        if self.path == "/api/state": return self.send(200, json.dumps({"live": STATE["live"], "signal": time.time() > STATE["signal_at"]}))
        if self.path.startswith("/v25.0/me?"):
            from urllib.parse import urlparse, parse_qs
            q = parse_qs(urlparse(self.path).query)
            if q.get("access_token", [""])[0] != "EAA" + "x" * 60: return self.send(400, json.dumps({"error": {"message": "Error validating access token: Session has expired", "code": 190}}))
            return self.send(200, json.dumps({"id": "1", "name": "Artur"}))
        if self.path.startswith("/v25.0/oauth/access_token"):
            from urllib.parse import urlparse, parse_qs
            q = parse_qs(urlparse(self.path).query)
            if q["client_secret"][0] != "SECRETO": return self.send(400, json.dumps({"error": {"message": "Error validating client secret.", "code": 1}}))
            return self.send(200, json.dumps({"access_token": "LARGO"}))
        if self.path.startswith("/v25.0/me/accounts"):
            return self.send(200, json.dumps({"data": [{"id": "123456", "name": "Mi Página de juegos", "access_token": "TOKEN_PAGINA"}]}))
        if self.path == "/api/summary": return self.send(200, json.dumps({"live": STATE["live"], "published": STATE["published"]}))
        self.send(404, "{}")
    def do_POST(self):
        n = int(self.headers.get("Content-Length", 0)); body = self.rfile.read(n)
        if self.path == "/api/golive": STATE["live"] = True; return self.send(200, "{}")
        if self.path == "/api/end": STATE["live"] = False; return self.send(200, "{}")
        if self.path == "/api/setupshown": STATE["setup_shown"] = True; return self.send(200, "{}")
        if self.path == "/api/connect":   # el codificador conecta con el servidor RTMP
            ok = STATE["setup_shown"]
            STATE["signal_at"] = time.time() + (2 if ok else 1e9)
            return self.send(200, json.dumps({"bound": ok}))
        if self.path == "/api/reselect": STATE["signal_at"] = time.time() + 1e9; return self.send(200, "{}")   # emisión desvinculada
        m = re.match(r"/v25\.0/(\d+)/videos", self.path)
        if not m: return self.send(404, "{}")
        ct = self.headers.get("Content-Type", "")
        if ct.startswith("multipart/"):
            bnd = ct.split("boundary=")[1].encode(); f = {}
            for part in body.split(b"--" + bnd):
                if b"\r\n\r\n" not in part: continue
                hdr, val = part.split(b"\r\n\r\n", 1); val = val[:-2] if val.endswith(b"\r\n") else val
                nm = re.search(rb'name="([^"]+)"', hdr).group(1).decode(); f[nm] = val
            f = {k: (v if k == "video_file_chunk" else v.decode()) for k, v in f.items()}
        else:
            from urllib.parse import parse_qs
            f = {k: v[0] for k, v in parse_qs(body.decode()).items()}
        if f.get("access_token") != "TOKEN_PAGINA": return self.send(400, json.dumps({"error": {"message": "token inválido", "code": 190}}))
        ph = f["upload_phase"]; CH = 1 << 20
        if ph == "start":
            size = int(f["file_size"]); STATE["uploads"]["s1"] = {"size": size, "data": bytearray()}
            return self.send(200, json.dumps({"upload_session_id": "s1", "video_id": "999", "start_offset": "0", "end_offset": str(min(CH, size))}))
        u = STATE["uploads"][f["upload_session_id"]]
        if ph == "transfer":
            assert int(f["start_offset"]) == len(u["data"]); u["data"] += f["video_file_chunk"]
            s = len(u["data"]); return self.send(200, json.dumps({"start_offset": str(s), "end_offset": str(min(s + CH, u["size"]))}))
        if ph == "finish":
            STATE["published"].append({"title": f.get("title"), "bytes": len(u["data"]), "size": u["size"]})
            open("/tmp/fb_uploaded.bin", "wb").write(u["data"]); return self.send(200, json.dumps({"success": True}))
ThreadingHTTPServer(("127.0.0.1", int(sys.argv[1]) if len(sys.argv) > 1 else 8765), H).serve_forever()
