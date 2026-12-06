#include "mod_settings.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace ltm {

const std::vector<ModControl> &mod_controls() {
    // Two per row, left then right. Left: Mod, Sizing, Navigation, Visibility,
    // Text Log; right: Game Fixes, Pause in Background, Text Size, Box Opacity,
    // Autoplay Delay.
    static const std::vector<ModControl> controls = {
        {"enabled", "Mod", "Master switch. Off: the mod changes nothing in the game except this tab."},
        {"game_fixes", "Game Fixes",
         "Fixes for bugs of the game: controller selection stays on the visible buttons of the open menu and wraps around within it; A doesn't press Submit during deduction dialogue; the current line stays after closing the text log; a person's Psychological Profile comes back after Move or loading a save made while it was shown; menus stay in colour during flashbacks."},
        {"sizing", "Sizing",
         "Larger text and taller dialogue, narrator and testimony boxes; the dialogue panel is as wide as the screen, Press and Present move to the top corners. Story images shrink to stay above the panel. Clues, Spells, People and the evidence popup: larger description, with the picture on the right. Larger text in the expanded Psychological Profile."},
        {"pause_when_unfocused", "Pause in Background", "The game ignores input while another window has focus."},
        {"navigation", "Navigation",
         "Controller shortcuts: the right stick moves the selection like the left stick. Start opens the menus and B goes back in investigations, and the choice keeps the option used last. Evidence menu: Y presents, LB and RB switch tabs. After saving, the saved slot is selected. R3 shows the hidden GUI again."},
        {"scale", "Text Size", "How much larger the text in the dialogue, testimony, text log and evidence boxes is."},
        {"visibility", "Visibility",
         "Save/Load menu: dates as YYYY-MM-DD HH:mm and the newest save marked (latest). A gold border around the selected save slot, evidence item or popup button."},
        {"opacity", "Box Opacity", "Background opacity of the dialogue, narrator and cross-examination panels."},
        {"text_log", "Text Log",
         "Larger, wider text log with normal letter spacing. Hold LT, Ctrl, the middle mouse button or the Skip button to skip lines you have read before, in any save."},
        {"autoplay_delay", "Autoplay Delay",
         "Autoplay: extra wait after a line has finished before the next line starts."},
    };
    return controls;
}

const char *const kModTabNote = "Changes take effect the next time the game starts.";

int Choices::index_of(double value) const {
    int best = 0;
    for (size_t i = 1; i < values.size(); ++i) {
        if (std::fabs(values[i] - value) < std::fabs(values[static_cast<size_t>(best)] - value)) best = static_cast<int>(i);
    }
    return best;
}

namespace {

std::string scale_label(double v) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%.2f", v);
    std::string s = buf;
    if (s.back() == '0') s.pop_back();  // 1.50 -> 1.5, keep 1.25
    return s + "x";
}

std::string percent_label(double v) {
    char buf[16];
    double p = v * 100.0;
    if (std::fabs(p - std::round(p)) < 1e-6) std::snprintf(buf, sizeof(buf), "%d%%", static_cast<int>(std::lround(p)));
    else std::snprintf(buf, sizeof(buf), "%.1f%%", p);
    return buf;
}

std::string delay_label(double v) {
    if (std::fabs(v) < 1e-9) return "Game default";
    char buf[16];
    std::snprintf(buf, sizeof(buf), "+%g s", v);
    return buf;
}

Choices steps(std::vector<double> values, double current, std::string (*label)(double)) {
    bool listed = false;
    for (double v : values) listed = listed || std::fabs(v - current) < 1e-9;
    if (!listed) {
        values.push_back(current);
        std::sort(values.begin(), values.end());
    }
    Choices c;
    for (double v : values) {
        c.values.push_back(v);
        c.labels.push_back(label(v));
    }
    return c;
}

}  // namespace

Choices mod_choices(const std::string &key, const Settings &current) {
    if (key == "scale") {
        std::vector<double> v;
        for (int i = 11; i <= 20; ++i) v.push_back(i / 10.0);
        return steps(v, current.scale, scale_label);
    }
    if (key == "opacity") {
        return steps({0.0, 0.2, 0.4, 0.6, 0.8, 0.9, 0.95, 0.99, 1.0}, current.opacity, percent_label);
    }
    if (key == "autoplay_delay") {
        return steps({0.0, 0.5, 1.0, 1.5, 2.0, 3.0, 4.0, 5.0}, current.autoplay_delay, delay_label);
    }
    return Choices{{"On", "Off"}, {1.0, 0.0}};
}

double mod_value(const std::string &key, const Settings &s) {
    if (key == "enabled") return s.enabled ? 1.0 : 0.0;
    if (key == "scale") return s.scale;
    if (key == "opacity") return s.opacity;
    if (key == "autoplay_delay") return s.autoplay_delay;
    return s.feature(key) ? 1.0 : 0.0;
}

void set_mod_value(const std::string &key, double value, Settings &s) {
    if (key == "enabled") s.enabled = value != 0.0;
    else if (key == "scale") s.scale = std::min(kMaxScale, std::max(kMinScale, value));
    else if (key == "opacity") s.opacity = std::min(1.0, std::max(0.0, value));
    else if (key == "autoplay_delay") s.autoplay_delay = std::min(kMaxAutoplayDelay, std::max(0.0, value));
    else s.features[key] = value != 0.0;
}

}  // namespace ltm
