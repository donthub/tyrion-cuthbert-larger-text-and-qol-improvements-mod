#include "navigation.h"

#include <limits>

namespace ltm::nav {

namespace {

Vec2 center(const Bounds &b) { return {(b.x_min + b.x_max) / 2.0f, (b.y_min + b.y_max) / 2.0f}; }

bool inside(Vec2 p, const Bounds &b) { return p.x >= b.x_min && p.x <= b.x_max && p.y >= b.y_min && p.y <= b.y_max; }

Vec2 vector(Dir d) {
    switch (d) {
        case Dir::Left: return {-1, 0};
        case Dir::Right: return {1, 0};
        case Dir::Up: return {0, 1};
        case Dir::Down: return {0, -1};
    }
    return {0, 0};
}

}  // namespace

bool corrects(const Item &self) {
    return self.mode == Mode::Horizontal || self.mode == Mode::Vertical || self.mode == Mode::Automatic;
}

bool valid(const Item &self, const Item &target, const Bounds &screen) {
    if (target.id == self.id || !target.interactable || target.mode == Mode::None) return false;
    if (target.scope != self.scope) return false;
    Vec2 c = center(target.rect);
    if (!inside(c, screen)) return false;
    if (target.has_viewport && !inside(c, target.viewport))
        return target.scroll != 0 && target.scroll == self.scroll;
    return true;
}

int pick(const Item &self, Dir dir, const std::vector<Item> &items, const Bounds &screen) {
    // As Selectable.FindSelectable: start on the edge of self's rect facing the
    // direction, score by dot / distance² ahead, -dot * distance² behind (wrap).
    Vec2 d = vector(dir);
    Vec2 c = center(self.rect);
    Vec2 start{c.x + d.x * (self.rect.x_max - self.rect.x_min) / 2.0f, c.y + d.y * (self.rect.y_max - self.rect.y_min) / 2.0f};
    bool wrap = self.wrap && (self.mode == Mode::Horizontal || self.mode == Mode::Vertical);
    float best = -std::numeric_limits<float>::infinity(), best_far = best;
    int pick_near = -1, pick_far = -1;
    for (size_t i = 0; i < items.size(); ++i) {
        const Item &it = items[i];
        if (!valid(self, it, screen)) continue;
        Vec2 p = center(it.rect);
        Vec2 v{p.x - start.x, p.y - start.y};
        float dot = d.x * v.x + d.y * v.y;
        float sq = v.x * v.x + v.y * v.y;
        if (wrap && dot < 0) {
            float score = -dot * sq;
            if (score > best_far) {
                best_far = score;
                pick_far = static_cast<int>(i);
            }
            continue;
        }
        if (dot <= 0) continue;
        float score = dot / sq;
        if (score > best) {
            best = score;
            pick_near = static_cast<int>(i);
        }
    }
    return pick_near >= 0 ? pick_near : wrap ? pick_far : -1;
}

int step_wrapping(int index, int count, bool forward) {
    if (count < 2 || index < 0 || index >= count) return -1;
    return forward ? (index + 1) % count : (index + count - 1) % count;
}

int grid_step(const std::vector<Bounds> &cells, int self, Dir dir) {
    if (self < 0 || self >= static_cast<int>(cells.size())) return -1;
    const Bounds &me = cells[static_cast<size_t>(self)];
    Vec2 c = center(me);
    bool horizontal = dir == Dir::Left || dir == Dir::Right;
    float half_width = (me.x_max - me.x_min) / 2.0f, half_height = (me.y_max - me.y_min) / 2.0f;
    auto same_row = [&](Vec2 a, Vec2 b) { return a.y - b.y <= half_height && b.y - a.y <= half_height; };
    // Position along the line, increasing in the direction of the press.
    auto along = [&](Vec2 p) {
        switch (dir) {
            case Dir::Left: return -p.x;
            case Dir::Right: return p.x;
            case Dir::Up: return p.y;
            case Dir::Down: return -p.y;
        }
        return 0.0f;
    };
    float here = along(c);
    int next = -1, first = -1;
    float next_at = 0, first_at = 0;
    for (size_t i = 0; i < cells.size(); ++i) {
        if (static_cast<int>(i) == self) continue;
        Vec2 p = center(cells[i]);
        // Left/right: the entries of this row. Up/down: those of the other rows.
        if (same_row(p, c) != horizontal) continue;
        float at = along(p);
        if (at > here && (next < 0 || at < next_at)) {
            next = static_cast<int>(i);
            next_at = at;
        }
        if (first < 0 || at < first_at) {  // the far end, for wrapping
            first = static_cast<int>(i);
            first_at = at;
        }
    }
    int found = next >= 0 ? next : first;
    if (horizontal || found < 0) return found;
    // `found` is in the row to move to: its entry in this column, else its last.
    Vec2 row = center(cells[static_cast<size_t>(found)]);
    int last = found;
    for (size_t i = 0; i < cells.size(); ++i) {
        Vec2 p = center(cells[i]);
        if (!same_row(p, row)) continue;
        if (p.x - c.x <= half_width && c.x - p.x <= half_width) return static_cast<int>(i);
        if (p.x > center(cells[static_cast<size_t>(last)]).x) last = static_cast<int>(i);
    }
    return last;
}

namespace {

std::string folded(const std::string &raw) {
    std::string s;  // without rich-text tags
    bool tag = false;
    for (char c : raw) {
        if (c == '<') tag = true;
        else if (c == '>' && tag) tag = false;
        else if (!tag) s += c;
    }
    const char *const space = " \t\r\n";
    size_t b = s.find_first_not_of(space), e = s.find_last_not_of(space);
    std::string r = b == std::string::npos ? std::string() : s.substr(b, e - b + 1);
    for (char &c : r)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return r;
}

}  // namespace

int shortcut_target(const std::vector<std::string> &names, const std::string &wanted) {
    std::string want = folded(wanted);
    int found = -1;
    for (size_t i = 0; i < names.size(); ++i) {
        if (folded(names[i]) != want) continue;
        if (found >= 0) return -1;  // ambiguous
        found = static_cast<int>(i);
    }
    return found;
}

int OptionMemory::frame(bool in_list, const std::string &selected, const std::vector<std::string> &shown) {
    bool entered = in_list && !was_in_list_;
    was_in_list_ = in_list;
    if (!in_list) return -1;
    if (entered) {
        restore_ = remembered_.empty() ? 0 : kRestoreFrames;
        setup_ = 0;
    }
    if (restore_ > 0 && selected.empty()) {
        // The options aren't set up yet: nothing to compare with.
        if (++setup_ <= kSetupFrames) return -1;
        restore_ = 0;
    }
    if (restore_ > 0) {
        --restore_;
        if (folded(selected) == folded(remembered_)) return -1;
        int i = shortcut_target(shown, remembered_);
        if (i >= 0) return i;
        // Not shown (or ambiguous): the game's choice stays.
        restore_ = 0;
        remembered_.clear();
    }
    if (!selected.empty()) remembered_ = selected;
    return -1;
}

void OptionMemory::forget() {
    remembered_.clear();
    restore_ = 0;
}

bool MenuReturn::frame(bool in_menu, bool cancel, bool nothing_selected) {
    bool left = was_in_menu_ && !in_menu;
    was_in_menu_ = in_menu;
    if (in_menu) {
        window_ = 0;
        if (cancel) since_cancel_ = 0;
        else if (since_cancel_ >= 0 && ++since_cancel_ > kCancelFrames) since_cancel_ = -1;
        return false;
    }
    if (left) {
        // Cancel on the frame the menu closed counts too.
        bool cancelled = cancel || (since_cancel_ >= 0 && since_cancel_ <= kCancelFrames);
        since_cancel_ = -1;
        window_ = cancelled && nothing_selected ? kReturnFrames : 0;
    }
    if (window_ <= 0) return false;
    if (!nothing_selected) {
        window_ = 0;
        return false;
    }
    --window_;
    return true;
}

void MenuReturn::moved() { since_cancel_ = -1; }

void MenuReturn::forget() {
    since_cancel_ = -1;
    window_ = 0;
    was_in_menu_ = false;
}

bool SaveReturn::frame(At at) {
    if (left_ <= 0) return false;
    --left_;
    if (at == At::Nothing || at == At::Popup) return false;
    left_ = 0;
    return at == At::SlotButton;
}

float stick_axis(int raw, int deadzone) {
    const float full = 32767.0f;
    float v = static_cast<float>(raw < -32767 ? -32767 : raw);
    float magnitude = v < 0 ? -v : v;
    if (magnitude <= static_cast<float>(deadzone) || deadzone >= 32767) return 0.0f;
    float scaled = (magnitude - static_cast<float>(deadzone)) / (full - static_cast<float>(deadzone));
    if (scaled > 1.0f) scaled = 1.0f;
    return v < 0 ? -scaled : scaled;
}

bool StickRepeat::frame(float x, float y, double now, float repeat_delay, float per_second, Dir &dir) {
    float ax = x < 0 ? -x : x, ay = y < 0 ? -y : y;
    float tilt = ax > ay ? ax : ay;
    if (tilt < (held_ ? kRelease : kPress)) {
        held_ = false;
        return false;
    }
    Dir now_dir = ax > ay ? (x > 0 ? Dir::Right : Dir::Left) : (y > 0 ? Dir::Up : Dir::Down);
    if (!held_ || now_dir != dir_) {
        held_ = true;
        dir_ = now_dir;
        moves_ = 1;
        last_ = now;
        dir = now_dir;
        return true;
    }
    double wait = moves_ == 1 ? repeat_delay : (per_second > 0 ? 1.0 / per_second : repeat_delay);
    if (now - last_ < wait) return false;
    ++moves_;
    last_ = now;
    dir = now_dir;
    return true;
}

}  // namespace ltm::nav
