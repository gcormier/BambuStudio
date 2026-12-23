// MCP server running inside the Bambu Studio GUI: service lifecycle, UI thread
// marshalling and the tool set driving the live session (project, objects,
// plates, presets, settings, slicing, export). Printer tools live in
// McpGuiPrinter.cpp.

#include "McpGui.hpp"
#include "McpSettings.hpp"
#include "McpResults.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <set>
#include <thread>

#include <boost/algorithm/string.hpp>
#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>
#include <boost/log/trivial.hpp>
#include <boost/uuid/uuid.hpp>
#include <boost/uuid/uuid_generators.hpp>
#include <boost/uuid/uuid_io.hpp>

#include <wx/modalhook.h>
#include <wx/msgdlg.h>
#include <wx/stattext.h>

#include <miniz.h>

#include "libslic3r/libslic3r.h"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Orient.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/ProjectTask.hpp"
#include "libslic3r/Thread.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/GCode/ThumbnailData.hpp"

#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Tab.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/ObjectDataViewModel.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GLToolbar.hpp"
#include "slic3r/GUI/Selection.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/Event.hpp"
#include "slic3r/GUI/PresetComboBoxes.hpp"
#include "slic3r/GUI/BackgroundSlicingProcess.hpp"
#include "slic3r/GUI/Jobs/Job.hpp"

namespace fs = boost::filesystem;

namespace Slic3r {
namespace MCP {

using namespace Slic3r::GUI;

namespace {

// ---------------------------------------------------------------------------
// UI thread marshalling
// ---------------------------------------------------------------------------

struct CallState
{
    std::mutex              mutex;
    std::condition_variable cv;
    bool                    done      = false;
    bool                    failed    = false;
    bool                    abandoned = false; // the waiter gave up, do not run
    bool                    running   = false; // fn is executing on the UI thread: the waiter must not leave
    json                    result;
    std::string             error;
};

// Set while the service is stopping: wakes and fails all the waiters.
std::atomic<bool> g_stopping{false};

std::mutex                            g_pending_mutex;
std::set<std::shared_ptr<CallState>>  g_pending;

// State below is only touched on the UI thread.
struct UiState
{
    bool                               in_call = false;
    std::deque<std::function<void()>>  deferred;
    std::vector<json>                  suppressed_dialogs;
    std::chrono::steady_clock::time_point suppress_until{};

    // Slicing started through MCP.
    bool        slice_active = false;
    bool        slice_all    = false;
    int         slice_plate  = -1;
    int         slice_percent = 0;
    std::string slice_text;
    std::vector<json> slice_events; // one per EVT_PROCESS_COMPLETED

    Plater     *bound_plater = nullptr;
};
UiState g_ui;

// Collects the texts shown by a dialog, best effort.
void collect_texts(wxWindow *win, std::string &out, int depth = 0)
{
    if (win == nullptr || depth > 6 || out.size() > 600)
        return;
    for (wxWindow *child : win->GetChildren()) {
        if (auto *st = dynamic_cast<wxStaticText *>(child)) {
            std::string t = into_u8(st->GetLabel());
            if (!t.empty()) {
                if (!out.empty()) out += " | ";
                out += t;
            }
        }
        collect_texts(child, out, depth + 1);
    }
}

// While MCP work is in flight nobody may be in front of the screen to answer
// a modal dialog, and a blocked UI thread would hang every tool call. The
// hook skips such dialogs with a conservative answer and records them so the
// agent learns what was asked.
class DialogHook : public wxModalDialogHook
{
public:
    int Enter(wxDialog *dialog) override
    {
        const bool suppress = g_ui.in_call || g_ui.slice_active || std::chrono::steady_clock::now() < g_ui.suppress_until;
        if (!suppress || dialog == nullptr)
            return wxID_NONE;

        int answer = wxID_OK;
        const bool has_yes    = dialog->FindWindow(wxID_YES) != nullptr;
        const bool has_no     = dialog->FindWindow(wxID_NO) != nullptr;
        const bool has_cancel = dialog->FindWindow(wxID_CANCEL) != nullptr;
        if (has_yes && has_no && has_cancel)
            answer = wxID_NO;  // "save changes?" style prompts: do not save, go on
        else if (has_yes)
            answer = wxID_YES; // plain confirmation
        else if (dialog->FindWindow(wxID_OK) == nullptr && has_cancel)
            answer = wxID_CANCEL;

        json j;
        j["title"] = into_u8(dialog->GetTitle());
        std::string text;
        if (auto *md = dynamic_cast<wxMessageDialogBase *>(dialog))
            text = into_u8(md->GetMessage());
        else
            collect_texts(dialog, text);
        if (text.size() > 600) text.resize(600);
        j["text"]   = text;
        j["answer"] = answer == wxID_OK ? "ok" : answer == wxID_YES ? "yes" : answer == wxID_NO ? "no" : "cancel";
        if (g_ui.suppressed_dialogs.size() < 20)
            g_ui.suppressed_dialogs.push_back(std::move(j));
        BOOST_LOG_TRIVIAL(info) << "MCP: suppressed modal dialog '" << into_u8(dialog->GetTitle()) << "': " << text;
        return answer;
    }
    void Exit(wxDialog *) override {}
};

void bind_events(Plater *plater);

// Runs one marshalled call on the UI thread.
void execute_on_ui(const std::shared_ptr<CallState> &state, const std::function<json()> &fn)
{
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->abandoned)
            return;
        // From here on the waiter stays until done: fn may reference its stack.
        state->running = true;
    }
    json        result;
    std::string error;
    bool        failed = false;
    g_ui.in_call = true;
    try {
        if (g_stopping || wxGetApp().is_closing())
            throw ToolError("Bambu Studio is closing.");
        if (wxGetApp().is_recreating_gui())
            throw ToolError("Bambu Studio is rebuilding its user interface, retry in a moment.");
        Plater *plater = wxGetApp().plater();
        if (plater != nullptr) {
            bind_events(plater);
            if (plater->is_loading_project())
                throw ToolError("Bambu Studio is busy loading a project, retry in a moment.");
        }
        result = fn();
    } catch (const ToolError &e) {
        failed = true;
        error  = e.what();
    } catch (const std::exception &e) {
        failed = true;
        error  = std::string("Internal error: ") + e.what();
    } catch (...) {
        failed = true;
        error  = "Internal error: unknown exception";
    }
    g_ui.in_call = false;
    // Error dialogs are frequently deferred with CallAfter: keep suppressing for a short while.
    g_ui.suppress_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);

    if (!g_ui.suppressed_dialogs.empty()) {
        if (!failed && result.is_object()) {
            result["suppressed_dialogs"] = g_ui.suppressed_dialogs;
            g_ui.suppressed_dialogs.clear();
        } else if (failed) {
            for (const json &d : g_ui.suppressed_dialogs)
                error += "\nDialog suppressed: [" + d.value("title", "") + "] " + d.value("text", "");
            g_ui.suppressed_dialogs.clear();
        }
        // otherwise kept for the next object result
    }

    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->done   = true;
        state->failed = failed;
        state->result = std::move(result);
        state->error  = std::move(error);
    }
    state->cv.notify_all();
}

// Entry point of the CallAfter lambda. Calls arriving while another call is
// executing (nested event loops: progress dialogs, modal loops) are queued and
// run when the outer call returns.
void dispatch_on_ui(std::shared_ptr<CallState> state, std::function<json()> fn)
{
    if (g_ui.in_call) {
        g_ui.deferred.emplace_back([state, fn]() { execute_on_ui(state, fn); });
        return;
    }
    execute_on_ui(state, fn);
    while (!g_ui.deferred.empty() && !g_ui.in_call) {
        std::function<void()> next = std::move(g_ui.deferred.front());
        g_ui.deferred.pop_front();
        next();
    }
}

void fail_pending_calls()
{
    std::lock_guard<std::mutex> lock(g_pending_mutex);
    for (const auto &state : g_pending) {
        {
            std::lock_guard<std::mutex> l(state->mutex);
            if (!state->done && !state->running) {
                state->abandoned = true;
                state->done      = true;
                state->failed    = true;
                state->error     = "Bambu Studio MCP server is stopping.";
            }
        }
        state->cv.notify_all();
    }
}

} // namespace

json run_on_ui(const std::function<json()> &fn, int timeout_seconds)
{
    if (is_main_thread_active())
        throw ToolError("Internal error: run_on_ui() called on the UI thread.");
    if (g_stopping || wxGetApp().is_closing())
        throw ToolError("Bambu Studio is closing.");

    auto state = std::make_shared<CallState>();
    {
        std::lock_guard<std::mutex> lock(g_pending_mutex);
        g_pending.insert(state);
    }
    std::function<json()> fn_copy = fn;
    wxGetApp().CallAfter([state, fn_copy]() { dispatch_on_ui(state, fn_copy); });

    bool timed_out = false;
    {
        std::unique_lock<std::mutex> lock(state->mutex);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(std::max(1, timeout_seconds));
        // The timeout only covers the time spent queued. Once fn runs on the UI thread we wait for it,
        // since it may reference the stack of the calling tool handler. When the application closes
        // while fn is still running (nested event loop), leave after a grace period instead of
        // blocking the shutdown forever.
        std::chrono::steady_clock::time_point closing_since{};
        while (!state->done) {
            state->cv.wait_for(lock, std::chrono::milliseconds(250));
            if (state->done)
                break;
            const auto now     = std::chrono::steady_clock::now();
            const bool closing = g_stopping || wxGetApp().is_closing();
            if (state->running) {
                if (closing) {
                    if (closing_since == std::chrono::steady_clock::time_point{})
                        closing_since = now;
                    else if (now - closing_since > std::chrono::seconds(15)) {
                        state->abandoned = true;
                        state->done      = true;
                        state->failed    = true;
                        state->error     = "Bambu Studio is closing.";
                    }
                }
                continue;
            }
            if (closing) {
                state->abandoned = true;
                state->done      = true;
                state->failed    = true;
                state->error     = "Bambu Studio is closing.";
            } else if (now >= deadline) {
                state->abandoned = true;
                timed_out        = true;
                break;
            }
        }
    }
    {
        std::lock_guard<std::mutex> lock(g_pending_mutex);
        g_pending.erase(state);
    }
    if (timed_out)
        throw ToolError("Timed out after " + std::to_string(timeout_seconds) +
                        " s waiting for the Bambu Studio user interface. It may be busy or blocked by a dialog. "
                        "The operation was not performed.");
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->failed)
        throw ToolError(state->error);
    return std::move(state->result);
}

bool wait_on_ui(const std::function<bool()> &predicate, int timeout_ms, ToolContext &ctx)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(0, timeout_ms));
    for (;;) {
        bool ok = run_on_ui([&predicate]() { return json(predicate()); }).get<bool>();
        if (ok)
            return true;
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        if (ctx.is_cancelled && ctx.is_cancelled())
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
}

