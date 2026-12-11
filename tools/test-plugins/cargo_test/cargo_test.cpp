// SPDX-License-Identifier: GPL-3.0-only
// cargo_test: verification-branch panel for "spawn a 1 SCU cargo box and stow it into Location".
//
// Shown in the Rust menu as the page "刷货测试" (id cargo_test.location, see src/menu_navigation.h).
// The panel is a sco.widgets tree: six buttons, one per 1 SCU cargo class, plus one button for a
// non-box small item, plus a status label.
// A button submits an event; the handler queues a game-thread task that calls the host's
// game.cargo_test service, which spawns the class and stows the entity into the ghost container.
//
// This is a TEST plugin (not shipped). Every string is Chinese.
#include "cargo_test.h"
#include "sco_api.h"
#include "sco_widgets.h"
#include <cstddef>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <type_traits>

namespace {

#define HAS(t, field) ((t) && (t)->size >= offsetof(std::remove_pointer_t<decltype(t)>, field) + sizeof((t)->field))

const sco_api*            g_api = nullptr;
sco_plugin*               g_self = nullptr;
const sco_widgets_v1*     g_widgets = nullptr;
const sc_cargo_test_v1*   g_cargo = nullptr;

const sco_plugin_info kInfo = {
    sizeof(sco_plugin_info), SCO_API_MAJOR, SCO_API_MINOR, "cargo_test", "1.0.0", "sc-offline tests",
};

// Six 1 SCU cargo class names, resolved from the contract generators' MissionItem definitions:
//   contractgenerator/.../covalex_deliverypilot.xml -> missiondata/pu_items/tbo/1scu/*.xml
//   -> <entityClass> = carryable_tbo_fl_1scu_...
struct Cargo {
    const char* cls;
    const char* label;
};
// IMPORTANT: FindClassByName takes the EntityClassDefinition record name (PascalCase), NOT the
// lower-case XML file name. The six 1 SCU carries are declared as
//   <EntityClassDefinition.Carryable_TBO_FL_1SCU_Commodity_ProcessedGoods_MedGel ...>
// in entities/scitem/carryables/tractorbeamonly/*.xml. The first build used the file names and
// every button returned "找不到类" (verified in mod.log 21:32-21:33).
// Seven entries: the six 1 SCU cargo classes plus one NON-box small item, so the same spawn->stow
// path can be checked on an item that is not a cargo box at all.
static const Cargo kCargos[] = {
    { "Carryable_TBO_FL_1SCU_Commodity_ProcessedGoods_MedGel",          "刷入 MedGel 1SCU" },
    { "Carryable_TBO_FL_1SCU_Commodity_ProcessedGoods_ProcessedFood",   "刷入 加工食品 1SCU" },
    { "Carryable_TBO_FL_1SCU_Commodity_Gas_Hydrogen",                   "刷入 氢 1SCU" },
    { "Carryable_TBO_FL_1SCU_Commodity_Metal_Iron",                     "刷入 铁 1SCU" },
    { "Carryable_TBO_FL_1SCU_Commodity_Metal_Copper",                   "刷入 铜 1SCU" },
    { "Carryable_TBO_FL_1SCU_Commodity_ProcessedGoods_MedicalSupplies", "刷入 医疗物资 1SCU" },
    // entities/scitem/weapons/fps_weapons/klwe_pistol_energy_01.xml
    { "klwe_pistol_energy_01",                                          "刷入 手枪（非货箱小物件）" },
};
constexpr uint32_t kCargoCount = static_cast<uint32_t>(sizeof(kCargos) / sizeof(kCargos[0]));
constexpr uint32_t kLabelCount = 4;
constexpr uint32_t kNodeCount  = kCargoCount + kLabelCount;

char           g_status[256] = "状态：等待操作";
uint32_t       g_ok = 0, g_fail = 0;
bool           g_panelLive = false;

void Say(const char* fmt, ...) {
    if (!g_api || !g_self) return;
    char buf[384];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    g_api->log(g_self, SCO_LOG_INFO, buf);
}

struct GrantJob {
    const Cargo* cargo;
};

void UpdatePanel();

// Runs on the game thread: the host service does spawn + stow in one shot.
void DoGrant(void* ctx) {
    GrantJob* job = static_cast<GrantJob*>(ctx);
    if (!job) return;
    char result[200] = "未收到宿主服务";
    if (g_cargo && g_cargo->grant) {
        const int ok = g_cargo->grant(job->cargo->cls, result, sizeof(result));
        if (ok) ++g_ok; else ++g_fail;
        Say("cargo_test: %s -> %s", job->cargo->cls, result);
    } else {
        ++g_fail;
    }
    snprintf(g_status, sizeof(g_status), "最近：%s（成功 %u / 失败 %u）", result, g_ok, g_fail);
    delete job;
    UpdatePanel();
}

void PanelEvent(const char* id, const sco_widget_event* event, void*) {
    if (!g_panelLive || !event || !id || std::strcmp(id, "cargo_test.location")) return;
    if (event->size < sizeof(*event) || event->kind != SCO_WIDGET_BUTTON) return;
    if (event->node_id < 1 || event->node_id > kCargoCount) return;
    const Cargo& cargo = kCargos[event->node_id - 1];
    if (!g_api || !g_api->run_on_game_thread) {
        snprintf(g_status, sizeof(g_status), "失败：无法切到游戏线程");
        UpdatePanel();
        return;
    }
    snprintf(g_status, sizeof(g_status), "正在刷入：%s ...", cargo.label);
    UpdatePanel();
    GrantJob* job = new GrantJob{ &cargo };
    const sco_result r = g_api->run_on_game_thread(g_self, &DoGrant, job);
    if (r != SCO_OK) {
        delete job;
        snprintf(g_status, sizeof(g_status), "失败：任务提交被拒（%d）", static_cast<int>(r));
        UpdatePanel();
    }
}

void UpdatePanel() {
    if (!g_api || !g_widgets || !HAS(g_widgets, set_panel) || !HAS(g_widgets, remove_panel)) {
        g_panelLive = false;
        return;
    }
    // Nodes: one button per cargo (id 1..kCargoCount) + the status labels (id kCargoCount+1..).
    sco_widget_node nodes[kNodeCount] = {};
    for (uint32_t i = 0; i < kCargoCount; ++i) {
        nodes[i].size = sizeof(nodes[i]);
        nodes[i].kind = SCO_WIDGET_BUTTON;
        nodes[i].id = i + 1;
        nodes[i].label = kCargos[i].label;
    }
    char capline[160] = "容量 hook：无数据";
    if (g_cargo && g_cargo->size >= offsetof(sc_cargo_test_v1, stats) + sizeof(g_cargo->stats) && g_cargo->stats) {
        uint32_t applied = 0, faults = 0;
        g_cargo->stats(&applied, &faults);
        snprintf(capline, sizeof(capline), "容量 hook：命中 %u 次 / 异常 %u 次", applied, faults);
    }
    const char* lines[kLabelCount] = {
        g_status,
        g_cargo ? "服务：game.cargo_test 已连接" : "服务：未连接（宿主验证服务未发布）",
        capline,
        "说明：点按钮→生成物品→存入 ghost1 幽灵容器（验证分支）",
    };
    for (uint32_t i = 0; i < kLabelCount; ++i) {
        sco_widget_node& n = nodes[kCargoCount + i];
        n.size = sizeof(n);
        n.kind = SCO_WIDGET_LABEL;
        n.id = kCargoCount + 1 + i;
        n.label = lines[i];
    }
    g_panelLive = g_widgets->set_panel(g_self, "cargo_test.location", "刷货测试",
                                       nodes, kNodeCount, sizeof(nodes[0]), &PanelEvent, nullptr) == SCO_OK;
}

template <class T>
const T* Query(const char* name, uint32_t version) {
    const void* out = nullptr;
    if (!g_api || !g_api->query_service || g_api->query_service(name, version, &out) != SCO_OK) return nullptr;
    return static_cast<const T*>(out);
}

}  // namespace

