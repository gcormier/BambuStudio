// MCP printer control tools (GUI mode only).
//
// Every access to DeviceManager / MachineObject / NetworkAgent / Plater is
// done on the wx main thread through run_on_ui(). MachineObject pointers are
// never kept across calls: they are resolved again by dev_id each time.

#include "McpGui.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <wx/string.h>

#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/ProjectTask.hpp"
#include "libslic3r/Model.hpp"

#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/GUI/SelectMachine.hpp"
#include "slic3r/GUI/Jobs/ProgressIndicator.hpp"
#include "slic3r/GUI/Jobs/PrintJob.hpp"
#include "slic3r/GUI/Jobs/SendJob.hpp"
#include "slic3r/GUI/DeviceCore/DevManager.h"
#include "slic3r/GUI/DeviceCore/DevDefs.h"
#include "slic3r/GUI/DeviceCore/DevAxis.h"
#include "slic3r/GUI/DeviceCore/DevBed.h"
#include "slic3r/GUI/DeviceCore/DevChamber.h"
#include "slic3r/GUI/DeviceCore/DevExtruderSystem.h"
#include "slic3r/GUI/DeviceCore/DevFan.h"
#include "slic3r/GUI/DeviceCore/DevFilaSwitch.h"
#include "slic3r/GUI/DeviceCore/DevFilaSystem.h"
#include "slic3r/GUI/DeviceCore/DevHMS.h"
#include "slic3r/GUI/DeviceCore/DevHMSQuery.h"
#include "slic3r/GUI/DeviceCore/DevLamp.h"
#include "slic3r/GUI/DeviceCore/DevMapping.h"
#include "slic3r/GUI/DeviceCore/DevMappingNozzle.h"
#include "slic3r/GUI/DeviceCore/DevNozzleRack.h"
#include "slic3r/GUI/DeviceCore/DevNozzleSystem.h"
#include "slic3r/GUI/DeviceCore/DevStorage.h"
#include "slic3r/Utils/NetworkAgent.hpp"

namespace Slic3r {
namespace MCP {

using Slic3r::GUI::wxGetApp;

namespace {

std::string to_u8(const wxString &s) { return std::string(s.utf8_str()); }

std::string lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return s;
}

// ---- lookups (UI thread only) ----------------------------------------------

NetworkAgent *require_agent()
{
    NetworkAgent *agent = wxGetApp().getAgent();
    if (agent == nullptr)
        throw ToolError("The Bambu network plugin is not installed or not loaded, printer tools are unavailable. "
                        "Install the network plugin from Bambu Studio (it is offered at first start or in Preferences) and restart.");
    return agent;
}

DeviceManager *require_dev()
{
    DeviceManager *dev = wxGetApp().getDeviceManager();
    if (dev == nullptr)
        throw ToolError("The device manager is not initialized yet. Try again in a few seconds.");
    return dev;
}

// Finds a machine by dev_id (serial) or, failing that, by name. An empty key
// means the currently selected machine. Returns nullptr when not found.
MachineObject *find_machine(DeviceManager *dev, const std::string &key)
{
    if (key.empty())
        return dev->get_selected_machine();

    std::map<std::string, MachineObject *> my    = dev->get_my_machine_list();
    std::map<std::string, MachineObject *> local = dev->get_local_machinelist();
    auto it = my.find(key);
    if (it != my.end() && it->second) return it->second;
    it = local.find(key);
    if (it != local.end() && it->second) return it->second;

    const std::string want = lower(key);
    for (auto *list : {&my, &local})
        for (auto &kv : *list)
            if (kv.second && lower(kv.second->get_dev_name()) == want) return kv.second;
    return nullptr;
}

MachineObject *require_machine(const json &args)
{
    require_agent();
    DeviceManager *dev = require_dev();
    const std::string key = arg_string(args, "dev_id", "");
    MachineObject *obj = find_machine(dev, key);
    if (obj == nullptr) {
        if (key.empty())
            throw ToolError("No printer is selected. Call list_printers, then select_printer (or pass dev_id).");
        throw ToolError("Printer '" + key + "' was not found. Call list_printers to see the known printers.");
    }
    return obj;
}

// A machine that can receive commands right now.
MachineObject *require_command_target(const json &args)
{
    MachineObject *obj = require_machine(args);
    DeviceManager *dev = require_dev();
    MachineObject *sel = dev->get_selected_machine();
    if (obj->is_lan_mode_printer()) {
        // Only one LAN MQTT connection exists at a time: the selected machine.
        if (sel != obj)
            throw ToolError("Printer '" + obj->get_dev_name() + "' is a LAN mode printer and is not the selected printer. "
                            "Call select_printer first.");
        if (!obj->is_connected())
            throw ToolError("Printer '" + obj->get_dev_name() + "' is not connected (LAN). Call select_printer and check the access code and IP.");
    } else {
        if (!wxGetApp().is_user_login())
            throw ToolError("Not logged in to a Bambu account, cloud printers cannot be controlled. Log in from the Bambu Studio window.");
        if (!obj->is_online())
            throw ToolError("Printer '" + obj->get_dev_name() + "' is offline.");
    }
    return obj;
}

void check_published(int rc, const std::string &what)
{
    if (rc != 0)
        throw ToolError("Failed to send the '" + what + "' command to the printer (result " + std::to_string(rc) +
                        "). The printer may be disconnected, or this control is blocked for the current account.");
}

json ok_result(MachineObject *obj, const std::string &what)
{
    json r;
    r["ok"]      = true;
    r["command"] = what;
    r["dev_id"]  = obj->get_dev_id();
    r["note"]    = "Command published. Printers apply commands asynchronously, call get_printer_status to confirm.";
    return r;
}

json dev_id_prop()
{
    return prop_string("Printer serial number (dev_id) or printer name as shown by list_printers. Defaults to the selected printer.");
}

const char *speed_level_name(DevPrintingSpeedLevel lvl)
{
    switch (lvl) {
    case SPEED_LEVEL_SILENCE: return "silent";
    case SPEED_LEVEL_NORMAL: return "standard";
    case SPEED_LEVEL_RAPID: return "sport";
    case SPEED_LEVEL_RAMPAGE: return "ludicrous";
    default: return "unknown";
    }
}

const char *sdcard_state_name(DevStorage::SdcardState s)
{
    switch (s) {
    case DevStorage::NO_SDCARD: return "none";
    case DevStorage::HAS_SDCARD_NORMAL: return "normal";
    case DevStorage::HAS_SDCARD_ABNORMAL: return "abnormal";
    case DevStorage::HAS_SDCARD_READONLY: return "readonly";
    default: return "unknown";
    }
}

// ---- state serialization (UI thread only) ----------------------------------

json machine_summary(MachineObject *obj, MachineObject *selected, bool is_mine)
{
    json j;
    j["dev_id"]          = obj->get_dev_id();
    j["name"]            = obj->get_dev_name();
    j["model_id"]        = obj->printer_type;
    j["model"]           = to_u8(obj->get_printer_type_display_str());
    j["ip"]              = obj->get_dev_ip();
    j["connection_type"] = obj->connection_type();
    j["lan_mode"]        = obj->is_lan_mode_printer();
    j["online"]          = obj->is_online();
    j["connected"]       = obj->is_connected();
    j["selected"]        = (obj == selected);
    j["bind_state"]      = obj->bind_state;
    j["has_access_code"] = obj->has_access_right();
    // Usable = can be selected and controlled without further credentials.
    j["usable"]          = is_mine;
    j["print_state"]     = obj->print_status;
    return j;
}

json tray_to_json(const DevAmsTray &tray)
{
    json t;
    t["slot_id"]         = tray.id;
    t["ams_id"]          = tray.ams_id;
    t["exists"]          = tray.is_exists;
    t["info_ready"]      = tray.is_tray_info_ready();
    t["filament_type"]   = tray.m_fila_type;
    t["sub_brand"]       = tray.sub_brands;
    t["color"]           = tray.color; // RRGGBBAA
    if (tray.cols.size() > 1) t["colors"] = tray.cols;
    t["filament_id"]     = tray.setting_id; // tray_info_idx, e.g. GFA00
    t["setting_id"]      = tray.filament_setting_id;
    t["is_bambu_rfid"]   = tray.is_bbl;
    t["remain_percent"]  = tray.remain;
    if (tray.remain_g >= 0) t["remain_g"] = tray.remain_g;
    t["weight"]          = tray.weight;
    t["diameter"]        = tray.diameter;
    t["nozzle_temp_min"] = tray.nozzle_temp_min;
    t["nozzle_temp_max"] = tray.nozzle_temp_max;
    t["k"]               = tray.k;
    t["cali_idx"]        = tray.cali_idx;
    return t;
}

json ams_to_json(MachineObject *obj)
{
    json out;
    out["dev_id"]  = obj->get_dev_id();
    out["has_ams"] = obj->HasAms();
    json ams_arr   = json::array();
    json ext_arr   = json::array();
    std::shared_ptr<DevFilaSystem> fila = obj->GetFilaSystem();
    if (fila) {
        for (const auto &kv : fila->GetAmsList()) {
            DevAms *ams = kv.second;
            if (ams == nullptr) continue;
            json a;
            a["ams_id"]           = ams->GetAmsId();
            a["name"]             = to_u8(ams->GetDisplayName());
            a["type"]             = int(ams->GetAmsType());
            a["humidity_level"]   = ams->GetHumidityLevel();
            a["humidity_percent"] = ams->GetHumidityPercent();
            a["temperature"]      = ams->GetCurrentTemperature();
            a["dry_time_left_min"] = ams->GetLeftDryTime();
            json ext = json::array();
            for (int e : ams->GetBindedExtruderSet()) ext.push_back(e);
            a["extruders"] = ext;
            json trays = json::array();
            for (const auto &tkv : ams->GetTrays()) {
                if (tkv.second == nullptr) continue;
                json t = tray_to_json(*tkv.second);
                t["tray_index"] = fila->GetTrayIdByAmsSlotId(ams->GetAmdIdInt(), atoi(tkv.second->id.c_str()));
                trays.push_back(t);
            }
            a["trays"] = trays;
            ams_arr.push_back(a);
        }
        for (const auto &kv : fila->GetVirtualTrays()) {
            json t = tray_to_json(kv.second);
            t["ams_id"]  = kv.first; // 255 = main external spool, 254 = deputy external spool
            t["slot_id"] = "0";
            ext_arr.push_back(t);
        }
    }
    out["ams"]             = ams_arr;
    out["external_spools"] = ext_arr;
    if (DevExtderSystem *ext = obj->GetExtderSystem()) {
        out["current_ams_id"]  = ext->GetCurrentAmsId();
        out["current_slot_id"] = ext->GetCurrentSlotId();
    }
    out["note"] = "ams_id 255 (and 254 on dual nozzle printers) designates the external spool. "
                  "Use ams_id and slot_id with ams_change_filament and in send_print ams_mapping.";
    return out;
}

json status_to_json(MachineObject *obj, bool raw)
{
    DeviceManager *dev = require_dev();
    json j = machine_summary(obj, dev->get_selected_machine(), true);
    j["info_ready"]  = obj->is_info_ready(false);
    j["wifi_signal"] = obj->wifi_signal;

    json p;
    p["state"]             = obj->print_status; // IDLE, RUNNING, PAUSE, FINISH, FAILED, SLICING, PREPARE
    p["is_printing"]       = obj->is_in_printing();
    p["can_pause"]         = obj->can_pause();
    p["can_resume"]        = obj->can_resume();
    p["can_stop"]          = obj->can_abort();
    p["can_print"]         = obj->can_print();
    p["stage"]             = to_u8(obj->get_curr_stage());
    p["percent"]           = obj->mc_print_percent;
    p["remaining_seconds"] = obj->mc_left_time;
    p["current_layer"]     = obj->curr_layer;
    p["total_layers"]      = obj->total_layers;
    p["task_name"]         = obj->subtask_name;
    p["gcode_file"]        = obj->m_gcode_file;
    p["job_id"]            = obj->job_id_;
    p["task_id"]           = obj->task_id_;
    p["subtask_id"]        = obj->subtask_id_;
    p["speed_level"]       = speed_level_name(obj->GetPrintingSpeedLevel());
    p["speed_percent"]     = obj->printing_speed_mag;
    j["print"] = p;

    json temps;
    json nozzles = json::array();
    if (DevExtderSystem *ext = obj->GetExtderSystem()) {
        for (const DevExtder &e : ext->GetExtruders()) {
            json n;
            n["extruder_id"]     = e.GetExtId();
            n["temp"]            = e.GetCurrentTemp();
            n["target"]          = e.GetTargetTemp();
            n["nozzle_diameter"] = e.GetNozzleDiameter();
            n["nozzle_type"]     = DevNozzle::GetNozzleTypeString(e.GetNozzleType());
            n["nozzle_flow"]     = DevNozzle::GetNozzleFlowTypeString(e.GetNozzleFlowType());
            n["has_filament"]    = e.HasFilamentInExt();
            nozzles.push_back(n);
        }
        temps["current_extruder_id"] = ext->GetCurrentExtderId();
    }
    temps["nozzles"] = nozzles;
    if (DevBed *bed = obj->GetBed()) {
        temps["bed"]        = bed->GetBedTemp();
        temps["bed_target"] = bed->GetBedTempTarget();
        temps["bed_limit"]  = obj->get_bed_temperature_limit();
    }
    if (std::shared_ptr<DevChamber> ch = obj->GetChamber()) {
        temps["has_chamber"]    = ch->HasChamber();
        temps["chamber"]        = ch->GetChamberTemp();
        temps["chamber_target"] = ch->GetChamberTempTarget();
        temps["chamber_editable"] = ch->SupportChamberEdit();
        if (ch->SupportChamberEdit()) {
            temps["chamber_min"] = ch->GetChamberTempEditMin();
            temps["chamber_max"] = ch->GetChamberTempEditMax();
        }
    }
    j["temperatures"] = temps;

    if (DevFan *fan = obj->GetFan()) {
        json f;
        // Raw values as reported by the printer (legacy protocol: 0..255).
        f["part_cooling"] = fan->GetCoolingFanSpeed();
        f["aux"]          = fan->GetBigFan1Speed();
        f["chamber"]      = fan->GetBigFan2Speed();
        f["heatbreak"]    = fan->GetHeatBreakFanSpeed();
        f["air_duct"]     = fan->GetSupportAirduct();
        j["fans"] = f;
    }
    if (DevLamp *lamp = obj->GetLamp())
        j["chamber_light_on"] = lamp->IsChamberLightOn();
    if (DevStorage *st = obj->GetStorage())
        j["storage"] = sdcard_state_name(st->get_sdcard_state());

    json errors;
    errors["print_error"]     = obj->print_error;
    errors["print_error_str"] = obj->get_print_error_str();
    json hms = json::array();
    if (DevHMS *h = obj->GetHMS()) {
        for (const DevHMSItem &item : h->GetHMSItems()) {
            json e;
            const std::string code = item.get_long_error_code();
            e["code"]  = code;
            e["level"] = int(item.get_level()); // 1 fatal, 2 serious, 3 common, 4 info
            if (auto *mgr = wxGetApp().get_hms_query_mgr()) {
                GUI::HMSResult res = mgr->query_hms(obj->get_dev_id(), code);
                if (!res.text.empty()) e["text"] = to_u8(res.text);
            }
            hms.push_back(e);
        }
    }
    errors["hms"] = hms;
    j["errors"]   = errors;

    json cam;
    cam["recording"]  = obj->camera_recording;
    cam["timelapse"]  = obj->camera_timelapse;
    cam["resolution"] = obj->camera_resolution;
    j["camera"] = cam;

    json caps;
    caps["send_to_storage"]  = obj->is_support_send_to_sdcard;
    caps["timelapse"]        = obj->is_support_timelapse;
    caps["bed_leveling"]     = obj->is_support_bed_leveling;
    caps["flow_calibration"] = obj->is_support_flow_calibration;
    caps["pa_calibration"]   = obj->is_support_pa_calibration;
    caps["skip_objects"]     = obj->is_support_partskip;
    caps["print_with_emmc"]  = obj->is_support_print_with_emmc;
    caps["cloud_print_only"] = obj->is_support_cloud_print_only;
    caps["multi_extruders"]  = obj->is_multi_extruders();
    caps["has_ams"]          = obj->HasAms();
    j["capabilities"] = caps;
    j["firmware"]     = obj->get_ota_version();

    if (raw) j["raw"] = obj->print_json.merged_print();
    return j;
}

// ---- job plumbing ----------------------------------------------------------

// Progress indicator stub handed to PrintJob / SendJob. The Job base class
// calls it on the UI thread; tool handler threads read snapshots.
class JobProgress : public ProgressIndicator
{
public:
    void clear_percent() override {}
    void show_error_info(wxString msg, int code, wxString description, wxString extra) override
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_error = to_u8(msg);
        if (!description.empty()) m_error += " " + to_u8(description);
        if (!extra.empty()) m_error += " " + to_u8(extra);
        m_error_code = code;
        m_has_error  = true;
    }
    void set_range(int range) override { std::lock_guard<std::mutex> lk(m_mutex); m_range = range; }
    void set_cancel_callback(CancelFn = CancelFn()) override {}
    void set_progress(int pr) override { std::lock_guard<std::mutex> lk(m_mutex); m_progress = pr; }
    void set_status_text(const char *text) override
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (text != nullptr && *text != 0) m_status = text;
    }
    int get_range() const override { std::lock_guard<std::mutex> lk(m_mutex); return m_range; }

