// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Where each page of the in-game menu goes: the sidebar's sections, the name and one-line purpose a
// player sees for every page sc-offline ships, and which pages are for developers only. Pure C++
// (no ImGui, no Windows), so tools/menu_navigation_test.cpp runs it headless.
//
// Pages come from three places: sco.ui tabs (src/builtins), sco.widgets panels (plugins), and the
// menu's own Settings page. Only the page id decides placement (ids are "<plugin id>.<name>", and a
// plugin can only register ids under its own plugin id), so a third-party panel that copies a
// title is still placed by what it is: an unknown id goes to "More plugins" under its own title.
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace sc_offline::menu_nav {

enum class Section : uint8_t {
    Character, Travel, Vehicles, Building, People, Squadron42, Multiplayer, Other, Settings, Developer,
};

inline std::string_view SectionTitle(Section section) {
    switch (section) {
    case Section::Character:   return "角色";
    case Section::Travel:      return "旅行";
    case Section::Vehicles:    return "飞船与载具";
    case Section::Building:    return "建造";
    case Section::People:      return "人物";
    case Section::Squadron42:  return "42中队";
    case Section::Multiplayer: return "多人游戏";
    case Section::Other:       return "更多插件";
    case Section::Settings:    return "设置";
    case Section::Developer:   return "开发者";
    }
    return "更多插件";
}

// The menu's own page: not a plugin id (a plugin id never starts with "sc_offline").
inline constexpr std::string_view kSettingsPage = "sc_offline.settings";

struct Known {
    std::string_view id, title, summary;
    Section section;
    int rank;   // order inside the section
};

// Every page sc-offline ships. A title here replaces the plugin's own tab title in the sidebar and
// the page header; the summary is the line under the header that says what the page is for.
inline constexpr Known kKnown[] = {
    {"loadout.player", "装备", "角色穿戴与携带的装备：护甲、服装和武器。", Section::Character, 10},
    {"gear_presets.main", "存档套装", "保存当前身上的装备，之后可一键换回。", Section::Character, 20},
    {"quantum.travel", "跃迁旅行", "在当前恒星系内旅行。目前只能前往当前地点及周边较大的地点。", Section::Travel, 10},
    {"teleport.travel", "记录地点", "记住当前站立的位置（F7），之后返回这里（F8）。", Section::Travel, 20},
    {"spawn.vehicles", "飞船与载具", "在你身边生成一艘飞船或地面载具并上船。", Section::Vehicles, 10},
    {"build.picker", "建造", "在面前放置道具与建筑。", Section::Building, 10},
    {"build.build", "建造", "在面前放置道具与建筑。", Section::Building, 10},
    {"creative.panel", "创造模式", "无敌、穿墙飞行，以及你和飞船的无限弹药。", Section::Building, 20},
    {"crew.crew", "船员", "为你的飞船配备 AI 船员：飞行员、炮手和工程师。", Section::People, 10},
    {"npc.npcs", "人物角色", "在游戏里生成一个角色到你身边。", Section::People, 20},
    {"loadout.sq42", "42中队", "42中队的装备、飞船与游戏设置。包含剧情剧透。", Section::Squadron42, 10},
    {"multiplayer.session", "多人游戏", "与好友在私人会话中一起游玩。", Section::Multiplayer, 10},
    {"titanlink.titanfall", "泰坦陨落联动", "与泰坦陨落桥接插件的连接。", Section::Other, 10},
    {"voxel_bridge.voxel", "体素联动", "与体素桥接插件的连接。", Section::Other, 20},
    {"cargo_test.location", "刷货测试", "验证分支专用：把 1SCU 货箱生成出来并存入 Location（幽灵容器）。", Section::Other, 30},
    {kSettingsPage, "菜单设置", "菜单外观、开发者页面与问题反馈入口。", Section::Settings, 10},
    {"inspector.main", "检查器", "只读查看游戏上报的数据，用于排查问题。", Section::Developer, 10},
    {"ui_probe.main", "界面探针", "插件界面的测试页面。", Section::Developer, 20},
};

inline const Known* FindKnown(std::string_view id) {
    for (const Known& known : kKnown)
        if (known.id == id) return &known;
    return nullptr;
}

enum class Source : uint8_t { Tab, Panel, Settings };

struct Page {
    std::string id;        // the sco.ui tab id, the sco.widgets panel id, or kSettingsPage
    std::string title;     // what the sidebar and the header show
    std::string summary;   // one line under the header; may be empty
    std::string badge;     // sco.ui badge ("" when none)
    Section section = Section::Other;
    int rank = 0;
    int arrival = 0;       // order the host listed it in; breaks ties
    Source source = Source::Panel;
};

// Describes one live page. `title` is the plugin's own; it is kept for pages sc-offline doesn't
// know. Empty titles fall back to the id, so every sidebar entry has a readable name.
inline Page Describe(std::string_view id, std::string_view title, std::string_view badge, int arrival, Source source) {
    Page page;
    page.id = id;
    page.badge = badge;
    page.arrival = arrival;
    page.source = source;
    if (const Known* known = FindKnown(id)) {
        page.title = known->title;
        page.summary = known->summary;
        page.section = known->section;
        page.rank = known->rank;
    } else {
        page.title = title.empty() ? std::string(id) : std::string(title);
        const auto dot = id.find('.');
        page.summary = "Added by the " + std::string(id.substr(0, dot)) + " plugin.";
        page.section = Section::Other;
        page.rank = 1000;
    }
    return page;
}

// Developer pages are left out unless asked for; the rest is sorted by section, then the order
// inside the section, then the order the host listed them in. A second page with an id already
// listed is dropped (the first one is the one the host draws).
inline std::vector<Page> Arrange(std::vector<Page> pages, bool developer) {
    std::vector<Page> result;
    result.reserve(pages.size());
    for (Page& page : pages) {
        if (page.section == Section::Developer && !developer) continue;
        const bool seen = std::any_of(result.begin(), result.end(), [&](const Page& p) { return p.id == page.id; });
        if (!seen) result.push_back(std::move(page));
    }
    std::stable_sort(result.begin(), result.end(), [](const Page& a, const Page& b) {
        if (a.section != b.section) return a.section < b.section;
        if (a.rank != b.rank) return a.rank < b.rank;
        return a.arrival < b.arrival;
    });
    return result;
}

// The page to show: the one asked for when it is still there, otherwise the first page.
inline std::string Choose(const std::vector<Page>& pages, std::string_view wanted) {
    for (const Page& page : pages)
        if (page.id == wanted) return page.id;
    return pages.empty() ? std::string() : pages.front().id;
}

// ---- menu-view.ini: the page that was open and the developer switch ----------------------------
//
// A separate file from menu-window.ini, whose strict reader refuses any key it doesn't know (an
// older sc-offline would otherwise reset the saved window size).

struct View {
    std::string page;
    bool developer = false;
    bool operator==(const View&) const = default;
};

inline constexpr size_t kMaxPageId = 63;   // SCO_WIDGETS_MAX_ID; sco.ui ids are no longer

inline bool ValidPageId(std::string_view id) {
    if (id.empty() || id.size() > kMaxPageId) return false;
    return std::all_of(id.begin(), id.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
    });
}

