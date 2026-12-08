#pragma once
// User settings. The device's (sync interval, refresh, landscape, columns) are in device.json
// (app/device_settings.h); the account's (the rest) are in its library database (meta key
// "settings", JSON).

#include <string>

#include "app/device_settings.h"
#include "store/library.h"

namespace zk {

struct AppSettings {
    int syncIntervalMinutes = 10;  // 0 = off
    int flashEvery = 6;            // page turns between full refreshes (used by the reader, Plan 4)
    bool landscapeReading = false;  // turn the screen while a book is open (off by default)
    int twoColumns = -1;            // EPUB in landscape: -1 by screen (on when the page is ≥ 2000 px wide), 0 off, 1 on
    bool colorScreen = true;        // Display → Color, on color panels (Colorsoft)
    int pdfContrast = 2;            // PDF e-ink darkening: 0 Off (1.0), 1 Light (1.35), 2 Medium (1.75), 3 Dark (2.3)
    int uiScale = 0;                // Text & UI size: 0 Auto (Kindle), 1 Standard (1.0×), 2 Large (1.2×), 3 Larger (1.35×)
    bool fullscreenReading = false; // Hide Kindle system top bar while reading; shown again when menus open
    bool hideFooter = false;        // Hide the 60 px reader bottom bar for a full-height page
    int scribblePageSize = 0;       // Scratchpad page size: 0 A4, 1 Letter, 2 A5, 3 Wide (Half-Letter)
    int scribbleSyncMode = 0;       // Scribbles.pdf sync: 0 On close, 1 While writing, 2 Manual only
    std::string homeScreen;         // Home's body (Settings → Home): "" built-in, else "<pluginId>/<screenId>"
};

// Effective UI scale multiplier for a uiScale setting (0..3), given the detected Kindle auto scale.
inline double uiScaleFactor(int uiScale, double autoFactor = 1.0) {
    switch (uiScale) {
        case 1: return 1.0;
        case 2: return 1.2;
        case 3: return 1.35;
        default: return autoFactor > 0.5 ? autoFactor : 1.0;
    }
}

// Gamma exponent for a pdfContrast setting (0..3); 1.0 = raw MuPDF, > 1.0 darkens mid-tones for e-ink.
inline double pdfContrastGamma(int level) {
    switch (level) {
        case 0: return 1.0;
        case 1: return 1.35;
        case 3: return 2.30;
        default: return 1.75;
    }
}

AppSettings loadSettings(Library&, const DeviceSettings&);
void saveSettings(Library&, DeviceSettings&, const AppSettings&);

// Copies the device keys found in the library's meta and "settings" JSON into `device` (a value
// already there wins), then removes them from the library. For a library from before the split.
void moveDeviceKeys(Library&, DeviceSettings&);

}  // namespace zk
