#include "ui.h"

#include <algorithm>
#include <cmath>

namespace sfhud {

void Ui::begin(const UiInput& in, double nowMs, float width, float height) {
    in_ = in;
    dt_ = lastMs_ < 0 ? 0.0 : std::min(0.1, (nowMs - lastMs_) * 1e-3);
    lastMs_ = nowMs;
    animating_ = false;
    layout.clear();
    dl.clear(width, height);
    hitClips_.assign(1, Rect{0, 0, width, height});
    if (in_.pressed) {
        pressX_ = in_.x;
        pressY_ = in_.y;
        lastY_ = in_.y;
    }
}

void Ui::end() {
    if (in_.released || !in_.down) {
        active_.clear();
        activeCaptures_ = false;
        dragScroll_.clear();
    }
}

void Ui::pushClip(const Rect& r) {
    dl.pushClip(r);
    const Rect& c = hitClips_.back();
    float x0 = std::max(c.x, r.x), y0 = std::max(c.y, r.y);
    float x1 = std::min(c.right(), r.right()), y1 = std::min(c.bottom(), r.bottom());
    hitClips_.push_back(Rect{x0, y0, std::max(0.0f, x1 - x0), std::max(0.0f, y1 - y0)});
}

void Ui::popClip() {
    dl.popClip();
    if (hitClips_.size() > 1) hitClips_.pop_back();
}

Ui::Hit Ui::interact(const std::string& id, const Rect& r, bool enabled, bool captureDrag) {
    const Rect& clip = hitClips_.back();
    float x0 = std::max(clip.x, r.x), y0 = std::max(clip.y, r.y);
    float x1 = std::min(clip.right(), r.right()), y1 = std::min(clip.bottom(), r.bottom());
    Rect visible{x0, y0, std::max(0.0f, x1 - x0), std::max(0.0f, y1 - y0)};
    if (visible.w > 0 && visible.h > 0) layout.emplace_back(id, visible);
    Hit h;
    if (!enabled || visible.w <= 0 || visible.h <= 0) return h;
    bool over = in_.inside && visible.contains(in_.x, in_.y);
    h.hovered = over && (active_.empty() || active_ == id) && dragScroll_.empty();
    if (in_.pressed && over && active_.empty()) {
        active_ = id;
        activeCaptures_ = captureDrag;
    }
    h.held = active_ == id && (in_.down || in_.pressed) && dragScroll_.empty();
    if (in_.released && active_ == id && over && dragScroll_.empty()) h.clicked = true;
    return h;
}

float Ui::anim(const std::string& id, float target, float rate) {
    auto it = anims_.find(id);
    if (it == anims_.end()) {
        anims_[id] = target;
        return target;
    }
    float v = it->second;
    float k = 1.0f - std::exp(-rate * static_cast<float>(dt_));
    v += (target - v) * k;
    if (std::fabs(target - v) < 0.002f * std::max(1.0f, std::fabs(target))) v = target;
    else animating_ = true;
    it->second = v;
    return v;
}

float Ui::animSnap(const std::string& id, float value) {
    anims_[id] = value;
    return value;
}

float Ui::scrollFor(const std::string& id, const Rect& r) {
    float delta = 0.0f;
    bool over = in_.inside && r.contains(in_.x, in_.y);
    if (over) delta += in_.scroll;
    // Promote a mostly-vertical press-drag inside r into a drag-scroll (never while a slider holds the pointer).
    bool pressInside = r.contains(pressX_, pressY_);
    float dy = in_.y - pressY_, dx = in_.x - pressX_;
    if (in_.down && pressInside && dragScroll_.empty() && !activeCaptures_ && std::fabs(dy) > 12.0f &&
        std::fabs(dy) > std::fabs(dx)) {
        dragScroll_ = id;
        lastY_ = pressY_;
    }
    if (dragScroll_ == id && in_.down) {
        delta += lastY_ - in_.y;
        lastY_ = in_.y;
    }
    return delta;
}

}  // namespace sfhud
