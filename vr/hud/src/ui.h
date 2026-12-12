// Minimal immediate-mode UI core tuned for SteamVR laser-pointer mouse input: click-on-release,
// drag-to-scroll, smooth scroll, eased hover/selection animations, and a recorded widget layout map
// (used by --dump-layout and the mock-runtime integration test).
#pragma once

#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "draw.h"
#include "font.h"

namespace sfhud {

struct UiInput {
    float x = -1e9f, y = -1e9f;  // top-left origin pixels
    bool inside = false;         // laser is on the overlay
    bool down = false;           // button held
    bool pressed = false;        // went down this frame
    bool released = false;       // went up this frame
    float scroll = 0.0f;         // pixels, positive = content moves up (scroll down)
};

struct Theme {
    Color bg0 = rgb(0x0B1016), bg1 = rgb(0x121A23);
    Color panel = rgb(0x18212B), panelHi = rgb(0x1F2935), well = rgb(0x111820);
    Color stroke = rgb(0x2A3644), strokeHi = rgb(0x3B4A5C);
    Color text = rgb(0xE8EEF4), dim = rgb(0x93A1B0), faint = rgb(0x5E6B7A);
    Color accent = rgb(0x1A9FFF), accentHi = rgb(0x4DB5FF), accentDeep = rgb(0x0E5FA8);
    Color good = rgb(0x59C135), warn = rgb(0xF2A93B), bad = rgb(0xEC4D4D), npu = rgb(0xA98BFF), gles = rgb(0x2FD4C4);
};

class Ui {
public:
    explicit Ui(const FontAtlas& font) : font(font) {}

    void begin(const UiInput& in, double nowMs, float width, float height);
    void end();

    struct Hit {
        bool hovered = false;
        bool held = false;
        bool clicked = false;
    };
    // Registers an interactive rect. Click fires on release over the same widget that was pressed,
    // unless the press turned into a drag-scroll. captureDrag widgets (sliders) never become drag-scrolls.
    // Hit-testing honours the current clip (see pushClip) so scrolled-out widgets are not clickable.
    Hit interact(const std::string& id, const Rect& r, bool enabled = true, bool captureDrag = false);
    void pushClip(const Rect& r);
    void popClip();
    // Exponential approach animation; keeps `animating()` true until converged.
    float anim(const std::string& id, float target, float rate = 16.0f);
    float animSnap(const std::string& id, float value);  // sets without easing
    // Returns scroll pixels to apply if the pointer is over `r` (wheel or drag-scroll started inside r).
    float scrollFor(const std::string& id, const Rect& r);
    bool isActive(const std::string& id) const { return active_ == id; }
    bool anyActive() const { return !active_.empty(); }
    bool dragScrolling(const std::string& id) const { return dragScroll_ == id; }
    const UiInput& input() const { return in_; }
    bool animating() const { return animating_; }
    void requestFrame() { animating_ = true; }
    double dtSec() const { return dt_; }

    DrawList dl;
    const FontAtlas& font;
    Theme theme;
    std::vector<std::pair<std::string, Rect>> layout;

private:
    UiInput in_;
    std::string active_;
    bool activeCaptures_ = false;
    std::string dragScroll_;
    std::vector<Rect> hitClips_;
    float pressX_ = 0, pressY_ = 0, lastY_ = 0;
    std::unordered_map<std::string, float> anims_;
    double lastMs_ = -1.0;
    double dt_ = 0.0;
    bool animating_ = false;
};

}  // namespace sfhud