    void set_error(const std::string &msg)
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_error     = msg;
        m_has_error = true;
    }
    struct Snapshot { int progress; std::string status; bool has_error; std::string error; int error_code; };
    Snapshot snapshot() const
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        return {m_progress, m_status, m_has_error, m_error, m_error_code};
    }

private:
    mutable std::mutex m_mutex;
    int                m_range      = 100;
    int                m_progress   = 0;
    std::string        m_status;
    bool               m_has_error  = false;
    std::string        m_error;
    int                m_error_code = 0;
};

// Jobs are wxEvtHandlers that must be destroyed on the UI thread after they
// were finalized. Jobs abandoned by a timed out or cancelled tool call are
// parked here and purged later. UI thread only.
std::vector<std::shared_ptr<GUI::Job>> &parked_jobs()
{
    static std::vector<std::shared_ptr<GUI::Job>> jobs;
    return jobs;
}

void purge_parked_jobs()
{
    auto &jobs = parked_jobs();
    jobs.erase(std::remove_if(jobs.begin(), jobs.end(),
                              [](const std::shared_ptr<GUI::Job> &j) { return !j || (!j->is_running() && j->is_finalized()); }),
               jobs.end());
}

struct JobHolder
{
    std::shared_ptr<GUI::Job>    job; // touched on the UI thread only
    std::shared_ptr<JobProgress> progress = std::make_shared<JobProgress>();
};

// Waits (from a tool handler thread) until the job in holder has finished,
// forwarding progress. Returns "ok", "cancelled" or "timeout".
std::string wait_for_job(const std::shared_ptr<JobHolder> &holder, int timeout_seconds, ToolContext &ctx)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_seconds);
    std::string outcome;
    int last_progress = -1;
    std::string last_status;
    for (;;) {
        bool done = run_on_ui([holder]() -> json {
            return json(!holder->job || (!holder->job->is_running() && holder->job->is_finalized()));
        }, 30).get<bool>();
        JobProgress::Snapshot snap = holder->progress->snapshot();
        if (ctx.report_progress && (snap.progress != last_progress || snap.status != last_status)) {
            ctx.report_progress(double(std::min(snap.progress, 100)), snap.status);
            last_progress = snap.progress;
            last_status   = snap.status;
        }
        if (done) { outcome = "ok"; break; }
        if (ctx.is_cancelled && ctx.is_cancelled()) { outcome = "cancelled"; break; }
        if (std::chrono::steady_clock::now() >= deadline) { outcome = "timeout"; break; }
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }
    // Release or park the job on the UI thread.
    run_on_ui([holder, outcome]() -> json {
        if (holder->job) {
            if (outcome != "ok") {
                holder->job->cancel();
                parked_jobs().push_back(holder->job);
            }
            holder->job.reset();
        }
        purge_parked_jobs();
        return json::object();
    }, 30);
    return outcome;
}

// Makes dev_id the selected machine when it is not yet (UI thread).
// Returns true when a (re)connection was triggered.
bool ensure_selected(DeviceManager *dev, MachineObject *obj)
{
    if (dev->get_selected_machine() == obj) {
        if (obj->is_lan_mode_printer() && !obj->is_connected() && !obj->is_connecting())
            obj->connect(obj->local_use_ssl_for_mqtt);
        return false;
    }
    const std::string id = obj->get_dev_id();
    if (!dev->set_selected_machine(id))
        throw ToolError("Printer '" + id + "' cannot be selected. LAN printers need an access code (use connect_lan_printer), "
                        "cloud printers must be bound to the logged in account.");
    return true;
}

// Selects the printer and waits until its state was pushed. Returns dev_id.
std::string select_and_wait(const json &args, int wait_seconds, ToolContext &ctx, bool *ready_out = nullptr)
{
    std::string dev_id = run_on_ui([&args]() -> json {
        MachineObject *obj = require_machine(args);
        DeviceManager *dev = require_dev();
        if (!obj->is_lan_mode_printer() && !wxGetApp().is_user_login())
            throw ToolError("Not logged in to a Bambu account, cloud printers cannot be used. Log in from the Bambu Studio window.");
        ensure_selected(dev, obj);
        return json(obj->get_dev_id());
    }).get<std::string>();

    bool ready = true;
    if (wait_seconds > 0) {
        ready = wait_on_ui([dev_id]() {
            DeviceManager *dev = wxGetApp().getDeviceManager();
            MachineObject *obj = dev ? dev->get_selected_machine() : nullptr;
            return obj != nullptr && obj->get_dev_id() == dev_id && obj->is_info_ready(false);
        }, wait_seconds * 1000, ctx);
    }
    if (ready_out) *ready_out = ready;
    return dev_id;
}

// ---- AMS mapping (UI thread only) ------------------------------------------