extern "C" {

SCO_EXPORT const sco_plugin_info* sco_plugin_query(void) { return &kInfo; }

SCO_EXPORT sco_result sco_plugin_load(const sco_api* api, sco_plugin* self) {
    if (!api || !self || api->size <= offsetof(sco_api, query_service) || !api->query_service ||
        api->size <= offsetof(sco_api, run_on_game_thread) || !api->run_on_game_thread)
        return SCO_BAD_ARG;
    g_api = api;
    g_self = self;
    g_widgets = Query<sco_widgets_v1>(SCO_WIDGETS_NAME, SCO_WIDGETS_VERSION_1_0);
    g_cargo = Query<sc_cargo_test_v1>(SC_CARGO_TEST_NAME, SC_CARGO_TEST_VERSION);
    if (!g_widgets) {
        Say("cargo_test: sco.widgets 不可用，页面不会出现");
    } else {
        UpdatePanel();
    }
    Say("cargo_test: 已加载（宿主服务 %s）；%u 个按钮（6 个 1SCU 货箱 + 1 个非货箱小物件）",
        g_cargo ? "已连接" : "未连接", kCargoCount);
    return SCO_OK;  // panel absence is not a load failure: the host may publish widgets later
}

SCO_EXPORT void sco_plugin_unload(void) {
    if (g_widgets && HAS(g_widgets, remove_panel))
        (void)g_widgets->remove_panel(g_self, "cargo_test.location");
    g_panelLive = false;
    g_widgets = nullptr;
    g_cargo = nullptr;
    g_api = nullptr;
    g_self = nullptr;
}

}  // extern "C"
