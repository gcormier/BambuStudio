#include "McpHeadless.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <thread>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

#include <boost/algorithm/string.hpp>
#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/cstdlib.hpp>
#include <boost/nowide/fstream.hpp>
#include <miniz.h>

#include "McpServer.hpp"
#include "McpSettings.hpp"

#include "libslic3r/libslic3r.h"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Arrange.hpp"
#include "libslic3r/BuildVolume.hpp"
#include "libslic3r/Exception.hpp"
#include "libslic3r/FlushVolCalc.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelArrange.hpp"
#include "libslic3r/Orient.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/Utils.hpp"

#include "slic3r/GUI/PartPlate.hpp"

namespace fs = boost::filesystem;

namespace Slic3r {

namespace GUI {
// Defined in Plater.cpp, Plater.hpp is too heavy to be included for it.
std::vector<int> get_min_flush_volumes(const DynamicPrintConfig &full_config, size_t nozzle_id);
}

namespace MCP {

namespace {

using GUI::PartPlate;
using GUI::PartPlateList;

// Private copy of the real stdout, -1 before claim_stdout_for_mcp().
int g_rpc_fd = -1;

void claim_stdout()
{
    if (g_rpc_fd >= 0)
        return;
    std::fflush(stdout);
#ifdef _WIN32
    g_rpc_fd = _dup(1);
    if (g_rpc_fd >= 0) {
        _setmode(g_rpc_fd, _O_BINARY);
        _setmode(0, _O_BINARY);
        _dup2(2, 1);
    }
#else
    g_rpc_fd = ::dup(1);
    if (g_rpc_fd >= 0)
        ::dup2(2, 1);
#endif
}

// ---------------------------------------------------------------------------
// Small helpers

enum : unsigned { ReadOnly = 1, Destructive = 2, Idempotent = 4 };

const char *const OBJECT_REF_DESC = "Object id (0-based number from list_objects) or exact object name. Ids can change after arrange or delete_objects.";
const char *const PLATE_DESC      = "Plate number starting at 1. Default: the current plate.";

json prop_any(const std::string &description)
{
    json out           = json::object();
    out["description"] = description;
    return out;
}

double round3(double v) { return std::round(v * 1000.) / 1000.; }
json   vec3_json(const Vec3d &v) { return json::array({round3(v.x()), round3(v.y()), round3(v.z())}); }

Vec3d arg_vec3(const json &args, const char *key)
{
    const json &v = args.at(key);
    if (!v.is_array() || v.size() != 3 || !v[0].is_number() || !v[1].is_number() || !v[2].is_number())
        throw ToolError(std::string("Argument \"") + key + "\" must be an array of three numbers [x, y, z]");
    return Vec3d(v[0].get<double>(), v[1].get<double>(), v[2].get<double>());
}

bool arg_is_all(const json &args, const char *key) { return arg_has(args, key) && args.at(key).is_string() && boost::iequals(args.at(key).get<std::string>(), "all"); }

const json &arg_required(const json &args, const char *key)
{
    if (!arg_has(args, key))
        throw ToolError(std::string("Missing required argument \"") + key + "\"");
    return args.at(key);
}

std::vector<std::string> arg_strings(const json &args, const char *key)
{
    std::vector<std::string> out;
    if (!arg_has(args, key))
        return out;
    const json &v = args.at(key);
    if (v.is_string())
        out.emplace_back(v.get<std::string>());
    else if (v.is_array()) {
        for (const json &item : v) {
            if (!item.is_string())
                throw ToolError(std::string("Argument \"") + key + "\" must be an array of strings");
            out.emplace_back(item.get<std::string>());
        }
    } else
        throw ToolError(std::string("Argument \"") + key + "\" must be an array of strings");
    return out;
}

const json &arg_object(const json &args, const char *key)
{
    if (!arg_has(args, key) || !args.at(key).is_object())
        throw ToolError(std::string("Argument \"") + key + "\" must be an object mapping setting keys to values");
    return args.at(key);
}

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

// Absolute path of an output file. Appends the extension when missing and creates the parent directory.
std::string output_path(const std::string &path_in, const char *extension)
{
    std::string path = expand_path(path_in);
    if (!boost::iends_with(path, extension))
        path += extension;
    const fs::path            p = fs::absolute(fs::path(path));
    boost::system::error_code ec;
    if (fs::is_directory(p, ec))
        throw ToolError("\"" + p.string() + "\" is a directory, provide a file path");
    if (p.has_parent_path() && !fs::exists(p.parent_path(), ec) && !fs::create_directories(p.parent_path(), ec))
        throw ToolError("Cannot create the directory \"" + p.parent_path().string() + "\"");
    return p.string();
}

std::string input_path(const std::string &path_in)
{
    const std::string         path = fs::absolute(fs::path(expand_path(path_in))).string();
    boost::system::error_code ec;
    if (!fs::exists(path, ec))
        throw ToolError("File not found: " + path);
    if (!fs::is_regular_file(path, ec))
        throw ToolError("Not a file: " + path);
    return path;
}

// Data directory of the GUI application, see GUI_App::init_app_config().
std::string default_data_dir()
{
    std::string dir;
#if defined(_WIN32)
    if (const char *appdata = boost::nowide::getenv("APPDATA"); appdata != nullptr && *appdata != 0)
        dir = std::string(appdata) + "\\" + SLIC3R_APP_KEY;
#elif defined(__APPLE__)
    if (const char *home = boost::nowide::getenv("HOME"); home != nullptr && *home != 0)
        dir = std::string(home) + "/Library/Application Support/" + SLIC3R_APP_KEY;
#else
    if (const char *xdg = boost::nowide::getenv("XDG_CONFIG_HOME"); xdg != nullptr && *xdg != 0)
        dir = std::string(xdg) + "/" + SLIC3R_APP_KEY;
    else if (const char *home = boost::nowide::getenv("HOME"); home != nullptr && *home != 0)
        dir = std::string(home) + "/.config/" + SLIC3R_APP_KEY;
#endif
#if BBL_INTERNAL_TESTING
    if (!dir.empty())
        dir += BBL_INTERNAL_TESTING == 1 ? "Internal" : "Beta";
#endif
    return dir;
}

json read_json_file(const std::string &path)
{
    boost::nowide::ifstream ifs(path);
    if (!ifs.is_open())
        return json();
    const std::string text((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    // BambuStudio.conf has a checksum comment appended after the JSON on some platforms.
    const size_t end = text.rfind('}');
    if (end == std::string::npos)
        return json();
    return json::parse(text.begin(), text.begin() + std::ptrdiff_t(end) + 1, nullptr, false);
}

// A string value, or the first item of a list of strings.
std::string json_string(const json &j, const char *key)
{
    if (!j.is_object())
        return {};
    const auto it = j.find(key);
    if (it == j.end())
        return {};
    if (it->is_string())
        return it->get<std::string>();
    if (it->is_array() && !it->empty() && it->front().is_string())
        return it->front().get<std::string>();
    return {};
}

using Rgba = std::array<unsigned char, 4>;

Rgba parse_rgb(const std::string &color)
{
    Rgba        rgba = {128, 128, 128, 255};
    std::string c    = color;
    if (!c.empty() && c.front() == '#')
        c.erase(c.begin());
    for (size_t i = 0; i < 4 && i * 2 + 1 < c.size(); ++i)
        rgba[i] = (unsigned char) std::strtoul(c.substr(i * 2, 2).c_str(), nullptr, 16);
    return rgba;
}

std::string encode_png(const ThumbnailData &data)
{
    size_t size = 0;
    // The rows are stored bottom up, as read from OpenGL: flip.
    void *png = tdefl_write_image_to_png_file_in_memory_ex((const void *) data.pixels.data(), int(data.width), int(data.height), 4, &size, MZ_DEFAULT_LEVEL, 1);
    if (png == nullptr)
        throw ToolError("Failed to encode the image as PNG");
    std::string out((const char *) png, size);
    mz_free(png);
    return out;
}

enum class View { Iso, Top, Front, Left, Right, Rear };

// Software renderer: orthographic projection with a z buffer. There is no OpenGL context in headless mode.
class Rasterizer
{
public:
    Rasterizer(unsigned w, unsigned h, View view, const BoundingBoxf3 &box) : m_w(w), m_h(h), m_color(size_t(w) * h * 4, 0), m_depth(size_t(w) * h, -1e30f)
    {
        Vec3d to_camera(0., 0., 1.), up(0., 0., 1.);
        switch (view) {
        case View::Iso:   to_camera = Vec3d(0.55, -1., 0.85).normalized(); break;
        case View::Top:   up = Vec3d(0., 1., 0.); break;
        case View::Front: to_camera = Vec3d(0., -1., 0.); break;
        case View::Rear:  to_camera = Vec3d(0., 1., 0.); break;
        case View::Left:  to_camera = Vec3d(-1., 0., 0.); break;
        case View::Right: to_camera = Vec3d(1., 0., 0.); break;
        }
        // Screen right, screen up, towards the camera.
        const Vec3d right = up.cross(to_camera).normalized();
        const Vec3d top   = to_camera.cross(right);
        m_rotation.row(0) = right.transpose();
        m_rotation.row(1) = top.transpose();
        m_rotation.row(2) = to_camera.transpose();
        m_light           = (m_rotation.transpose() * Vec3d(-0.35, 0.55, 0.8)).normalized();

        Vec3d lo = Vec3d::Constant(1e30), hi = Vec3d::Constant(-1e30);
        for (int i = 0; i < 8; ++i) {
            const Vec3d p = m_rotation * Vec3d((i & 1) ? box.max.x() : box.min.x(), (i & 2) ? box.max.y() : box.min.y(), (i & 4) ? box.max.z() : box.min.z());
            lo            = lo.cwiseMin(p);
            hi            = hi.cwiseMax(p);
        }
        const double margin = view == View::Top ? 1. : 1.06;
        m_scale             = std::min(w / std::max(1e-3, (hi.x() - lo.x()) * margin), h / std::max(1e-3, (hi.y() - lo.y()) * margin));
        m_offset            = Vec2d(0.5 * w - 0.5 * (lo.x() + hi.x()) * m_scale, 0.5 * h - 0.5 * (lo.y() + hi.y()) * m_scale);
    }

    void triangle(const Vec3d &a, const Vec3d &b, const Vec3d &c, const Rgba &rgba, bool shaded)
    {
        const Vec3d  n   = (b - a).cross(c - a);
        const double len = n.norm();
        if (len < 1e-12)
            return;
        double shade = 1.;
        if (shaded) {
            // Meshes may have inverted normals, light both sides.
            const double facing = m_rotation.row(2).dot(n.transpose()) < 0. ? -1. : 1.;
            shade               = 0.35 + 0.65 * std::max(0., facing * n.dot(m_light) / len);
        }
        const Vec3d  p[3] = {project(a), project(b), project(c)};
        const int    x0   = std::max(0, int(std::floor(std::min({p[0].x(), p[1].x(), p[2].x()}))));
        const int    x1   = std::min(int(m_w) - 1, int(std::ceil(std::max({p[0].x(), p[1].x(), p[2].x()}))));
        const int    y0   = std::max(0, int(std::floor(std::min({p[0].y(), p[1].y(), p[2].y()}))));
        const int    y1   = std::min(int(m_h) - 1, int(std::ceil(std::max({p[0].y(), p[1].y(), p[2].y()}))));
        const double area = (p[1].x() - p[0].x()) * (p[2].y() - p[0].y()) - (p[2].x() - p[0].x()) * (p[1].y() - p[0].y());
        if (std::abs(area) < 1e-9)
            return;
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x) {
                const double px = x + 0.5, py = y + 0.5;
                const double w1 = ((px - p[0].x()) * (p[2].y() - p[0].y()) - (p[2].x() - p[0].x()) * (py - p[0].y())) / area;
                const double w2 = ((p[1].x() - p[0].x()) * (py - p[0].y()) - (px - p[0].x()) * (p[1].y() - p[0].y())) / area;
                const double w0 = 1. - w1 - w2;
                if (w0 < 0. || w1 < 0. || w2 < 0.)
                    continue;
                const float  z = float(w0 * p[0].z() + w1 * p[1].z() + w2 * p[2].z());
                const size_t i = size_t(y) * m_w + size_t(x);
                if (z <= m_depth[i])
                    continue;
                m_depth[i] = z;
                for (size_t k = 0; k < 3; ++k)
                    m_color[i * 4 + k] = (unsigned char) std::min(255., rgba[k] * shade);
                m_color[i * 4 + 3] = 255;
            }
    }

    void store(ThumbnailData &out)
    {
        out.set(m_w, m_h);
        out.pixels = std::move(m_color);
    }

private:
    Vec3d project(const Vec3d &p) const
    {
        const Vec3d r = m_rotation * p;
        return Vec3d(r.x() * m_scale + m_offset.x(), r.y() * m_scale + m_offset.y(), r.z());
    }

    unsigned                   m_w, m_h;
    std::vector<unsigned char> m_color;
    std::vector<float>         m_depth;
    Matrix3d                   m_rotation;
    Vec3d                      m_light;
    double                     m_scale{1.};
    Vec2d                      m_offset{0., 0.};
};

// ---------------------------------------------------------------------------
// Session: one project, one set of presets.
//
// All members are protected by m_mutex, except of the ones used to follow and
// cancel a running slicing. While slicing (m_slicing) the mutex is released:
// reading tools keep working, tools changing the project are refused.

class Session
{
public:
    Session();
    ~Session();

    void register_tools(Server &server);
    // Loads the presets, may take a few seconds.
    void preload();
    void cancel_slicing() { m_cancel = true; }

private:
    using Lock = std::unique_lock<std::timed_mutex>;

    struct PrinterEntry
    {
        std::string name;
        std::string vendor;
        std::string model;
        std::string nozzle;
    };

    Lock lock_read();
    Lock lock_write();

    // Presets
    void                      initialize();
    void                      build_printer_index();
    void                      index_user_printers();
    void                      load_vendor(const std::string &vendor);
    std::string               vendor_of_printer(const std::string &name) const;
    void                      select_printer(const std::string &name);
    void                      select_process(const std::string &name);
    void                      persist_dirty_filament();
    void                      sync_filaments();
    void                      set_filament_count(size_t count);
    std::string               edit_filament(size_t slot, const std::function<void(DynamicPrintConfig &)> &edit);
    void                      update_flush_volumes();
    size_t                    arg_slot(const json &args) const;
    bool                      has_user_dir() const { return !m_user_folder.empty(); }
    DynamicPrintConfig       &printer_config() { return m_bundle.printers.get_edited_preset().config; }
    size_t                    filament_count() const { return m_bundle.filament_presets.size(); }
    size_t                    extruder_count() const { return size_t(std::max(1, m_bundle.get_printer_extruder_count())); }
    const Preset             &slot_preset(size_t slot) const;
    const DynamicPrintConfig &base_config(Preset::Type type, size_t slot) const;

    // Plates
    void               update_plate_shape();
    void               invalidate_all() { m_plates->invalid_all_slice_result(); }
    void               refresh_objects(const std::set<int> &changed_plates, bool relocate = true);
    void               forget_placement();
    std::set<int>      plates_of(int object) const;
    int                resolve_plate(const json &args) const;
    std::vector<int>   resolve_plates(const json &args) const;
    int                resolve_object(const json &ref) const;
    std::vector<int>   resolve_objects(const json &args, const char *key, bool all_when_missing) const;
    int                resolve_instance(const json &args, const ModelObject &object) const;
    ModelVolume       *resolve_volume(const json &args, ModelObject &object) const;
    std::vector<int>   plate_filaments(PartPlate *plate);
    DynamicPrintConfig plate_config(PartPlate *plate, int index);
    bool               plate_is_sequential(PartPlate *plate);
    json               arrange(int plate_index); // -1: everything
    void               clear_project();

    // Rendering
    void render(PartPlate *plate, ThumbnailData &out, unsigned w, unsigned h, View view, bool pick, bool show_bed);
    void render_plate_thumbnails();

    // Slicing
    struct Prepared
    {
        Print                *print  = nullptr;
        GCodeProcessorResult *result = nullptr;
        std::string           path;
        bool                  is_bbl = false;
        json                  warnings;
        std::string           error;
        std::string           setting; // related to the error
    };
    using ProgressFn  = std::function<void(double, const std::string &)>;
    using CancelledFn = std::function<bool()>;
    Prepared prepare_print(int index);
    json     run_slice(const std::vector<int> &plates, bool all, bool force, const ProgressFn &progress, const CancelledFn &cancelled);
    json     slice_result(int index);
    json     slice_status();

    void store_3mf(const std::string &path, int plate_index, bool with_gcode, bool with_model);

    // JSON
    json object_json(int index, bool details);
    json plate_json(int index);
    json plates_json();
    json project_summary();

    // Tools
    json tool_status();
    json tool_open_project(const json &args);
    json tool_add_models(const json &args);
    json tool_duplicate(const json &args);
    json tool_transform(const json &args);
    json tool_object_settings(const json &args);
    json tool_object_filament(const json &args);
    json tool_auto_orient(const json &args, ToolContext &ctx);
    json tool_delete_plate(const json &args);
    json tool_plate_properties(const json &args);
    json tool_move_to_plate(const json &args);
    json tool_list_presets(const json &args);
    json tool_select_preset(const json &args);
    json tool_set_filaments(const json &args);
    json tool_get_settings(const json &args);
    json tool_set_settings(const json &args);
    json tool_reset_settings(const json &args);
    json tool_save_preset(const json &args);
    json tool_import_preset(const json &args);
    json tool_export_settings(const json &args);
    json tool_validate(const json &args);
    json tool_slice(const json &args, ToolContext &ctx);
    json tool_export_gcode(const json &args);
    json tool_export_3mf(const json &args);
    json tool_thumbnail(const json &args);

    std::timed_mutex                   m_mutex;
    std::atomic<bool>                  m_initialized{false};

    PresetBundle                       m_bundle;
    std::string                        m_vendor;
    std::string                        m_user_folder; // name of the folder below data_dir()/user, empty when not available
    std::vector<PrinterEntry>          m_printer_index;
    std::map<std::string, std::string> m_user_printer_vendor;
    std::vector<std::string>           m_notes; // messages for the next result

    Model                              m_model;
    std::unique_ptr<PartPlateList>     m_plates; // refers to m_model
    std::string                        m_project_path;
    bool                               m_tower_auto{true};
    bool                               m_flush_auto{true};
    std::map<const Print *, json>      m_slice_warnings;

    // Follow up of the running slicing, protected by m_progress_mutex.
    std::mutex                         m_progress_mutex;
    std::atomic<bool>                  m_slicing{false};
    std::atomic<bool>                  m_cancel{false};
    double                             m_percent{0.};
    int                                m_slicing_plate{0};
    std::string                        m_progress_text;
    std::string                        m_last_slice_error;
    std::thread                        m_slice_thread;
};

Session::Session() { m_plates = std::make_unique<PartPlateList>(nullptr, &m_model, ptFFF); }

Session::~Session()
{
    cancel_slicing();
    if (m_slice_thread.joinable())
        m_slice_thread.join();
    m_plates.reset();
    m_model.remove_backup_path_if_exist();
}

void Session::preload()
{
    try {
        Lock lock = lock_read();
    } catch (const std::exception &e) {
        BOOST_LOG_TRIVIAL(error) << "MCP: loading the presets failed: " << e.what();
    }
}

Session::Lock Session::lock_read()
{
    Lock lock(m_mutex, std::defer_lock);
    // Loading presets, importing models and arranging hold the mutex.
    if (!lock.try_lock_for(std::chrono::minutes(10)))
        throw ToolError("Bambu Studio is busy with another operation, retry later");
    if (!m_initialized)
        initialize();
    return lock;
}

Session::Lock Session::lock_write()
{
    Lock lock = lock_read();
    if (m_slicing)
        throw ToolError("A slicing is running, the project cannot be changed. Wait for its end (get_slice_status) or stop it with cancel_slice");
    m_notes.clear();
    return lock;
}

// ---------------------------------------------------------------------------
// Presets

void Session::initialize()
{
    m_printer_index.clear();
    m_user_folder.clear();
    std::string               printer;
    boost::system::error_code ec;
    if (!data_dir().empty() && fs::is_directory(data_dir(), ec)) {
        // User folder (it depends on the logged in account) and last printer of the GUI application.
        const json conf = read_json_file((fs::path(data_dir()) / (std::string(SLIC3R_APP_KEY) + ".conf")).string());
        if (conf.is_object() && conf.contains("app"))
            m_user_folder = json_string(conf["app"], "preset_folder");
        if (m_user_folder.empty())
            m_user_folder = DEFAULT_USER_FOLDER_NAME;
        if (conf.is_object() && conf.contains("presets"))
            printer = json_string(conf["presets"], PRESET_PRINTER_NAME);
    }
    build_printer_index();
    if (m_printer_index.empty())
        throw ToolError("No printer profile found in " + resources_dir() + "/" + PRESET_PROFILES_DIR);
    index_user_printers();

    if (vendor_of_printer(printer).empty())
        printer = std::string(PresetBundle::BBL_DEFAULT_PRINTER_MODEL) + " " + PresetBundle::BBL_DEFAULT_PRINTER_VARIANT + " nozzle";
    if (vendor_of_printer(printer).empty())
        printer = m_printer_index.front().name;
    try {
        select_printer(printer);
    } catch (const std::exception &e) {
        BOOST_LOG_TRIVIAL(warning) << "MCP: cannot select printer " << printer << ": " << e.what();
        select_printer(m_printer_index.front().name);
    }
    m_initialized = true;
}

void Session::build_printer_index()
{
    const fs::path            dir = fs::path(resources_dir()) / PRESET_PROFILES_DIR;
    boost::system::error_code ec;
    if (!fs::is_directory(dir, ec))
        return;
    std::vector<std::string> vendors;
    for (const auto &entry : fs::directory_iterator(dir))
        if (boost::iequals(entry.path().extension().string(), ".json") && fs::is_directory(dir / entry.path().stem(), ec))
            vendors.emplace_back(entry.path().stem().string());
    std::sort(vendors.begin(), vendors.end());
    // Bambu Lab first.
    std::stable_partition(vendors.begin(), vendors.end(), [](const std::string &v) { return v == PresetBundle::BBL_BUNDLE; });
    for (const std::string &vendor : vendors) {
        const json root = read_json_file((dir / (vendor + ".json")).string());
        if (!root.is_object() || !root.contains("machine_list") || !root["machine_list"].is_array())
            continue;
        for (const json &item : root["machine_list"]) {
            const std::string name = json_string(item, "name"), sub_path = json_string(item, "sub_path");
            if (name.empty() || sub_path.empty())
                continue;
            const json preset = read_json_file((dir / vendor / sub_path).string());
            // The abstract parents are not instantiated.
            if (json_string(preset, "instantiation") == "true")
                m_printer_index.push_back({name, vendor, json_string(preset, "printer_model"), json_string(preset, "nozzle_diameter")});
        }
    }
}

void Session::index_user_printers()
{
    m_user_printer_vendor.clear();
    if (!has_user_dir())
        return;
    const fs::path            dir = fs::path(data_dir()) / PRESET_USER_DIR / m_user_folder / PRESET_PRINTER_NAME;
    boost::system::error_code ec;
    if (!fs::is_directory(dir, ec))
        return;
    std::vector<fs::path> files;
    for (const auto &entry : fs::directory_iterator(dir, ec))
        files.emplace_back(entry.path());
    if (fs::is_directory(dir / "base", ec))
        for (const auto &entry : fs::directory_iterator(dir / "base", ec))
            files.emplace_back(entry.path());
    for (const fs::path &file : files) {
        if (!boost::iequals(file.extension().string(), ".json"))
            continue;
        const json  preset = read_json_file(file.string());
        std::string name   = json_string(preset, "name");
        if (name.empty())
            name = file.stem().string();
        // Empty for custom printers without a system parent, they load whatever the vendor.
        m_user_printer_vendor[name] = vendor_of_printer(json_string(preset, "inherits"));
    }
}

std::string Session::vendor_of_printer(const std::string &name) const
{
    if (name.empty())
        return {};
    for (const PrinterEntry &entry : m_printer_index)
        if (boost::iequals(entry.name, name))
            return entry.vendor;
    if (const auto it = m_user_printer_vendor.find(name); it != m_user_printer_vendor.end())
        return !it->second.empty() ? it->second : !m_vendor.empty() ? m_vendor : std::string(PresetBundle::BBL_BUNDLE);
    return {};
}

void Session::load_vendor(const std::string &vendor)
{
    if (vendor == m_vendor)
        return;
    try {
        // Resets the bundle: a session only holds the presets of one vendor, the ones of the others are never compatible.
        m_bundle.load_vendor_configs_from_json((fs::path(resources_dir()) / PRESET_PROFILES_DIR).string(), vendor, PresetBundle::LoadSystem,
                                               ForwardCompatibilitySubstitutionRule::EnableSilent);
    } catch (const std::exception &e) {
        m_vendor.clear();
        throw ToolError("Loading the profiles of vendor " + vendor + " failed: " + e.what());
    }
    m_vendor = vendor;
    // Updates the alias maps of the bundle, the visibility is overwritten below.
    m_bundle.load_installed_printers(AppConfig());
    if (has_user_dir()) {
        try {
            m_bundle.load_user_presets(m_user_folder, ForwardCompatibilitySubstitutionRule::EnableSilent);
        } catch (const std::exception &e) {
            BOOST_LOG_TRIVIAL(warning) << "MCP: loading user presets: " << e.what();
            m_notes.emplace_back(std::string("Some user presets could not be loaded: ") + e.what());
        }
    }
    for (PresetCollection *collection : {static_cast<PresetCollection *>(&m_bundle.printers), &m_bundle.prints, &m_bundle.filaments})
        for (Preset &preset : *collection)
            preset.is_visible = true;
    m_bundle.set_default_suppressed(true);
}

void Session::select_printer(const std::string &name_in)
{
    std::string name   = boost::trim_copy(name_in);
    std::string vendor = vendor_of_printer(name);
    if (vendor.empty() && !m_vendor.empty() && m_bundle.printers.find_preset(name) != nullptr)
        vendor = m_vendor; // for example embedded in the project
    if (vendor.empty()) {
        // Partial name: accept it when it is unique.
        const std::vector<std::string>    words = query_words(name);
        std::vector<const PrinterEntry *> matches;
        for (const PrinterEntry &entry : m_printer_index)
            if (!words.empty() && contains_all_words(entry.name, words))
                matches.emplace_back(&entry);
        if (matches.size() != 1) {
            std::string msg = "Unknown printer preset \"" + name_in + "\"";
            if (matches.empty())
                msg += ", use list_presets with type=printer to get the valid names";
            else {
                msg += ", did you mean:";
                for (size_t i = 0; i < matches.size() && i < 8; ++i)
                    msg += std::string(i == 0 ? " \"" : ", \"") + matches[i]->name + "\"";
            }
            throw ToolError(msg);
        }
        name   = matches.front()->name;
        vendor = matches.front()->vendor;
    }
    load_vendor(vendor);
    name = find_preset(m_bundle, Preset::TYPE_PRINTER, name).name;

    persist_dirty_filament();
    m_bundle.printers.select_preset_by_name(name, true, true);
    m_bundle.update_multi_material_filament_presets();
    m_bundle.nozzle_inventory.select_printer(m_bundle.printers);
    m_bundle.extruder_ams_counts.resize(extruder_count());
    m_bundle.extruder_ams_selections.clear();
    m_bundle.update_compatible(PresetSelectCompatibleType::Always);
    m_bundle.replace_default_presets();

    // Plate type and grouping defaults of the printer.
    const BedType bed_type = m_bundle.printers.get_edited_preset().get_default_bed_type(&m_bundle);
    if (bed_type > btDefault && bed_type < btCount)
        m_bundle.project_config.set_key_value("curr_bed_type", new ConfigOptionEnum<BedType>(bed_type));
    if (auto *maps = m_bundle.project_config.option<ConfigOptionInts>("filament_map"))
        std::fill(maps->values.begin(), maps->values.end(), 1);
    for (PartPlate *plate : m_plates->get_plate_list()) {
        plate->clear_filament_map();
        plate->clear_filament_volume_map();
        plate->clear_filament_nozzle_map();
    }
    if (filament_count() == 0)
        m_bundle.filament_presets.emplace_back(m_bundle.filaments.get_selected_preset_name());
    m_tower_auto = true;
    set_filament_count(filament_count());
    update_plate_shape();
    invalidate_all();
}

void Session::select_process(const std::string &name_in)
{
    const Preset &preset = find_preset(m_bundle, Preset::TYPE_PRINT, name_in);
    if (!preset.is_compatible)
        throw ToolError("Process preset \"" + preset.name + "\" is not compatible with printer \"" + m_bundle.printers.get_selected_preset_name() +
                        "\", use list_presets with type=process to get the compatible ones");
    const std::string name = preset.name;
    m_bundle.prints.select_preset_by_name(name, true, true);
    m_bundle.update_compatible(PresetSelectCompatibleType::Never);
    invalidate_all();
}

// The PresetBundle keeps the modifications of a single filament preset. Store them to a preset embedded in the project
// before another one gets selected, so that every slot can have its own modifications.
void Session::persist_dirty_filament()
{
    if (m_vendor.empty() || m_bundle.filaments.get_selected_idx() == size_t(-1) || !m_bundle.filaments.current_is_dirty())
        return;
    const std::string old_name = m_bundle.filaments.get_selected_preset_name();
    if (std::find(m_bundle.filament_presets.begin(), m_bundle.filament_presets.end(), old_name) == m_bundle.filament_presets.end()) {
        m_bundle.filaments.discard_current_changes();
        return;
    }
    std::string new_name = old_name;
    if (!m_bundle.filaments.get_selected_preset().is_project_embedded) {
        new_name = old_name + " (modified)";
        for (int i = 2; m_bundle.filaments.find_preset(new_name) != nullptr; ++i)
            new_name = old_name + " (modified " + std::to_string(i) + ")";
    }
    m_bundle.filaments.save_current_preset(new_name, false, true);
    std::replace(m_bundle.filament_presets.begin(), m_bundle.filament_presets.end(), old_name, new_name);
}

// To be called after any change of PresetBundle::filament_presets.
void Session::sync_filaments()
{
    // With one filament the bundle takes the config from the selected preset, not from filament_presets.
    if (m_bundle.filaments.get_selected_preset_name() != m_bundle.filament_presets.front())
        m_bundle.filaments.select_preset_by_name(m_bundle.filament_presets.front(), true, true);
    m_bundle.update_multi_material_filament_presets();
    m_bundle.update_compatible(PresetSelectCompatibleType::Never);
    m_plates->set_filament_count(int(filament_count()));

    // Objects must not refer to removed slots.
    const int count = int(filament_count());
    for (ModelObject *object : m_model.objects) {
        if (object->config.has("extruder") && object->config.extruder() > count) {
            object->config.set("extruder", 1);
            m_notes.emplace_back("Object \"" + object->name + "\" used a removed filament slot, it now uses slot 1");
        }
        for (ModelVolume *volume : object->volumes)
            if (volume->config.has("extruder") && volume->config.extruder() > count)
                volume->config.erase("extruder");
    }
    update_flush_volumes();
}

void Session::set_filament_count(size_t count)
{
    static const std::vector<std::string> palette = {"#00AE42", "#F2754E", "#0086D6", "#F7D959", "#5E43B7", "#898989", "#EC008C", "#FFFFFF", "#000000"};
    const size_t                          old     = filament_count();
    const auto                           *current = m_bundle.project_config.option<ConfigOptionStrings>("filament_colour");
    if (count != old || current == nullptr || current->values.size() != count)
        m_bundle.set_num_filaments((unsigned int) count, palette[old % palette.size()]);
    std::vector<std::string> &colors = m_bundle.project_config.option<ConfigOptionStrings>("filament_colour", true)->values;
    for (size_t i = 0; i < colors.size(); ++i)
        if (colors[i].empty() || i >= old)
            colors[i] = palette[i % palette.size()];
    if (auto *multi = m_bundle.project_config.option<ConfigOptionStrings>("filament_multi_colour"); multi != nullptr && multi->values.size() == colors.size())
        for (size_t i = 0; i < colors.size(); ++i)
            if (multi->values[i].empty() || i >= old)
                multi->values[i] = colors[i];
    sync_filaments();
}

size_t Session::arg_slot(const json &args) const
{
    const int slot = arg_int(args, "slot", 1);
    if (slot < 1 || size_t(slot) > filament_count())
        throw ToolError("Filament slot " + std::to_string(slot) + " does not exist, the project has " + std::to_string(filament_count()) +
                        " slots numbered from 1. Use set_filaments to change their number");
    return size_t(slot - 1);
}

const Preset &Session::slot_preset(size_t slot) const
{
    const Preset *preset = m_bundle.filaments.find_preset(m_bundle.filament_presets[slot]);
    if (preset == nullptr)
        throw ToolError("The preset \"" + m_bundle.filament_presets[slot] + "\" of filament slot " + std::to_string(slot + 1) +
                        " does not exist, select another one with select_preset");
    return *preset;
}

// Applies an edit to the filament of one slot. The modified preset is embedded in the project. Returns its name.
std::string Session::edit_filament(size_t slot, const std::function<void(DynamicPrintConfig &)> &edit)
{
    persist_dirty_filament();
    const std::string  old_name = m_bundle.filament_presets[slot];
    DynamicPrintConfig config   = slot_preset(slot).config;
    edit(config); // may throw, nothing is changed yet
    if (m_bundle.filaments.get_selected_preset_name() != old_name)
        m_bundle.filaments.select_preset_by_name(old_name, true, true);
    m_bundle.filaments.get_edited_preset().config = std::move(config);

    const bool  shared   = std::count(m_bundle.filament_presets.begin(), m_bundle.filament_presets.end(), old_name) > 1;
    std::string new_name = old_name;
    if (shared || !m_bundle.filaments.get_selected_preset().is_project_embedded) {
        // Name after the original preset.
        std::string base = old_name;
        if (const size_t pos = base.rfind(" (slot "); pos != std::string::npos)
            base.erase(pos);
        new_name = base + " (slot " + std::to_string(slot + 1) + ")";
        for (int i = 2; m_bundle.filaments.find_preset(new_name) != nullptr; ++i)
            new_name = base + " (slot " + std::to_string(slot + 1) + " v" + std::to_string(i) + ")";
    }
    m_bundle.filaments.save_current_preset(new_name, false, true);
    m_bundle.set_filament_preset(slot, new_name);
    sync_filaments();
    return new_name;
}

// Config which the modifications of a target are relative to.
const DynamicPrintConfig &Session::base_config(Preset::Type type, size_t slot) const
{
    if (type != Preset::TYPE_FILAMENT)
        return preset_collection(m_bundle, type).get_selected_preset().config;
    const Preset &preset = slot_preset(slot);
    if (preset.is_project_embedded)
        if (const Preset *parent = m_bundle.filaments.get_preset_parent(preset))
            return parent->config;
    if (preset.name == m_bundle.filaments.get_selected_preset_name())
        return m_bundle.filaments.get_selected_preset().config;
    return preset.config;
}

// Same rules as the automatic calculation of the GUI, based on the filament colors.
void Session::update_flush_volumes()
{
    const size_t n = filament_count();
    if (!m_flush_auto || n < 2)
        return;
    const DynamicPrintConfig full     = m_bundle.full_config();
    const auto              *colors   = full.option<ConfigOptionStrings>("filament_colour");
    const auto              *support  = full.option<ConfigOptionBools>("filament_is_support");
    const auto              *ids      = full.option<ConfigOptionStrings>("filament_ids");
    const auto              *datasets = full.option<ConfigOptionIntsNullable>("nozzle_flush_dataset");
    auto                    *matrix   = m_bundle.project_config.option<ConfigOptionFloats>("flush_volumes_matrix");
    const size_t             nozzles  = extruder_count();
    if (colors == nullptr || matrix == nullptr || colors->values.size() < n || matrix->values.size() != n * n * nozzles)
        return;
    auto is_support = [&](size_t i) { return support != nullptr && i < support->values.size() && support->values[i] != 0; };
    auto id         = [&](size_t i) { return ids != nullptr && i < ids->values.size() ? ids->values[i] : std::string(); };
    for (size_t nozzle = 0; nozzle < nozzles; ++nozzle) {
        const std::vector<int> min_volumes = GUI::get_min_flush_volumes(full, nozzle);
        const int              dataset     = datasets != nullptr && nozzle < datasets->values.size() ? datasets->values[nozzle] : 0;
        for (size_t from = 0; from < n; ++from) {
            FlushVolCalculator calculator(from < min_volumes.size() ? min_volumes[from] : 0, g_max_flush_volume, dataset);
            const Rgba         a = parse_rgb(colors->values[from]);
            for (size_t to = 0; to < n; ++to) {
                double volume = 0.;
                if (from != to) {
                    if (is_support(to))
                        volume = g_flush_volume_to_support;
                    else {
                        const Rgba b = parse_rgb(colors->values[to]);
                        volume       = calculator.calc_flush_vol(id(from), id(to), a[3], a[0], a[1], a[2], b[3], b[0], b[1], b[2]);
                        if (is_support(from))
                            volume = std::max(double(g_min_flush_volume_from_support), volume);
                    }
                }
                matrix->values[nozzle * n * n + from * n + to] = volume;
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Plates

// Applies the bed of the selected printer to the plates. The objects stay at the same place relative to the plate center.
void Session::update_plate_shape()
{
    const DynamicPrintConfig &config = printer_config();
    const auto               *area   = config.option<ConfigOptionPoints>("printable_area");
    if (area == nullptr || area->values.size() < 3)
        throw ToolError("The selected printer has no valid printable_area");

    struct Placed
    {
        ModelInstance *instance;
        int            plate;
        Vec3d          center;
    };
    std::vector<Placed> placed;
    for (int i = 0; i < m_plates->get_plate_count(); ++i) {
        PartPlate *plate = m_plates->get_plate(i);
        for (const std::pair<int, int> &item : plate->get_obj_and_inst_set())
            if (item.first < int(m_model.objects.size()) && item.second < int(m_model.objects[item.first]->instances.size()))
                placed.push_back({m_model.objects[item.first]->instances[item.second], i, plate->get_center_origin()});
    }

    Pointfs              exclude, wrapping;
    std::vector<Pointfs> extruder_areas;
    std::vector<double>  extruder_heights;
    if (const auto *opt = config.option<ConfigOptionPoints>("bed_exclude_area"))
        exclude = opt->values;
    if (const auto *opt = config.option<ConfigOptionPoints>("wrapping_exclude_area"))
        wrapping = opt->values;
    if (const auto *opt = config.option<ConfigOptionPointsGroups>("extruder_printable_area"))
        extruder_areas = opt->values;
    if (const auto *opt = dynamic_cast<const ConfigOptionVector<double> *>(config.option("extruder_printable_height")))
        extruder_heights = opt->values;
    const BoundingBoxf bbox(area->values);
    m_plates->reset_size(int(bbox.size().x()), int(bbox.size().y()), int(config.opt_float("printable_height")), false);
    m_plates->set_shapes(area->values, exclude, wrapping, extruder_areas, extruder_heights, std::string(),
                         float(config.opt_float("extruder_clearance_height_to_lid")), float(config.opt_float("extruder_clearance_height_to_rod")));

    for (const Placed &p : placed) {
        Vec3d move = m_plates->get_plate(p.plate)->get_center_origin() - p.center;
        move.z()   = 0.;
        if (move.norm() > EPSILON) {
            p.instance->set_offset(p.instance->get_offset() + move);
            p.instance->get_object()->invalidate_bounding_box();
        }
    }
    m_plates->reload_all_objects(false, -1);
}

std::set<int> Session::plates_of(int object) const
{
    std::set<int> out;
    for (size_t i = 0; i < m_model.objects[object]->instances.size(); ++i)
        if (const int plate = m_plates->find_instance(object, int(i)); plate >= 0 && plate < m_plates->get_plate_count())
            out.insert(plate);
    return out;
}

// The plates refer to the objects by index: to be called before refresh_objects() when objects were removed.
void Session::forget_placement()
{
    for (PartPlate *plate : m_plates->get_plate_list())
        plate->clear(false);
    m_plates->get_unprintable_plate().clear(false);
}

// Recomputes which plate holds which instance, keeping the slicing results of the plates not concerned.
void Session::refresh_objects(const std::set<int> &changed_plates, bool relocate)
{
    std::set<int> dirty = changed_plates;
    if (relocate) {
        std::vector<std::set<std::pair<int, int>>> before;
        for (int i = 0; i < m_plates->get_plate_count(); ++i)
            before.emplace_back(m_plates->get_plate(i)->get_obj_and_inst_set());
        const bool forgotten = std::all_of(before.begin(), before.end(), [](const auto &s) { return s.empty(); });
        // Out of range plate index: do not invalidate any slicing result.
        m_plates->reload_all_objects(false, int(MAX_PLATE_COUNT));
        for (int i = 0; i < m_plates->get_plate_count() && !forgotten; ++i)
            if (before[i] != m_plates->get_plate(i)->get_obj_and_inst_set())
                dirty.insert(i);
    }
    for (int i : dirty)
        if (i >= 0 && i < m_plates->get_plate_count())
            m_plates->get_plate(i)->update_slice_result_valid_state(false);
}

int Session::resolve_plate(const json &args) const
{
    if (!arg_has(args, "plate") || (args.at("plate").is_string() && boost::iequals(args.at("plate").get<std::string>(), "current")))
        return m_plates->get_curr_plate_index();
    const int plate = arg_int(args, "plate");
    if (plate < 1 || plate > m_plates->get_plate_count())
        throw ToolError("Plate " + std::to_string(plate) + " does not exist, plates are numbered from 1 to " + std::to_string(m_plates->get_plate_count()));
    return plate - 1;
}

std::vector<int> Session::resolve_plates(const json &args) const
{
    if (!arg_is_all(args, "plate"))
        return {resolve_plate(args)};
    std::vector<int> out;
    for (int i = 0; i < m_plates->get_plate_count(); ++i)
        out.emplace_back(i);
    return out;
}

int Session::resolve_object(const json &ref) const
{
    const int count = int(m_model.objects.size());
    int       id    = -1;
    if (ref.is_number())
        id = int(ref.get<double>());
    else if (ref.is_string()) {
        const std::string name  = ref.get<std::string>();
        int               found = -1, matches = 0;
        for (int i = 0; i < count; ++i)
            if (m_model.objects[i]->name == name) {
                found = i;
                ++matches;
            }
        if (matches == 1)
            return found;
        if (matches > 1)
            throw ToolError("Several objects are named \"" + name + "\", use the numeric id from list_objects");
        if (name.empty() || name.size() > 9 || !std::all_of(name.begin(), name.end(), [](char c) { return c >= '0' && c <= '9'; }))
            throw ToolError("No object is named \"" + name + "\", use list_objects to see the objects");
        id = std::atoi(name.c_str());
    } else
        throw ToolError("An object reference must be a numeric id from list_objects or an object name");
    if (id < 0 || id >= count)
        throw ToolError("Object " + std::to_string(id) + " does not exist, the project has " + std::to_string(count) + " objects with ids starting at 0");
    return id;
}

std::vector<int> Session::resolve_objects(const json &args, const char *key, bool all_when_missing) const
{
    std::set<int> out;
    if (arg_is_all(args, key) || (!arg_has(args, key) && all_when_missing)) {
        for (int i = 0; i < int(m_model.objects.size()); ++i)
            out.insert(i);
    } else if (arg_required(args, key).is_array()) {
        for (const json &ref : args.at(key))
            out.insert(resolve_object(ref));
    } else
        out.insert(resolve_object(args.at(key)));
    return {out.begin(), out.end()};
}

// -1: all the instances.
int Session::resolve_instance(const json &args, const ModelObject &object) const
{
    const int instance = arg_int(args, "instance", 0);
    if (instance < -1 || instance >= int(object.instances.size()))
        throw ToolError("Instance " + std::to_string(instance) + " does not exist, the object has " + std::to_string(object.instances.size()) + " instances");
    return instance;
}

ModelVolume *Session::resolve_volume(const json &args, ModelObject &object) const
{
    if (!arg_has(args, "volume"))
        return nullptr;
    const int volume = arg_int(args, "volume");
    if (volume < 0 || volume >= int(object.volumes.size()))
        throw ToolError("Volume " + std::to_string(volume) + " does not exist, the object has " + std::to_string(object.volumes.size()) + " volumes");
    return object.volumes[volume];
}

// 1 based filament slots used on a plate.
std::vector<int> Session::plate_filaments(PartPlate *plate)
{
    DynamicPrintConfig full = m_bundle.full_config();
    return plate->get_extruders_under_cli(true, full);
}

bool Session::plate_is_sequential(PartPlate *plate)
{
    PrintSequence seq = plate->get_print_seq();
    if (seq == PrintSequence::ByDefault)
        if (const ConfigOption *opt = m_bundle.prints.get_edited_preset().config.option("print_sequence"))
            seq = PrintSequence(opt->getInt());
    return seq == PrintSequence::ByObject;
}

// Full config to slice a plate, see build_plate_apply_config() of Plater.cpp.
DynamicPrintConfig Session::plate_config(PartPlate *plate, int index)
{
    if (m_tower_auto && !plate_is_sequential(plate)) {
        const std::vector<int> filaments = plate_filaments(plate);
        if (filaments.size() > 1) {
            DynamicPrintConfig full = m_bundle.full_config();
            int                w, d, h;
            m_plates->get_plate_size(w, d, h);
            init_clamped_wipe_tower_pos(full, plate, index, w, d, int(extruder_count()), int(filaments.size()), true);
            m_bundle.project_config.apply_only(full, {"wipe_tower_x", "wipe_tower_y"});
        }
    }

    DynamicPrintConfig config       = m_bundle.full_config(false);
    const auto        *max_nozzles  = config.option<ConfigOptionIntsNullable>("extruder_max_nozzle_count");
    const bool         multi_nozzle = max_nozzles != nullptr && std::any_of(max_nozzles->values.begin(), max_nozzles->values.end(), [](int v) {
        return v > 1 && v != ConfigOptionIntsNullable::nil_value();
    });
    if (extruder_count() > 1 || multi_nozzle) {
        const FilamentMapMode mode = plate->get_real_filament_map_mode(m_bundle.project_config);
        if (is_auto_filament_map_mode(mode)) {
            // The mapping of the previous slicing is a result, not an input.
            plate->clear_filament_map();
            plate->clear_filament_volume_map();
            plate->clear_filament_nozzle_map();
        }
        std::vector<int> maps    = plate->get_real_filament_maps(m_bundle.project_config);
        std::vector<int> volumes = plate->get_filament_volume_maps();
        if (volumes.empty())
            volumes = m_bundle.get_default_nozzle_volume_types_for_filaments(maps);
        config = m_bundle.full_config(false, maps, volumes);
        config.set_key_value("filament_map_mode", new ConfigOptionEnum<FilamentMapMode>(mode));
        if (const std::vector<int> nozzle_maps = plate->get_filament_nozzle_maps(); !nozzle_maps.empty())
            config.option<ConfigOptionInts>("filament_nozzle_map", true)->values = nozzle_maps;
    }
    config.apply(*plate->config());
    return config;
}

// See CLI::run() for the original sequence.
json Session::arrange(int plate_index)
{
    using arrangement::ArrangeParams;
    using arrangement::ArrangePolygon;
    using arrangement::ArrangePolygons;
    if (m_model.objects.empty())
        throw ToolError("The project has no object to arrange");

    DynamicPrintConfig config = m_bundle.full_config();
    PartPlate         *plate  = plate_index >= 0 ? m_plates->get_plate(plate_index) : nullptr;
    ArrangeParams      params;
    ArrangePolygons    selected, unselected;
    std::set<int>      filaments;
    size_t             locked_count = 0;
    params.is_seq_print             = plate_is_sequential(plate != nullptr ? plate : m_plates->get_plate(0));

    if (plate != nullptr) {
        if (plate->is_locked())
            throw ToolError("Plate " + std::to_string(plate_index + 1) + " is locked, unlock it with set_plate_properties first");
        // postprocess_bed_index_for_current_plate() refers to the current plate.
        m_plates->select_plate(plate_index);
    }
    const GlobalFeatureFilaments global_features = GlobalFeatureFilaments::from_full_config(config);
    for (int oi = 0; oi < int(m_model.objects.size()); ++oi) {
        ModelObject *object = m_model.objects[oi];
        bool         used   = false;
        for (int ii = 0; ii < int(object->instances.size()); ++ii) {
            if (plate != nullptr && !plate->contain_instance(oi, ii) && !plate->intersect_instance(oi, ii))
                continue;
            ArrangePolygon ap = get_instance_arrange_poly(object->instances[ii], config);
            if (plate == nullptr && m_plates->preprocess_arrange_polygon(oi, ii, ap, true)) {
                ++locked_count;
                continue;
            }
            ap.itemid = int(selected.size());
            selected.emplace_back(std::move(ap));
            used = true;
        }
        if (used)
            for (const ModelVolume *volume : object->volumes) {
                const std::vector<int> ids = volume->get_extruders(global_features);
                filaments.insert(ids.begin(), ids.end());
            }
    }
    if (selected.empty())
        throw ToolError(plate != nullptr ? "Plate " + std::to_string(plate_index + 1) + " has no object to arrange" : "All the objects are on locked plates");

    // Keep the space of the prime tower.
    int w, d, h;
    m_plates->get_plate_size(w, d, h);
    const bool tower_enabled = config.option("enable_prime_tower") == nullptr || config.opt_bool("enable_prime_tower");
    if (tower_enabled && !params.is_seq_print && filaments.size() > 1) {
        const int first = plate != nullptr ? plate_index : 0;
        const int last  = plate != nullptr ? plate_index : MAX_PLATE_COUNT - 1;
        for (int i = first; i <= last; ++i) {
            const int      valid = std::min(i, m_plates->get_plate_count() - 1);
            ArrangePolygon tower;
            if (m_tower_auto && i == valid)
                tower = init_clamped_wipe_tower_pos(config, m_plates->get_plate(valid), valid, w, d, int(extruder_count()), int(filaments.size()), true);
            else {
                Vec3d pos, size;
                tower = m_plates->get_plate(valid)->estimate_wipe_tower_polygon(config, valid, pos, size, int(extruder_count()), int(filaments.size()), true, true);
            }
            // A single plate is arranged as the first bed.
            tower.bed_idx = plate != nullptr ? 0 : i;
            unselected.emplace_back(std::move(tower));
        }
        if (m_tower_auto)
            m_bundle.project_config.apply_only(config, {"wipe_tower_x", "wipe_tower_y"});
    }
    const bool wrapping = config.option("enable_wrapping_detection") != nullptr && config.opt_bool("enable_wrapping_detection");
    m_plates->preprocess_exclude_areas(unselected, wrapping, plate != nullptr ? 1 : MAX_PLATE_COUNT);

    params.allow_rotations             = false;
    params.avoid_extrusion_cali_region = false;
    params.clearance_height_to_rod     = float(config.opt_float("extruder_clearance_height_to_rod"));
    params.clearance_height_to_lid     = float(config.opt_float("extruder_clearance_height_to_lid"));
    params.cleareance_radius           = float(config.opt_float("extruder_clearance_max_radius"));
    params.printable_height            = float(config.opt_float("printable_height"));
    params.min_obj_distance            = 0;
    if (params.is_seq_print)
        params.bed_shrink_x = params.bed_shrink_y = BED_SHRINK_SEQ_PRINT;
    if (const ConfigOption *structure = config.option("printer_structure"))
        params.align_to_y_axis = PrinterStructure(structure->getInt()) == PrinterStructure::psI3;
    params.progressind = [](unsigned, std::string) {};

    Model::setExtruderParams(config, int(filament_count()));
    arrangement::update_arrange_params(params, config, selected);
    arrangement::update_selected_items_inflation(selected, config, params);
    arrangement::update_unselected_items_inflation(unselected, config, params);
    const Points bed = arrangement::get_shrink_bedpts(config, params);
    m_plates->preprocess_exclude_areas(params.excluded_regions, wrapping, 1, float(scale_(1)));

    arrangement::arrange(selected, unselected, bed, params);

    json not_placed = json::array();
    for (ArrangePolygon &ap : selected) {
        if (plate != nullptr) {
            m_plates->postprocess_bed_index_for_current_plate(ap);
            if (ap.bed_idx != plate_index) {
                not_placed.push_back(ap.name);
                ap.bed_idx = -1;
            }
        } else {
            if (ap.bed_idx == -1)
                not_placed.push_back(ap.name);
            m_plates->postprocess_bed_index_for_selected(ap);
        }
    }
    // Only after the number of plates (hence the number of columns) is final.
    for (ArrangePolygon &ap : selected) {
        m_plates->postprocess_arrange_polygon(ap, true);
        ap.apply();
    }
    for (ModelObject *object : m_model.objects)
        object->invalidate_bounding_box();
    m_plates->rebuild_plates_after_arrangement(plate == nullptr, false, -1);
    invalidate_all();

    json out          = json::object();
    out["arranged"]   = selected.size() - not_placed.size();
    out["not_placed"] = not_placed;
    if (!not_placed.empty())
        out["hint"] = plate != nullptr ? "Not everything fits on this plate, use arrange with plate=\"all\" to spread the objects over several plates" :
                                         "The objects not placed are too large for the plate";
    if (locked_count > 0)
        out["locked_instances_skipped"] = locked_count;
    return out;
}

void Session::clear_project()
{
    m_model.clear_objects();
    m_model.clear_materials();
    m_model.plates_custom_gcodes.clear();
    m_model.clear_assembly_artifacts();
    m_model.design_info.reset();
    m_model.model_info.reset();
    m_model.profile_info.reset();
    m_slice_warnings.clear();
    m_plates->reinit();
    m_project_path.clear();
    m_tower_auto = true;
    m_flush_auto = true;
    persist_dirty_filament();
    // The slots using presets of the project go back to the original preset.
    for (std::string &name : m_bundle.filament_presets)
        if (const Preset *preset = m_bundle.filaments.find_preset(name); preset != nullptr && preset->is_project_embedded)
            if (const Preset *parent = m_bundle.filaments.get_preset_parent(*preset); parent != nullptr && !parent->is_project_embedded)
                name = parent->name;
    m_bundle.reset_project_embedded_presets();
    m_bundle.nozzle_inventory.close_project();
    m_bundle.replace_default_presets();
}

// ---------------------------------------------------------------------------
// Rendering

void Session::render(PartPlate *plate, ThumbnailData &out, unsigned w, unsigned h, View view, bool pick, bool show_bed)
{
    struct Item
    {
        const indexed_triangle_set *its;
        Transform3d                 trafo;
        Rgba                        rgba;
    };
    std::vector<Item> items;
    BoundingBoxf3     box;
    const auto       *colors = m_bundle.project_config.option<ConfigOptionStrings>("filament_colour");
    for (const std::pair<int, int> &ref : plate->get_obj_and_inst_set()) {
        const ModelObject   *object   = m_model.objects[ref.first];
        const ModelInstance *instance = object->instances[ref.second];
        if (!instance->printable || !object->printable)
            continue;
        for (const ModelVolume *volume : object->volumes) {
            if (!volume->is_model_part())
                continue;
            Item item;
            item.its   = &volume->mesh().its;
            item.trafo = instance->get_matrix() * volume->get_matrix();
            if (pick) {
                // Same encoding as the picking pass of GLCanvas3D.
                const size_t id = instance->get_labeled_id();
                item.rgba       = {(unsigned char) (id & 0xff), (unsigned char) ((id >> 8) & 0xff), (unsigned char) ((id >> 16) & 0xff), 255};
            } else {
                const size_t slot = size_t(std::max(1, volume->extruder_id())) - 1;
                item.rgba         = parse_rgb(colors != nullptr && slot < colors->values.size() ? colors->values[slot] : "#00AE42");
            }
            items.emplace_back(std::move(item));
        }
        box.merge(object->instance_bounding_box(size_t(ref.second)));
    }
    const Vec3d         origin = plate->get_origin();
    const Vec2d         size   = plate->get_size();
    const BoundingBoxf3 bed(origin, Vec3d(origin.x() + size.x(), origin.y() + size.y(), origin.z()));
    if (!box.defined || view == View::Top)
        box = bed;
    else if (show_bed)
        box.merge(bed);

    Rasterizer raster(w, h, view, box);
    for (const Item &item : items) {
        std::vector<Vec3d> vertices;
        vertices.reserve(item.its->vertices.size());
        for (const auto &v : item.its->vertices)
            vertices.emplace_back(item.trafo * v.cast<double>());
        for (const auto &t : item.its->indices)
            raster.triangle(vertices[t[0]], vertices[t[1]], vertices[t[2]], item.rgba, !pick);
    }
    if (show_bed) {
        const Rgba   bed_color = {205, 208, 210, 255};
        const double z         = origin.z() - 0.05;
        const Vec3d  p[4]      = {Vec3d(bed.min.x(), bed.min.y(), z), Vec3d(bed.max.x(), bed.min.y(), z), Vec3d(bed.max.x(), bed.max.y(), z), Vec3d(bed.min.x(), bed.max.y(), z)};
        raster.triangle(p[0], p[1], p[2], bed_color, false);
        raster.triangle(p[0], p[2], p[3], bed_color, false);
    }
    raster.store(out);
}

void Session::render_plate_thumbnails()
{
    const unsigned size = 512;
    for (PartPlate *plate : m_plates->get_plate_list()) {
        if (plate->empty()) {
            plate->thumbnail_data.reset();
            plate->no_light_thumbnail_data.reset();
            plate->top_thumbnail_data.reset();
            plate->pick_thumbnail_data.reset();
            continue;
        }
        render(plate, plate->thumbnail_data, size, size, View::Iso, false, false);
        plate->no_light_thumbnail_data.load_from(plate->thumbnail_data);
        render(plate, plate->top_thumbnail_data, size, size, View::Top, false, false);
        render(plate, plate->pick_thumbnail_data, size, size, View::Top, true, false);
    }
}

// ---------------------------------------------------------------------------
// Slicing

// Applies the model and the config to the Print of a plate and validates them. Prepared::error is set when it cannot be sliced.
Session::Prepared Session::prepare_print(int index)
{
    Prepared   out;
    PartPlate *plate  = m_plates->get_plate(index);
    PrintBase *base   = nullptr;
    int        unused = 0;
    out.warnings      = json::array();
    plate->get_print(&base, &out.result, &unused);
    out.print = dynamic_cast<Print *>(base);
    if (out.print == nullptr)
        throw ToolError("Internal error: plate without print");

    const DynamicPrintConfig &printer = printer_config();
    std::vector<double>       extruder_heights;
    if (const auto *opt = dynamic_cast<const ConfigOptionVector<double> *>(printer.option("extruder_printable_height")))
        extruder_heights = opt->values;
    const BuildVolume volume(plate->get_shape(), printer.opt_float("printable_height"), plate->get_extruder_areas(), extruder_heights);
    m_model.curr_plate_index = index;
    const unsigned inside    = m_model.update_print_volume_state(volume);
    for (const ModelObject *object : m_model.objects)
        for (const ModelInstance *instance : object->instances)
            if (object->printable && instance->printable && instance->print_volume_state == ModelInstancePVS_Partly_Outside) {
                out.error = "object \"" + object->name + "\" is partly outside of the print volume, move it (transform_object, arrange) or scale it down";
                return out;
            }
    if (inside == 0) {
        out.error = "no printable object is fully inside of the print volume";
        return out;
    }

    DynamicPrintConfig config = plate_config(plate, index);
    out.is_bbl                = m_vendor == PresetBundle::BBL_BUNDLE || boost::starts_with(config.opt_string("printer_model", true), "Bambu Lab");
    out.print->set_status_silent();
    out.print->restart();
    out.print->set_BBL_Printer(out.is_bbl);
    out.print->apply(m_model, config);
    if (extruder_count() > 1)
        out.print->set_extruder_filament_info(m_bundle.get_extruder_filament_info());

    std::vector<StringObjectException> warnings;
    const StringObjectException        err = out.print->validate(&warnings);
    for (const StringObjectException &warning : warnings)
        if (!warning.string.empty())
            out.warnings.push_back(warning.string);
    if (!err.string.empty()) {
        out.error   = err.string;
        out.setting = err.opt_key;
        return out;
    }
    if (out.print->empty()) {
        out.error = "nothing to print";
        return out;
    }
    Model::setExtruderParams(config, int(filament_count()));
    Model::setPrintSpeedTable(config, out.print->config());
    out.path = plate->get_tmp_gcode_path();
    return out;
}

json Session::run_slice(const std::vector<int> &plates, bool all, bool force, const ProgressFn &progress, const CancelledFn &cancelled)
{
    struct StatusWarning
    {
        std::string text;
        bool        critical;
    };
    json        done   = json::array();
    std::string errors;
    size_t      sliced = 0;

    auto want_cancel  = [&]() { return m_cancel || (cancelled && cancelled()); };
    auto set_progress = [&](size_t i, double percent, const std::string &text) {
        const double total = (double(i) + std::clamp(percent, 0., 100.) / 100.) / double(plates.size()) * 100.;
        std::string  message;
        {
            std::lock_guard<std::mutex> lock(m_progress_mutex);
            m_percent       = total;
            m_slicing_plate = plates[i] + 1;
            if (!text.empty())
                m_progress_text = text;
            message = "Plate " + std::to_string(plates[i] + 1) + ": " + m_progress_text;
        }
        if (progress)
            progress(total, message);
    };
    // Reports a failure: fatal for a single plate, otherwise continue with the next plate.
    auto plate_failed = [&](int index, const std::string &error) {
        const std::string message = "Plate " + std::to_string(index + 1) + ": " + error;
        if (!all)
            throw ToolError("Slicing failed. " + message);
        errors += (errors.empty() ? "" : "\n") + message;
    };

    for (size_t i = 0; i < plates.size(); ++i) {
        const int index = plates[i];
        if (want_cancel())
            throw ToolError("Slicing was cancelled");
        Prepared   prepared;
        PartPlate *plate = nullptr;
        {
            // Not lock_write(): this thread owns the slicing state.
            Lock lock = lock_read();
            plate     = m_plates->get_plate(index);
            if (plate->is_slice_result_valid() && !force) {
                json result              = slice_result(index);
                result["already_sliced"] = true;
                done.push_back(std::move(result));
                ++sliced;
                continue;
            }
            if (all && !plate->has_printable_instances())
                continue;
            plate->update_slice_result_valid_state(false);
            set_progress(i, 0, "Preparing");
            prepared = prepare_print(index);
        }
        if (!prepared.error.empty()) {
            plate_failed(index, prepared.error + (prepared.setting.empty() ? std::string() : " (setting: " + prepared.setting + ")"));
            continue;
        }

        // From here the Print works on its own copy of the model, the session is not locked.
        std::mutex                 warnings_mutex;
        std::vector<StatusWarning> warnings;
        prepared.print->set_status_callback([&](const PrintBase::SlicingStatus &status) {
            if (status.warning_step != -1) {
                if (!status.text.empty() && status.message_type != PrintStateBase::SlicingDefaultNotification) {
                    std::lock_guard<std::mutex> lock(warnings_mutex);
                    warnings.push_back({status.text, status.warning_level == PrintStateBase::WarningLevel::CRITICAL});
                }
                return;
            }
            if (status.percent >= 0)
                set_progress(i, status.percent, status.text);
        });

        std::string       error;
        bool              was_cancelled = false;
        std::atomic<bool> finished{false};
        // Print only polls its own flag.
        std::thread watcher([&]() {
            while (!finished) {
                if (want_cancel())
                    prepared.print->cancel();
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        });
        try {
            prepared.print->process();
            ThumbnailsGeneratorCallback thumbnails;
            if (!prepared.is_bbl)
                // The session model cannot change while slicing.
                thumbnails = [this, plate](const ThumbnailsParams &params) {
                    ThumbnailsList list;
                    for (const Vec2d &size : params.sizes) {
                        list.emplace_back();
                        render(plate, list.back(), unsigned(std::max(1., size.x())), unsigned(std::max(1., size.y())), View::Iso, false, false);
                    }
                    return list;
                };
            prepared.path = prepared.print->export_gcode(prepared.path, prepared.result, thumbnails);
        } catch (const CanceledException &) {
            was_cancelled = true;
        } catch (const SlicingErrors &e) {
            for (const SlicingError &item : e.errors_)
                error += (error.empty() ? "" : "\n") + std::string(item.what());
            if (error.empty())
                error = e.what();
        } catch (const std::exception &e) {
            error = e.what();
        } catch (...) {
            error = "Unknown error";
        }
        finished = true;
        watcher.join();
        prepared.print->finalize();
        prepared.print->set_status_silent();
        prepared.print->restart();
        if (was_cancelled)
            throw ToolError("Slicing was cancelled");
        if (!error.empty()) {
            plate_failed(index, error);
            continue;
        }

        Lock                  lock = lock_read();
        const FilamentMapMode mode = prepared.print->config().filament_map_mode.value;
        if (extruder_count() > 1) {
            // Stored in the 3mf, the printer needs them.
            if (is_auto_filament_map_mode(mode)) {
                plate->set_filament_maps(prepared.print->get_filament_maps());
                plate->set_filament_volume_maps(prepared.print->get_filament_volume_maps());
            }
            if (mode != FilamentMapMode::fmmNozzleManual)
                plate->set_filament_nozzle_maps(prepared.print->get_filament_nozzle_maps());
        }

        json                  all_warnings = prepared.warnings;
        std::set<std::string> seen;
        for (const StatusWarning &warning : warnings)
            if (seen.insert(warning.text).second)
                all_warnings.push_back((warning.critical ? "[critical] " : "") + warning.text);
        m_slice_warnings[prepared.print] = std::move(all_warnings);
        plate->update_slice_result_valid_state(true);
        done.push_back(slice_result(index));
        ++sliced;
        set_progress(i, 100, "Slicing complete");
    }

    if (sliced == 0)
        throw ToolError(errors.empty() ? "No plate has a printable object" : "Slicing failed. " + errors);
    if (!all)
        return done.front();
    json out      = json::object();
    out["plates"] = std::move(done);
    if (!errors.empty())
        out["errors"] = errors;
    return out;
}

json Session::slice_result(int index)
{
    PartPlate *plate = m_plates->get_plate(index);
    json       out   = json::object();
    out["plate"]     = index + 1;
    out["sliced"]    = plate->is_slice_result_valid();
    if (!plate->is_slice_result_valid())
        return out;

    GCodeProcessorResult *result = plate->get_slice_result();
    Print                *print  = plate->fff_print();
    const auto           &stats  = result->print_statistics;
    const auto           &mode   = stats.modes[size_t(PrintEstimatedStatistics::ETimeMode::Normal)];
    out["print_time_seconds"]    = std::lround(mode.time);
    out["print_time"]            = format_duration(mode.time);
    out["prepare_time_seconds"]  = std::lround(mode.prepare_time);
    out["layer_count"]           = mode.layers_times.size();
    out["filament_changes"]      = stats.total_filament_changes;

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
        if (info.id >= 0 && info.id < int(filament_count()))
            item["preset"] = m_bundle.filament_presets[info.id];
        item["used_m"] = round3(info.used_m);
        item["used_g"] = round3(info.used_g);
        filaments.push_back(std::move(item));
    }
    out["filaments"] = std::move(filaments);
    if (extruder_count() > 1)
        out["filament_map"] = plate->get_filament_maps();

    json warnings = json::array();
    if (const auto it = m_slice_warnings.find(print); it != m_slice_warnings.end())
        warnings = it->second;
    for (const GCodeProcessorResult::SliceWarning &warning : result->warnings)
        warnings.push_back(warning.msg + (warning.error_code.empty() ? "" : " (" + warning.error_code + ")"));
    if (const std::string conflict = print->get_conflict_string(); !conflict.empty())
        warnings.push_back("G-code path conflict: " + conflict);
    const int code = result->gcode_check_result.error_code;
    if (code & 0b00011)
        warnings.push_back("Some G-code is in an area not reachable by the assigned extruder");
    if (code & 0b01100)
        warnings.push_back("Some G-code is outside of the printable area or height");
    if (code & 0b10000)
        warnings.push_back("Some G-code is in the wrapping detection area");
    if (code & (1 << 10))
        warnings.push_back("Filament mapping error");
    if (code & (1 << 11))
        warnings.push_back("The print is heavier than recommended for this printer");
    if (result->filament_printable_reuslt.has_value())
        warnings.push_back("Some filaments cannot be printed on plate type " + result->filament_printable_reuslt.plate_name);
    if (result->toolpath_outside)
        warnings.push_back("Some toolpaths are outside of the plate");
    out["warnings"]       = std::move(warnings);
    out["ready_to_print"] = plate->is_slice_result_ready_for_print();
    return out;
}

json Session::slice_status()
{
    std::lock_guard<std::mutex> lock(m_progress_mutex);
    json                        out = json::object();
    out["slicing"]                  = m_slicing.load();
    if (m_slicing) {
        out["percent"] = std::round(m_percent);
        out["plate"]   = m_slicing_plate;
        out["message"] = m_progress_text;
    } else if (!m_last_slice_error.empty())
        out["last_error"] = m_last_slice_error;
    return out;
}

// ---------------------------------------------------------------------------
// 3mf

// plate_index: plate whose G-code is stored, -1 for all of them.
void Session::store_3mf(const std::string &path, int plate_index, bool with_gcode, bool with_model)
{
    DynamicPrintConfig config = m_bundle.full_config_for_3mf();
    // Same as Plater::export_3mf(): without mixed diameters all the slots print with the diameter of the printer.
    if (!multi_nozzle_diameter_mode_enabled(m_bundle.project_config))
        config.option<ConfigOptionStrings>("filament_diameter_map", true)->values.assign(filament_count(), config.opt_string("printer_variant", true));

    render_plate_thumbnails();
    PlateDataPtrs plates;
    m_plates->store_to_3mf_structure(plates, with_gcode, plate_index);
    ScopeGuard release_plates([&plates]() { release_PlateData_list(plates); });

    const auto       *ids              = config.option<ConfigOptionStrings>("filament_ids");
    const auto       *colors           = config.option<ConfigOptionStrings>("filament_colour");
    const auto       *nozzle_diameters = config.option<ConfigOptionFloatsNullable>("nozzle_diameter");
    const std::string model_id         = m_bundle.printers.get_edited_preset().get_printer_type(&m_bundle);

    std::vector<std::unique_ptr<PlateBBoxData>> boxes;
    StoreParams                                 params;
    for (size_t i = 0; i < plates.size(); ++i) {
        PlateData *data        = plates[i];
        PartPlate *plate       = m_plates->get_plate(int(i));
        data->printer_model_id = model_id;
        if (nozzle_diameters != nullptr)
            data->nozzle_diameters = nozzle_diameters->serialize();
        for (FilamentInfo &info : data->slice_filaments_info) {
            std::string display_type;
            info.type = config.get_filament_type(display_type, info.id);
            if (colors != nullptr && !colors->values.empty())
                info.color = colors->get_at(info.id);
            if (ids != nullptr && !ids->values.empty())
                info.filament_id = ids->get_at(info.id);
        }
        params.thumbnail_data.emplace_back(&plate->thumbnail_data);
        params.no_light_thumbnail_data.emplace_back(&plate->no_light_thumbnail_data);
        params.top_thumbnail_data.emplace_back(&plate->top_thumbnail_data);
        params.pick_thumbnail_data.emplace_back(&plate->pick_thumbnail_data);

        // First layer bounding boxes, used by the printer for the adaptive bed leveling.
        boxes.emplace_back(std::make_unique<PlateBBoxData>());
        PlateBBoxData &box = *boxes.back();
        params.id_bboxes.emplace_back(&box);
        if (!with_gcode || !plate->is_slice_result_valid() || (plate_index >= 0 && plate_index != int(i)))
            continue;
        Print *print     = plate->fff_print();
        box.is_seq_print = plate_is_sequential(plate);
        BedType bed_type = plate->get_bed_type();
        if (bed_type == btDefault)
            if (const ConfigOption *opt = config.option("curr_bed_type"))
                bed_type = BedType(opt->getInt());
        box.bed_type       = bed_type_to_gcode_string(bed_type);
        box.first_extruder = int(print->get_tool_ordering().first_extruder());
        if (nozzle_diameters != nullptr && !nozzle_diameters->values.empty())
            box.nozzle_diameter = float(nozzle_diameters->get_at(size_t(std::max(0, box.first_extruder))));
        BoundingBoxf bbox_all;
        const Vec2d  origin(plate->get_origin().x(), plate->get_origin().y());
        for (size_t oi = 0; oi < print->objects().size(); ++oi) {
            PrintObject       *object = print->get_object(oi);
            BBoxData           item;
            const BoundingBoxf bb = unscaled(object->get_first_layer_bbox(item.area, item.layer_height, item.name));
            bbox_all.merge(bb);
            item.area = float(item.area * SCALING_FACTOR * SCALING_FACTOR);
            item.id   = int(object->id().id);
            item.bbox = {bb.min.x(), bb.min.y(), bb.max.x(), bb.max.y()};
            box.bbox_objs.emplace_back(std::move(item));
        }
        if (print->has_wipe_tower()) {
            const std::vector<Point> corners = print->first_layer_wipe_tower_corners();
            if (corners.size() > 2) {
                BoundingBoxf bb = unscaled(BoundingBox(Points{corners[0], corners[2]}));
                bb.min -= origin;
                bb.max -= origin;
                bbox_all.merge(bb);
                BBoxData item;
                item.id           = int(i) + 1000;
                item.name         = "wipe_tower";
                item.area         = 0.f;
                item.layer_height = 0.f;
                item.bbox         = {bb.min.x(), bb.min.y(), bb.max.x(), bb.max.y()};
                box.bbox_objs.emplace_back(std::move(item));
            }
        }
        box.bbox_all = {bbox_all.min.x(), bbox_all.min.y(), bbox_all.max.x(), bbox_all.max.y()};
        for (const FilamentInfo &info : data->slice_filaments_info) {
            box.filament_ids.emplace_back(info.id);
            box.filament_colors.emplace_back(info.color);
        }
    }

    params.path             = path.c_str();
    params.model            = &m_model;
    params.plate_data_list  = plates;
    params.export_plate_idx = plate_index;
    params.project_presets  = m_bundle.get_current_project_embedded_presets();
    params.config           = &config;
    params.strategy         = SaveStrategy::Silence | SaveStrategy::SplitModel | SaveStrategy::ShareMesh | SaveStrategy::Zip64;
    if (with_gcode)
        params.strategy = params.strategy | SaveStrategy::WithGcode;
    if (!with_model)
        params.strategy = params.strategy | SaveStrategy::SkipModel | SaveStrategy::SkipAuxiliary;
    bool success = false;
    try {
        success = store_bbs_3mf(params);
    } catch (const std::exception &e) {
        throw ToolError("Writing " + path + " failed: " + e.what());
    }
    if (!success)
        throw ToolError("Writing " + path + " failed, check that the directory is writable and has enough space");
}

// ---------------------------------------------------------------------------
// JSON

json Session::object_json(int index, bool details)
{
    const ModelObject *object = m_model.objects[index];
    json               out    = json::object();
    out["id"]                 = index;
    out["name"]               = object->name;
    out["printable"]          = object->printable;
    out["filament"]           = object->config.has("extruder") ? std::max(1, object->config.extruder()) : 1;
    json instances            = json::array();
    for (int i = 0; i < int(object->instances.size()); ++i) {
        const ModelInstance *instance = object->instances[i];
        const BoundingBoxf3  box      = object->instance_bounding_box(size_t(i));
        const int            plate    = m_plates->find_instance(index, i);
        json                 item     = json::object();
        item["instance"]              = i;
        if (plate >= 0 && plate < m_plates->get_plate_count()) {
            const Vec3d origin = m_plates->get_plate(plate)->get_origin();
            item["plate"]      = plate + 1;
            item["position"]   = vec3_json(instance->get_offset() - origin);
            if (box.defined) {
                json jbox            = json::object();
                jbox["min"]          = vec3_json(box.min - origin);
                jbox["max"]          = vec3_json(box.max - origin);
                item["bounding_box"] = std::move(jbox);
            }
            if (m_plates->get_plate(plate)->get_obj_and_inst_outside_set().count(std::make_pair(index, i)))
                item["outside_plate_boundary"] = true;
        } else {
            item["plate"]          = nullptr;
            item["position_world"] = vec3_json(instance->get_offset());
        }
        item["rotation_deg"] = vec3_json(instance->get_rotation() * (180. / PI));
        item["scale"]        = vec3_json(instance->get_scaling_factor());
        item["printable"]    = instance->printable;
        if (box.defined)
            item["size"] = vec3_json(box.size());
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
            item["type"]              = volume->is_model_part() ? "part" : volume->is_modifier() ? "modifier" : "other";
            item["filament"]          = std::max(1, volume->extruder_id());
            item["triangles"]         = volume->mesh().facets_count();
            if (const std::vector<std::string> volume_keys = overrides(volume->config); !volume_keys.empty())
                item["settings"] = config_to_json(volume->config.get(), &volume_keys);
            volumes.push_back(std::move(item));
        }
        out["volumes"] = std::move(volumes);
    } else if (!keys.empty())
        out["overridden_settings"] = keys;
    return out;
}

json Session::plate_json(int index)
{
    PartPlate *plate = m_plates->get_plate(index);
    json       out   = json::object();
    out["plate"]     = index + 1;
    out["name"]      = plate->get_plate_name();
    out["current"]   = index == m_plates->get_curr_plate_index();
    out["locked"]    = plate->is_locked();
    json objects     = json::array();
    for (const std::pair<int, int> &ref : plate->get_obj_and_inst_set()) {
        json item        = json::object();
        item["id"]       = ref.first;
        item["instance"] = ref.second;
        item["name"]     = m_model.objects[ref.first]->name;
        if (plate->get_obj_and_inst_outside_set().count(ref))
            item["outside_plate_boundary"] = true;
        objects.push_back(std::move(item));
    }
    out["objects"] = std::move(objects);
    if (!plate->empty())
        out["filaments"] = plate_filaments(plate);
    if (const ConfigOption *opt = plate->config()->option("curr_bed_type"))
        out["bed_type"] = option_to_json(*opt);
    if (const ConfigOption *opt = plate->config()->option("print_sequence"))
        out["print_sequence"] = option_to_json(*opt);
    out["sliced"] = plate->is_slice_result_valid();
    return out;
}

json Session::plates_json()
{
    json out = json::array();
    for (int i = 0; i < m_plates->get_plate_count(); ++i)
        out.push_back(plate_json(i));
    return out;
}

json Session::project_summary()
{
    json objects = json::array();
    for (int i = 0; i < int(m_model.objects.size()); ++i)
        objects.push_back(object_json(i, false));
    json out       = json::object();
    out["objects"] = std::move(objects);
    out["plates"]  = plates_json();
    out["presets"] = current_presets_to_json(m_bundle);
    if (!m_notes.empty())
        out["notes"] = m_notes;
    return out;
}

// ---------------------------------------------------------------------------
// Tools

json Session::tool_status()
{
    json out             = json::object();
    out["application"]   = SLIC3R_APP_NAME;
    out["version"]       = SLIC3R_VERSION;
    out["mode"]          = "headless";
    out["printer_tools"] = "Printer control (send, start, pause, monitor) is not available in headless mode, it requires the MCP server built in the Bambu Studio GUI. "
                           "Use export_3mf to get a file for a printer.";
    out["slice_status"]  = slice_status();
    Lock lock(m_mutex, std::defer_lock);
    if (!lock.try_lock_for(std::chrono::seconds(m_initialized ? 2 : 60))) {
        out["busy"] = true;
        return out;
    }
    if (!m_initialized)
        initialize();
    out["project_file"]  = m_project_path.empty() ? json() : json(m_project_path);
    out["object_count"]  = m_model.objects.size();
    out["plate_count"]   = m_plates->get_plate_count();
    out["current_plate"] = m_plates->get_curr_plate_index() + 1;
    json sliced          = json::array();
    for (int i = 0; i < m_plates->get_plate_count(); ++i)
        if (m_plates->get_plate(i)->is_slice_result_valid())
            sliced.push_back(i + 1);
    out["sliced_plates"] = std::move(sliced);
    out["printer"]       = m_bundle.printers.get_selected_preset_name();
    out["process"]       = m_bundle.prints.get_selected_preset_name();
    out["filaments"]     = m_bundle.filament_presets;
    out["data_dir"]      = has_user_dir() ? json(data_dir()) : json();
    return out;
}

json Session::tool_open_project(const json &args)
{
    const std::string path = input_path(arg_string(args, "path"));
    if (!boost::iends_with(path, ".3mf"))
        throw ToolError("open_project needs a .3mf file, use add_models for other model files");
    Lock lock = lock_write();

    DynamicPrintConfig        loaded;
    ConfigSubstitutionContext substitutions(ForwardCompatibilitySubstitutionRule::Enable);
    PlateDataPtrs             plates;
    std::vector<Preset *>     presets;
    bool                      is_bbl = false;
    Semver                    version;
    ScopeGuard                release([&plates, &presets]() {
        release_PlateData_list(plates);
        for (Preset *preset : presets)
            delete preset;
    });
    Model model;
    try {
        model = Model::read_from_file(path, &loaded, &substitutions,
                                      LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::AddDefaultInstances | LoadStrategy::LoadAuxiliary, &plates, &presets,
                                      &is_bbl, &version);
    } catch (const std::exception &e) {
        throw ToolError("Cannot open " + path + ": " + e.what());
    }

    clear_project();
    const bool use_config = is_bbl && !loaded.empty() && Preset::printer_technology(loaded) == ptFFF && check_project_config(loaded);
    if (use_config) {
        // Presets of the vendor of the project printer.
        std::string vendor = vendor_of_printer(loaded.opt_string("printer_settings_id", true));
        if (const auto *inherits = loaded.option<ConfigOptionStrings>("inherits_group"); vendor.empty() && inherits != nullptr && !inherits->values.empty())
            vendor = vendor_of_printer(inherits->values.back());
        const std::string printer_model = loaded.opt_string("printer_model", true);
        for (const PrinterEntry &entry : m_printer_index)
            if (vendor.empty() && !printer_model.empty() && entry.model == printer_model)
                vendor = entry.vendor;
        if (!vendor.empty())
            load_vendor(vendor);

        // See Plater::priv::load_files().
        DynamicPrintConfig nozzle_keys;
        for (const char *key : {"nozzle_volume_type", "extruder_nozzle_stats", "extruder_nozzle_stats_new", "extruder_nozzle_count", "extruder_nozzle_volume_type",
                                "extruder_nozzle_diameter", "extruder_nozzle_slot"})
            if (loaded.has(key))
                nozzle_keys.apply_only(loaded, {key});
        const bool         multi_diameter = supports_multi_nozzle_diameter_mode(loaded) && multi_nozzle_diameter_mode_enabled(loaded);
        DynamicPrintConfig config;
        config.apply(static_cast<const ConfigBase &>(FullPrintConfig::defaults()));
        config += std::move(loaded);
        Preset::normalize(config);
        try {
            if (!presets.empty())
                m_bundle.load_project_embedded_presets(presets, ForwardCompatibilitySubstitutionRule::Enable);
            m_bundle.load_config_model(fs::path(path).filename().string(), std::move(config), version);
            m_bundle.project_config.opt<ConfigOptionBool>("multi_nozzle_diameter_mode", true)->value = multi_diameter;
            m_bundle.nozzle_inventory.open_project(m_bundle.printers, nozzle_keys);
            m_bundle.update_multi_nozzle_process_values();
            m_bundle.forget_loaded_process_keys();
            m_bundle.update_compatible(PresetSelectCompatibleType::Never);
        } catch (const std::exception &e) {
            throw ToolError("Cannot load the settings of " + path + ": " + e.what());
        }
        // The project carries its own values.
        m_tower_auto = false;
        m_flush_auto = false;
    } else
        m_notes.emplace_back("The file has no usable Bambu Studio settings, only the geometry was loaded. The current presets are kept");

    // The size of the plates first: it defines which objects are on which plate.
    update_plate_shape();
    m_model.remove_backup_path_if_exist();
    m_model = std::move(model);
    if (use_config && !plates.empty())
        m_plates->load_from_3mf_structure(plates, int(filament_count()));
    m_plates->reload_all_objects(false, -1);
    m_plates->select_plate(0);
    sync_filaments();
    if (!use_config)
        arrange(-1);
    // The slicing result stored in the file is not loaded.
    invalidate_all();
    m_project_path = path;

    if (const size_t count = substitutions.unrecogized_keys.size() + substitutions.substitutions.size(); count > 0)
        m_notes.emplace_back("The file was saved by another version, " + std::to_string(count) + " unknown settings or values were ignored or replaced");
    return project_summary();
}

json Session::tool_add_models(const json &args)
{
    std::vector<std::string> paths;
    for (const std::string &path : arg_strings(args, "paths"))
        paths.emplace_back(input_path(path));
    if (paths.empty())
        throw ToolError("Argument \"paths\" must list at least one model file");
    Lock lock = lock_write();

    // Read all the files before changing the project.
    std::vector<std::unique_ptr<Model>> models;
    for (const std::string &path : paths) {
        try {
            const LoadStrategy strategy = LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances;
            if (boost::iends_with(path, ".step") || boost::iends_with(path, ".stp"))
                // Default mesh quality of the GUI.
                models.emplace_back(std::make_unique<Model>(Model::read_from_step(path, strategy, nullptr, nullptr, nullptr, 0.003, 0.5, false)));
            else
                models.emplace_back(std::make_unique<Model>(Model::read_from_file(path, nullptr, nullptr, strategy)));
        } catch (const std::exception &e) {
            throw ToolError("Cannot load " + path + ": " + e.what() + ". Supported formats: 3mf, stl, step, stp, obj, amf, gltf, glb, fbx");
        }
        if (models.back()->objects.empty())
            throw ToolError("Cannot load " + path + ": the file has no object");
    }

    const int                     plate_index = m_plates->get_curr_plate_index();
    const Vec3d                   center      = m_plates->get_plate(plate_index)->get_center_origin();
    const int                     count       = int(filament_count());
    std::set<const ModelObject *> added;
    for (size_t f = 0; f < models.size(); ++f) {
        Model     &model  = *models[f];
        const bool is_3mf = boost::iends_with(paths[f], ".3mf");
        if (!is_3mf) {
            if (model.looks_like_saved_in_meters()) {
                model.convert_from_meters(true);
                m_notes.emplace_back(paths[f] + " seems to be in meters, it was converted to millimeters");
            } else if (model.looks_like_imperial_units()) {
                model.convert_from_imperial_units(true);
                m_notes.emplace_back(paths[f] + " seems to be in inches, it was converted to millimeters");
            }
        }
        // The layout of a 3mf is kept, its center goes to the center of the plate.
        const Vec3d model_center = model.bounding_box().center();
        for (const ModelObject *source : model.objects) {
            ModelObject *object = m_model.add_object(*source);
            added.insert(object);
            if (object->name.empty())
                object->name = fs::path(paths[f]).stem().string();
            if (!is_3mf)
                object->center_around_origin(false);
            for (ModelInstance *instance : object->instances) {
                Vec3d offset = instance->get_offset();
                offset.x()   = is_3mf ? offset.x() + center.x() - model_center.x() : center.x();
                offset.y()   = is_3mf ? offset.y() + center.y() - model_center.y() : center.y();
                instance->set_offset(offset);
            }
            object->invalidate_bounding_box();
            object->ensure_on_bed();
            object->invalidate_bounding_box();
            object->config.set("extruder", object->config.has("extruder") ? std::clamp(object->config.extruder(), 1, count) : 1);
            for (ModelVolume *volume : object->volumes)
                if (volume->config.has("extruder") && volume->config.extruder() > count)
                    volume->config.erase("extruder");
        }
    }
    refresh_objects({plate_index});

    json out = json::object();
    if (arg_bool(args, "auto_arrange", true))
        out["arrange"] = arrange(added.size() == m_model.objects.size() ? -1 : plate_index);
    json objects = json::array();
    for (int i = 0; i < int(m_model.objects.size()); ++i)
        if (added.count(m_model.objects[i]))
            objects.push_back(object_json(i, false));
    out["added"] = std::move(objects);
    if (!m_notes.empty())
        out["notes"] = m_notes;
    return out;
}

json Session::tool_duplicate(const json &args)
{
    Lock      lock  = lock_write();
    const int index = resolve_object(arg_required(args, "object"));
    const int count = arg_int(args, "count", 1);
    if (count < 1 || count > 500)
        throw ToolError("Argument \"count\" must be between 1 and 500");
    ModelObject        *object = m_model.objects[index];
    const std::set<int> plates = plates_of(index);
    auto                shift  = [](ModelInstance *instance, int i) { instance->set_offset(instance->get_offset() + Vec3d(5. * (i + 1), 5. * (i + 1), 0.)); };
    if (arg_bool(args, "as_instances", false)) {
        for (int i = 0; i < count; ++i)
            shift(object->add_instance(*object->instances.front()), i);
        object->invalidate_bounding_box();
    } else {
        for (int i = 0; i < count; ++i) {
            ModelObject *copy = m_model.add_object(*object);
            copy->name        = object->name + "_copy" + std::to_string(i + 1);
            for (ModelInstance *instance : copy->instances)
                shift(instance, i);
            copy->invalidate_bounding_box();
        }
    }
    refresh_objects(plates);
    json out = json::object();
    if (arg_bool(args, "auto_arrange", true))
        out["arrange"] = arrange(plates.empty() ? -1 : *plates.begin());
    json objects = json::array();
    for (int i = 0; i < int(m_model.objects.size()); ++i) {
        json item         = json::object();
        item["id"]        = i;
        item["name"]      = m_model.objects[i]->name;
        item["instances"] = m_model.objects[i]->instances.size();
        objects.push_back(std::move(item));
    }
    out["objects"] = std::move(objects);
    return out;
}

json Session::tool_transform(const json &args)
{
    Lock                 lock   = lock_write();
    const int            index  = resolve_object(arg_required(args, "object"));
    ModelObject         *object = m_model.objects[index];
    const int            which  = resolve_instance(args, *object);
    std::optional<Vec3d> scale, position, translate, rotation, rotate, mirror;
    if (arg_has(args, "scale")) {
        if (args.at("scale").is_number())
            scale = Vec3d::Constant(args.at("scale").get<double>());
        else
            scale = arg_vec3(args, "scale");
        if (scale->minCoeff() <= 0.)
            throw ToolError("Scale factors must be positive, use \"mirror\" to mirror");
    }
    if (arg_has(args, "position"))
        position = arg_vec3(args, "position");
    if (arg_has(args, "translate"))
        translate = arg_vec3(args, "translate");
    if (arg_has(args, "rotation"))
        rotation = arg_vec3(args, "rotation") * (PI / 180.);
    if (arg_has(args, "rotate"))
        rotate = arg_vec3(args, "rotate") * (PI / 180.);
    if (arg_has(args, "mirror"))
        mirror = arg_vec3(args, "mirror");
    if (!scale && !position && !translate && !rotation && !rotate && !mirror && !arg_has(args, "drop_to_bed"))
        throw ToolError("Nothing to do, provide at least one of: position, translate, rotation, rotate, scale, mirror");

    std::set<int> plates = plates_of(index);
    for (int i = 0; i < int(object->instances.size()); ++i) {
        if (which >= 0 && i != which)
            continue;
        ModelInstance *instance = object->instances[i];
        if (position) {
            int plate = m_plates->find_instance(index, i);
            if (plate < 0 || plate >= m_plates->get_plate_count())
                plate = m_plates->get_curr_plate_index();
            instance->set_offset(m_plates->get_plate(plate)->get_origin() + *position);
        }
        if (translate)
            instance->set_offset(instance->get_offset() + *translate);
        if (rotation)
            instance->set_rotation(*rotation);
        if (rotate) {
            const Matrix3d m = (Eigen::AngleAxisd(rotate->z(), Vec3d::UnitZ()) * Eigen::AngleAxisd(rotate->y(), Vec3d::UnitY()) *
                                Eigen::AngleAxisd(rotate->x(), Vec3d::UnitX())).toRotationMatrix();
            instance->rotate(m);
        }
        if (scale)
            instance->set_scaling_factor(*scale);
        if (mirror)
            instance->set_mirror(Vec3d(mirror->x() < 0. ? -1. : 1., mirror->y() < 0. ? -1. : 1., mirror->z() < 0. ? -1. : 1.));
    }
    object->invalidate_bounding_box();
    if (arg_bool(args, "drop_to_bed", true)) {
        object->ensure_on_bed();
        object->invalidate_bounding_box();
    }
    refresh_objects(plates);
    json out      = json::object();
    out["object"] = object_json(index, false);
    return out;
}

json Session::tool_object_settings(const json &args)
{
    Lock         lock   = lock_write();
    const int    index  = resolve_object(arg_required(args, "object"));
    ModelObject *object = m_model.objects[index];
    ModelVolume *volume = resolve_volume(args, *object);
    if (!arg_has(args, "settings") && !arg_has(args, "reset"))
        throw ToolError("Provide \"settings\" to override and / or \"reset\" to remove overrides");

    DynamicPrintConfig config = volume != nullptr ? volume->config.get() : object->config.get();
    json               out    = json::object();
    if (arg_has(args, "reset")) {
        std::vector<std::string> keys;
        if (arg_is_all(args, "reset"))
            keys = config.keys();
        else
            for (const std::string &key : arg_strings(args, "reset"))
                keys.emplace_back(resolve_setting_key(key));
        json removed = json::array();
        for (const std::string &key : keys)
            if (key != "extruder" && config.erase(key))
                removed.push_back(key);
        out["reset"] = std::move(removed);
    }
    if (arg_has(args, "settings"))
        out.update(apply_settings(config, arg_object(args, "settings"), SettingsTarget::Object, &m_bundle.prints.get_edited_preset().config));
    if (volume != nullptr)
        volume->config.assign_config(std::move(config));
    else
        object->config.assign_config(std::move(config));
    refresh_objects(plates_of(index), false);
    out["object"] = object_json(index, true);
    return out;
}

json Session::tool_object_filament(const json &args)
{
    Lock         lock     = lock_write();
    const int    index    = resolve_object(arg_required(args, "object"));
    const int    filament = arg_int(args, "filament");
    ModelObject *object   = m_model.objects[index];
    ModelVolume *volume   = resolve_volume(args, *object);
    if (filament < 1 || size_t(filament) > filament_count())
        throw ToolError("Filament slot " + std::to_string(filament) + " does not exist, the project has " + std::to_string(filament_count()) +
                        " slots numbered from 1. Use set_filaments to add slots");
    if (volume != nullptr)
        volume->config.set("extruder", filament);
    else {
        object->config.set("extruder", filament);
        for (ModelVolume *v : object->volumes)
            v->config.erase("extruder");
    }
    refresh_objects(plates_of(index), false);
    json out      = json::object();
    out["object"] = object_json(index, true);
    return out;
}

json Session::tool_auto_orient(const json &args, ToolContext &ctx)
{
    Lock                   lock    = lock_write();
    const std::vector<int> objects = resolve_objects(args, "objects", true);
    if (objects.empty())
        throw ToolError("The project has no object");
    std::set<int> plates;
    for (size_t i = 0; i < objects.size(); ++i) {
        if (ctx.is_cancelled && ctx.is_cancelled())
            break;
        ModelObject *object = m_model.objects[objects[i]];
        if (ctx.report_progress)
            ctx.report_progress(100. * double(i) / double(objects.size()), "Orienting " + object->name);
        const std::set<int> used = plates_of(objects[i]);
        plates.insert(used.begin(), used.end());
        for (size_t k = 0; k < object->instances.size(); ++k) {
            // orient() looks at the mesh of all the instances together: work on a copy with a single instance.
            Model        copy;
            ModelObject *single = copy.add_object(*object);
            while (single->instances.size() > k + 1)
                single->delete_last_instance();
            while (single->instances.size() > 1)
                single->delete_instance(0);
            orientation::orient(single->instances.front());
            object->instances[k]->set_transformation(single->instances.front()->get_transformation());
        }
        object->invalidate_bounding_box();
        object->ensure_on_bed();
        object->invalidate_bounding_box();
    }
    refresh_objects(plates);
    json list = json::array();
    for (int i : objects)
        list.push_back(object_json(i, false));
    json out       = json::object();
    out["objects"] = std::move(list);
    out["hint"]    = "Run arrange if the objects now overlap";
    return out;
}

json Session::tool_delete_plate(const json &args)
{
    Lock lock = lock_write();
    arg_required(args, "plate");
    const int index = resolve_plate(args);
    if (m_plates->get_plate_count() <= 1)
        throw ToolError("The last plate cannot be deleted, use new_project or delete_objects");
    json deleted = json::array();
    if (!arg_bool(args, "keep_objects", false)) {
        // Copy: ordered by object then instance, deleted from the end.
        const std::set<std::pair<int, int>> refs = m_plates->get_plate(index)->get_obj_and_inst_set();
        for (auto it = refs.rbegin(); it != refs.rend(); ++it) {
            ModelObject *object = m_model.objects[it->first];
            deleted.push_back(object->name);
            if (object->instances.size() > 1)
                object->delete_instance(size_t(it->second));
            else
                m_model.delete_object(size_t(it->first));
        }
        forget_placement();
        refresh_objects({index});
    }
    m_plates->delete_plate(index);
    refresh_objects({});
    json out               = json::object();
    out["deleted_objects"] = std::move(deleted);
    out["plate_count"]     = m_plates->get_plate_count();
    return out;
}

json Session::tool_plate_properties(const json &args)
{
    Lock       lock  = lock_write();
    const int  index = resolve_plate(args);
    PartPlate *plate = m_plates->get_plate(index);
    // Validate before changing anything.
    DynamicPrintConfig       values;
    std::vector<std::string> erased;
    for (const auto &item : {std::make_pair("bed_type", "curr_bed_type"), std::make_pair("print_sequence", "print_sequence")}) {
        if (!arg_has(args, item.first))
            continue;
        if (boost::iequals(arg_string(args, item.first), "default"))
            erased.emplace_back(item.second);
        else
            set_config_value(values, item.second, args.at(item.first));
    }
    if (arg_has(args, "name"))
        plate->set_plate_name(arg_string(args, "name"));
    if (arg_has(args, "locked"))
        plate->lock(arg_bool(args, "locked", false));
    for (const std::string &key : erased)
        plate->config()->erase(key);
    plate->config()->apply(values);
    if (!erased.empty() || !values.empty())
        plate->update_slice_result_valid_state(false);
    return plate_json(index);
}

json Session::tool_move_to_plate(const json &args)
{
    Lock lock = lock_write();
    arg_required(args, "plate");
    const int     index  = resolve_object(arg_required(args, "object"));
    const int     target = resolve_plate(args);
    ModelObject  *object = m_model.objects[index];
    const int     which  = resolve_instance(args, *object);
    std::set<int> plates = plates_of(index);
    plates.insert(target);
    const Vec3d to = m_plates->get_plate(target)->get_center_origin();
    for (int i = 0; i < int(object->instances.size()); ++i) {
        if (which >= 0 && i != which)
            continue;
        ModelInstance *instance = object->instances[i];
        const int      from     = m_plates->find_instance(index, i);
        Vec3d          offset   = instance->get_offset();
        if (from >= 0 && from < m_plates->get_plate_count()) {
            const Vec3d center = m_plates->get_plate(from)->get_center_origin();
            offset.x() += to.x() - center.x();
            offset.y() += to.y() - center.y();
        } else {
            offset.x() = to.x();
            offset.y() = to.y();
        }
        instance->set_offset(offset);
    }
    object->invalidate_bounding_box();
    refresh_objects(plates);
    json out      = json::object();
    out["object"] = object_json(index, false);
    out["hint"]   = "The position relative to the plate is kept, run arrange on the plate if objects overlap";
    return out;
}

json Session::tool_list_presets(const json &args)
{
    const Preset::Type type = preset_type_from_string(arg_string(args, "type"));
    PresetQuery        query;
    query.query           = arg_string(args, "query", "");
    query.user_only       = arg_bool(args, "user_only", false);
    query.compatible_only = arg_bool(args, "compatible_only", type != Preset::TYPE_PRINTER);
    query.limit           = size_t(std::max(1, arg_int(args, "limit", 100)));
    query.offset          = size_t(std::max(0, arg_int(args, "offset", 0)));
    Lock lock             = lock_read();
    if (type != Preset::TYPE_PRINTER)
        return list_presets(m_bundle, type, query);

    // The other vendors are only loaded when one of their printers gets selected.
    const std::vector<std::string> words   = query_words(query.query);
    const std::string              vendor  = arg_string(args, "vendor", "");
    json                           presets = json::array();
    size_t                         total   = 0;
    auto                           add     = [&](json item) {
        if (total++ >= query.offset && presets.size() < query.limit)
            presets.push_back(std::move(item));
    };
    if (vendor.empty())
        for (const Preset &preset : m_bundle.printers)
            if (!preset.is_system && contains_all_words(preset.name + " " + preset.config.opt_string("printer_model"), words))
                add(preset_to_json(m_bundle, preset));
    if (!query.user_only)
        for (const PrinterEntry &entry : m_printer_index) {
            if ((!vendor.empty() && !boost::iequals(vendor, entry.vendor)) || !contains_all_words(entry.name + " " + entry.model + " " + entry.vendor, words))
                continue;
            const Preset *preset = entry.vendor == m_vendor ? m_bundle.printers.find_preset(entry.name) : nullptr;
            json          item   = json::object();
            if (preset != nullptr)
                item = preset_to_json(m_bundle, *preset);
            else {
                item["name"]            = entry.name;
                item["printer_model"]   = entry.model;
                item["nozzle_diameter"] = entry.nozzle;
                item["is_system"]       = true;
                item["selected"]        = false;
            }
            item["vendor"] = entry.vendor;
            add(std::move(item));
        }
    json out       = json::object();
    out["total"]   = total;
    out["presets"] = std::move(presets);
    return out;
}

json Session::tool_select_preset(const json &args)
{
    const Preset::Type type = preset_type_from_string(arg_string(args, "type"));
    const std::string  name = arg_string(args, "name");
    Lock               lock = lock_write();
    json               out  = json::object();
    if (type == Preset::TYPE_FILAMENT) {
        const size_t  slot   = arg_slot(args);
        const Preset &preset = find_preset(m_bundle, type, name);
        if (!preset.is_compatible)
            throw ToolError("Filament preset \"" + preset.name + "\" is not compatible with the selected printer or process, use list_presets with type=filament");
        const std::string found = preset.name;
        persist_dirty_filament();
        m_bundle.set_filament_preset(slot, found);
        sync_filaments();
        invalidate_all();
    } else {
        PresetCollection &collection = preset_collection(m_bundle, type);
        if (const std::vector<std::string> modified = collection.current_dirty_options(); !modified.empty()) {
            if (!arg_bool(args, "discard_changes", true))
                throw ToolError(std::string("The current ") + preset_type_name(type) + " preset has " + std::to_string(modified.size()) +
                                " unsaved modifications. Save them with save_preset or use discard_changes=true");
            out["discarded_modifications"] = modified;
        }
        if (type == Preset::TYPE_PRINTER) {
            if (m_bundle.prints.current_is_dirty())
                m_notes.emplace_back("The process preset had unsaved modifications, they are lost if the process preset had to change");
            select_printer(name);
        } else
            select_process(name);
    }
    out["current"] = current_presets_to_json(m_bundle);
    if (!m_notes.empty())
        out["notes"] = m_notes;
    return out;
}

json Session::tool_set_filaments(const json &args)
{
    const json &list = arg_required(args, "filaments");
    if (!list.is_array() || list.empty())
        throw ToolError("Argument \"filaments\" must be a non empty array of {\"preset\": name, \"color\": \"#RRGGBB\"}");
    if (list.size() > 16)
        throw ToolError("At most 16 filament slots are supported");
    Lock lock = lock_write();
    // Validate everything first.
    std::vector<std::string> presets(list.size()), colors(list.size());
    for (size_t i = 0; i < list.size(); ++i) {
        const json &item = list[i];
        if (item.is_string())
            presets[i] = item.get<std::string>();
        else if (item.is_object()) {
            presets[i] = arg_string(item, "preset", "");
            colors[i]  = arg_string(item, "color", "");
        } else
            throw ToolError("Each entry of \"filaments\" must be an object {\"preset\": name, \"color\": \"#RRGGBB\"}");
        if (!presets[i].empty()) {
            const Preset &preset = find_preset(m_bundle, Preset::TYPE_FILAMENT, presets[i]);
            if (!preset.is_compatible)
                throw ToolError("Filament preset \"" + preset.name + "\" is not compatible with the selected printer or process, use list_presets with type=filament");
            presets[i] = preset.name;
        }
        if (!colors[i].empty())
            colors[i] = normalize_color(colors[i]);
    }
    persist_dirty_filament();
    set_filament_count(list.size());
    for (size_t i = 0; i < list.size(); ++i) {
        if (!presets[i].empty())
            m_bundle.set_filament_preset(i, presets[i]);
        if (!colors[i].empty())
            for (const char *key : {"filament_colour", "filament_multi_colour"})
                if (auto *opt = m_bundle.project_config.option<ConfigOptionStrings>(key); opt != nullptr && i < opt->values.size())
                    opt->values[i] = colors[i];
    }
    sync_filaments();
    invalidate_all();
    json out = current_presets_to_json(m_bundle);
    if (!m_notes.empty())
        out["notes"] = m_notes;
    return out;
}

json Session::tool_get_settings(const json &args)
{
    Lock              lock     = lock_read();
    const std::string category = arg_string(args, "category", "");
    const bool        modified = arg_bool(args, "modified_only", false);
    json              out      = json::object();

    if (const std::vector<std::string> names = arg_strings(args, "keys"); !names.empty()) {
        // Effective values, whatever the owner.
        const DynamicPrintConfig full     = m_bundle.full_config_secure();
        json                     settings = json::object(), errors = json::array();
        for (const std::string &name : names) {
            try {
                const std::string key = resolve_setting_key(name);
                if (const ConfigOption *opt = full.option(key))
                    settings[key] = option_to_json(*opt);
                else
                    errors.push_back(name + ": not used by the current project");
            } catch (const ToolError &e) {
                errors.push_back(e.what());
            }
        }
        out["settings"] = std::move(settings);
        if (!errors.empty())
            out["errors"] = std::move(errors);
        return out;
    }

    if (modified && !arg_has(args, "target")) {
        out["process"] = diff_to_json(m_bundle.prints.get_edited_preset().config, base_config(Preset::TYPE_PRINT, 0));
        out["printer"] = diff_to_json(m_bundle.printers.get_edited_preset().config, base_config(Preset::TYPE_PRINTER, 0));
        json filaments = json::array();
        for (size_t i = 0; i < filament_count(); ++i) {
            json diff = diff_to_json(slot_preset(i).config, base_config(Preset::TYPE_FILAMENT, i));
            if (diff.empty())
                continue;
            json item        = json::object();
            item["slot"]     = i + 1;
            item["settings"] = std::move(diff);
            filaments.push_back(std::move(item));
        }
        out["filaments"] = std::move(filaments);
        json objects     = json::array();
        for (int i = 0; i < int(m_model.objects.size()); ++i) {
            const json object = object_json(i, true);
            if (object["settings"].empty())
                continue;
            json item        = json::object();
            item["id"]       = i;
            item["name"]     = object["name"];
            item["settings"] = object["settings"];
            objects.push_back(std::move(item));
        }
        out["objects"] = std::move(objects);
        return out;
    }

    const SettingsTarget target = target_from_string(arg_string(args, "target", "process"));
    if (target == SettingsTarget::Object)
        throw ToolError("Use list_objects with details=true to read the settings of the objects");
    const size_t              slot   = target == SettingsTarget::Filament ? arg_slot(args) : 0;
    const DynamicPrintConfig &config = target == SettingsTarget::Project  ? m_bundle.project_config :
                                       target == SettingsTarget::Filament ? slot_preset(slot).config :
                                                                            preset_collection(m_bundle, target_preset_type(target)).get_edited_preset().config;
    std::vector<std::string>  keys   = target_keys(target);
    if (!category.empty()) {
        keys = keys_in_category(category, target);
        if (keys.empty()) {
            std::string names;
            for (const std::string &c : categories(target))
                names += (names.empty() ? "" : ", ") + c;
            throw ToolError("Unknown category \"" + category + "\", the categories of " + target_name(target) + " are: " + names);
        }
    }
    out["target"] = target_name(target);
    if (modified && target != SettingsTarget::Project) {
        const json diff     = diff_to_json(config, base_config(target_preset_type(target), slot));
        json       settings = json::object();
        for (const std::string &key : keys)
            if (diff.contains(key))
                settings[key] = diff[key];
        out["settings"] = std::move(settings);
    } else
        out["settings"] = config_to_json(config, &keys);
    return out;
}

json Session::tool_set_settings(const json &args)
{
    const SettingsTarget target = target_from_string(arg_string(args, "target"));
    const json          &values = arg_object(args, "values");
    if (target == SettingsTarget::Object)
        throw ToolError("Use set_object_settings to override settings of an object");
    Lock lock = lock_write();
    json out  = json::object();
    if (target == SettingsTarget::Filament) {
        const size_t      slot = arg_slot(args);
        const std::string name = edit_filament(slot, [&](DynamicPrintConfig &config) { out = apply_settings(config, values, target); });
        out["slot"]            = slot + 1;
        out["preset"]          = name;
    } else if (target == SettingsTarget::Project) {
        DynamicPrintConfig config  = m_bundle.project_config;
        out                        = apply_settings(config, values, target);
        const auto   changed       = [&out](const char *key) { return out["changed"].contains(key); };
        const size_t n             = filament_count(), nozzles = extruder_count();
        const auto   check_size    = [&](const char *key, size_t expected, const char *what) {
            if (changed(key) && static_cast<const ConfigOptionVectorBase *>(config.option(key))->size() != expected)
                throw ToolError(std::string(key) + ": expected " + std::to_string(expected) + " values, " + what);
        };
        for (const char *key : {"filament_colour", "filament_map", "filament_volume_map", "filament_nozzle_map"})
            check_size(key, n, "one per filament slot");
        check_size("flush_volumes_matrix", n * n * nozzles, "filaments x filaments x nozzles");
        check_size("nozzle_volume_type", nozzles, "one per extruder");
        if (changed("filament_colour")) {
            auto *colors = config.option<ConfigOptionStrings>("filament_colour");
            for (std::string &color : colors->values)
                color = normalize_color(color);
            if (auto *multi = config.option<ConfigOptionStrings>("filament_multi_colour"))
                multi->values = colors->values;
        }
        std::vector<int> volume_types;
        if (changed("nozzle_volume_type"))
            volume_types = dynamic_cast<const ConfigOptionVector<int> &>(*config.option("nozzle_volume_type")).values;
        if (changed("wipe_tower_x") || changed("wipe_tower_y"))
            m_tower_auto = false;
        if (changed("flush_volumes_matrix") || changed("flush_volumes_vector"))
            m_flush_auto = false;
        m_bundle.project_config = std::move(config);
        // The nozzle keys are owned by the inventory.
        for (size_t i = 0; i < volume_types.size(); ++i)
            m_bundle.nozzle_inventory.user_set_volume_type(int(i), NozzleVolumeType(volume_types[i]));
        update_flush_volumes();
    } else {
        const Preset::Type type    = target_preset_type(target);
        PresetCollection  &presets = preset_collection(m_bundle, type);
        out                        = apply_settings(presets.get_edited_preset().config, values, target);
        presets.update_dirty();
        if (type == Preset::TYPE_PRINTER) {
            m_bundle.update_multi_material_filament_presets();
            update_plate_shape();
        }
        m_bundle.update_compatible(PresetSelectCompatibleType::Never);
        out["preset"] = presets.get_selected_preset_name();
    }
    if (!out["changed"].empty())
        invalidate_all();
    return out;
}

json Session::tool_reset_settings(const json &args)
{
    const SettingsTarget     target   = target_from_string(arg_string(args, "target"));
    const Preset::Type       type     = target_preset_type(target);
    Lock                     lock     = lock_write();
    const size_t             slot     = type == Preset::TYPE_FILAMENT ? arg_slot(args) : 0;
    const DynamicPrintConfig base     = base_config(type, slot);
    std::vector<std::string> modified = diff_keys(type == Preset::TYPE_FILAMENT ? slot_preset(slot).config : preset_collection(m_bundle, type).get_edited_preset().config, base);
    if (arg_has(args, "keys") && !arg_is_all(args, "keys")) {
        std::vector<std::string> keys;
        for (const std::string &name : arg_strings(args, "keys"))
            if (const std::string key = resolve_setting_key(name); std::find(modified.begin(), modified.end(), key) != modified.end())
                keys.emplace_back(key);
        modified = std::move(keys);
    }
    if (!modified.empty()) {
        auto revert = [&](DynamicPrintConfig &config) {
            for (const std::string &key : modified)
                if (const ConfigOption *opt = base.option(key))
                    config.set_key_value(key, opt->clone());
                else
                    config.erase(key);
        };
        if (type == Preset::TYPE_FILAMENT)
            edit_filament(slot, revert);
        else {
            PresetCollection &presets = preset_collection(m_bundle, type);
            revert(presets.get_edited_preset().config);
            presets.update_dirty();
            if (type == Preset::TYPE_PRINTER) {
                m_bundle.update_multi_material_filament_presets();
                update_plate_shape();
            }
            m_bundle.update_compatible(PresetSelectCompatibleType::Never);
        }
        invalidate_all();
    }
    json out      = json::object();
    out["target"] = target_name(target);
    out["reset"]  = modified;
    return out;
}

json Session::tool_save_preset(const json &args)
{
    const Preset::Type type = preset_type_from_string(arg_string(args, "type"));
    Lock               lock = lock_write();
    if (!has_user_dir())
        throw ToolError("There is no Bambu Studio data directory to save presets to. Restart the server with --datadir DIR, or use export_settings to write a file");
    const size_t      slot    = type == Preset::TYPE_FILAMENT ? arg_slot(args) : 0;
    PresetCollection &presets = preset_collection(m_bundle, type);
    std::string       name    = boost::trim_copy(arg_string(args, "name", ""));
    const std::string source  = type == Preset::TYPE_FILAMENT ? slot_preset(slot).name : presets.get_selected_preset_name();
    if (name.empty()) {
        if (const Preset *preset = presets.find_preset(source); preset == nullptr || !preset->is_user())
            throw ToolError("The current preset \"" + source + "\" is not a user preset, provide \"name\" for the new one");
        name = source;
    }
    if (name.find_first_of("<>[]:/\\|?*\"") != std::string::npos || name.front() == '.')
        throw ToolError("Invalid preset name, the characters <>[]:/\\|?*\" are not allowed");
    bool overwritten = false;
    if (const Preset *existing = presets.find_preset(name)) {
        if (existing->is_system || existing->is_default)
            throw ToolError("\"" + name + "\" is a system preset, choose another name");
        if (existing->is_project_embedded)
            throw ToolError("\"" + name + "\" is the name of a preset embedded in the project, choose another name");
        overwritten = true;
    }
    if (type == Preset::TYPE_FILAMENT) {
        persist_dirty_filament();
        if (presets.get_selected_preset_name() != m_bundle.filament_presets[slot])
            presets.select_preset_by_name(m_bundle.filament_presets[slot], true, true);
        presets.save_current_preset(name);
        m_bundle.set_filament_preset(slot, name);
        sync_filaments();
    } else
        m_bundle.save_changes_for_preset(name, type, {});
    const Preset             *saved = presets.find_preset(name, false, true);
    boost::system::error_code ec;
    if (saved == nullptr || !fs::exists(saved->file, ec))
        throw ToolError("The preset could not be written to " + (saved != nullptr ? saved->file : data_dir()));
    if (type == Preset::TYPE_PRINTER)
        m_user_printer_vendor[name] = m_vendor;
    json out           = json::object();
    out["name"]        = name;
    out["type"]        = preset_type_name(type);
    out["file"]        = saved->file;
    out["overwritten"] = overwritten;
    return out;
}

json Session::tool_import_preset(const json &args)
{
    const std::string path = input_path(arg_string(args, "path"));
    if (!boost::iends_with(path, ".json") && !boost::iends_with(path, ".bbscfg") && !boost::iends_with(path, ".bbsflmt") && !boost::iends_with(path, ".zip"))
        throw ToolError("Unsupported preset file, expected .json, .bbscfg, .bbsflmt or .zip");
    const bool overwrite = arg_bool(args, "overwrite", false);
    Lock       lock      = lock_write();
    if (!has_user_dir())
        throw ToolError("There is no Bambu Studio data directory to import presets to. Restart the server with --datadir DIR");
    persist_dirty_filament();
    std::vector<std::string> files = {path};
    try {
        m_bundle.import_presets(files, [overwrite](const std::string &) { return overwrite ? 1 : 0; }, ForwardCompatibilitySubstitutionRule::Enable);
    } catch (const std::exception &e) {
        throw ToolError("Importing " + path + " failed: " + e.what());
    }
    sync_filaments();
    index_user_printers();
    if (files.empty())
        throw ToolError("Nothing was imported from " + path +
                        ". The file is not a valid preset, its parent preset is missing, or a preset of the same name exists (use overwrite=true)");
    json out        = json::object();
    out["imported"] = files;
    return out;
}

json Session::tool_export_settings(const json &args)
{
    const SettingsTarget target = target_from_string(arg_string(args, "target"));
    const std::string    path   = output_path(arg_string(args, "path"), ".json");
    Lock                 lock   = lock_read();
    if (target == SettingsTarget::Project)
        m_bundle.full_config_secure().save_to_json(path, "project_settings", "project", SLIC3R_VERSION);
    else {
        const Preset::Type type   = target_preset_type(target);
        const Preset      &preset = type == Preset::TYPE_FILAMENT ? slot_preset(arg_slot(args)) : preset_collection(m_bundle, type).get_edited_preset();
        preset.config.save_to_json(path, preset.name, "User", preset.version.to_string());
    }
    boost::system::error_code ec;
    if (!fs::exists(path, ec))
        throw ToolError("Writing " + path + " failed");
    json out    = json::object();
    out["path"] = path;
    return out;
}

json Session::tool_validate(const json &args)
{
    Lock      lock  = lock_write();
    const int index = resolve_plate(args);
    Prepared  prepared;
    prepared.warnings = json::array();
    // Applying to the Print of a sliced plate could drop its result.
    if (!m_plates->get_plate(index)->is_slice_result_valid())
        prepared = prepare_print(index);
    json out        = json::object();
    out["plate"]    = index + 1;
    out["valid"]    = prepared.error.empty();
    out["warnings"] = prepared.warnings;
    if (!prepared.error.empty())
        out["error"] = prepared.error;
    if (!prepared.setting.empty())
        out["setting"] = prepared.setting;
    return out;
}

json Session::tool_slice(const json &args, ToolContext &ctx)
{
    const bool       all   = arg_is_all(args, "plate");
    const bool       force = arg_bool(args, "force", false);
    const bool       wait  = arg_bool(args, "wait", true);
    std::vector<int> plates;

    Lock lock = lock_write();
    plates    = resolve_plates(args);
    if (m_model.objects.empty())
        throw ToolError("The project is empty, use add_models or open_project first");
    if (m_slice_thread.joinable())
        m_slice_thread.join(); // finished, as m_slicing is not set
    {
        std::lock_guard<std::mutex> progress_lock(m_progress_mutex);
        m_cancel        = false;
        m_percent       = 0.;
        m_slicing_plate = plates.front() + 1;
        m_progress_text = "Starting";
        m_last_slice_error.clear();
        m_slicing = true;
    }
    if (!wait) {
        m_slice_thread = std::thread([this, plates, all, force]() {
            std::string error;
            try {
                const json result = run_slice(plates, all, force, nullptr, nullptr);
                error             = result.value("errors", std::string());
            } catch (const std::exception &e) {
                error = e.what();
            }
            std::lock_guard<std::mutex> progress_lock(m_progress_mutex);
            m_last_slice_error = error;
            m_slicing          = false;
        });
        json out       = json::object();
        out["started"] = true;
        out["message"] = "Slicing started. Poll get_slice_status, then read get_slice_result";
        return out;
    }
    lock.unlock();
    ScopeGuard done([this]() { m_slicing = false; });
    return run_slice(plates, all, force, ctx.report_progress, ctx.is_cancelled);
}

json Session::tool_export_gcode(const json &args)
{
    const std::string path  = output_path(arg_string(args, "path"), ".gcode");
    Lock              lock  = lock_write();
    const int         index = resolve_plate(args);
    PartPlate        *plate = m_plates->get_plate(index);
    if (!plate->is_slice_result_valid())
        throw ToolError("Plate " + std::to_string(index + 1) + " is not sliced or its result is outdated, call slice first");
    std::string error;
    if (copy_file(plate->get_slice_result()->filename, path, error, false) != CopyFileResult::SUCCESS)
        throw ToolError("Writing " + path + " failed: " + error);
    json out          = json::object();
    out["path"]       = path;
    out["size_bytes"] = fs::file_size(path);
    const json result = slice_result(index);
    for (const char *key : {"plate", "print_time", "total_weight_g", "warnings"})
        out[key] = result[key];
    return out;
}

json Session::tool_export_3mf(const json &args)
{
    const bool        all    = arg_is_all(args, "plate");
    const bool        sliced = arg_bool(args, "sliced", true);
    const std::string path   = output_path(arg_string(args, "path"), ".3mf");
    Lock              lock   = lock_write();
    if (m_model.objects.empty())
        throw ToolError("The project is empty");
    json out = json::object();
    if (sliced) {
        json plates = json::array();
        for (int index : resolve_plates(args)) {
            PartPlate *plate = m_plates->get_plate(index);
            if (all && !plate->has_printable_instances())
                continue;
            if (!plate->is_slice_result_valid())
                throw ToolError("Plate " + std::to_string(index + 1) + " is not sliced or its result is outdated, call slice first");
            plates.push_back(slice_result(index));
        }
        store_3mf(path, all ? -1 : resolve_plate(args), true, arg_bool(args, "include_model", false));
        out["plates"] = std::move(plates);
    } else
        store_3mf(path, -1, false, true);
    out["path"]       = path;
    out["sliced"]     = sliced;
    out["size_bytes"] = fs::file_size(path);
    return out;
}

json Session::tool_thumbnail(const json &args)
{
    static const std::map<std::string, View> views = {{"iso", View::Iso},   {"top", View::Top},     {"front", View::Front},
                                                      {"left", View::Left}, {"right", View::Right}, {"rear", View::Rear}};
    const auto view = views.find(arg_string(args, "view", "iso"));
    if (view == views.end())
        throw ToolError("Unknown view, use one of: iso, top, front, left, right, rear");
    const int         w    = std::clamp(arg_int(args, "width", 512), 64, 2048), h = std::clamp(arg_int(args, "height", 512), 64, 2048);
    const std::string path = arg_has(args, "path") ? output_path(arg_string(args, "path"), ".png") : std::string();
    ThumbnailData     data;
    int               index = 0;
    {
        Lock lock = lock_read();
        index     = resolve_plate(args);
        render(m_plates->get_plate(index), data, unsigned(w), unsigned(h), view->second, false, true);
    }
    const std::string png = encode_png(data);
    json              out = json::object();
    out["plate"]          = index + 1;
    out["width"]          = w;
    out["height"]         = h;
    if (!path.empty()) {
        boost::nowide::ofstream file(path, std::ios::binary);
        file.write(png.data(), std::streamsize(png.size()));
        file.close();
        if (!file.good())
            throw ToolError("Writing " + path + " failed");
        out["path"] = path;
    }
    json image          = json::object();
    image["type"]       = "image";
    image["data"]       = base64_encode(png);
    image["mimeType"]   = "image/png";
    out["_mcp_content"] = json::array();
    out["_mcp_content"].push_back(std::move(image));
    return out;
}

// ---------------------------------------------------------------------------
// Registration

void Session::register_tools(Server &server)
{
    auto add = [&server](const char *name, const char *title, const std::string &description, json schema, unsigned flags, ToolHandler handler) {
        Tool tool;
        tool.name                    = name;
        tool.title                   = title;
        tool.description             = description;
        tool.input_schema            = std::move(schema);
        tool.annotations.read_only   = (flags & ReadOnly) != 0;
        tool.annotations.destructive = (flags & Destructive) != 0;
        tool.annotations.idempotent  = (flags & Idempotent) != 0;
        tool.handler                 = std::move(handler);
        server.add_tool(std::move(tool));
    };

    // ---- Project ----
    add("get_status", "Get status", "Application version, server mode, current project, selected presets and slicing state.", schema_object(), ReadOnly | Idempotent,
        [this](const json &, ToolContext &) { return tool_status(); });

    add("new_project", "New project", "Closes the current project without saving it and starts an empty one. The selected presets are kept.", schema_object(), Destructive,
        [this](const json &, ToolContext &) {
            Lock lock = lock_write();
            clear_project();
            update_plate_shape();
            sync_filaments();
            return project_summary();
        });

    add("open_project", "Open project",
        "Opens a .3mf project: objects, plates, presets and settings. Replaces the current project without saving it. Use add_models to add files to the current project.",
        schema_object({{"path", prop_string("Path of the .3mf project file.")}}, {"path"}), Destructive,
        [this](const json &args, ToolContext &) { return tool_open_project(args); });

    add("save_project", "Save project",
        "Saves the project (objects, plates, settings and the G-code of the plates with a valid slicing result) to a .3mf file, which can be opened in the Bambu Studio GUI.",
        schema_object({{"path", prop_string("Path of the .3mf file to write, overwritten when it exists. Default: the current project file.")}}), Destructive | Idempotent,
        [this](const json &args, ToolContext &) {
            Lock        lock = lock_write();
            std::string path = arg_string(args, "path", m_project_path);
            if (path.empty())
                throw ToolError("The project has no file yet, provide \"path\"");
            path        = output_path(path, ".3mf");
            bool sliced = false;
            for (PartPlate *plate : m_plates->get_plate_list())
                sliced = sliced || plate->is_slice_result_valid();
            store_3mf(path, -1, sliced, true);
            m_project_path        = path;
            json out              = json::object();
            out["path"]           = path;
            out["includes_gcode"] = sliced;
            out["size_bytes"]     = fs::file_size(path);
            return out;
        });

    // ---- Objects ----
    add("add_models", "Add models", "Imports model files (3mf geometry, stl, step, stp, obj, amf, gltf, glb, fbx) into the current project, on the current plate.",
        schema_object({{"paths", prop_array("Paths of the model files.", prop_string("File path"))},
                       {"auto_arrange", prop_boolean("Arrange after importing. Default true.")}},
                      {"paths"}),
        0, [this](const json &args, ToolContext &) { return tool_add_models(args); });

    add("list_objects", "List objects", "Objects of the project with their instances: plate, position, rotation, scale, size (mm), filament slot and overridden settings.",
        schema_object({{"details", prop_boolean("Include the parts (volumes), triangle counts and the values of the overridden settings. Default false.")}}), ReadOnly | Idempotent,
        [this](const json &args, ToolContext &) {
            Lock lock    = lock_read();
            json objects = json::array();
            for (int i = 0; i < int(m_model.objects.size()); ++i)
                objects.push_back(object_json(i, arg_bool(args, "details", false)));
            json out       = json::object();
            out["count"]   = objects.size();
            out["objects"] = std::move(objects);
            return out;
        });

    add("delete_objects", "Delete objects", "Removes objects from the project. The ids of the remaining objects change.",
        schema_object({{"objects", prop_any("Array of object ids / names, or the string \"all\".")}}, {"objects"}), Destructive,
        [this](const json &args, ToolContext &) {
            Lock                   lock    = lock_write();
            const std::vector<int> objects = resolve_objects(args, "objects", false);
            std::set<int>          plates;
            json                   names = json::array();
            for (int i : objects) {
                const std::set<int> used = plates_of(i);
                plates.insert(used.begin(), used.end());
                names.push_back(m_model.objects[i]->name);
            }
            for (auto it = objects.rbegin(); it != objects.rend(); ++it)
                m_model.delete_object(size_t(*it));
            forget_placement();
            refresh_objects(plates);
            json out         = json::object();
            out["deleted"]   = std::move(names);
            out["remaining"] = m_model.objects.size();
            return out;
        });

    add("duplicate_object", "Duplicate object", "Adds copies of an object, then arranges its plate.",
        schema_object({{"object", prop_any(OBJECT_REF_DESC)},
                       {"count", prop_integer("Number of copies to add. Default 1.")},
                       {"as_instances", prop_boolean("Add instances sharing the settings of the object rather than independent objects. Default false.")},
                       {"auto_arrange", prop_boolean("Arrange the plate afterwards. Default true.")}},
                      {"object"}),
        0, [this](const json &args, ToolContext &) { return tool_duplicate(args); });

    add("transform_object", "Transform object",
        "Moves, rotates and / or scales an object instance. Positions are in mm relative to the origin (front left corner) of the plate holding the instance; "
        "angles in degrees. Afterwards the object is dropped onto the bed unless drop_to_bed=false.",
        schema_object({{"object", prop_any(OBJECT_REF_DESC)},
                       {"instance", prop_integer("Instance index, default 0. Use -1 for all the instances.")},
                       {"position", prop_array("Absolute position [x, y, z] of the instance origin (usually its center) relative to its plate origin.", prop_number("mm"))},
                       {"translate", prop_array("Relative move [dx, dy, dz].", prop_number("mm"))},
                       {"rotation", prop_array("Absolute rotation [rx, ry, rz] (Euler XYZ).", prop_number("degrees"))},
                       {"rotate", prop_array("Relative rotation [rx, ry, rz] on top of the current one, around the world axes.", prop_number("degrees"))},
                       {"scale", prop_any("Absolute scale factor: a number (uniform, 1 = original size) or [sx, sy, sz].")},
                       {"mirror", prop_array("Mirror flags per axis, e.g. [-1, 1, 1] mirrors along X.", prop_number("1 or -1"))},
                       {"drop_to_bed", prop_boolean("Put the lowest point of the object on the bed afterwards. Default true.")}},
                      {"object"}),
        0, [this](const json &args, ToolContext &) { return tool_transform(args); });

    add("set_object_properties", "Set object properties", "Renames an object or excludes it from printing.",
        schema_object({{"object", prop_any(OBJECT_REF_DESC)},
                       {"name", prop_string("New name.")},
                       {"printable", prop_boolean("false excludes the object from slicing without deleting it.")}},
                      {"object"}),
        Idempotent, [this](const json &args, ToolContext &) {
            Lock         lock   = lock_write();
            const int    index  = resolve_object(arg_required(args, "object"));
            ModelObject *object = m_model.objects[index];
            if (arg_has(args, "name"))
                object->name = arg_string(args, "name");
            if (arg_has(args, "printable")) {
                object->printable = arg_bool(args, "printable", true);
                for (ModelInstance *instance : object->instances)
                    instance->printable = object->printable;
                refresh_objects(plates_of(index), false);
            }
            json out      = json::object();
            out["object"] = object_json(index, false);
            return out;
        });

    add("set_object_settings", "Set object settings",
        "Overrides process settings (e.g. layer_height, wall_loops, sparse_infill_density, enable_support) for one object or one of its parts, or removes overrides. "
        "Use search_settings with target=object to find the keys.",
        schema_object({{"object", prop_any(OBJECT_REF_DESC)},
                       {"volume", prop_integer("Part (volume) index from list_objects with details, to override the settings of one part only.")},
                       {"settings", prop_object("Map of setting key to value.")},
                       {"reset", prop_any("Array of setting keys to remove from the overrides, or the string \"all\".")}},
                      {"object"}),
        Idempotent, [this](const json &args, ToolContext &) { return tool_object_settings(args); });

    add("set_object_filament", "Set object filament", "Assigns a filament slot to an object or to one of its parts.",
        schema_object({{"object", prop_any(OBJECT_REF_DESC)},
                       {"filament", prop_integer("Filament slot number starting at 1 (see get_current_presets).")},
                       {"volume", prop_integer("Part (volume) index: only this part gets the filament. Default: the whole object.")}},
                      {"object", "filament"}),
        Idempotent, [this](const json &args, ToolContext &) { return tool_object_filament(args); });

    add("auto_orient", "Auto orient", "Rotates objects to the orientation with the best printability (less overhang, larger contact with the bed).",
        schema_object({{"objects", prop_any("Array of object ids / names. Default: all the objects.")}}), 0,
        [this](const json &args, ToolContext &ctx) { return tool_auto_orient(args, ctx); });

    // ---- Plates ----
    add("list_plates", "List plates", "Build plates with their objects, filaments, plate specific options and slicing state.", schema_object(), ReadOnly | Idempotent,
        [this](const json &, ToolContext &) {
            Lock lock = lock_read();
            int  w, d, h;
            m_plates->get_plate_size(w, d, h);
            json off_plate = json::array();
            for (int i = 0; i < int(m_model.objects.size()); ++i)
                for (int k = 0; k < int(m_model.objects[i]->instances.size()); ++k) {
                    if (const int plate = m_plates->find_instance(i, k); plate >= 0 && plate < m_plates->get_plate_count())
                        continue;
                    json item        = json::object();
                    item["id"]       = i;
                    item["instance"] = k;
                    item["name"]     = m_model.objects[i]->name;
                    off_plate.push_back(std::move(item));
                }
            json out                         = json::object();
            out["plate_size"]                = json::array({w, d, h});
            out["plates"]                    = plates_json();
            out["objects_outside_of_plates"] = std::move(off_plate);
            return out;
        });

    add("add_plate", "Add plate", "Adds an empty build plate and makes it the current plate.", schema_object({{"name", prop_string("Optional plate name.")}}), 0,
        [this](const json &args, ToolContext &) {
            Lock      lock  = lock_write();
            const int index = m_plates->create_plate(true);
            if (index < 0)
                throw ToolError("The maximum number of plates is reached");
            m_plates->select_plate(index);
            if (arg_has(args, "name"))
                m_plates->get_plate(index)->set_plate_name(arg_string(args, "name"));
            refresh_objects({});
            return plate_json(index);
        });

    add("delete_plate", "Delete plate", "Deletes a build plate and the objects placed on it.",
        schema_object({{"plate", prop_integer("Plate number starting at 1.")}, {"keep_objects", prop_boolean("Keep the objects, outside of the plates. Default false.")}}, {"plate"}),
        Destructive, [this](const json &args, ToolContext &) { return tool_delete_plate(args); });

    add("select_plate", "Select plate", "Makes a plate the current plate, the default of the other tools.",
        schema_object({{"plate", prop_integer("Plate number starting at 1.")}}, {"plate"}), Idempotent, [this](const json &args, ToolContext &) {
            Lock lock = lock_write();
            arg_required(args, "plate");
            const int index = resolve_plate(args);
            m_plates->select_plate(index);
            return plate_json(index);
        });

    add("set_plate_properties", "Set plate properties", "Changes the name, lock state, bed type or print sequence of one plate.",
        schema_object({{"plate", prop_integer(PLATE_DESC)},
                       {"name", prop_string("Plate name.")},
                       {"locked", prop_boolean("Locked plates are skipped by arrange.")},
                       {"bed_type", prop_string("Bed type of this plate, a value of the curr_bed_type setting such as \"Textured PEI Plate\", or \"default\" to follow the project.")},
                       {"print_sequence", prop_string("\"by layer\", \"by object\", or \"default\" to follow the process settings.")}}),
        Idempotent, [this](const json &args, ToolContext &) { return tool_plate_properties(args); });

    add("move_object_to_plate", "Move object to plate", "Moves an object to another plate, keeping its position relative to the plate.",
        schema_object({{"object", prop_any(OBJECT_REF_DESC)},
                       {"plate", prop_integer("Destination plate number starting at 1.")},
                       {"instance", prop_integer("Instance index, default 0. Use -1 for all the instances.")}},
                      {"object", "plate"}),
        Idempotent, [this](const json &args, ToolContext &) { return tool_move_to_plate(args); });

    add("arrange", "Arrange",
        "Places objects automatically without overlap. With \"all\" the objects of all the unlocked plates are redistributed, adding and removing plates as needed. "
        "Object ids can change.",
        schema_object({{"plate", prop_any("Plate number starting at 1, or \"all\". Default: the current plate.")}}), 0, [this](const json &args, ToolContext &) {
            Lock lock     = lock_write();
            json out      = arrange(arg_is_all(args, "plate") ? -1 : resolve_plate(args));
            out["plates"] = plates_json();
            return out;
        });

    // ---- Presets ----
    add("list_presets", "List presets",
        "Printer, process (print quality) or filament presets. Process and filament presets depend on the selected printer: select the printer first.",
        schema_object({{"type", prop_enum("Preset type.", {"printer", "process", "filament"})},
                       {"query", prop_string("Words which must all appear in the name / filament type / vendor / printer model, e.g. \"X1 Carbon 0.4\" or \"PETG\".")},
                       {"compatible_only", prop_boolean("Only presets compatible with the selected printer. Default true for process and filament.")},
                       {"user_only", prop_boolean("Only presets created by the user. Default false.")},
                       {"vendor", prop_string("Printer vendor, e.g. \"BBL\" (Bambu Lab), \"Prusa\", \"Creality\" (type=printer only).")},
                       {"limit", prop_integer("Maximum number of results, default 100.")},
                       {"offset", prop_integer("Number of results to skip, default 0.")}},
                      {"type"}),
        ReadOnly | Idempotent, [this](const json &args, ToolContext &) { return tool_list_presets(args); });

    add("get_current_presets", "Get current presets", "Selected printer, process and filaments (one per slot, with colors), bed type and the modified settings.", schema_object(),
        ReadOnly | Idempotent, [this](const json &, ToolContext &) {
            Lock lock = lock_read();
            return current_presets_to_json(m_bundle);
        });

    add("select_preset", "Select preset",
        "Selects the printer, process or filament preset. Changing the printer replaces incompatible process and filament presets by the defaults of the printer.",
        schema_object({{"type", prop_enum("Preset type.", {"printer", "process", "filament"})},
                       {"name", prop_string("Preset name, e.g. \"Bambu Lab X1 Carbon 0.4 nozzle\", \"0.20mm Standard @BBL X1C\", \"Bambu PLA Basic @BBL X1C\".")},
                       {"slot", prop_integer("Filament slot number starting at 1 (type=filament only). Default 1.")},
                       {"discard_changes", prop_boolean("Discard unsaved modifications of the current preset. Default true.")}},
                      {"type", "name"}),
        Idempotent, [this](const json &args, ToolContext &) { return tool_select_preset(args); });

    add("set_filaments", "Set filaments", "Defines all the filament slots of the project: their number, presets and colors.",
        schema_object({{"filaments", prop_array("One entry per filament slot, slot 1 first. An omitted preset or color keeps the one of the slot.",
                                                schema_object({{"preset", prop_string("Filament preset name (see list_presets type=filament).")}, {"color", prop_string("Color as #RRGGBB.")}}))}},
                      {"filaments"}),
        Idempotent, [this](const json &args, ToolContext &) { return tool_set_filaments(args); });

    add("save_preset", "Save preset", "Saves the current settings, modifications included, as a user preset in the Bambu Studio data directory.",
        schema_object({{"type", prop_enum("Which settings to save.", {"process", "filament", "printer"})},
                       {"name", prop_string("Name of the user preset. Default: overwrite the current user preset.")},
                       {"slot", prop_integer("Filament slot whose settings are saved (type=filament only). Default 1.")}},
                      {"type"}),
        Destructive | Idempotent, [this](const json &args, ToolContext &) { return tool_save_preset(args); });

    add("import_preset_file", "Import preset file", "Imports user presets from a .json preset or a .bbscfg / .bbsflmt / .zip bundle into the Bambu Studio data directory.",
        schema_object({{"path", prop_string("Path of the preset file.")}, {"overwrite", prop_boolean("Replace existing user presets of the same name. Default false.")}}, {"path"}),
        Destructive, [this](const json &args, ToolContext &) { return tool_import_preset(args); });

    add("export_settings", "Export settings", "Writes the current settings of one group to a .json file, or all of them with target=project.",
        schema_object({{"target", prop_enum("Settings group.", {"process", "filament", "printer", "project"})},
                       {"path", prop_string("Path of the .json file to write, overwritten when it exists.")},
                       {"slot", prop_integer("Filament slot (target=filament only). Default 1.")}},
                      {"target", "path"}),
        Destructive | Idempotent, [this](const json &args, ToolContext &) { return tool_export_settings(args); });

    // ---- Settings ----
    add("search_settings", "Search settings", "Finds slicing settings by keywords in their key, label, tooltip and category, e.g. \"infill density\", \"support\", \"bed temperature\".",
        schema_object({{"query", prop_string("Search words. Empty lists everything (use with target / category).")},
                       {"target", prop_enum("Restrict to the settings of one group.", {"process", "filament", "printer", "project", "object"})},
                       {"category", prop_string("Restrict to a category, e.g. \"Quality\", \"Strength\", \"Speed\", \"Support\".")},
                       {"limit", prop_integer("Maximum number of results, default 30.")},
                       {"offset", prop_integer("Results to skip, default 0.")}}),
        ReadOnly | Idempotent, [this](const json &args, ToolContext &) {
            SettingsQuery query;
            query.query    = arg_string(args, "query", "");
            query.target   = arg_string(args, "target", "");
            query.category = arg_string(args, "category", "");
            query.limit    = size_t(std::max(1, arg_int(args, "limit", 30)));
            query.offset   = size_t(std::max(0, arg_int(args, "offset", 0)));
            Lock                     lock = lock_read();
            const DynamicPrintConfig full = m_bundle.full_config_secure();
            return search_settings(query, &full);
        });

    add("describe_settings", "Describe settings",
        "Full description of settings: type, unit, allowed range or enum values, default, tooltip, owner group, whether it can be overridden per object, and the current value.",
        schema_object({{"keys", prop_array("Setting keys, e.g. [\"layer_height\", \"sparse_infill_pattern\"].", prop_string("Setting key"))}}, {"keys"}), ReadOnly | Idempotent,
        [this](const json &args, ToolContext &) {
            arg_required(args, "keys");
            Lock                     lock     = lock_read();
            const DynamicPrintConfig full     = m_bundle.full_config_secure();
            json                     settings = json::array();
            for (const std::string &key : arg_strings(args, "keys")) {
                try {
                    settings.push_back(describe_setting(key, &full));
                } catch (const ToolError &e) {
                    json item     = json::object();
                    item["key"]   = key;
                    item["error"] = e.what();
                    settings.push_back(std::move(item));
                }
            }
            json out        = json::object();
            out["settings"] = std::move(settings);
            return out;
        });

    add("get_settings", "Get settings",
        "Current values of settings. Give \"keys\" for the effective values, or a target (optionally with a category), or modified_only for the differences with the saved presets.",
        schema_object({{"keys", prop_array("Setting keys to read.", prop_string("Setting key"))},
                       {"target", prop_enum("Return all the settings of one group. Default process.", {"process", "filament", "printer", "project"})},
                       {"category", prop_string("With target: only this category (e.g. \"Strength\").")},
                       {"slot", prop_integer("Filament slot (target=filament only). Default 1.")},
                       {"modified_only", prop_boolean("Only settings modified relative to the saved presets, with their saved value. Without target: all the groups and objects.")}}),
        ReadOnly | Idempotent, [this](const json &args, ToolContext &) { return tool_get_settings(args); });

    add("set_settings", "Set settings",
        "Changes slicing settings for the project, without modifying the saved presets (see save_preset). All the values are checked first: when one is wrong nothing is changed. "
        "Sliced plates have to be sliced again.",
        schema_object({{"target", prop_enum("Group owning the keys. process: quality, strength, speed and support settings. filament: material settings of one slot. "
                                            "printer: machine settings. project: bed type (curr_bed_type), filament colors, flush volumes, prime tower position, filament to nozzle mapping.",
                                            {"process", "filament", "printer", "project"})},
                       {"values", prop_object("Map of setting key to value, e.g. {\"layer_height\": 0.16, \"sparse_infill_density\": \"25%\", \"enable_support\": true}. "
                                              "For settings with one value per extruder variant a single value applies to all of them.")},
                       {"slot", prop_integer("Filament slot number starting at 1 (target=filament only). Default 1.")}},
                      {"target", "values"}),
        Idempotent, [this](const json &args, ToolContext &) { return tool_set_settings(args); });

    add("reset_settings", "Reset settings", "Reverts modified settings to the values of the saved preset.",
        schema_object({{"target", prop_enum("Group to revert.", {"process", "filament", "printer"})},
                       {"keys", prop_array("Setting keys to revert. Default: all the modified settings of the target.", prop_string("Setting key"))},
                       {"slot", prop_integer("Filament slot number starting at 1 (target=filament only). Default 1.")}},
                      {"target"}),
        Idempotent, [this](const json &args, ToolContext &) { return tool_reset_settings(args); });

    add("set_bed_type", "Set bed type", "Sets the default bed (plate surface) type of the project, which selects the bed temperatures.",
        schema_object({{"bed_type", prop_string("Bed type: \"Cool Plate\", \"Engineering Plate\", \"High Temp Plate\", \"Textured PEI Plate\", \"Supertack Plate\"...")}}, {"bed_type"}),
        Idempotent, [this](const json &args, ToolContext &) {
            json forwarded                       = json::object();
            forwarded["target"]                  = "project";
            forwarded["values"]                  = json::object();
            forwarded["values"]["curr_bed_type"] = arg_string(args, "bed_type");
            return tool_set_settings(forwarded);
        });

    // ---- Slicing ----
    add("validate", "Validate", "Checks whether a plate can be sliced with the current settings, without slicing. Returns the blocking error and the warnings.",
        schema_object({{"plate", prop_integer(PLATE_DESC)}}), ReadOnly | Idempotent, [this](const json &args, ToolContext &) { return tool_validate(args); });

    add("slice", "Slice", "Slices a plate or all the plates and returns print time, filament usage, cost and warnings. Can take minutes for large models: use wait=false if calls time out.",
        schema_object({{"plate", prop_any("Plate number starting at 1, or \"all\". Default: the current plate.")},
                       {"wait", prop_boolean("Wait for the end of the slicing. Default true. With false poll get_slice_status.")},
                       {"force", prop_boolean("Slice again even when a valid result exists. Default false.")}}),
        Idempotent, [this](const json &args, ToolContext &ctx) { return tool_slice(args, ctx); });

    add("get_slice_status", "Get slice status", "Progress of the running slicing, or the error of the last one started with wait=false.", schema_object(), ReadOnly | Idempotent,
        [this](const json &, ToolContext &) { return slice_status(); });

    add("cancel_slice", "Cancel slice", "Stops the running slicing.", schema_object(), Idempotent, [this](const json &, ToolContext &) {
        json out = json::object();
        if (!m_slicing) {
            out["cancelled"] = false;
            out["message"]   = "No slicing is running";
            return out;
        }
        cancel_slicing();
        for (int i = 0; i < 100 && m_slicing; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        out["cancelled"]      = true;
        out["still_stopping"] = m_slicing.load();
        return out;
    });

    add("get_slice_result", "Get slice result", "Print time, layer count, filament usage per slot, cost, filament changes and warnings of sliced plates.",
        schema_object({{"plate", prop_any("Plate number starting at 1, or \"all\". Default: the current plate.")}}), ReadOnly | Idempotent, [this](const json &args, ToolContext &) {
            Lock lock = lock_read();
            if (!arg_is_all(args, "plate"))
                return slice_result(resolve_plate(args));
            json plates = json::array();
            for (int i : resolve_plates(args))
                plates.push_back(slice_result(i));
            json out      = json::object();
            out["plates"] = std::move(plates);
            return out;
        });

    add("export_gcode", "Export G-code", "Writes the G-code of a sliced plate to a .gcode file. Bambu Lab printers need export_3mf instead.",
        schema_object({{"path", prop_string("Path of the .gcode file to write, overwritten when it exists.")}, {"plate", prop_integer(PLATE_DESC)}}, {"path"}), Destructive | Idempotent,
        [this](const json &args, ToolContext &) { return tool_export_gcode(args); });

    add("export_3mf", "Export 3MF", "Writes a sliced .gcode.3mf package, the file format printed by Bambu Lab printers, or the unsliced project with sliced=false.",
        schema_object({{"path", prop_string("Path of the file to write (.gcode.3mf or .3mf), overwritten when it exists.")},
                       {"plate", prop_any("Plate number starting at 1, or \"all\". Default: the current plate. Sliced export only.")},
                       {"sliced", prop_boolean("Export the G-code. Default true.")},
                       {"include_model", prop_boolean("Also include the model geometry in the sliced file. Default false.")}},
                      {"path"}),
        Destructive | Idempotent, [this](const json &args, ToolContext &) { return tool_export_3mf(args); });

    add("get_plate_thumbnail", "Get plate thumbnail", "Renders the objects of a plate as a PNG image, to check placement and orientation.",
        schema_object({{"plate", prop_integer(PLATE_DESC)},
                       {"view", prop_enum("Camera angle. Default iso.", {"iso", "top", "front", "left", "right", "rear"})},
                       {"width", prop_integer("Image width in pixels, 64..2048. Default 512.")},
                       {"height", prop_integer("Image height in pixels, 64..2048. Default 512.")},
                       {"path", prop_string("Optional: also write the PNG to this file.")}}),
        ReadOnly | Idempotent, [this](const json &args, ToolContext &) { return tool_thumbnail(args); });
}

const char *const INSTRUCTIONS =
    "Bambu Studio 3D printing slicer, headless. Typical workflow: list_presets type=printer and select_preset to choose the printer, then process and filament "
    "presets (or set_filaments for several materials); add_models or open_project; adjust settings with search_settings and set_settings; arrange; slice; then "
    "export_3mf (Bambu Lab printers) or export_gcode. Plates and filament slots are numbered from 1, object ids from 0. Lengths are in mm. "
    "The project only lives in memory: use save_project to keep it. Sending files to printers requires the MCP server of the GUI application.";

volatile std::sig_atomic_t g_stop = 0;
void                       on_stop_signal(int) { g_stop = 1; }

} // namespace

void claim_stdout_for_mcp(int argc, const char *const *argv)
{
    for (int i = 1; i < argc; ++i)
        if (argv[i] != nullptr && (std::strcmp(argv[i], "--mcp") == 0 || std::strcmp(argv[i], "--mcp=1") == 0)) {
            claim_stdout();
            return;
        }
}

int run_headless(const HeadlessOptions &options)
{
    claim_stdout();
    if (g_rpc_fd < 0) {
        std::cerr << "MCP: cannot duplicate stdout" << std::endl;
        return 1;
    }

    // An explicit data directory is created, the one of the GUI is only used when it exists.
    boost::system::error_code ec;
    if (!options.datadir.empty())
        set_data_dir(fs::absolute(fs::path(options.datadir)).make_preferred().string());
    if (!data_dir().empty())
        fs::create_directories(data_dir(), ec);
    else if (const std::string dir = default_data_dir(); !dir.empty() && fs::is_directory(dir, ec))
        set_data_dir(dir);

    int     result = 0;
    Session session;
    Server  server("bambu-studio", SLIC3R_VERSION, INSTRUCTIONS);
    session.register_tools(server);
    // Load the presets while the client initializes.
    std::thread preload([&session]() { session.preload(); });

    if (options.http_port > 0) {
        std::signal(SIGINT, on_stop_signal);
        std::signal(SIGTERM, on_stop_signal);
        HttpOptions http;
        http.port  = unsigned(options.http_port);
        http.token = options.token;
        HttpTransport transport(server, http);
        std::string   error;
        if (transport.start(&error)) {
            std::cerr << "MCP server listening on http://" << http.bind_address << ":" << transport.port() << http.endpoint
                      << (http.token.empty() ? " (no token)" : "") << std::endl;
            while (!g_stop)
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            server.shutdown();
            session.cancel_slicing();
            transport.stop();
        } else {
            std::cerr << "MCP: cannot listen on port " << options.http_port << ": " << error << std::endl;
            result = 1;
        }
    } else {
#ifndef _WIN32
        // A client closing its end of the pipe must not kill the process before the cleanup.
        std::signal(SIGPIPE, SIG_IGN);
#endif
        result = run_stdio(server, 0, g_rpc_fd);
        server.shutdown();
    }
    session.cancel_slicing();
    preload.join();
    return result;
}

} // namespace MCP
} // namespace Slic3r