struct MappingStrings
{
    std::string v0, v1, info;
    bool        uses_ams = false;
    bool        uses_ext = false;
    json        summary  = json::array();
};

// Project filaments used by the plate, in the form expected by DevMappingUtil.
std::vector<FilamentInfo> collect_plate_filaments(GUI::PartPlate *plate, const std::vector<int> &filament_maps)
{
    std::vector<FilamentInfo> out;
    PresetBundle *bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr) return out;
    const size_t extruder_nums = [&]() -> size_t {
        auto *opt = bundle->printers.get_edited_preset().config.option<ConfigOptionFloatsNullable>("nozzle_diameter");
        return opt ? opt->values.size() : 1;
    }();
    for (int used : plate->get_used_filaments()) {
        const int idx = used - 1;
        if (idx < 0 || idx >= int(bundle->filament_presets.size())) continue;
        if (extruder_nums >= 2 && idx < int(filament_maps.size()) && filament_maps[idx] == 0) continue; // mixed filament
        FilamentInfo info;
        info.id = idx;
        if (Preset *preset = bundle->filaments.find_preset(bundle->filament_presets[idx])) {
            std::string display_type;
            info.type        = preset->config.get_filament_type(display_type);
            info.filament_id = preset->filament_id;
            info.setting_id  = preset->setting_id;
            auto *vendor = dynamic_cast<ConfigOptionStrings *>(preset->config.option("filament_vendor"));
            if (vendor && !vendor->values.empty()) info.brand = vendor->values[0];
        }
        std::string colour = bundle->project_config.opt_string("filament_colour", (unsigned int) idx);
        // #RRGGBB -> #RRGGBBAA as the print dialog does.
        if (colour.size() == 7) colour += "FF";
        std::transform(colour.begin(), colour.end(), colour.begin(), [](unsigned char c) { return char(std::toupper(c)); });
        info.color = colour;
        GUI::fill_slicing_nozzle_info(info, filament_maps);
        out.push_back(info);
    }
    return out;
}

bool is_ext_id(const std::string &ams_id) { return ams_id == VIRTUAL_AMS_MAIN_ID_STR || ams_id == VIRTUAL_AMS_DEPUTY_ID_STR; }

// Automatic mapping, following SelectMachineDialog::do_ams_mapping.
bool auto_mapping(MachineObject *obj, const std::vector<FilamentInfo> &filaments, const std::vector<int> &filament_maps,
                  bool use_ams, std::vector<FilamentInfo> &result)
{
    if (!obj->HasAms()) use_ams = false;
    const bool check_nozzle = GUI::check_nozzle_type_for_ams_mapping(obj, GUI::PrintFromType::FROM_NORMAL);
    const NozzleMatchWeight weight = check_nozzle ? NozzleMatchWeight::Require : NozzleMatchWeight::Ignore;
    const int extruder_nums = obj->GetExtderSystem() ? obj->GetExtderSystem()->GetTotalExtderCount() : 1;
    std::vector<bool> map_opt; // use_left_ams, use_right_ams, use_left_ext, use_right_ext
    int rc = 0;
    if (extruder_nums > 1) {
        const bool hybrid = obj->GetFilaSwitch() && obj->GetFilaSwitch()->IsInstalled();
        if (!hybrid) {
            std::vector<FilamentInfo> left, right, res_left, res_right;
            for (const FilamentInfo &f : filaments) {
                if (f.id < 0 || f.id >= int(filament_maps.size())) continue;
                if (filament_maps[f.id] == 1) left.push_back(f);
                else if (filament_maps[f.id] == 2) right.push_back(f);
            }
            bool has_left_ams = false, has_right_ams = false;
            for (const auto &kv : obj->GetFilaSystem()->GetAmsList()) {
                if (kv.second == nullptr) continue;
                if (kv.second->GetBindedExtruderSet().count(MAIN_EXTRUDER_ID) != 0) has_right_ams = true;
                if (kv.second->GetBindedExtruderSet().count(DEPUTY_EXTRUDER_ID) != 0) has_left_ams = true;
            }
            map_opt = {true, false, !has_left_ams, false};
            if (!use_ams) { map_opt[0] = false; map_opt[2] = true; }
            int r1 = DevMappingUtil::ams_filament_mapping(obj, left, res_left, map_opt, std::vector<int>(), false, false, weight);
            map_opt = {false, true, false, !has_right_ams};
            if (!use_ams) { map_opt[1] = false; map_opt[3] = true; }
            int r2 = DevMappingUtil::ams_filament_mapping(obj, right, res_right, map_opt, std::vector<int>(), false, false, weight);
            result.clear();
            result.insert(result.end(), res_left.begin(), res_left.end());
            result.insert(result.end(), res_right.begin(), res_right.end());
            std::sort(result.begin(), result.end(), [](const FilamentInfo &a, const FilamentInfo &b) { return a.id < b.id; });
            rc = (r1 != 0 || r2 != 0) ? 1 : 0;
        } else {
            map_opt = {use_ams, use_ams, false, false};
            rc = DevMappingUtil::ams_filament_mapping(obj, filaments, result, map_opt, std::vector<int>(), false, false, weight);
        }
    } else {
        map_opt = {false, use_ams, false, !use_ams};
        rc = DevMappingUtil::ams_filament_mapping(obj, filaments, result, map_opt, std::vector<int>(), false, false, weight);
    }
    return rc == 0;
}

// Explicit mapping given by the agent: [{filament: 1-based project filament, ams_id, slot_id}]
std::vector<FilamentInfo> explicit_mapping(MachineObject *obj, const std::vector<FilamentInfo> &filaments, const json &mapping)
{
    if (!mapping.is_array()) throw ToolError("'ams_mapping' must be an array of {filament, ams_id, slot_id} objects.");
    std::shared_ptr<DevFilaSystem> fila = obj->GetFilaSystem();
    std::vector<FilamentInfo> result;
    for (const FilamentInfo &f : filaments) {
        const json *entry = nullptr;
        for (const json &m : mapping)
            if (m.is_object() && arg_int(m, "filament") == f.id + 1) entry = &m;
        if (entry == nullptr)
            throw ToolError("'ams_mapping' has no entry for project filament " + std::to_string(f.id + 1) +
                            " which is used by this plate. Provide every used filament or omit ams_mapping for automatic matching.");
        const int ams_id  = arg_int(*entry, "ams_id");
        const int slot_id = arg_int(*entry, "slot_id", 0);
        FilamentInfo r = f;
        r.ams_id = std::to_string(ams_id);
        if (ams_id == VIRTUAL_TRAY_MAIN_ID || ams_id == VIRTUAL_TRAY_DEPUTY_ID) {
            r.slot_id = "0";
            r.tray_id = ams_id;
            if (fila) {
                if (std::optional<DevAmsTray> vt = fila->GetVirtualTray(ams_id)) {
                    r.color  = vt->color;
                    r.type   = vt->m_fila_type.empty() ? f.type : vt->m_fila_type;
                    r.colors = vt->cols;
                }
            }
        } else {
            DevAmsTray *tray = fila ? fila->GetAmsTray(std::to_string(ams_id), std::to_string(slot_id)) : nullptr;
            if (tray == nullptr || !tray->is_exists)
                throw ToolError("AMS " + std::to_string(ams_id) + " slot " + std::to_string(slot_id) +
                                " does not exist or is empty. Call get_ams to see the loaded slots.");
            r.slot_id = std::to_string(slot_id);
            r.tray_id = fila->GetTrayIdByAmsSlotId(ams_id, slot_id);
            r.color   = tray->color;
            r.type    = tray->m_fila_type;
            r.colors  = tray->cols;
            r.remain  = tray->remain;
        }
        result.push_back(r);
    }
    return result;
}

int task_nozzle_id(int filament_map_nozzle_id)
{
    if (filament_map_nozzle_id == int(GUI::FilamentMapNozzleId::NOZZLE_LEFT)) return int(GUI::CloudTaskNozzleId::NOZZLE_LEFT);
    if (filament_map_nozzle_id == int(GUI::FilamentMapNozzleId::NOZZLE_RIGHT)) return int(GUI::CloudTaskNozzleId::NOZZLE_RIGHT);
    return filament_map_nozzle_id;
}

// Mirrors SelectMachineDialog::get_ams_mapping_result (FROM_NORMAL branch).
MappingStrings serialize_mapping(GUI::PartPlate *plate, const std::vector<FilamentInfo> &filaments, const std::vector<FilamentInfo> &result)
{
    MappingStrings out;
    PresetBundle *bundle = wxGetApp().preset_bundle;
    const std::vector<int> filament_maps = plate->get_filament_maps();
    const int preset_count  = int(bundle->filament_presets.size());
    const int mapping_count = std::min(preset_count, int(MAX_PHYSICAL_FILAMENT_COUNT));
    json v0 = json::array(), v1 = json::array(), info = json::array();
    for (int i = 0; i < mapping_count; ++i) {
        int  tray_id = -1;
        json item_v1;
        item_v1["ams_id"]  = 0xff;
        item_v1["slot_id"] = 0xff;
        json item;
        item["ams"]          = tray_id;
        item["targetColor"]  = "";
        item["filamentId"]   = "";
        item["filamentType"] = "";
        for (size_t k = 0; k < result.size(); ++k) {
            if (result[k].id != i) continue;
            tray_id              = result[k].tray_id;
            item["ams"]          = tray_id;
            const FilamentInfo *src = nullptr;
            for (const FilamentInfo &f : filaments) if (f.id == i) src = &f;
            item["filamentType"] = src ? src->type : result[k].type;
            if (Preset *preset = bundle->filaments.find_preset(bundle->filament_presets[i])) item["filamentId"] = preset->filament_id;
            if (i < int(filament_maps.size())) item["nozzleId"] = task_nozzle_id(filament_maps[i]);
            item["sourceColor"] = src ? src->color : std::string();
            item["targetColor"] = result[k].color;
            if (tray_id == VIRTUAL_TRAY_MAIN_ID || tray_id == VIRTUAL_TRAY_DEPUTY_ID) tray_id = -1;
            try {
                if (result[k].ams_id.empty() || result[k].slot_id.empty()) {
                    item_v1["ams_id"]  = VIRTUAL_TRAY_MAIN_ID;
                    item_v1["slot_id"] = VIRTUAL_TRAY_MAIN_ID;
                } else {
                    item_v1["ams_id"]  = std::stoi(result[k].ams_id);
                    item_v1["slot_id"] = std::stoi(result[k].slot_id);
                }
            } catch (...) {}
            if (is_ext_id(result[k].ams_id)) out.uses_ext = true;
            else if (!result[k].ams_id.empty()) out.uses_ams = true;
            json s;
            s["filament"]      = i + 1;
            s["filament_type"] = item["filamentType"];
            s["ams_id"]        = result[k].ams_id;
            s["slot_id"]       = result[k].slot_id;
            s["tray_color"]    = result[k].color;
            s["tray_type"]     = result[k].type;
            out.summary.push_back(s);
        }
        v0.push_back(tray_id);
        v1.push_back(item_v1);
        info.push_back(item);
    }
    out.v0   = v0.dump();
    out.v1   = v1.dump();
    out.info = info.dump();
    return out;
}

