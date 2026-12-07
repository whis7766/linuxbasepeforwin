#!/usr/bin/env python3
"""PVE API client with STRICT per-connection leaf-certificate SHA256 pinning.

Every TLS connection verifies the leaf cert fingerprint BEFORE any HTTP byte
(including credentials) is sent. Mismatch => immediate abort.

Usage:
  pve.py cert                     # verify fingerprint only, send nothing
  pve.py login                    # authenticate (after pin check), cache ticket
  pve.py GET /nodes               # authenticated API call
  pve.py POST /nodes/n/lxc '{"k":"v"}'   # form-encoded body from JSON dict
"""
import ssl, socket, http.client, json, hashlib, sys, os, time, urllib.parse

HOST = os.environ.get("PVE_HOST", "47.108.118.158")
PORT = int(os.environ.get("PVE_PORT", "63718"))
PIN = "58b7258363a7fd2e2b0eb4be9feb02a21370890eee84ceeea0693e8ea8f3082c"
BASE = os.path.dirname(os.path.abspath(__file__))
CREDS = os.environ.get("PVE_CREDS") or os.path.join(BASE, "secrets", "creds.json")
TICKET = os.environ.get("PVE_TICKET") or os.path.join(BASE, "secrets", "pve_ticket.json")
TICKET_TTL = 90 * 60  # refresh well before PVE's 2h expiry


def load_creds():
    if os.environ.get("PVE_PASS"):
        return {"pve_user": os.environ.get("PVE_USER", "llm"),
                "pve_pass": os.environ["PVE_PASS"],
                "pve_realm": os.environ.get("PVE_REALM", "pve")}
    with open(CREDS) as f:
        return json.load(f)


class PinnedHTTPSConnection(http.client.HTTPSConnection):
    """HTTPS connection that aborts unless leaf cert SHA256 == PIN."""

    def connect(self):
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        ctx.check_hostname = False
        ctx.verify_mode = ssl.CERT_NONE  # CA path irrelevant: we pin the leaf
        proxy = os.environ.get("HTTPS_PROXY") or os.environ.get("https_proxy")
        if proxy:
            import base64
            auth, hp = proxy.split("://", 1)[1].rsplit("@", 1) if "@" in proxy else ("", proxy.split("://", 1)[1])
            ph, pp = hp.rsplit(":", 1)
            raw = socket.create_connection((ph, int(pp)), timeout=300)
            req = "CONNECT %s:%d HTTP/1.1\r\nHost: %s:%d\r\n" % (self.host, self.port, self.host, self.port)
            if auth:
                req += "Proxy-Authorization: Basic " + base64.b64encode(auth.encode()).decode() + "\r\n"
            raw.sendall((req + "\r\n").encode())
            head = b""
            while b"\r\n\r\n" not in head:
                chunk = raw.recv(4096)
                if not chunk:
                    raw.close(); raise OSError("proxy closed")
                head += chunk
            if b" 200 " not in head.split(b"\r\n")[0]:
                raw.close(); raise OSError(head.split(b"\r\n")[0].decode(errors="replace"))
        else:
            raw = socket.create_connection((self.host, self.port), timeout=300)
        try:
            tls = ctx.wrap_socket(raw, server_hostname=self.host)
        except Exception:
            raw.close()
            raise
        der = tls.getpeercert(binary_form=True)
        fp = hashlib.sha256(der).hexdigest().lower()
        if fp != PIN:
            tls.close()
            raise SystemExit("ABORT: leaf fingerprint MISMATCH: " + fp)
        self.sock = tls
        self.leaf_der = der


def cmd_cert():
    c = PinnedHTTPSConnection(HOST, PORT)
    c.connect()  # pin verified here; no HTTP data sent
    pem = ssl.DER_cert_to_PEM_cert(c.leaf_der)
    c.close()
    print("leaf SHA256 == expected pin: OK", file=sys.stderr)
    sys.stdout.write(pem)


def raw_request(method, path, form=None, ticket=None):
    c = PinnedHTTPSConnection(HOST, PORT)
    c.connect()  # fingerprint verified BEFORE sending anything
    headers = {"Accept": "application/json"}
    data = None
    if form is not None:
        data = urllib.parse.urlencode(form)
        headers["Content-Type"] = "application/x-www-form-urlencoded"
    if ticket:
        headers["Cookie"] = "PVEAuthCookie=" + urllib.parse.quote(ticket["ticket"], safe="")
        if method.upper() in ("POST", "PUT", "DELETE"):
            headers["CSRFPreventionToken"] = ticket["csrf"]
    c.request(method.upper(), "/api2/json" + path, body=data, headers=headers)
    r = c.getresponse()
    body = r.read().decode("utf-8", "replace")
    c.close()
    try:
        js = json.loads(body)
    except Exception:
        js = {"raw": body[:2000]}
    return r.status, js


def login(force=False):
    if not force and os.path.exists(TICKET):
        with open(TICKET) as f:
            t = json.load(f)
        if time.time() - t.get("ts", 0) < TICKET_TTL:
            return t
    cr = load_creds()
    realms = [cr.get("pve_realm")] if cr.get("pve_realm") else ["pam", "pve"]
    last = None
    for realm in realms:
        status, js = raw_request(
            "POST", "/access/ticket",
            {"username": cr["pve_user"] + "@" + realm, "password": cr["pve_pass"]},
        )
        if status == 200 and "data" in js:
            d = js["data"]
            t = {"ticket": d["ticket"], "csrf": d["CSRFPreventionToken"],
                 "realm": realm, "username": d.get("username"), "ts": time.time()}
            os.makedirs(os.path.dirname(TICKET), exist_ok=True)
            with open(TICKET, "w") as f:
                json.dump(t, f)
            os.chmod(TICKET, 0o600)
            return t
        last = (status, js)
    raise SystemExit("login failed: %s" % (last,))


def api(method, path, form=None):
    t = login()
    status, js = raw_request(method, path, form, ticket=t)
    if status == 401:
        t = login(force=True)
        status, js = raw_request(method, path, form, ticket=t)
    return status, js


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        sys.exit(2)
    cmd = sys.argv[1]
    if cmd == "cert":
        cmd_cert()
        return
    if cmd == "login":
        t = login(force=True)
        print(json.dumps({"ok": True, "username": t["username"], "realm": t["realm"]}))
        return
    method, path = cmd, sys.argv[2]
    form = json.loads(sys.argv[3]) if len(sys.argv) > 3 else None
    status, js = api(method, path, form)
    print("HTTP", status)
    print(json.dumps(js, ensure_ascii=False, indent=1))


if __name__ == "__main__":
    main()