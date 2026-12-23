# Bambu Studio MCP server

Bambu Studio includes a built-in [Model Context Protocol](https://modelcontextprotocol.io) server, so
AI agents (Claude and any other MCP client) can load models, change settings, slice, export and drive
printers.

There are two modes. Both expose the same tool vocabulary, so one agent prompt works against either.

| Mode | How to start | Transport | What it controls |
|---|---|---|---|
| GUI | Preferences, "Other" tab, "MCP Server", tick "Enable MCP server" | Streamable HTTP on `http://127.0.0.1:13619/mcp` | The running Bambu Studio window. Every change is visible live. Includes printer control. |
| Headless | `bambu-studio --mcp` | stdio (default), or HTTP with `--mcp-port N` | An in-memory project with no window. No printer control. |

## GUI mode

1. Open Preferences, go to the "Other" tab, and tick "Enable MCP server".
2. Copy the access token shown below the checkbox (generated on first enable; "Regenerate" makes a new one).
3. Point your MCP client at the URL shown there, sending the token as a bearer token.

The server is off by default, binds to `127.0.0.1` only, requires `Authorization: Bearer <token>`, and
rejects requests carrying a non-localhost `Origin` header.

Example client configuration (Claude Code):

```bash
claude mcp add --transport http bambu-studio http://127.0.0.1:13619/mcp --header "Authorization: Bearer <token>"
```

For automation and testing, the server can also be forced on with environment variables, without
touching the preferences:

| Variable | Meaning |
|---|---|
| `BAMBU_STUDIO_MCP=1` | Start the server at launch |
| `BAMBU_STUDIO_MCP_PORT` | Port (default: the preference value, 13619) |
| `BAMBU_STUDIO_MCP_TOKEN` | Token. Set but empty disables authentication |

While a tool call runs, modal dialogs that Bambu Studio would normally show are suppressed and
reported back to the agent in a `suppressed_dialogs` field of the tool result.

## Headless mode

```bash
bambu-studio --mcp
```

speaks MCP over stdin/stdout (newline delimited JSON-RPC). All logging goes to stderr.

```bash
bambu-studio --mcp --mcp-port 13620 --mcp-token mysecret
```

serves streamable HTTP on `127.0.0.1:13620/mcp` instead.

Example client configuration (Claude Code, stdio):

```bash
claude mcp add bambu-studio -- /path/to/bambu-studio --mcp
```

Headless mode loads the system presets of every vendor from the `resources/profiles` directory. If the
Bambu Studio data directory of the current user exists (or `--datadir` is given), user presets are
available too and `save_preset` writes there.

## Conventions

- Objects are addressed by 0-based id or by exact name. Ids can change after deleting objects.
- Plates and filament slots are numbered from 1.
- Lengths are millimetres, angles degrees, temperatures degrees Celsius.
- File arguments are paths on the machine running Bambu Studio.
- Setting keys are the same keys used in preset files (`layer_height`, `sparse_infill_density`, ...).
  Use `search_settings` and `describe_settings` to discover them, with types, ranges and enum values.
- Tool errors come back as a normal tool result with `isError: true` and a message meant for the model.

## Typical workflow

1. `list_presets` and `select_preset` for the printer, the process and the filament (or `set_filaments`
   for several materials and colours).
2. `add_models` (STL, STEP, OBJ, 3MF...) or `open_project`.
3. `search_settings`, `set_settings`, `set_object_settings` to tune.
4. `arrange`, optionally `auto_orient`.
5. `slice`, then read the time and filament estimates from the result.
6. `export_3mf` (sliced `.gcode.3mf` for Bambu printers) or `export_gcode`, or in GUI mode `send_print`.

## Tools

| Tool | Headless | Purpose |
|---|---|---|
| `get_status` | yes | Overview of the session: version, project, presets, plates |
| `new_project` | yes | Start an empty project |
| `open_project` | yes | Open a .3mf project |
| `save_project` | yes | Save the project as .3mf |
| `add_models` | yes | Import model files into the project |
| `list_objects` | yes | Objects with placement, size and overrides |
| `delete_objects` | yes | Delete objects |
| `duplicate_object` | yes | Copy an object |
| `transform_object` | yes | Move, rotate, scale, mirror |
| `set_object_properties` | yes | Rename, printable flag |
| `set_object_settings` | yes | Per object or per part setting overrides |
| `set_object_filament` | yes | Filament slot of an object or part |
| `auto_orient` | yes | Best printable orientation |
| `list_plates`, `add_plate`, `delete_plate`, `select_plate` | yes | Plate management |
| `set_plate_properties` | yes | Plate name, lock, bed type |
| `move_object_to_plate` | yes | Move an object to another plate |
| `arrange` | yes | Auto arrange one plate or all |
| `list_presets` | yes | Printer, process or filament presets |
| `get_current_presets` | yes | Selected presets and modified settings |
| `select_preset` | yes | Select a printer, process or filament preset |
| `set_filaments` | yes | Define the project filament slots (preset and colour) |
| `save_preset` | yes | Save modified settings as a user preset |
| `search_settings`, `describe_settings` | yes | Discover settings and their metadata |
| `get_settings`, `set_settings`, `reset_settings` | yes | Read, change, revert settings |
| `set_bed_type` | yes | Project wide build plate type |
| `validate` | yes | Check a plate can be sliced |
| `slice` | yes | Slice a plate or all plates (blocking with progress, or `wait=false`) |
| `get_slice_status`, `cancel_slice` | yes | Follow or stop a slice |
| `get_slice_result` | yes | Print time, filament usage, cost, warnings |
| `export_gcode` | yes | Plain .gcode of a sliced plate |
| `export_3mf` | yes | Sliced .gcode.3mf or project 3mf |
| `get_plate_thumbnail` | yes | PNG picture of the build plate and its objects |
| `import_preset_file`, `export_settings` | headless only | Import preset files, export settings to JSON |
| `switch_view`, `undo`, `redo` | GUI only | Window tab and undo stack |
| `list_printers`, `select_printer`, `connect_lan_printer` | GUI only | Discover and connect printers |
| `get_printer_status`, `get_ams`, `refresh_printer_status` | GUI only | Live printer and AMS state |
| `send_print`, `send_to_printer_storage` | GUI only | Send a sliced plate and start printing, or upload only |
| `pause_print`, `resume_print`, `stop_print`, `skip_objects` | GUI only | Control the running print |
| `set_temperature`, `set_fan`, `set_print_speed`, `set_light` | GUI only | Heaters, fans, speed profile, chamber light |
| `home_axes`, `move_axis`, `extrude`, `send_gcode` | GUI only | Motion and raw G-code |
| `ams_change_filament`, `ams_set_filament`, `ams_refresh` | GUI only | AMS load, unload, slot info, RFID |
| `printer_error_action`, `camera_control`, `start_calibration` | GUI only | Errors and HMS prompts, camera, calibration |
| `publish_json` | GUI only | Raw MQTT command escape hatch |

Printer tools need the Bambu network plugin (and a login for cloud printers). Without it they return a
clear error instead of failing silently.

Every tool carries MCP annotations (`readOnlyHint`, `destructiveHint`, `openWorldHint`), so a gateway or
client can allow or deny tools individually. All tools are exposed; permissioning is left to the client.

## Protocol details

- MCP revisions 2025-06-18, 2025-03-26 and 2024-11-05.
- HTTP: `POST /mcp` with a JSON-RPC body returns `application/json`. When a `tools/call` carries a
  progress token and the client accepts `text/event-stream`, the response is an SSE stream with
  progress notifications followed by the result.
- Long calls (`slice`, `send_print`) report progress and honour `notifications/cancelled`.

## Source layout

| File | Content |
|---|---|
| `src/slic3r/MCP/McpServer.*` | Protocol core, tool registry, schema and argument helpers |
| `src/slic3r/MCP/McpStdio.cpp`, `McpHttp.cpp` | Transports |
| `src/slic3r/MCP/McpSettings.*` | Shared settings metadata, value conversion, preset listing |
| `src/slic3r/MCP/McpGui.*` | GUI service and the project, preset, slicing tools |
| `src/slic3r/MCP/McpGuiPrinter.cpp` | Printer tools |
| `src/slic3r/MCP/McpHeadless.*` | Headless session and tools |
| `tests/mcp/` | Protocol self test and end-to-end test scripts |
