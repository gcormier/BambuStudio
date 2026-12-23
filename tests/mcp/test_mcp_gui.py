#!/usr/bin/env python3
"""End-to-end test of the MCP server built in the Bambu Studio GUI.

Start Bambu Studio with the server enabled (Preferences, Other, MCP Server, or the
environment variables BAMBU_STUDIO_MCP=1 BAMBU_STUDIO_MCP_PORT=13619 BAMBU_STUDIO_MCP_TOKEN=...),
then run:

    test_mcp_gui.py <url, e.g. http://127.0.0.1:13619/mcp> [token] [output directory]

WARNING: the test replaces the project open in that Bambu Studio window without saving it.
Python standard library only. Exits with a non-zero status when a check fails.
"""
import os
import sys
import tempfile
import urllib.error

from mcp_test_common import Checker, HttpClient, run_workflow

PRINTER_TOOLS = [
    "list_printers", "select_printer", "connect_lan_printer", "get_printer_status", "get_ams", "send_print", "send_to_printer_storage",
    "pause_print", "resume_print", "stop_print", "skip_objects", "set_temperature", "set_fan", "set_print_speed", "set_light", "home_axes",
    "move_axis", "extrude", "send_gcode", "ams_change_filament", "ams_set_filament", "ams_refresh", "refresh_printer_status",
    "printer_error_action", "camera_control", "start_calibration", "publish_json",
]


def test_gui_extras(t, client):
    """Tools that only exist in the GUI server."""
    tools = {tool["name"] for tool in client.request("tools/list")["result"]["tools"]}
    missing = [name for name in PRINTER_TOOLS + ["switch_view", "undo", "redo"] if name not in tools]
    t.check(not missing, "GUI only tools are listed", missing)

    from mcp_test_common import CUBE
    t.ok(client.call("new_project"), "gui: new_project")
    t.ok(client.call("add_models", {"paths": [CUBE]}), "gui: add a model")
    t.ok(client.call("switch_view", {"view": "prepare"}), "gui: switch_view prepare")
    r = client.call("duplicate_object", {"object": 0, "count": 2})
    t.check(not r.is_error and len(r.get("added", [])) == 2, "gui: duplicate_object adds two copies", r.text)
    r = client.call("undo")
    t.check(not r.is_error and len(r.get("objects", [])) < 3, "gui: undo removes the copies", r.text)
    r = client.call("redo")
    t.check(not r.is_error and len(r.get("objects", [])) == 3, "gui: redo brings them back", r.text)
    t.ok(client.call("switch_view", {"view": "preview"}), "gui: switch_view preview")
    t.ok(client.call("switch_view", {"view": "prepare"}), "gui: switch_view back to prepare")
    t.ok(client.call("new_project"), "gui: new_project again")

    # Printer tools: with no network plugin or no printer they must fail cleanly, never hang or crash.
    r = client.call("list_printers")
    t.check(not r.is_error and isinstance(r.get("printers"), list), "gui: list_printers", r.text)
    have_printer = bool(r.get("printers"))
    if not have_printer:
        for name, args in (("get_printer_status", {}), ("get_ams", {}), ("send_print", {"plate": 1}), ("pause_print", {}),
                           ("set_temperature", {"target": "bed", "value": 0}), ("send_gcode", {"gcode": "M105"})):
            r = client.call(name, args)
            t.err(r, "gui: %s fails cleanly without a printer" % name)
    else:
        print("NOTE  printers are available, the read only printer tools are called on the selected printer")
        r = client.call("get_printer_status")
        t.check(isinstance(r.text, str), "gui: get_printer_status answers", r.text)
    r = client.call("get_status")
    t.ok(r, "gui: the application still answers after the printer tool calls")


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    url = sys.argv[1]
    token = sys.argv[2] if len(sys.argv) > 2 and sys.argv[2] else None
    out_dir = os.path.abspath(sys.argv[3]) if len(sys.argv) > 3 else tempfile.mkdtemp(prefix="bambu_mcp_gui_")
    os.makedirs(out_dir, exist_ok=True)
    t = Checker()
    client = HttpClient(url, token)
    try:
        run_workflow(t, client, "gui", out_dir)
        test_gui_extras(t, client)
    except urllib.error.HTTPError as e:
        t.check(False, "the server accepts the requests (check the token)", "HTTP %d" % e.code)
    except Exception as e:
        t.check(False, "GUI workflow ran to the end", repr(e))
    if token:
        try:
            HttpClient(url, None).initialize()
            t.check(False, "a request without the token is rejected")
        except urllib.error.HTTPError as e:
            t.check(e.code == 401, "a request without the token is rejected with 401", e.code)
    print("\noutput files: " + out_dir)
    return t.summary()


if __name__ == "__main__":
    sys.exit(main())