namespace {

// ---------------------------------------------------------------------------
// Helpers running on the UI thread
// ---------------------------------------------------------------------------

Plater *the_plater()
{
    Plater *p = wxGetApp().plater();
    if (p == nullptr)
        throw ToolError("Bambu Studio is not ready yet (no plater).");
    return p;
}

PresetBundle &the_bundle()
{
    PresetBundle *pb = wxGetApp().preset_bundle;
    if (pb == nullptr)
        throw ToolError("Bambu Studio is not ready yet (presets not loaded).");
    return *pb;
}

json vec3_json(const Vec3d &v, double scale = 1.0)
{
    auto r = [scale](double x) { return std::round(x * scale * 1000.0) / 1000.0; };
    return json::array({r(v.x()), r(v.y()), r(v.z())});
}

Vec3d arg_vec3(const json &args, const char *key)
{
    const json &v = args.at(key);
    if (!v.is_array() || v.size() != 3 || !v[0].is_number() || !v[1].is_number() || !v[2].is_number())
        throw ToolError(std::string("Argument '") + key + "' must be an array of three numbers [x, y, z].");
    return Vec3d(v[0].get<double>(), v[1].get<double>(), v[2].get<double>());
}

// Resolves an object reference (0-based index, numeric string or exact name).
int resolve_object(const json &ref)
{
    Model &model = wxGetApp().model();
    const int count = int(model.objects.size());
    int idx = -1;
    if (ref.is_number_integer() || ref.is_number_unsigned())
        idx = ref.get<int>();
    else if (ref.is_number())
        idx = int(ref.get<double>());
    else if (ref.is_string()) {
        const std::string s = ref.get<std::string>();
        bool numeric = !s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
        if (numeric)
            idx = std::atoi(s.c_str());
        else {
            int found = -1, matches = 0;
            for (int i = 0; i < count; ++i)
                if (model.objects[i]->name == s) { found = i; ++matches; }
            if (matches == 1)
                return found;
            if (matches > 1)
                throw ToolError("Several objects are named '" + s + "', use the numeric object id from list_objects.");
            throw ToolError("No object named '" + s + "'. Use list_objects to see the objects.");
        }
    } else
        throw ToolError("An object reference must be the numeric id from list_objects or the object name.");
    if (idx < 0 || idx >= count)
        throw ToolError("Object id " + std::to_string(idx) + " does not exist (the project has " + std::to_string(count) +
                        " objects, ids are 0-based). Use list_objects.");
    return idx;
}

std::vector<int> resolve_objects(const json &args, const char *key, bool all_when_missing)
{
    std::vector<int> out;
    if (!args.contains(key) || args.at(key).is_null()) {
        if (!all_when_missing)
            throw ToolError(std::string("Missing required argument '") + key + "'.");
        for (size_t i = 0; i < wxGetApp().model().objects.size(); ++i)
            out.push_back(int(i));
        return out;
    }
    const json &v = args.at(key);
    if (v.is_string() && v.get<std::string>() == "all") {
        for (size_t i = 0; i < wxGetApp().model().objects.size(); ++i)
            out.push_back(int(i));
        return out;
    }
    if (v.is_array())
        for (const json &e : v) out.push_back(resolve_object(e));
    else
        out.push_back(resolve_object(v));
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

// Plates are numbered from 1 as in the user interface. Returns the 0-based index.
// Missing argument: current plate.
int resolve_plate(const json &args, const char *key = "plate")
{
    GUI::PartPlateList &list = the_plater()->get_partplate_list();
    if (!args.contains(key) || args.at(key).is_null())
        return list.get_curr_plate_index();
    const json &v = args.at(key);
    if (v.is_string() && (v.get<std::string>() == "current" || v.get<std::string>().empty()))
        return list.get_curr_plate_index();
    int n = arg_int(args, key);
    if (n < 1 || n > list.get_plate_count())
        throw ToolError("Plate " + std::to_string(n) + " does not exist (plates are numbered 1.." + std::to_string(list.get_plate_count()) + ").");
    return n - 1;
}

bool arg_is_all(const json &args, const char *key)
{
    return args.contains(key) && args.at(key).is_string() && args.at(key).get<std::string>() == "all";
}

std::string bed_type_name(BedType type)
{
    const ConfigOptionDef *def = print_config_def.get("curr_bed_type");
    if (def != nullptr && def->enum_keys_map != nullptr)
        for (const auto &kv : *def->enum_keys_map)
            if (kv.second == int(type))
                return kv.first;
    return std::to_string(int(type));
}

json object_json(int obj_idx, bool details)
{
    return object_to_json(wxGetApp().model(), the_plater()->get_partplate_list(), obj_idx, details);
}

json objects_json(bool details)
{
    json arr = json::array();
    for (size_t i = 0; i < wxGetApp().model().objects.size(); ++i)
        arr.push_back(object_json(int(i), details));
    return arr;
}

json plate_json(int idx)
{
    GUI::PartPlateList &list  = the_plater()->get_partplate_list();
    PartPlate          *plate = list.get_plate(idx);
    json j = plate_to_json(wxGetApp().model(), list, idx, plate != nullptr ? plate->get_extruders() : std::vector<int>());
    if (plate != nullptr) {
        // The plate bed type falls back to the project bed type.
        j["bed_type"]           = bed_type_name(plate->get_bed_type(true));
        j["has_object_outside"] = plate->has_outside_object();
    }
    return j;
}

json plates_json()
{
    GUI::PartPlateList &list = the_plater()->get_partplate_list();
    json arr = json::array();
    for (int i = 0; i < list.get_plate_count(); ++i)
        arr.push_back(plate_json(i));
    return arr;
}

json plate_slice_json(int idx)
{
    Plater *p = the_plater();
    json    j = plate_slice_result_to_json(p->get_partplate_list(), idx, the_bundle());
    if (!j.value("sliced", false) && p->get_process_completed_with_error() == idx)
        j["last_slice_failed"] = true;
    return j;
}

json slice_status_json()
{
    Plater *p = the_plater();
    json j;
    const bool slicing = p->is_background_process_slicing();
    j["slicing"] = slicing;
    if (slicing || g_ui.slice_active) {
        j["percent"] = g_ui.slice_percent;
        j["message"]          = g_ui.slice_text;
        j["plate"]   = p->get_partplate_list().get_curr_plate_index() + 1;
    }
    GUI::PartPlateList &list = p->get_partplate_list();
    json plates = json::array();
    for (int i = 0; i < list.get_plate_count(); ++i) {
        PartPlate *plate = list.get_plate(i);
        json jp;
        jp["plate"]  = i + 1;
        jp["sliced"] = plate->is_slice_result_valid();
        jp["has_printable_objects"] = plate->has_printable_instances();
        plates.push_back(std::move(jp));
    }
    j["plates"] = std::move(plates);
    return j;
}

json project_json()
{
    Plater *p = the_plater();
    json j;
    j["name"]         = into_u8(p->get_project_name());
    j["file"]         = into_u8(p->get_project_filename(".3mf"));
    j["modified"]     = p->is_project_dirty();
    j["object_count"] = wxGetApp().model().objects.size();
    j["plate_count"]  = p->get_partplate_list().get_plate_count();
    j["current_plate"] = p->get_partplate_list().get_curr_plate_index() + 1;
    return j;
}

// Same shape as the headless project summary, plus the project file information.
json project_summary_json()
{
    json j;
    j["objects"] = objects_json(false);
    j["plates"]  = plates_json();
    j["presets"] = current_presets_to_json(the_bundle());
    j["project"] = project_json();
    return j;
}

// Shows the Prepare tab with the 3D editor canvas (undo / redo and the selection only work there).
void show_prepare_view()
{
    Plater *p = the_plater();
    if (p->is_view3D_shown())
        return;
    if (wxGetApp().mainframe != nullptr)
        wxGetApp().mainframe->select_tab(size_t(MainFrame::tp3DEditor));
    p->select_view_3D("3D");
}

// Refresh after an object geometry / placement change.
void refresh_object(int obj_idx)
{
    Plater      *p   = the_plater();
    ModelObject *obj = wxGetApp().model().objects[obj_idx];
    obj->invalidate_bounding_box();
    for (size_t i = 0; i < obj->instances.size(); ++i)
        p->get_partplate_list().notify_instance_update(obj_idx, int(i));
    if (wxGetApp().obj_list() != nullptr)
        wxGetApp().obj_list()->update_plate_values_for_items();
    p->changed_object(obj_idx);
    p->object_list_changed();
}

void invalidate_all_plates()
{
    for (PartPlate *plate : the_plater()->get_partplate_list().get_plate_list())
        if (plate != nullptr)
            plate->update_slice_result_valid_state(false);
}

Tab *the_tab(Preset::Type type)
{
    Tab *tab = wxGetApp().get_tab(type);
    if (tab == nullptr)
        throw ToolError("Bambu Studio settings tab is not available.");
    return tab;
}

void refresh_filament_combos()
{
    Sidebar &sb = the_plater()->sidebar();
    for (PlaterPresetComboBox *combo : sb.combos_filament())
        if (combo != nullptr)
            combo->update();
}

// Selects the filament preset of a slot (0-based) the way the sidebar combo does.
void select_filament_preset(size_t slot, const std::string &name)
{
    Plater       *p  = the_plater();
    PresetBundle &pb = the_bundle();
    pb.set_filament_preset(slot, name);
    p->sidebar().refresh_filament_diameter_buttons(true);
    if (pb.filament_presets.size() <= 1) {
        the_tab(Preset::TYPE_FILAMENT)->select_preset(name);
    } else {
        auto &combos = p->sidebar().combos_filament();
        if (slot < combos.size() && combos[slot] != nullptr)
            combos[slot]->update();
    }
    p->on_config_change(pb.full_config());
    p->update_project_dirty_from_presets();
    pb.export_selections(*wxGetApp().app_config);
}

void set_filament_color(size_t slot, const std::string &color_in)
{
    Plater       *p     = the_plater();
    PresetBundle &pb    = the_bundle();
    std::string   color = normalize_color(color_in);
    DynamicPrintConfig &cfg = pb.project_config;
    auto *head_opt = cfg.option<ConfigOptionStrings>("filament_colour");
    if (head_opt == nullptr || slot >= head_opt->values.size())
        throw ToolError("Filament slot " + std::to_string(slot + 1) + " does not exist.");
    DynamicPrintConfig new_cfg;
    auto *head = static_cast<ConfigOptionStrings *>(head_opt->clone());
    head->values[slot] = color;
    new_cfg.set_key_value("filament_colour", head);
    if (auto *opt = cfg.option<ConfigOptionStrings>("filament_multi_colour")) {
        auto *pack = static_cast<ConfigOptionStrings *>(opt->clone());
        if (slot < pack->values.size()) pack->values[slot] = color;
        new_cfg.set_key_value("filament_multi_colour", pack);
    }
    if (auto *opt = cfg.option<ConfigOptionStrings>("filament_colour_type")) {
        auto *ctype = static_cast<ConfigOptionStrings *>(opt->clone());
        if (slot < ctype->values.size()) ctype->values[slot] = "1"; // single color
        new_cfg.set_key_value("filament_colour_type", ctype);
    }
    cfg.apply(new_cfg);
    p->on_config_change(new_cfg);
    wxCommandEvent *evt = new wxCommandEvent(EVT_FILAMENT_COLOR_CHANGED);
    evt->SetInt(int(slot));
    wxQueueEvent(p, evt);
}

json do_select_preset(Preset::Type type, const std::string &name_in, int slot1, bool discard_changes)
{
    Plater       *p  = the_plater();
    PresetBundle &pb = the_bundle();
    const std::string name = find_preset(pb, type, name_in).name;
    json out;
    out["type"]   = preset_type_name(type);
    out["preset"] = name;

    if (type == Preset::TYPE_FILAMENT) {
        const size_t n = pb.filament_presets.size();
        if (slot1 < 1 || size_t(slot1) > n)
            throw ToolError("Filament slot " + std::to_string(slot1) + " does not exist (the project has " + std::to_string(n) +
                            " filaments, slots are numbered from 1). Use set_filaments to change the number of filaments.");
        if (Preset *preset = pb.filaments.find_preset(name, false))
            preset->is_visible = true;
        select_filament_preset(size_t(slot1 - 1), name);
        out["slot"] = slot1;
    } else {
        PresetCollection &coll = preset_collection(pb, type);
        if (coll.get_edited_preset().name == name && !coll.current_is_dirty()) {
            out["unchanged"] = true;
            out["current"]   = current_presets_to_json(pb);
            return out;
        }
        if (coll.current_is_dirty()) {
            if (!discard_changes)
                throw ToolError("The current " + std::string(preset_type_name(type)) + " preset has unsaved modifications (" +
                                std::to_string(coll.current_dirty_options().size()) +
                                " settings). Save them with save_preset, or call select_preset with discard_changes=true.");
            out["discarded_modifications"] = coll.current_dirty_options();
            coll.discard_current_changes();
        }
        if (Preset *preset = coll.find_preset(name, false))
            preset->is_visible = true;
        Tab *tab = the_tab(type);
        bool ok = true;
        if (type == Preset::TYPE_PRINTER) {
            pb.physical_printers.unselect_printer();
            p->update_objects_position_when_select_preset([&]() {
                ok = tab->select_preset(name);
                p->on_config_change(pb.full_config());
            });
        } else {
            ok = tab->select_preset(name);
            p->on_config_change(pb.full_config());
        }
        if (!ok || coll.get_edited_preset().name != name)
            throw ToolError("Bambu Studio refused to switch to preset '" + name + "' (current: '" + coll.get_edited_preset().name + "').");
        if (type == Preset::TYPE_PRINTER) {
            // Coming from the generic built in defaults (fresh profile), follow the printer's own default
            // process and filament the way the setup wizard does. They are compatible with every printer,
            // so the compatibility update leaves them selected.
            const DynamicPrintConfig &printer_cfg = pb.printers.get_edited_preset().config;
            if (pb.prints.get_edited_preset().is_default) {
                const std::string def = printer_cfg.opt_string("default_print_profile");
                if (Preset *preset = def.empty() ? nullptr : pb.prints.find_preset(def, false)) {
                    preset->is_visible = true;
                    the_tab(Preset::TYPE_PRINT)->select_preset(def);
                }
            }
            const auto *def_filaments = printer_cfg.option<ConfigOptionStrings>("default_filament_profile");
            if (def_filaments != nullptr && !def_filaments->values.empty()) {
                for (size_t i = 0; i < pb.filament_presets.size(); ++i) {
                    const Preset *current = pb.filaments.find_preset(pb.filament_presets[i], false);
                    if (current != nullptr && !current->is_default)
                        continue;
                    const std::string def = def_filaments->values[std::min(i, def_filaments->values.size() - 1)];
                    if (Preset *preset = def.empty() ? nullptr : pb.filaments.find_preset(def, false)) {
                        preset->is_visible = true;
                        select_filament_preset(i, def);
                    }
                }
            }
            p->on_config_change(pb.full_config());
        }
    }
    invalidate_all_plates();
    out["current"] = current_presets_to_json(pb);
    return out;
}

// Applies edited values to the preset shown by a settings tab.
json apply_to_tab(Preset::Type type, SettingsTarget target, const json &values)
{
    Plater *p   = the_plater();
    Tab    *tab = the_tab(type);
    DynamicPrintConfig cfg = *tab->get_config();
    json res = apply_settings(cfg, values, target);
    tab->load_config(cfg);
    p->on_config_change(the_bundle().full_config());
    p->update_project_dirty_from_presets();
    return res;
}

// Makes the filament tab edit the preset of the given slot (0-based).
void edit_filament_slot(size_t slot)
{
    PresetBundle &pb = the_bundle();
    if (slot >= pb.filament_presets.size())
        throw ToolError("Filament slot " + std::to_string(slot + 1) + " does not exist (the project has " +
                        std::to_string(pb.filament_presets.size()) + " filaments).");
    const std::string &name = pb.filament_presets[slot];
    if (pb.filaments.get_edited_preset().name != name) {
        if (!the_tab(Preset::TYPE_FILAMENT)->select_preset(name))
            throw ToolError("Could not open filament preset '" + name + "' for editing.");
    }
}

std::string png_from_thumbnail(const ThumbnailData &td)
{
    size_t png_size = 0;
    void  *png_data = tdefl_write_image_to_png_file_in_memory_ex((const void *) td.pixels.data(), td.width, td.height, 4, &png_size, MZ_DEFAULT_LEVEL, 1);
    if (png_data == nullptr)
        throw ToolError("Failed to encode the image as PNG.");
    std::string out((const char *) png_data, png_size);
    mz_free(png_data);
    return out;
}

// Slicing events observed on the Plater.
void on_slicing_update(SlicingStatusEvent &evt)
{
    if (evt.status.percent >= 0)
        g_ui.slice_percent = evt.status.percent;
    if (!evt.status.text.empty())
        g_ui.slice_text = evt.status.text;
    evt.Skip();
}

void on_process_completed(SlicingProcessCompletedEvent &evt)
{
    if (g_ui.slice_active) {
        json j;
        j["plate"]  = wxGetApp().plater() != nullptr ? wxGetApp().plater()->get_partplate_list().get_curr_plate_index() + 1 : 0;
        j["status"] = evt.success() ? "finished" : evt.cancelled() ? "cancelled" : "error";
        if (evt.error()) {
            try {
                j["error"] = evt.format_error_message().first;
            } catch (...) {
                j["error"] = "Slicing failed.";
            }
        }
        if (g_ui.slice_events.size() < 100)
            g_ui.slice_events.push_back(std::move(j));
    }
    evt.Skip();
}

void bind_events(Plater *plater)
{
    if (plater == nullptr || g_ui.bound_plater == plater)
        return;
    // A recreated Plater (language change) is a new window: the handlers of the old one died with it.
    plater->Bind(EVT_SLICING_UPDATE, &on_slicing_update);
    plater->Bind(EVT_PROCESS_COMPLETED, &on_process_completed);
    g_ui.bound_plater = plater;
}

std::string generate_token()
{
    std::string s = boost::uuids::to_string(boost::uuids::random_generator()()) + boost::uuids::to_string(boost::uuids::random_generator()());
    s.erase(std::remove(s.begin(), s.end(), '-'), s.end());
    return s.substr(0, 40);
}

// ---------------------------------------------------------------------------
// Tool registration helper
// ---------------------------------------------------------------------------

enum : unsigned { ReadOnly = 1, Destructive = 2, Idempotent = 4, OpenWorld = 8 };

void add(Server &server, const char *name, const char *title, const char *description, json schema, unsigned flags, ToolHandler handler)
{
    Tool tool;
    tool.name         = name;
    tool.title        = title;
    tool.description  = description;
    tool.input_schema = std::move(schema);
    tool.annotations.read_only   = (flags & ReadOnly) != 0;
    tool.annotations.destructive = (flags & Destructive) != 0;
    tool.annotations.idempotent  = (flags & Idempotent) != 0;
    tool.annotations.open_world  = (flags & OpenWorld) != 0;
    tool.handler      = std::move(handler);
    server.add_tool(std::move(tool));
}

const char *const OBJECT_REF_DESC = "Object id (0-based number from list_objects) or exact object name.";
const char *const PLATE_DESC      = "Plate number starting at 1 as shown in the user interface. Default: the current plate.";

json prop_any(const std::string &description)
{
    json j = json::object();
    j["description"] = description;
    return j;
}

// Waits until background jobs (arrange, orient) are finished.
void wait_jobs(ToolContext &ctx, int timeout_ms)
{
    // Give the job a moment to start before polling.
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    wait_on_ui([]() { return !the_plater()->is_any_job_running(); }, timeout_ms, ctx);
}

json slice_tool(const json &args, ToolContext &ctx)
{
    const bool all     = arg_is_all(args, "plate");
    const bool wait    = arg_bool(args, "wait", true);
    const bool force   = arg_bool(args, "force", false);
    const int  timeout = std::max(10, arg_int(args, "timeout_seconds", 3600));

    // Step 1: preconditions and start.
    json start = run_on_ui([&]() -> json {
        Plater *p = the_plater();
        if (p->is_background_process_slicing())
            throw ToolError("A slicing is already running. Use get_slice_status to follow it or cancel_slice to stop it.");
        if (p->is_any_job_running())
            throw ToolError("Another job (arrange, orient...) is running, retry when it is finished.");
        if (wxGetApp().model().objects.empty())
            throw ToolError("The project is empty: add models with add_models or open_project first.");
        GUI::PartPlateList &list = p->get_partplate_list();
        int idx = all ? 0 : resolve_plate(args);
        if (!all && idx != list.get_curr_plate_index())
            p->select_plate(idx);
        // Applies the pending configuration / model changes to the print right now.
        p->update(false, true);

        if (force) {
            if (all) invalidate_all_plates();
            else list.get_plate(idx)->update_slice_result_valid_state(false);
        }
        if (!all) {
            PartPlate *plate = list.get_plate(idx);
            if (!plate->has_printable_instances())
                throw ToolError("Plate " + std::to_string(idx + 1) + " has no printable object. Use list_plates to see where the objects are.");
            if (plate->is_slice_result_valid()) {
                json j = plate_slice_json(idx);
                j["already_sliced"] = true;
                return j;
            }
        } else if (list.is_all_slice_results_valid()) {
            json j;
            j["already_sliced"] = true;
            json plates = json::array();
            for (int i = 0; i < list.get_plate_count(); ++i) plates.push_back(plate_slice_json(i));
            j["plates"] = std::move(plates);
            return j;
        }
        if (p->get_process_completed_with_error() >= 0) {
            // Bambu Studio refuses to slice again a plate whose last slicing failed until something changes.
            // Re-selecting the plate re-validates it and clears that state when the problem is gone.
            p->select_plate(all ? 0 : idx);
        }

        g_ui.slice_active  = true;
        g_ui.slice_all     = all;
        g_ui.slice_plate   = idx;
        g_ui.slice_percent = 0;
        g_ui.slice_text.clear();
        g_ui.slice_events.clear();
        wxPostEvent(p, SimpleEvent(all ? EVT_GLTOOLBAR_SLICE_ALL : EVT_GLTOOLBAR_SLICE_PLATE));
        json j;
        j["started"] = true;
        return j;
    }, 300);
    if (start.value("already_sliced", false))
        return start;

    // Step 2: check that the slicing really started, reslice() may silently refuse.
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    json check = run_on_ui([&]() -> json {
        Plater        *p    = the_plater();
        GUI::PartPlateList &list = p->get_partplate_list();
        const int idx = g_ui.slice_plate;
        const bool valid = all ? list.is_all_slice_results_valid() : (list.get_plate(idx) != nullptr && list.get_plate(idx)->is_slice_result_valid());
        json j;
        if (p->is_background_process_slicing() || !g_ui.slice_events.empty() || valid) {
            j["started"] = true;
            return j;
        }
        g_ui.slice_active = false;
        std::string reason;
        try {
            std::vector<StringObjectException> warnings;
            StringObjectException err = p->background_process().validate(&warnings);
            if (!err.string.empty())
                reason = err.string;
        } catch (const std::exception &e) {
            reason = e.what();
        }
        if (reason.empty()) {
            PartPlate *plate = list.get_curr_plate();
            if (p->sidebar().has_broken_mixed_filament())
                reason = "A mixed filament definition is broken.";
            else if (plate != nullptr && p->sidebar().has_incompatible_filament(plate))
                reason = "A filament used on the plate is not compatible with the printer.";
            else if (plate != nullptr && plate->has_outside_object())
                reason = "An object is partly outside of the plate boundary. Move it fully onto the plate (arrange) or off the plate.";
            else if (plate != nullptr && !plate->can_slice())
                reason = "The plate cannot be sliced in its current state (objects outside of the print volume or settings not applicable).";
            else if (p->get_process_completed_with_error() >= 0)
                reason = "The previous slicing of the plate failed and nothing changed since. Fix the reported problem first.";
            else
                reason = "Bambu Studio did not start slicing (unknown reason). Check the notifications in the application window.";
        }
        throw ToolError("Slicing did not start: " + reason);
    }, 120);
    (void) check;

    if (!wait) {
        json j;
        j["started"] = true;
        j["message"] = "Slicing started. Poll get_slice_status, then read get_slice_result.";
        return j;
    }

    // Step 3: wait for completion, reporting progress.
    const auto deadline  = std::chrono::steady_clock::now() + std::chrono::seconds(timeout);
    bool       cancelled = false;
    int        idle_polls = 0;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        json st = run_on_ui([&]() -> json {
            Plater *p = the_plater();
            json j;
            j["slicing"] = p->is_background_process_slicing();
            j["percent"] = g_ui.slice_percent;
            j["text"]    = g_ui.slice_text;
            j["plate"]   = p->get_partplate_list().get_curr_plate_index() + 1;
            return j;
        }, 300);
        if (ctx.report_progress)
            ctx.report_progress(st.value("percent", 0), (all ? "Plate " + std::to_string(st.value("plate", 1)) + ": " : std::string()) + st.value("text", std::string()));
        if (!st.value("slicing", false)) {
            // Slice all starts the next plate from the completion handler: require a few quiet polls.
            if (++idle_polls >= (all ? 3 : 1))
                break;
        } else
            idle_polls = 0;
        const bool want_cancel = ctx.is_cancelled && ctx.is_cancelled();
        if ((want_cancel || std::chrono::steady_clock::now() >= deadline) && !cancelled) {
            cancelled = true;
            run_on_ui([]() -> json {
                Plater *p = the_plater();
                if (!p->background_process().idle())
                    p->background_process().stop();
                return json::object();
            }, 120);
            if (!want_cancel) {
                run_on_ui([]() -> json { g_ui.slice_active = false; return json::object(); });
                throw ToolError("Slicing timed out after " + std::to_string(timeout) + " s and was cancelled.");
            }
        }
    }

    return run_on_ui([&]() -> json {
        Plater        *p    = the_plater();
        GUI::PartPlateList &list = p->get_partplate_list();
        g_ui.slice_active = false;
        std::vector<json> events = std::move(g_ui.slice_events);
        g_ui.slice_events.clear();

        std::string error;
        for (const json &e : events)
            if (e.value("status", "") == "error")
                error += (error.empty() ? "" : "\n") + ("Plate " + std::to_string(e.value("plate", 0)) + ": " + e.value("error", std::string("Slicing failed.")));
        if (cancelled)
            throw ToolError("Slicing was cancelled.");
        if (all) {
            json j;
            json plates = json::array();
            bool any = false;
            for (int i = 0; i < list.get_plate_count(); ++i) {
                plates.push_back(plate_slice_json(i));
                any = any || list.get_plate(i)->is_slice_result_valid();
            }
            if (!any)
                throw ToolError("Slicing failed" + (error.empty() ? std::string(".") : ": " + error));
            j["plates"] = std::move(plates);
            if (!error.empty())
                j["errors"] = error;
            return j;
        }
        const int idx = g_ui.slice_plate;
        PartPlate *plate = list.get_plate(idx);
        if (plate == nullptr || !plate->is_slice_result_valid())
            throw ToolError("Slicing failed" + (error.empty() ? std::string(". Check the settings with validate.") : ": " + error));
        return plate_slice_json(idx);
    }, 300);
}

} // namespace

