"""Shared helpers for the Bambu Studio MCP end-to-end tests (Python standard library only).

Two tiny MCP clients (stdio and streamable HTTP) and the workflow that both the
headless server (bambu-studio --mcp) and the server built in the GUI must pass.
"""
import base64
import json
import os
import struct
import subprocess
import sys
import time
import urllib.error
import urllib.request
import zipfile
import zlib

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CUBE = os.path.join(REPO, "tests", "data", "20mm_cube.obj")
BAMBU_CUBE = os.path.join(REPO, "resources", "model", "Bambu_Cube.stl")
BENCHY = os.path.join(REPO, "resources", "model", "3DBenchy.stl")

PRINTER = "Bambu Lab X1 Carbon 0.4 nozzle"
PROCESS = "0.20mm Standard @BBL X1C"
FILAMENT_1 = "Bambu PLA Basic @BBL X1C"
FILAMENT_2 = "Bambu PETG Basic @BBL X1C"

INIT_PARAMS = {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "bambu-mcp-test", "version": "1"}}


def png_rows(data):
    """Rows of an 8 bit RGBA PNG, 4 bytes per pixel."""
    pos, idat, width = 8, b"", 0
    while pos < len(data):
        size, kind = struct.unpack(">I4s", data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + size]
        if kind == b"IHDR":
            width, _, depth, color = struct.unpack(">IIBB", body[:10])
            if (depth, color) != (8, 6):
                raise ValueError("not an 8 bit RGBA PNG")
        elif kind == b"IDAT":
            idat += body
        pos += 12 + size
    raw, stride, rows = zlib.decompress(idat), width * 4, []
    prev = bytearray(stride)
    for start in range(0, len(raw), stride + 1):
        mode, line = raw[start], bytearray(raw[start + 1:start + 1 + stride])
        for i in range(stride):
            a, b, c = (line[i - 4] if i >= 4 else 0), prev[i], (prev[i - 4] if i >= 4 else 0)
            if mode == 1:
                line[i] = (line[i] + a) & 255
            elif mode == 2:
                line[i] = (line[i] + b) & 255
            elif mode == 3:
                line[i] = (line[i] + (a + b) // 2) & 255
            elif mode == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[i] = (line[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        rows.append(line)
        prev = line
    return rows


class ToolFailure(Exception):
    pass


class Result:
    """Outcome of a tools/call."""

    def __init__(self, raw):
        self.raw = raw
        res = raw.get("result", {})
        self.is_error = bool(res.get("isError")) or "error" in raw
        self.content = res.get("content", [])
        self.data = res.get("structuredContent", {})
        self.text = self.content[0].get("text", "") if self.content else json.dumps(raw.get("error", ""))

    def __getitem__(self, key):
        return self.data[key]

    def get(self, key, default=None):
        return self.data.get(key, default)


class StdioClient:
    """MCP over stdio. Every line the server prints on stdout must be JSON."""

    def __init__(self, command, stderr_path=None):
        self.stderr = open(stderr_path, "w") if stderr_path else subprocess.DEVNULL
        self.proc = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=self.stderr)
        self.next_id = 0
        self.notifications = []
        self.lines = 0

    def send(self, message):
        self.proc.stdin.write((json.dumps(message) + "\n").encode())
        self.proc.stdin.flush()

    def read_response(self, request_id):
        while True:
            line = self.proc.stdout.readline()
            if not line:
                raise RuntimeError("the server closed stdout (it probably crashed)")
            self.lines += 1
            message = json.loads(line)  # raises when stdout is polluted by logs
            if message.get("id") == request_id and "method" not in message:
                return message
            self.notifications.append(message)

    def request(self, method, params=None):
        self.next_id += 1
        message = {"jsonrpc": "2.0", "id": self.next_id, "method": method}
        if params is not None:
            message["params"] = params
        self.send(message)
        return self.read_response(self.next_id)

    def notify(self, method, params=None):
        message = {"jsonrpc": "2.0", "method": method}
        if params is not None:
            message["params"] = params
        self.send(message)

    def initialize(self):
        response = self.request("initialize", INIT_PARAMS)
        self.notify("notifications/initialized")
        return response

    def call(self, name, arguments=None, meta=None):
        params = {"name": name, "arguments": arguments or {}}
        if meta:
            params["_meta"] = meta
        return Result(self.request("tools/call", params))

    def close(self, timeout=120):
        self.proc.stdin.close()
        return self.proc.wait(timeout=timeout)


class HttpClient:
    """MCP over streamable HTTP (plain JSON responses)."""

    def __init__(self, url, token=None):
        self.url = url
        self.token = token
        self.next_id = 0

    def post(self, message, timeout=3600):
        headers = {"Content-Type": "application/json", "Accept": "application/json"}
        if self.token:
            headers["Authorization"] = "Bearer " + self.token
        request = urllib.request.Request(self.url, json.dumps(message).encode(), headers)
        with urllib.request.urlopen(request, timeout=timeout) as response:
            body = response.read()
        return json.loads(body) if body else None

    def request(self, method, params=None):
        self.next_id += 1
        message = {"jsonrpc": "2.0", "id": self.next_id, "method": method}
        if params is not None:
            message["params"] = params
        return self.post(message)

    def notify(self, method, params=None):
        message = {"jsonrpc": "2.0", "method": method}
        if params is not None:
            message["params"] = params
        self.post(message)

    def initialize(self):
        response = self.request("initialize", INIT_PARAMS)
        self.notify("notifications/initialized")
        return response

    def call(self, name, arguments=None, meta=None):
        params = {"name": name, "arguments": arguments or {}}
        if meta:
            params["_meta"] = meta
        return Result(self.request("tools/call", params))


class Checker:
    def __init__(self):
        self.passed = 0
        self.failed = []

    def check(self, condition, label, detail=""):
        if condition:
            self.passed += 1
            print("PASS  " + label)
        else:
            self.failed.append(label)
            print("FAIL  " + label + (("  -> " + str(detail)[:400]) if detail != "" else ""))
        return bool(condition)

    def ok(self, result, label):
        """The tool call succeeded."""
        return self.check(not result.is_error, label, result.text)

    def err(self, result, label, contains=None):
        """The tool call failed the expected way (a tool error, not a crash)."""
        good = result.is_error and (contains is None or contains.lower() in result.text.lower())
        return self.check(good, label, result.text)

    def summary(self):
        print("\n%d checks passed, %d failed" % (self.passed, len(self.failed)))
        for label in self.failed:
            print("  failed: " + label)
        return 1 if self.failed else 0


COMMON_TOOLS = [
    "get_status", "new_project", "open_project", "save_project", "add_models", "list_objects", "delete_objects", "duplicate_object",
    "transform_object", "set_object_properties", "set_object_settings", "set_object_filament", "auto_orient", "list_plates", "add_plate",
    "delete_plate", "select_plate", "set_plate_properties", "move_object_to_plate", "arrange", "list_presets", "get_current_presets",
    "select_preset", "set_filaments", "save_preset", "search_settings", "describe_settings", "get_settings", "set_settings",
    "reset_settings", "set_bed_type", "validate", "slice", "get_slice_status", "cancel_slice", "get_slice_result", "export_gcode",
    "export_3mf", "get_plate_thumbnail",
]


def check_slice_result(t, result, label):
    """Fields every slice result of a sliced plate must carry, in both modes."""
    ok = (result.get("sliced") is True and result.get("print_time_seconds", 0) > 0 and isinstance(result.get("print_time"), str)
          and result.get("layer_count", 0) > 0 and result.get("total_weight_g", 0) > 0 and result.get("total_filament_m", 0) > 0
          and "filament_changes" in result and "ready_to_print" in result and isinstance(result.get("warnings"), list))
    filaments = result.get("filaments", [])
    ok = ok and len(filaments) > 0 and all(
        f.get("slot", 0) >= 1 and f.get("used_g", 0) > 0 and f.get("used_m", 0) > 0 and f.get("type") and f.get("color") and f.get("preset")
        for f in filaments)
    ok = ok and all(isinstance(w, dict) and w.get("level") in ("info", "warning", "error") and w.get("message") for w in result["warnings"])
    return t.check(ok, label, json.dumps(result)[:400])


def run_workflow(t, client, mode, out_dir):
    """The scenario shared by the headless and the GUI server. mode is "headless" or "gui"."""
    os.makedirs(out_dir, exist_ok=True)

    init = client.initialize()
    t.check(init.get("result", {}).get("serverInfo", {}).get("name") == "bambu-studio", "initialize returns serverInfo", init)
    t.check(init["result"].get("protocolVersion") == "2025-06-18", "protocol version negotiated")
    tools = {tool["name"]: tool for tool in client.request("tools/list")["result"]["tools"]}
    missing = [name for name in COMMON_TOOLS if name not in tools]
    t.check(not missing, "all common tools are listed (%d tools)" % len(tools), missing)
    t.check(all(tool.get("description") and tool["inputSchema"].get("type") == "object" for tool in tools.values()), "tools have descriptions and schemas")
    t.check("id" in client.request("ping"), "ping")
    unknown = client.request("tools/call", {"name": "no_such_tool", "arguments": {}})
    t.check("error" in unknown, "unknown tool is a JSON-RPC error", unknown)

    status = client.call("get_status")
    t.ok(status, "get_status")
    t.check(status.get("mode") == mode, "get_status reports mode " + mode, status.data)

    # ---- presets
    r = client.call("new_project")
    t.ok(r, "new_project")
    t.check(r.get("objects") == [] and len(r.get("plates", [])) == 1 and "printer" in r.get("presets", {}), "new_project returns an empty project summary", r.data)
    r = client.call("list_presets", {"type": "printer", "query": "X1 Carbon"})
    t.check(not r.is_error and any(p["name"] == PRINTER for p in r.get("presets", [])), "list_presets finds the printer", r.text)
    r = client.call("select_preset", {"type": "printer", "name": PRINTER})
    t.check(not r.is_error and r["current"]["printer"]["name"] == PRINTER, "select_preset printer", r.text)
    r = client.call("select_preset", {"type": "process", "name": PROCESS})
    t.check(not r.is_error and r["current"]["process"]["name"] == PROCESS, "select_preset process", r.text)
    r = client.call("select_preset", {"type": "printer", "name": "No Such Printer 9000"})
    t.err(r, "select_preset rejects an unknown preset")
    r = client.call("list_presets", {"type": "filament", "compatible_only": True, "query": "PETG"})
    t.check(not r.is_error and any(p["name"] == FILAMENT_2 for p in r.get("presets", [])), "list_presets compatible filaments", r.text)
    r = client.call("set_filaments", {"filaments": [{"preset": FILAMENT_1, "color": "#FF0000"}, {"preset": FILAMENT_2, "color": "#0000FF"}]})
    t.ok(r, "set_filaments with two slots")
    r = client.call("get_current_presets")
    slots = r.get("filaments", [])
    t.check(not r.is_error and [f.get("preset") for f in slots] == [FILAMENT_1, FILAMENT_2] and slots[0].get("color", "").upper().startswith("#FF0000")
            and slots[1].get("slot") == 2, "get_current_presets shows both filaments and colors", r.text)
    r = client.call("set_bed_type", {"bed_type": "Textured PEI Plate"})
    t.check(not r.is_error and r.get("bed_type") == "Textured PEI Plate", "set_bed_type", r.text)

    # ---- settings
    r = client.call("search_settings", {"query": "infill density"})
    t.check(not r.is_error and any(s["key"] == "sparse_infill_density" for s in r.get("settings", [])), "search_settings", r.text)
    r = client.call("describe_settings", {"keys": ["wall_loops", "sparse_infill_pattern"]})
    t.ok(r, "describe_settings")
    r = client.call("set_settings", {"target": "process", "values": {"sparse_infill_density": "25%", "wall_loops": 3, "layer_height": 0.24}})
    t.check(not r.is_error and set(r.get("changed", {})) == {"sparse_infill_density", "wall_loops", "layer_height"}, "set_settings changes three values", r.text)
    r = client.call("set_settings", {"target": "process", "values": {"wall_loops": "banana"}})
    t.err(r, "set_settings rejects a bad value", "wall_loops")
    r = client.call("set_settings", {"target": "process", "values": {"no_such_setting": 1}})
    t.err(r, "set_settings rejects an unknown key")
    r = client.call("get_settings", {"keys": ["wall_loops", "sparse_infill_density", "layer_height"]})
    t.check(not r.is_error and r["settings"] == {"wall_loops": 3, "sparse_infill_density": "25%", "layer_height": 0.24}, "get_settings reads the values back", r.text)
    r = client.call("get_settings", {"modified_only": True})
    t.check(not r.is_error and "wall_loops" in r.get("process", {}), "get_settings modified_only lists the process changes", r.text)
    r = client.call("reset_settings", {"target": "process", "keys": ["wall_loops"]})
    t.check(not r.is_error and "wall_loops" in r.get("reset", []), "reset_settings", r.text)
    r = client.call("get_settings", {"keys": ["wall_loops"]})
    t.check(not r.is_error and r["settings"]["wall_loops"] == 2, "wall_loops is back to the preset value", r.text)
    r = client.call("set_settings", {"target": "filament", "slot": 2, "values": {"nozzle_temperature": 250}})
    t.ok(r, "set_settings on filament slot 2")

    # ---- objects
    r = client.call("add_models", {"paths": ["/nonexistent/model.stl"]})
    t.err(r, "add_models rejects a missing file", "not found")
    r = client.call("add_models", {"paths": [CUBE, BAMBU_CUBE]})
    t.check(not r.is_error and len(r.get("added", [])) == 2, "add_models imports two files", r.text)
    r = client.call("list_objects")
    t.check(not r.is_error and r.get("count") == 2 and r["objects"][0]["instances"][0].get("plate") == 1 and "size" in r["objects"][0]["instances"][0]
            and "bounding_box" in r["objects"][0]["instances"][0], "list_objects shows both objects on plate 1", r.text)
    cube = next(o["id"] for o in r["objects"] if o["name"].startswith("20mm_cube"))
    r = client.call("transform_object", {"object": cube, "scale": 2, "rotate": [0, 0, 45]})
    size = r.get("object", {}).get("instances", [{}])[0].get("size", [0, 0, 0])
    t.check(not r.is_error and abs(size[2] - 40) < 0.01 and abs(size[0] - 56.57) < 0.1, "transform_object scales and rotates", r.text)
    r = client.call("set_object_properties", {"object": cube, "name": "big cube"})
    t.check(not r.is_error and r["object"]["name"] == "big cube", "set_object_properties renames", r.text)
    r = client.call("set_object_filament", {"object": "big cube", "filament": 2})
    t.check(not r.is_error and r["object"]["filament"] == 2, "set_object_filament by object name", r.text)
    r = client.call("set_object_settings", {"object": "big cube", "settings": {"wall_loops": 5}})
    t.check(not r.is_error and r["object"].get("settings", {}).get("wall_loops") == 5, "set_object_settings overrides wall_loops", r.text)
    r = client.call("transform_object", {"object": 99, "scale": 2})
    t.err(r, "transform_object rejects an unknown object id")
    r = client.call("duplicate_object", {"object": "Bambu_Cube.stl", "count": 1})
    t.ok(r, "duplicate_object")
    r = client.call("list_objects", {"details": True})
    t.check(not r.is_error and r.get("count") == 3 and "volumes" in r["objects"][0] and "triangles" in r["objects"][0], "three objects after duplicating (details)", r.text)
    r = client.call("auto_orient", {"objects": ["big cube"]})
    t.ok(r, "auto_orient")

    # ---- plates
    r = client.call("add_plate", {"name": "second"})
    t.check(not r.is_error and r.get("plate") == 2 and r.get("name") == "second", "add_plate", r.text)
    r = client.call("list_objects")
    copy = max(o["id"] for o in r["objects"] if o["name"] != "big cube")
    r = client.call("move_object_to_plate", {"object": copy, "plate": 2})
    t.check(not r.is_error and r["object"]["instances"][0]["plate"] == 2, "move_object_to_plate", r.text)
    r = client.call("set_plate_properties", {"plate": 2, "name": "copies"})
    t.check(not r.is_error and r.get("name") == "copies", "set_plate_properties", r.text)
    r = client.call("list_plates")
    plates = r.get("plates", [])
    t.check(not r.is_error and len(plates) == 2 and len(plates[0]["objects"]) == 2 and len(plates[1]["objects"]) == 1 and len(r.get("plate_size", [])) == 3
            and all("bed_type" in p and "filaments" in p and "sliced" in p for p in plates), "list_plates shows two plates", r.text)
    r = client.call("select_plate", {"plate": 1})
    t.check(not r.is_error and r.get("current") is True, "select_plate", r.text)
    r = client.call("select_plate", {"plate": 9})
    t.err(r, "select_plate rejects an unknown plate")
    r = client.call("arrange", {"plate": 1})
    t.check(not r.is_error and "plates" in r.data and "objects" in r.data, "arrange plate 1", r.text)

    # ---- slicing
    r = client.call("validate", {"plate": 1})
    t.check(not r.is_error and r.get("valid") is True, "validate", r.text)
    r = client.call("slice", {"plate": "all"}, meta={"progressToken": "slice-1"})
    t.check(not r.is_error and len(r.get("plates", [])) == 2, "slice all plates", r.text)
    for plate in r.get("plates", []):
        check_slice_result(t, plate, "slice result of plate %s is complete" % plate.get("plate"))
    two = [p for p in r.get("plates", []) if p.get("plate") == 1]
    t.check(bool(two) and len(two[0].get("filaments", [])) == 2, "plate 1 uses both filaments", two)
    r = client.call("get_slice_result", {"plate": 2})
    check_slice_result(t, r.data, "get_slice_result plate 2")
    r = client.call("get_slice_status")
    t.check(not r.is_error and r.get("slicing") is False, "get_slice_status when idle", r.text)
    r = client.call("list_plates")
    t.check(not r.is_error and all(p["sliced"] for p in r["plates"]), "plates are flagged sliced", r.text)

    # ---- exports
    gcode = os.path.join(out_dir, mode + "_plate1.gcode")
    r = client.call("export_gcode", {"path": gcode, "plate": 1})
    t.check(not r.is_error and r.get("path") == gcode and r.get("size_bytes", 0) > 1000 and os.path.getsize(gcode) == r["size_bytes"], "export_gcode writes the file", r.text)
    if os.path.exists(gcode):
        with open(gcode, "r", errors="replace") as f:
            head = f.read(200000)
        t.check("G1 " in head and "HEADER_BLOCK_START" in head, "exported file is Bambu G-code")
    package = os.path.join(out_dir, mode + "_all.gcode.3mf")
    r = client.call("export_3mf", {"path": package, "plate": "all"})
    t.check(not r.is_error and r.get("path") == package and r.get("sliced") is True and r.get("size_bytes", 0) > 1000, "export_3mf sliced package", r.text)
    if os.path.exists(package):
        names = zipfile.ZipFile(package).namelist()
        t.check("Metadata/plate_1.gcode" in names and "Metadata/plate_2.gcode" in names and "Metadata/slice_info.config" in names,
                "sliced 3mf holds the G-code of both plates", names)
    project = os.path.join(out_dir, mode + "_project.3mf")
    r = client.call("save_project", {"path": project})
    t.check(not r.is_error and r.get("path") == project and os.path.exists(project), "save_project", r.text)
    r = client.call("get_plate_thumbnail", {"plate": 1, "path": os.path.join(out_dir, mode + "_thumb.png")})
    images = [c for c in r.content if c.get("type") == "image"]
    t.check(not r.is_error and len(images) == 1 and images[0].get("mimeType") == "image/png" and images[0]["data"].startswith("iVBOR"),
            "get_plate_thumbnail returns a PNG image", r.text)
    # The plate must be in the picture: almost the whole picture from the top, a line below the objects from the front.
    for view in ("top", "front"):
        r = client.call("get_plate_thumbnail", {"plate": 1, "view": view, "width": 256, "height": 256})
        images = [c for c in r.content if c.get("type") == "image"]
        rows = png_rows(base64.b64decode(images[0]["data"])) if images else [bytearray(4)]
        width = len(rows[0]) // 4
        opaque = [sum(1 for v in row[3::4] if v) for row in rows]
        last = max([i for i, n in enumerate(opaque) if n], default=0)
        shown = sum(opaque) > 0.8 * width * len(rows) if view == "top" else opaque[last] > 0.85 * width
        t.check(shown and max(opaque) < width, "get_plate_thumbnail shows the plate from the " + view, "last row %d: %d of %d pixels" % (last, opaque[last], width))
        # A light gray plate, dark objects must stand out. Pixel near the front left corner of the plate.
        pixel = list(rows[last - 2 if view == "top" else last][4 * (width // 8):][:4])
        t.check(len(pixel) == 4 and min(pixel[:3]) > 150 and max(pixel[:3]) - min(pixel[:3]) < 20, "the plate is light gray from the " + view, pixel)
    r = client.call("export_gcode", {"path": os.path.join(out_dir, "x.gcode"), "plate": 9})
    t.err(r, "export_gcode rejects an unknown plate")

    # ---- a change invalidates the result, asynchronous slicing, project round trip
    r = client.call("set_settings", {"target": "process", "values": {"wall_loops": 4}})
    t.ok(r, "set_settings after slicing")
    r = client.call("get_slice_result", {"plate": 1})
    t.check(not r.is_error and r.get("sliced") is False, "a settings change invalidates the slice result", r.text)
    r = client.call("export_3mf", {"path": os.path.join(out_dir, "stale.gcode.3mf"), "plate": 1})
    t.err(r, "export_3mf refuses a plate that is not sliced")
    r = client.call("slice", {"plate": 1, "wait": False})
    t.check(not r.is_error and r.get("started") is True, "slice with wait=false returns at once", r.text)
    deadline = time.time() + 600
    done = False
    while time.time() < deadline and not done:
        status = client.call("get_slice_status")
        result = client.call("get_slice_result", {"plate": 1})
        done = status.get("slicing") is False and result.get("sliced") is True
        if not done:
            time.sleep(0.5)
    t.check(done, "asynchronous slice finishes")
    r = client.call("cancel_slice")
    t.check(not r.is_error and r.get("cancelled") is False, "cancel_slice with nothing running", r.text)

    r = client.call("delete_objects", {"objects": "all"})
    t.check(not r.is_error and r.get("remaining") == 0, "delete_objects all", r.text)
    r = client.call("open_project", {"path": project})
    t.check(not r.is_error and len(r.get("objects", [])) == 3 and len(r.get("plates", [])) == 2 and r["presets"]["printer"]["name"] == PRINTER
            and len(r["presets"]["filaments"]) == 2 and r["presets"]["filaments"][0]["preset"].startswith(FILAMENT_1)
            # The modified filament of slot 2 may come back as a project preset named after its base.
            and r["presets"]["filaments"][1]["preset"].startswith(FILAMENT_2), "open_project restores objects, plates and presets", r.text)
    r = client.call("get_settings", {"keys": ["sparse_infill_density", "layer_height"]})
    t.check(not r.is_error and r["settings"] == {"sparse_infill_density": "25%", "layer_height": 0.24}, "open_project restores the modified settings", r.text)
    r = client.call("open_project", {"path": "/nonexistent/project.3mf"})
    t.err(r, "open_project rejects a missing file")
    r = client.call("delete_plate", {"plate": 2})
    t.check(not r.is_error and r.get("plate_count") == 1, "delete_plate", r.text)
    r = client.call("new_project")
    t.check(not r.is_error and r.get("objects") == [], "new_project empties the project", r.text)