inline std::string_view TrimView(std::string_view text) {
    const auto begin = text.find_first_not_of(" \t\r");
    if (begin == text.npos) return {};
    return text.substr(begin, text.find_last_not_of(" \t\r") - begin + 1);
}

// Anything unexpected gives the defaults: first page, developer pages hidden.
inline View LoadView(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    char bytes[257];
    file.read(bytes, sizeof(bytes));
    if (file.bad() || file.gcount() > 256) return {};
    std::string_view text(bytes, static_cast<size_t>(file.gcount()));
    if (text.starts_with("\xef\xbb\xbf")) text.remove_prefix(3);
    View view;
    bool section = false, page = false, developer = false;
    while (!text.empty()) {
        const auto end = text.find('\n');
        const auto line = TrimView(text.substr(0, end));
        text = end == text.npos ? std::string_view{} : text.substr(end + 1);
        if (line.empty() || line.front() == '#' || line.front() == ';') continue;
        if (line == "[view]") { section = true; continue; }
        const auto eq = line.find('=');
        if (!section || eq == line.npos) return {};
        const auto key = TrimView(line.substr(0, eq)), value = TrimView(line.substr(eq + 1));
        if (key == "page" && !page) {
            if (!ValidPageId(value)) return {};
            view.page = value;
            page = true;
        } else if (key == "developer" && !developer) {
            if (value != "0" && value != "1") return {};
            view.developer = value == "1";
            developer = true;
        } else {
            return {};
        }
    }
    return view;
}

// A page id LoadView would refuse is left out (the menu then opens its first page); the developer
// switch is still saved.
inline bool SaveView(const std::filesystem::path& path, const View& view) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file << "[view]\n";
    if (ValidPageId(view.page)) file << "page=" << view.page << '\n';
    file << "developer=" << (view.developer ? 1 : 0) << '\n';
    file.close();
    return !file.fail();
}

} // namespace sc_offline::menu_nav
