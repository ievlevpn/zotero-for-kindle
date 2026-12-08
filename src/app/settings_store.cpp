#include "app/settings_store.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <vector>

namespace zk {

namespace {

// Device-key meta entries of the library itself (outside the "settings" JSON).
const char* const kMetaDeviceKeys[] = {"annotationColour", "penMode",          "penWidth",        "update:available",
                                       "update:checkedMs", "update:dismissed", "update:failedMs"};

int intValue(const DeviceSettings& d, const char* key, int def) {
    const auto v = d.get(key);
    if (!v || v->empty()) return def;
    try {
        size_t pos = 0;
        const int n = std::stoi(*v, &pos);
        return pos == v->size() ? n : def;
    } catch (...) {
        return def;
    }
}

}  // namespace

AppSettings loadSettings(Library& lib, const DeviceSettings& dev) {
    AppSettings s;
    s.syncIntervalMinutes = intValue(dev, "syncIntervalMinutes", s.syncIntervalMinutes);
    s.flashEvery = intValue(dev, "flashEvery", s.flashEvery);
    s.twoColumns = intValue(dev, "twoColumns", s.twoColumns);
    s.pdfContrast = std::clamp(intValue(dev, "pdfContrast", s.pdfContrast), 0, 3);
    s.uiScale = std::clamp(intValue(dev, "uiScale", s.uiScale), 0, 3);
    s.scribblePageSize = std::clamp(intValue(dev, "scribblePageSize", s.scribblePageSize), 0, 3);
    s.scribbleSyncMode = std::clamp(intValue(dev, "scribbleSyncMode", s.scribbleSyncMode), 0, 2);
    if (const auto v = dev.get("landscapeReading")) s.landscapeReading = *v == "1";
    if (const auto v = dev.get("colorScreen")) s.colorScreen = *v != "0";
    if (const auto v = dev.get("fullscreenReading")) s.fullscreenReading = *v == "1";
    if (const auto v = dev.get("hideFooter")) s.hideFooter = *v == "1";
    auto j = nlohmann::json::parse(lib.metaValue("settings"), nullptr, false);
    if (j.is_object() && j.contains("homeScreen") && j["homeScreen"].is_string()) s.homeScreen = j["homeScreen"].get<std::string>();
    return s;
}

void saveSettings(Library& lib, DeviceSettings& dev, const AppSettings& s) {
    std::vector<std::pair<std::string, std::string>> batch = {
        {"syncIntervalMinutes", std::to_string(s.syncIntervalMinutes)},
        {"flashEvery", std::to_string(s.flashEvery)},
        {"landscapeReading", s.landscapeReading ? "1" : "0"},
        {"twoColumns", std::to_string(s.twoColumns)},
    };
    // Written once it differs from the default (a gray Kindle's device.json stays as it was).
    if (!s.colorScreen || dev.get("colorScreen")) batch.emplace_back("colorScreen", s.colorScreen ? "1" : "0");
    if (s.pdfContrast != 2 || dev.get("pdfContrast")) batch.emplace_back("pdfContrast", std::to_string(std::clamp(s.pdfContrast, 0, 3)));
    if (s.uiScale != 0 || dev.get("uiScale")) batch.emplace_back("uiScale", std::to_string(std::clamp(s.uiScale, 0, 3)));
    if (s.fullscreenReading || dev.get("fullscreenReading")) batch.emplace_back("fullscreenReading", s.fullscreenReading ? "1" : "0");
    if (s.hideFooter || dev.get("hideFooter")) batch.emplace_back("hideFooter", s.hideFooter ? "1" : "0");
    if (s.scribblePageSize != 0 || dev.get("scribblePageSize"))
        batch.emplace_back("scribblePageSize", std::to_string(std::clamp(s.scribblePageSize, 0, 3)));
    if (s.scribbleSyncMode != 0 || dev.get("scribbleSyncMode"))
        batch.emplace_back("scribbleSyncMode", std::to_string(std::clamp(s.scribbleSyncMode, 0, 2)));
    dev.setMany(batch);
    // Other keys of the account's JSON (a device key left from before the split included) stay as they are.
    const std::string prevRaw = lib.metaValue("settings");
    auto j = nlohmann::json::parse(prevRaw, nullptr, false);
    if (!j.is_object()) j = nlohmann::json::object();
    j["homeScreen"] = s.homeScreen;
    const std::string nextRaw = j.dump();
    if (nextRaw != prevRaw) lib.setMetaValue("settings", nextRaw);
}

void moveDeviceKeys(Library& lib, DeviceSettings& dev) {
    // First copy everything to the device, then (only once device.json is on disk) clear the library.
    auto j = nlohmann::json::parse(lib.metaValue("settings"), nullptr, false);
    std::vector<std::string> inJson, inMeta;
    if (j.is_object())
        for (auto it = j.begin(); it != j.end(); ++it) {
            if (!isDeviceKey(it.key())) continue;
            inJson.push_back(it.key());
            if (dev.get(it.key())) continue;
            if (it.value().is_boolean()) dev.set(it.key(), it.value().get<bool>() ? "1" : "0");
            else if (it.value().is_number_integer()) dev.set(it.key(), std::to_string(it.value().get<long long>()));
            else if (it.value().is_string()) dev.set(it.key(), it.value().get<std::string>());
        }
    for (const char* key : kMetaDeviceKeys) {
        const std::string v = lib.metaValue(key);
        if (v.empty()) continue;
        inMeta.push_back(key);
        if (!dev.get(key)) dev.set(key, v);
    }
    if (inJson.empty() && inMeta.empty()) return;
    if (!dev.flush()) return;  // not on disk: the library keeps them (tried again next start)
    if (!inJson.empty()) {
        for (const auto& k : inJson) j.erase(k);
        lib.setMetaValue("settings", j.dump());
    }
    for (const auto& k : inMeta) lib.setMetaValue(k, "");
}

}  // namespace zk