// Mirrors SelectMachineDialog::build_nozzles_info for dual nozzle printers.
std::string build_nozzles_info()
{
    json arr = json::array();
    PresetBundle *bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr) return arr.dump();
    DynamicPrintConfig full = bundle->full_config();
    auto *diameters = full.option<ConfigOptionFloatsNullable>("nozzle_diameter");
    auto *volumes   = bundle->project_config.option<ConfigOptionEnumsGeneric>("nozzle_volume_type");
    if (diameters == nullptr || volumes == nullptr || diameters->values.size() != 2) return arr.dump();
    for (size_t i = 0; i < diameters->values.size(); ++i) {
        json item;
        if (i == size_t(GUI::ConfigNozzleIdx::NOZZLE_LEFT)) item["id"] = int(GUI::CloudTaskNozzleId::NOZZLE_LEFT);
        else if (i == size_t(GUI::ConfigNozzleIdx::NOZZLE_RIGHT)) item["id"] = int(GUI::CloudTaskNozzleId::NOZZLE_RIGHT);
        else continue;
        item["type"] = nullptr;
        if (i < volumes->size()) item["flowSize"] = GUI::get_nozzle_volume_type_cloud_string(NozzleVolumeType(volumes->get_at(i)));
        item["diameter"] = diameters->values[i];
        arr.push_back(item);
    }
    return arr.dump();
}

// "on" / "off" / "auto" -> 1 / 0 / 2 (same encoding as PrintOption::getValueInt)
int option_int(const std::string &v, const char *name)
{
    if (v == "off") return 0;
    if (v == "on") return 1;
    if (v == "auto") return 2;
    throw ToolError(std::string("'") + name + "' must be one of: on, off, auto.");
}

// Resolves the plate argument (1-based, 0 or missing = current plate) and
// checks that it holds a valid slice result. Returns the 0-based index.
int require_sliced_plate(const json &args)
{
    GUI::Plater *plater = wxGetApp().plater();
    if (plater == nullptr) throw ToolError("The Bambu Studio main window is not ready yet.");
    GUI::PartPlateList &list = plater->get_partplate_list();
    int plate_no = arg_int(args, "plate", 0);
    int idx = plate_no <= 0 ? list.get_curr_plate_index() : plate_no - 1;
    GUI::PartPlate *plate = list.get_plate(idx);
    if (plate == nullptr)
        throw ToolError("Plate " + std::to_string(idx + 1) + " does not exist (the project has " + std::to_string(list.get_plate_count()) + " plates).");
    if (plater->is_background_process_slicing())
        throw ToolError("Slicing is still running. Wait until it has finished.");
    if (!plate->is_slice_result_valid() || !plate->is_valid_gcode_file())
        throw ToolError("Plate " + std::to_string(idx + 1) + " is not sliced. Call slice first.");
    if (list.get_curr_plate_index() != idx) plater->select_plate(idx);
    return idx;
}

std::string default_project_name(const json &args)
{
    std::string name = arg_string(args, "project_name", "");
    if (name.empty()) {
        if (GUI::Plater *plater = wxGetApp().plater()) name = to_u8(plater->get_project_name());
    }
    if (name.empty()) name = "MCP print";
    return name;
}

// ---- tool handlers ---------------------------------------------------------

json tool_list_printers(const json &, ToolContext &)
{
    return run_on_ui([]() -> json {
        json out;
        NetworkAgent *agent = wxGetApp().getAgent();
        out["network_plugin_loaded"] = agent != nullptr;
        out["logged_in"]             = wxGetApp().is_user_login();
        if (agent != nullptr) {
            out["network_plugin_version"] = NetworkAgent::get_version();
            if (wxGetApp().is_user_login()) out["user_name"] = agent->get_user_name();
        }
        json arr = json::array();
        DeviceManager *dev = wxGetApp().getDeviceManager();
        if (dev != nullptr) {
            MachineObject *sel = dev->get_selected_machine();
            std::map<std::string, MachineObject *> my = dev->get_my_machine_list();
            for (auto &kv : my)
                if (kv.second) arr.push_back(machine_summary(kv.second, sel, true));
            for (auto &kv : dev->get_local_machinelist()) {
                if (!kv.second || my.count(kv.first)) continue;
                json j = machine_summary(kv.second, sel, false);
                j["note"] = "Discovered on the LAN but not usable yet: provide its access code with connect_lan_printer, or bind it to your account.";
                arr.push_back(j);
            }
            if (sel != nullptr) out["selected_dev_id"] = sel->get_dev_id();
        }
        out["printers"] = arr;
        if (agent == nullptr)
            out["note"] = "The Bambu network plugin is not loaded, so no printers can be discovered or controlled.";
        return out;
    });
}

json tool_select_printer(const json &args, ToolContext &ctx)
{
    if (arg_string(args, "dev_id", "").empty()) throw ToolError("Missing required argument 'dev_id' (serial number or printer name).");
    const int wait_seconds = arg_int(args, "wait_seconds", 20);
    bool ready = false;
    const std::string dev_id = select_and_wait(args, wait_seconds, ctx, &ready);
    return run_on_ui([dev_id, ready, wait_seconds]() -> json {
        DeviceManager *dev = require_dev();
        MachineObject *obj = find_machine(dev, dev_id);
        if (obj == nullptr) throw ToolError("Printer '" + dev_id + "' disappeared while connecting.");
        json j = machine_summary(obj, dev->get_selected_machine(), true);
        j["info_ready"] = obj->is_info_ready(false);
        if (wait_seconds > 0 && !ready)
            j["note"] = "The printer was selected but has not reported its state yet. It may be offline, or the access code or IP may be wrong. "
                        "Call get_printer_status again in a moment.";
        return j;
    });
}

json tool_connect_lan_printer(const json &args, ToolContext &ctx)
{
    const std::string ip          = arg_string(args, "ip", "");
    const std::string access_code = arg_string(args, "access_code");
    const std::string serial      = arg_string(args, "dev_id", "");
    const std::string name        = arg_string(args, "name", "");
    const std::string model       = arg_string(args, "printer_type", "");
    const int wait_seconds        = arg_int(args, "wait_seconds", 20);

    std::string dev_id = run_on_ui([=]() -> json {
        require_agent();
        DeviceManager *dev = require_dev();
        MachineObject *obj = nullptr;
        if (!serial.empty()) obj = dev->get_local_machine(serial);
        if (obj == nullptr && !ip.empty()) {
            for (auto &kv : dev->get_local_machinelist())
                if (kv.second && kv.second->get_dev_ip() == ip) obj = kv.second;
        }
        if (obj != nullptr) {
            // Known (SSDP discovered) machine: just store the access code.
            obj->set_user_access_code(access_code);
        } else {
            if (serial.empty() || ip.empty())
                throw ToolError("The printer was not discovered on the LAN. Provide both 'ip' and 'dev_id' (serial number) to add it manually.");
            obj = dev->insert_local_device(name.empty() ? serial : name, serial, ip, "lan", "free", "", access_code, model);
            if (obj == nullptr)
                throw ToolError("This printer model is not supported by this build of Bambu Studio.");
            obj->set_user_access_code(access_code);
        }
        const std::string id = obj->get_dev_id();
        if (!dev->set_selected_machine(id))
            throw ToolError("The printer was added but could not be selected. It may be bound to a cloud account (not in LAN mode).");
        return json(id);
    }).get<std::string>();

    bool ready = wait_seconds <= 0 ? false : wait_on_ui([dev_id]() {
        DeviceManager *dev = wxGetApp().getDeviceManager();
        MachineObject *obj = dev ? dev->get_selected_machine() : nullptr;
        return obj != nullptr && obj->get_dev_id() == dev_id && obj->is_info_ready(false);
    }, wait_seconds * 1000, ctx);

    return run_on_ui([dev_id, ready]() -> json {
        DeviceManager *dev = require_dev();
        MachineObject *obj = find_machine(dev, dev_id);
        if (obj == nullptr) throw ToolError("Printer '" + dev_id + "' disappeared while connecting.");
        json j = machine_summary(obj, dev->get_selected_machine(), true);
        j["info_ready"] = ready;
        if (!ready) j["note"] = "No state received yet. Check the IP address and access code (printer screen: Settings, LAN Only Mode).";
        return j;
    });
}

json tool_get_printer_status(const json &args, ToolContext &)
{
    const bool raw = arg_bool(args, "raw", false);
    return run_on_ui([&args, raw]() -> json {
        MachineObject *obj = require_machine(args);
        json j = status_to_json(obj, raw);
        DeviceManager *dev = require_dev();
        if (dev->get_selected_machine() != obj)
            j["note"] = "This printer is not the selected printer, so only partial and possibly stale state is available. Call select_printer for full live state.";
        else if (!obj->is_info_ready(false))
            j["note"] = "The printer has not reported its full state yet. Try again in a few seconds.";
        return j;
    });
}

json tool_get_ams(const json &args, ToolContext &)
{
    return run_on_ui([&args]() -> json { return ams_to_json(require_machine(args)); });
}