// ---------------------------------------------------------------------------
// Tools
// ---------------------------------------------------------------------------

void register_gui_tools(Server &server)
{
    // ---- Status and project ------------------------------------------------

    add(server, "get_status", "Get status",
        "Overview of the running Bambu Studio session: version, project, selected printer / process / filament presets, plates, "
        "slicing state. Call this first.",
        schema_object(), ReadOnly | Idempotent,
        [](const json &, ToolContext &) {
            return run_on_ui([]() -> json {
                json j;
                j["application"] = std::string(SLIC3R_APP_NAME);
                j["version"]     = std::string(SLIC3R_VERSION);
                j["mode"]        = "gui";
                j["server_url"]  = GuiService::instance().url();
                j["project"]     = project_json();
                j["presets"]     = current_presets_to_json(the_bundle());
                j["plates"]      = plates_json();
                j["slicing"]     = the_plater()->is_background_process_slicing();
                // Same summary fields as the headless server.
                {
                    Plater             *p    = the_plater();
                    PresetBundle       &pb   = the_bundle();
                    GUI::PartPlateList &list = p->get_partplate_list();
                    const std::string   file = into_u8(p->get_project_filename(".3mf"));
                    j["project_file"]  = file.empty() ? json() : json(file);
                    j["object_count"]  = wxGetApp().model().objects.size();
                    j["plate_count"]   = list.get_plate_count();
                    j["current_plate"] = list.get_curr_plate_index() + 1;
                    json sliced        = json::array();
                    for (int i = 0; i < list.get_plate_count(); ++i)
                        if (list.get_plate(i)->is_slice_result_valid())
                            sliced.push_back(i + 1);
                    j["sliced_plates"] = std::move(sliced);
                    j["printer"]       = pb.printers.get_edited_preset().name;
                    j["process"]       = pb.prints.get_edited_preset().name;
                    j["filaments"]     = pb.filament_presets;
                    j["slice_status"]  = slice_status_json();
                }
                j["network_plugin_loaded"] = wxGetApp().getAgent() != nullptr;
                j["logged_in"]   = wxGetApp().is_user_login();
                j["notes"]       = "Objects are identified by 0-based id, plates and filament slots are numbered from 1. "
                                   "Lengths are millimeters, angles degrees. The user sees every change live in the application window.";
                return j;
            });
        });

    add(server, "new_project", "New project",
        "Closes the current project WITHOUT saving it and starts an empty one. Presets stay selected.",
        schema_object(), Destructive,
        [](const json &, ToolContext &) {
            return run_on_ui([]() -> json {
                Plater *p = the_plater();
                if (p->is_background_process_slicing())
                    p->background_process().stop();
                p->new_project(true, true);
                return project_summary_json();
            }, 120);
        });

    add(server, "open_project", "Open project",
        "Opens a .3mf project file (replaces the current project WITHOUT saving it), including its presets and plates. "
        "Use add_models to import geometry into the current project instead.",
        schema_object({{"path", prop_string("Absolute path of the .3mf project file.")}}, {"path"}), Destructive,
        [](const json &args, ToolContext &) {
            const std::string path = expand_path(arg_string(args, "path"));
            if (!fs::exists(fs::path(path)))
                throw ToolError("File not found: " + path);
            return run_on_ui([path]() -> json {
                Plater *p = the_plater();
                if (p->is_background_process_slicing())
                    p->background_process().stop();
                p->new_project(true, true);
                p->load_project(from_u8(path), "-");
                json j = project_summary_json();
                if (wxGetApp().model().objects.empty())
                    j["warning"] = "The project contains no object, or loading failed. Check suppressed_dialogs and the application window.";
                return j;
            }, 900);
        });

    add(server, "save_project", "Save project",
        "Saves the project as a .3mf file (models, plates, settings). Without path the project file is overwritten.",
        schema_object({{"path", prop_string("Absolute path of the .3mf file to write. Default: the current project file.")}}), Destructive | Idempotent,
        [](const json &args, ToolContext &) {
            std::string path = arg_string(args, "path", "");
            if (!path.empty()) path = expand_path(path);
            return run_on_ui([path]() -> json {
                Plater     *p      = the_plater();
                std::string target = path.empty() ? into_u8(p->get_project_filename(".3mf")) : path;
                if (target.empty())
                    throw ToolError("The project was never saved: pass the path of the .3mf file to write.");
                if (!boost::algorithm::iends_with(target, ".3mf"))
                    target += ".3mf";
                fs::path out(target);
                if (out.has_parent_path() && !fs::exists(out.parent_path()))
                    throw ToolError("Directory does not exist: " + out.parent_path().string());
                if (p->export_3mf(out, SaveStrategy::SplitModel | SaveStrategy::ShareMesh) < 0)
                    throw ToolError("Saving the project to " + target + " failed.");
                p->set_project_filename(from_u8(target));
                p->up_to_date(true, false);
                p->up_to_date(true, true);
                wxGetApp().update_saved_preset_from_current_preset();
                p->reset_project_dirty_after_save();
                json j;
                boost::system::error_code ec;
                j["path"]           = target;
                j["includes_gcode"] = false;
                j["size_bytes"]     = fs::file_size(out, ec);
                return j;
            }, 600);
        });

    add(server, "add_models", "Add models",
        "Imports model files (STL, STEP, OBJ, 3MF geometry, AMF...) into the current project and places them on the current plate. "
        "Returns the new objects. Call arrange afterwards when several objects share a plate.",
        schema_object({{"paths", prop_array("Absolute paths of the model files.", prop_string("File path"))},
                       {"auto_arrange", prop_boolean("Arrange the current plate after importing. Default false.")}},
                      {"paths"}),
        0,
        [](const json &args, ToolContext &ctx) {
            if (!args.contains("paths") || !args.at("paths").is_array() || args.at("paths").empty())
                throw ToolError("Argument 'paths' must be a non empty array of file paths.");
            std::vector<fs::path> paths;
            for (const json &jp : args.at("paths")) {
                if (!jp.is_string())
                    throw ToolError("Argument 'paths' must contain strings.");
                std::string path = expand_path(jp.get<std::string>());
                if (!fs::exists(fs::path(path)))
                    throw ToolError("File not found: " + path);
                paths.emplace_back(path);
            }
            const bool auto_arrange = arg_bool(args, "auto_arrange", false);
            json res = run_on_ui([paths]() -> json {
                Plater *p = the_plater();
                if (p->is_background_process_slicing())
                    throw ToolError("Models cannot be added while slicing. Wait for the slicing or call cancel_slice.");
                std::vector<size_t> idxs;
                {
                    Plater::TakeSnapshot snapshot(p, "Import Object");
                    idxs = p->load_files(paths, LoadStrategy::LoadModel, false);
                }
                if (idxs.empty())
                    throw ToolError("No object was imported. The file may be empty, unsupported or corrupt.");
                json j;
                json added = json::array();
                for (size_t idx : idxs)
                    if (idx < wxGetApp().model().objects.size())
                        added.push_back(object_json(int(idx), false));
                j["added"]        = std::move(added);
                j["object_count"] = wxGetApp().model().objects.size();
                return j;
            }, 900);
            if (auto_arrange) {
                run_on_ui([]() -> json {
                    Plater *p = the_plater();
                    p->set_prepare_state(Job::PREPARE_STATE_MENU);
                    p->arrange();
                    return json::object();
                }, 120);
                wait_jobs(ctx, 300000);
                res["objects"] = run_on_ui([]() -> json { return objects_json(false); });
            }
            return res;
        });

    // ---- Objects -----------------------------------------------------------

    add(server, "list_objects", "List objects",
        "Lists the objects of the project with their instances (plate, position relative to the plate origin, rotation, scale, size), "
        "assigned filament and overridden settings. Object ids are 0-based positions in this list and shift when objects are deleted.",
        schema_object({{"details", prop_boolean("Include parts (volumes), triangle count and the values of overridden settings. Default false.")}}),
        ReadOnly | Idempotent,
        [](const json &args, ToolContext &) {
            const bool details = arg_bool(args, "details", false);
            return run_on_ui([details]() -> json {
                json j;
                j["count"]   = wxGetApp().model().objects.size();
                j["objects"] = objects_json(details);
                return j;
            });
        });

    add(server, "delete_objects", "Delete objects",
        "Deletes objects from the project. Ids of the remaining objects shift: call list_objects afterwards.",
        schema_object({{"objects", prop_any("Array of object ids / names, or the string \"all\".")}}, {"objects"}), Destructive,
        [](const json &args, ToolContext &) {
            return run_on_ui([args]() -> json {
                Plater *p = the_plater();
                std::vector<int> ids = resolve_objects(args, "objects", false);
                json deleted = json::array();
                Plater::TakeSnapshot snapshot(p, "Delete Objects");
                for (auto it = ids.rbegin(); it != ids.rend(); ++it) {
                    deleted.push_back(wxGetApp().model().objects[*it]->name);
                    wxGetApp().obj_list()->delete_from_model_and_list(itObject, *it, -1);
                }
                p->object_list_changed();
                json j;
                j["deleted"]   = std::move(deleted);
                j["remaining"] = wxGetApp().model().objects.size();
                j["objects"]   = objects_json(false);
                return j;
            }, 120);
        });

    add(server, "duplicate_object", "Duplicate object",
        "Creates copies of an object (as new objects) placed next to the original on its plate.",
        schema_object({{"object", prop_any(OBJECT_REF_DESC)}, {"count", prop_integer("Number of copies to add. Default 1.")}}, {"object"}), 0,
        [](const json &args, ToolContext &) {
            const int count = arg_int(args, "count", 1);
            if (count < 1 || count > 500)
                throw ToolError("Argument 'count' must be between 1 and 500.");
            return run_on_ui([args, count]() -> json {
                Plater *p   = the_plater();
                int     idx = resolve_object(args.at("object"));
                show_prepare_view();
                GLCanvas3D *canvas = p->get_view3D_canvas3D();
                if (canvas == nullptr || !canvas->is_initialized())
                    throw ToolError("The 3D view is not initialized yet. Call switch_view with view=prepare, then retry.");
                const size_t before = wxGetApp().model().objects.size();
                Selection &selection = canvas->get_selection();
                selection.add_object((unsigned int) idx, true);
                if (selection.is_empty())
                    throw ToolError("Could not select the object in the 3D view. Call switch_view with view=prepare, then retry.");
                selection.clone(count);
                json j;
                json added = json::array();
                for (size_t i = before; i < wxGetApp().model().objects.size(); ++i)
                    added.push_back(object_json(int(i), false));
                if (added.empty())
                    throw ToolError("Bambu Studio did not create any copy.");
                j["added"]   = std::move(added);
                j["objects"] = objects_json(false);
                return j;
            }, 300);
        });

    add(server, "transform_object", "Transform object",
        "Moves, rotates and / or scales an object instance. Positions are in mm relative to the origin (front left corner) of the "
        "plate holding the instance; angles in degrees. After the change the object is dropped onto the bed unless drop_to_bed=false.",
        schema_object({{"object", prop_any(OBJECT_REF_DESC)},
                       {"instance", prop_integer("Instance index, default 0. Use -1 for all instances.")},
                       {"position", prop_array("Absolute position [x, y, z] of the instance origin relative to its plate origin.", prop_number("mm"))},
                       {"translate", prop_array("Relative move [dx, dy, dz].", prop_number("mm"))},
                       {"rotation", prop_array("Absolute rotation [rx, ry, rz] (Euler XYZ).", prop_number("degrees"))},
                       {"rotate", prop_array("Relative rotation [rx, ry, rz] applied on top of the current one, around the world axes.", prop_number("degrees"))},
                       {"scale", prop_any("Absolute scale factor: a number (uniform, 1 = original size) or [sx, sy, sz].")},
                       {"mirror", prop_array("Mirror flags per axis, e.g. [-1, 1, 1] mirrors along X.", prop_number("1 or -1"))},
                       {"drop_to_bed", prop_boolean("Put the lowest point of the object on the bed afterwards. Default true.")}},
                      {"object"}),
        0,
        [](const json &args, ToolContext &) {
            return run_on_ui([args]() -> json {
                Plater      *p   = the_plater();
                int          idx = resolve_object(args.at("object"));
                ModelObject *obj = wxGetApp().model().objects[idx];
                int inst_arg = arg_int(args, "instance", 0);
                if (inst_arg < -1 || inst_arg >= int(obj->instances.size()))
                    throw ToolError("Instance " + std::to_string(inst_arg) + " does not exist (the object has " + std::to_string(obj->instances.size()) + " instances).");
                Vec3d scale = Vec3d::Ones();
                bool  has_scale = false;
                if (arg_has(args, "scale")) {
                    const json &s = args.at("scale");
                    if (s.is_number())
                        scale = Vec3d::Constant(s.get<double>());
                    else
                        scale = arg_vec3(args, "scale");
                    if (scale.x() <= 0 || scale.y() <= 0 || scale.z() <= 0)
                        throw ToolError("Scale factors must be positive (use 'mirror' to mirror).");
                    has_scale = true;
                }
                Plater::TakeSnapshot snapshot(p, "MCP transform");
                GUI::PartPlateList &list = p->get_partplate_list();
                for (int i = 0; i < int(obj->instances.size()); ++i) {
                    if (inst_arg >= 0 && i != inst_arg)
                        continue;
                    ModelInstance *inst = obj->instances[i];
                    if (arg_has(args, "position")) {
                        int plate_idx = list.find_instance(idx, i);
                        PartPlate *plate = (plate_idx >= 0 && plate_idx < list.get_plate_count()) ? list.get_plate(plate_idx) : list.get_curr_plate();
                        inst->set_offset(plate->get_origin() + arg_vec3(args, "position"));
                    }
                    if (arg_has(args, "translate"))
                        inst->set_offset(inst->get_offset() + arg_vec3(args, "translate"));
                    if (arg_has(args, "rotation"))
                        inst->set_rotation(arg_vec3(args, "rotation") * (M_PI / 180.0));
                    if (arg_has(args, "rotate")) {
                        Vec3d r = arg_vec3(args, "rotate") * (M_PI / 180.0);
                        Matrix3d m = (Eigen::AngleAxisd(r.z(), Vec3d::UnitZ()) * Eigen::AngleAxisd(r.y(), Vec3d::UnitY()) *
                                      Eigen::AngleAxisd(r.x(), Vec3d::UnitX())).toRotationMatrix();
                        inst->rotate(m);
                    }
                    if (has_scale)
                        inst->set_scaling_factor(scale);
                    if (arg_has(args, "mirror")) {
                        Vec3d m = arg_vec3(args, "mirror");
                        inst->set_mirror(Vec3d(m.x() < 0 ? -1. : 1., m.y() < 0 ? -1. : 1., m.z() < 0 ? -1. : 1.));
                    }
                }
                obj->invalidate_bounding_box();
                if (arg_bool(args, "drop_to_bed", true))
                    obj->ensure_on_bed();
                refresh_object(idx);
                json j;
                j["object"] = object_json(idx, false);
                return j;
            }, 120);
        });

    add(server, "set_object_properties", "Set object properties",
        "Renames an object and / or sets whether it is printed.",
        schema_object({{"object", prop_any(OBJECT_REF_DESC)},
                       {"name", prop_string("New name.")},
                       {"printable", prop_boolean("false excludes the object from slicing without deleting it.")}},
                      {"object"}),
        Idempotent,
        [](const json &args, ToolContext &) {
            return run_on_ui([args]() -> json {
                Plater      *p   = the_plater();
                int          idx = resolve_object(args.at("object"));
                ModelObject *obj = wxGetApp().model().objects[idx];
                Plater::TakeSnapshot snapshot(p, "MCP object properties");
                if (arg_has(args, "name")) {
                    obj->name = arg_string(args, "name");
                    ObjectList *ol = wxGetApp().obj_list();
                    ol->GetModel()->SetName(from_u8(obj->name), ol->GetModel()->GetItemById(idx));
                }
                if (arg_has(args, "printable")) {
                    const bool printable = arg_bool(args, "printable", true);
                    obj->printable = printable;
                    for (size_t i = 0; i < obj->instances.size(); ++i) {
                        obj->instances[i]->printable = printable;
                        wxGetApp().obj_list()->update_printable_state(idx, int(i));
                    }
                    p->changed_objects({size_t(idx)});
                    p->object_list_changed();
                }
                json j;
                j["object"] = object_json(idx, false);
                return j;
            }, 120);
        });

    add(server, "set_object_settings", "Set object settings",
        "Overrides process settings for one object (or one of its parts), e.g. {\"sparse_infill_density\": \"30%\", \"wall_loops\": 4}. "
        "Only per object capable process settings are accepted (see describe_settings: per_object). "
        "Use reset to remove overrides so the object follows the global process settings again.",
        schema_object({{"object", prop_any(OBJECT_REF_DESC)},
                       {"volume", prop_integer("Part (volume) index from list_objects details, to override settings of one part only.")},
                       {"settings", prop_object("Map of setting key to value.")},
                       {"reset", prop_any("Array of setting keys to remove from the overrides, or the string \"all\".")}},
                      {"object"}),
        Idempotent,
        [](const json &args, ToolContext &) {
            return run_on_ui([args]() -> json {
                Plater      *p   = the_plater();
                int          idx = resolve_object(args.at("object"));
                ModelObject *obj = wxGetApp().model().objects[idx];
                ModelVolume *vol = nullptr;
                if (arg_has(args, "volume")) {
                    int v = arg_int(args, "volume");
                    if (v < 0 || v >= int(obj->volumes.size()))
                        throw ToolError("Volume " + std::to_string(v) + " does not exist (the object has " + std::to_string(obj->volumes.size()) + " volumes).");
                    vol = obj->volumes[v];
                }
                ModelConfigObject &target = vol != nullptr ? vol->config : obj->config;
                DynamicPrintConfig cfg = target.get();
                json j;
                if (arg_has(args, "reset")) {
                    const json &r = args.at("reset");
                    json removed = json::array();
                    if (r.is_string() && r.get<std::string>() == "all") {
                        for (const std::string &key : cfg.keys())
                            if (key != "extruder") { cfg.erase(key); removed.push_back(key); }
                    } else if (r.is_array()) {
                        for (const json &k : r) {
                            if (!k.is_string()) continue;
                            std::string key = resolve_setting_key(k.get<std::string>());
                            if (cfg.erase(key)) removed.push_back(key);
                        }
                    } else
                        throw ToolError("Argument 'reset' must be an array of setting keys or \"all\".");
                    j["removed"] = std::move(removed);
                }
                if (arg_has(args, "settings")) {
                    const DynamicPrintConfig &base = the_bundle().prints.get_edited_preset().config;
                    json res = apply_settings(cfg, args.at("settings"), SettingsTarget::Object, &base);
                    j.update(res);
                }
                Plater::TakeSnapshot snapshot(p, "MCP object settings");
                target.assign_config(cfg);
                wxGetApp().obj_list()->object_config_options_changed(ObjectVolumeID{obj, vol});
                p->changed_object(idx);
                j["object"] = object_json(idx, true);
                return j;
            }, 120);
        });

    add(server, "set_object_filament", "Set object filament",
        "Assigns a project filament slot to an object, or to one of its parts.",
        schema_object({{"object", prop_any(OBJECT_REF_DESC)},
                       {"filament", prop_integer("Filament slot number starting at 1 (see get_current_presets).")},
                       {"volume", prop_integer("Part (volume) index: only that part gets the filament. Default: the whole object.")}},
                      {"object", "filament"}),
        Idempotent,
        [](const json &args, ToolContext &) {
            return run_on_ui([args]() -> json {
                Plater      *p   = the_plater();
                int          idx = resolve_object(args.at("object"));
                ModelObject *obj = wxGetApp().model().objects[idx];
                int          fil = arg_int(args, "filament");
                const int    n   = int(the_bundle().filament_presets.size());
                if (fil < 1 || fil > n)
                    throw ToolError("Filament slot " + std::to_string(fil) + " does not exist (the project has " + std::to_string(n) +
                                    " filaments). Add filaments with set_filaments.");
                Plater::TakeSnapshot snapshot(p, "MCP set filament");
                ObjectList *ol = wxGetApp().obj_list();
                wxDataViewItem obj_item = ol->GetModel()->GetItemById(idx);
                if (arg_has(args, "volume")) {
                    int v = arg_int(args, "volume");
                    if (v < 0 || v >= int(obj->volumes.size()))
                        throw ToolError("Volume " + std::to_string(v) + " does not exist.");
                    obj->volumes[v]->config.set_key_value("extruder", new ConfigOptionInt(fil));
                    wxDataViewItem vol_item = ol->GetModel()->GetVolumeItem(obj_item, v);
                    if (vol_item.IsOk())
                        ol->GetModel()->SetExtruder(wxString::Format("%d", fil), vol_item);
                } else {
                    obj->config.set_key_value("extruder", new ConfigOptionInt(fil));
                    for (ModelVolume *mv : obj->volumes)
                        if (mv->is_model_part())
                            mv->config.erase("extruder");
                    if (obj_item.IsOk())
                        ol->GetModel()->SetExtruder(wxString::Format("%d", fil), obj_item);
                }
                p->get_partplate_list().reset_thumbnail_assembly_view_data();
                p->changed_object(idx);
                p->update();
                json j;
                j["object"] = object_json(idx, true);
                return j;
            }, 120);
        });

    add(server, "auto_orient", "Auto orient",
        "Automatically rotates objects to the orientation best suited for printing (least support, best bed adhesion).",
        schema_object({{"objects", prop_any("Array of object ids / names. Default: all objects.")}}), 0,
        [](const json &args, ToolContext &) {
            return run_on_ui([args]() -> json {
                Plater *p = the_plater();
                std::vector<int> ids = resolve_objects(args, "objects", true);
                if (ids.empty())
                    throw ToolError("The project has no object.");
                Plater::TakeSnapshot snapshot(p, "MCP auto orient");
                json arr = json::array();
                for (int idx : ids) {
                    ModelObject *obj = wxGetApp().model().objects[idx];
                    orientation::orient(obj);
                    obj->invalidate_bounding_box();
                    obj->ensure_on_bed();
                    refresh_object(idx);
                    arr.push_back(object_json(idx, false));
                }
                json j;
                j["objects"] = std::move(arr);
                return j;
            }, 900);
        });

    // ---- Plates ------------------------------------------------------------

    add(server, "list_plates", "List plates",
        "Lists the build plates with their objects, bed type and whether they are sliced.",
        schema_object(), ReadOnly | Idempotent,
        [](const json &, ToolContext &) {
            return run_on_ui([]() -> json {
                json j;
                j["plates"] = plates_json();
                int w = 0, d = 0, h = 0;
                the_plater()->get_partplate_list().get_plate_size(w, d, h);
                j["plate_size"] = json::array({w, d, h});
                return j;
            });
        });

    add(server, "add_plate", "Add plate", "Adds an empty build plate and makes it the current plate.",
        schema_object({{"name", prop_string("Optional plate name.")}}), 0,
        [](const json &args, ToolContext &) {
            return run_on_ui([args]() -> json {
                Plater *p = the_plater();
                if (!p->can_add_plate())
                    throw ToolError("No more plates can be added.");
                GUI::PartPlateList &list = p->get_partplate_list();
                const int before = list.get_plate_count();
                list.add_plate();
                p->update();
                if (list.get_plate_count() <= before)
                    throw ToolError("Bambu Studio did not add a plate.");
                const int idx = list.get_plate_count() - 1;
                if (arg_has(args, "name"))
                    list.get_plate(idx)->set_plate_name(arg_string(args, "name"));
                return plate_json(idx);
            }, 120);
        });

    add(server, "delete_plate", "Delete plate",
        "Deletes a build plate together with the objects on it. The last remaining plate cannot be deleted.",
        schema_object({{"plate", prop_integer("Plate number starting at 1.")}}, {"plate"}), Destructive,
        [](const json &args, ToolContext &) {
            return run_on_ui([args]() -> json {
                Plater *p   = the_plater();
                int     idx = resolve_plate(args);
                if (p->get_partplate_list().get_plate_count() <= 1)
                    throw ToolError("The last plate cannot be deleted. Use delete_objects to empty it.");
                if (p->delete_plate(idx) != 0)
                    throw ToolError("Bambu Studio refused to delete plate " + std::to_string(idx + 1) + ".");
                json j;
                j["plate_count"] = p->get_partplate_list().get_plate_count();
                j["plates"]      = plates_json();
                j["objects"]     = objects_json(false);
                return j;
            }, 120);
        });

    add(server, "select_plate", "Select plate", "Makes a plate the current plate (shown in the application, default target of the other tools).",
        schema_object({{"plate", prop_integer("Plate number starting at 1.")}}, {"plate"}), Idempotent,
        [](const json &args, ToolContext &) {
            return run_on_ui([args]() -> json {
                Plater *p   = the_plater();
                int     idx = resolve_plate(args);
                if (p->select_plate(idx) != 0)
                    throw ToolError("Could not select plate " + std::to_string(idx + 1) + ".");
                return plate_json(idx);
            }, 120);
        });

    add(server, "set_plate_properties", "Set plate properties",
        "Sets the name, lock state or bed (build plate) type of one plate. Use set_bed_type for the project wide default bed type.",
        schema_object({{"plate", prop_integer(PLATE_DESC)},
                       {"name", prop_string("Plate name.")},
                       {"locked", prop_boolean("Locked plates are skipped by arrange.")},
                       {"bed_type", prop_string("Bed type of this plate, a value of the curr_bed_type setting (see describe_settings), or \"default\" to follow the project.")}}),
        Idempotent,
        [](const json &args, ToolContext &) {
            return run_on_ui([args]() -> json {
                Plater        *p    = the_plater();
                GUI::PartPlateList &list = p->get_partplate_list();
                int            idx  = resolve_plate(args);
                PartPlate     *plate = list.get_plate(idx);
                if (arg_has(args, "name"))
                    plate->set_plate_name(arg_string(args, "name"));
                if (arg_has(args, "locked"))
                    list.lock_plate(idx, arg_bool(args, "locked", false));
                if (arg_has(args, "bed_type")) {
                    std::string name = arg_string(args, "bed_type");
                    if (name == "default")
                        plate->reset_bed_type();
                    else {
                        const ConfigOptionDef *def = print_config_def.get("curr_bed_type");
                        int value = -1;
                        if (def != nullptr && def->enum_keys_map != nullptr) {
                            auto it = def->enum_keys_map->find(name);
                            if (it != def->enum_keys_map->end())
                                value = it->second;
                        }
                        if (value < 0) {
                            std::string valid;
                            if (def != nullptr)
                                for (const std::string &v : def->enum_values) valid += (valid.empty() ? "" : ", ") + v;
                            throw ToolError("Unknown bed type '" + name + "'. Valid values: " + valid + ".");
                        }
                        plate->set_bed_type(BedType(value));
                    }
                    plate->update_slice_result_valid_state(false);
                }
                p->update();
                return plate_json(idx);
            }, 120);
        });

    add(server, "move_object_to_plate", "Move object to plate",
        "Moves an object instance to another plate, keeping its position relative to the plate. Call arrange for that plate afterwards "
        "when it holds other objects.",
        schema_object({{"object", prop_any(OBJECT_REF_DESC)},
                       {"plate", prop_integer("Destination plate number starting at 1.")},
                       {"instance", prop_integer("Instance index, default 0. Use -1 for all instances.")}},
                      {"object", "plate"}),
        Idempotent,
        [](const json &args, ToolContext &) {
            return run_on_ui([args]() -> json {
                Plater        *p    = the_plater();
                GUI::PartPlateList &list = p->get_partplate_list();
                int            idx  = resolve_object(args.at("object"));
                int            dst  = resolve_plate(args);
                ModelObject   *obj  = wxGetApp().model().objects[idx];
                int inst_arg = arg_int(args, "instance", 0);
                if (inst_arg < -1 || inst_arg >= int(obj->instances.size()))
                    throw ToolError("Instance " + std::to_string(inst_arg) + " does not exist.");
                PartPlate *dst_plate = list.get_plate(dst);
                Plater::TakeSnapshot snapshot(p, "MCP move to plate");
                for (int i = 0; i < int(obj->instances.size()); ++i) {
                    if (inst_arg >= 0 && i != inst_arg)
                        continue;
                    ModelInstance *inst = obj->instances[i];
                    int src = list.find_instance(idx, i);
                    if (src == dst)
                        continue;
                    Vec3d offset = inst->get_offset();
                    if (src >= 0 && src < list.get_plate_count()) {
                        offset += dst_plate->get_origin() - list.get_plate(src)->get_origin();
                    } else {
                        // Outside of all plates: put it at the plate center.
                        int w = 0, d = 0, h = 0;
                        list.get_plate_size(w, d, h);
                        offset = dst_plate->get_origin() + Vec3d(w / 2.0, d / 2.0, offset.z());
                    }
                    inst->set_offset(offset);
                }
                refresh_object(idx);
                json j;
                j["object"] = object_json(idx, false);
                return j;
            }, 120);
        });

    add(server, "arrange", "Arrange",
        "Automatically arranges the objects on the plates so that they do not collide (uses the arrange settings of the application). "
        "With plate=\"all\" objects may be redistributed over the plates.",
        schema_object({{"plate", prop_any("Plate number starting at 1, or \"all\". Default: the current plate.")}}), 0,
        [](const json &args, ToolContext &ctx) {
            const bool all = arg_is_all(args, "plate");
            run_on_ui([args, all]() -> json {
                Plater *p = the_plater();
                if (p->is_background_process_slicing())
                    throw ToolError("Cannot arrange while slicing.");
                if (p->is_any_job_running())
                    throw ToolError("Another job is running, retry when it is finished.");
                if (wxGetApp().model().objects.empty())
                    throw ToolError("The project has no object to arrange.");
                if (!all) {
                    int idx = resolve_plate(args);
                    if (idx != p->get_partplate_list().get_curr_plate_index())
                        p->select_plate(idx);
                }
                p->set_prepare_state(all ? Job::PREPARE_STATE_DEFAULT : Job::PREPARE_STATE_MENU);
                p->arrange();
                return json::object();
            }, 120);
            wait_jobs(ctx, 600000);
            return run_on_ui([]() -> json {
                json j;
                j["finished"] = !the_plater()->is_any_job_running();
                j["objects"]  = objects_json(false);
                j["plates"]   = plates_json();
                j["note"]     = "Arranging renumbers the objects: use the ids of this result.";
                return j;
            });
        });

    // ---- Presets -----------------------------------------------------------

    add(server, "list_presets", "List presets",
        "Lists printer, process (print quality) or filament presets. Process and filament presets depend on the selected printer: "
        "use compatible_only to see the ones usable with it.",
        schema_object({{"type", prop_enum("Preset type.", {"printer", "process", "filament"})},
                       {"query", prop_string("Words that must all appear in the preset name / filament type / vendor / printer model, e.g. \"X1 Carbon 0.4\" or \"PETG\".")},
                       {"compatible_only", prop_boolean("Only presets compatible with the selected printer. Default true for process and filament.")},
                       {"visible_only", prop_boolean("Only presets enabled in the application. Default false.")},
                       {"user_only", prop_boolean("Only user created presets. Default false.")},
                       {"limit", prop_integer("Maximum number of results, default 100.")},
                       {"offset", prop_integer("Number of results to skip, default 0.")}},
                      {"type"}),
        ReadOnly | Idempotent,
        [](const json &args, ToolContext &) {
            Preset::Type type = preset_type_from_string(arg_string(args, "type"));
            PresetQuery  q;
            q.query           = arg_string(args, "query", "");
            q.compatible_only = arg_bool(args, "compatible_only", type != Preset::TYPE_PRINTER);
            q.visible_only    = arg_bool(args, "visible_only", false);
            q.user_only       = arg_bool(args, "user_only", false);
            q.limit           = size_t(std::max(1, arg_int(args, "limit", 100)));
            q.offset          = size_t(std::max(0, arg_int(args, "offset", 0)));
            return run_on_ui([type, q]() -> json { return list_presets(the_bundle(), type, q); });
        });

    add(server, "get_current_presets", "Get current presets",
        "Returns the selected printer, process and per slot filament presets (with colors) and the settings modified relative to the saved presets.",
        schema_object(), ReadOnly | Idempotent,
        [](const json &, ToolContext &) {
            return run_on_ui([]() -> json {
                json j = current_presets_to_json(the_bundle());
                if (j.is_object())
                    j["bed_type"] = bed_type_name(the_plater()->sidebar().get_cur_select_bed_type());
                return j;
            });
        });

    add(server, "select_preset", "Select preset",
        "Selects a printer, process or filament preset by name (see list_presets). Selecting a printer also switches process and filaments to "
        "compatible ones. Unsaved modifications of the replaced preset are discarded unless discard_changes=false. Slice results are invalidated.",
        schema_object({{"type", prop_enum("Preset type.", {"printer", "process", "filament"})},
                       {"name", prop_string("Preset name, e.g. \"Bambu Lab X1 Carbon 0.4 nozzle\", \"0.20mm Standard @BBL X1C\", \"Bambu PLA Basic @BBL X1C\".")},
                       {"slot", prop_integer("Filament slot number starting at 1 (filament presets only). Default 1.")},
                       {"discard_changes", prop_boolean("Discard unsaved modifications of the current preset. Default true.")}},
                      {"type", "name"}),
        Idempotent,
        [](const json &args, ToolContext &) {
            Preset::Type type = preset_type_from_string(arg_string(args, "type"));
            std::string  name = arg_string(args, "name");
            int          slot = arg_int(args, "slot", 1);
            bool         discard = arg_bool(args, "discard_changes", true);
            return run_on_ui([=]() -> json {
                if (the_plater()->is_background_process_slicing())
                    throw ToolError("Presets cannot be changed while slicing. Wait or call cancel_slice.");
                return do_select_preset(type, name, slot, discard);
            }, 300);
        });

    add(server, "set_filaments", "Set filaments",
        "Defines the project filament slots: the list replaces the current slots in order (slots are added or removed at the end to match "
        "its length). Each entry may give a preset name and / or a color; omitted fields keep the current value.",
        schema_object({{"filaments",
                        prop_array("One entry per filament slot, slot 1 first.",
                                   schema_object({{"preset", prop_string("Filament preset name (see list_presets type=filament).")},
                                                  {"color", prop_string("Color as #RRGGBB.")}}))}},
                      {"filaments"}),
        Idempotent,
        [](const json &args, ToolContext &) {
            if (!args.contains("filaments") || !args.at("filaments").is_array() || args.at("filaments").empty())
                throw ToolError("Argument 'filaments' must be a non empty array.");
            return run_on_ui([args]() -> json {
                Plater       *p  = the_plater();
                PresetBundle &pb = the_bundle();
                if (p->is_background_process_slicing())
                    throw ToolError("Filaments cannot be changed while slicing.");
                const json &list = args.at("filaments");
                // Validate everything first.
                std::vector<std::string> presets(list.size()), colors(list.size());
                for (size_t i = 0; i < list.size(); ++i) {
                    const json &e = list[i];
                    if (!e.is_object())
                        throw ToolError("Each filament must be an object {\"preset\": ..., \"color\": ...}.");
                    if (e.contains("preset") && e.at("preset").is_string() && !e.at("preset").get<std::string>().empty())
                        presets[i] = find_preset(pb, Preset::TYPE_FILAMENT, e.at("preset").get<std::string>()).name;
                    if (e.contains("color") && e.at("color").is_string() && !e.at("color").get<std::string>().empty())
                        colors[i] = normalize_color(e.at("color").get<std::string>());
                }
                Sidebar &sb = p->sidebar();
                // Grow.
                while (pb.filament_presets.size() < list.size()) {
                    const size_t before = pb.filament_presets.size();
                    const size_t i      = before;
                    wxColour col = colors[i].empty() ? Plater::get_next_color_for_filament() : wxColour(from_u8(colors[i].substr(0, 7)));
                    sb.add_custom_filament(col, presets[i]);
                    if (pb.filament_presets.size() <= before)
                        throw ToolError("Bambu Studio refused to add filament slot " + std::to_string(before + 1) +
                                        " (maximum number of filaments reached?).");
                }
                // Shrink.
                while (pb.filament_presets.size() > list.size()) {
                    const size_t before = pb.filament_presets.size();
                    sb.delete_filament(before - 1, -1, false);
                    if (pb.filament_presets.size() >= before)
                        throw ToolError("Bambu Studio refused to remove filament slot " + std::to_string(before) + ".");
                }
                for (size_t i = 0; i < list.size(); ++i) {
                    if (!presets[i].empty() && pb.filament_presets[i] != presets[i]) {
                        if (Preset *preset = pb.filaments.find_preset(presets[i], false))
                            preset->is_visible = true;
                        select_filament_preset(i, presets[i]);
                    }
                    if (!colors[i].empty())
                        set_filament_color(i, colors[i]);
                }
                refresh_filament_combos();
                p->update_project_dirty_from_presets();
                invalidate_all_plates();
                p->update();
                return current_presets_to_json(the_bundle());
            }, 300);
        });

    add(server, "save_preset", "Save preset",
        "Saves the current (modified) process, filament or printer settings as a user preset. With a new name a new user preset is created "
        "and selected; without name the current user preset is overwritten. System presets cannot be overwritten.",
        schema_object({{"type", prop_enum("Which settings to save.", {"process", "filament", "printer"})},
                       {"name", prop_string("Name of the user preset. Default: overwrite the current user preset.")},
                       {"slot", prop_integer("Filament slot whose settings are saved (filament only). Default 1.")}},
                      {"type"}),
        Destructive | Idempotent,
        [](const json &args, ToolContext &) {
            Preset::Type type = preset_type_from_string(arg_string(args, "type"));
            std::string  name = arg_string(args, "name", "");
            int          slot = arg_int(args, "slot", 1);
            return run_on_ui([=]() -> json {
                PresetBundle     &pb   = the_bundle();
                if (type == Preset::TYPE_FILAMENT)
                    edit_filament_slot(size_t(std::max(1, slot) - 1));
                PresetCollection &coll = preset_collection(pb, type);
                std::string target = name.empty() ? coll.get_edited_preset().name : name;
                if (const Preset *existing = coll.find_preset(target, false)) {
                    if (existing->is_system || existing->is_default)
                        throw ToolError("'" + target + "' is a system preset and cannot be overwritten. Pass a new 'name' to create a user preset.");
                }
                the_tab(type)->save_preset(target);
                if (coll.get_edited_preset().name != target)
                    throw ToolError("Bambu Studio did not save the preset as '" + target + "' (current preset: '" + coll.get_edited_preset().name + "').");
                if (type == Preset::TYPE_FILAMENT) {
                    const size_t s = size_t(std::max(1, slot) - 1);
                    if (s < pb.filament_presets.size() && pb.filament_presets[s] != target)
                        select_filament_preset(s, target);
                }
                json j;
                j["name"]    = target;
                j["type"]    = preset_type_name(type);
                j["current"] = current_presets_to_json(pb);
                return j;
            }, 300);
        });

    // ---- Settings ----------------------------------------------------------

    add(server, "search_settings", "Search settings",
        "Finds slicer settings by words matched against the key, label, tooltip and category, e.g. \"infill density\", \"support\", \"bed temperature\". "
        "Returns keys with type, current value and a short description. Use describe_settings for full details of a key.",
        schema_object({{"query", prop_string("Search words. Empty lists everything (use with target / category).")},
                       {"target", prop_enum("Restrict to settings of one group.", {"process", "filament", "printer", "project", "object"})},
                       {"category", prop_string("Restrict to a category, e.g. \"Quality\", \"Strength\", \"Speed\", \"Support\".")},
                       {"limit", prop_integer("Maximum number of results, default 30.")},
                       {"offset", prop_integer("Results to skip, default 0.")}}),
        ReadOnly | Idempotent,
        [](const json &args, ToolContext &) {
            SettingsQuery q;
            q.query    = arg_string(args, "query", "");
            q.target   = arg_string(args, "target", "");
            q.category = arg_string(args, "category", "");
            q.limit    = size_t(std::max(1, arg_int(args, "limit", 30)));
            q.offset   = size_t(std::max(0, arg_int(args, "offset", 0)));
            return run_on_ui([q]() -> json {
                DynamicPrintConfig full = the_bundle().full_config_secure();
                return search_settings(q, &full);
            });
        });

    add(server, "describe_settings", "Describe settings",
        "Full description of settings: type, unit, allowed range or enum values, default, tooltip, which group owns it "
        "(process / filament / printer / project), whether it can be overridden per object, and the current value.",
        schema_object({{"keys", prop_array("Setting keys, e.g. [\"layer_height\", \"sparse_infill_pattern\"].", prop_string("Setting key"))}}, {"keys"}),
        ReadOnly | Idempotent,
        [](const json &args, ToolContext &) {
            if (!args.contains("keys") || !args.at("keys").is_array())
                throw ToolError("Argument 'keys' must be an array of setting keys.");
            std::vector<std::string> keys;
            for (const json &k : args.at("keys"))
                if (k.is_string()) keys.push_back(k.get<std::string>());
            return run_on_ui([keys]() -> json {
                DynamicPrintConfig full = the_bundle().full_config_secure();
                json arr = json::array();
                json errors = json::array();
                for (const std::string &k : keys) {
                    try {
                        arr.push_back(describe_setting(resolve_setting_key(k), &full));
                    } catch (const ToolError &e) {
                        errors.push_back(e.what());
                    }
                }
                json j;
                j["settings"] = std::move(arr);
                if (!errors.empty())
                    j["errors"] = std::move(errors);
                return j;
            });
        });

    add(server, "get_settings", "Get settings",
        "Returns current setting values of the session (the effective configuration used for slicing). Pass keys, or a target with an optional "
        "category, or modified_only=true to get only the values differing from the saved presets. Without argument the modified settings are returned.",
        schema_object({{"keys", prop_array("Setting keys to read.", prop_string("Setting key"))},
                       {"target", prop_enum("Return all the settings of one group.", {"process", "filament", "printer", "project"})},
                       {"category", prop_string("With target: only this category (e.g. \"Strength\").")},
                       {"modified_only", prop_boolean("Only settings modified relative to the saved presets, with their saved value.")}}),
        ReadOnly | Idempotent,
        [](const json &args, ToolContext &) {
            return run_on_ui([args]() -> json {
                PresetBundle      &pb   = the_bundle();
                DynamicPrintConfig full = pb.full_config_secure();
                json j;
                if (args.contains("keys") && args.at("keys").is_array() && !args.at("keys").empty()) {
                    std::vector<std::string> keys;
                    json errors = json::array();
                    for (const json &k : args.at("keys")) {
                        if (!k.is_string()) continue;
                        try {
                            keys.push_back(resolve_setting_key(k.get<std::string>()));
                        } catch (const ToolError &e) {
                            errors.push_back(e.what());
                        }
                    }
                    j["settings"] = config_to_json(full, &keys);
                    if (!errors.empty())
                        j["errors"] = std::move(errors);
                    return j;
                }
                const bool modified_only = arg_bool(args, "modified_only", !arg_has(args, "target"));
                if (modified_only) {
                    j["process"] = diff_to_json(pb.prints.get_edited_preset().config, pb.prints.get_selected_preset().config);
                    j["printer"] = diff_to_json(pb.printers.get_edited_preset().config, pb.printers.get_selected_preset().config);
                    // Only the filament preset shown in the filament tab can hold unsaved modifications.
                    json filaments = json::array();
                    json fdiff     = diff_to_json(pb.filaments.get_edited_preset().config, pb.filaments.get_selected_preset().config);
                    if (!fdiff.empty()) {
                        const std::string edited = pb.filaments.get_edited_preset().name;
                        for (size_t i = 0; i < pb.filament_presets.size(); ++i)
                            if (pb.filament_presets[i] == edited) {
                                json item;
                                item["slot"]     = i + 1;
                                item["preset"]   = edited;
                                item["settings"] = fdiff;
                                filaments.push_back(std::move(item));
                            }
                    }
                    j["filaments"] = std::move(filaments);
                    json objects   = json::array();
                    for (int i = 0; i < int(wxGetApp().model().objects.size()); ++i) {
                        const json object = object_json(i, true);
                        if (object["settings"].empty())
                            continue;
                        json item;
                        item["id"]       = i;
                        item["name"]     = object["name"];
                        item["settings"] = object["settings"];
                        objects.push_back(std::move(item));
                    }
                    j["objects"] = std::move(objects);
                    return j;
                }
                SettingsTarget target = target_from_string(arg_string(args, "target"));
                std::vector<std::string> keys = arg_has(args, "category") ? keys_in_category(arg_string(args, "category"), target) : target_keys(target);
                if (keys.empty() && arg_has(args, "category")) {
                    std::string valid;
                    for (const std::string &c : categories(target)) valid += (valid.empty() ? "" : ", ") + c;
                    throw ToolError("No setting in category '" + arg_string(args, "category") + "'. Categories: " + valid + ".");
                }
                j["target"]   = target_name(target);
                j["settings"] = config_to_json(full, &keys);
                return j;
            });
        });

    add(server, "set_settings", "Set settings",
        "Changes setting values in the live session, e.g. target=process values={\"layer_height\": 0.16, \"sparse_infill_density\": \"25%\", "
        "\"enable_support\": true}. The change modifies the current preset (shown as modified in the application, not saved: use save_preset to keep it) "
        "and invalidates slice results. All or nothing: nothing is applied when a value is rejected. Use search_settings / describe_settings "
        "to find keys and valid values. Per object overrides go through set_object_settings.",
        schema_object({{"target", prop_enum("Group owning the keys. process: print quality / strength / speed / support settings. filament: material settings of one "
                                             "filament slot. printer: machine settings. project: plate type, flush volumes, prime tower position.",
                                             {"process", "filament", "printer", "project"})},
                       {"values", prop_object("Map of setting key to value. Numbers, booleans and strings are accepted; percentages as \"15%\"; "
                                              "per extruder / per filament vectors as arrays, or a single value applied to all.")},
                       {"slot", prop_integer("Filament slot number starting at 1 whose preset is edited (target=filament only). Default 1.")}},
                      {"target", "values"}),
        Idempotent,
        [](const json &args, ToolContext &) {
            SettingsTarget target = target_from_string(arg_string(args, "target"));
            if (!args.contains("values") || !args.at("values").is_object() || args.at("values").empty())
                throw ToolError("Argument 'values' must be a non empty object {setting_key: value}.");
            json values = args.at("values");
            int  slot   = arg_int(args, "slot", 1);
            return run_on_ui([=]() -> json {
                Plater       *p  = the_plater();
                PresetBundle &pb = the_bundle();
                if (p->is_background_process_slicing())
                    throw ToolError("Settings cannot be changed while slicing. Wait or call cancel_slice.");
                json res;
                switch (target) {
                case SettingsTarget::Process:
                    res           = apply_to_tab(Preset::TYPE_PRINT, target, values);
                    res["preset"] = pb.prints.get_edited_preset().name;
                    break;
                case SettingsTarget::Printer:
                    res           = apply_to_tab(Preset::TYPE_PRINTER, target, values);
                    res["preset"] = pb.printers.get_edited_preset().name;
                    break;
                case SettingsTarget::Filament:
                    edit_filament_slot(size_t(std::max(1, slot) - 1));
                    res = apply_to_tab(Preset::TYPE_FILAMENT, target, values);
                    res["slot"]   = std::max(1, slot);
                    res["preset"] = pb.filaments.get_edited_preset().name;
                    break;
                case SettingsTarget::Project: {
                    DynamicPrintConfig cfg = pb.project_config;
                    res = apply_settings(cfg, values, target);
                    DynamicPrintConfig changed;
                    if (res.contains("changed") && res.at("changed").is_object())
                        for (auto it = res.at("changed").begin(); it != res.at("changed").end(); ++it)
                            if (const ConfigOption *opt = cfg.option(it.key()))
                                changed.set_key_value(it.key(), opt->clone());
                    if (!changed.empty()) {
                        if (changed.has("curr_bed_type")) {
                            // Goes through the sidebar combo so the whole user interface follows.
                            const std::string name = cfg.opt_serialize("curr_bed_type");
                            p->sidebar().set_bed_type(name);
                            if (bed_type_name(p->sidebar().get_cur_select_bed_type()) != name)
                                res["warning"] = "Bed type '" + name + "' is not supported by the selected printer, the application kept '" +
                                                 bed_type_name(p->sidebar().get_cur_select_bed_type()) + "'.";
                            changed.erase("curr_bed_type");
                        }
                        if (!changed.empty()) {
                            pb.project_config.apply(changed);
                            p->on_config_change(changed);
                        }
                        p->update_project_dirty_from_presets();
                        p->update();
                    }
                    break;
                }
                default: throw ToolError("Use set_object_settings for per object overrides.");
                }
                if (res.contains("changed") && !res.at("changed").empty())
                    invalidate_all_plates();
                return res;
            }, 300);
        });

    add(server, "reset_settings", "Reset settings",
        "Reverts modified settings of the current process, filament or printer preset to the saved preset values.",
        schema_object({{"target", prop_enum("Group to revert.", {"process", "filament", "printer"})},
                       {"keys", prop_array("Setting keys to revert. Default: all modified settings of the target.", prop_string("Setting key"))},
                       {"slot", prop_integer("Filament slot number starting at 1 (target=filament only). Default 1.")}},
                      {"target"}),
        Idempotent,
        [](const json &args, ToolContext &) {
            SettingsTarget target = target_from_string(arg_string(args, "target"));
            Preset::Type   type   = target_preset_type(target);
            int            slot   = arg_int(args, "slot", 1);
            return run_on_ui([=]() -> json {
                Plater       *p  = the_plater();
                PresetBundle &pb = the_bundle();
                if (p->is_background_process_slicing())
                    throw ToolError("Settings cannot be changed while slicing.");
                if (type == Preset::TYPE_FILAMENT)
                    edit_filament_slot(size_t(std::max(1, slot) - 1));
                PresetCollection &coll = preset_collection(pb, type);
                Tab *tab = the_tab(type);
                std::vector<std::string> keys;
                if (args.contains("keys") && args.at("keys").is_array() && !args.at("keys").empty()) {
                    for (const json &k : args.at("keys"))
                        if (k.is_string()) keys.push_back(resolve_setting_key(k.get<std::string>()));
                } else
                    keys = coll.current_dirty_options();
                const DynamicPrintConfig &saved = coll.get_selected_preset().config;
                DynamicPrintConfig cfg = *tab->get_config();
                json reverted = json::array();
                for (const std::string &key : keys) {
                    const ConfigOption *s = saved.option(key);
                    const ConfigOption *c = cfg.option(key);
                    if (s == nullptr || (c != nullptr && *c == *s))
                        continue;
                    cfg.set_key_value(key, s->clone());
                    reverted.push_back(key);
                }
                if (!reverted.empty()) {
                    tab->load_config(cfg);
                    p->on_config_change(pb.full_config());
                    p->update_project_dirty_from_presets();
                    invalidate_all_plates();
                }
                json j;
                j["target"]         = target_name(target);
                j["reset"]          = std::move(reverted);
                j["still_modified"] = coll.current_dirty_options();
                return j;
            }, 300);
        });

    add(server, "set_bed_type", "Set bed type",
        "Sets the project wide build plate type (e.g. \"Cool Plate\", \"Engineering Plate\", \"High Temp Plate\", \"Textured PEI Plate\"). "
        "Valid values are the enum values of the curr_bed_type setting; the selected printer may support only some of them.",
        schema_object({{"bed_type", prop_string("Bed type name.")}}, {"bed_type"}), Idempotent,
        [](const json &args, ToolContext &) {
            std::string name = arg_string(args, "bed_type");
            return run_on_ui([name]() -> json {
                Plater *p = the_plater();
                const ConfigOptionDef *def = print_config_def.get("curr_bed_type");
                if (def == nullptr)
                    throw ToolError("Bed types are not available.");
                std::string wanted;
                std::string valid;
                for (size_t i = 0; i < def->enum_values.size(); ++i) {
                    valid += (valid.empty() ? "" : ", ") + def->enum_values[i];
                    if (boost::algorithm::iequals(def->enum_values[i], name) ||
                        (i < def->enum_labels.size() && boost::algorithm::iequals(def->enum_labels[i], name)))
                        wanted = def->enum_values[i];
                }
                if (wanted.empty())
                    throw ToolError("Unknown bed type '" + name + "'. Valid values: " + valid + ".");
                p->sidebar().set_bed_type(wanted);
                json supported = json::array();
                for (BedType t : p->sidebar().get_cur_combox_bed_types())
                    supported.push_back(bed_type_name(t));
                const std::string now = bed_type_name(p->sidebar().get_cur_select_bed_type());
                if (now != wanted)
                    throw ToolError("Bed type '" + wanted + "' is not supported by the selected printer. Supported: " + supported.dump() + ". Current: " + now + ".");
                invalidate_all_plates();
                json j;
                j["bed_type"]  = now;
                j["supported"] = std::move(supported);
                return j;
            }, 120);
        });

    // ---- Slicing -----------------------------------------------------------

    add(server, "validate", "Validate",
        "Checks whether the current plate can be sliced with the current settings and returns the blocking error and warnings, without slicing.",
        schema_object({{"plate", prop_integer(PLATE_DESC)}}), ReadOnly | Idempotent,
        [](const json &args, ToolContext &) {
            return run_on_ui([args]() -> json {
                Plater *p   = the_plater();
                if (p->is_background_process_slicing())
                    throw ToolError("Cannot validate while slicing.");
                int idx = resolve_plate(args);
                if (idx != p->get_partplate_list().get_curr_plate_index())
                    p->select_plate(idx);
                p->update(false, true);
                PartPlate *plate = p->get_partplate_list().get_plate(idx);
                json j;
                j["plate"] = idx + 1;
                std::vector<StringObjectException> warnings;
                StringObjectException err = p->background_process().validate(&warnings);
                json jw = json::array();
                for (const StringObjectException &w : warnings)
                    if (!w.string.empty()) jw.push_back(warning_json("warning", w.string));
                std::string error = err.string;
                if (error.empty() && !plate->has_printable_instances())
                    error = "The plate has no printable object.";
                if (error.empty() && plate->has_outside_object())
                    error = "An object is partly outside of the plate boundary.";
                j["valid"]    = error.empty();
                if (!error.empty()) {
                    j["error"] = error;
                    if (!err.opt_key.empty())
                        j["setting"] = err.opt_key;
                }
                j["warnings"] = std::move(jw);
                return j;
            }, 300);
        });

    add(server, "slice", "Slice",
        "Slices a plate (or all plates) with the current settings and waits for the result: estimated print time, filament usage per slot, "
        "cost and warnings. Progress is reported while slicing. Returns immediately when the plate is already sliced and nothing changed.",
        schema_object({{"plate", prop_any("Plate number starting at 1, or \"all\". Default: the current plate.")},
                       {"wait", prop_boolean("Wait for the slicing to finish. Default true. With false poll get_slice_status.")},
                       {"force", prop_boolean("Slice again even when a valid result exists. Default false.")},
                       {"timeout_seconds", prop_integer("Maximum time to wait, default 3600. The slicing is cancelled on timeout.")}}),
        Idempotent, &slice_tool);

    add(server, "get_slice_status", "Get slice status",
        "Tells whether a slicing is running, its progress, and which plates have a valid slice result.",
        schema_object(), ReadOnly | Idempotent,
        [](const json &, ToolContext &) { return run_on_ui([]() -> json { return slice_status_json(); }); });

    add(server, "cancel_slice", "Cancel slice", "Stops the running slicing.", schema_object(), Idempotent,
        [](const json &, ToolContext &) {
            return run_on_ui([]() -> json {
                Plater *p = the_plater();
                json j;
                const bool was_slicing = p->is_background_process_slicing();
                if (!p->background_process().idle())
                    p->background_process().stop();
                g_ui.slice_active = false;
                j["cancelled"] = was_slicing;
                if (!was_slicing)
                    j["message"] = "No slicing is running";
                return j;
            }, 120);
        });

    add(server, "get_slice_result", "Get slice result",
        "Returns the slice result of a plate (or all plates): print time, filament usage per slot in grams and meters, cost, tool changes, "
        "warnings and whether it is ready to print.",
        schema_object({{"plate", prop_any("Plate number starting at 1, or \"all\". Default: the current plate.")}}), ReadOnly | Idempotent,
        [](const json &args, ToolContext &) {
            return run_on_ui([args]() -> json {
                GUI::PartPlateList &list = the_plater()->get_partplate_list();
                if (arg_is_all(args, "plate")) {
                    json j;
                    json plates = json::array();
                    for (int i = 0; i < list.get_plate_count(); ++i) plates.push_back(plate_slice_json(i));
                    j["plates"] = std::move(plates);
                    return j;
                }
                int idx = resolve_plate(args);
                json j = plate_slice_json(idx);
                if (!j.value("sliced", false))
                    j["hint"] = "The plate is not sliced (or its result was invalidated by a change). Call slice.";
                return j;
            });
        });

    add(server, "export_gcode", "Export G-code",
        "Writes the G-code of a sliced plate to a plain .gcode file. The plate must be sliced first. "
        "For Bambu Lab printers prefer export_3mf (sliced .gcode.3mf).",
        schema_object({{"path", prop_string("Absolute path of the .gcode file to write.")}, {"plate", prop_integer(PLATE_DESC)}}, {"path"}), Destructive | Idempotent,
        [](const json &args, ToolContext &) {
            std::string path = expand_path(arg_string(args, "path"));
            return run_on_ui([args, path]() -> json {
                Plater    *p     = the_plater();
                int        idx   = resolve_plate(args);
                PartPlate *plate = p->get_partplate_list().get_plate(idx);
                if (p->is_background_process_slicing())
                    throw ToolError("Slicing is still running.");
                if (!plate->is_slice_result_valid() || plate->get_slice_result() == nullptr)
                    throw ToolError("Plate " + std::to_string(idx + 1) + " is not sliced. Call slice first.");
                std::string src = plate->get_slice_result()->filename;
                if (src.empty())
                    src = plate->get_tmp_gcode_path();
                if (src.empty() || !fs::exists(fs::path(src)))
                    throw ToolError("The G-code of plate " + std::to_string(idx + 1) + " is not available. Slice again with force=true.");
                fs::path out(path);
                if (out.has_parent_path() && !fs::exists(out.parent_path()))
                    throw ToolError("Directory does not exist: " + out.parent_path().string());
                boost::system::error_code ec;
                fs::copy_file(fs::path(src), out, fs::copy_options::overwrite_existing, ec);
                if (ec)
                    throw ToolError("Could not write " + path + ": " + ec.message());
                json j;
                j["path"]       = path;
                j["size_bytes"] = fs::file_size(out, ec);
                const json result = plate_slice_json(idx);
                for (const char *key : {"plate", "print_time", "total_weight_g", "warnings"})
                    if (result.contains(key))
                        j[key] = result[key];
                j["note"] = "Post-processing scripts configured in the process preset are not run by this export.";
                return j;
            }, 300);
        });

    add(server, "export_3mf", "Export 3MF",
        "Exports a .3mf file. With sliced=true (default) a sliced .gcode.3mf for one plate or all plates, ready to be printed by a Bambu Lab "
        "printer (the plates must be sliced). With sliced=false a copy of the project (models and settings) without changing the project file.",
        schema_object({{"path", prop_string("Absolute path of the file to write (.3mf or .gcode.3mf).")},
                       {"plate", prop_any("Plate number starting at 1, or \"all\". Default: the current plate. Sliced export only.")},
                       {"sliced", prop_boolean("Export the sliced G-code package. Default true.")}},
                      {"path"}),
        Destructive | Idempotent,
        [](const json &args, ToolContext &) {
            std::string path   = expand_path(arg_string(args, "path"));
            const bool  sliced = arg_bool(args, "sliced", true);
            return run_on_ui([args, path, sliced]() -> json {
                Plater        *p    = the_plater();
                GUI::PartPlateList &list = p->get_partplate_list();
                std::string target = path;
                if (!boost::algorithm::iends_with(target, ".3mf"))
                    target += sliced ? ".gcode.3mf" : ".3mf";
                fs::path out(target);
                if (out.has_parent_path() && !fs::exists(out.parent_path()))
                    throw ToolError("Directory does not exist: " + out.parent_path().string());
                json j;
                if (sliced) {
                    if (p->is_background_process_slicing())
                        throw ToolError("Slicing is still running.");
                    const bool all = arg_is_all(args, "plate");
                    int idx = all ? PLATE_ALL_IDX : resolve_plate(args);
                    if (all) {
                        bool any = false;
                        for (int i = 0; i < list.get_plate_count(); ++i) {
                            PartPlate *pl = list.get_plate(i);
                            if (pl->has_printable_instances() && !pl->is_slice_result_valid())
                                throw ToolError("Plate " + std::to_string(i + 1) + " is not sliced. Call slice with plate=\"all\" first.");
                            any = any || pl->is_slice_result_valid();
                        }
                        if (!any)
                            throw ToolError("No plate is sliced. Call slice first.");
                    } else if (!list.get_plate(idx)->is_slice_result_valid())
                        throw ToolError("Plate " + std::to_string(idx + 1) + " is not sliced. Call slice first.");
                    if (p->export_3mf(out, SaveStrategy::Silence | SaveStrategy::SplitModel | SaveStrategy::WithGcode | SaveStrategy::SkipModel, idx) < 0)
                        throw ToolError("Exporting the sliced 3mf to " + target + " failed.");
                    json plates = json::array();
                    for (int i = 0; i < list.get_plate_count(); ++i)
                        if ((all || i == idx) && list.get_plate(i)->is_slice_result_valid())
                            plates.push_back(plate_slice_json(i));
                    j["plates"] = std::move(plates);
                } else {
                    if (p->export_3mf(out, SaveStrategy::Silence | SaveStrategy::SplitModel | SaveStrategy::ShareMesh) < 0)
                        throw ToolError("Exporting the project to " + target + " failed.");
                }
                boost::system::error_code ec;
                j["path"]       = target;
                j["sliced"]     = sliced;
                j["size_bytes"] = fs::file_size(out, ec);
                return j;
            }, 600);
        });

    // ---- View --------------------------------------------------------------

    add(server, "get_plate_thumbnail", "Get plate thumbnail",
        "Renders a picture (PNG) of a build plate, drawn as a gray slab, with the objects on it. Useful to check placement and orientation.",
        schema_object({{"plate", prop_integer(PLATE_DESC)},
                       {"view", prop_enum("Camera angle. Default iso.", {"iso", "top", "front", "left", "right", "rear"})},
                       {"width", prop_integer("Image width in pixels, 64..2048. Default 512.")},
                       {"height", prop_integer("Image height in pixels, 64..2048. Default 512.")},
                       {"path", prop_string("Optional: also write the PNG to this file path.")}}),
        ReadOnly | Idempotent,
        [](const json &args, ToolContext &ctx) {
            const int   w    = std::clamp(arg_int(args, "width", 512), 64, 2048);
            const int   h    = std::clamp(arg_int(args, "height", 512), 64, 2048);
            std::string view = arg_string(args, "view", "iso");
            std::string path = arg_string(args, "path", "");
            if (!path.empty()) path = expand_path(path);
            Camera::ViewAngleType angle = Camera::ViewAngleType::Iso;
            if (view == "top") angle = Camera::ViewAngleType::Top_Plate;
            else if (view == "front") angle = Camera::ViewAngleType::Front;
            else if (view == "left") angle = Camera::ViewAngleType::Left;
            else if (view == "right") angle = Camera::ViewAngleType::Right;
            else if (view == "rear") angle = Camera::ViewAngleType::Rear;
            else if (view != "iso") throw ToolError("Unknown view '" + view + "'. Use iso, top, front, left, right or rear.");

            // The 3D canvas only gets its OpenGL context once the Prepare tab was shown.
            bool ready = run_on_ui([]() -> json {
                Plater     *p      = the_plater();
                GLCanvas3D *canvas = p->get_view3D_canvas3D();
                if (canvas != nullptr && canvas->is_initialized())
                    return true;
                if (wxGetApp().mainframe != nullptr)
                    wxGetApp().mainframe->select_tab(size_t(MainFrame::tp3DEditor));
                return false;
            }).get<bool>();
            if (!ready)
                ready = wait_on_ui([]() {
                    GLCanvas3D *canvas = the_plater()->get_view3D_canvas3D();
                    return canvas != nullptr && canvas->is_initialized();
                }, 8000, ctx);
            if (!ready)
                throw ToolError("The 3D view is not initialized (no OpenGL context yet). Open the Prepare tab of Bambu Studio and retry.");

            return run_on_ui([=]() -> json {
                Plater     *p      = the_plater();
                int         idx    = resolve_plate(args);
                GLCanvas3D *canvas = p->get_view3D_canvas3D();
                canvas->reload_scene(true);
                ThumbnailData    td;
                ThumbnailsParams tp = {{}, false, true, true, true, idx};
                canvas->render_thumbnail(td, (unsigned int) w, (unsigned int) h, tp, Camera::EType::Ortho, angle, false, false,
                                         GLCanvas3D::ExtraThumbData(GLCanvas3D::ThumbnailRenderRype::GLVolumes, ECanvasType::CanvasView3D, false, true));
                if (!td.is_valid())
                    throw ToolError("Rendering failed (the OpenGL view is not ready). Open the Prepare tab of Bambu Studio and retry.");
                std::string png = png_from_thumbnail(td);
                json j;
                j["plate"]  = idx + 1;
                j["width"]  = td.width;
                j["height"] = td.height;
                j["view"]   = view;
                if (!path.empty()) {
                    boost::nowide::ofstream out(path, std::ios::binary);
                    if (!out)
                        throw ToolError("Could not write " + path);
                    out.write(png.data(), std::streamsize(png.size()));
                    j["path"] = path;
                }
                json image;
                image["type"]     = "image";
                image["data"]     = base64_encode(png);
                image["mimeType"] = "image/png";
                j["_mcp_content"] = json::array({image});
                return j;
            }, 120);
        });

    add(server, "switch_view", "Switch view",
        "Switches the main tab of the application window: prepare (3D editor), preview (sliced toolpaths), device (printer monitor), project, home.",
        schema_object({{"view", prop_enum("Tab to show.", {"home", "prepare", "preview", "device", "project"})}}, {"view"}), Idempotent,
        [](const json &args, ToolContext &) {
            std::string view = arg_string(args, "view");
            return run_on_ui([view]() -> json {
                MainFrame *mf = wxGetApp().mainframe;
                if (mf == nullptr)
                    throw ToolError("The main window is not available.");
                size_t tab = 0;
                if (view == "home") tab = size_t(MainFrame::tpHome);
                else if (view == "prepare") tab = size_t(MainFrame::tp3DEditor);
                else if (view == "preview") tab = size_t(MainFrame::tpPreview);
                else if (view == "device") tab = size_t(MainFrame::tpMonitor);
                else if (view == "project") tab = size_t(MainFrame::tpProject);
                else throw ToolError("Unknown view '" + view + "'.");
                mf->select_tab(tab);
                // Selecting the tab from code does not switch the canvas the way a click does.
                if (view == "prepare")
                    the_plater()->select_view_3D("3D");
                else if (view == "preview")
                    the_plater()->select_view_3D("Preview");
                json j;
                j["view"] = view;
                return j;
            }, 120);
        });

    add(server, "undo", "Undo", "Undoes the last model / plate change (same as Ctrl+Z in the Prepare tab).", schema_object(), 0,
        [](const json &, ToolContext &) {
            return run_on_ui([]() -> json {
                Plater *p = the_plater();
                // Undo / redo only work from the Prepare tab.
                show_prepare_view();
                if (!p->can_undo())
                    throw ToolError(p->is_view3D_shown() ? "Nothing to undo." : "Undo is not available: the Prepare view could not be shown.");
                p->undo();
                json j;
                j["objects"]  = objects_json(false);
                j["can_undo"] = p->can_undo();
                j["can_redo"] = p->can_redo();
                return j;
            }, 120);
        });

    add(server, "redo", "Redo", "Redoes the last undone change.", schema_object(), 0,
        [](const json &, ToolContext &) {
            return run_on_ui([]() -> json {
                Plater *p = the_plater();
                show_prepare_view();
                if (!p->can_redo())
                    throw ToolError("Nothing to redo.");
                p->redo();
                json j;
                j["objects"]  = objects_json(false);
                j["can_undo"] = p->can_undo();
                j["can_redo"] = p->can_redo();
                return j;
            }, 120);
        });
}

