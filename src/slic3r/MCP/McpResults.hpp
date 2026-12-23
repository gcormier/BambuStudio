#ifndef slic3r_MCP_McpResults_hpp_
#define slic3r_MCP_McpResults_hpp_

// JSON result builders shared by the GUI and the headless MCP tool sets, so
// that both modes answer with the same vocabulary. No locking: callers own
// the model, the plates and the preset bundle while calling.

#include <string>
#include <vector>

#include "McpServer.hpp"

#include "libslic3r/Point.hpp"

namespace Slic3r {

class Model;
class PresetBundle;

namespace GUI {
class PartPlate;
class PartPlateList;
} // namespace GUI

namespace MCP {

double      round3(double v);
json        vec3_to_json(const Vec3d &v);
// "1h 39m 20s"
std::string format_duration(double seconds);

// {"level": "info"|"warning"|"error", "message": ..., "code": ...}; code only when not empty.
json warning_json(const std::string &level, const std::string &message, const std::string &code = {});
// Turns plain strings of a warning array into warning objects ("[critical] " prefix gives level error).
json warnings_to_objects(const json &warnings);

// One object: id (0-based index), name, printable, filament, instances[] with plate (1-based or null),
// position relative to the plate origin, bounding_box, rotation_deg, scale, size. details adds
// triangles, input_file, settings and volumes[]; otherwise overridden_settings lists the override keys.
json object_to_json(const Model &model, GUI::PartPlateList &plates, int index, bool details);
json objects_to_json(const Model &model, GUI::PartPlateList &plates, bool details);

// One plate: plate (1-based), name, current, locked, objects[{id, instance, name}], filaments (slots used,
// 1-based), bed_type, print_sequence, has_printable_objects, sliced (plus ready_to_print when sliced).
// filaments: slots used by the plate, computed by the caller.
json plate_to_json(const Model &model, GUI::PartPlateList &plates, int index, const std::vector<int> &filaments);

// Slice result of a plate: sliced, print_time(_seconds), prepare_time_seconds, layer_count,
// filament_changes, total_weight_g, total_filament_m, total_cost, filaments[], filament_map,
// warnings[] (objects, extra_warnings first) and ready_to_print.
json plate_slice_result_to_json(GUI::PartPlateList &plates, int index, const PresetBundle &bundle, const json &extra_warnings = json::array());

} // namespace MCP
} // namespace Slic3r

#endif // slic3r_MCP_McpResults_hpp_