json tool_send_print(const json &args, ToolContext &ctx)
{
    const int timeout = arg_int(args, "timeout_seconds", 600);
    bool ready = false;
    const std::string dev_id = select_and_wait(args, 30, ctx, &ready);
    if (!ready)
        throw ToolError("Printer '" + dev_id + "' did not report its state within 30 seconds. It may be offline or the access code may be wrong.");

    auto holder = std::make_shared<JobHolder>();
    json started = run_on_ui([&args, dev_id, holder]() -> json {
        NetworkAgent *agent = require_agent();
        (void) agent;
        DeviceManager *dev = require_dev();
        MachineObject *obj = dev->get_selected_machine();
        if (obj == nullptr || obj->get_dev_id() != dev_id) throw ToolError("The selected printer changed while preparing the print.");
        GUI::Plater *plater = wxGetApp().plater();
        purge_parked_jobs();
        for (auto &j : parked_jobs())
            if (j && j->is_running()) throw ToolError("A previous send job is still running. Try again in a moment.");

        if (obj->is_in_printing() && !arg_bool(args, "force", false))
            throw ToolError("Printer '" + obj->get_dev_name() + "' is busy (state " + obj->print_status + "). Stop the current print first or pass force=true.");

        const int plate_idx = require_sliced_plate(args);
        GUI::PartPlate *plate = plater->get_partplate_list().get_plate(plate_idx);
        PresetBundle *bundle = wxGetApp().preset_bundle;
        const std::vector<int> filament_maps = plate->get_real_filament_maps(bundle->project_config);

        // AMS mapping
        bool use_ams = arg_bool(args, "use_ams", true);
        std::vector<FilamentInfo> filaments = collect_plate_filaments(plate, filament_maps);
        std::vector<FilamentInfo> mapping;
        if (arg_has(args, "ams_mapping")) {
            mapping = explicit_mapping(obj, filaments, args["ams_mapping"]);
        } else if (!filaments.empty()) {
            if (!auto_mapping(obj, filaments, filament_maps, use_ams, mapping)) {
                json avail = ams_to_json(obj);
                throw ToolError("Automatic filament mapping failed: the filaments loaded in the printer do not match the project filaments "
                                "(type mismatch or not enough slots). Load matching filament or pass an explicit ams_mapping. Printer filaments: " +
                                avail.dump());
            }
        }
        if (!mapping.empty() && !DevMappingUtil::is_valid_mapping_result(obj, mapping))
            throw ToolError("The filament mapping is not valid for this printer (a mapped slot is empty or does not exist). Call get_ams and pass an explicit ams_mapping.");
        MappingStrings ms = serialize_mapping(plate, filaments, mapping);

        // Export the sliced 3mf
        if (plater->send_gcode(plate_idx, nullptr) < 0)
            throw ToolError("Exporting the sliced plate failed (abnormal print file data). Slice again.");
        if (!obj->is_lan_mode_printer() && plater->export_config_3mf(plate_idx) < 0)
            throw ToolError("Exporting the project configuration for cloud printing failed.");

        auto job = std::make_shared<GUI::PrintJob>(holder->progress, plater, dev_id);
        job->m_dev_ip      = obj->get_dev_ip();
        job->m_ftp_folder  = obj->get_ftp_folder();
        job->m_access_code = obj->get_access_code();
        job->m_local_use_ssl_for_ftp  = obj->local_use_ssl_for_ftp;
        job->m_local_use_ssl_for_mqtt = obj->local_use_ssl_for_mqtt;
        job->connection_type  = obj->connection_type();
        job->cloud_print_only = obj->is_support_cloud_print_only;
        job->m_print_type     = "from_normal";
        job->set_project_name(default_project_name(args));

        job->task_ams_mapping      = ms.v0;
        job->task_ams_mapping2     = ms.v1;
        job->task_ams_mapping_info = ms.info;
        if (std::shared_ptr<DevNozzleRack> rack = obj->GetNozzleRack()) {
            auto nozzle_mapping_ctrl = obj->get_nozzle_mapping_result();
            if (rack->IsSupported() && nozzle_mapping_ctrl && !nozzle_mapping_ctrl->GetNozzleMappingJson().empty()) {
                nlohmann::json nm = nozzle_mapping_ctrl->GetNozzleMappingJson();
                if (nm.is_array() && nm.size() > MAX_PHYSICAL_FILAMENT_COUNT) nm.erase(nm.begin() + MAX_PHYSICAL_FILAMENT_COUNT, nm.end());
                job->task_nozzle_mapping = nm.dump();
            }
        }
        job->task_nozzles_info = build_nozzles_info();
        job->has_sdcard        = obj->GetStorage() && obj->GetStorage()->get_sdcard_state() == DevStorage::SdcardState::HAS_SDCARD_NORMAL;
        job->could_emmc_print  = obj->is_support_print_with_emmc;

        const bool timelapse = arg_bool(args, "timelapse", false);
        const std::string bed_leveling = arg_string(args, "bed_leveling", obj->is_support_bed_leveling == 2 ? "auto" : "on");
        const std::string flow_cali    = arg_string(args, "flow_calibration", "off");
        const std::string offset_cali  = arg_string(args, "nozzle_offset_calibration", "auto");
        const std::string bed_type     = GUI::SelectMachineDialog::MachineBedTypeString.empty() ? std::string("pc") : GUI::SelectMachineDialog::MachineBedTypeString[0];
        job->set_print_config(bed_type, bed_leveling == "on", flow_cali == "on", arg_bool(args, "vibration_calibration", false), timelapse,
                              arg_bool(args, "layer_inspect", true), arg_bool(args, "ext_change_assist", false),
                              option_int(bed_leveling, "bed_leveling"), option_int(flow_cali, "flow_calibration"),
                              option_int(offset_cali, "nozzle_offset_calibration"), arg_int(args, "pa_manual_mode", -1));

        if (obj->HasAms()) job->task_use_ams = !(ms.uses_ext && !ms.uses_ams);
        else job->task_use_ams = false;
        if (!use_ams) job->task_use_ams = false;

        std::shared_ptr<JobProgress> progress = holder->progress;
        job->on_success([]() {});
        job->on_check_ip_address_fail([progress]() {
            progress->set_error("Could not reach the printer over LAN: the IP address or access code is wrong.");
        });

        holder->job = job;
        job->start();

        json j;
        j["dev_id"]       = dev_id;
        j["printer"]      = obj->get_dev_name();
        j["plate"]        = plate_idx + 1;
        j["ams_mapping"]  = ms.summary;
        j["use_ams"]      = job->task_use_ams;
        j["connection"]   = obj->connection_type();
        j["project_name"] = job->m_project_name;
        return j;
    }, 300);

    const std::string outcome = wait_for_job(holder, timeout, ctx);
    JobProgress::Snapshot snap = holder->progress->snapshot();
    if (outcome == "cancelled") throw ToolError("Sending the print job was cancelled.");
    if (outcome == "timeout") throw ToolError("Sending the print job timed out after " + std::to_string(timeout) + " seconds. Last status: " + snap.status);
    if (snap.has_error)
        throw ToolError("Sending the print job failed: " + snap.error + (snap.error_code != 0 ? " (code " + std::to_string(snap.error_code) + ")" : "") +
                        (snap.status.empty() ? "" : ". Last status: " + snap.status));
    if (snap.progress < 100 && !snap.status.empty() && lower(snap.status).find("fail") != std::string::npos)
        throw ToolError("Sending the print job failed: " + snap.status);
    started["ok"]          = true;
    started["last_status"] = snap.status;
    started["note"]        = "The print job was sent. The printer now prepares and starts printing, poll get_printer_status for progress.";
    return started;
}

json tool_send_to_printer_storage(const json &args, ToolContext &ctx)
{
    const int timeout = arg_int(args, "timeout_seconds", 600);
    bool ready = false;
    const std::string dev_id = select_and_wait(args, 30, ctx, &ready);
    if (!ready)
        throw ToolError("Printer '" + dev_id + "' did not report its state within 30 seconds. It may be offline or the access code may be wrong.");

    auto holder = std::make_shared<JobHolder>();
    json started = run_on_ui([&args, dev_id, holder]() -> json {
        require_agent();
        DeviceManager *dev = require_dev();
        MachineObject *obj = dev->get_selected_machine();
        if (obj == nullptr || obj->get_dev_id() != dev_id) throw ToolError("The selected printer changed while preparing the upload.");
        GUI::Plater *plater = wxGetApp().plater();
        purge_parked_jobs();
        for (auto &j : parked_jobs())
            if (j && j->is_running()) throw ToolError("A previous send job is still running. Try again in a moment.");
        if (obj->get_dev_ip().empty())
            throw ToolError("The printer IP address is unknown. Uploading to printer storage needs the printer to be reachable on the local network.");
        if (obj->get_access_code().empty())
            throw ToolError("The printer access code is unknown. Use connect_lan_printer to provide it.");
        const bool has_sd = obj->GetStorage() && obj->GetStorage()->get_sdcard_state() == DevStorage::SdcardState::HAS_SDCARD_NORMAL;
        if (!has_sd) throw ToolError("The printer has no usable storage (SD card / USB drive) inserted.");

        const int plate_idx = require_sliced_plate(args);
        if (plater->send_gcode(plate_idx, nullptr) < 0)
            throw ToolError("Exporting the sliced plate failed (abnormal print file data). Slice again.");
        if (!obj->is_lan_mode_printer() && plater->export_config_3mf(plate_idx) < 0)
            throw ToolError("Exporting the project configuration failed.");

        auto job = std::make_shared<GUI::SendJob>(holder->progress, plater, dev_id);
        job->m_dev_ip      = obj->get_dev_ip();
        job->m_access_code = obj->get_access_code();
        job->m_local_use_ssl_for_ftp  = obj->local_use_ssl_for_ftp;
        job->m_local_use_ssl_for_mqtt = obj->local_use_ssl_for_mqtt;
        job->connection_type  = obj->connection_type();
        job->cloud_print_only = true;
        job->has_sdcard       = has_sd;
        job->set_project_name(default_project_name(args));
        if (obj->is_lan_mode_printer()) {
            job->set_check_mode();
            job->check_and_continue();
        }
        std::shared_ptr<JobProgress> progress = holder->progress;
        job->on_success([]() {});
        job->on_check_ip_address_success([]() {});
        job->on_check_ip_address_fail([progress](int result) {
            progress->set_error("Could not reach the printer over LAN (result " + std::to_string(result) + "): the IP address or access code is wrong.");
        });
        holder->job = job;
        job->start();

        json j;
        j["dev_id"]       = dev_id;
        j["printer"]      = obj->get_dev_name();
        j["plate"]        = plate_idx + 1;
        j["project_name"] = job->m_project_name;
        if (obj->is_support_brtc)
            j["warning"] = "This printer normally uses the newer file transfer protocol. The legacy FTP upload was used and may be rejected by its firmware.";
        return j;
    }, 300);

    const std::string outcome = wait_for_job(holder, timeout, ctx);
    JobProgress::Snapshot snap = holder->progress->snapshot();
    if (outcome == "cancelled") throw ToolError("The upload was cancelled.");
    if (outcome == "timeout") throw ToolError("The upload timed out after " + std::to_string(timeout) + " seconds. Last status: " + snap.status);
    if (snap.has_error) throw ToolError("The upload failed: " + snap.error);
    started["ok"]          = true;
    started["last_status"] = snap.status;
    started["note"]        = "The sliced file was sent to the printer storage. It is not printing, start it from the printer screen.";
    return started;
}

// Wraps a simple command executed on the UI thread against a command target.
ToolHandler simple_command(const std::string &what, std::function<int(MachineObject *, const json &)> fn)
{
    return [what, fn](const json &args, ToolContext &) -> json {
        return run_on_ui([&]() -> json {
            MachineObject *obj = require_command_target(args);
            check_published(fn(obj, args), what);
            return ok_result(obj, what);
        });
    };
}

json tool_set_temperature(const json &args, ToolContext &)
{
    const std::string target = arg_string(args, "target");
    const int value = arg_int(args, "value");
    return run_on_ui([&]() -> json {
        MachineObject *obj = require_command_target(args);
        if (value < 0) throw ToolError("'value' must be >= 0 (0 turns the heater off).");
        int rc = -1;
        if (target == "bed") {
            const int limit = obj->get_bed_temperature_limit();
            if (limit > 0 && value > limit) throw ToolError("Bed temperature " + std::to_string(value) + " exceeds the printer limit of " + std::to_string(limit) + " C.");
            rc = obj->command_set_bed(value);
        } else if (target == "nozzle") {
            if (value > 350) throw ToolError("Nozzle temperature above 350 C is refused.");
            if (obj->is_multi_extruders() || arg_has(args, "nozzle_id")) {
                int nozzle_id = arg_int(args, "nozzle_id", obj->GetExtderSystem() ? obj->GetExtderSystem()->GetCurrentExtderId() : 0);
                rc = obj->command_set_nozzle_new(nozzle_id, value);
            } else {
                rc = obj->command_set_nozzle(value);
            }
        } else if (target == "chamber") {
            std::shared_ptr<DevChamber> ch = obj->GetChamber();
            if (!ch || !ch->SupportChamberEdit()) throw ToolError("This printer does not support setting the chamber temperature.");
            if (value != 0 && (value < ch->GetChamberTempEditMin() || value > ch->GetChamberTempEditMax()))
                throw ToolError("Chamber temperature must be 0 or between " + std::to_string(ch->GetChamberTempEditMin()) + " and " +
                                std::to_string(ch->GetChamberTempEditMax()) + " C.");
            rc = ch->CtrlSetChamberTemp(value);
        } else {
            throw ToolError("'target' must be one of: nozzle, bed, chamber.");
        }
        check_published(rc, "set " + target + " temperature");
        return ok_result(obj, "set_temperature");
    });
}

