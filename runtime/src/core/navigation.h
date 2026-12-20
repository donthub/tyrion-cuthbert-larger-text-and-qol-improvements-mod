// Directional (gamepad/keyboard) navigation between selectables (FR-UI-51).
//
// Unity's automatic navigation searches every selectable in the scene, so a
// press can move the selection to something behind the open menu, off screen
// or scrolled out of view; with wrap-around it takes the selectable farthest
// away in the opposite direction, anywhere. The engine asks this module whether
// Unity's pick is acceptable and, if not, which one to take instead. Plain data
// only, so it is testable without the game.
#pragma once
#include <string>
#include <vector>

#include "ui.h"

namespace ltm::nav {

// UnityEngine.UI.Navigation.Mode
enum class Mode { None = 0, Horizontal = 1, Vertical = 2, Automatic = 3, Explicit = 4 };

// Direction of the press, in the canvas plane (y up).
enum class Dir { Left, Right, Up, Down };

struct Item {
    int id = 0;             // identity (instance id)
    int scope = 0;          // the menu it belongs to (nearest GraphicRaycaster); 0 = none
    Bounds rect;            // in the root canvas's space
    bool has_viewport = false;
    Bounds viewport;        // the clipping rect (RectMask2D/Mask) it sits in, same space
    int scroll = 0;         // the scroll view it belongs to; 0 = none
    Mode mode = Mode::Automatic;
    bool wrap = false;
    bool interactable = true;
};

// Whether navigation from `self` is Unity's automatic kind (the only kind the
// mod corrects; explicit links are the game's own choice).
bool corrects(const Item &self);

// Whether `target` is an acceptable destination when moving from `self`: in the
// same menu, interactable, on screen and not clipped away (unless both are in
// the same scroll view, so lists still scroll one entry at a time).
bool valid(const Item &self, const Item &target, const Bounds &screen);

// Unity's own choice (Selectable.FindSelectable), restricted to valid targets:
// the nearest one in the direction, else with wrap-around the farthest one in
// the opposite direction. Index into `items`, or -1 to stay where it is.
int pick(const Item &self, Dir dir, const std::vector<Item> &items, const Bounds &screen);

// The neighbour of entry `index` in a list of `count` entries, wrapping at the
// ends (the Save/Load slots); -1 when there is no other entry.
int step_wrapping(int index, int count, bool forward);

// Grid navigation with wrap-around (the evidence items): from entry `self`,
// the next entry in its row (left/right), or the entry in its column of the next
// row (up/down), wrapping from one end to the other. When the next row is too
// short to have an entry in that column, its last (rightmost) entry. Rows and
// columns are found from the entries' rects: same row when the vertical centres
// differ by at most half self's height, same column likewise by width. -1 when
// there is no other entry in the row (left/right) or no other row (up/down).
int grid_step(const std::vector<Bounds> &cells, int self, Dir dir);

// The controller shortcuts of the investigation screens (Start presses
// "Menus" on the toolbar, B presses "Back" on Talk): the index of the one
// option button named `wanted` (case, surrounding spaces and rich-text tags
// ignored), -1 when
// there is none or more than one.
int shortcut_target(const std::vector<std::string> &names, const std::string &wanted);

// The investigation choice keeps the option used last (FR-UI-51c): when the
// choice gets the focus back (after Examine, Talk, Move, Present or Menus),
// that option is selected again. For a few frames after the return the game's
// own default selection is overridden, as the game may select it late.
class OptionMemory {
  public:
    static const int kRestoreFrames = 6;
    // The game builds the choice anew on each return; its options get their
    // names a frame or so later. Until the selected option has a name, the
    // restore waits, for at most this many frames.
    static const int kSetupFrames = 60;
    // Once per Unity frame. `in_list`: the selection is in the choice;
    // `selected`: the selected option's name ("" when none); `shown`: the
    // names of the shown options. The index in `shown` to select, or -1.
    int frame(bool in_list, const std::string &selected, const std::vector<std::string> &shown);
    // Travel, loading or starting a game: the game's default again.
    void forget();
    const std::string &remembered() const { return remembered_; }

  private:
    std::string remembered_;
    bool was_in_list_ = false;
    int restore_ = 0;  // frames of the restore window left
    int setup_ = 0;    // frames waited for the options' names
};

// The evidence menu closed with Cancel (FR-UI-51c): on a prompt the game
// doesn't build anew (the courtroom's lone "Present"), the game leaves nothing
// selected. Once per Unity frame: `in_menu`, the selection is in the evidence
// menu; `cancel`, Cancel (B, Esc) is down this frame; `nothing_selected`, there
// is no selection. True while what was selected before the menu opened should
// be selected again: after Cancel in the menu, the selection left it to
// nothing, and nothing has been selected since. Leaving the menu otherwise
// (presenting) never is.
class MenuReturn {
  public:
    // At most this many frames from Cancel to the menu losing the selection:
    // the menu keeps it during its closing animation.
    static const int kCancelFrames = 240;
    // The restore is due for at most this many frames after leaving the menu.
    static const int kReturnFrames = 30;
    bool frame(bool in_menu, bool cancel, bool nothing_selected);
    // The selection moved within the menu: a Cancel before closed something
    // inside it (a picture), not the menu.
    void moved();
    void forget();

  private:
    int since_cancel_ = -1;  // frames since Cancel in the menu; -1 = none
    int window_ = 0;         // frames of the restore window left
    bool was_in_menu_ = false;
};

// After saving, the saved slot is selected rather than its Save/Load/Delete
// buttons, as Cancel does (FR-UI-51e). Armed when a save is written; once per
// Unity frame, `at` says where the selection is. A popup (the save's prompt) or
// no shown selection keeps it waiting; one of a slot's own buttons makes the
// slot due (true, once); anywhere else ends it.
class SaveReturn {
  public:
    // Waits at most this many frames for the popup to close.
    static const int kFrames = 3600;
    enum class At { Nothing, Popup, Slot, SlotButton, Other };
    void saved() { left_ = kFrames; }
    bool armed() const { return left_ > 0; }
    bool frame(At at);

  private:
    int left_ = 0;  // frames left to wait
};

// The right stick moves the selection like the left stick (FR-UI-51d).
// A raw XInput thumb axis (-32768..32767) as an axis value in [-1, 1]: 0 inside
// the dead zone, rising from 0 at its edge to 1 at full tilt.
float stick_axis(int raw, int deadzone);

// Turns the right stick, sampled once per frame, into moves of the selection,
// timed as the game's input module times the left stick: a move at once when
// the stick is pushed (or turned to another direction), then, while it is held,
// the next one after `repeat_delay` seconds and the others `1 / per_second`
// apart. The axis the stick is pushed furthest along gives the direction (y up).
// Pushed at kPress, released below kRelease, so a stick resting near the
// threshold doesn't move the selection again and again.
class StickRepeat {
  public:
    static constexpr float kPress = 0.5f;
    static constexpr float kRelease = 0.35f;
    // True, with `dir` set, when a move is due at time `now` (seconds).
    bool frame(float x, float y, double now, float repeat_delay, float per_second, Dir &dir);

  private:
    bool held_ = false;
    Dir dir_ = Dir::Up;
    int moves_ = 0;      // moves since the push
    double last_ = 0.0;  // time of the last move
};

}  // namespace ltm::nav
