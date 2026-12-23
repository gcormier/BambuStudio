#include "McpResults.hpp"

#include <algorithm>
#include <cmath>

#include "McpSettings.hpp"

#include "libslic3r/libslic3r.h"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/ProjectTask.hpp"

#include "slic3r/GUI/PartPlate.hpp"

namespace Slic3r {
namespace MCP {

using GUI::PartPlate;
using GUI::PartPlateList;

double round3(double v) { return std::round(v * 1000.) / 1000.; }

json vec3_to_json(const Vec3d &v) { return json::array({round3(v.x()), round3(v.y()), round3(v.z())}); }

std::string format_duration(double seconds)
{
    const long  s = std::lround(std::max(0., seconds));
    std::string out;
    if (s >= 86400)
        out += std::to_string(s / 86400) + "d ";
    if (s >= 3600)
        out += std::to_string(s / 3600 % 24) + "h ";
    if (s >= 60)
        out += std::to_string(s / 60 % 60) + "m ";
    return out + std::to_string(s % 60) + "s";
}

json warning_json(const std::string &level, const std::string &message, const std::string &code)
{
    json out       = json::object();
    out["level"]   = level;
    out["message"] = message;
    if (!code.empty())
        out["code"] = code;
    return out;
}

json warnings_to_objects(const json &warnings)
{
    json out = json::array();
    if (!warnings.is_array())
        return out;
    static const std::string critical = "[critical] ";
    for (const json &w : warnings) {
        if (w.is_object())
            out.push_back(w);
        else if (w.is_string()) {
            const std::string text = w.get<std::string>();
            if (text.compare(0, critical.size(), critical) == 0)
                out.push_back(warning_json("error", text.substr(critical.size())));
            else
                out.push_back(warning_json("warning", text));
        }
    }
    return out;
}

json object_to_json(const Model &model, PartPlateList &plates, int index, bool details)
{
    const ModelObject *object = model.objects[index];
    json               out    = json::object();
    out["id"]                 = index;
    out["name"]               = object->name;
    out["printable"]          = object->printable;
    out["filament"]           = object->config.has("extruder") ? std::max(1, object->config.extruder()) : 1;
    json instances            = json::array();
    for (int i = 0; i < int(object->instances.size()); ++i) {
        const ModelInstance *instance = object->instances[i];
        const BoundingBoxf3  box      = object->instance_bounding_box(size_t(i));
        const int            plate    = plates.find_instance(index, i);
        json                 item     = json::object();
        item["instance"]              = i;
        if (plate >= 0 && plate < plates.get_plate_count()) {
            const Vec3d origin = plates.get_plate(plate)->get_origin();
            item["plate"]      = plate + 1;
            item["position"]   = vec3_to_json(instance->get_offset() - origin);
            if (box.defined) {
                json jbox            = json::object();
                jbox["min"]          = vec3_to_json(box.min - origin);
                jbox["max"]          = vec3_to_json(box.max - origin);
                item["bounding_box"] = std::move(jbox);
            }
            if (plates.get_plate(plate)->get_obj_and_inst_outside_set().count(std::make_pair(index, i)))
                item["outside_plate_boundary"] = true;
        } else {
            item["plate"]          = nullptr;
            item["position_world"] = vec3_to_json(instance->get_offset());
        }
        item["rotation_deg"] = vec3_to_json(instance->get_rotation() * (180. / PI));
        item["scale"]        = vec3_to_json(instance->get_scaling_factor());
        item["printable"]    = instance->printable;
        if (box.defined)
            item["size"] = vec3_to_json(box.size());
        instances.push_back(std::move(item));
    }
    out["instances"] = std::move(instances);

    auto overrides = [](const ModelConfig &config) {
        std::vector<std::string> keys;
        for (const std::string &key : config.keys())
            if (key != "extruder")
                keys.emplace_back(key);
        return keys;
    };
    const std::vector<std::string> keys = overrides(object->config);
    if (details) {
        out["triangles"]  = object->facets_count();
        out["input_file"] = object->input_file;
        out["settings"]   = keys.empty() ? json::object() : config_to_json(object->config.get(), &keys);
        json volumes      = json::array();
        for (int i = 0; i < int(object->volumes.size()); ++i) {
            const ModelVolume *volume = object->volumes[i];
            json               item   = json::object();
            item["volume"]            = i;
            item["name"]              = volume->name;
            item["type"]              = volume->is_model_part() ? "part" :
                                        volume->is_negative_volume() ? "negative" :
                                        volume->is_modifier() ? "modifier" :
                                        volume->is_support_enforcer() ? "support_enforcer" :
                                        volume->is_support_blocker() ? "support_blocker" : "other";
            item["filament"]          = std::max(1, volume->extruder_id());
            item["triangles"]         = volume->mesh().facets_count();
            if (const std::vector<std::string> volume_keys = overrides(volume->config); !volume_keys.empty())
                item["settings"] = config_to_json(volume->config.get(), &volume_keys);
            volumes.push_back(std::move(item));
        }
        out["volumes"] = std::move(volumes);
    } else {
        out["volume_count"] = object->volumes.size();
        if (!keys.empty())
            out["overridden_settings"] = keys;
    }
    return out;
}

json objects_to_json(const Model &model, PartPlateList &plates, bool details)
{
    json out = json::array();
    for (int i = 0; i < int(model.objects.size()); ++i)
        out.push_back(object_to_json(model, plates, i, details));
    return out;
}

json plate_to_json(const Model &model, PartPlateList &plates, int index, const std::vector<int> &filaments)
{
    PartPlate *plate = plates.get_plate(index);
    json       out   = json::object();
    out["plate"]     = index + 1;
    if (plate == nullptr)
        return out;
    out["name"]    = plate->get_plate_name();
    out["current"] = index == plates.get_curr_plate_index();
    out["locked"]  = plate->is_locked();
    json objects   = json::array();
    for (const std::pair<int, int> &ref : plate->get_obj_and_inst_set()) {
        json item        = json::object();
        item["id"]       = ref.first;
        item["instance"] = ref.second;
        if (ref.first >= 0 && ref.first < int(model.objects.size()))
            item["name"] = model.objects[ref.first]->name;
        if (plate->get_obj_and_inst_outside_set().count(ref))
            item["outside_plate_boundary"] = true;
        objects.push_back(std::move(item));
    }
    out["objects"]   = std::move(objects);
    out["filaments"] = filaments;
    if (const ConfigOption *opt = plate->config()->option("curr_bed_type"))
        out["bed_type"] = option_to_json(*opt);
    if (const ConfigOption *opt = plate->config()->option("print_sequence"))
        out["print_sequence"] = option_to_json(*opt);
    out["has_printable_objects"] = plate->has_printable_instances();
    out["sliced"]                = plate->is_slice_result_valid();
    if (plate->is_slice_result_valid())
        out["ready_to_print"] = plate->is_slice_result_ready_for_print();
    return out;
}

namespace {

// English text of the slice warnings the G-code processor reports by key (see Plater::get_slice_warning_string()).
std::string slice_warning_text(const GCodeProcessorResult::SliceWarning &warning)
{
    if (warning.msg == NOZZLE_HRC_CHECKER)
        return "The nozzle hardness required by the filament is higher than the default nozzle hardness of the printer. "
               "Please replace the hardened nozzle or filament, otherwise the nozzle will be attrited or damaged.";
    if (warning.msg == NOT_SUPPORT_TRADITIONAL_TIMELAPSE)
        return "Enabling instant (traditional) timelapse photography may cause surface imperfections. It is recommended to change to smooth mode "
               "(process setting timelapse_type).";
    if (warning.msg == NOT_GENERATE_TIMELAPSE)
        return {};
    if (warning.msg == SMOOTH_TIMELAPSE_WITHOUT_PRIME_TOWER)
        return "Smooth mode for timelapse is enabled, but the prime tower is off, which may cause print defects. Please enable the prime tower and slice again.";
    return warning.msg;
}

} // namespace

json plate_slice_result_to_json(PartPlateList &plates, int index, const PresetBundle &bundle, const json &extra_warnings)
{
    PartPlate *plate = plates.get_plate(index);
    json       out   = json::object();
    out["plate"]     = index + 1;
    out["sliced"]    = plate != nullptr && plate->is_slice_result_valid();
    if (plate == nullptr)
        return out;
    if (!plate->is_slice_result_valid()) {
        out["has_printable_objects"] = plate->has_printable_instances();
        return out;
    }
    GCodeProcessorResult *result = plate->get_slice_result();
    Print                *print  = plate->fff_print();
    if (result == nullptr || print == nullptr)
        return out;

    const auto &stats           = result->print_statistics;
    const auto &mode            = stats.modes[size_t(PrintEstimatedStatistics::ETimeMode::Normal)];
    out["print_time_seconds"]   = std::lround(mode.time);
    out["print_time"]           = format_duration(mode.time);
    out["prepare_time_seconds"] = std::lround(mode.prepare_time);
    out["layer_count"]          = mode.layers_times.size();
    out["filament_changes"]     = stats.total_filament_changes;

    const PrintStatistics &ps = print->print_statistics();
    out["total_weight_g"]     = round3(ps.total_weight);
    out["total_filament_m"]   = round3(ps.total_used_filament / 1000.);
    out["total_cost"]         = round3(ps.total_cost);
    if (ps.total_wipe_tower_filament > 0.)
        out["wipe_tower_filament_m"] = round3(ps.total_wipe_tower_filament / 1000.);

    PlateData data;
    data.parse_filament_info(result);
    const std::vector<std::string> &types     = print->config().filament_type.values;
    const std::vector<std::string> &colors    = print->config().filament_colour.values;
    json                            filaments = json::array();
    for (const FilamentInfo &info : data.slice_filaments_info) {
        json item    = json::object();
        item["slot"] = info.id + 1;
        if (info.id >= 0 && info.id < int(types.size()))
            item["type"] = types[info.id];
        if (info.id >= 0 && info.id < int(colors.size()))
            item["color"] = colors[info.id];
        if (info.id >= 0 && info.id < int(bundle.filament_presets.size()))
            item["preset"] = bundle.filament_presets[info.id];
        item["used_m"] = round3(info.used_m);
        item["used_g"] = round3(info.used_g);
        filaments.push_back(std::move(item));
    }
    out["filaments"] = std::move(filaments);
    if (bundle.get_printer_extruder_count() > 1)
        out["filament_map"] = plate->get_filament_maps();

    json warnings = warnings_to_objects(extra_warnings);
    for (const GCodeProcessorResult::SliceWarning &warning : result->warnings) {
        const std::string text = slice_warning_text(warning);
        if (!text.empty())
            warnings.push_back(warning_json(warning.level <= 0 ? "info" : warning.level == 1 ? "warning" : "error", text, warning.error_code));
    }
    if (const std::string conflict = print->get_conflict_string(); !conflict.empty())
        warnings.push_back(warning_json("error", "G-code path conflict: " + conflict));
    const int code = result->gcode_check_result.error_code;
    if (code & 0b00011)
        warnings.push_back(warning_json("error", "Some G-code is in an area not reachable by the assigned extruder"));
    if (code & 0b01100)
        warnings.push_back(warning_json("error", "Some G-code is outside of the printable area or height"));
    if (code & 0b10000)
        warnings.push_back(warning_json("error", "Some G-code is in the wrapping detection area"));
    if (code & (1 << 10))
        warnings.push_back(warning_json("error", "Filament mapping error"));
    if (code & (1 << 11))
        warnings.push_back(warning_json("warning", "The print is heavier than recommended for this printer"));
    if (result->filament_printable_reuslt.has_value())
        warnings.push_back(warning_json("error", "Some filaments cannot be printed on plate type " + result->filament_printable_reuslt.plate_name));
    if (result->toolpath_outside)
        warnings.push_back(warning_json("error", "Some toolpaths are outside of the plate"));
    out["warnings"]       = std::move(warnings);
    out["ready_to_print"] = plate->is_slice_result_ready_for_print();
    return out;
}

} // namespace MCP
} // namespace Slic3r
