#!/usr/bin/env python3
"""Drives the mcp_selftest binary over stdio and HTTP.

usage: test_mcp_protocol.py <path to mcp_selftest>
"""
import http.client
import json
import queue
import socket
import subprocess
import sys
import threading
import time

TOKEN = "s3cret-token"
failures = []


def check(name, ok, detail=""):
    print("%s %s%s" % ("PASS" if ok else "FAIL", name, "" if ok else "  " + str(detail)[:300]))
    if not ok:
        failures.append(name)


def request(rid, method, params=None):
    msg = {"jsonrpc": "2.0", "id": rid, "method": method}
    if params is not None:
        msg["params"] = params
    return msg


def tool(rid, name, arguments=None, token=None):
    params = {"name": name, "arguments": arguments or {}}
    if token is not None:
        params["_meta"] = {"progressToken": token}
    return request(rid, "tools/call", params)


def cancel(rid):
    return {"jsonrpc": "2.0", "method": "notifications/cancelled", "params": {"requestId": rid}}


# ---- stdio -----------------------------------------------------------------

class Stdio:
    def __init__(self, binary):
        self.proc = subprocess.Popen([binary, "--stdio"], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        self.lines = queue.Queue()
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        for line in self.proc.stdout:
            self.lines.put(line)
        self.lines.put(None)

    def send_raw(self, data):
        self.proc.stdin.write(data)
        self.proc.stdin.flush()

    def send(self, msg):
        self.send_raw(json.dumps(msg).encode() + b"\n")

    def recv(self, timeout=5):
        line = self.lines.get(timeout=timeout)
        return None if line is None else json.loads(line.decode("utf-8"))


def test_stdio(binary):
    s = Stdio(binary)
    s.send(request(1, "initialize", {"protocolVersion": "2025-03-26", "capabilities": {}}))
    check("stdio initialize", s.recv()["result"]["protocolVersion"] == "2025-03-26")
    s.send({"jsonrpc": "2.0", "method": "notifications/initialized"})
    s.send(request(2, "tools/list"))
    r = s.recv()
    check("stdio notification is silent, tools/list", r["id"] == 2 and len(r["result"]["tools"]) == 4, r)

    s.send_raw(b"this is not json\n\n\r\n")
    check("stdio parse error", s.recv()["error"]["code"] == -32700)
    s.send_raw(json.dumps(request(3, "ping")).encode() + b"\r\n")
    check("stdio CRLF and blank lines", s.recv()["id"] == 3)

    data = json.dumps(tool(4, "echo", {"text": "split \u00e9" * 50000})).encode() + b"\n"
    for i in range(0, len(data), 7000):
        s.send_raw(data[i:i + 7000])
    r = s.recv()
    check("stdio large message in pieces", r["result"]["structuredContent"]["text"] == "split \u00e9" * 50000)

    s.send(tool(5, "image"))
    r = s.recv()
    check("stdio invalid UTF-8 replaced", "\ufffd" in r["result"]["structuredContent"]["name"], r)

    s.send([request(6, "ping"), tool(7, "echo", {"text": "b"}), {"jsonrpc": "2.0", "method": "x"}])
    r = s.recv()
    check("stdio batch", isinstance(r, list) and [x["id"] for x in r] == [6, 7], r)

    s.send(tool(8, "slow", {"steps": 4, "step_ms": 20}, token=99))
    notes = []
    while True:
        r = s.recv()
        if "id" in r:
            break
        notes.append(r["params"])
    check("stdio progress", [n["progress"] for n in notes] == [25, 50, 75, 100] and notes[0]["progressToken"] == 99, notes)

    s.send(tool(9, "slow", {"steps": 100, "step_ms": 20}))
    s.send(request(10, "ping"))
    check("stdio ping during slow call", s.recv(timeout=1)["id"] == 10)
    start = time.time()
    s.send(cancel(9))
    r = s.recv()
    check("stdio cancel running call", r["id"] == 9 and r["result"]["isError"] and time.time() - start < 1, r)

    # A cancel in the same write as the request must not be lost.
    s.send_raw(json.dumps(tool(11, "slow", {"steps": 100, "step_ms": 20})).encode() + b"\n"
               + json.dumps(cancel(11)).encode() + b"\n")
    start = time.time()
    r = s.recv()
    check("stdio immediate cancel", r["result"]["isError"] and time.time() - start < 1, r)

    # EOF waits for running calls; the last line has no newline.
    s.send_raw(json.dumps(tool(12, "slow", {"steps": 3, "step_ms": 100})).encode() + b"\n"
               + json.dumps(request(13, "ping")).encode())
    s.proc.stdin.close()
    got = [s.recv(), s.recv()]
    check("stdio EOF drains calls", sorted(x["id"] for x in got) == [12, 13], got)
    check("stdio EOF ends output", s.recv() is None)
    check("stdio exit code", s.proc.wait(timeout=5) == 0)


# ---- HTTP ------------------------------------------------------------------

class Http:
    def __init__(self, binary, token=None):
        args = [binary, "--http", "0"] + ([token] if token else [])
        self.proc = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        self.port = int(self.proc.stdout.readline().split()[1])
        self.token = token

    def connect(self):
        return http.client.HTTPConnection("127.0.0.1", self.port, timeout=10)

    def headers(self, extra=None):
        h = {"Content-Type": "application/json", "Accept": "application/json, text/event-stream"}
        if self.token:
            h["Authorization"] = "Bearer " + self.token
        h.update(extra or {})
        return {k: v for k, v in h.items() if v is not None}

    def do(self, method="POST", body=None, headers=None, path="/mcp", conn=None):
        own = conn is None
        conn = conn or self.connect()
        if body is not None and not isinstance(body, bytes):
            body = json.dumps(body).encode()
        conn.request(method, path, body=body, headers=self.headers(headers))
        response = conn.getresponse()
        data = response.read()
        if own:
            conn.close()
        return response, data

    def rpc(self, msg, **kw):
        response, data = self.do(body=msg, **kw)
        return json.loads(data)

    def stop(self):
        start = time.time()
        self.proc.stdin.close()
        out = self.proc.stdout.read()
        code = self.proc.wait(timeout=10)
        return code == 0 and b"stopped" in out, time.time() - start


def events(data):
    out = []
    for block in data.decode().split("\n\n"):
        if block:
            lines = block.split("\n")
            assert lines[0] == "event: message" and lines[1].startswith("data: "), block
            out.append(json.loads(lines[1][6:]))
    return out


def raw_status(port, data):
    sock = socket.create_connection(("127.0.0.1", port), timeout=5)
    sock.sendall(data)
    reply = sock.recv(200)
    sock.close()
    return reply.split(b"\r\n")[0]


def test_http(binary):
    s = Http(binary, TOKEN)
    response, data = s.do(body=request(1, "initialize", {"protocolVersion": "2025-06-18"}))
    session = response.getheader("Mcp-Session-Id") or ""
    check("http initialize", response.status == 200 and response.getheader("Content-Type") == "application/json"
          and json.loads(data)["result"]["serverInfo"]["name"] == "selftest", data)
    check("http session id issued", len(session) == 32 and all(c in "0123456789abcdef" for c in session), session)

    response, data = s.do(body={"jsonrpc": "2.0", "method": "notifications/initialized"})
    check("http notification -> 202", response.status == 202 and data == b"", (response.status, data))
    response, data = s.do(body={"jsonrpc": "2.0", "id": 3, "result": {}})
    check("http client response -> 202", response.status == 202)
    check("http any session id accepted", s.rpc(request(2, "ping"), headers={"Mcp-Session-Id": "bogus"})["id"] == 2)

    for name, auth in (("missing", None), ("wrong", "Bearer nope"), ("prefix", "Bearer " + TOKEN[:-1]),
                       ("longer", "Bearer " + TOKEN + "x"), ("basic", "Basic " + TOKEN)):
        response, data = s.do(body=request(1, "ping"), headers={"Authorization": auth})
        check("http token %s -> 401" % name,
              response.status == 401 and response.getheader("WWW-Authenticate") == "Bearer", response.status)
    response, data = s.do(body=b"x" * (3 * 1024 * 1024), headers={"Authorization": None})
    check("http large unauthorized body -> 401", response.status == 401, response.status)

    for origin in ("http://evil.example", "http://localhost.evil.example", "http://127.0.0.1.nip.io",
                   "http://localhost:80@evil.example", "null", "file://", "http://localhost:abc"):
        response, data = s.do(body=request(1, "ping"), headers={"Origin": origin})
        check("http Origin %s -> 403" % origin, response.status == 403, response.status)
    for origin in ("http://localhost", "http://localhost:5173", "https://127.0.0.1:8443", "http://[::1]:3000"):
        response, data = s.do(body=request(1, "ping"), headers={"Origin": origin})
        check("http Origin %s accepted" % origin, response.status == 200, response.status)

    response, data = s.do("GET")
    check("http GET -> 405", response.status == 405 and response.getheader("Allow") == "POST", response.status)
    check("http PUT -> 405", s.do("PUT", body=b"{}")[0].status == 405)
    check("http DELETE -> 200", s.do("DELETE")[0].status == 200)
    check("http OPTIONS -> 204", s.do("OPTIONS", headers={"Authorization": None})[0].status == 204)
    check("http unknown path -> 404", s.do(body=request(1, "ping"), path="/nope")[0].status == 404)
    response, data = s.do(body=b"{oops")
    check("http parse error", response.status == 400 and json.loads(data)["error"]["code"] == -32700, data)
    response, data = s.do(body=request(1, "ping"), headers={"MCP-Protocol-Version": "1900-01-01"})
    check("http bad protocol version -> 400", response.status == 400)
    check("http unknown tool", s.rpc(tool(1, "nope"))["error"]["code"] == -32602)

    r = s.rpc([request(1, "ping"), {"jsonrpc": "2.0", "method": "x"}, tool(2, "echo", {"text": "t"})])
    check("http batch", [x["id"] for x in r] == [1, 2], r)
    response, data = s.do(body=[{"jsonrpc": "2.0", "method": "x"}])
    check("http notification batch -> 202", response.status == 202)

    conn = s.connect()
    s.do(body=request(1, "ping"), conn=conn)
    first = conn.sock
    s.do(body={"jsonrpc": "2.0", "method": "x"}, conn=conn)
    s.do("GET", conn=conn)
    response, data = s.do(body=request(2, "ping"), conn=conn)
    check("http keep-alive", conn.sock is first and first is not None and json.loads(data)["id"] == 2)

    response, data = s.do(body=tool(5, "slow", {"steps": 4, "step_ms": 20}, token="tk"), conn=conn)
    check("http SSE headers", response.getheader("Content-Type") == "text/event-stream"
          and response.getheader("Transfer-Encoding") == "chunked")
    ev = events(data)
    check("http SSE progress then response",
          [e["params"]["progress"] for e in ev[:-1]] == [25, 50, 75, 100] and ev[-1]["id"] == 5
          and ev[-1]["result"]["isError"] is False, ev)
    check("http keep-alive after SSE", s.rpc(request(6, "ping"), conn=conn)["id"] == 6 and conn.sock is first)
    conn.close()

    response, data = s.do(body=tool(7, "slow", {"steps": 2, "step_ms": 10}, token=1), headers={"Accept": "application/json"})
    check("http no SSE without Accept", response.getheader("Content-Type") == "application/json"
          and json.loads(data)["id"] == 7)

    # SSE events arrive while the tool is still running.
    conn = s.connect()
    conn.request("POST", "/mcp", json.dumps(tool(8, "slow", {"steps": 3, "step_ms": 400}, token=2)), s.headers())
    start = time.time()
    response = conn.getresponse()
    response.readline()
    response.readline()
    check("http SSE is streamed", time.time() - start < 0.6, time.time() - start)
    response.read()
    conn.close()

    # A slow call does not block other clients, and can be cancelled.
    headers = {"Mcp-Session-Id": session}
    result = {}
    thread = threading.Thread(target=lambda: result.update(
        s.rpc(tool("long", "slow", {"steps": 300, "step_ms": 20}), headers=headers)))
    thread.start()
    time.sleep(0.2)
    start = time.time()
    r = s.rpc(request(9, "ping"), headers=headers)
    check("http ping during slow call", r["id"] == 9 and time.time() - start < 1 and thread.is_alive())
    s.do(body=cancel("long"), headers={"Mcp-Session-Id": "someone-else"})
    time.sleep(0.2)
    check("http other session cannot cancel", thread.is_alive())
    response, data = s.do(body=cancel("long"), headers=headers)
    thread.join(timeout=2)
    check("http cancellation", response.status == 202 and not thread.is_alive()
          and result.get("result", {}).get("isError") is True, result)

    response, data = s.do(body=request(1, "ping"), headers={"Expect": "100-continue"})
    check("http Expect 100-continue", response.status == 200 and json.loads(data)["id"] == 1)

    check("http malformed request -> 400", b" 400 " in raw_status(s.port, b"garbage\r\n\r\n"))
    status = raw_status(s.port, ("POST /mcp HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer %s\r\nContent-Length: %d\r\n\r\n"
                                 % (TOKEN, 65 * 1024 * 1024)).encode())
    check("http body limit -> 413", b" 413 " in status, status)

    # Shutdown with an idle connection, a half sent request and a running tool.
    idle = socket.create_connection(("127.0.0.1", s.port))
    half = socket.create_connection(("127.0.0.1", s.port))
    half.sendall(b"POST /mcp HTTP/1.1\r\nHost:")
    busy = s.connect()
    busy.request("POST", "/mcp", json.dumps(tool(1, "slow", {"steps": 3000, "step_ms": 20}, token=1)), s.headers())
    busy.getresponse().readline()
    ok, seconds = s.stop()
    check("http stop with open connections", ok and seconds < 2, (ok, seconds))
    for c in (idle, half, busy):
        c.close()

    s = Http(binary)
    check("http no token configured", s.rpc(request(1, "ping"))["id"] == 1)
    response, data = s.do(body=request(1, "ping"), headers={"Origin": "http://evil.example"})
    check("http Origin checked without token", response.status == 403)
    check("http clean exit", s.stop()[0])


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    binary = sys.argv[1]
    for test in (test_stdio, test_http):
        try:
            test(binary)
        except Exception as e:  # report and go on with the other transport
            check(test.__name__ + " raised", False, repr(e))
    print("%d failure(s)" % len(failures))
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