json tool_set_fan(const json &args, ToolContext &)
{
    const std::string fan = arg_string(args, "fan");
    const int percent = arg_int(args, "percent");
    return run_on_ui([&]() -> json {
        MachineObject *obj = require_command_target(args);
        if (percent < 0 || percent > 100) throw ToolError("'percent' must be between 0 and 100.");
        int fan_type = 0;
        if (fan == "part") fan_type = DevFan::COOLING_FAN;
        else if (fan == "aux") fan_type = DevFan::BIG_COOLING_FAN;
        else if (fan == "chamber") fan_type = DevFan::CHAMBER_FAN;
        else throw ToolError("'fan' must be one of: part, aux, chamber.");
        DevFan *f = obj->GetFan();
        if (f == nullptr) throw ToolError("Fan control is not available for this printer.");
        int rc;
        if (!obj->is_enable_np || !f->GetSupportAirduct())
            rc = f->command_control_fan(fan_type, int(percent * 255 / 100)); // legacy gcode M106, 0..255
        else
            rc = f->command_control_fan_new(fan_type, (percent / 10) * 10); // new protocol, 10 percent steps
        check_published(rc, "set fan");
        return ok_result(obj, "set_fan");
    });
}

json tool_send_gcode(const json &args, ToolContext &)
{
    std::string gcode = arg_string(args, "gcode");
    return run_on_ui([&]() -> json {
        MachineObject *obj = require_command_target(args);
        if (gcode.empty()) throw ToolError("'gcode' is empty.");
        if (gcode.back() != '\n') gcode += "\n";
        check_published(obj->publish_gcode(gcode), "gcode");
        return ok_result(obj, "send_gcode");
    });
}

json tool_publish_json(const json &args, ToolContext &)
{
    return run_on_ui([&]() -> json {
        MachineObject *obj = require_command_target(args);
        if (!args.contains("message")) throw ToolError("Missing required argument 'message'.");
        nlohmann::json msg = args["message"];
        if (msg.is_string()) {
            try {
                msg = nlohmann::json::parse(msg.get<std::string>());
            } catch (const std::exception &e) {
                throw ToolError(std::string("'message' is not valid JSON: ") + e.what());
            }
        }
        if (!msg.is_object()) throw ToolError("'message' must be a JSON object such as {\"print\":{\"command\":\"pushall\"}}.");
        // Add a sequence id when the caller did not provide one.
        for (auto it = msg.begin(); it != msg.end(); ++it)
            if (it.value().is_object() && !it.value().contains("sequence_id"))
                it.value()["sequence_id"] = std::to_string(MachineObject::m_sequence_id++);
        check_published(obj->publish_json(msg, arg_int(args, "qos", 0)), "raw json");
        json r = ok_result(obj, "publish_json");
        r["sent"] = msg;
        return r;
    });
}

json tool_ams_change_filament(const json &args, ToolContext &)
{
    const std::string action = arg_string(args, "action");
    return run_on_ui([&]() -> json {
        MachineObject *obj = require_command_target(args);
        if (action != "load" && action != "unload") throw ToolError("'action' must be 'load' or 'unload'.");
        const bool load = action == "load";
        std::string ams_id  = arg_has(args, "ams_id") ? std::to_string(arg_int(args, "ams_id")) : std::string();
        std::string slot_id = arg_has(args, "slot_id") ? std::to_string(arg_int(args, "slot_id")) : std::string();
        if (load && ams_id.empty()) throw ToolError("Loading needs 'ams_id' (and 'slot_id'), see get_ams. Use ams_id 255 for the external spool.");
        if (ams_id.empty()) {
            // Unload whatever is loaded now.
            if (DevExtderSystem *ext = obj->GetExtderSystem()) {
                ams_id  = ext->GetCurrentAmsId();
                slot_id = ext->GetCurrentSlotId();
            }
            if (ams_id.empty()) ams_id = VIRTUAL_AMS_MAIN_ID_STR;
        }
        if (slot_id.empty()) slot_id = "0";
        if (obj->is_in_printing() && !arg_bool(args, "force", false))
            throw ToolError("The printer is printing. Changing filament now is refused unless force=true.");
        int old_temp = arg_int(args, "old_temp", 210);
        int new_temp = arg_int(args, "new_temp", 210);
        if (!arg_has(args, "new_temp") && load) {
            std::shared_ptr<DevFilaSystem> fila = obj->GetFilaSystem();
            DevAmsTray *tray = fila ? fila->GetAmsTray(ams_id, slot_id) : nullptr;
            if (tray != nullptr && !tray->nozzle_temp_max.empty() && !tray->nozzle_temp_min.empty()) {
                try {
                    new_temp = (std::stoi(tray->nozzle_temp_max) + std::stoi(tray->nozzle_temp_min)) / 2;
                } catch (...) {}
            }
        }
        std::optional<int> extruder_id;
        if (arg_has(args, "extruder_id")) extruder_id = arg_int(args, "extruder_id");
        check_published(obj->command_ams_change_filament(load, ams_id, slot_id, old_temp, new_temp, extruder_id, false), "ams change filament");
        json r = ok_result(obj, load ? "load_filament" : "unload_filament");
        r["ams_id"]  = ams_id;
        r["slot_id"] = slot_id;
        return r;
    });
}

json tool_ams_set_filament(const json &args, ToolContext &)
{
    return run_on_ui([&]() -> json {
        MachineObject *obj = require_command_target(args);
        const int ams_id  = arg_int(args, "ams_id");
        const int slot_id = arg_int(args, "slot_id", 0);
        std::string color = arg_string(args, "color");
        if (!color.empty() && color[0] == '#') color.erase(0, 1);
        if (color.size() == 6) color += "FF";
        if (color.size() != 8) throw ToolError("'color' must be RRGGBB or RRGGBBAA hex.");
        std::transform(color.begin(), color.end(), color.begin(), [](unsigned char c) { return char(std::toupper(c)); });
        std::string filament_id = arg_string(args, "filament_id", "");
        std::string setting_id  = arg_string(args, "setting_id", "");
        std::string type        = arg_string(args, "filament_type", "");
        const std::string preset_name = arg_string(args, "preset", "");
        if (!preset_name.empty()) {
            PresetBundle *bundle = wxGetApp().preset_bundle;
            Preset *preset = bundle ? bundle->filaments.find_preset(preset_name) : nullptr;
            if (preset == nullptr) throw ToolError("Filament preset '" + preset_name + "' was not found.");
            filament_id = preset->filament_id;
            setting_id  = preset->setting_id;
            std::string display_type;
            if (type.empty()) type = preset->config.get_filament_type(display_type);
        }
        if (filament_id.empty() || type.empty())
            throw ToolError("Provide 'preset' (a filament preset name), or both 'filament_id' (e.g. GFL99) and 'filament_type' (e.g. PLA).");
        const int tmin = arg_int(args, "nozzle_temp_min", 190);
        const int tmax = arg_int(args, "nozzle_temp_max", 240);
        std::shared_ptr<DevCtrlToken> token = obj->command_ams_filament_settings(ams_id, slot_id, filament_id, setting_id, color, type, tmin, tmax);
        (void) token; // may be null on older firmware paths, the command is still published
        json r = ok_result(obj, "ams_set_filament");
        r["ams_id"] = ams_id; r["slot_id"] = slot_id; r["filament_id"] = filament_id; r["filament_type"] = type; r["color"] = color;
        return r;
    });
}

json tool_printer_error_action(const json &args, ToolContext &)
{
    const std::string action = arg_string(args, "action");
    return run_on_ui([&]() -> json {
        MachineObject *obj = require_command_target(args);
        int rc = -1;
        if (action == "clear_print_error") {
            rc = obj->command_clean_print_error(obj->subtask_id_, arg_int(args, "print_error", obj->print_error));
        } else if (action == "stop_buzzer") {
            rc = obj->command_stop_buzzer();
        } else if (action == "hms_resume" || action == "hms_ignore" || action == "hms_stop") {
            const std::string err = arg_string(args, "error_code", obj->get_print_error_str());
            const std::string job = arg_string(args, "job_id", obj->job_id_);
            if (action == "hms_resume") rc = obj->command_hms_resume(err, job);
            else if (action == "hms_ignore") rc = obj->command_hms_ignore(err, job);
            else rc = obj->command_hms_stop(err, job);
        } else if (action == "ams_resume" || action == "ams_reset" || action == "ams_pause" || action == "ams_done" || action == "ams_abort") {
            rc = obj->command_ams_control(action.substr(4));
        } else {
            throw ToolError("'action' must be one of: clear_print_error, stop_buzzer, hms_resume, hms_ignore, hms_stop, ams_resume, ams_reset, ams_pause, ams_done, ams_abort.");
        }
        check_published(rc, action);
        return ok_result(obj, action);
    });
}

json tool_camera_control(const json &args, ToolContext &)
{
    return run_on_ui([&]() -> json {
        MachineObject *obj = require_command_target(args);
        bool any = false;
        if (arg_has(args, "recording")) { check_published(obj->command_ipcam_record(arg_bool(args, "recording", false)), "camera recording"); any = true; }
        if (arg_has(args, "timelapse")) { check_published(obj->command_ipcam_timelapse(arg_bool(args, "timelapse", false)), "camera timelapse"); any = true; }
        if (arg_has(args, "resolution")) { check_published(obj->command_ipcam_resolution_set(arg_string(args, "resolution")), "camera resolution"); any = true; }
        if (!any) throw ToolError("Provide at least one of: recording, timelapse, resolution.");
        return ok_result(obj, "camera_control");
    });
}

json tool_start_calibration(const json &args, ToolContext &)
{
    return run_on_ui([&]() -> json {
        MachineObject *obj = require_command_target(args);
        if (obj->is_in_printing()) throw ToolError("The printer is printing, calibration cannot be started.");
        const bool vibration = arg_bool(args, "vibration", false), bed = arg_bool(args, "bed_leveling", false),
                   xcam = arg_bool(args, "lidar", false), motor = arg_bool(args, "motor_noise", false),
                   nozzle = arg_bool(args, "nozzle_offset", false), bed_cali = arg_bool(args, "high_temp_bed", false),
                   clump = arg_bool(args, "clump_position", false);
        if (!(vibration || bed || xcam || motor || nozzle || bed_cali || clump))
            throw ToolError("Select at least one calibration: vibration, bed_leveling, lidar, motor_noise, nozzle_offset, high_temp_bed, clump_position.");
        check_published(obj->command_start_calibration(vibration, bed, xcam, motor, nozzle, bed_cali, clump), "start calibration");
        return ok_result(obj, "start_calibration");
    });
}

