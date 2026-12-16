#include "ini_env.h"
#include "common.h"

#include <windows.h>
#include <fstream>
#include <string>

namespace {

std::string Trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    return s.substr(b, e - b);
}

}  // namespace

// `SCO_KEY = value` lines, one environment variable each, exactly as the launcher would export
// them. A key the launcher (or the shell) already set is left alone, so the launcher stays the
// first word and this is only the safety net for the one that does not pass them through.
void ApplyIniEnv() {
    char path[MAX_PATH] = {};
    if (!ModLogSibling(path, sizeof(path), "..\\sc-offline.ini")) {
        Log("[ini] no sc-offline.ini beside the data folder - the SCO_ gates stay as the launcher set them");
        return;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        Log("[ini] sc-offline.ini unreadable (%s) - the SCO_ gates stay as the launcher set them", path);
        return;
    }
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF)
        text.erase(0, 3);   // UTF-8 BOM: the file is edited in place by hand

    int applied = 0, kept = 0;
    std::string names;
    size_t pos = 0;
    while (pos <= text.size()) {
        const size_t end = text.find('\n', pos);
        const std::string line = text.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
        pos = (end == std::string::npos) ? text.size() + 1 : end + 1;

        const std::string trimmed = Trim(line);
        if (trimmed.empty() || trimmed[0] == '#' || trimmed[0] == ';') continue;
        const size_t eq = trimmed.find('=');
        if (eq == std::string::npos) continue;

        const std::string key = Trim(trimmed.substr(0, eq));
        std::string value = Trim(trimmed.substr(eq + 1));
        if (key.size() < 5 || _strnicmp(key.c_str(), "SCO_", 4) != 0) continue;
        if (value.empty()) continue;   // an empty value is "no opinion", not "unset it"
        if (value.size() >= 2 && (value[0] == '"' || value[0] == '\'') && value.back() == value[0])
            value = value.substr(1, value.size() - 2);

        char present[8] = {};
        if (GetEnvironmentVariableA(key.c_str(), present, sizeof(present)) > 0) { ++kept; continue; }
        if (!SetEnvironmentVariableA(key.c_str(), value.c_str())) {
            Log("[!] ini: could not set %s=%s (error %lu)", key.c_str(), value.c_str(), GetLastError());
            continue;
        }
        ++applied;
        if (names.size() < 240) names += (names.empty() ? "" : " ") + key;
    }

    if (applied || kept)
        Log("[ini] SCO_ gates: %d taken from sc-offline.ini, %d already set by the launcher (%.240s)",
            applied, kept, names.c_str());
    else
        Log("[ini] sc-offline.ini has no SCO_ gate this run needs");
}