// ---------------------------------------------------------------------------
// GuiService
// ---------------------------------------------------------------------------

struct GuiService::Impl
{
    std::unique_ptr<Server>        server;
    std::unique_ptr<HttpTransport> http;
    std::unique_ptr<DialogHook>    hook;
    HttpOptions                    options;
    std::string                    last_error;
    std::atomic<bool>              running{false};
    std::atomic<unsigned>          port{0};
};

GuiService::GuiService() : m_impl(new Impl()) {}

GuiService::~GuiService()
{
    // Normally stopped by GUI_App::shutdown() / OnExit(). At static destruction time the
    // UI is gone: only tear the transport down.
    if (m_impl->http) {
        g_stopping = true;
        fail_pending_calls();
        if (m_impl->server) m_impl->server->shutdown();
        m_impl->http->stop();
    }
    delete m_impl;
}

GuiService &GuiService::instance()
{
    static GuiService service;
    return service;
}

bool GuiService::start(std::string *error)
{
    if (m_impl->running)
        return true;
    stop(); // releases leftovers of a failed start
    g_stopping = false;

    const std::string instructions =
        "This server controls a running Bambu Studio (3D printing slicer) window; the user sees every change live. "
        "Typical flow: get_status, select_preset (printer, process, filament), add_models, arrange, set_settings, slice, "
        "get_slice_result, export_3mf or the printer tools. Use search_settings / describe_settings to discover setting keys and valid values. "
        "Objects are identified by 0-based id, plates and filament slots are numbered from 1. Units: mm, degrees, degrees Celsius.";
    m_impl->server = std::make_unique<Server>("bambu-studio", SLIC3R_VERSION, instructions);
    register_gui_tools(*m_impl->server);
    register_printer_tools(*m_impl->server);

    m_impl->http = std::make_unique<HttpTransport>(*m_impl->server, m_impl->options);
    std::string err;
    if (!m_impl->http->start(&err)) {
        m_impl->last_error = err.empty() ? "Could not start the MCP server." : err;
        BOOST_LOG_TRIVIAL(error) << "MCP server failed to start on port " << m_impl->options.port << ": " << m_impl->last_error;
        if (error) *error = m_impl->last_error;
        m_impl->http.reset();
        m_impl->server.reset();
        return false;
    }
    m_impl->port    = m_impl->http->port();
    m_impl->running = true;
    m_impl->last_error.clear();
    if (!m_impl->hook) {
        m_impl->hook = std::make_unique<DialogHook>();
        m_impl->hook->Register();
    }
    if (wxGetApp().plater() != nullptr)
        bind_events(wxGetApp().plater());
    BOOST_LOG_TRIVIAL(info) << "MCP server listening on " << url() << (m_impl->options.token.empty() ? " (no token)" : " (token required)");
    return true;
}

