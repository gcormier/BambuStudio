#ifndef slic3r_MCP_McpSettings_hpp_
#define slic3r_MCP_McpSettings_hpp_

// Settings helpers shared by the headless and the GUI MCP tool sets.
// Depends on libslic3r only (no wx). None of these functions lock anything:
// callers must serialize access to the configs / PresetBundle they pass in
// (the GUI must call the functions taking a PresetBundle on the UI thread).
// All argument problems are reported by throwing MCP::ToolError.

#include "McpServer.hpp"

#include <string>
#include <vector>

#include "libslic3r/Preset.hpp"
#include "libslic3r/PrintConfig.hpp"

namespace Slic3r {

class PresetBundle;

namespace MCP {

// ---- Setting targets -------------------------------------------------------

// Which group of settings a key belongs to / should be written to.
enum class SettingsTarget
{
    Process,  // PresetBundle::prints
    Filament, // PresetBundle::filaments
    Printer,  // PresetBundle::printers
    Project,  // PresetBundle::project_config (plate type, flush volumes, prime tower position...)
    Object,   // per object / per part overrides: the subset of process settings stored in ModelObject::config
};

// "process", "filament", "printer", "project", "object".
const char    *target_name(SettingsTarget target);
// Accepts the names above plus a few aliases (print, machine...). Throws ToolError.
SettingsTarget target_from_string(const std::string &name);
// Preset type of Process / Filament / Printer. Throws ToolError for the others.
Preset::Type   target_preset_type(SettingsTarget target);
// "process" (or "print"), "filament", "printer" (or "machine") -> Preset::Type. Throws ToolError.
Preset::Type   preset_type_from_string(const std::string &name);
const char    *preset_type_name(Preset::Type type); // "process", "filament", "printer"

// All the keys which may be written to the target.
const std::vector<std::string> &target_keys(SettingsTarget target);
bool                            target_has_key(SettingsTarget target, const std::string &key);
// Owner of a key: one of "process", "filament", "printer", "project", or "" when unknown.
std::string                     setting_owner(const std::string &key);

// ---- Metadata --------------------------------------------------------------

// Resolves legacy names and aliases to the current key. Throws ToolError with
// suggestions of similar keys when the key does not exist.
std::string            resolve_setting_key(const std::string &key);
// Definition of a resolved key, throws ToolError when unknown.
const ConfigOptionDef &setting_def(const std::string &key);
// Up to max_count existing keys similar to the (wrong) key.
std::vector<std::string> suggest_setting_keys(const std::string &key, size_t max_count = 5);

// Full description: key, target, type, label, category, tooltip, unit, min,
// max, enum_values: [{value,label}], default, mode (simple/advanced/develop),
// nullable, per_object (can be overridden per object), per_variant (one value
// per extruder/nozzle variant). When current != nullptr and has the key,
// "value" is added.
json describe_setting(const std::string &key, const DynamicPrintConfig *current = nullptr);

struct SettingsQuery
{
    std::string query;          // words matched against key, label, tooltip, category; empty matches all
    std::string target;         // restrict to an owner ("process", "filament", "printer", "project"), or "object" for keys usable per object; empty: all
    std::string category;       // case insensitive substring of the category; empty: all
    size_t      limit  = 30;
    size_t      offset = 0;
};
// Returns {"total": n, "settings": [compact descriptions, best matches first]}.
// current: optional full config, used to add the current "value".
json search_settings(const SettingsQuery &query, const DynamicPrintConfig *current = nullptr);

// Keys of the given category (case insensitive, exact or substring match).
std::vector<std::string> keys_in_category(const std::string &category, SettingsTarget target);
// Sorted distinct categories of a target.
std::vector<std::string> categories(SettingsTarget target);

// ---- Values ----------------------------------------------------------------

// Natural JSON form: numbers, booleans, strings (enums are strings, percents
// are "15%", nil is null), arrays for vector options, "XxY" for points.
json option_to_json(const ConfigOption &opt);

// keys == nullptr or empty: all options of the config. Unknown/missing keys are skipped.
json config_to_json(const DynamicPrintConfig &config, const std::vector<std::string> *keys = nullptr);

// Converts a JSON value into the serialized form accepted by
// ConfigBase::set_deserialize_strict(). existing (may be null) provides the
// length of vector options: a scalar is broadcast to all its elements and a
// JSON object {"1": value} replaces only the element at the given 0-based index.
// Validates enum values and the min / max range, throws ToolError.
std::string json_to_serialized(const std::string &key, const json &value, const ConfigOption *existing = nullptr);

// Sets one value, throws ToolError. The key must be resolved.
void set_config_value(DynamicPrintConfig &config, const std::string &key, const json &value);

// Validates and applies a map {key: value}. All or nothing: when any entry is
// wrong a ToolError listing all the problems is thrown and config is unchanged.
// Keys which do not belong to the target are rejected, telling the owner.
// base: optional config used for the shape (vector lengths) of options not yet
// present in config; pass the edited process config for SettingsTarget::Object.
// Returns {"changed": {key: {"from": old, "to": new}}, "unchanged": [keys]}.
json apply_settings(DynamicPrintConfig &config, const json &values, SettingsTarget target, const DynamicPrintConfig *base = nullptr);

// ---- Differences -----------------------------------------------------------

// Keys which differ, or are only present in config. Keys only present in
// reference are ignored. Preset bookkeeping keys (inherits, *_settings_id...) are skipped.
std::vector<std::string> diff_keys(const DynamicPrintConfig &config, const DynamicPrintConfig &reference);
// {key: {"value": in config, "base": in reference}}
json diff_to_json(const DynamicPrintConfig &config, const DynamicPrintConfig &reference);

// ---- Presets ---------------------------------------------------------------

struct PresetQuery
{
    std::string query;                   // all the words must be contained in the name / alias / filament type / vendor / printer model
    bool        compatible_only = false; // only presets compatible with the selected printer (uses Preset::is_compatible)
    bool        visible_only    = false; // only presets enabled by the user in the GUI (Preset::is_visible)
    bool        user_only       = false; // only non system presets
    size_t      limit           = 100;
    size_t      offset          = 0;
};

// Compact description: name, alias, is_system, is_visible, is_compatible,
// inherits, selected; printers: printer_model, nozzle_diameter,
// printable_area [w,d], printable_height; filaments: filament_type, vendor.
json preset_to_json(const PresetBundle &bundle, const Preset &preset);
// Returns {"total": n, "presets": [...]}.
json list_presets(const PresetBundle &bundle, Preset::Type type, const PresetQuery &query = {});

// Selected printer / process / filaments with their colors and the keys
// modified relative to the saved presets.
json current_presets_to_json(const PresetBundle &bundle);

// Finds a preset by exact name, alias or case insensitive name (compatible
// presets first). Throws ToolError with suggestions when not found.
const Preset &find_preset(const PresetBundle &bundle, Preset::Type type, const std::string &name);

PresetCollection       &preset_collection(PresetBundle &bundle, Preset::Type type);
const PresetCollection &preset_collection(const PresetBundle &bundle, Preset::Type type);

// ---- Small string helpers --------------------------------------------------

// Expands a leading "~" to the home directory. Throws ToolError when empty.
std::string expand_path(const std::string &path);
// Splits a search query to lower case words.
std::vector<std::string> query_words(const std::string &query);
bool contains_all_words(const std::string &text, const std::vector<std::string> &words);
// Normalizes "#rgb", "rrggbb", "#RRGGBB", "#RRGGBBAA" or a few color names to
// "#RRGGBB[AA]". Throws ToolError.
std::string normalize_color(const std::string &color);

} // namespace MCP
} // namespace Slic3r

#endif // slic3r_MCP_McpSettings_hpp_
