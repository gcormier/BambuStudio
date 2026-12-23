#!/usr/bin/env python3
"""End-to-end test of the headless MCP server: bambu-studio --mcp (stdio) and --mcp-port (HTTP).

Usage: test_mcp_headless.py <path to the bambu-studio binary> [output directory]
Python standard library only. Exits with a non-zero status when a check fails.
"""
import os
import subprocess
import sys
import tempfile
import time
import urllib.error

from mcp_test_common import BENCHY, Checker, HttpClient, StdioClient, run_workflow


def test_cancel(t, binary, out_dir):
    """Cancels a long slice with notifications/cancelled and slices again."""
    client = StdioClient([binary, "--mcp"], os.path.join(out_dir, "headless_cancel_stderr.log"))
    client.initialize()
    t.ok(client.call("add_models", {"paths": [BENCHY]}), "cancel: add a model")
    t.ok(client.call("transform_object", {"object": 0, "scale": 3}), "cancel: scale it up")
    t.ok(client.call("set_settings", {"target": "process", "values": {"layer_height": 0.08}}), "cancel: thin layers")
    client.next_id += 1
    slice_id = client.next_id
    client.send({"jsonrpc": "2.0", "id": slice_id, "method": "tools/call",
                 "params": {"name": "slice", "arguments": {}, "_meta": {"progressToken": "p"}}})
    time.sleep(3)
    started = time.time()
    client.notify("notifications/cancelled", {"requestId": slice_id, "reason": "test"})
    response = client.read_response(slice_id)
    t.check(response.get("result", {}).get("isError") is True and time.time() - started < 30, "cancel: the slice call ends with a tool error", response)
    t.check(any(n.get("method") == "notifications/progress" for n in client.notifications), "cancel: progress notifications were sent over stdio")
    status = client.call("get_slice_status")
    t.check(status.get("slicing") is False, "cancel: nothing is slicing afterwards", status.text)
    t.ok(client.call("set_settings", {"target": "process", "values": {"layer_height": 0.28}}), "cancel: settings can be changed again")
    t.ok(client.call("transform_object", {"object": 0, "scale": 0.5}), "cancel: the object can be changed again")
    result = client.call("slice")
    t.check(not result.is_error and result.get("sliced") is True, "cancel: slicing works again", result.text)
    t.check(client.close() == 0, "cancel: the server exits with status 0 on EOF")


def test_http(t, binary, out_dir):
    """--mcp-port with a token: authentication and one tool call."""
    port = 13000 + os.getpid() % 2000
    proc = subprocess.Popen([binary, "--mcp", "--mcp-port", str(port), "--mcp-token", "s3cret"],
                            stderr=open(os.path.join(out_dir, "headless_http_stderr.log"), "w"))
    try:
        url = "http://127.0.0.1:%d/mcp" % port
        client = HttpClient(url, "s3cret")
        deadline = time.time() + 60
        init = None
        while time.time() < deadline and init is None:
            try:
                init = client.initialize()
            except (urllib.error.URLError, ConnectionError):
                time.sleep(0.5)
        t.check(init is not None and init["result"]["serverInfo"]["name"] == "bambu-studio", "http: initialize with the token")
        for label, token in (("without a token", None), ("with a wrong token", "nope")):
            try:
                HttpClient(url, token).initialize()
                t.check(False, "http: request " + label + " is rejected")
            except urllib.error.HTTPError as e:
                t.check(e.code == 401, "http: request " + label + " is rejected with 401", e.code)
        status = client.call("get_status")
        t.check(not status.is_error and status.get("mode") == "headless", "http: get_status", status.text)
    finally:
        proc.terminate()
        t.check(proc.wait(60) is not None, "http: the server stops on SIGTERM")


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    binary = os.path.abspath(sys.argv[1])
    out_dir = os.path.abspath(sys.argv[2]) if len(sys.argv) > 2 else tempfile.mkdtemp(prefix="bambu_mcp_headless_")
    os.makedirs(out_dir, exist_ok=True)
    t = Checker()

    client = StdioClient([binary, "--mcp"], os.path.join(out_dir, "headless_stderr.log"))
    try:
        run_workflow(t, client, "headless", out_dir)
        status = client.call("get_status")
        t.check("printer_tools" in status.data, "headless get_status explains that printer tools need the GUI")
        t.check(any(n.get("method") == "notifications/progress" for n in client.notifications), "progress notifications were sent while slicing")
        t.check(client.lines > 50, "every stdout line was valid JSON-RPC (%d lines)" % client.lines)
        t.check(client.close() == 0, "the server exits with status 0 on EOF")
    except Exception as e:  # a crash or protocol corruption
        t.check(False, "headless workflow ran to the end", repr(e))
        client.proc.kill()

    test_cancel(t, binary, out_dir)
    test_http(t, binary, out_dir)
    print("\noutput files: " + out_dir)
    return t.summary()


if __name__ == "__main__":
    sys.exit(main())