void add(Server &server, const char *name, const char *title, const char *description, json schema, ToolAnnotations ann, ToolHandler handler)
{
    Tool t;
    t.name         = name;
    t.title        = title;
    t.description  = description;
    t.input_schema = std::move(schema);
    t.annotations  = ann;
    t.handler      = std::move(handler);
    server.add_tool(std::move(t));
}

ToolAnnotations ann_read() { ToolAnnotations a; a.read_only = true; a.idempotent = true; a.open_world = true; return a; }
ToolAnnotations ann_write(bool destructive, bool idempotent = false)
{
    ToolAnnotations a; a.destructive = destructive; a.idempotent = idempotent; a.open_world = true; return a;
}

} // namespace

void register_printer_tools(Server &server)
{
    add(server, "list_printers", "List printers",
        "Lists the Bambu printers known to Bambu Studio: printers bound to the logged in account and printers discovered on the local network. "
        "Shows which one is selected, whether each is online, its connection type (lan or cloud) and model. Also reports whether the network plugin "
        "is loaded and whether a user is logged in. Call this first before any other printer tool.",
        schema_object(), ann_read(), tool_list_printers);

    add(server, "select_printer", "Select and connect printer",
        "Makes a printer the selected printer and connects to it (LAN MQTT for LAN mode printers, cloud subscription otherwise). Full live state "
        "is only received for the selected printer, and LAN printers only accept commands while selected. Waits until the printer reports its state.",
        schema_object({{"dev_id", prop_string("Printer serial number (dev_id) or name from list_printers.")},
                       {"wait_seconds", prop_integer("How long to wait for the printer state, default 20. 0 returns immediately.")}},
                      {"dev_id"}),
        ann_write(false, true), tool_select_printer);

    add(server, "connect_lan_printer", "Connect LAN printer with access code",
        "Stores the access code of a LAN mode printer and connects to it. For printers already discovered on the network give 'dev_id' or 'ip'. "
        "For printers that were not discovered give both 'ip' and 'dev_id' (serial number) to add them manually.",
        schema_object({{"access_code", prop_string("Access code shown on the printer screen (Settings, WLAN or LAN Only Mode).")},
                       {"ip", prop_string("Printer IP address.")},
                       {"dev_id", prop_string("Printer serial number.")},
                       {"name", prop_string("Display name when adding a printer manually.")},
                       {"printer_type", prop_string("Model id when adding manually, e.g. C11 (P1P), C12 (P1S), BL-P001 (X1C), N1 (A1 mini), N2S (A1). Defaults to C11.")},
                       {"wait_seconds", prop_integer("How long to wait for the printer state, default 20.")}},
                      {"access_code"}),
        ann_write(false, true), tool_connect_lan_printer);

    add(server, "get_printer_status", "Get printer status",
        "Returns the live state of a printer: print state and progress, layers, remaining time, nozzle, bed and chamber temperatures with targets, "
        "fans, speed level, chamber light, errors and HMS messages, storage, camera and capabilities. Set raw=true to also get the full last "
        "status message pushed by the printer.",
        schema_object({{"dev_id", dev_id_prop()}, {"raw", prop_boolean("Include the raw merged printer status JSON. Default false.")}}),
        ann_read(), tool_get_printer_status);

    add(server, "get_ams", "Get AMS and spool contents",
        "Returns the filaments loaded in the printer: every AMS unit with its trays (type, color, remaining percent, ids) and the external spools. "
        "Use it before send_print to check that the required filaments are loaded.",
        schema_object({{"dev_id", dev_id_prop()}}), ann_read(), tool_get_ams);

    add(server, "send_print", "Send plate to printer and start printing",
        "Sends a sliced plate to a printer and starts the print. The plate must be sliced first. Project filaments are matched to AMS slots "
        "automatically by type and color unless ams_mapping is given. Blocks until the job has been handed to the printer (not until the print "
        "has finished) and reports progress. This starts a real print on real hardware.",
        schema_object({{"plate", prop_integer("Plate number, 1-based. Defaults to the current plate.")},
                       {"dev_id", dev_id_prop()},
                       {"ams_mapping", prop_array("Explicit filament mapping. One entry per project filament used by the plate. Omit for automatic matching.",
                                                  schema_object({{"filament", prop_integer("Project filament number, 1-based.")},
                                                                 {"ams_id", prop_integer("AMS id from get_ams. 255 (or 254) for the external spool.")},
                                                                 {"slot_id", prop_integer("Slot id inside the AMS, 0-based. 0 for the external spool.")}},
                                                                {"filament", "ams_id"}))},
                       {"use_ams", prop_boolean("Use the AMS. false prints from the external spool. Default true.")},
                       {"bed_leveling", prop_enum("Bed leveling before the print. Default auto when supported, else on.", {"on", "off", "auto"})},
                       {"flow_calibration", prop_enum("Flow dynamics calibration before the print. Default off.", {"on", "off", "auto"})},
                       {"nozzle_offset_calibration", prop_enum("Nozzle offset calibration (dual nozzle printers). Default auto.", {"on", "off", "auto"})},
                       {"timelapse", prop_boolean("Record a timelapse. Default false.")},
                       {"vibration_calibration", prop_boolean("Run vibration compensation first. Default false.")},
                       {"layer_inspect", prop_boolean("First layer inspection where supported. Default true.")},
                       {"ext_change_assist", prop_boolean("External spool change assist. Default false.")},
                       {"pa_manual_mode", prop_integer("Pressure advance mode sent with the task: 0 automatic, 1 manual. Default unset.")},
                       {"project_name", prop_string("Task name shown on the printer. Defaults to the project name.")},
                       {"force", prop_boolean("Send even when the printer reports that it is busy. Default false.")},
                       {"timeout_seconds", prop_integer("Maximum time to wait for the upload, default 600.")}}),
        ann_write(true), tool_send_print);

    add(server, "send_to_printer_storage", "Upload sliced plate to printer storage",
        "Uploads the sliced plate as a .gcode.3mf file to the printer storage (SD card or USB drive) without starting a print. "
        "Requires the printer to be reachable on the local network with a known access code.",
        schema_object({{"plate", prop_integer("Plate number, 1-based. Defaults to the current plate.")},
                       {"dev_id", dev_id_prop()},
                       {"project_name", prop_string("File name on the printer (without extension). Defaults to the project name.")},
                       {"timeout_seconds", prop_integer("Maximum time to wait for the upload, default 600.")}}),
        ann_write(false), tool_send_to_printer_storage);

    add(server, "pause_print", "Pause print", "Pauses the running print.", schema_object({{"dev_id", dev_id_prop()}}), ann_write(false, true),
        [](const json &args, ToolContext &) {
            return run_on_ui([&]() -> json {
                MachineObject *obj = require_command_target(args);
                if (!obj->can_pause()) throw ToolError("The printer cannot be paused in its current state (" + obj->print_status + ").");
                check_published(obj->command_task_pause(), "pause");
                return ok_result(obj, "pause_print");
            });
        });

    add(server, "resume_print", "Resume print", "Resumes a paused print.", schema_object({{"dev_id", dev_id_prop()}}), ann_write(false, true),
        [](const json &args, ToolContext &) {
            return run_on_ui([&]() -> json {
                MachineObject *obj = require_command_target(args);
                if (!obj->can_resume()) throw ToolError("The printer cannot be resumed in its current state (" + obj->print_status + ").");
                check_published(obj->command_task_resume(), "resume");
                return ok_result(obj, "resume_print");
            });
        });

    add(server, "stop_print", "Stop print", "Stops (aborts) the current print. The print cannot be resumed afterwards.",
        schema_object({{"dev_id", dev_id_prop()}}), ann_write(true, true),
        [](const json &args, ToolContext &) {
            return run_on_ui([&]() -> json {
                MachineObject *obj = require_command_target(args);
                if (!obj->can_abort()) throw ToolError("There is no print to stop (state " + obj->print_status + ").");
                check_published(obj->command_task_abort(), "stop");
                return ok_result(obj, "stop_print");
            });
        });

    add(server, "skip_objects", "Skip objects in the running print",
        "Tells the printer to skip the given objects for the rest of the running print. Object ids are the identify ids of the sliced objects "
        "as listed in the printer status (raw) or the sliced file. Skipped objects cannot be restored.",
        schema_object({{"object_ids", prop_array("Identify ids of the objects to skip.", json{{"type", "integer"}})}, {"dev_id", dev_id_prop()}}, {"object_ids"}),
        ann_write(true),
        [](const json &args, ToolContext &) {
            return run_on_ui([&]() -> json {
                MachineObject *obj = require_command_target(args);
                if (!obj->is_support_partskip) throw ToolError("This printer or firmware does not support skipping objects.");
                if (!args.contains("object_ids") || !args["object_ids"].is_array() || args["object_ids"].empty())
                    throw ToolError("'object_ids' must be a non-empty array of integers.");
                std::vector<int> ids;
                for (const json &v : args["object_ids"]) {
                    if (!v.is_number_integer()) throw ToolError("'object_ids' must contain integers only.");
                    ids.push_back(v.get<int>());
                }
                check_published(obj->command_task_partskip(ids), "skip objects");
                return ok_result(obj, "skip_objects");
            });
        });

    add(server, "set_temperature", "Set heater temperature",
        "Sets the target temperature of the nozzle, bed or chamber in degrees Celsius. 0 turns the heater off.",
        schema_object({{"target", prop_enum("Which heater.", {"nozzle", "bed", "chamber"})},
                       {"value", prop_integer("Target temperature in Celsius.")},
                       {"nozzle_id", prop_integer("Extruder id for multi nozzle printers (0 = main/right, 1 = deputy/left). Defaults to the active one.")},
                       {"dev_id", dev_id_prop()}},
                      {"target", "value"}),
        ann_write(true, true), tool_set_temperature);

    add(server, "set_fan", "Set fan speed", "Sets the speed of the part cooling, auxiliary or chamber fan in percent.",
        schema_object({{"fan", prop_enum("Which fan.", {"part", "aux", "chamber"})}, {"percent", prop_integer("Speed 0..100.")}, {"dev_id", dev_id_prop()}},
                      {"fan", "percent"}),
        ann_write(false, true), tool_set_fan);

    add(server, "set_print_speed", "Set print speed level", "Sets the print speed profile of the running print.",
        schema_object({{"level", prop_enum("Speed level.", {"silent", "standard", "sport", "ludicrous"})}, {"dev_id", dev_id_prop()}}, {"level"}),
        ann_write(false, true),
        simple_command("set print speed", [](MachineObject *obj, const json &args) {
            const std::string level = arg_string(args, "level");
            DevPrintingSpeedLevel lvl;
            if (level == "silent") lvl = SPEED_LEVEL_SILENCE;
            else if (level == "standard") lvl = SPEED_LEVEL_NORMAL;
            else if (level == "sport") lvl = SPEED_LEVEL_RAPID;
            else if (level == "ludicrous") lvl = SPEED_LEVEL_RAMPAGE;
            else throw ToolError("'level' must be one of: silent, standard, sport, ludicrous.");
            return obj->command_set_printing_speed(lvl);
        }));

    add(server, "set_light", "Set chamber light", "Turns the chamber light on or off.",
        schema_object({{"on", prop_boolean("true = on, false = off.")}, {"dev_id", dev_id_prop()}}, {"on"}), ann_write(false, true),
        [](const json &args, ToolContext &) {
            return run_on_ui([&]() -> json {
                MachineObject *obj = require_command_target(args);
                if (!arg_has(args, "on")) throw ToolError("Missing required argument 'on'.");
                DevLamp *lamp = obj->GetLamp();
                if (lamp == nullptr) throw ToolError("Light control is not available for this printer.");
                lamp->CtrlSetChamberLight(arg_bool(args, "on", true) ? DevLamp::LIGHT_EFFECT_ON : DevLamp::LIGHT_EFFECT_OFF);
                return ok_result(obj, "set_light");
            });
        });

    add(server, "home_axes", "Home all axes", "Homes the printer axes. The toolhead and bed move. Refused while printing.",
        schema_object({{"dev_id", dev_id_prop()}}), ann_write(true),
        simple_command("home", [](MachineObject *obj, const json &) {
            if (obj->is_in_printing()) throw ToolError("The printer is printing, homing is refused.");
            std::shared_ptr<DevAxis> axis = obj->GetAxis();
            if (!axis) throw ToolError("Axis control is not available for this printer.");
            return axis->Ctrl_GoHome();
        }));

    add(server, "move_axis", "Move an axis",
        "Moves the toolhead or bed by a relative distance in millimetres. Refused while printing. Home the printer first. "
        "Newer firmware only supports fixed steps: the sign gives the direction and a distance of 10 or more selects the large step.",
        schema_object({{"axis", prop_enum("Axis to move.", {"X", "Y", "Z"})},
                       {"distance", prop_number("Relative distance in mm, positive or negative.")},
                       {"speed", prop_integer("Feed rate in mm/min. Default 3000 for X and Y, 900 for Z.")},
                       {"dev_id", dev_id_prop()}},
                      {"axis", "distance"}),
        ann_write(true),
        simple_command("move axis", [](MachineObject *obj, const json &args) {
            std::string axis = arg_string(args, "axis");
            std::transform(axis.begin(), axis.end(), axis.begin(), [](unsigned char c) { return char(std::toupper(c)); });
            if (axis != "X" && axis != "Y" && axis != "Z") throw ToolError("'axis' must be X, Y or Z.");
            const double distance = arg_double(args, "distance");
            if (distance == 0.0 || std::abs(distance) > 300.0) throw ToolError("'distance' must be non-zero and at most 300 mm.");
            if (obj->is_in_printing()) throw ToolError("The printer is printing, moving axes is refused.");
            std::shared_ptr<DevAxis> ax = obj->GetAxis();
            if (!ax) throw ToolError("Axis control is not available for this printer.");
            return ax->Ctrl_Axis(axis, 1.0, distance, arg_int(args, "speed", axis == "Z" ? 900 : 3000));
        }));

    add(server, "extrude", "Extrude or retract filament",
        "Extrudes (positive) or retracts (negative) filament by a length in millimetres. The nozzle must be hot. Refused while printing.",
        schema_object({{"length", prop_number("Length in mm, positive extrudes, negative retracts.")},
                       {"nozzle_id", prop_integer("Extruder id for multi nozzle printers. Defaults to the active one.")},
                       {"dev_id", dev_id_prop()}},
                      {"length"}),
        ann_write(true),
        simple_command("extrude", [](MachineObject *obj, const json &args) {
            const double length = arg_double(args, "length");
            if (length == 0.0 || std::abs(length) > 100.0) throw ToolError("'length' must be non-zero and at most 100 mm.");
            if (obj->is_in_printing()) throw ToolError("The printer is printing, manual extrusion is refused.");
            if (obj->is_multi_extruders() || arg_has(args, "nozzle_id")) {
                int id = arg_int(args, "nozzle_id", obj->GetExtderSystem() ? obj->GetExtderSystem()->GetCurrentExtderId() : 0);
                return obj->command_extruder_control(id, length);
            }
            std::shared_ptr<DevAxis> ax = obj->GetAxis();
            if (!ax) throw ToolError("Axis control is not available for this printer.");
            return ax->Ctrl_Axis("E", 1.0, length, 900);
        }));

    add(server, "send_gcode", "Send raw G-code",
        "Sends raw G-code lines to the printer for immediate execution. Powerful and unchecked: wrong G-code can damage the printer or ruin a print.",
        schema_object({{"gcode", prop_string("One or more G-code lines separated by newlines, e.g. \"G28\\nM106 P1 S128\".")}, {"dev_id", dev_id_prop()}}, {"gcode"}),
        ann_write(true), tool_send_gcode);

    add(server, "ams_change_filament", "Load or unload filament",
        "Loads filament from an AMS slot or the external spool into the extruder, or unloads the current filament. The nozzle heats up and the "
        "filament is fed or retracted. Refused while printing unless force=true.",
        schema_object({{"action", prop_enum("What to do.", {"load", "unload"})},
                       {"ams_id", prop_integer("AMS id from get_ams, 255 (or 254) for the external spool. Required for load.")},
                       {"slot_id", prop_integer("Slot id inside the AMS, 0-based. Default 0.")},
                       {"old_temp", prop_integer("Nozzle temperature for unloading the old filament. Default 210.")},
                       {"new_temp", prop_integer("Nozzle temperature for the new filament. Defaults to the middle of the tray's temperature range, else 210.")},
                       {"extruder_id", prop_integer("Extruder id for multi nozzle printers.")},
                       {"force", prop_boolean("Allow while printing. Default false.")},
                       {"dev_id", dev_id_prop()}},
                      {"action"}),
        ann_write(true), tool_ams_change_filament);

    add(server, "ams_set_filament", "Set filament info of a slot",
        "Sets the filament type and color the printer assumes for an AMS slot or external spool (for spools without RFID tag). "
        "Give 'preset' (a Bambu Studio filament preset name) or 'filament_id' plus 'filament_type'.",
        schema_object({{"ams_id", prop_integer("AMS id from get_ams, 255 (or 254) for the external spool.")},
                       {"slot_id", prop_integer("Slot id inside the AMS, 0-based. Default 0.")},
                       {"color", prop_string("Color as RRGGBB or RRGGBBAA hex.")},
                       {"preset", prop_string("Filament preset name, e.g. \"Bambu PLA Basic @BBL X1C\".")},
                       {"filament_id", prop_string("Filament id (tray_info_idx), e.g. GFA00 or GFL99.")},
                       {"setting_id", prop_string("Preset setting id, optional.")},
                       {"filament_type", prop_string("Filament type, e.g. PLA, PETG, ABS.")},
                       {"nozzle_temp_min", prop_integer("Minimum nozzle temperature. Default 190.")},
                       {"nozzle_temp_max", prop_integer("Maximum nozzle temperature. Default 240.")},
                       {"dev_id", dev_id_prop()}},
                      {"ams_id", "color"}),
        ann_write(false, true), tool_ams_set_filament);

    add(server, "ams_refresh", "Re-read AMS RFID tags",
        "Asks the AMS to read the RFID tag of one tray again, or with calibrate=true runs the AMS calibration for one unit.",
        schema_object({{"ams_id", prop_integer("AMS id from get_ams.")},
                       {"slot_id", prop_integer("Slot id, 0-based. Required unless calibrate is true.")},
                       {"calibrate", prop_boolean("Run AMS calibration instead of reading one tag. Default false.")},
                       {"dev_id", dev_id_prop()}},
                      {"ams_id"}),
        ann_write(false),
        simple_command("ams refresh", [](MachineObject *obj, const json &args) {
            const int ams_id = arg_int(args, "ams_id");
            if (arg_bool(args, "calibrate", false)) return obj->command_ams_calibrate(ams_id);
            const int slot_id = arg_int(args, "slot_id");
            std::shared_ptr<DevFilaSystem> fila = obj->GetFilaSystem();
            int tray_index = fila ? fila->GetTrayIdByAmsSlotId(ams_id, slot_id) : ams_id * 4 + slot_id;
            return obj->command_ams_refresh_rfid(std::to_string(tray_index));
        }));

    add(server, "refresh_printer_status", "Request full status push",
        "Asks the printer to push its complete state now and to report its firmware versions. Use when the status looks stale.",
        schema_object({{"dev_id", dev_id_prop()}}), ann_write(false, true),
        simple_command("request push", [](MachineObject *obj, const json &) {
            obj->command_get_version(false);
            return obj->command_request_push_all(true);
        }));

    add(server, "printer_error_action", "Handle printer errors",
        "Acts on a printer error or prompt: clear the print error, stop the buzzer, answer an HMS prompt (resume, ignore, stop) or control a "
        "paused AMS operation (resume, reset, pause, done, abort).",
        schema_object({{"action", prop_enum("Action to perform.", {"clear_print_error", "stop_buzzer", "hms_resume", "hms_ignore", "hms_stop",
                                                                    "ams_resume", "ams_reset", "ams_pause", "ams_done", "ams_abort"})},
                       {"print_error", prop_integer("Print error code for clear_print_error. Defaults to the current one.")},
                       {"error_code", prop_string("Error code string for hms_* actions. Defaults to the current print error.")},
                       {"job_id", prop_string("Job id for hms_* actions. Defaults to the current job.")},
                       {"dev_id", dev_id_prop()}},
                      {"action"}),
        ann_write(true), tool_printer_error_action);

    add(server, "camera_control", "Camera recording and timelapse", "Turns camera recording or timelapse on or off, or sets the camera resolution.",
        schema_object({{"recording", prop_boolean("Enable or disable recording.")},
                       {"timelapse", prop_boolean("Enable or disable timelapse.")},
                       {"resolution", prop_string("Camera resolution, e.g. 720p or 1080p.")},
                       {"dev_id", dev_id_prop()}}),
        ann_write(false, true), tool_camera_control);

    add(server, "start_calibration", "Start printer calibration",
        "Starts the printer self calibration with the selected steps. The printer moves and heats for several minutes. Refused while printing.",
        schema_object({{"vibration", prop_boolean("Vibration compensation.")},
                       {"bed_leveling", prop_boolean("Bed leveling.")},
                       {"lidar", prop_boolean("Micro lidar (xcam) calibration.")},
                       {"motor_noise", prop_boolean("Motor noise cancellation.")},
                       {"nozzle_offset", prop_boolean("Nozzle offset calibration (dual nozzle printers).")},
                       {"high_temp_bed", prop_boolean("High temperature bed calibration.")},
                       {"clump_position", prop_boolean("Nozzle clumping detection position calibration.")},
                       {"dev_id", dev_id_prop()}}),
        ann_write(true), tool_start_calibration);

    add(server, "publish_json", "Send raw JSON command",
        "Escape hatch: publishes a raw JSON command to the printer over MQTT (LAN or cloud), exactly like Bambu Studio does internally. "
        "Example message: {\"print\":{\"command\":\"pushall\"}}. A sequence_id is added when missing. Unchecked, use with care.",
        schema_object({{"message", prop_object("The JSON command object (or a JSON string).")},
                       {"qos", prop_integer("MQTT QoS, default 0.")},
                       {"dev_id", dev_id_prop()}},
                      {"message"}),
        ann_write(true), tool_publish_json);
}

} // namespace MCP
} // namespace Slic3r