void GuiService::stop()
{
    if (!m_impl->http && !m_impl->server)
        return;
    BOOST_LOG_TRIVIAL(info) << "MCP server stopping";
    m_impl->running = false;
    // Order matters: the transport threads may be blocked waiting for this (UI) thread.
    g_stopping = true;
    if (m_impl->server)
        m_impl->server->shutdown();
    fail_pending_calls();
    if (m_impl->http)
        m_impl->http->stop();
    m_impl->http.reset();
    m_impl->server.reset();
    if (m_impl->hook) {
        m_impl->hook->Unregister();
        m_impl->hook.reset();
    }
    g_ui.deferred.clear();
    g_ui.slice_active = false;
    g_ui.suppressed_dialogs.clear();
}

bool GuiService::is_running() const { return m_impl->running; }

unsigned GuiService::port() const { return m_impl->running ? m_impl->port.load() : m_impl->options.port; }

std::string GuiService::url() const
{
    return "http://127.0.0.1:" + std::to_string(port()) + m_impl->options.endpoint;
}

const std::string &GuiService::last_error() const { return m_impl->last_error; }

void GuiService::bind_plater_events()
{
    if (wxGetApp().plater() != nullptr)
        bind_events(wxGetApp().plater());
}

void GuiService::apply_config()
{
    AppConfig *config = wxGetApp().app_config;
    if (config == nullptr)
        return;

    bool        enable = config->get_bool("mcp_server_enable");
    std::string port_s = config->get("mcp_server_port");
    std::string token  = config->get("mcp_server_token");
    bool        token_from_env = false;

    // Environment overrides, used for automation and testing without touching the preferences.
    if (const char *env = std::getenv("BAMBU_STUDIO_MCP"); env != nullptr && *env != 0 && std::string(env) != "0") {
        enable = true;
        if (const char *p = std::getenv("BAMBU_STUDIO_MCP_PORT"); p != nullptr && *p != 0)
            port_s = p;
        if (const char *t = std::getenv("BAMBU_STUDIO_MCP_TOKEN"); t != nullptr) {
            token          = t;
            token_from_env = true;
        }
    }

    unsigned port = 13619;
    try {
        int v = std::stoi(port_s);
        if (v >= 0 && v <= 65535)
            port = unsigned(v);
    } catch (...) {
    }

    if (!enable) {
        stop();
        m_impl->last_error.clear();
        m_impl->options.port = port;
        return;
    }

    if (token.empty() && !token_from_env) {
        // First enable: protect the server with a random token, shown in Preferences.
        token = generate_token();
        config->set("mcp_server_token", token);
        if (is_main_thread_active())
            config->save();
    }

    HttpOptions options;
    options.bind_address = "127.0.0.1";
    options.port         = port;
    options.token        = token;
    if (m_impl->running && m_impl->options.port == options.port && m_impl->options.token == options.token)
        return;
    stop();
    m_impl->options = options;
    start(nullptr);
}

} // namespace MCP
} // namespace Slic3r
