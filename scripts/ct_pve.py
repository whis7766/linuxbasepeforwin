#!/usr/bin/env python3
"""在 PVE 容器（LXC）内部运行：从 GitHub Actions 取产物 / 上传到 PVE 存储。

凭据文件 /root/ct.conf 内容：
  pve_host=10.0.0.101:8006
  pve_user=llm@pve
  pve_pass=...
  gh_token=...

用法：
  python3 ct_pve.py upload <本地文件> [storage=llm] [content=iso]
  python3 ct_pve.py artifact <run_id> <artifact_name> [storage=llm]
  python3 ct_pve.py api <GET|POST|PUT|DELETE> <path> [json]
"""
import json
import mimetypes
import os
import ssl
import sys
import urllib.parse
import urllib.request
import uuid
import zipfile

CONF = {}


def load_conf(path="/root/ct.conf"):
    with open(path) as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#") or "=" not in line:
                continue
            k, v = line.split("=", 1)
            CONF[k.strip()] = v.strip()


CTX = ssl.create_default_context()
CTX.check_hostname = False
CTX.verify_mode = ssl.CERT_NONE


def http(url, data=None, headers=None, method=None, raw_body=None):
    h = {"User-Agent": "lbpe-ct/1.0"}
    h.update(headers or {})
    req = urllib.request.Request(url, data=data if raw_body is None else raw_body, headers=h, method=method)
    with urllib.request.urlopen(req, context=CTX, timeout=600) as r:
        body = r.read()
        return r.status, body


class _NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None


def download(url, out_path, headers=None, timeout=1800):
    """跟随 302 但丢弃 Authorization（GitHub 产物会跳到带 SAS 的 Azure 地址）"""
    h = {"User-Agent": "lbpe-ct/1.0"}
    h.update(headers or {})
    opener = urllib.request.build_opener(_NoRedirect)
    try:
        r = opener.open(urllib.request.Request(url, headers=h), timeout=timeout)
    except urllib.error.HTTPError as e:
        if e.code in (301, 302, 303, 307, 308):
            r = urllib.request.urlopen(
                urllib.request.Request(e.headers["Location"], headers={"User-Agent": "lbpe-ct/1.0"}),
                context=CTX, timeout=timeout)
        else:
            raise
    total = 0
    with r, open(out_path, "wb") as f:
        while True:
            chunk = r.read(1024 * 256)
            if not chunk:
                break
            f.write(chunk)
            total += len(chunk)
    return total


def pve_login():
    base = "https://" + CONF["pve_host"]
    form = urllib.parse.urlencode({"username": CONF["pve_user"], "password": CONF["pve_pass"]}).encode()
    st, body = http(base + "/api2/json/access/ticket", data=form,
                    headers={"Content-Type": "application/x-www-form-urlencoded"})
    d = json.loads(body)["data"]
    return base, d["ticket"], d["CSRFPreventionToken"]


def pve_api(method, path, payload=None):
    base, ticket, csrf = pve_login()
    headers = {"Cookie": "PVEAuthCookie=" + urllib.parse.quote(ticket, safe=""),
               "CSRFPreventionToken": csrf}
    data = None
    if payload is not None:
        headers["Content-Type"] = "application/json"
        data = json.dumps(payload).encode()
    st, body = http(base + "/api2/json" + path, data=data, headers=headers, method=method)
    try:
        return st, json.loads(body)
    except Exception:
        return st, body[:300]


def upload_file(path, storage="llm", content="iso"):
    base, ticket, csrf = pve_login()
    boundary = "----lbpe" + uuid.uuid4().hex
    filename = os.path.basename(path)
    size = os.path.getsize(path)
    parts = []
    for k, v in (("content", content),):
        parts.append(f"--{boundary}\r\nContent-Disposition: form-data; name=\"{k}\"\r\n\r\n{v}\r\n".encode())
    ctype = mimetypes.guess_type(filename)[0] or "application/octet-stream"
    parts.append(
        f"--{boundary}\r\nContent-Disposition: form-data; name=\"filename\"; filename=\"{filename}\"\r\n"
        f"Content-Type: {ctype}\r\n\r\n".encode())
    with open(path, "rb") as f:
        parts.append(f.read())
    parts.append(f"\r\n--{boundary}--\r\n".encode())
    body = b"".join(parts)
    headers = {"Cookie": "PVEAuthCookie=" + urllib.parse.quote(ticket, safe=""),
               "CSRFPreventionToken": csrf,
               "Content-Type": f"multipart/form-data; boundary={boundary}"}
    print(f"[上传] {filename} {size/2**20:.1f}MB -> {storage}/{content}", flush=True)
    st, resp = http(f"{base}/api2/json/nodes/pve/storage/{storage}/upload", raw_body=body, headers=headers, method="POST")
    print(st, resp[:300])
    return st


def gh_artifact(run_id, name, storage="llm"):
    repo = "whis7766/linuxbasepeforwin"
    tok = CONF["gh_token"]
    auth = {"Authorization": "Bearer " + tok, "Accept": "application/vnd.github+json"}
    st, body = http(f"https://api.github.com/repos/{repo}/actions/runs/{run_id}/artifacts", headers=auth)
    arts = json.loads(body).get("artifacts", [])
    hit = None
    for a in arts:
        if a["name"] == name:
            hit = a
            break
    if not hit:
        print("找不到产物:", name, [a["name"] for a in arts])
        return 1
    aid = hit["id"]
    print(f"[产物] {name} id={aid} {hit['size_in_bytes']/2**20:.1f}MB", flush=True)
    out = f"/tmp/artifact_{aid}.zip"
    n = download(f"https://api.github.com/repos/{repo}/actions/artifacts/{aid}/zip", out, headers=auth)
    print(f"[下载] {n/2**20:.1f}MB -> {out}", flush=True)
    d = f"/tmp/artifact_{aid}"
    os.makedirs(d, exist_ok=True)
    with zipfile.ZipFile(out) as z:
        z.extractall(d)
    isos = []
    for root, _, files in os.walk(d):
        for f in files:
            if f.lower().endswith(".iso"):
                isos.append(os.path.join(root, f))
    print("[解包] iso:", isos, flush=True)
    for iso in isos:
        upload_file(iso, storage, "iso")
    return 0


if __name__ == "__main__":
    load_conf()
    cmd = sys.argv[1]
    if cmd == "upload":
        sys.exit(0 if upload_file(sys.argv[2], *(sys.argv[3:])) == 200 else 1)
    elif cmd == "artifact":
        sys.exit(gh_artifact(sys.argv[2], sys.argv[3], *(sys.argv[4:])) if len(sys.argv) > 4 else gh_artifact(sys.argv[2], sys.argv[3]))
    elif cmd == "api":
        m, p = sys.argv[2], sys.argv[3]
        payload = json.loads(sys.argv[4]) if len(sys.argv) > 4 else None
        st, js = pve_api(m, p, payload)
        print(st, json.dumps(js)[:800])
