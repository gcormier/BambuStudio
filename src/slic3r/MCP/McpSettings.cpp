#include "McpSettings.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <locale>
#include <map>
#include <set>
#include <sstream>

#include <boost/algorithm/string.hpp>
#include <boost/nowide/cstdlib.hpp>

#include "libslic3r/PresetBundle.hpp"

namespace Slic3r {
namespace MCP {

// ---------------------------------------------------------------------------
// Local helpers

namespace {

// User facing subset of the options stored in PresetBundle::project_config.
const std::vector<std::string> &project_keys()
{
    static const std::vector<std::string> keys = {
        "curr_bed_type", "filament_colour", "flush_volumes_matrix", "flush_volumes_vector", "flush_multiplier",
        "wipe_tower_x", "wipe_tower_y", "wipe_tower_rotation_angle", "nozzle_volume_type", "filament_map_mode",
        "filament_map", "filament_volume_map", "filament_nozzle_map", "prime_volume_mode", "extruder_nozzle_stats",
        "enable_filament_dynamic_map"
    };
    return keys;
}

// Identity / bookkeeping options, which must not be edited as if they were settings.
const std::set<std::string> &bookkeeping_keys()
{
    static const std::set<std::string> keys = {
        "inherits", "inherits_group", "print_settings_id", "filament_settings_id", "printer_settings_id",
        "different_settings_to_system", "print_extruder_id", "print_extruder_variant", "printer_extruder_id",
        "printer_extruder_variant", "filament_extruder_variant", "filament_self_index", "filament_ids", "extruder_variant_list",
        "compatible_printers_condition_cummulative", "compatible_prints_condition_cummulative"
    };
    return keys;
}

const std::vector<std::string> &object_keys()
{
    static const std::vector<std::string> keys = [] {
        // Same set as what PrintApply takes over from ModelObject::config / ModelVolume::config.
        std::set<std::string> out;
        for (const std::string &key : PrintObjectConfig::defaults().keys())
            out.insert(key);
        for (const std::string &key : PrintRegionConfig::defaults().keys())
            out.insert(key);
        const std::vector<std::string> &process = Preset::print_options();
        std::set<std::string>           process_set(process.begin(), process.end());
        std::vector<std::string>        result;
        for (const std::string &key : out)
            if (process_set.count(key) && !bookkeeping_keys().count(key))
                result.emplace_back(key);
        return result;
    }();
    return keys;
}

bool is_per_variant(const std::string &key)
{
    return print_options_with_variant.count(key) || filament_options_with_variant.count(key) || printer_options_with_variant_1.count(key) ||
           printer_options_with_variant_2.count(key);
}

std::string lower(std::string s)
{
    boost::to_lower(s);
    return s;
}

std::string number_to_string(double value)
{
    std::ostringstream ss;
    ss.imbue(std::locale::classic());
    ss.precision(12);
    ss << value;
    return ss.str();
}

// Strict, locale independent parser: the whole string has to be a number.
bool parse_number(const std::string &text, double &out)
{
    std::string trimmed = boost::trim_copy(text);
    if (trimmed.empty())
        return false;
    std::istringstream ss(trimmed);
    ss.imbue(std::locale::classic());
    ss >> out;
    return !ss.fail() && ss.peek() == std::char_traits<char>::eof() && std::isfinite(out);
}

std::string quote_cstyle(const std::string &str)
{
    // escape_strings_cstyle() does not quote strings containing a semicolon, which would then be split.
    std::string out = "\"";
    for (char c : str) {
        if (c == '\\' || c == '"') {
            out += '\\';
            out += c;
        } else if (c == '\r')
            out += "\\r";
        else if (c == '\n')
            out += "\\n";
        else
            out += c;
    }
    return out + "\"";
}

ConfigOptionType scalar_type(ConfigOptionType type) { return ConfigOptionType(int(type) & ~int(coVectorType)); }
bool             is_vector_type(ConfigOptionType type) { return (int(type) & int(coVectorType)) != 0; }

const char *type_name(ConfigOptionType type)
{
    switch (scalar_type(type)) {
    case coFloat:          return "number";
    case coInt:            return "integer";
    case coString:         return "string";
    case coPercent:        return "percent";
    case coFloatOrPercent: return "number_or_percent";
    case coPoint:          return "point";
    case coPoint3:         return "point3";
    case coBool:           return "boolean";
    case coEnum:           return "enum";
    default: break;
    }
    if (type == coPointsGroups)
        return "point_group";
    if (type == coIntsGroups)
        return "integer_group";
    return "unknown";
}

std::string joined_enum_values(const ConfigOptionDef &def)
{
    std::string out;
    if (!def.enum_values.empty()) {
        for (const std::string &v : def.enum_values)
            out += (out.empty() ? "" : ", ") + v;
    } else if (def.enum_keys_map != nullptr) {
        for (const auto &kvp : *def.enum_keys_map)
            out += (out.empty() ? "" : ", ") + kvp.first;
    }
    return out;
}

void check_range(const std::string &key, const ConfigOptionDef &def, double value, const char *suffix = "")
{
    if ((def.min != ConfigOptionDef::min_default && value < def.min) || (def.max != ConfigOptionDef::max_default && value > def.max)) {
        std::string msg = key + ": value " + number_to_string(value) + suffix + " is out of range";
        if (def.min != ConfigOptionDef::min_default)
            msg += ", minimum is " + number_to_string(def.min);
        if (def.max != ConfigOptionDef::max_default)
            msg += ", maximum is " + number_to_string(def.max);
        throw ToolError(msg);
    }
}

[[noreturn]] void bad_type(const std::string &key, const char *expected, const json &value)
{
    std::string text = value.dump(-1, ' ', false, json::error_handler_t::replace);
    if (text.size() > 80)
        text = text.substr(0, 80) + "...";
    throw ToolError(key + ": expected " + expected + ", got " + text);
}

// One value of the option, in the serialized form.
std::string scalar_to_serialized(const std::string &key, const ConfigOptionDef &def, const json &value)
{
    if (value.is_null() || (value.is_string() && scalar_type(def.type) != coString && value.get<std::string>() == "nil")) {
        if (!def.nullable)
            throw ToolError(key + ": this setting cannot be null");
        return "nil";
    }

    switch (scalar_type(def.type)) {
    case coFloat: {
        double v = 0.;
        if (value.is_number())
            v = value.get<double>();
        else if (!value.is_string() || !parse_number(value.get<std::string>(), v))
            bad_type(key, "a number", value);
        check_range(key, def, v);
        return number_to_string(v);
    }
    case coInt: {
        double v = 0.;
        if (value.is_number())
            v = value.get<double>();
        else if (value.is_boolean())
            v = value.get<bool>() ? 1. : 0.;
        else if (!value.is_string() || !parse_number(value.get<std::string>(), v))
            bad_type(key, "an integer", value);
        if (v != std::floor(v) || std::abs(v) > double(std::numeric_limits<int>::max()))
            bad_type(key, "an integer", value);
        check_range(key, def, v);
        return std::to_string(int(v));
    }
    case coPercent: {
        double v = 0.;
        if (value.is_number())
            v = value.get<double>();
        else if (value.is_string()) {
            std::string text = boost::trim_copy(value.get<std::string>());
            if (!text.empty() && text.back() == '%')
                text.pop_back();
            if (!parse_number(text, v))
                bad_type(key, "a percentage such as 15 or \"15%\"", value);
        } else
            bad_type(key, "a percentage such as 15 or \"15%\"", value);
        check_range(key, def, v, "%");
        return number_to_string(v) + "%";
    }
    case coFloatOrPercent: {
        double v       = 0.;
        bool   percent = false;
        if (value.is_number())
            v = value.get<double>();
        else if (value.is_string()) {
            std::string text = boost::trim_copy(value.get<std::string>());
            if (!text.empty() && text.back() == '%') {
                percent = true;
                text.pop_back();
            }
            if (!parse_number(text, v))
                bad_type(key, "a number or a percentage string such as \"50%\"", value);
        } else
            bad_type(key, "a number or a percentage string such as \"50%\"", value);
        check_range(key, def, v, percent ? "%" : "");
        return number_to_string(v) + (percent ? "%" : "");
    }
    case coBool: {
        if (value.is_boolean())
            return value.get<bool>() ? "1" : "0";
        if (value.is_number_integer() && (value.get<long long>() == 0 || value.get<long long>() == 1))
            return value.get<long long>() == 1 ? "1" : "0";
        if (value.is_string()) {
            const std::string text = lower(boost::trim_copy(value.get<std::string>()));
            if (text == "1" || text == "true" || text == "yes" || text == "on" || text == "enabled")
                return "1";
            if (text == "0" || text == "false" || text == "no" || text == "off" || text == "disabled")
                return "0";
        }
        bad_type(key, "a boolean", value);
    }
    case coEnum: {
        if (value.is_string()) {
            const std::string text = boost::trim_copy(value.get<std::string>());
            if (def.enum_keys_map != nullptr && def.enum_keys_map->count(text))
                return text;
            // Be tolerant: accept the GUI label and a different letter case.
            for (size_t i = 0; i < def.enum_values.size(); ++i)
                if (boost::iequals(def.enum_values[i], text) || (i < def.enum_labels.size() && boost::iequals(def.enum_labels[i], text)))
                    return def.enum_values[i];
            throw ToolError(key + ": invalid value \"" + text + "\", valid values are: " + joined_enum_values(def));
        }
        throw ToolError(key + ": expected one of the strings: " + joined_enum_values(def));
    }
    case coPoint:
    case coPoint3: {
        const size_t n = scalar_type(def.type) == coPoint ? 2 : 3;
        // Point vectors and the scalar point accept the "XxY" form.
        const char *separator = "x";
        std::vector<double> coords;
        if (value.is_array()) {
            for (const json &c : value) {
                if (!c.is_number())
                    bad_type(key, "an array of coordinates", value);
                coords.emplace_back(c.get<double>());
            }
        } else if (value.is_string()) {
            std::vector<std::string> parts;
            std::string              text = value.get<std::string>();
            boost::split(parts, text, boost::is_any_of("x,"));
            for (const std::string &part : parts) {
                double c = 0.;
                if (!parse_number(part, c))
                    bad_type(key, n == 2 ? "a point such as \"10x20\" or [10, 20]" : "a point such as \"10x20x30\" or [10, 20, 30]", value);
                coords.emplace_back(c);
            }
        }
        if (coords.size() != n)
            bad_type(key, n == 2 ? "a point such as \"10x20\" or [10, 20]" : "a point such as \"10x20x30\" or [10, 20, 30]", value);
        std::string out;
        for (double c : coords)
            out += (out.empty() ? "" : separator) + number_to_string(c);
        return out;
    }
    default: break;
    }
    throw ToolError(key + ": this setting type cannot be edited");
}

std::string string_from_json(const std::string &key, const json &value)
{
    if (value.is_string())
        return value.get<std::string>();
    if (value.is_number() || value.is_boolean())
        return value.dump();
    bad_type(key, "a string", value);
}

std::string short_text(const std::string &text, size_t max_length)
{
    std::string out = text;
    std::replace(out.begin(), out.end(), '\n', ' ');
    if (out.size() > max_length) {
        out.resize(max_length);
        // Do not cut inside of an UTF-8 sequence.
        while (!out.empty() && (static_cast<unsigned char>(out.back()) & 0xC0) == 0x80)
            out.pop_back();
        if (!out.empty() && static_cast<unsigned char>(out.back()) >= 0xC0)
            out.pop_back();
        out += "...";
    }
    return out;
}

std::string def_label(const ConfigOptionDef &def) { return def.full_label.empty() ? def.label : def.full_label; }

json compact_setting(const std::string &key, const ConfigOptionDef &def, const DynamicPrintConfig *current)
{
    json out = json::object();
    out["key"]    = key;
    out["label"]  = def_label(def);
    out["target"] = setting_owner(key);
    out["type"]   = std::string(type_name(def.type)) + (is_vector_type(def.type) ? "[]" : "");
    if (!def.sidetext.empty())
        out["unit"] = def.sidetext;
    if (!def.category.empty())
        out["category"] = def.category;
    if (scalar_type(def.type) == coEnum)
        out["enum_values"] = def.enum_values;
    if (!def.tooltip.empty())
        out["tooltip"] = short_text(def.tooltip, 200);
    if (current != nullptr)
        if (const ConfigOption *opt = current->option(key))
            out["value"] = option_to_json(*opt);
    return out;
}

} // namespace

// ---------------------------------------------------------------------------
// Targets

const char *target_name(SettingsTarget target)
{
    switch (target) {
    case SettingsTarget::Process:  return "process";
    case SettingsTarget::Filament: return "filament";
    case SettingsTarget::Printer:  return "printer";
    case SettingsTarget::Project:  return "project";
    case SettingsTarget::Object:   return "object";
    }
    return "";
}

SettingsTarget target_from_string(const std::string &name)
{
    const std::string n = lower(boost::trim_copy(name));
    if (n == "process" || n == "print")
        return SettingsTarget::Process;
    if (n == "filament" || n == "material")
        return SettingsTarget::Filament;
    if (n == "printer" || n == "machine")
        return SettingsTarget::Printer;
    if (n == "project")
        return SettingsTarget::Project;
    if (n == "object")
        return SettingsTarget::Object;
    throw ToolError("Unknown settings target \"" + name + "\", use one of: process, filament, printer, project, object");
}

Preset::Type target_preset_type(SettingsTarget target)
{
    switch (target) {
    case SettingsTarget::Process:  return Preset::TYPE_PRINT;
    case SettingsTarget::Filament: return Preset::TYPE_FILAMENT;
    case SettingsTarget::Printer:  return Preset::TYPE_PRINTER;
    default: break;
    }
    throw ToolError(std::string("Target \"") + target_name(target) + "\" is not backed by a preset, use one of: process, filament, printer");
}

Preset::Type preset_type_from_string(const std::string &name)
{
    const std::string n = lower(boost::trim_copy(name));
    if (n == "process" || n == "print")
        return Preset::TYPE_PRINT;
    if (n == "filament" || n == "material")
        return Preset::TYPE_FILAMENT;
    if (n == "printer" || n == "machine")
        return Preset::TYPE_PRINTER;
    throw ToolError("Unknown preset type \"" + name + "\", use one of: printer, process, filament");
}

const char *preset_type_name(Preset::Type type)
{
    switch (type) {
    case Preset::TYPE_PRINT:    return "process";
    case Preset::TYPE_FILAMENT: return "filament";
    case Preset::TYPE_PRINTER:  return "printer";
    default:                    return "unknown";
    }
}

const std::vector<std::string> &target_keys(SettingsTarget target)
{
    auto without_bookkeeping = [](const std::vector<std::string> &src) {
        std::vector<std::string> out;
        for (const std::string &key : src)
            if (!bookkeeping_keys().count(key) && print_config_def.has(key))
                out.emplace_back(key);
        std::sort(out.begin(), out.end());
        out.erase(std::unique(out.begin(), out.end()), out.end());
        return out;
    };
    static const std::vector<std::string> process  = without_bookkeeping(Preset::print_options());
    static const std::vector<std::string> filament = without_bookkeeping(Preset::filament_options());
    static const std::vector<std::string> printer  = without_bookkeeping(Preset::printer_options());
    static const std::vector<std::string> project  = without_bookkeeping(project_keys());
    switch (target) {
    case SettingsTarget::Process:  return process;
    case SettingsTarget::Filament: return filament;
    case SettingsTarget::Printer:  return printer;
    case SettingsTarget::Project:  return project;
    case SettingsTarget::Object:   return object_keys();
    }
    return process;
}

bool target_has_key(SettingsTarget target, const std::string &key)
{
    const std::vector<std::string> &keys = target_keys(target); // sorted
    return std::binary_search(keys.begin(), keys.end(), key);
}

std::string setting_owner(const std::string &key)
{
    for (SettingsTarget target : {SettingsTarget::Process, SettingsTarget::Filament, SettingsTarget::Printer, SettingsTarget::Project})
        if (target_has_key(target, key))
            return target_name(target);
    return {};
}

// ---------------------------------------------------------------------------
// Metadata

std::vector<std::string> suggest_setting_keys(const std::string &key, size_t max_count)
{
    std::string text = lower(key);
    std::replace(text.begin(), text.end(), '_', ' ');
    std::replace(text.begin(), text.end(), '-', ' ');
    const std::vector<std::string> words = query_words(text);
    std::vector<std::pair<int, std::string>> scored;
    for (const auto &kvp : print_config_def.options) {
        if (setting_owner(kvp.first).empty())
            continue;
        const std::string label = lower(def_label(kvp.second));
        int               score = 0;
        for (const std::string &word : words) {
            if (word.size() < 3)
                continue;
            if (kvp.first.find(word) != std::string::npos)
                score += 2;
            else if (label.find(word) != std::string::npos)
                score += 1;
        }
        if (score > 0)
            scored.emplace_back(-score * 100 + std::abs(int(kvp.first.size()) - int(key.size())), kvp.first);
    }
    std::sort(scored.begin(), scored.end());
    std::vector<std::string> out;
    for (size_t i = 0; i < scored.size() && i < max_count; ++i)
        out.emplace_back(scored[i].second);
    return out;
}

std::string resolve_setting_key(const std::string &key_in)
{
    std::string key = boost::trim_copy(key_in);
    if (print_config_def.has(key))
        return key;
    // Legacy names. The value is irrelevant here, some of the rules only look at it.
    {
        t_config_option_key legacy = key;
        std::string         value  = "0";
        PrintConfigDef::handle_legacy(legacy, value);
        if (!legacy.empty() && print_config_def.has(legacy))
            return legacy;
    }
    for (const auto &kvp : print_config_def.options)
        if (std::find(kvp.second.aliases.begin(), kvp.second.aliases.end(), key) != kvp.second.aliases.end())
            return kvp.first;
    // GUI label.
    for (SettingsTarget target : {SettingsTarget::Process, SettingsTarget::Filament, SettingsTarget::Printer, SettingsTarget::Project})
        for (const std::string &candidate : target_keys(target)) {
            const ConfigOptionDef *def = print_config_def.get(candidate);
            if (def != nullptr && (boost::iequals(candidate, key) || (!def->full_label.empty() && boost::iequals(def->full_label, key))))
                return candidate;
        }
    std::string msg = "Unknown setting \"" + key_in + "\"";
    std::string hint;
    for (const std::string &s : suggest_setting_keys(key))
        hint += (hint.empty() ? "" : ", ") + s;
    msg += hint.empty() ? ", use search_settings to find the right key" : ", did you mean: " + hint;
    throw ToolError(msg);
}

const ConfigOptionDef &setting_def(const std::string &key)
{
    const ConfigOptionDef *def = print_config_def.get(key);
    if (def == nullptr)
        throw ToolError("Unknown setting \"" + key + "\", use search_settings to find the right key");
    return *def;
}

json describe_setting(const std::string &key_in, const DynamicPrintConfig *current)
{
    const std::string      key = resolve_setting_key(key_in);
    const ConfigOptionDef &def = setting_def(key);

    json out = json::object();
    out["key"]      = key;
    out["label"]    = def_label(def);
    out["target"]   = setting_owner(key);
    out["type"]     = type_name(def.type);
    out["is_array"] = is_vector_type(def.type);
    if (!def.category.empty())
        out["category"] = def.category;
    if (!def.tooltip.empty())
        out["tooltip"] = def.tooltip;
    if (!def.sidetext.empty())
        out["unit"] = def.sidetext;
    if (def.min != ConfigOptionDef::min_default)
        out["min"] = def.min;
    if (def.max != ConfigOptionDef::max_default)
        out["max"] = def.max;
    if (!def.ratio_over.empty())
        out["percent_of"] = def.ratio_over;
    if (!def.enum_values.empty()) {
        json values = json::array();
        for (size_t i = 0; i < def.enum_values.size(); ++i) {
            json item = {{"value", def.enum_values[i]}};
            if (i < def.enum_labels.size() && def.enum_labels[i] != def.enum_values[i])
                item["label"] = def.enum_labels[i];
            values.push_back(std::move(item));
        }
        out["enum_values"] = std::move(values);
    }
    if (def.default_value)
        out["default"] = option_to_json(*def.default_value);
    out["mode"]        = def.mode == comSimple ? "simple" : def.mode == comAdvanced ? "advanced" : "develop";
    out["nullable"]    = def.nullable;
    out["per_object"]  = target_has_key(SettingsTarget::Object, key);
    out["per_variant"] = is_per_variant(key);
    if (current != nullptr)
        if (const ConfigOption *opt = current->option(key))
            out["value"] = option_to_json(*opt);
    return out;
}

json search_settings(const SettingsQuery &query, const DynamicPrintConfig *current)
{
    std::vector<SettingsTarget> targets;
    if (query.target.empty())
        targets = {SettingsTarget::Process, SettingsTarget::Filament, SettingsTarget::Printer, SettingsTarget::Project};
    else
        targets = {target_from_string(query.target)};

    std::vector<std::string> words = query_words(query.query);
    std::string              exact = boost::trim_copy(lower(query.query));
    std::replace(exact.begin(), exact.end(), ' ', '_');

    struct Match
    {
        int                    score;
        std::string            key;
        const ConfigOptionDef *def;
    };
    std::vector<Match>    matches;
    std::set<std::string> seen;

    auto collect = [&](bool all_words) {
        for (SettingsTarget target : targets)
            for (const std::string &key : target_keys(target)) {
                const ConfigOptionDef *def = print_config_def.get(key);
                if (def == nullptr || seen.count(key))
                    continue;
                if (!query.category.empty() && !boost::icontains(def->category, query.category))
                    continue;
                int    score   = 0;
                size_t matched = 0;
                if (!words.empty()) {
                    const std::string label    = lower(def->label + " " + def->full_label);
                    const std::string tooltip  = lower(def->tooltip);
                    const std::string category = lower(def->category);
                    if (key == exact)
                        score += 1000;
                    else if (key.find(exact) != std::string::npos)
                        score += 100;
                    for (const std::string &word : words) {
                        int s = 0;
                        if (key.find(word) != std::string::npos)
                            s += 20;
                        if (label.find(word) != std::string::npos)
                            s += 15;
                        if (category.find(word) != std::string::npos)
                            s += 4;
                        if (tooltip.find(word) != std::string::npos)
                            s += 2;
                        if (s > 0)
                            ++matched;
                        score += s;
                    }
                    if (all_words ? matched < words.size() : matched == 0)
                        continue;
                    // Prefer the simple settings and the short keys.
                    if (def->mode == comSimple)
                        score += 3;
                }
                seen.insert(key);
                matches.push_back({score, key, def});
            }
    };
    collect(true);
    if (matches.empty() && words.size() > 1)
        collect(false);

    std::stable_sort(matches.begin(), matches.end(), [](const Match &a, const Match &b) { return a.score != b.score ? a.score > b.score : a.key < b.key; });

    json settings = json::array();
    for (size_t i = query.offset; i < matches.size() && settings.size() < query.limit; ++i)
        settings.push_back(compact_setting(matches[i].key, *matches[i].def, current));
    json out = json::object();
    out["total"]    = matches.size();
    out["settings"] = std::move(settings);
    return out;
}

std::vector<std::string> categories(SettingsTarget target)
{
    std::set<std::string> out;
    for (const std::string &key : target_keys(target))
        if (const ConfigOptionDef *def = print_config_def.get(key); def != nullptr && !def->category.empty())
            out.insert(def->category);
    return {out.begin(), out.end()};
}

std::vector<std::string> keys_in_category(const std::string &category, SettingsTarget target)
{
    std::vector<std::string> exact, partial;
    for (const std::string &key : target_keys(target)) {
        const ConfigOptionDef *def = print_config_def.get(key);
        if (def == nullptr)
            continue;
        if (boost::iequals(def->category, category))
            exact.emplace_back(key);
        else if (!category.empty() && boost::icontains(def->category, category))
            partial.emplace_back(key);
    }
    return exact.empty() ? partial : exact;
}

// ---------------------------------------------------------------------------
// Values

json option_to_json(const ConfigOption &opt)
{
    auto from_double = [](double v) { return std::isfinite(v) ? json(v) : json(); };
    auto percent     = [](double v) { return std::isfinite(v) ? json(number_to_string(v) + "%") : json(); };

    if (opt.is_vector()) {
        const ConfigOptionVectorBase &vec = static_cast<const ConfigOptionVectorBase &>(opt);
        json                          out = json::array();
        const size_t                  n   = vec.size();
        switch (opt.type()) {
        case coFloats:
        case coPercents: {
            const auto &values = static_cast<const ConfigOptionVector<double> &>(opt).values;
            for (size_t i = 0; i < n; ++i)
                out.push_back(vec.is_nil(i) ? json() : opt.type() == coPercents ? percent(values[i]) : from_double(values[i]));
            return out;
        }
        case coInts: {
            const auto &values = static_cast<const ConfigOptionVector<int> &>(opt).values;
            for (size_t i = 0; i < n; ++i)
                out.push_back(vec.nullable() && vec.is_nil(i) ? json() : json(values[i]));
            return out;
        }
        case coBools: {
            const auto &values = static_cast<const ConfigOptionVector<unsigned char> &>(opt).values;
            for (size_t i = 0; i < n; ++i)
                out.push_back(vec.nullable() && vec.is_nil(i) ? json() : json(values[i] != 0));
            return out;
        }
        default: {
            // Strings (not escaped), enums, float or percents, points and groups.
            for (const std::string &item : vec.vserialize()) {
                if (item == "nil" && vec.nullable())
                    out.push_back(json());
                else if (opt.type() == coFloatsOrPercents) {
                    double v = 0.;
                    out.push_back(parse_number(item, v) ? json(v) : json(item));
                } else
                    out.push_back(item);
            }
            return out;
        }
        }
    }

    switch (opt.type()) {
    case coFloat:   return from_double(static_cast<const ConfigOptionFloat &>(opt).value);
    case coInt:     return static_cast<const ConfigOptionInt &>(opt).value;
    case coBool:    return static_cast<const ConfigOptionBool &>(opt).value;
    case coString:  return static_cast<const ConfigOptionString &>(opt).value;
    case coPercent: return percent(static_cast<const ConfigOptionPercent &>(opt).value);
    case coFloatOrPercent: {
        const auto &fop = static_cast<const ConfigOptionFloatOrPercent &>(opt);
        return fop.percent ? percent(fop.value) : from_double(fop.value);
    }
    case coPoint: {
        const Vec2d &p = static_cast<const ConfigOptionPoint &>(opt).value;
        return json(number_to_string(p.x()) + "x" + number_to_string(p.y()));
    }
    default: return opt.serialize();
    }
}

json config_to_json(const DynamicPrintConfig &config, const std::vector<std::string> *keys)
{
    json out = json::object();
    if (keys != nullptr && !keys->empty()) {
        for (const std::string &key : *keys)
            if (const ConfigOption *opt = config.option(key))
                out[key] = option_to_json(*opt);
    } else {
        for (const std::string &key : config.keys())
            if (const ConfigOption *opt = config.option(key))
                out[key] = option_to_json(*opt);
    }
    return out;
}

std::string json_to_serialized(const std::string &key, const json &value, const ConfigOption *existing)
{
    const ConfigOptionDef &def = setting_def(key);

    if (!is_vector_type(def.type)) {
        if (def.type == coString)
            return quote_cstyle(string_from_json(key, value));
        // Be tolerant with [x] for a scalar option.
        if (value.is_array() && value.size() == 1 && def.type != coPoint && def.type != coPoint3)
            return scalar_to_serialized(key, def, value.front());
        std::string out = scalar_to_serialized(key, def, value);
        if (def.type == coPoint || def.type == coPoint3)
            // Both separators are accepted by deserialize(), the comma being the canonical one.
            std::replace(out.begin(), out.end(), 'x', ',');
        return out;
    }

    if (def.type == coIntsGroups || def.type == coPointsGroups) {
        if (!value.is_string())
            bad_type(key, "a string in the native form (groups separated by '#', items by ',')", value);
        return value.get<std::string>();
    }

    const size_t existing_size = existing != nullptr && existing->is_vector() ? static_cast<const ConfigOptionVectorBase *>(existing)->size() : 0;
    const bool   is_string     = def.type == coStrings;
    const char   separator     = is_string ? ';' : ',';
    auto         item_text     = [&](const json &item) {
        return is_string ? quote_cstyle(string_from_json(key, item)) : scalar_to_serialized(key, def, item);
    };

    std::vector<std::string> items;
    if (value.is_object()) {
        // Patch of single elements.
        if (existing_size == 0)
            throw ToolError(key + ": has no elements to patch, provide an array instead");
        for (const std::string &s : static_cast<const ConfigOptionVectorBase *>(existing)->vserialize())
            items.emplace_back(is_string ? quote_cstyle(s) : s);
        for (auto it = value.begin(); it != value.end(); ++it) {
            double index = -1.;
            if (!parse_number(it.key(), index) || index != std::floor(index) || index < 0. || index >= double(items.size()))
                throw ToolError(key + ": invalid element index \"" + it.key() + "\", valid indices are 0 to " + std::to_string(items.size() - 1));
            items[size_t(index)] = item_text(it.value());
        }
    } else if (value.is_array() && !(def.type == coPoints && !value.empty() && value.front().is_number())) {
        for (const json &item : value)
            items.emplace_back(item_text(item));
    } else if (value.is_string() && !is_string && value.get<std::string>().find(',') != std::string::npos) {
        // Native serialized form, such as "0.2,0.4".
        std::vector<std::string> parts;
        std::string              text = value.get<std::string>();
        boost::split(parts, text, boost::is_any_of(","));
        for (const std::string &part : parts)
            items.emplace_back(item_text(json(boost::trim_copy(part))));
    } else {
        items.emplace_back(item_text(value));
        // "nil" and other scalars are broadcast below. String lists and points are not.
    }

    if (is_per_variant(key) && existing_size > 0 && items.size() != existing_size) {
        if (items.size() == 1)
            items.resize(existing_size, items.front());
        else
            throw ToolError(key + ": expected 1 or " + std::to_string(existing_size) + " values (one per extruder / nozzle variant), got " +
                            std::to_string(items.size()));
    } else if (items.size() == 1 && existing_size > 1 && !value.is_array() && def.type != coPoints && !(is_string && setting_owner(key) != "filament"))
        items.resize(existing_size, items.front());

    std::string out;
    for (size_t i = 0; i < items.size(); ++i) {
        if (i > 0)
            out += separator;
        out += items[i];
    }
    return out;
}

void set_config_value(DynamicPrintConfig &config, const std::string &key, const json &value)
{
    const std::string serialized = json_to_serialized(key, value, config.option(key));
    try {
        config.set_deserialize_strict(key, serialized);
    } catch (const ToolError &) {
        throw;
    } catch (const std::exception &e) {
        throw ToolError(key + ": " + e.what());
    }
}

json apply_settings(DynamicPrintConfig &config, const json &values, SettingsTarget target, const DynamicPrintConfig *base)
{
    if (!values.is_object() || values.empty())
        throw ToolError("Expected a non empty object mapping setting keys to values, for example {\"layer_height\": 0.2}");

    DynamicPrintConfig       work = config;
    std::vector<std::string> errors;
    json                     changed   = json::object();
    json                     unchanged = json::array();

    for (auto it = values.begin(); it != values.end(); ++it) {
        try {
            const std::string key = resolve_setting_key(it.key());
            if (!target_has_key(target, key)) {
                const std::string owner = setting_owner(key);
                if (bookkeeping_keys().count(key))
                    throw ToolError(key + ": is managed by the application and cannot be set");
                if (owner.empty())
                    throw ToolError(key + ": is not an editable setting");
                if (target == SettingsTarget::Object && owner == "process")
                    throw ToolError(key + ": cannot be overridden per object, set it with target \"process\"");
                throw ToolError(key + ": does not belong to target \"" + target_name(target) + "\", it is a \"" + owner + "\" setting");
            }
            const ConfigOption *before = work.option(key);
            json                old    = before != nullptr ? option_to_json(*before) : json();
            const bool          is_new = before == nullptr;
            if (is_new && base != nullptr)
                if (const ConfigOption *shape = base->option(key)) {
                    // Start from the base value: it provides the vector length.
                    work.set_key_value(key, shape->clone());
                    old = option_to_json(*shape);
                }
            set_config_value(work, key, it.value());
            json now = option_to_json(*work.option(key));
            if (now == old && !is_new)
                unchanged.push_back(key);
            else
                changed[key] = {{"from", old}, {"to", std::move(now)}};
        } catch (const std::exception &e) {
            errors.emplace_back(e.what());
        }
    }

    if (!errors.empty()) {
        std::string msg = "No setting was changed because of the following problem" + std::string(errors.size() > 1 ? "s" : "") + ":";
        for (const std::string &error : errors)
            msg += "\n- " + error;
        throw ToolError(msg);
    }

    config = std::move(work);
    json out = json::object();
    out["changed"] = std::move(changed);
    if (!unchanged.empty())
        out["unchanged"] = std::move(unchanged);
    return out;
}

// ---------------------------------------------------------------------------
// Differences

std::vector<std::string> diff_keys(const DynamicPrintConfig &config, const DynamicPrintConfig &reference)
{
    std::vector<std::string> out;
    for (const std::string &key : config.keys()) {
        if (bookkeeping_keys().count(key))
            continue;
        const ConfigOption *a = config.option(key);
        const ConfigOption *b = reference.option(key);
        if (a == nullptr)
            continue;
        if (b == nullptr || a->type() != b->type() || a->serialize() != b->serialize())
            out.emplace_back(key);
    }
    return out;
}

json diff_to_json(const DynamicPrintConfig &config, const DynamicPrintConfig &reference)
{
    json out = json::object();
    for (const std::string &key : diff_keys(config, reference)) {
        const ConfigOption *b = reference.option(key);
        out[key] = {{"value", option_to_json(*config.option(key))}, {"base", b != nullptr ? option_to_json(*b) : json()}};
    }
    return out;
}

// ---------------------------------------------------------------------------
// Presets

PresetCollection &preset_collection(PresetBundle &bundle, Preset::Type type)
{
    switch (type) {
    case Preset::TYPE_PRINT:    return bundle.prints;
    case Preset::TYPE_FILAMENT: return bundle.filaments;
    case Preset::TYPE_PRINTER:  return bundle.printers;
    default: break;
    }
    throw ToolError("Unsupported preset type");
}

const PresetCollection &preset_collection(const PresetBundle &bundle, Preset::Type type)
{
    return preset_collection(const_cast<PresetBundle &>(bundle), type);
}

namespace {

std::string first_string(const DynamicPrintConfig &config, const char *key)
{
    const ConfigOption *opt = config.option(key);
    if (opt == nullptr)
        return {};
    if (opt->type() == coString)
        return static_cast<const ConfigOptionString *>(opt)->value;
    if (opt->type() == coStrings) {
        const auto &values = static_cast<const ConfigOptionStrings *>(opt)->values;
        return values.empty() ? std::string() : values.front();
    }
    return {};
}

bool preset_listed(const PresetCollection &collection, const Preset &preset)
{
    // The built in "Default Setting" style presets only make sense when there is nothing else.
    return !preset.is_default || collection.has_defaults_only();
}

} // namespace

json preset_to_json(const PresetBundle &bundle, const Preset &preset)
{
    json out = json::object();
    out["name"] = preset.name;
    if (!preset.alias.empty() && preset.alias != preset.name)
        out["alias"] = preset.alias;
    out["is_system"]     = preset.is_system;
    out["is_visible"]    = preset.is_visible;
    out["is_compatible"] = preset.is_compatible;
    if (preset.is_project_embedded)
        out["is_project_embedded"] = true;
    const std::string inherits = first_string(preset.config, "inherits");
    if (!inherits.empty())
        out["inherits"] = inherits;

    if (preset.type == Preset::TYPE_PRINTER) {
        out["selected"]      = bundle.printers.get_selected_preset_name() == preset.name;
        out["printer_model"] = first_string(preset.config, "printer_model");
        if (const ConfigOption *opt = preset.config.option("nozzle_diameter"))
            out["nozzle_diameter"] = option_to_json(*opt);
        if (const auto *area = preset.config.option<ConfigOptionPoints>("printable_area"); area != nullptr && !area->values.empty()) {
            Vec2d lo = area->values.front(), hi = area->values.front();
            for (const Vec2d &p : area->values) {
                lo = lo.cwiseMin(p);
                hi = hi.cwiseMax(p);
            }
            out["printable_area"] = {hi.x() - lo.x(), hi.y() - lo.y()};
        }
        if (const ConfigOption *opt = preset.config.option("printable_height"))
            out["printable_height"] = option_to_json(*opt);
    } else if (preset.type == Preset::TYPE_FILAMENT) {
        out["filament_type"] = first_string(preset.config, "filament_type");
        out["vendor"]        = first_string(preset.config, "filament_vendor");
        out["selected"]      = std::find(bundle.filament_presets.begin(), bundle.filament_presets.end(), preset.name) != bundle.filament_presets.end();
    } else {
        out["selected"] = bundle.prints.get_selected_preset_name() == preset.name;
        if (const ConfigOption *opt = preset.config.option("layer_height"))
            out["layer_height"] = option_to_json(*opt);
    }
    return out;
}

json list_presets(const PresetBundle &bundle, Preset::Type type, const PresetQuery &query)
{
    const PresetCollection        &collection = preset_collection(bundle, type);
    const std::vector<std::string> words      = query_words(query.query);
    json                           presets    = json::array();
    size_t                         total      = 0;
    for (const Preset &preset : collection()) {
        if (!preset_listed(collection, preset) || (query.compatible_only && !preset.is_compatible) || (query.visible_only && !preset.is_visible) ||
            (query.user_only && preset.is_system))
            continue;
        if (!words.empty()) {
            std::string text = preset.name + " " + preset.alias;
            if (type == Preset::TYPE_FILAMENT)
                text += " " + first_string(preset.config, "filament_type") + " " + first_string(preset.config, "filament_vendor");
            else if (type == Preset::TYPE_PRINTER)
                text += " " + first_string(preset.config, "printer_model");
            if (!contains_all_words(text, words))
                continue;
        }
        if (total++ >= query.offset && presets.size() < query.limit)
            presets.push_back(preset_to_json(bundle, preset));
    }
    json out = json::object();
    out["total"]   = total;
    out["presets"] = std::move(presets);
    return out;
}

json current_presets_to_json(const PresetBundle &bundle)
{
    auto describe = [&bundle](const PresetCollection &collection) {
        const Preset &edited = collection.get_edited_preset();
        json          out    = preset_to_json(bundle, edited);
        out.erase("selected");
        out["name"] = edited.name;
        std::vector<std::string> modified = diff_keys(edited.config, collection.get_selected_preset().config);
        out["modified_keys"] = modified;
        return out;
    };
    json out = json::object();
    out["printer"] = describe(bundle.printers);
    out["process"] = describe(bundle.prints);

    const auto *colors    = bundle.project_config.option<ConfigOptionStrings>("filament_colour");
    json        filaments = json::array();
    for (size_t i = 0; i < bundle.filament_presets.size(); ++i) {
        const std::string &name = bundle.filament_presets[i];
        json               item = json::object();
        item["slot"]   = i + 1;
        item["preset"] = name;
        if (colors != nullptr && i < colors->values.size())
            item["color"] = colors->values[i];
        // Returns the edited copy for the preset selected in the collection.
        if (const Preset *preset = bundle.filaments.find_preset(name)) {
            item["filament_type"] = first_string(preset->config, "filament_type");
            item["vendor"]        = first_string(preset->config, "filament_vendor");
            item["is_compatible"] = preset->is_compatible;
            if (name == bundle.filaments.get_selected_preset_name()) {
                std::vector<std::string> modified = diff_keys(preset->config, bundle.filaments.get_selected_preset().config);
                item["modified_keys"] = modified;
            }
        }
        filaments.push_back(std::move(item));
    }
    out["filaments"] = std::move(filaments);
    if (const ConfigOption *bed = bundle.project_config.option("curr_bed_type"))
        out["bed_type"] = option_to_json(*bed);
    return out;
}

const Preset &find_preset(const PresetBundle &bundle, Preset::Type type, const std::string &name_in)
{
    const PresetCollection &collection = preset_collection(bundle, type);
    const std::string       name       = boost::trim_copy(name_in);
    if (name.empty())
        throw ToolError(std::string("Empty ") + preset_type_name(type) + " preset name");

    const Preset *best       = nullptr;
    int           best_score = 0;
    for (const Preset &preset : collection()) {
        int score = 0;
        if (preset.name == name)
            return preset;
        if (boost::iequals(preset.name, name))
            score = 4;
        else if (!preset.alias.empty() && boost::iequals(preset.alias, name))
            score = 2;
        else
            continue;
        if (preset.is_compatible)
            score += 8;
        if (score > best_score) {
            best       = &preset;
            best_score = score;
        }
    }
    if (best != nullptr)
        return *best;

    // Suggestions: presets sharing the most words with the name.
    std::vector<std::string>                 words = query_words(name);
    std::vector<std::pair<int, std::string>> scored;
    for (const Preset &preset : collection()) {
        if (!preset_listed(collection, preset))
            continue;
        const std::string text  = lower(preset.name);
        int               score = 0;
        for (const std::string &word : words)
            if (text.find(word) != std::string::npos)
                ++score;
        if (score > 0)
            scored.emplace_back(-(score * 2 + (preset.is_compatible ? 1 : 0)), preset.name);
    }
    std::sort(scored.begin(), scored.end());
    std::string msg = std::string("Unknown ") + preset_type_name(type) + " preset \"" + name_in + "\"";
    std::string hint;
    for (size_t i = 0; i < scored.size() && i < 5; ++i)
        hint += (hint.empty() ? "\"" : ", \"") + scored[i].second + "\"";
    msg += hint.empty() ? ", use list_presets to get the valid names" : ", similar names: " + hint;
    throw ToolError(msg);
}

// ---------------------------------------------------------------------------
// Strings

std::string expand_path(const std::string &path)
{
    std::string p = boost::trim_copy(path);
    if (p.empty())
        throw ToolError("Empty file path");
    if (p == "~" || boost::starts_with(p, "~/") || boost::starts_with(p, "~\\")) {
        const char *home = boost::nowide::getenv("HOME");
        if (home == nullptr || *home == 0)
            home = boost::nowide::getenv("USERPROFILE");
        if (home == nullptr || *home == 0)
            throw ToolError("Cannot expand \"~\", the home directory is unknown");
        return std::string(home) + p.substr(1);
    }
    return p;
}

std::vector<std::string> query_words(const std::string &query)
{
    std::vector<std::string> words;
    std::string              text = lower(query);
    boost::trim(text);
    if (!text.empty())
        boost::split(words, text, boost::is_any_of(" \t\r\n,;"), boost::token_compress_on);
    words.erase(std::remove_if(words.begin(), words.end(), [](const std::string &w) { return w.empty(); }), words.end());
    return words;
}

bool contains_all_words(const std::string &text, const std::vector<std::string> &words)
{
    const std::string t = lower(text);
    return std::all_of(words.begin(), words.end(), [&t](const std::string &w) { return t.find(w) != std::string::npos; });
}

std::string normalize_color(const std::string &color)
{
    static const std::map<std::string, std::string> names = {
        {"black", "#000000"},  {"white", "#FFFFFF"},  {"red", "#FF0000"},     {"green", "#00AE42"},  {"blue", "#0000FF"},
        {"yellow", "#FFFF00"}, {"orange", "#FF8000"}, {"purple", "#800080"},  {"pink", "#FFC0CB"},   {"gray", "#808080"},
        {"grey", "#808080"},   {"brown", "#8B4513"},  {"cyan", "#00FFFF"},    {"magenta", "#FF00FF"}, {"silver", "#C0C0C0"},
        {"gold", "#FFD700"},   {"beige", "#F5F5DC"},  {"transparent", "#FFFFFF00"}
    };
    std::string c  = lower(boost::trim_copy(color));
    const auto  it = names.find(c);
    if (it != names.end())
        return it->second;
    if (!c.empty() && c.front() == '#')
        c.erase(c.begin());
    if (c.size() == 3)
        c = {c[0], c[0], c[1], c[1], c[2], c[2]};
    if ((c.size() != 6 && c.size() != 8) || !std::all_of(c.begin(), c.end(), [](unsigned char ch) { return std::isxdigit(ch) != 0; }))
        throw ToolError("Invalid color \"" + color + "\", expected \"#RRGGBB\"");
    boost::to_upper(c);
    return "#" + c;
}

} // namespace MCP
} // namespace Slic3r
