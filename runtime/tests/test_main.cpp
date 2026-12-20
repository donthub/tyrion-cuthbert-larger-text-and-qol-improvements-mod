// Unit tests for the runtime core. No game files needed.
#include <cmath>
#include <cstdio>
#include <functional>
#include <set>
#include <string>
#include <vector>

#include "../src/core/config.h"
#include "../src/core/framework.h"
#include "../src/core/layout.h"
#include "../src/core/mod_settings.h"
#include "../src/core/psych.h"
#include "../src/core/skip.h"
#include "../src/core/navigation.h"
#include "fake_ui.h"

using namespace ltm;
using namespace ltm::test;

// --- minimal test harness ----------------------------------------------------

static int g_failures = 0, g_checks = 0;
static std::vector<std::pair<const char *, std::function<void()>>> &tests() {
    static std::vector<std::pair<const char *, std::function<void()>>> t;
    return t;
}
struct Register {
    Register(const char *n, std::function<void()> f) { tests().emplace_back(n, std::move(f)); }
};
#define TEST(name)                                  \
    static void name();                             \
    static Register reg_##name(#name, name);        \
    static void name()
#define CHECK(cond)                                                                      \
    do {                                                                                 \
        ++g_checks;                                                                      \
        if (!(cond)) {                                                                   \
            ++g_failures;                                                                \
            std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                \
        }                                                                                \
    } while (0)
#define CHECK_NEAR(a, b) CHECK(std::fabs(static_cast<double>(a) - static_cast<double>(b)) < 0.01)

struct MemLog : Log {
    std::vector<std::string> lines;
    void write(Level, const std::string &m) override { lines.push_back(m); }
    bool has(const std::string &s) const {
        for (auto &l : lines)
            if (l.find(s) != std::string::npos) return true;
        return false;
    }
    int count(const std::string &s) const {
        int n = 0;
        for (auto &l : lines)
            if (l.find(s) != std::string::npos) ++n;
        return n;
    }
};

static RectData R(Vec2 amin, Vec2 amax, Vec2 pos, Vec2 size, Vec2 pivot) { return RectData{amin, amax, pos, size, pivot}; }

// --- stand-in prefabs, with the values of the verified game build -------------

static void tmp(FakeUi &ui, Node *n, double size, bool autosize, double mn, double mx) {
    auto &c = n->comps[Comp::Tmp];
    c[Prop::TmpFontSize] = size;
    c[Prop::TmpAutoSize] = autosize;
    c[Prop::TmpFontSizeMin] = mn;
    c[Prop::TmpFontSizeMax] = mx;
    c[Prop::TmpCharacterSpacing] = 4;
    (void)ui;
}

enum class Box { Dialogue, Narrator, Testimony };

static Node *make_box(FakeUi &ui, Box kind) {
    Node *root = ui.node(kind == Box::Narrator ? "Narrator Box Variant(Clone)" : kind == Box::Testimony ? "Testimony GUI" : "Dialogue Box(Clone)");
    root->comps[Comp::DialogueBox];
    if (kind == Box::Testimony) root->comps[Comp::TestimonyPrompt];
    Node *c = ui.path(root, "Container");
    c->comps[Comp::RawImage][Prop::GraphicAlpha] = 1;
    c->rect = kind == Box::Narrator ? R({0, 0}, {1, 0}, {0, 50}, {0, 240}, {0.5f, 0})
                                    : R({0.5f, 0}, {0.5f, 0}, {0, 50}, {1554, 240}, {0.5f, 0});
    Node *info = ui.path(root, "Container/Character Info");
    info->rect = R({0, 1}, {1, 1}, {267.1f, -40}, {-704.2f, 25.5f}, {0.5f, 1});
    for (const char *l : {"Occupation", "Age", "Arcane Art"}) {
        Node *n = ui.path(info, l);
        n->rect = R({0, 1}, {0, 1}, {382, -12.75f}, {0, 25.5f}, {0.5f, 0.5f});
        tmp(ui, n, 20, false, 18, 72);
    }
    Node *np = ui.path(root, "Container/Nameplate");
    np->rect = R({0, 1}, {0, 1}, {176, 0}, {358.4f, 57.1f}, {0, 1});
    tmp(ui, ui.path(np, "Text"), 36, true, 18, 42);
    Node *d = ui.path(root, "Container/Dialogue");
    d->rect = R({0, 0.5f}, {1, 0.5f}, {185, -10}, {-370, 70}, {0, 0.5f});
    d->comps[Comp::Stm][Prop::StmSize] = 26;
    d->comps[Comp::Stm][Prop::StmCharacterSpacing] = 0.025;
    Node *b = ui.path(root, "Container/Buttons");
    b->rect = R({0, 0}, {1, 0}, {362.5f, 22.5f}, {-1025, 70}, {0.5f, 0.5f});
    if (kind == Box::Testimony) {
        for (const char *s : {"Press", "Present"}) {
            Node *p = ui.path(root, std::string("Container/") + s);
            p->comps[Comp::Button];
            p->comps[Comp::AspectFitter][Prop::AspectMode] = 2;
            p->comps[Comp::AspectFitter][Prop::Enabled] = 1;
            p->rect = R({0, 1}, {0, 1}, {0, 40}, {0, 292}, {0.33f, 0});
        }
        Node *l = ui.path(root, "Container/Left");
        l->comps[Comp::Button];
        l->rect = R({0, 0}, {0, 1}, {-60, 0}, {180, -20}, {0.5f, 0.5f});
        l->scale = {-1, 1};
        Node *r = ui.path(root, "Container/Right");
        r->comps[Comp::Button];
        r->rect = R({1, 0}, {1, 1}, {60, 0}, {180, -20}, {0.5f, 0.5f});
    }
    return root;
}

static Node *make_image(FakeUi &ui) {
    Node *root = ui.node("Image Display(Clone)");
    root->comps[Comp::ImageDisplay];
    Node *img = ui.path(root, "Image");
    img->rect = R({0, 0}, {1, 1}, {0, 125}, {0, -350}, {0.5f, 0.5f});
    img->comps[Comp::AspectFitter][Prop::AspectMode] = 2;
    img->comps[Comp::AspectFitter][Prop::Enabled] = 1;
    return root;
}

static Node *make_psych(FakeUi &ui) {
    Node *root = ui.node("Psychological Profile(Clone)");
    root->comps[Comp::PsychProfileGUI];
    root->comps[Comp::VLayout][Prop::LgSpacing] = 22;
    root->comps[Comp::SizeFitter][Prop::FitVertical] = 1;
    Node *header = ui.path(root, "Header");
    header->comps[Comp::Tmp][Prop::TmpFontSize] = 31.5;
    header->comps[Comp::Tmp][Prop::TmpAutoSize] = 1;
    header->comps[Comp::Tmp][Prop::TmpFontSizeMin] = 18;
    header->comps[Comp::Tmp][Prop::TmpFontSizeMax] = 32;
    Node *text = ui.path(root, "Text (TMP)");
    text->comps[Comp::Tmp][Prop::TmpFontSize] = 20;
    text->comps[Comp::Tmp][Prop::TmpAutoSize] = 0;
    text->comps[Comp::Tmp][Prop::TmpFontSizeMin] = 18;
    text->comps[Comp::Tmp][Prop::TmpFontSizeMax] = 72;
    text->comps[Comp::SizeFitter][Prop::FitVertical] = 2;
    return root;
}

static Node *make_log(FakeUi &ui) {
    Node *root = ui.node("Text Log(Clone)");
    root->comps[Comp::TextLogGUI];
    ui.path(root, "Scroll View")->rect = R({0.125f, 0.165f}, {0.875f, 0.835f}, {0, 0}, {0, 0}, {0.5f, 0.5f});
    Node *content = ui.path(root, "Scroll View/Viewport/Content");
    content->comps[Comp::VLayout][Prop::LgSpacing] = 25;
    Node *entry = ui.path(content, "Text Entry");
    entry->comps[Comp::VLayout][Prop::LgSpacing] = 15;
    entry->active = false;
    for (const char *l : {"Char Name", "Text", "Text 2", "Large Text"}) {
        Node *n = ui.path(entry, l);
        n->comps[Comp::SizeFitter][Prop::FitVertical] = 2;
        n->rect = R({0, 1}, {0, 1}, {714, 0}, {1428, 40}, {0.5f, 1});
        if (std::string(l) == "Text" || std::string(l) == "Text 2") {
            n->comps[Comp::Stm][Prop::StmSize] = 25;
            n->comps[Comp::Stm][Prop::StmCharacterSpacing] = 0.2;
        } else {
            tmp(ui, n, std::string(l) == "Char Name" ? 36 : 56, false, 18, 72);
        }
    }
    ui.path(content, "Divider");
    return root;
}

static Node *make_menu(FakeUi &ui) {
    Node *root = ui.node("Item Menu(Clone)");
    root->comps[Comp::ItemMenu];
    Node *base = ui.path(root, "Container/Right/Container");
    base->rect = R({0, 0}, {1, 1}, {0, 0}, {0, 0}, {0.5f, 0.5f});
    Node *top = ui.path(base, "Top");
    top->comps[Comp::HLayout][Prop::LgSpacing] = 10;
    top->comps[Comp::HLayout][Prop::LgExpandWidth] = 1;
    top->rect = R({0, 0.66f}, {1, 1}, {0, 0}, {0, 0}, {0.5f, 0.5f});
    Node *icon = ui.path(top, "Icon");
    icon->comps[Comp::AspectFitter][Prop::AspectMode] = 2;
    icon->rect = R({0, 0}, {0, 0}, {0, 0}, {170, 0}, {0, 0.5f});
    Node *info = ui.path(top, "Item Info");
    info->rect = R({0, 0}, {0, 0}, {0, 0}, {471.6f, 170}, {0.5f, 0.5f});  // as the row lays it out
    Node *name = ui.path(info, "Item Name");
    name->rect = R({0, 1}, {1, 1}, {0, 15}, {0, 65}, {0.5f, 1});
    tmp(ui, name, 47, true, 18, 47);
    Node *fields = ui.path(info, "Fields");
    fields->rect = R({0, 1}, {1, 1}, {0, -90}, {0, 80}, {0.5f, 1});
    fields->comps[Comp::VLayout][Prop::LgSpacing] = 0;
    for (const char *row : {"Item Field", "Item Field (1)"}) {
        Node *r = ui.path(fields, row);
        r->rect.sizeDelta.y = 40;
        tmp(ui, ui.path(r, "Item Field Names"), 30, true, 18, 30);
        tmp(ui, ui.path(r, "Item Field Values"), 30, true, 18, 30);
    }
    Node *view = ui.path(info, "View Button");
    view->comps[Comp::Button];
    view->rect = R({0, 0}, {0, 0}, {100, 25}, {200, 50}, {0.5f, 0.5f});
    Node *desc = ui.path(base, "Description");
    desc->rect = R({0, 0}, {1, 0.66f}, {0, -12.5f}, {0, -25}, {0.5f, 0.5f});
    tmp(ui, desc, 24, true, 18, 24);
    return root;
}

static Node *make_popup(FakeUi &ui) {
    Node *root = ui.node("Add Item Popup(Clone)");
    root->comps[Comp::AddItemDisplay];
    Node *w = ui.path(root, "Window");
    w->rect = R({0.165f, 0.825f}, {0.835f, 0.825f}, {2000, 0}, {0, 0}, {0.5f, 1});
    w->comps[Comp::VLayout][Prop::LgSpacing] = 25;
    w->comps[Comp::VLayout][Prop::LgControlHeight] = 0;
    w->comps[Comp::SizeFitter][Prop::FitVertical] = 1;
    Node *h = ui.path(w, "Header");
    h->rect = R({0, 1}, {1, 1}, {-25, 0}, {-50, 100}, {0.5f, 0});
    tmp(ui, h, 71.21, false, 18, 72);
    Node *top = ui.path(w, "Top");
    top->rect = R({0, 0}, {0, 0}, {0, 0}, {0, 270}, {0.5f, 1});
    ui.path(top, "Icon")->rect = R({0, 1}, {0, 1}, {0, 0}, {270, 270}, {0, 1});
    Node *info = ui.path(top, "Item Info");
    info->rect = R({0, 0}, {1, 1}, {150, 0}, {-300, 0}, {0.5f, 1});
    Node *name = ui.path(info, "Item Name");
    name->rect = R({0, 1}, {1, 1}, {0, 0}, {0, 50}, {0.5f, 1});
    tmp(ui, name, 47, true, 18, 47);
    Node *fields = ui.path(info, "Item Fields");
    fields->rect = R({0, 1}, {1, 1}, {0, -60}, {0, 135}, {0.5f, 1});
    fields->comps[Comp::VLayout][Prop::LgSpacing] = 0;
    for (const char *row : {"Item Field", "Item Field (1)", "Item Field (2)"}) {
        Node *r = ui.path(fields, row);
        r->rect.sizeDelta.y = 45;
        tmp(ui, ui.path(r, "Item Field Names"), 30, true, 18, 30);
        tmp(ui, ui.path(r, "Item Field Values"), 30, true, 18, 30);
    }
    Node *desc = ui.path(w, "Description");
    desc->rect = R({0, 1}, {0, 1}, {643, -345}, {1186, 0}, {0.5f, 0.5f});
    tmp(ui, desc, 24, false, 12, 28);
    desc->comps[Comp::SizeFitter][Prop::FitVertical] = 2;
    desc->comps[Comp::SizeFitter][Prop::Enabled] = 1;
    return root;
}

static Settings settings(double scale = 1.5, double opacity = 0.99) {
    Settings s;
    s.scale = scale;
    s.opacity = opacity;
    return s;
}

// Snapshot of every node's rect and properties, to detect any change.
static std::string snapshot(Node *n) {
    std::string out = n->name + ":" + std::to_string(n->active);
    const RectData &r = n->rect;
    for (float v : {r.anchorMin.x, r.anchorMin.y, r.anchorMax.x, r.anchorMax.y, r.anchoredPosition.x,
                    r.anchoredPosition.y, r.sizeDelta.x, r.sizeDelta.y, r.pivot.x, r.pivot.y})
        out += "," + std::to_string(v);
    for (auto &c : n->comps)
        for (auto &p : c.second) out += "|" + std::to_string(static_cast<int>(p.second * 1000));
    out += n->linked ? "L" : "";
    out += "{";
    for (Node *ch : n->children) out += snapshot(ch) + ";";
    return out + "}";
}

// --- config -------------------------------------------------------------------

TEST(config_defaults_when_empty) {
    ConfigResult r = parse_config("");
    CHECK(r.settings.enabled);
    CHECK_NEAR(r.settings.scale, 1.5);
    CHECK_NEAR(r.settings.opacity, 0.99);
    for (const char *k : kFeatureKeys) CHECK(r.settings.feature(k));
    CHECK(r.warnings.size() == 2);  // scale and opacity missing
}

TEST(config_valid_values) {
    ConfigResult r = parse_config(
        "\xEF\xBB\xBF; comment\n[general]\nenabled = no\nscale = 1.3  ; inline\nopacity=0\n"
        "[features]\nText_Log = off\nstory_images = 1\n[other]\nfoo = bar\n");
    CHECK(!r.settings.enabled);
    CHECK_NEAR(r.settings.scale, 1.3);
    CHECK_NEAR(r.settings.opacity, 0.0);
    CHECK(!r.settings.feature("text_log"));
    CHECK(r.settings.feature("sizing"));  // story_images: a key of earlier versions, part of sizing
    CHECK(r.warnings.empty());
}

TEST(config_legacy_feature_keys) {
    // Keys of earlier versions: a group is on only if all of its keys in the file are true.
    ConfigResult r = parse_config(
        "[features]\ndialogue_box = true\nstory_images = false\nskip_seen = no\ntext_log = true\n"
        "gamepad_navigation = true\nevidence_buttons = true\nsave_menu = true\nselection_border = 0\n");
    CHECK(!r.settings.feature("sizing"));
    CHECK(!r.settings.feature("text_log"));
    CHECK(r.settings.feature("navigation"));
    CHECK(!r.settings.feature("visibility"));
    CHECK(r.settings.feature("pause_when_unfocused"));
    CHECK(r.warnings.size() == 2);  // scale and opacity missing
    CHECK(r.feature_keys_seen.count("skip_seen") && r.feature_keys_seen.count("text_log"));
    CHECK(!r.feature_keys_seen.count("sizing"));
    // A group key and a legacy key: both count; a repeated key keeps its last value.
    ConfigResult both = parse_config("[features]\nsizing = true\ncross_examination = false\n");
    CHECK(!both.settings.feature("sizing"));
    ConfigResult again = parse_config("[features]\nsizing = false\nsizing = true\n");
    CHECK(again.settings.feature("sizing"));
    // An invalid legacy value is ignored, with a warning.
    ConfigResult bad = parse_config("[general]\nscale = 1.5\nopacity = 1\n[features]\nsave_menu = maybe\n");
    CHECK(bad.settings.feature("visibility"));
    CHECK(bad.warnings.size() == 1);
}

TEST(config_out_of_range_and_malformed) {
    ConfigResult r = parse_config("[general]\nscale = 2.5\nopacity = abc\nenabled = maybe\n[features]\ndialogue_box = perhaps\nbroken line\n[unterminated\n");
    CHECK_NEAR(r.settings.scale, 1.5);
    CHECK_NEAR(r.settings.opacity, 0.99);
    CHECK(r.settings.enabled);
    CHECK(r.settings.feature("sizing"));
    CHECK(r.warnings.size() == 6);
    ConfigResult limits = parse_config("[general]\nscale = 1.1\nopacity = 1\n");
    CHECK_NEAR(limits.settings.scale, 1.1);
    CHECK_NEAR(limits.settings.opacity, 1.0);
    ConfigResult nan = parse_config("[general]\nscale = nan\nopacity = inf\n");
    CHECK_NEAR(nan.settings.scale, 1.5);
    CHECK_NEAR(nan.settings.opacity, 0.99);
    ConfigResult comma = parse_config("[general]\nscale = 1,2\nopacity = 0.5\n");
    CHECK_NEAR(comma.settings.scale, 1.2);
}

TEST(config_unknown_keys_ignored) {
    ConfigResult r = parse_config("[general]\nscale = 2\nopacity = 0.8\nfuture_option = 7\n[features]\nnew_feature = false\n");
    CHECK(r.warnings.empty());
    CHECK_NEAR(r.settings.scale, 2.0);
}

// --- layout -------------------------------------------------------------------

TEST(layout_dialogue_heights_at_several_scales) {
    layout::DialoguePanel p;
    CHECK_NEAR(layout::dialogue_text_height(p, 1.1), 90);
    CHECK_NEAR(layout::dialogue_panel_height(p, 1.1), 288);
    CHECK_NEAR(layout::dialogue_text_height(p, 1.3), 120);
    CHECK_NEAR(layout::dialogue_panel_height(p, 1.3), 334);
    CHECK_NEAR(layout::dialogue_text_height(p, 1.5), 160);
    CHECK_NEAR(layout::dialogue_panel_height(p, 1.5), 390);
    CHECK_NEAR(layout::dialogue_text_height(p, 2.0), 280);
    CHECK_NEAR(layout::dialogue_panel_height(p, 2.0), 580);  // the info-row minimum wins
    for (double s : {1.1, 1.3, 1.5, 1.7, 2.0}) {
        // Height grows at least with the extra wrapping (scale squared).
        CHECK(layout::dialogue_text_height(p, s) >= p.text_height * s * s - 0.01);
        CHECK(layout::dialogue_panel_height(p, s) >= p.panel_height);
    }
}

TEST(layout_margins_keep_proportions) {
    RectData child = R({0, 0.5f}, {1, 0.5f}, {185, -10}, {-370, 70}, {0, 0.5f});
    RectData r = layout::stretch_horizontally(child, 1554);
    CHECK_NEAR(r.anchorMin.x, 185.0 / 1554);
    CHECK_NEAR(r.anchorMax.x, 1 - 185.0 / 1554);
    CHECK_NEAR(r.sizeDelta.x, 0);
    CHECK_NEAR(r.anchoredPosition.x, 0);
    CHECK_NEAR(r.anchoredPosition.y, -10);
    RectData point = R({0, 1}, {0, 1}, {176, 0}, {358.4f, 57.1f}, {0, 1});
    RectData q = layout::stretch_horizontally(point, 1554);
    CHECK_NEAR(q.anchorMin.x, 176.0 / 1554);
    CHECK_NEAR(q.anchorMax.x, (176.0 + 358.4) / 1554);
}

TEST(layout_image_clearance) {
    RectData img = R({0, 0}, {1, 1}, {0, 125}, {0, -350}, {0.5f, 0.5f});
    CHECK_NEAR(layout::image_bottom(img), 300);
    for (double s : {1.1, 1.5, 2.0}) {
        float top = layout::dialogue_panel_top(layout::DialoguePanel{}, s);
        RectData r = layout::clear_image_above(img, top);
        CHECK(layout::image_bottom(r) >= top + layout::kImageGap - 0.01);
        CHECK_NEAR(-r.anchoredPosition.y - r.sizeDelta.y / 2, 50);  // top margin unchanged
    }
    RectData low = layout::clear_image_above(img, 100);
    CHECK_NEAR(low.sizeDelta.y, -350);  // nothing to clear
}

TEST(layout_text_sizes) {
    layout::TmpSize auto_size{36, 18, 42, true};
    layout::TmpSize s = layout::scale_tmp(auto_size, 1.5, false);
    CHECK_NEAR(s.font_size, 63);
    CHECK_NEAR(s.max, 63);
    CHECK_NEAR(s.min, 27);
    layout::TmpSize k = layout::scale_tmp(auto_size, 1.5, true);
    CHECK_NEAR(k.min, 18);
    layout::TmpSize h = layout::scale_heading(layout::TmpSize{71.21f, 18, 72, false}, 2.0);
    CHECK(h.auto_size);
    CHECK_NEAR(h.min, 71.21);
    CHECK_NEAR(h.max, 142.42);
    CHECK_NEAR(layout::heading_height(100, 1.5, 0.825f), 150);
    CHECK_NEAR(layout::heading_height(100, 2.0, 0.825f), 175);
}

TEST(layout_shrink_to_fit) {
    layout::TmpSize fixed{20, 18, 72, false};
    CHECK_NEAR(layout::fit_floor(fixed), 20);  // never below the original size
    layout::TmpSize f = layout::fit_tmp(fixed, 1.5);
    CHECK(f.auto_size);
    CHECK_NEAR(f.font_size, 30);
    CHECK_NEAR(f.max, 30);
    CHECK_NEAR(f.min, 20);
    layout::TmpSize autos{36, 18, 42, true};
    CHECK_NEAR(layout::fit_floor(autos), 18);  // the game's own lower bound
    CHECK_NEAR(layout::fit_tmp(autos, 2.0).max, 84);
    CHECK_NEAR(layout::fit_tmp(autos, 2.0).min, 18);

    int calls = 0;
    auto fits_below = [&](float limit) {
        return [&calls, limit](float s) { ++calls; return s <= limit; };
    };
    CHECK_NEAR(layout::largest_fitting(36, 18, fits_below(40)), 36);  // fits: unchanged
    CHECK(calls == 1);
    float r = layout::largest_fitting(36, 18, fits_below(20.3f));
    CHECK(r <= 20.3f && r > 20.3f - 0.5f);
    CHECK_NEAR(layout::largest_fitting(36, 18, fits_below(10)), 18);  // floor
    CHECK_NEAR(layout::largest_fitting(18, 18, fits_below(10)), 18);

    // Top pivot at 82.5 % of the screen: grows down to the bottom margin.
    CHECK_NEAR(layout::max_panel_height(0.825f, 0, 1), 891 - 14);
    // Bottom pivot: grows up to the top margin.
    CHECK_NEAR(layout::max_panel_height(0, 50, 0), 1080 - 14 - 50);
    // Centre pivot: limited by the nearer edge.
    CHECK_NEAR(layout::max_panel_height(0.5f, 300, 0.5f), 2 * (1080 - 14 - 840));
}

// --- framework ----------------------------------------------------------------

TEST(dialogue_box_applies_once_and_never_compounds) {
    FakeUi ui;
    MemLog log;
    Runtime rt(settings(1.5, 0.8), log);
    Node *box = make_box(ui, Box::Dialogue);
    rt.on_instance(ui, Target::DialogueBox, box);
    Node *c = ui.path(box, "Container");
    CHECK_NEAR(c->rect.sizeDelta.y, 390);
    CHECK_NEAR(c->rect.anchorMin.x, 0.025);
    CHECK_NEAR(c->rect.anchorMax.x, 0.975);
    CHECK_NEAR(c->comps[Comp::RawImage][Prop::GraphicAlpha], 0.8);
    Node *d = ui.path(box, "Container/Dialogue");
    CHECK_NEAR(d->comps[Comp::Stm][Prop::StmSize], 39);
    CHECK_NEAR(d->comps[Comp::Stm][Prop::StmRememberReadPosition], 1);
    CHECK_NEAR(d->rect.sizeDelta.y, 160);
    CHECK_NEAR(ui.path(box, "Container/Nameplate/Text")->comps[Comp::Tmp][Prop::TmpFontSize], 63);
    CHECK_NEAR(ui.path(box, "Container/Buttons")->rect.anchoredPosition.y, 37.5);
    CHECK_NEAR(ui.path(box, "Container/Character Info/Age")->comps[Comp::Tmp][Prop::TmpFontSize], 30);
    // Long names and labels shrink to fit, down to the game's own sizes.
    CHECK_NEAR(ui.path(box, "Container/Nameplate/Text")->comps[Comp::Tmp][Prop::TmpFontSizeMin], 18);
    CHECK_NEAR(ui.path(box, "Container/Character Info/Age")->comps[Comp::Tmp][Prop::TmpAutoSize], 1);
    CHECK_NEAR(ui.path(box, "Container/Character Info/Age")->comps[Comp::Tmp][Prop::TmpFontSizeMin], 20);
    // Long dialogue lines shrink to fit the text area (Super Text Mesh best fit).
    CHECK_NEAR(d->comps[Comp::Stm][Prop::StmBestFit], 6);
    CHECK_NEAR(d->comps[Comp::Stm][Prop::StmUiLimit], 1);
    CHECK(log.has("FEATURE dialogue_text_fit applied"));
    CHECK(log.has("FEATURE dialogue_box applied"));
    CHECK(log.has("FEATURE text_log_line_restore applied"));

    std::string once = snapshot(box);
    rt.on_instance(ui, Target::DialogueBox, box);  // re-activation, same instance
    CHECK(snapshot(box) == once);

    // A copy of the modified object is a new instance: same result, no compounding.
    Node *copy = make_box(ui, Box::Dialogue);
    // Pretend it was cloned after modification.
    ui.path(copy, "Container")->rect = c->rect;
    ui.path(copy, "Container/Dialogue")->comps = d->comps;
    rt.on_instance(ui, Target::DialogueBox, copy);
    CHECK_NEAR(ui.path(copy, "Container")->rect.sizeDelta.y, 390);
    CHECK(log.count("FEATURE dialogue_box applied") == 1);
}

TEST(narrator_and_testimony_variants) {
    FakeUi ui;
    MemLog log;
    Runtime rt(settings(2.0), log);
    Node *nar = make_box(ui, Box::Narrator);
    rt.on_instance(ui, Target::DialogueBox, nar);
    CHECK(log.has("FEATURE narrator_box applied"));
    CHECK(!log.has("FEATURE dialogue_box applied"));
    CHECK_NEAR(ui.path(nar, "Container")->rect.anchorMin.x, 0);  // already full width
    CHECK_NEAR(ui.path(nar, "Container")->rect.sizeDelta.y, 580);

    Node *t = make_box(ui, Box::Testimony);
    Node *press = ui.path(t, "Container/Press");
    Node *left = ui.path(t, "Container/Left");
    rt.on_instance(ui, Target::DialogueBox, t);
    CHECK(log.has("FEATURE cross_examination applied"));
    CHECK(press->parent == t);
    CHECK_NEAR(press->rect.anchorMin.x, 0);
    CHECK_NEAR(press->rect.anchorMin.y, 1);
    CHECK(ui.path(t, "Present")->rect.anchorMin.x == 1.0f);
    CHECK_NEAR(left->rect.sizeDelta.y, 220);  // original height kept
    CHECK_NEAR(left->rect.sizeDelta.x, 180);
    CHECK_NEAR(left->rect.anchorMin.y, 1);
    CHECK_NEAR(left->scale.x, -1);  // still mirrored
    CHECK_NEAR(ui.path(t, "Container")->rect.anchorMin.x, 0.025);
}

TEST(mismatch_skips_only_that_feature_without_partial_changes) {
    FakeUi ui;
    MemLog log;
    Runtime rt(settings(), log);
    Node *box = make_box(ui, Box::Dialogue);
    ui.path(box, "Container/Nameplate")->name = "Renamed";
    std::string before = snapshot(box);
    rt.on_instance(ui, Target::DialogueBox, box);
    CHECK(log.has("FEATURE dialogue_box skipped: missing 'Container/Nameplate'"));
    // The line-restore and text-fit units still work; undo them to compare the rest.
    Node *d = ui.path(box, "Container/Dialogue");
    CHECK_NEAR(d->comps[Comp::Stm][Prop::StmRememberReadPosition], 1);
    CHECK_NEAR(d->comps[Comp::Stm][Prop::StmBestFit], 6);
    for (Prop p : {Prop::StmRememberReadPosition, Prop::StmBestFit, Prop::StmUiLimit}) d->comps[Comp::Stm].erase(p);
    CHECK(snapshot(box) == before);
    // The skipped feature stays off for the session.
    Node *good = make_box(ui, Box::Dialogue);
    rt.on_instance(ui, Target::DialogueBox, good);
    CHECK_NEAR(ui.path(good, "Container")->rect.sizeDelta.y, 240);
    // Other features are unaffected.
    Node *log_ui = make_log(ui);
    rt.on_instance(ui, Target::TextLog, log_ui);
    CHECK(log.has("FEATURE text_log applied"));
}

TEST(engine_error_rolls_back_and_disables_only_that_feature) {
    FakeUi ui;
    MemLog log;
    Runtime rt(settings(), log);
    Node *box = make_box(ui, Box::Dialogue);
    std::string before = snapshot(box);
    ui.fail_on = Prop::TmpFontSize;  // fails half-way through the dialogue box
    ui.fail_after = 0;
    rt.on_instance(ui, Target::DialogueBox, box);
    CHECK(log.has("FEATURE dialogue_box failed: injected failure"));
    ui.fail_on = Prop::Count;
    Node *d = ui.path(box, "Container/Dialogue");
    for (Prop p : {Prop::StmRememberReadPosition, Prop::StmBestFit, Prop::StmUiLimit}) d->comps[Comp::Stm].erase(p);
    CHECK(snapshot(box) == before);
    Node *img = make_image(ui);
    rt.on_instance(ui, Target::ImageDisplay, img);
    CHECK(log.has("FEATURE story_images applied"));
    // dialogue_box failed, so the panels keep their size and the image too.
    CHECK_NEAR(ui.path(img, "Image")->rect.sizeDelta.y, -350);
}

TEST(master_switch_off_changes_nothing) {
    FakeUi ui;
    MemLog log;
    Settings s = settings();
    s.enabled = false;
    Runtime rt(s, log);
    rt.report_disabled();
    std::vector<Node *> roots = {make_box(ui, Box::Dialogue), make_log(ui), make_menu(ui), make_popup(ui), make_image(ui)};
    std::vector<std::string> before;
    for (Node *r : roots) before.push_back(snapshot(r));
    rt.on_instance(ui, Target::DialogueBox, roots[0]);
    rt.on_instance(ui, Target::TextLog, roots[1]);
    rt.on_instance(ui, Target::ItemMenu, roots[2]);
    rt.on_instance(ui, Target::Notification, roots[3]);
    rt.on_instance(ui, Target::ImageDisplay, roots[4]);
    rt.on_frame(ui);
    for (size_t i = 0; i < roots.size(); ++i) CHECK(snapshot(roots[i]) == before[i]);
    CHECK(!rt.global_enabled("pause_when_unfocused"));
    CHECK(!rt.global_enabled("gamepad_navigation"));
    CHECK(log.has("FEATURE dialogue_box disabled"));
    CHECK(log.has("FEATURE gamepad_navigation disabled"));
}

TEST(feature_switch_off_changes_only_that_feature) {
    FakeUi ui;
    MemLog log;
    Settings s = settings();
    s.features["text_log"] = false;
    Runtime rt(s, log);
    Node *lg = make_log(ui);
    std::string before = snapshot(lg);
    rt.on_instance(ui, Target::TextLog, lg);
    CHECK(snapshot(lg) == before);
    // The line restore is a game fix: it stays with Text Log off.
    Node *box = make_box(ui, Box::Dialogue);
    rt.on_instance(ui, Target::DialogueBox, box);
    CHECK_NEAR(ui.path(box, "Container/Dialogue")->comps[Comp::Stm][Prop::StmRememberReadPosition], 1);
    CHECK_NEAR(ui.path(box, "Container")->rect.sizeDelta.y, 390);
    // Game Fixes off: the line restore is off, the rest of the box unchanged.
    MemLog fixes_log;
    Settings f = settings();
    f.features["game_fixes"] = false;
    Runtime fixes_rt(f, fixes_log);
    Node *plain = make_box(ui, Box::Dialogue);
    fixes_rt.on_instance(ui, Target::DialogueBox, plain);
    CHECK_NEAR(ui.path(plain, "Container/Dialogue")->comps[Comp::Stm][Prop::StmRememberReadPosition], 0);
    CHECK_NEAR(ui.path(plain, "Container")->rect.sizeDelta.y, 390);
}

TEST(dialogue_text_fit_variants) {
    FakeUi ui;
    MemLog log;
    Runtime rt(settings(), log);
    Node *nar = make_box(ui, Box::Narrator);
    rt.on_instance(ui, Target::DialogueBox, nar);
    CHECK_NEAR(ui.path(nar, "Container/Dialogue")->comps[Comp::Stm][Prop::StmBestFit], 6);
    // Sizing off: the testimony text is not touched either.
    MemLog off_log;
    Settings s = settings();
    s.features["sizing"] = false;
    Runtime off_rt(s, off_log);
    off_rt.report_disabled();
    Node *t = make_box(ui, Box::Testimony);
    off_rt.on_instance(ui, Target::DialogueBox, t);
    CHECK_NEAR(ui.path(t, "Container/Dialogue")->comps[Comp::Stm][Prop::StmBestFit], 0);
    CHECK(off_log.has("FEATURE cross_examination_text_fit disabled"));
    CHECK(off_log.has("FEATURE cross_examination disabled"));

    // A game that already fits or pages its text: only the fitting is skipped.
    FakeUi ui2;
    MemLog log2;
    Runtime rt2(settings(), log2);
    Node *box = make_box(ui2, Box::Dialogue);
    ui2.path(box, "Container/Dialogue")->comps[Comp::Stm][Prop::StmVerticalLimitMode] = 3;
    rt2.on_instance(ui2, Target::DialogueBox, box);
    CHECK(log2.has("FEATURE dialogue_text_fit skipped: dialogue text uses a vertical limit mode"));
    CHECK(log2.has("FEATURE dialogue_box applied"));
    CHECK_NEAR(ui2.path(box, "Container/Dialogue")->comps[Comp::Stm][Prop::StmBestFit], 0);
    CHECK_NEAR(ui2.path(box, "Container/Dialogue")->comps[Comp::Stm][Prop::StmUiLimit], 0);
    CHECK_NEAR(ui2.path(box, "Container")->rect.sizeDelta.y, 390);
}

TEST(story_image_clears_the_taller_panel) {
    FakeUi ui;
    MemLog log;
    Runtime rt(settings(2.0), log);
    rt.on_instance(ui, Target::DialogueBox, make_box(ui, Box::Dialogue));
    Node *img = make_image(ui);
    rt.on_instance(ui, Target::ImageDisplay, img);
    RectData r = ui.path(img, "Image")->rect;
    CHECK_NEAR(layout::image_bottom(r), 50 + 580 + 10);
    CHECK_NEAR(-r.anchoredPosition.y - r.sizeDelta.y / 2, 50);
}

TEST(psych_profile_description_grows_once) {
    FakeUi ui;
    MemLog log;
    Runtime rt(settings(1.5), log);
    Node *profile = make_psych(ui);
    rt.on_instance(ui, Target::PsychProfile, profile);
    CHECK(log.has("FEATURE psych_profile_text applied"));
    Node *text = ui.path(profile, "Text (TMP)");
    CHECK_NEAR(text->comps[Comp::Tmp][Prop::TmpFontSize], 30);
    CHECK_NEAR(text->comps[Comp::Tmp][Prop::TmpAutoSize], 0);
    CHECK_NEAR(text->comps[Comp::Tmp][Prop::TmpFontSizeMin], 18);
    // Only the description: the header keeps the game's size.
    CHECK_NEAR(ui.path(profile, "Header")->comps[Comp::Tmp][Prop::TmpFontSize], 31.5);
    // Announced again (Start, then SetText): never compounds.
    rt.on_instance(ui, Target::PsychProfile, profile);
    CHECK_NEAR(text->comps[Comp::Tmp][Prop::TmpFontSize], 30);
    // A copy of an enlarged profile is left as it is.
    Node *copy = make_psych(ui);
    ui.path(copy, "Text (TMP)")->comps[Comp::Tmp][Prop::TmpFontSize] = 30;
    rt.on_instance(ui, Target::PsychProfile, copy);
    CHECK_NEAR(ui.path(copy, "Text (TMP)")->comps[Comp::Tmp][Prop::TmpFontSize], 30);
    // The next profile gets the same size.
    Node *next = make_psych(ui);
    rt.on_instance(ui, Target::PsychProfile, next);
    CHECK_NEAR(ui.path(next, "Text (TMP)")->comps[Comp::Tmp][Prop::TmpFontSize], 30);
}

TEST(psych_profile_with_a_fixed_height_is_skipped) {
    FakeUi ui;
    MemLog log;
    Runtime rt(settings(2.0), log);
    Node *profile = make_psych(ui);
    ui.path(profile, "Text (TMP)")->comps[Comp::SizeFitter][Prop::FitVertical] = 0;
    std::string before = snapshot(profile);
    rt.on_instance(ui, Target::PsychProfile, profile);
    CHECK(log.has("FEATURE psych_profile_text skipped: profile description has a fixed height"));
    CHECK(snapshot(profile) == before);

    FakeUi ui2;
    MemLog log2;
    Runtime rt2(settings(2.0), log2);
    Node *renamed = make_psych(ui2);
    ui2.path(renamed, "Text (TMP)")->name = "Description";
    std::string before2 = snapshot(renamed);
    rt2.on_instance(ui2, Target::PsychProfile, renamed);
    CHECK(log2.has("FEATURE psych_profile_text skipped: missing 'Text (TMP)'"));
    CHECK(snapshot(renamed) == before2);
}

TEST(text_log_entries) {
    FakeUi ui;
    MemLog log;
    Runtime rt(settings(1.5), log);
    Node *lg = make_log(ui);
    rt.on_instance(ui, Target::TextLog, lg);
    Node *entry = ui.path(lg, "Scroll View/Viewport/Content/Text Entry");
    CHECK_NEAR(ui.path(entry, "Char Name")->comps[Comp::Tmp][Prop::TmpFontSize], 54);
    CHECK_NEAR(ui.path(entry, "Char Name")->comps[Comp::Tmp][Prop::TmpCharacterSpacing], 0);
    CHECK_NEAR(ui.path(entry, "Text 2")->comps[Comp::Stm][Prop::StmSize], 37.5);
    CHECK_NEAR(ui.path(entry, "Text 2")->comps[Comp::Stm][Prop::StmCharacterSpacing], 0);
    CHECK_NEAR(ui.path(entry, "Text")->rect.sizeDelta.y, 60);
    CHECK_NEAR(entry->comps[Comp::VLayout][Prop::LgSpacing], 22.5);
    CHECK_NEAR(ui.path(lg, "Scroll View/Viewport/Content")->comps[Comp::VLayout][Prop::LgSpacing], 37.5);
    CHECK_NEAR(ui.path(lg, "Scroll View")->rect.anchorMin.x, 0.075);
}

TEST(text_log_requires_preferred_height_fitting) {
    FakeUi ui;
    MemLog log;
    Runtime rt(settings(), log);
    Node *lg = make_log(ui);
    ui.path(lg, "Scroll View/Viewport/Content/Text Entry/Text")->comps[Comp::SizeFitter][Prop::FitVertical] = 0;
    std::string before = snapshot(lg);
    rt.on_instance(ui, Target::TextLog, lg);
    CHECK(log.has("FEATURE text_log skipped"));
    CHECK(snapshot(lg) == before);
}

TEST(evidence_menu_layout_and_overflow) {
    FakeUi ui;
    MemLog log;
    Runtime rt(settings(1.5), log);
    Node *menu = make_menu(ui);
    // FR-UI-27a: the container draws the panel background; the picture sits
    // 20 units inside its right edge, so that is the picture's padding.
    Node *panel = ui.path(menu, "Container/Right/Container");
    panel->comps[Comp::Graphic];
    ui.bounds[panel] = {0, 0, 1000, 500};
    ui.bounds[ui.path(panel, "Top/Icon")] = {810, 310, 980, 480};
    rt.on_instance(ui, Target::ItemMenu, menu);
    CHECK(log.has("FEATURE evidence_menu applied"));
    Node *base = ui.path(menu, "Container/Right/Container");
    Node *info = ui.path(base, "Top/Item Info");
    Node *head = ui.path(info, "Description");
    CHECK(head->parent == info);
    CHECK_NEAR(head->comps[Comp::Tmp][Prop::TmpFontSize], 36);
    CHECK_NEAR(head->comps[Comp::Tmp][Prop::TmpAutoSize], 0);
    CHECK_NEAR(head->comps[Comp::Tmp][Prop::TmpOverflowMode], kOverflowLinked);
    // The continuation and the measuring probe sit in the text column, after
    // the description; nothing else is added below the picture row.
    CHECK(ui.find(base, "LTM Evidence Lower") == nullptr);
    Node *cont = ui.path(info, "LTM Description Continuation");
    Node *probe = ui.path(info, "LTM Line Probe");
    CHECK(cont != nullptr && probe != nullptr);
    CHECK(cont == info->children.back());
    CHECK(head->linked == cont);
    CHECK_NEAR(cont->comps[Comp::Tmp][Prop::TmpFontSize], 36);
    CHECK_NEAR(cont->comps[Comp::Tmp][Prop::TmpOverflowMode], kOverflowOverflow);
    CHECK_NEAR(probe->comps[Comp::Tmp][Prop::GraphicAlpha], 0);
    CHECK_NEAR(probe->comps[Comp::Tmp][Prop::TmpOverflowMode], kOverflowOverflow);
    Node *fields = ui.path(info, "Fields");
    Node *view = ui.path(info, "View Button");
    CHECK(fields != nullptr && view != nullptr);
    Node *top = ui.path(base, "Top");
    CHECK(top->children.back()->name == "Icon");  // picture on the right

    // No overflow: the continuation is hidden.
    rt.on_frame(ui);
    CHECK(!cont->active);
    // Overflow: shown and sized to the rendered text.
    ui.overflowing.insert(head);
    ui.new_text(head);
    rt.on_frame(ui);
    CHECK(cont->active);
    CHECK_NEAR(cont->rect.sizeDelta.y, 40);
    // Rows take their preferred height (30 * 1.2).
    CHECK_NEAR(ui.path(fields, "Item Field")->rect.sizeDelta.y, 36);
    CHECK_NEAR(fields->rect.sizeDelta.y, 72);
    // Stacked below the name (bottom at -50) with gaps of 10: details at -60,
    // View (keeping its width and height) at -142, description at -202.
    CHECK_NEAR(fields->rect.anchorMin.y, 1);
    CHECK_NEAR(fields->rect.anchoredPosition.y, -60);
    CHECK_NEAR(view->rect.anchorMin.y, 1);
    CHECK_NEAR(view->rect.anchoredPosition.y, -142);
    CHECK_NEAR(view->rect.sizeDelta.x, 200);
    CHECK_NEAR(view->rect.sizeDelta.y, 50);
    CHECK_NEAR(head->rect.anchoredPosition.y, -202);
    // Item info fills the space left of the picture and its padding, which is
    // also the row's spacing (was 10).
    CHECK_NEAR(info->rect.sizeDelta.x, 1000 - 170 - 20);
    CHECK_NEAR(top->comps[Comp::HLayout][Prop::LgSpacing], 20);
    // FR-UI-22: with detail rows, no description line runs beside the
    // picture. Here the details already reach below the picture and its
    // padding (190), so the continuation starts right below them, at the full
    // row width (column + picture + padding).
    CHECK_NEAR(head->rect.sizeDelta.y, 0);
    CHECK_NEAR(cont->rect.anchorMin.y, 1);
    CHECK_NEAR(cont->rect.pivot.y, 1);
    CHECK_NEAR(cont->rect.anchoredPosition.y, -202);
    CHECK_NEAR(cont->rect.sizeDelta.x, 170 + 20);
    CHECK_NEAR(cont->rect.anchoredPosition.x, 0);
    CHECK_NEAR(cont->rect.pivot.x, 0);

    // One detail row: the View button ends at -156, beside the picture, but
    // the description still starts below the picture's padding, at -190.
    for (const char *label : {"Item Field Names", "Item Field Values"})
        ui.path(fields, std::string("Item Field (1)/") + label)->comps[Comp::Tmp][Prop::TmpFontSize] = 0;
    ui.new_text(head);
    rt.on_frame(ui);
    CHECK_NEAR(fields->rect.sizeDelta.y, 36);
    CHECK_NEAR(view->rect.anchoredPosition.y, -106);
    CHECK_NEAR(head->rect.anchoredPosition.y, -190);
    CHECK_NEAR(head->rect.sizeDelta.y, 0);
    CHECK_NEAR(cont->rect.anchoredPosition.y, -190);
    CHECK_NEAR(cont->rect.sizeDelta.x, 170 + 20);

    // No detail rows: they take no height, the View button moves up, and the
    // description starts below it, beside the picture.
    for (const char *label : {"Item Field Names", "Item Field Values"})
        ui.path(fields, std::string("Item Field/") + label)->comps[Comp::Tmp][Prop::TmpFontSize] = 0;
    ui.new_text(head);
    rt.on_frame(ui);
    CHECK_NEAR(fields->rect.sizeDelta.y, 0);
    CHECK_NEAR(view->rect.anchoredPosition.y, -60);
    CHECK_NEAR(head->rect.anchoredPosition.y, -120);
    // FR-UI-22/27a: 50 units are left beside the picture and 20 more beside
    // its bottom padding. Lines are 43.2 apart (fake: 1.2 * size), so two
    // lines start there; the head holds exactly those, and the continuation
    // starts on the next line of the same grid, below the padding.
    CHECK_NEAR(head->rect.sizeDelta.y, 43.2 + 43.2 + 0.5);
    CHECK_NEAR(cont->rect.anchoredPosition.y, -120 - 2 * 43.2);

    // FR-UI-0d: a long description shrinks so the text ends above where the
    // original description ended: 170 (picture row) + 330 (below it) = 500
    // from the column's top. With three lines beside the picture (70 units at
    // lines 1.2 * size apart, for sizes from about 19.3 to 28.9), and the
    // continuation's ten lines sized by their line boxes (not their smaller
    // ink, fake: size per line), that is
    // 120 + 3 * 1.2 * size + ceil(10 * 1.2 * size + 0.5) <= 500.5, so about
    // 24.29, below the enlarged 36 and above the game's own minimum of 18.
    cont->text_lines = 10;
    ui.new_text(head);
    rt.on_frame(ui);
    double fitted = head->comps[Comp::Tmp][Prop::TmpFontSize];
    CHECK(fitted <= 24.30 && fitted > 24.29 - 0.5);
    CHECK_NEAR(cont->comps[Comp::Tmp][Prop::TmpFontSize], fitted);  // same size in both parts
    CHECK_NEAR(probe->comps[Comp::Tmp][Prop::TmpFontSize], fitted);
    double cont_h = std::ceil(10 * 1.2 * fitted + 0.5);
    CHECK_NEAR(cont->rect.sizeDelta.y, cont_h);
    CHECK_NEAR(cont->rect.anchoredPosition.y, -120 - 3 * 1.2 * fitted);
    CHECK(120 + 3 * 1.2 * fitted + cont_h <= 500.5);
    // Far too long: never below the game's own minimum.
    cont->text_lines = 40;
    ui.new_text(head);
    rt.on_frame(ui);
    CHECK_NEAR(head->comps[Comp::Tmp][Prop::TmpFontSize], 18);
    // Short again: back to the enlarged size.
    cont->text_lines = 2;
    ui.new_text(head);
    rt.on_frame(ui);
    CHECK_NEAR(head->comps[Comp::Tmp][Prop::TmpFontSize], 36);

    // Re-opening the same menu doesn't apply again.
    std::string once = snapshot(menu);
    rt.on_instance(ui, Target::ItemMenu, menu);
    CHECK(snapshot(menu) == once);
    CHECK(ui.retained.count(menu) == 1);
}

TEST(evidence_notification_layout) {
    FakeUi ui;
    MemLog log;
    Runtime rt(settings(2.0), log);
    Node *p = make_popup(ui);
    // FR-UI-27a: the panel's padding: the picture sits 25 units inside its
    // right edge.
    Node *panel = ui.path(p, "Window");
    panel->comps[Comp::Graphic];
    ui.bounds[panel] = {0, 0, 1600, 1000};
    ui.bounds[ui.path(panel, "Top/Icon")] = {1305, 705, 1575, 975};
    rt.on_instance(ui, Target::Notification, p);
    CHECK(log.has("FEATURE evidence_notification applied"));
    Node *w = ui.path(p, "Window");
    CHECK_NEAR(w->rect.anchorMin.x, 0.075);
    CHECK_NEAR(w->comps[Comp::SizeFitter][Prop::FitVertical], 2);
    Node *h = ui.path(w, "Header");
    CHECK_NEAR(h->comps[Comp::Tmp][Prop::TmpAutoSize], 1);
    CHECK_NEAR(h->comps[Comp::Tmp][Prop::TmpFontSizeMin], 71.21);
    CHECK_NEAR(h->rect.sizeDelta.y, 175);
    Node *icon = ui.path(w, "Top/Icon");
    CHECK_NEAR(icon->rect.anchorMin.x, 1);
    CHECK_NEAR(icon->rect.sizeDelta.x, 270);
    // Order: Header, Top. FR-UI-33/34: the details stay beside the picture,
    // and the description, its continuation and the probe are in the text
    // column.
    CHECK(w->children.size() == 2);
    Node *head = ui.path(w, "Top/Item Info/Description");
    CHECK(head != nullptr);
    Node *cont = ui.path(w, "Top/Item Info/LTM Description Continuation");
    CHECK(cont != nullptr && cont == cont->parent->children.back());
    CHECK(head->linked == cont);
    CHECK(ui.path(w, "Top/Item Info/LTM Line Probe") != nullptr);
    CHECK_NEAR(head->comps[Comp::SizeFitter][Prop::Enabled], 0);
    CHECK_NEAR(head->comps[Comp::Tmp][Prop::TmpFontSize], 48);
    Node *fields = ui.path(w, "Top/Item Info/Item Fields");
    CHECK(fields != nullptr);
    CHECK_NEAR(ui.path(fields, "Item Field/Item Field Values")->comps[Comp::Tmp][Prop::TmpFontSize], 60);
    // Below the enlarged name (bottom at -100): three rows of 72 at -110, the
    // description at -336. The picture row grows from 270 to fit them.
    Node *top = ui.path(w, "Top");
    Node *info = ui.path(w, "Top/Item Info");
    rt.on_frame(ui);
    // FR-UI-27a: the text column ends the padding (25, was 30) left of the
    // picture.
    CHECK_NEAR(info->rect.sizeDelta.x, -(270 + 25));
    CHECK_NEAR(info->rect.anchoredPosition.x, -(270 + 25) / 2.0);
    CHECK_NEAR(fields->rect.anchorMin.y, 1);
    CHECK_NEAR(fields->rect.anchoredPosition.y, -110);
    CHECK_NEAR(fields->rect.sizeDelta.y, 216);
    CHECK_NEAR(head->rect.anchoredPosition.y, -336);
    CHECK_NEAR(top->rect.sizeDelta.y, 336);
    CHECK_NEAR(head->rect.sizeDelta.y, 0);  // no line beside the picture
    CHECK_NEAR(cont->rect.anchoredPosition.y, -336);
    CHECK_NEAR(cont->rect.sizeDelta.x, 270 + 25);  // across the picture and its padding
    // Empty rows take no height; hidden rows are skipped. With one detail
    // row left (ending at -182, beside the picture), the description starts
    // below the picture's padding, at -295. The picture row goes back to the
    // picture's height while there is no text below it.
    ui.path(fields, "Item Field (2)")->active = false;
    ui.path(fields, "Item Field (1)/Item Field Names")->comps[Comp::Tmp][Prop::TmpFontSize] = 0;
    ui.path(fields, "Item Field (1)/Item Field Values")->comps[Comp::Tmp][Prop::TmpFontSize] = 0;
    // The text stays the same: the recheck (every 30 frames) picks the rows up.
    rt.on_frame(ui);
    CHECK_NEAR(fields->rect.sizeDelta.y, 216);
    for (int i = 0; i < 29; ++i) rt.on_frame(ui);
    CHECK_NEAR(ui.path(fields, "Item Field (1)")->rect.sizeDelta.y, 0);
    CHECK_NEAR(fields->rect.sizeDelta.y, 72);
    CHECK_NEAR(head->rect.anchoredPosition.y, -295);
    CHECK_NEAR(head->rect.sizeDelta.y, 0);
    CHECK_NEAR(cont->rect.anchoredPosition.y, -295);
    CHECK_NEAR(top->rect.sizeDelta.y, 270);

    // No detail rows: the description starts below the name and wraps
    // around the picture. 160 units beside the picture plus 25 of padding,
    // lines 57.6 apart: four lines beside it.
    Node *row0 = ui.path(fields, "Item Field");
    ui.path(row0, "Item Field Names")->comps[Comp::Tmp][Prop::TmpFontSize] = 0;
    ui.path(row0, "Item Field Values")->comps[Comp::Tmp][Prop::TmpFontSize] = 0;
    ui.new_text(head);
    rt.on_frame(ui);
    CHECK_NEAR(fields->rect.sizeDelta.y, 0);
    CHECK_NEAR(head->rect.anchoredPosition.y, -110);
    CHECK_NEAR(head->rect.sizeDelta.y, 4 * 57.6 + 0.5);
    CHECK_NEAR(cont->rect.anchoredPosition.y, -110 - 4 * 57.6);
    CHECK_NEAR(top->rect.sizeDelta.y, 270);

    // FR-UI-35/0d: with a detail row again, the panel grows down from 82.5 %
    // of the screen and has 891 - 14 = 877 units, all of it the picture row,
    // which holds the text below the picture and its padding:
    // 295 + ceil(13 * 1.2 * size + 0.5) <= 877.5 (the continuation's line
    // boxes) up to a size of about 37.27.
    ui.path(row0, "Item Field Names")->comps[Comp::Tmp][Prop::TmpFontSize] = 60;
    ui.path(row0, "Item Field Values")->comps[Comp::Tmp][Prop::TmpFontSize] = 60;
    ui.overflowing.insert(head);
    cont->text_lines = 13;
    ui.new_text(head);
    rt.on_frame(ui);
    CHECK(cont->active);
    CHECK_NEAR(fields->rect.sizeDelta.y, 72);
    double fitted = head->comps[Comp::Tmp][Prop::TmpFontSize];
    CHECK(fitted <= 37.28 && fitted > 37.27 - 0.5);
    CHECK_NEAR(cont->comps[Comp::Tmp][Prop::TmpFontSize], fitted);
    CHECK_NEAR(cont->rect.anchoredPosition.y, -295);
    CHECK_NEAR(top->rect.sizeDelta.y, 295 + std::ceil(13 * 1.2 * fitted + 0.5));
    CHECK(top->rect.sizeDelta.y <= 877.5);
    // Short text keeps the enlarged size; far too long stops at the original 24.
    cont->text_lines = 2;
    ui.new_text(head);
    rt.on_frame(ui);
    CHECK_NEAR(head->comps[Comp::Tmp][Prop::TmpFontSize], 48);
    cont->text_lines = 100;
    ui.new_text(head);
    rt.on_frame(ui);
    CHECK_NEAR(head->comps[Comp::Tmp][Prop::TmpFontSize], 24);
}

TEST(evidence_menu_same_text_new_identity_keeps_size) {
    // FR-UI-0d: a text the game set with TMP's SetText gives a new string
    // object at each read. Same content: no new fit, nothing is written.
    FakeUi ui;
    MemLog log;
    Runtime rt(settings(1.5), log);
    Node *menu = make_menu(ui);
    rt.on_instance(ui, Target::ItemMenu, menu);
    Node *info = ui.path(menu, "Container/Right/Container/Top/Item Info");
    Node *head = ui.path(info, "Description");
    Node *cont = ui.path(info, "LTM Description Continuation");
    ui.overflowing.insert(head);
    cont->text_lines = 10;
    ui.new_text(head);
    rt.on_frame(ui);
    double fitted = head->comps[Comp::Tmp][Prop::TmpFontSize];
    CHECK(fitted < 36);
    CHECK(log.count("evidence_menu: fit (text)") == 1);
    RectData head_rect = head->rect, cont_rect = cont->rect;
    int sets = ui.sets;
    for (int i = 0; i < 90; ++i) {  // includes three rechecks
        head->text_version++;
        rt.on_frame(ui);
    }
    CHECK(ui.sets == sets);
    CHECK_NEAR(head->comps[Comp::Tmp][Prop::TmpFontSize], fitted);
    CHECK_NEAR(head->rect.sizeDelta.y, head_rect.sizeDelta.y);
    CHECK_NEAR(cont->rect.anchoredPosition.y, cont_rect.anchoredPosition.y);
    CHECK(log.count("evidence_menu: fit") == 1);
    // Something else changed the size: the recheck fits again.
    head->comps[Comp::Tmp][Prop::TmpFontSize] = 36;
    for (int i = 0; i < 30; ++i) rt.on_frame(ui);
    CHECK_NEAR(head->comps[Comp::Tmp][Prop::TmpFontSize], fitted);
}

TEST(evidence_menu_fit_oscillation_is_held) {
    // FR-UI-0d: when the game's layout reacts to the fitted size (here: more
    // room below the picture row while the text is small), fits would swing
    // between two sizes. The smaller one is kept until the text changes.
    struct SwingUi : FakeUi {
        Node *top = nullptr, *head = nullptr;
        RectData rect(Handle go) override {
            RectData r = FakeUi::rect(go);
            if (top && go == top && head->comps[Comp::Tmp][Prop::TmpFontSize] < 30) r.anchoredPosition.y += 400;
            return r;
        }
    } ui;
    MemLog log;
    Runtime rt(settings(1.5), log);
    Node *menu = make_menu(ui);
    rt.on_instance(ui, Target::ItemMenu, menu);
    Node *info = ui.path(menu, "Container/Right/Container/Top/Item Info");
    ui.top = ui.path(menu, "Container/Right/Container/Top");
    ui.head = ui.path(info, "Description");
    Node *cont = ui.path(info, "LTM Description Continuation");
    ui.overflowing.insert(ui.head);
    cont->text_lines = 10;
    ui.new_text(ui.head);
    std::vector<double> sizes;
    for (int i = 0; i < 150; ++i) {
        rt.on_frame(ui);
        sizes.push_back(ui.head->comps[Comp::Tmp][Prop::TmpFontSize]);
    }
    CHECK(log.count("evidence_menu: fit oscillation, holding") == 1);
    CHECK(sizes.back() < 30);
    for (size_t i = 90; i < sizes.size(); ++i) CHECK_NEAR(sizes[i], sizes.back());
    // A new text fits from scratch.
    ui.new_text(ui.head);
    rt.on_frame(ui);
    CHECK(log.count("evidence_menu: fit (text)") == 2);
}

TEST(evidence_without_details_wraps_around_the_picture) {
    // FR-UI-22/26: rows that are hidden, or whose texts are empty, blank or
    // only tags, are no detail rows: the description starts below the name
    // and View button and wraps around the picture (fallback gap 10).
    FakeUi ui;
    MemLog log;
    Runtime rt(settings(1.5), log);
    Node *menu = make_menu(ui);
    rt.on_instance(ui, Target::ItemMenu, menu);
    Node *info = ui.path(menu, "Container/Right/Container/Top/Item Info");
    Node *fields = ui.path(info, "Fields");
    Node *head = ui.path(info, "Description");
    Node *cont = ui.path(info, "LTM Description Continuation");
    auto check_wraps = [&] {
        ui.new_text(head);  // new entry
        rt.on_frame(ui);
        CHECK_NEAR(fields->rect.sizeDelta.y, 0);
        CHECK_NEAR(ui.path(fields, "Item Field")->rect.sizeDelta.y, 0);
        CHECK_NEAR(head->rect.anchoredPosition.y, -120);
        // 50 units beside the picture, 10 of padding, lines 43.2 apart.
        CHECK_NEAR(head->rect.sizeDelta.y, 2 * 43.2 + 0.5);
        CHECK_NEAR(cont->rect.anchoredPosition.y, -120 - 2 * 43.2);
    };
    auto set_texts = [&](const std::string &t) {
        for (const char *row : {"Item Field", "Item Field (1)"})
            for (const char *label : {"Item Field Names", "Item Field Values"})
                ui.path(fields, std::string(row) + "/" + label)->text = t;
    };
    // With details first, so the rows have stale heights.
    rt.on_frame(ui);
    CHECK_NEAR(fields->rect.sizeDelta.y, 72);
    // The whole details area hidden, rows keeping their old texts.
    fields->active = false;
    check_wraps();
    fields->active = true;
    for (const char *t : {"", "  \n", "<color=#FFF></color>", "\xC2\xA0"}) {
        set_texts(t);
        check_wraps();
    }
    // Details again: below the picture.
    set_texts("Found");
    ui.new_text(head);
    rt.on_frame(ui);
    CHECK_NEAR(fields->rect.sizeDelta.y, 72);
    CHECK_NEAR(head->rect.sizeDelta.y, 0);
}

TEST(picture_padding_falls_back_to_the_game_gap) {
    // FR-UI-27a: no container with a background (or an implausible gap):
    // the game's own gap between the text column and the picture is kept.
    FakeUi ui;
    MemLog log;
    Runtime rt(settings(1.5), log);
    Node *menu = make_menu(ui);
    rt.on_instance(ui, Target::ItemMenu, menu);
    rt.on_frame(ui);
    Node *top = ui.path(menu, "Container/Right/Container/Top");
    CHECK_NEAR(top->comps[Comp::HLayout][Prop::LgSpacing], 10);
    CHECK_NEAR(ui.path(top, "Item Info")->rect.sizeDelta.x, 1000 - 170 - 10);

    Node *p = make_popup(ui);
    Node *w = ui.path(p, "Window");
    w->comps[Comp::Graphic];
    ui.bounds[w] = {0, 0, 1600, 1000};
    ui.bounds[ui.path(w, "Top/Icon")] = {1000, 705, 1270, 975};  // 330: wider than half the picture
    rt.on_instance(ui, Target::Notification, p);
    rt.on_frame(ui);
    CHECK_NEAR(ui.path(w, "Top/Item Info")->rect.sizeDelta.x, -(270 + 30));
    CHECK_NEAR(ui.path(w, "Top/Item Info/LTM Description Continuation")->rect.sizeDelta.x, 270 + 30);
}

TEST(evidence_menu_switch_covers_the_popup) {
    FakeUi ui;
    MemLog log;
    Settings st = settings();
    st.features["sizing"] = false;
    Runtime rt(st, log);
    rt.report_disabled();
    Node *menu = make_menu(ui);
    Node *p = make_popup(ui);
    std::string menu_before = snapshot(menu), popup_before = snapshot(p);
    rt.on_instance(ui, Target::ItemMenu, menu);
    rt.on_instance(ui, Target::Notification, p);
    rt.on_frame(ui);
    CHECK(snapshot(menu) == menu_before);
    CHECK(snapshot(p) == popup_before);
    CHECK(log.has("FEATURE evidence_menu disabled"));
    CHECK(log.has("FEATURE evidence_notification disabled"));
}

TEST(tick_errors_disable_only_the_feature) {
    FakeUi ui;
    MemLog log;
    Runtime rt(settings(), log);
    Node *menu = make_menu(ui);
    rt.on_instance(ui, Target::ItemMenu, menu);
    ui.path(menu, "Container/Right/Container/Top/Item Info/LTM Description Continuation")->name = "Gone";
    rt.on_frame(ui);
    CHECK(log.has("FEATURE evidence_menu skipped: evidence menu structure changed at runtime"));
    CHECK(ui.retained.empty());
    Node *p = make_popup(ui);
    rt.on_instance(ui, Target::Notification, p);
    rt.on_frame(ui);
    CHECK(log.has("FEATURE evidence_notification applied"));
}

TEST(destroyed_instances_are_released) {
    FakeUi ui;
    MemLog log;
    Settings st = settings();
    st.features["visibility"] = false;  // the selection border wants every frame
    Runtime rt(st, log);
    Node *menu = make_menu(ui);
    rt.on_instance(ui, Target::ItemMenu, menu);
    CHECK(rt.wants_frames());
    menu->destroyed = true;
    rt.on_frame(ui);
    CHECK(!rt.wants_frames());
    CHECK(ui.retained.empty());
}

TEST(line_restored_after_text_log_closes) {
    FakeUi ui;
    MemLog log;
    Runtime rt(settings(), log);
    Node *box = make_box(ui, Box::Narrator);
    Node *text = ui.path(box, "Container/Dialogue");
    auto &stm = text->comps[Comp::Stm];
    stm[Prop::StmReading] = 0;
    stm[Prop::StmReadTime] = 1.98;
    stm[Prop::StmTotalReadTime] = 1.98;  // the line is fully revealed
    rt.on_instance(ui, Target::DialogueBox, box);
    Node *lg = make_log(ui);
    rt.on_frame(ui);  // records the completed line
    rt.on_instance(ui, Target::TextLog, lg);
    rt.on_frame(ui);  // log open
    CHECK(ui.shown_until.empty());
    lg->active = false;  // log closed
    rt.on_frame(ui);
    CHECK(ui.shown_until.count(text) == 1);
    CHECK_NEAR(ui.shown_until[text], 1.98);

    // A new line (different text) or a line still being revealed is left alone.
    ui.shown_until.clear();
    ++text->text_version;
    stm[Prop::StmReadTime] = 0.5;
    stm[Prop::StmReading] = 1;
    lg->active = true;
    rt.on_frame(ui);
    lg->active = false;
    rt.on_frame(ui);
    CHECK(ui.shown_until.empty());
    // Several frames later nothing more happens.
    for (int i = 0; i < 10; ++i) rt.on_frame(ui);
    CHECK(ui.shown_until.empty());
}

TEST(global_feature_reporting) {
    MemLog log;
    Runtime rt(settings(), log);
    CHECK(rt.global_enabled("pause_when_unfocused"));
    rt.global_applied("pause_when_unfocused");
    rt.global_applied("pause_when_unfocused");
    CHECK(log.count("FEATURE pause_when_unfocused applied") == 1);
    rt.global_failed("pause_when_unfocused", "icall missing");
    CHECK(!rt.global_enabled("pause_when_unfocused"));
    CHECK(log.has("FEATURE pause_when_unfocused failed: icall missing"));
    // The investigation shortcuts and the evidence menu's controller buttons: on
    // by default, off with the Navigation switch; the directional navigation
    // (a game fix) stays.
    CHECK(rt.global_enabled("gamepad_navigation"));
    CHECK(rt.global_enabled("investigation_shortcuts"));
    CHECK(rt.global_enabled("investigation_selection"));
    CHECK(rt.global_enabled("evidence_buttons"));
    CHECK(rt.global_enabled("right_stick"));
    CHECK(rt.global_enabled("save_return"));
    CHECK(rt.global_enabled("gui_toggle"));
    Settings off = settings();
    off.features["navigation"] = false;
    MemLog off_log;
    Runtime off_rt(off, off_log);
    off_rt.report_disabled();
    CHECK(off_rt.global_enabled("gamepad_navigation"));
    CHECK(!off_rt.global_enabled("investigation_shortcuts"));
    CHECK(!off_rt.global_enabled("investigation_selection"));
    CHECK(off_log.has("FEATURE investigation_selection disabled"));
    CHECK(!off_rt.global_enabled("evidence_buttons"));
    CHECK(off_log.has("FEATURE investigation_shortcuts disabled"));
    CHECK(off_log.has("FEATURE evidence_buttons disabled"));
    CHECK(!off_rt.global_enabled("right_stick"));
    CHECK(off_log.has("FEATURE right_stick disabled"));
    CHECK(!off_rt.global_enabled("save_return"));
    CHECK(off_log.has("FEATURE save_return disabled"));
    CHECK(!off_rt.global_enabled("gui_toggle"));
    CHECK(off_log.has("FEATURE gui_toggle disabled"));
    CHECK(off_rt.global_enabled("skip_seen"));
    // The autoplay delay: on with any extra time, off at 0 (the game's own wait).
    CHECK(rt.global_enabled("autoplay_delay"));
    Settings no_delay = settings();
    no_delay.autoplay_delay = 0.0;
    MemLog delay_log;
    Runtime delay_rt(no_delay, delay_log);
    delay_rt.report_disabled();
    CHECK(!delay_rt.global_enabled("autoplay_delay"));
    CHECK(delay_log.has("FEATURE autoplay_delay disabled"));
    // Skipping read text: on by default, off with the Text Log switch.
    CHECK(rt.global_enabled("skip_seen"));
    Settings no_skip = settings();
    no_skip.features["text_log"] = false;
    MemLog skip_log;
    Runtime skip_rt(no_skip, skip_log);
    skip_rt.report_disabled();
    CHECK(!skip_rt.global_enabled("skip_seen"));
    CHECK(skip_log.has("FEATURE skip_seen disabled"));
    // The game fixes: on by default, off with the Game Fixes switch.
    CHECK(rt.global_enabled("psych_profile"));
    CHECK(rt.global_enabled("flashback_menus"));
    Settings no_fixes = settings();
    no_fixes.features["game_fixes"] = false;
    MemLog fixes_log;
    Runtime fixes_rt(no_fixes, fixes_log);
    fixes_rt.report_disabled();
    CHECK(!fixes_rt.global_enabled("psych_profile"));
    CHECK(!fixes_rt.global_enabled("gamepad_navigation"));
    CHECK(!fixes_rt.global_enabled("flashback_menus"));
    CHECK(fixes_log.has("FEATURE flashback_menus disabled"));
    CHECK(fixes_log.has("FEATURE psych_profile disabled"));
    CHECK(fixes_log.has("FEATURE gamepad_navigation disabled"));
    CHECK(fixes_log.has("FEATURE text_log_line_restore disabled"));
    CHECK(fixes_rt.global_enabled("skip_seen"));
    CHECK(fixes_rt.global_enabled("investigation_shortcuts"));
    CHECK(fixes_rt.global_enabled("investigation_selection"));
    CHECK(fixes_rt.global_enabled("evidence_buttons"));
    CHECK(fixes_rt.global_enabled("right_stick"));
    CHECK(fixes_rt.global_enabled("save_return"));
    CHECK(fixes_rt.global_enabled("gui_toggle"));
}

TEST(nav_stick_axis) {
    const int dz = 8689;
    CHECK(nav::stick_axis(0, dz) == 0.0f);
    CHECK(nav::stick_axis(dz, dz) == 0.0f);
    CHECK(nav::stick_axis(-dz, dz) == 0.0f);
    CHECK(nav::stick_axis(32767, dz) == 1.0f);
    CHECK(nav::stick_axis(-32768, dz) == -1.0f);  // the extra negative step is clamped
    float half = nav::stick_axis(dz + (32767 - dz) / 2, dz);
    CHECK(half > 0.49f && half < 0.51f);
    CHECK(nav::stick_axis(-(dz + (32767 - dz) / 2), dz) == -half);
}

TEST(nav_stick_repeat_timing) {
    nav::StickRepeat r;
    nav::Dir d = nav::Dir::Left;
    const float delay = 0.5f, rate = 10.0f;
    CHECK(!r.frame(0.0f, 0.0f, 0.0, delay, rate, d));
    CHECK(r.frame(0.8f, 0.1f, 1.0, delay, rate, d) && d == nav::Dir::Right);  // pushed: at once
    CHECK(!r.frame(0.8f, 0.1f, 1.2, delay, rate, d));                         // held: waits the delay
    CHECK(!r.frame(0.8f, 0.1f, 1.49, delay, rate, d));
    CHECK(r.frame(0.8f, 0.1f, 1.5, delay, rate, d) && d == nav::Dir::Right);  // then repeats
    CHECK(!r.frame(0.8f, 0.1f, 1.55, delay, rate, d));
    CHECK(r.frame(0.8f, 0.1f, 1.6, delay, rate, d));                          // at the rate
    CHECK(r.frame(0.8f, 0.1f, 1.71, delay, rate, d));
    CHECK(!r.frame(0.2f, 0.0f, 1.75, delay, rate, d));                        // released
    CHECK(r.frame(0.9f, 0.0f, 1.76, delay, rate, d) && d == nav::Dir::Right); // pushed again: at once
    CHECK(r.frame(0.1f, -0.9f, 1.77, delay, rate, d) && d == nav::Dir::Down); // turned: at once
    CHECK(!r.frame(0.1f, -0.9f, 2.0, delay, rate, d));                        // the delay again
    CHECK(r.frame(0.1f, -0.9f, 2.27, delay, rate, d) && d == nav::Dir::Down);
}

TEST(nav_stick_repeat_directions_and_hysteresis) {
    nav::StickRepeat r;
    nav::Dir d = nav::Dir::Right;
    CHECK(!r.frame(0.45f, 0.0f, 0.0, 0.5f, 10.0f, d));                        // below the press point
    CHECK(r.frame(-0.6f, 0.4f, 0.1, 0.5f, 10.0f, d) && d == nav::Dir::Left);  // the dominant axis
    CHECK(!r.frame(-0.4f, 0.0f, 0.2, 0.5f, 10.0f, d));                        // still held, no repeat yet
    CHECK(!r.frame(-0.45f, 0.0f, 0.3, 0.5f, 10.0f, d));
    CHECK(r.frame(-0.4f, 0.0f, 0.6, 0.5f, 10.0f, d) && d == nav::Dir::Left);  // held above 0.35: repeats
    CHECK(!r.frame(0.0f, 0.3f, 0.65, 0.5f, 10.0f, d));                        // released
    CHECK(!r.frame(0.0f, 0.45f, 0.7, 0.5f, 10.0f, d));                        // not pushed far enough
    CHECK(r.frame(0.2f, 0.7f, 0.8, 0.5f, 10.0f, d) && d == nav::Dir::Up);
}

TEST(config_autoplay_delay) {
    const std::string base = "[general]\nscale = 1.5\nopacity = 1\n";
    ConfigResult missing = parse_config(base);
    CHECK_NEAR(missing.settings.autoplay_delay, 1.0);
    CHECK(missing.warnings.empty());  // optional: older configs have no such line
    ConfigResult zero = parse_config(base + "autoplay_delay = 0\n");
    CHECK_NEAR(zero.settings.autoplay_delay, 0.0);
    ConfigResult most = parse_config(base + "autoplay_delay = 10\n");
    CHECK_NEAR(most.settings.autoplay_delay, 10.0);
    for (const char *bad : {"-1", "11", "x"}) {
        ConfigResult r = parse_config(base + "autoplay_delay = " + bad + "\n");
        CHECK_NEAR(r.settings.autoplay_delay, 1.0);
        CHECK(r.warnings.size() == 1);
    }
    Settings s;
    s.autoplay_delay = 2.5;
    ConfigUpdate u = config_update(s, "autoplay_delay");
    CHECK(u.section == "general" && u.value == "2.5");
}

// --- config writing (in-game settings) -----------------------------------------

TEST(config_update_keeps_comments_and_layout) {
    std::string text =
        "\xEF\xBB\xBF; header\r\n[General]\r\nEnabled = true\r\n  Scale=1.5   ; size\r\nopacity = 0.99\r\nfoo = bar\r\n"
        "\r\n[features]\r\n; c\r\ntext_log = true\r\n";
    std::string out = update_config(text, {{"general", "scale", "1.8"}, {"features", "text_log", "false"}});
    CHECK(out ==
          "\xEF\xBB\xBF; header\r\n[General]\r\nEnabled = true\r\n  Scale=1.8   ; size\r\nopacity = 0.99\r\nfoo = bar\r\n"
          "\r\n[features]\r\n; c\r\ntext_log = false\r\n");
    ConfigResult r = parse_config(out);
    CHECK_NEAR(r.settings.scale, 1.8);
    CHECK(!r.settings.feature("text_log"));
    CHECK(update_config(text, {}) == text);
}

TEST(config_update_adds_missing_keys_and_sections) {
    std::string out = update_config("[general]\nscale = 1.5\n; trailing comment\n\n[other]\nx = 1",
                                    {{"general", "opacity", "0.5"}, {"features", "sizing", "false"},
                                     {"other", "y", "2"}});
    CHECK(out == "[general]\nscale = 1.5\nopacity = 0.5\n; trailing comment\n\n[other]\nx = 1\ny = 2\n"
                 "\n[features]\nsizing = false\n");
    CHECK(update_config("", {{"general", "enabled", "false"}}) == "\n[general]\nenabled = false\n");
    ConfigResult r = parse_config(out);
    CHECK_NEAR(r.settings.opacity, 0.5);
    CHECK(!r.settings.feature("sizing"));
}

TEST(config_format_number_like_the_installer) {
    CHECK(format_number(1.5) == "1.5");
    CHECK(format_number(2.0) == "2.0");
    CHECK(format_number(0.0) == "0.0");
    CHECK(format_number(0.99) == "0.99");
    CHECK(format_number(1.1) == "1.1");
    CHECK(format_number(12 / 10.0) == "1.2");
    Settings s;
    s.enabled = false;
    s.features["text_log"] = false;
    CHECK(config_update(s, "enabled").value == "false");
    CHECK(config_update(s, "scale").section == "general");
    CHECK(config_update(s, "text_log").section == "features");
    CHECK(config_update(s, "text_log").value == "false");
}

TEST(mod_controls_cover_every_setting) {
    std::set<std::string> keys;
    for (const ModControl &c : mod_controls()) {
        keys.insert(c.key);
        CHECK(c.description && *c.description);
    }
    CHECK(keys.count("enabled") && keys.count("scale") && keys.count("opacity") && keys.count("autoplay_delay"));
    for (const char *k : kFeatureKeys) CHECK(keys.count(k));
    CHECK(keys.size() == mod_controls().size());
}

TEST(mod_choices_round_trip) {
    Settings s;
    for (const ModControl &c : mod_controls()) {
        Choices ch = mod_choices(c.key, s);
        CHECK(ch.labels.size() == ch.values.size());
        for (size_t i = 0; i < ch.values.size(); ++i) {
            Settings t;
            set_mod_value(c.key, ch.values[i], t);
            CHECK(ch.index_of(mod_value(c.key, t)) == static_cast<int>(i));
        }
    }
    Choices scale = mod_choices("scale", s);
    CHECK(scale.values.size() == 10);
    CHECK(scale.labels[scale.index_of(1.5)] == "1.5x");
    CHECK(mod_choices("opacity", s).labels[mod_choices("opacity", s).index_of(0.99)] == "99%");
    // Hand-edited values stay selectable, so opening the tab changes nothing.
    s.scale = 1.25;
    s.opacity = 0.5;
    CHECK(mod_choices("scale", s).values.size() == 11);
    CHECK(mod_choices("scale", s).labels[mod_choices("scale", s).index_of(1.25)] == "1.25x");
    CHECK(mod_choices("opacity", s).labels[mod_choices("opacity", s).index_of(0.5)] == "50%");
    CHECK(mod_choices("text_log", s).labels[0] == "On");
    Choices delay = mod_choices("autoplay_delay", Settings());
    CHECK(delay.values.size() == 8);
    CHECK(delay.labels[0] == "Game default");
    CHECK(delay.labels[delay.index_of(1.0)] == "+1 s");
    CHECK(delay.labels[delay.index_of(0.5)] == "+0.5 s");
    s.autoplay_delay = 0.75;
    CHECK(mod_choices("autoplay_delay", s).labels[mod_choices("autoplay_delay", s).index_of(0.75)] == "+0.75 s");
    Settings t;
    set_mod_value("autoplay_delay", 20.0, t);
    CHECK_NEAR(t.autoplay_delay, 10.0);
    set_mod_value("autoplay_delay", -1.0, t);
    CHECK_NEAR(t.autoplay_delay, 0.0);
}

// --- the Mod tab in the game's Settings menu ------------------------------------

struct MemStore : ConfigStore {
    std::string text = "[general]\nenabled = true ; master\nscale = 1.5\nopacity = 0.99\n[features]\ntext_log = true\n";
    bool readable = true;
    int writes = 0;
    bool read(std::string &t) override {
        if (readable) t = text;
        return readable;
    }
    bool write(const std::string &t) override {
        text = t;
        ++writes;
        return true;
    }
};

static Node *make_tab_item(FakeUi &ui, Node *row, const std::string &name) {
    Node *item = ui.node(name, row);
    item->comps[Comp::CustomSettingDropdown];
    item->comps[Comp::Button];
    Node *title = ui.node("Title", item);
    title->comps[Comp::Tmp][Prop::TmpFontSize] = 36;
    title->comps[Comp::LocalizedText];
    ui.node("Dropdown", item)->comps[Comp::Dropdown];
    return item;
}

static Node *make_settings_menu(FakeUi &ui, bool with_workshop = true) {
    Node *menu = ui.node("Settings Template(Clone)");
    menu->comps[Comp::SettingsMenu];
    Node *buttons = ui.path(menu, "Tab/Buttons");
    ui.path(menu, "Container");
    std::vector<std::pair<std::string, std::string>> names = {
        {"Gameplay", "Gameplay"}, {"Graphics", "Graphics"}, {"Audio", "Audio"}, {"Input", "Input"},
        {"Steam Workshop", "Workshop"}, {"Purchases", "Workshop"}};
    for (auto &n : names) {
        if (!with_workshop && n.first == "Steam Workshop") continue;
        Node *b = ui.node(n.first, buttons);
        b->comps[Comp::Button];
        b->comps[Comp::LoadTabOnSelect];
        b->comps[Comp::SetActiveOnPlatforms];
        ui.strings[{b, "tabName"}] = n.second;
        Node *label = ui.node("Text (TMP)", b);
        label->comps[Comp::Tmp];
        label->comps[Comp::LocalizedText];
        label->text = n.second;
    }
    Node *gameplay = ui.node("Gameplay");  // the prefab asset
    gameplay->comps[Comp::SettingsTab];
    Node *header = ui.node("Tab Header", gameplay);
    header->comps[Comp::Tmp][Prop::TmpFontSize] = 76;
    header->comps[Comp::LocalizedText];
    ui.colors[header] = Rgba{0.91f, 0.69f, 0.29f, 1};  // gold
    Node *row = ui.node("Double Dropdown", gameplay);
    make_tab_item(ui, row, "Text Speed");
    make_tab_item(ui, row, "Character Emotes");
    ui.menu_tabs[menu] = {{"Gameplay", gameplay, ui.find(buttons, "Gameplay") ? ui.N(ui.find(buttons, "Gameplay")) : nullptr}};
    ui.menu_tabs[menu].push_back({"Workshop", ui.node("Workshop"), nullptr});
    return menu;
}

TEST(settings_tab_added_after_workshop_once) {
    FakeUi ui;
    MemLog log;
    MemStore store;
    Runtime rt(settings(), log);
    rt.set_config_store(&store);
    Node *menu = make_settings_menu(ui);
    rt.on_instance(ui, Target::SettingsMenu, menu);
    CHECK(log.has("FEATURE settings_menu applied"));
    Node *buttons = ui.N(ui.find(menu, "Tab/Buttons"));
    Node *mod = ui.N(ui.find(buttons, "LTM Mod"));
    CHECK(mod != nullptr);
    if (!mod) return;
    CHECK(ui.sibling_index(mod) == ui.sibling_index(ui.find(buttons, "Steam Workshop")) + 1);
    CHECK((ui.strings[{mod, "tabName"}]) == "LTM Mod");
    CHECK(!mod->comps.count(Comp::SetActiveOnPlatforms));
    Node *label = ui.N(ui.find(mod, "Text (TMP)"));
    CHECK(label->text == "Mod");
    CHECK(!label->comps.count(Comp::LocalizedText));
    // The Workshop button itself is unchanged.
    Node *workshop = ui.N(ui.find(buttons, "Steam Workshop"));
    CHECK((ui.strings[{workshop, "tabName"}]) == "Workshop");
    CHECK(workshop->comps.count(Comp::SetActiveOnPlatforms));
    auto tabs = ui.settings_tabs(menu);
    CHECK(tabs.size() == 3 && tabs.back() == "LTM Mod");

    // The template: header, four full rows and one with the last setting, the
    // description (with the note); every setting navigable.
    Node *tmpl = ui.N(ui.settings_tab_prefab(menu, "LTM Mod"));
    CHECK(ui.find(tmpl, "Tab Header") && ui.N(ui.find(tmpl, "Tab Header"))->text == "Mod");
    CHECK(!ui.N(ui.find(tmpl, "Tab Header"))->comps.count(Comp::LocalizedText));
    CHECK(ui.child_count(tmpl) == 7);
    CHECK(ui.child_count(ui.find(tmpl, "LTM Row 5")) == 2);
    Node *delay = ui.N(ui.find(tmpl, "LTM Row 5/LTM autoplay_delay"));
    CHECK(delay && ui.N(ui.find(delay, "Title"))->text == "Autoplay Delay");
    Node *sizing = ui.N(ui.find(tmpl, "LTM Row 2/LTM sizing"));
    CHECK(sizing && ui.N(ui.find(sizing, "Title"))->text == "Sizing");
    // Left column: Mod, Sizing, Navigation, Visibility, Text Log; right column:
    // Game Fixes, Pause in Background, Text Size, Box Opacity, Autoplay Delay.
    for (const char *left : {"LTM Row 1/LTM enabled", "LTM Row 2/LTM sizing", "LTM Row 3/LTM navigation",
                             "LTM Row 4/LTM visibility", "LTM Row 5/LTM text_log"})
        CHECK(ui.find(tmpl, left) && ui.sibling_index(ui.find(tmpl, left)) == 0);
    for (const char *right : {"LTM Row 1/LTM game_fixes", "LTM Row 2/LTM pause_when_unfocused", "LTM Row 3/LTM scale",
                              "LTM Row 4/LTM opacity", "LTM Row 5/LTM autoplay_delay"})
        CHECK(ui.find(tmpl, right) && ui.sibling_index(ui.find(tmpl, right)) == 1);
    Node *text_log = ui.N(ui.find(tmpl, "LTM Row 5/LTM text_log"));
    CHECK(text_log && ui.N(ui.find(text_log, "Title"))->text == "Text Log");
    CHECK(ui.child_count(ui.find(tmpl, "LTM Row 4")) == 2);
    Node *navigation = ui.N(ui.find(tmpl, "LTM Row 3/LTM navigation"));
    CHECK(navigation && ui.N(ui.find(navigation, "Title"))->text == "Navigation");
    Node *visibility = ui.N(ui.find(tmpl, "LTM Row 4/LTM visibility"));
    CHECK(visibility && ui.N(ui.find(visibility, "Title"))->text == "Visibility");
    Node *fixes = ui.N(ui.find(tmpl, "LTM Row 1/LTM game_fixes"));
    CHECK(fixes && ui.N(ui.find(fixes, "Title"))->text == "Game Fixes");
    CHECK(ui.find(tmpl, "LTM Note") == nullptr);
    Node *description = ui.N(ui.find(tmpl, "LTM Description"));
    CHECK(description && description->text.empty());
    CHECK(description && ui.sibling_index(description) + 1 == ui.child_count(tmpl));  // below the rows
    CHECK(description && ui.colors[description].b == 0.29f);  // gold, as the header
    CHECK(description && description->comps[Comp::Tmp][Prop::TmpFontSize] == 76 * 0.4);
    CHECK(ui.tab_options[tmpl].size() == mod_controls().size());
    CHECK(ui.find(tmpl, "LTM Row 1/LTM enabled") && ui.find(tmpl, "LTM Row 2/LTM pause_when_unfocused"));
    Node *scale_item = ui.N(ui.find(tmpl, "LTM Row 3/LTM scale"));
    CHECK(ui.N(ui.find(scale_item, "Title"))->text == "Text Size");
    CHECK((ui.strings[{scale_item, "settingName"}]) == "LTM scale");
    // The game's Gameplay prefab is untouched.
    Node *gameplay = ui.N(ui.settings_tab_prefab(menu, "Gameplay"));
    CHECK(ui.N(ui.find(gameplay, "Tab Header"))->text == "Text");
    CHECK(ui.child_count(gameplay) == 2);

    // Announced again (e.g. Awake and Show): nothing is added twice.
    rt.on_instance(ui, Target::SettingsMenu, menu);
    CHECK(ui.settings_tabs(menu).size() == 3);
    int mods = 0;
    for (int i = 0; i < ui.child_count(buttons); ++i) mods += ui.name(ui.child(buttons, i)) == "LTM Mod";
    CHECK(mods == 1);
    // A second menu instance reuses the template.
    Node *menu2 = make_settings_menu(ui);
    rt.on_instance(ui, Target::SettingsMenu, menu2);
    CHECK(ui.settings_tab_prefab(menu2, "LTM Mod") == tmpl);
}

TEST(settings_tab_shows_and_saves_the_config) {
    FakeUi ui;
    MemLog log;
    MemStore store;
    store.text = "; mine\n[general]\nenabled = true ; master\nscale = 1.25\nopacity = 0.99\n[features]\ntext_log = false\n";
    Runtime rt(settings(), log);
    rt.set_config_store(&store);
    Node *menu = make_settings_menu(ui);
    rt.on_instance(ui, Target::SettingsMenu, menu);
    rt.on_frame(ui);  // another tab shown: nothing happens
    CHECK(store.writes == 0);
    Node *tab = ui.load_tab(menu, "LTM Mod", ui.N(ui.find(menu, "Container")));
    CHECK(tab != nullptr);
    if (!tab) return;
    rt.on_frame(ui);
    Node *scale = ui.N(ui.find(tab, "LTM Row 3/LTM scale/Dropdown"));
    Node *log_dd = ui.N(ui.find(tab, "LTM Row 5/LTM text_log/Dropdown"));
    Node *enabled = ui.N(ui.find(tab, "LTM Row 1/LTM enabled/Dropdown"));
    CHECK(ui.dropdown_options[scale].size() == 11);  // 1.25 kept as a choice
    CHECK(ui.dropdown_options[scale][static_cast<size_t>(ui.prop(scale, Comp::Dropdown, Prop::DropdownValue))] == "1.25x");
    CHECK(ui.prop(log_dd, Comp::Dropdown, Prop::DropdownValue) == 1);  // Off
    CHECK(ui.prop(enabled, Comp::Dropdown, Prop::DropdownValue) == 0);  // On
    rt.on_frame(ui);
    CHECK(store.writes == 0);  // showing the tab saves nothing

    // The selected control's description is shown above the note.
    Node *description = ui.N(ui.find(tab, "LTM Description"));
    CHECK(description && description->text.empty());
    ui.selection = ui.N(ui.find(tab, "LTM Row 5/LTM text_log/Dropdown"));
    rt.on_frame(ui);
    CHECK(description->text.rfind("Description", 0) != 0);  // no prefix
    CHECK(description->text.find("text log") != std::string::npos);
    const std::string note = std::string("\n") + kModTabNote;  // on its own line, after the description
    CHECK(description->text.size() > note.size() &&
          description->text.compare(description->text.size() - note.size(), note.size(), note) == 0);
    ui.selection = ui.N(ui.find(tab, "LTM Row 1/LTM enabled"));
    rt.on_frame(ui);
    CHECK(description->text.find("Master switch") != std::string::npos);
    ui.selection = nullptr;
    rt.on_frame(ui);
    CHECK(description->text.empty());

    ui.prop(enabled, Comp::Dropdown, Prop::DropdownValue) = 1;
    rt.on_frame(ui);
    CHECK(store.writes == 1);
    CHECK(store.text == "; mine\n[general]\nenabled = false ; master\nscale = 1.25\nopacity = 0.99\n[features]\ntext_log = false\n");
    ui.prop(scale, Comp::Dropdown, Prop::DropdownValue) = 10;  // 2.0x (11 choices)
    ui.prop(log_dd, Comp::Dropdown, Prop::DropdownValue) = 0;
    rt.on_frame(ui);
    CHECK(store.writes == 3);
    ConfigResult r = parse_config(store.text);
    CHECK(!r.settings.enabled);
    CHECK_NEAR(r.settings.scale, 2.0);
    CHECK(r.settings.feature("text_log"));
    CHECK(r.warnings.empty());

    // Shown again later: filled from the file as it is now.
    ui.loaded_tab[menu] = nullptr;
    ui.current_tab[menu] = "Gameplay";
    rt.on_frame(ui);
    store.text = "[general]\nscale = 1.1\nopacity = 0.0\n";
    Node *again = ui.load_tab(menu, "LTM Mod", ui.N(ui.find(menu, "Container")));
    rt.on_frame(ui);
    Node *scale2 = ui.N(ui.find(again, "LTM Row 3/LTM scale/Dropdown"));
    CHECK(ui.dropdown_options[scale2][static_cast<size_t>(ui.prop(scale2, Comp::Dropdown, Prop::DropdownValue))] == "1.1x");
    CHECK(store.writes == 3);
}

TEST(settings_tab_saves_legacy_keys_of_a_group) {
    FakeUi ui;
    MemLog log;
    MemStore store;
    store.text = "[general]\nscale = 1.5\nopacity = 0.99\n[features]\ntext_log = true\nskip_seen = false ; old\nsave_menu = false\n";
    Runtime rt(settings(), log);
    rt.set_config_store(&store);
    Node *menu = make_settings_menu(ui);
    rt.on_instance(ui, Target::SettingsMenu, menu);
    Node *tab = ui.load_tab(menu, "LTM Mod", ui.N(ui.find(menu, "Container")));
    CHECK(tab != nullptr);
    if (!tab) return;
    rt.on_frame(ui);
    Node *log_dd = ui.N(ui.find(tab, "LTM Row 5/LTM text_log/Dropdown"));
    CHECK(ui.prop(log_dd, Comp::Dropdown, Prop::DropdownValue) == 1);  // Off: skip_seen is false
    ui.prop(log_dd, Comp::Dropdown, Prop::DropdownValue) = 0;
    rt.on_frame(ui);
    CHECK(store.writes == 1);
    // The group's legacy keys in the file follow; other groups' keys stay.
    CHECK(store.text == "[general]\nscale = 1.5\nopacity = 0.99\n[features]\ntext_log = true\nskip_seen = true ; old\nsave_menu = false\n");
    ConfigResult r = parse_config(store.text);
    CHECK(r.settings.feature("text_log"));
    CHECK(!r.settings.feature("visibility"));
}

TEST(settings_tab_works_with_the_master_switch_off) {
    FakeUi ui;
    MemLog log;
    Settings s = settings();
    s.enabled = false;
    Runtime rt(s, log);
    rt.report_disabled();
    CHECK(!log.has("FEATURE settings_menu disabled"));
    Node *menu = make_settings_menu(ui);
    rt.on_instance(ui, Target::SettingsMenu, menu);
    CHECK(log.has("FEATURE settings_menu applied"));
    CHECK(ui.settings_tabs(menu).back() == "LTM Mod");
}

TEST(settings_tab_skipped_without_workshop_button) {
    FakeUi ui;
    MemLog log;
    Runtime rt(settings(), log);
    Node *menu = make_settings_menu(ui, false);
    int children = ui.child_count(ui.find(menu, "Tab/Buttons"));
    rt.on_instance(ui, Target::SettingsMenu, menu);
    CHECK(log.has("FEATURE settings_menu skipped"));
    CHECK(ui.settings_tabs(menu).size() == 2);
    CHECK(ui.child_count(ui.find(menu, "Tab/Buttons")) == children);
}

TEST(settings_tab_rolls_back_on_failure) {
    FakeUi ui;
    MemLog log;
    Runtime rt(settings(), log);
    Node *menu = make_settings_menu(ui);
    Node *buttons = ui.N(ui.find(menu, "Tab/Buttons"));
    int children = ui.child_count(buttons);
    ui.fail_add_tab = true;
    rt.on_instance(ui, Target::SettingsMenu, menu);
    CHECK(log.has("FEATURE settings_menu failed: injected failure"));
    CHECK(ui.child_count(buttons) == children);
    CHECK(ui.find(buttons, "LTM Mod") == nullptr);
    CHECK(ui.child_count(ui.holder()) == 0);
    CHECK(ui.settings_tabs(menu).size() == 2);
}

// --- Save/Load menu --------------------------------------------------------------

// The game's "Save Menu" prefab: slot buttons below Container/Viewport/Content.
// `dates` empty = an empty slot.
static Node *make_save_menu(FakeUi &ui, const std::vector<std::string> &dates) {
    Node *menu = ui.node("Save Menu");
    ui.add(menu, Comp::SaveMenu);
    Node *content = ui.path(menu, "Container/Viewport/Content");
    Node *tmpl = ui.node("Save Menu Button Template", content);
    tmpl->active = false;
    ui.add(tmpl, Comp::SaveMenuButton);
    ui.add(ui.path(tmpl, "Container/File Name"), Comp::Tmp);
    ui.add(ui.path(tmpl, "Container/Date"), Comp::Tmp);
    for (size_t i = 0; i < dates.size(); ++i) {
        Node *b = ui.copy(tmpl, content);
        b->name = "Save Menu Button Template(Clone)";
        b->active = true;
        ui.prop(b, Comp::SaveMenuButton, Prop::SaveIndex) = static_cast<double>(i);
        ui.prop(b, Comp::SaveMenuButton, Prop::SaveEmpty) = dates[i].empty() ? 1 : 0;
        ui.N(ui.find(b, "Container/File Name"))->text = "Save #" + std::to_string(i + 1);
        ui.N(ui.find(b, "Container/Date"))->text = dates[i].empty() ? "12/12/2024 - 24:59" : dates[i];
    }
    return menu;
}

static Node *save_text(FakeUi &ui, Node *menu, int slot, const char *which) {
    Node *content = ui.N(ui.find(menu, "Container/Viewport/Content"));
    return ui.N(ui.find(content->children.at(static_cast<size_t>(slot) + 1), std::string("Container/") + which));
}

// What the game does when it shows a save in a slot (SetSaveDisplay).
static void game_shows_save(FakeUi &ui, Node *menu, int slot, const std::string &date) {
    Node *content = ui.N(ui.find(menu, "Container/Viewport/Content"));
    Node *b = content->children.at(static_cast<size_t>(slot) + 1);
    ui.prop(b, Comp::SaveMenuButton, Prop::SaveEmpty) = date.empty() ? 1 : 0;
    Node *name = save_text(ui, menu, slot, "File Name");
    Node *when = save_text(ui, menu, slot, "Date");
    name->text = "Save #" + std::to_string(slot + 1);
    when->text = date.empty() ? "12/12/2024 - 24:59" : date;
    ++name->text_version;
    ++when->text_version;
}

TEST(save_date_parse_and_format) {
    auto d = parse_save_date("1:03 - 11/7/2026");
    CHECK(d && d->year == 2026 && d->month == 11 && d->day == 7 && d->hour == 1 && d->minute == 3);
    CHECK(d && format_save_date(*d) == "2026-11-07 01:03");
    auto e = parse_save_date("23:59 - 2/29/2028");
    CHECK(e && format_save_date(*e) == "2028-02-29 23:59");
    auto f = parse_save_date("0:00 - 1/1/2027");
    CHECK(f && format_save_date(*f) == "2027-01-01 00:00");
    // The mod's own output reads back the same (no compounding).
    auto g = parse_save_date("2026-10-28 07:46");
    CHECK(g && format_save_date(*g) == "2026-10-28 07:46");
    CHECK(!parse_save_date("12/12/2024 - 24:59"));  // the template's placeholder
    CHECK(!parse_save_date("1:03 - 13/7/2026"));
    CHECK(!parse_save_date("1:03 PM - 11/7/2026"));
    CHECK(!parse_save_date("1:03 - 11/7/2026 extra"));
    CHECK(!parse_save_date(""));
    CHECK(f && e && d && f->key() > d->key() && e->key() > f->key());
    CHECK(save_slot_label(1, false) == "Save #1");
    CHECK(save_slot_label(12, true) == "Save #12 <i><color=#E8B04A>(latest)</color></i>");
}

TEST(save_menu_dates_and_latest_marker) {
    FakeUi ui;
    MemLog log;
    Runtime rt(settings(), log);
    Node *menu = make_save_menu(ui, {"1:03 - 11/7/2026", "7:46 - 10/28/2026", "", "22:29 - 11/9/2026"});
    rt.on_instance(ui, Target::SaveMenu, menu);
    CHECK(log.has("FEATURE save_menu applied"));
    rt.on_frame(ui);
    CHECK(save_text(ui, menu, 0, "File Name")->text == "Save #1");
    CHECK(save_text(ui, menu, 0, "Date")->text == "2026-11-07 01:03");
    CHECK(save_text(ui, menu, 1, "Date")->text == "2026-10-28 07:46");
    CHECK(save_text(ui, menu, 3, "File Name")->text == save_slot_label(4, true));
    CHECK(save_text(ui, menu, 3, "Date")->text == "2026-11-09 22:29");
    // The empty slot and the template keep the game's texts.
    CHECK(save_text(ui, menu, 2, "Date")->text == "12/12/2024 - 24:59");
    CHECK(save_text(ui, menu, -1, "File Name")->text == "Text");

    // More frames change nothing (FR-UI-0b).
    rt.on_frame(ui);
    rt.on_frame(ui);
    CHECK(save_text(ui, menu, 3, "File Name")->text == save_slot_label(4, true));
    CHECK(save_text(ui, menu, 0, "Date")->text == "2026-11-07 01:03");

    // A new save in the empty slot takes the marker.
    game_shows_save(ui, menu, 2, "9:15 - 11/15/2026");
    rt.on_frame(ui);
    CHECK(save_text(ui, menu, 2, "File Name")->text == save_slot_label(3, true));
    CHECK(save_text(ui, menu, 2, "Date")->text == "2026-11-15 09:15");
    CHECK(save_text(ui, menu, 3, "File Name")->text == "Save #4");

    // Deleting it gives the marker back.
    game_shows_save(ui, menu, 2, "");
    rt.on_frame(ui);
    CHECK(save_text(ui, menu, 3, "File Name")->text == save_slot_label(4, true));

    // Overwriting a slot: the game rewrites both texts.
    game_shows_save(ui, menu, 1, "8:00 - 12/1/2026");
    rt.on_frame(ui);
    CHECK(save_text(ui, menu, 1, "File Name")->text == save_slot_label(2, true));
    CHECK(save_text(ui, menu, 1, "Date")->text == "2026-12-01 08:00");
    CHECK(save_text(ui, menu, 3, "File Name")->text == "Save #4");
    CHECK(log.count("FEATURE save_menu") == 1);
}

// --- Selection border ------------------------------------------------------------

TEST(selection_border_follows_the_selection) {
    FakeUi ui;
    MemLog log;
    Runtime rt(settings(), log);
    CHECK(rt.wants_frames());
    auto frame = [&](Node *n) { return ui.N(ui.find(n, "LTM Selection Frame")); };
    auto shown = [&](Node *n) { return frame(n) && frame(n)->active; };

    // Save/Load slots, the evidence grid and a confirmation popup.
    Node *menu = make_save_menu(ui, {"1:03 - 11/7/2026", ""});
    Node *content = ui.N(ui.find(menu, "Container/Viewport/Content"));
    Node *slot0 = content->children.at(1), *slot1 = content->children.at(2);
    Node *items = ui.node("Item Menu");
    ui.add(items, Comp::ItemMenu);
    Node *grid = ui.path(items, "Container/Left/Scroll View/Viewport/Content");
    Node *item = ui.node("Button Template(Clone)", grid);
    ui.add(item, Comp::Button);
    Node *tab = ui.path(items, "Tabs/Clues");
    ui.add(tab, Comp::Button);
    Node *popup = ui.node("GUI CancelConfirm");
    ui.add(popup, Comp::GuiConfirm);
    Node *ok = ui.path(popup, "Window/OK"), *cancel = ui.path(popup, "Window/Cancel");
    ui.add(ok, Comp::Button);
    ui.add(cancel, Comp::Button);

    // Nothing selected: nothing drawn.
    rt.on_frame(ui);
    CHECK(!frame(slot0) && !frame(item) && !frame(ok));

    ui.selection = slot1;  // an empty slot
    rt.on_frame(ui);
    CHECK(log.has("FEATURE selection_border applied"));
    CHECK(shown(slot1) && !frame(slot0));
    Node *f = frame(slot1);
    CHECK(f->children.size() == 4 && slot1->children.back() == f);
    Node *top = ui.N(ui.find(f, "Top"));
    CHECK(top && ui.has(top, Comp::RawImage) && ui.prop(top, Comp::RawImage, Prop::GraphicRaycastTarget) == 0);
    CHECK(ui.colors.count(top) && ui.colors[top].r > 0.9f && ui.colors[top].b < 0.3f);
    CHECK(top->rect.anchorMin.y == 1 && top->rect.anchorMax.x == 1 && top->rect.sizeDelta.y == 2);
    CHECK(ui.retained.count(slot1));

    // A slot's own buttons keep the slot bordered.
    ui.selection = ui.path(slot0, "Container/Buttons/Load");
    ui.add(ui.selection, Comp::Button);
    rt.on_frame(ui);
    CHECK(shown(slot0) && !shown(slot1) && !ui.retained.count(slot1));

    ui.selection = item;
    rt.on_frame(ui);
    CHECK(shown(item) && !shown(slot0));

    // Evidence tabs and other buttons get none.
    ui.selection = tab;
    rt.on_frame(ui);
    CHECK(!frame(tab) && !shown(item));

    ui.selection = ok;
    rt.on_frame(ui);
    CHECK(shown(ok) && !frame(cancel));
    ui.selection = cancel;
    rt.on_frame(ui);
    CHECK(shown(cancel) && !shown(ok));

    // Back to a bordered object: its frame is reused, never duplicated.
    ui.selection = ok;
    rt.on_frame(ui);
    rt.on_frame(ui);
    int frames = 0;
    for (Node *c : ok->children) frames += c->name == "LTM Selection Frame";
    CHECK(frames == 1 && shown(ok) && !shown(cancel));

    // The popup closing (destroyed) with its button still selected.
    ui.destroy(popup);
    ok->destroyed = true;
    ui.selection = nullptr;
    rt.on_frame(ui);
    CHECK(ui.retained.empty());
    CHECK(log.count("FEATURE selection_border") == 1);
}

TEST(selection_border_switched_off) {
    FakeUi ui;
    MemLog log;
    Settings off = settings();
    off.features["visibility"] = false;
    Runtime rt(off, log);
    CHECK(!rt.wants_frames());
    CHECK(log.count("selection_border") == 0);
    rt.report_disabled();
    CHECK(log.has("FEATURE selection_border disabled"));
    Node *popup = ui.node("GUI Prompt");
    ui.add(popup, Comp::GuiConfirm);
    Node *ok = ui.path(popup, "Window/OK");
    ui.add(ok, Comp::Button);
    ui.selection = ok;
    rt.on_frame(ui);
    CHECK(!ui.find(ok, "LTM Selection Frame"));
}

TEST(save_menu_ties_and_unreadable_dates) {
    FakeUi ui;
    MemLog log;
    Runtime rt(settings(), log);
    Node *menu = make_save_menu(ui, {"10:00 - 3/1/2027", "10:00 - 3/1/2027", "noon on Tuesday"});
    rt.on_instance(ui, Target::SaveMenu, menu);
    rt.on_frame(ui);
    // Same minute: the higher slot number wins. An unreadable date stays as it is.
    CHECK(save_text(ui, menu, 0, "File Name")->text == "Save #1");
    CHECK(save_text(ui, menu, 1, "File Name")->text == save_slot_label(2, true));
    CHECK(save_text(ui, menu, 2, "File Name")->text == "Save #3");
    CHECK(save_text(ui, menu, 2, "Date")->text == "noon on Tuesday");

    // No saves: no marker; a closed menu is left alone.
    Node *empty = make_save_menu(ui, {"", ""});
    rt.on_instance(ui, Target::SaveMenu, empty);
    rt.on_frame(ui);
    CHECK(save_text(ui, empty, 0, "Date")->text == "12/12/2024 - 24:59");
    Node *closed = make_save_menu(ui, {"1:03 - 11/7/2026"});
    closed->active = false;
    rt.on_instance(ui, Target::SaveMenu, closed);
    rt.on_frame(ui);
    CHECK(save_text(ui, closed, 0, "Date")->text == "1:03 - 11/7/2026");
    closed->active = true;
    rt.on_frame(ui);
    CHECK(save_text(ui, closed, 0, "Date")->text == "2026-11-07 01:03");
    CHECK(save_text(ui, closed, 0, "File Name")->text == save_slot_label(1, true));
}

TEST(save_menu_switch_and_mismatch) {
    {
        FakeUi ui;
        MemLog log;
        Settings s = settings();
        s.features["visibility"] = false;
        Runtime rt(s, log);
        Node *menu = make_save_menu(ui, {"1:03 - 11/7/2026"});
        rt.on_instance(ui, Target::SaveMenu, menu);
        rt.on_frame(ui);
        CHECK(save_text(ui, menu, 0, "Date")->text == "1:03 - 11/7/2026");
        CHECK(save_text(ui, menu, 0, "File Name")->text == "Save #1");
    }
    {
        FakeUi ui;
        MemLog log;
        Runtime rt(settings(), log);
        Node *menu = make_save_menu(ui, {"1:03 - 11/7/2026"});
        Node *content = ui.N(ui.find(menu, "Container/Viewport/Content"));
        for (Node *b : content->children) ui.N(ui.find(b, "Container/Date"))->comps.erase(Comp::Tmp);
        rt.on_instance(ui, Target::SaveMenu, menu);
        CHECK(log.has("FEATURE save_menu skipped: 'Container/Date' has no TMP_Text"));
        rt.on_frame(ui);
        CHECK(save_text(ui, menu, 0, "File Name")->text == "Save #1");
    }
}

// --- psychological profile bar after Move -----------------------------------------

TEST(psych_restores_the_bar_after_a_return) {
    psych::Tracker t;
    CHECK(t.check(false).empty());  // nothing before any Move
    t.travel("Beatrice's Room");
    t.loaded("Laefe");              // the arrival dialogue shows the bar
    CHECK(t.check(true).empty());   // shown: nothing to do
    t.travel("Study");
    CHECK(t.check(false).empty());  // the Study never had a bar
    t.travel("Beatrice's Room");
    CHECK(t.pending());
    CHECK(t.check(false) == "Laefe");
    CHECK(!t.pending());
    CHECK(t.check(false).empty());  // once per return
    t.travel("Study");
    t.travel("Beatrice's Room");
    CHECK(t.check(true).empty());   // the story showed a bar itself
    t.travel("Study");
    t.travel("Beatrice's Room");
    CHECK(t.check(false) == "Laefe");  // still remembered
}

TEST(psych_forgets_cleared_locations_and_loaded_games) {
    psych::Tracker t;
    t.loaded("Laefe");  // before any Move: the location is unknown
    t.travel("Hall");
    t.travel("Room");
    t.loaded("Laefe");
    t.cleared();        // the story removed the bar or showed another one
    t.travel("Hall");
    t.travel("Room");
    CHECK(t.check(false).empty());
    t.loaded("Laefe");
    t.loaded("Mira");   // the latest profile counts
    t.travel("Hall");
    t.travel("Room");
    CHECK(t.check(false) == "Mira");
    t.travel("Hall");
    t.reset();          // a game was loaded
    CHECK(!t.pending());
    t.travel("Room");
    CHECK(t.check(false).empty());
    t.travel("");       // an unknown location is never checked
    CHECK(!t.pending());
}

TEST(psych_restores_the_bar_of_a_loaded_save) {
    psych::Tracker t;
    t.travel("Study");
    t.loaded("Mira");
    t.restore("Beatrice's Room", "Laefe");  // a save made there with the bar shown
    CHECK(t.location() == "Beatrice's Room" && t.here() == "Laefe");
    CHECK(t.pending());
    CHECK(t.check(false) == "Laefe");
    t.travel("Study");                     // the Study's bar was from before the load
    CHECK(t.check(false).empty());
    t.travel("Beatrice's Room");
    CHECK(t.check(false) == "Laefe");      // the Move fix works after loading
    t.travel("Study");
    CHECK(t.here().empty());
}

TEST(psych_saved_bars_file) {
    const std::string T(1, char(9)), N(1, char(10)), R(1, char(13));
    psych::SavedBars b;
    b.load("k1" + T + "Laefe" + T + "Room" + N + "bad line" + N + "k2" + T + "Mira" + R + N + "k3" + T + "Mira" + T +
           "Hall" + R + N + "k1" + T + "Laefe" + T + "Study" + N + "k4" + T + "X" + T + "Y");
    CHECK(b.size() == 2);  // the malformed and unfinished lines are ignored
    CHECK(b.find("k1") && b.find("k1")->location == "Study");  // the last line counts
    CHECK(b.find("k3") && b.find("k3")->profile == "Mira" && b.find("k3")->location == "Hall");
    CHECK(!b.find("k4") && !b.find("k2"));
    CHECK(b.add("k3", {"Mira", "Hall"}).empty());  // known
    CHECK(b.add("k5", {"Laefe", "Room"}) == "k5" + T + "Laefe" + T + "Room" + N);
    CHECK(b.add("k6", {"La" + T + "efe", "Room"}).empty());  // would break the line
    CHECK(b.add("", {"Laefe", "Room"}).empty());
    psych::SavedBars again;
    again.load("k5" + T + "Laefe" + T + "Room" + N);
    CHECK(again.find("k5") && again.find("k5")->profile == "Laefe");
}

TEST(psych_save_keys) {
    const char16_t a[] = u"{\"location\":\"Room\"}";
    const char16_t b[] = u"{\"location\":\"Roon\"}";
    std::string ka = psych::save_key(a, sizeof(a) / 2 - 1);
    CHECK(ka.size() == 16);
    CHECK(ka == psych::save_key(a, sizeof(a) / 2 - 1));
    CHECK(ka != psych::save_key(b, sizeof(b) / 2 - 1));
    CHECK(psych::save_key(nullptr, 0) == "cbf29ce484222325");  // FNV-1a offset basis
}

int main() {
    for (auto &t : tests()) {
        int before = g_failures;
        t.second();
        std::printf("%s %s\n", g_failures == before ? "ok  " : "FAIL", t.first);
    }
    std::printf("\n%zu tests, %d checks, %d failures\n", tests().size(), g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}

// --- directional navigation (FR-UI-51) ------------------------------------------

namespace {

const Bounds kScreen{-960, -540, 960, 540};

nav::Item nav_button(int id, int scope, float x, float y, nav::Mode mode = nav::Mode::Automatic, bool wrap = false) {
    nav::Item it;
    it.id = id;
    it.scope = scope;
    it.rect = {x - 100, y - 25, x + 100, y + 25};
    it.mode = mode;
    it.wrap = wrap;
    return it;
}

// The pause menu: a vertical list with wrap-around (scope 1), and the testimony's
// Press/Present buttons in the top screen corners behind it (scope 2).
std::vector<nav::Item> pause_scene() {
    std::vector<nav::Item> items;
    for (int i = 0; i < 6; ++i) items.push_back(nav_button(10 + i, 1, -600, 250 - i * 100.0f, nav::Mode::Vertical, true));
    items.push_back(nav_button(20, 2, -840, 500));
    items.push_back(nav_button(21, 2, 840, 500));
    return items;
}

}  // namespace

TEST(navigation_wraps_within_the_menu) {
    std::vector<nav::Item> items = pause_scene();
    const nav::Item &quit = items[5], &evidence = items[0];
    // Unity's pick (Press, behind the menu) is rejected; the list wraps.
    CHECK(!nav::valid(quit, items[6], kScreen));
    CHECK(nav::pick(quit, nav::Dir::Down, items, kScreen) == 0);
    CHECK(nav::pick(evidence, nav::Dir::Up, items, kScreen) == 5);
    // Ordinary steps are Unity's.
    CHECK(nav::pick(evidence, nav::Dir::Down, items, kScreen) == 1);
    CHECK(nav::valid(evidence, items[1], kScreen));
    // Without wrap-around the edge stays put.
    nav::Item no_wrap = quit;
    no_wrap.wrap = false;
    CHECK(nav::pick(no_wrap, nav::Dir::Down, items, kScreen) == -1);
}

TEST(navigation_wraps_a_horizontal_tab_row) {
    std::vector<nav::Item> items;
    for (int i = 0; i < 3; ++i) items.push_back(nav_button(30 + i, 1, -300 + i * 300.0f, 400, nav::Mode::Horizontal, true));
    items.push_back(nav_button(20, 2, -840, 500));  // Press, top left, another menu
    items.push_back(nav_button(21, 2, 840, 500));   // Present, top right
    CHECK(nav::pick(items[0], nav::Dir::Left, items, kScreen) == 2);
    CHECK(nav::pick(items[2], nav::Dir::Right, items, kScreen) == 0);
    CHECK(nav::pick(items[1], nav::Dir::Right, items, kScreen) == 2);
}

TEST(navigation_rejects_hidden_and_off_screen_targets) {
    nav::Item self = nav_button(1, 1, 0, 0);
    nav::Item off_screen = nav_button(2, 1, 1200, 0);
    CHECK(!nav::valid(self, off_screen, kScreen));
    nav::Item disabled = nav_button(3, 1, 300, 0);
    disabled.interactable = false;
    CHECK(!nav::valid(self, disabled, kScreen));
    nav::Item none = nav_button(4, 1, 300, 0, nav::Mode::None);
    CHECK(!nav::valid(self, none, kScreen));
    CHECK(!nav::valid(self, self, kScreen));
    CHECK(nav::valid(self, nav_button(5, 1, 300, 0), kScreen));
}

TEST(navigation_respects_clipping) {
    // An evidence grid in a scroll view (id 7), viewport x -500..0; a second
    // list's entry clipped away elsewhere in the same menu.
    Bounds viewport{-500, -300, 0, 300};
    nav::Item cell = nav_button(1, 1, -300, 0);
    cell.has_viewport = true;
    cell.viewport = viewport;
    cell.scroll = 7;
    nav::Item below = cell;
    below.id = 2;
    below.rect = {-400, -425, -200, -375};  // scrolled out of view, same scroll view
    nav::Item other = nav_button(3, 1, 300, 0);
    other.has_viewport = true;
    other.viewport = {400, -300, 800, 300};  // clipped away in another view
    other.scroll = 8;
    CHECK(nav::valid(cell, below, kScreen));   // lists still scroll
    CHECK(!nav::valid(cell, other, kScreen));  // never into a hidden entry elsewhere
    std::vector<nav::Item> items = {cell, below, other};
    CHECK(nav::pick(cell, nav::Dir::Right, items, kScreen) == -1);  // edge: stay
    CHECK(nav::pick(cell, nav::Dir::Down, items, kScreen) == 1);
}

TEST(navigation_steps_through_save_slots_with_wrap) {
    CHECK(nav::step_wrapping(0, 5, true) == 1);
    CHECK(nav::step_wrapping(4, 5, true) == 0);
    CHECK(nav::step_wrapping(0, 5, false) == 4);
    CHECK(nav::step_wrapping(3, 5, false) == 2);
    CHECK(nav::step_wrapping(0, 1, true) == -1);
    CHECK(nav::step_wrapping(-1, 5, true) == -1);
}

TEST(navigation_wraps_the_evidence_grid) {
    // 3 columns, 2 full rows and one item in the third row (index = row*3+col).
    std::vector<Bounds> cells;
    for (int i = 0; i < 7; ++i) {
        float x = (i % 3) * 110.0f, y = -(i / 3) * 110.0f;
        cells.push_back({x, y - 100, x + 100, y});
    }
    CHECK(nav::grid_step(cells, 0, nav::Dir::Right) == 1);
    CHECK(nav::grid_step(cells, 2, nav::Dir::Right) == 0);  // row wraps
    CHECK(nav::grid_step(cells, 3, nav::Dir::Left) == 5);   // row wraps
    CHECK(nav::grid_step(cells, 4, nav::Dir::Left) == 3);
    CHECK(nav::grid_step(cells, 0, nav::Dir::Up) == 6);     // column wraps to its bottom
    CHECK(nav::grid_step(cells, 1, nav::Dir::Up) == 6);     // no such column in the last row: its last item
    CHECK(nav::grid_step(cells, 2, nav::Dir::Up) == 6);
    CHECK(nav::grid_step(cells, 6, nav::Dir::Down) == 0);   // and back to the top
    CHECK(nav::grid_step(cells, 4, nav::Dir::Down) == 6);   // likewise going down
    CHECK(nav::grid_step(cells, 5, nav::Dir::Down) == 6);
    CHECK(nav::grid_step(cells, 5, nav::Dir::Up) == 2);
    CHECK(nav::grid_step(cells, 6, nav::Dir::Up) == 3);
    CHECK(nav::grid_step(cells, 1, nav::Dir::Down) == 4);
    CHECK(nav::grid_step(cells, 6, nav::Dir::Left) == -1);  // alone in its row: stay
    CHECK(nav::grid_step(cells, 9, nav::Dir::Left) == -1);
    cells.push_back({110, -320, 210, -220});                // two items in the last row
    CHECK(nav::grid_step(cells, 5, nav::Dir::Down) == 7);   // the last one, not the first
    CHECK(nav::grid_step(cells, 2, nav::Dir::Up) == 7);
    CHECK(nav::grid_step(cells, 3, nav::Dir::Down) == 6);
    cells.resize(3);
    CHECK(nav::grid_step(cells, 1, nav::Dir::Down) == -1);  // a single row: stay
    CHECK(nav::grid_step(cells, 1, nav::Dir::Up) == -1);
}

TEST(navigation_leaves_explicit_links_alone) {
    CHECK(!nav::corrects(nav_button(1, 1, 0, 0, nav::Mode::Explicit)));
    CHECK(!nav::corrects(nav_button(1, 1, 0, 0, nav::Mode::None)));
    CHECK(nav::corrects(nav_button(1, 1, 0, 0, nav::Mode::Automatic)));
    CHECK(nav::corrects(nav_button(1, 1, 0, 0, nav::Mode::Vertical)));
    CHECK(nav::corrects(nav_button(1, 1, 0, 0, nav::Mode::Horizontal)));
}

TEST(investigation_shortcut_targets_the_named_option) {
    std::vector<std::string> toolbar = {"Examine", "Talk", "Move", "Present", "Menus"};
    CHECK(nav::shortcut_target(toolbar, "Menus") == 4);
    CHECK(nav::shortcut_target(toolbar, "Back") == -1);  // B does nothing on the toolbar
    std::vector<std::string> talk = {"About the case", " back ", "Witness"};
    CHECK(nav::shortcut_target(talk, "Back") == 1);      // case and spaces ignored
    CHECK(nav::shortcut_target(talk, "Menus") == -1);
    CHECK(nav::shortcut_target({"Back", "Back"}, "Back") == -1);  // ambiguous: nothing
    CHECK(nav::shortcut_target({}, "Menus") == -1);
    CHECK(nav::shortcut_target({"Menu"}, "Menus") == -1);
    CHECK(nav::shortcut_target({"Backstory"}, "Back") == -1);
    CHECK(nav::shortcut_target({"Topic", "<b>Back</b>"}, "Back") == 1);  // a shown text with tags
}

TEST(investigation_choice_keeps_the_option_used_last) {
    const std::vector<std::string> shown = {"Examine", "Talk", "Move", "Present", "Menus"};
    nav::OptionMemory m;
    // The game's default first, then the player moves to Talk: no restore.
    CHECK(m.frame(true, "Examine", shown) == -1);
    CHECK(m.frame(true, "Talk", shown) == -1);
    CHECK(m.remembered() == "Talk");
    // Talk opens its topics; Back returns with the game's default selected.
    CHECK(m.frame(false, "", shown) == -1);
    CHECK(m.frame(true, "Examine", shown) == 1);
    CHECK(m.frame(true, "Talk", shown) == -1);  // selected now
    // The game selecting its default a frame late is undone too.
    CHECK(m.frame(true, "Examine", shown) == 1);
    for (int i = 0; i < nav::OptionMemory::kRestoreFrames; ++i) m.frame(true, "Talk", shown);
    // After the window, moving is the player's: remembered, never undone.
    CHECK(m.frame(true, "Move", shown) == -1);
    CHECK(m.frame(true, "Present", shown) == -1);
    CHECK(m.remembered() == "Present");
    // A frame without a selection counts as leaving; the same option back is a no-op.
    CHECK(m.frame(false, "", shown) == -1);
    CHECK(m.frame(true, "Present", shown) == -1);
}

TEST(investigation_choice_memory_waits_for_the_options) {
    // As traced in game: on returning, the new list's first frame has the
    // selection but no option names yet.
    const std::vector<std::string> shown = {"Examine", "Talk", "Move", "Present", "Menus"};
    const std::vector<std::string> unnamed = {"", "", "", "", ""};
    nav::OptionMemory m;
    m.frame(true, "Talk", shown);
    m.frame(false, "", shown);
    CHECK(m.frame(true, "", unnamed) == -1);
    CHECK(m.remembered() == "Talk");
    CHECK(m.frame(true, "", {}) == -1);
    CHECK(m.frame(true, "Examine", shown) == 1);
    CHECK(m.frame(true, "Talk", shown) == -1);
    // Options that never get names: the memory gives up waiting, keeps the name.
    nav::OptionMemory never;
    never.frame(true, "Talk", shown);
    never.frame(false, "", shown);
    for (int i = 0; i <= nav::OptionMemory::kSetupFrames; ++i) CHECK(never.frame(true, "", unnamed) == -1);
    CHECK(never.frame(true, "Examine", shown) == -1);
    CHECK(never.remembered() == "Examine");
}

TEST(investigation_choice_memory_forgets) {
    const std::vector<std::string> shown = {"Examine", "Talk", "Move", "Present", "Menus"};
    nav::OptionMemory m;
    m.frame(true, "Move", shown);
    m.frame(false, "", shown);
    m.forget();  // travelled to another location
    CHECK(m.frame(true, "Examine", shown) == -1);
    CHECK(m.remembered() == "Examine");
    // An option that is no longer shown: the game's choice stays and is remembered.
    nav::OptionMemory gone;
    gone.frame(true, "Present", shown);
    gone.frame(false, "", shown);
    CHECK(gone.frame(true, "Examine", {"Examine", "Talk", "Move", "Menus"}) == -1);
    CHECK(gone.frame(true, "Examine", {"Examine", "Talk", "Move", "Menus"}) == -1);
    CHECK(gone.remembered() == "Examine");
    // Nothing remembered: nothing restored.
    nav::OptionMemory fresh;
    fresh.frame(false, "", shown);
    CHECK(fresh.frame(true, "Examine", shown) == -1);
}

TEST(investigation_choice_memory_matches_names_loosely) {
    const std::vector<std::string> shown = {"Examine", "Talk", "Move", "Present", "Menus"};
    // Start opening the menus doesn't count as choosing Menus: the option
    // selected before stays remembered.
    nav::OptionMemory m;
    m.frame(true, "Talk", shown);
    m.frame(false, "", shown);  // the pause menu has the focus
    CHECK(m.frame(true, "Examine", shown) == 1);
    // Names are matched without case and tags.
    nav::OptionMemory tags;
    tags.frame(true, "<b>Talk</b>", shown);
    tags.frame(false, "", shown);
    CHECK(tags.frame(true, "Examine", {"Examine", " talk "}) == 1);
    CHECK(tags.frame(true, "TALK", {"Examine", " talk "}) == -1);
}

TEST(evidence_menu_cancelled_returns_to_the_choice) {
    // In the menu, B, the menu closes and leaves nothing selected: the
    // restore is due until something is selected.
    nav::MenuReturn r;
    CHECK(!r.frame(true, false, false));
    CHECK(!r.frame(true, true, false));
    CHECK(r.frame(false, false, true));
    CHECK(r.frame(false, false, true));
    CHECK(!r.frame(false, false, false));  // the option is selected again
    CHECK(!r.frame(false, false, true));
    // B and the menu closing in the same frame.
    nav::MenuReturn same;
    same.frame(true, false, false);
    CHECK(same.frame(false, true, true));
    // The menu closing after its animation (more than half a second, traced
    // in game).
    nav::MenuReturn late;
    late.frame(true, true, false);
    for (int i = 0; i < 60; ++i) late.frame(true, false, false);
    CHECK(late.frame(false, false, true));
}

TEST(evidence_menu_left_otherwise_doesnt_return) {
    // Presenting: the menu closes without Cancel.
    nav::MenuReturn present;
    present.frame(true, false, false);
    CHECK(!present.frame(false, false, true));
    CHECK(!present.frame(false, false, true));
    // Cancel, but the game selects something itself (a choice built anew).
    nav::MenuReturn rebuilt;
    rebuilt.frame(true, true, false);
    CHECK(!rebuilt.frame(false, false, false));
    CHECK(!rebuilt.frame(false, false, true));
    // Cancel long before the menu closes (a picture viewer closed with B).
    nav::MenuReturn old;
    old.frame(true, true, false);
    for (int i = 0; i <= nav::MenuReturn::kCancelFrames; ++i) old.frame(true, false, false);
    CHECK(!old.frame(false, false, true));
    // The restore is due for a limited time only.
    nav::MenuReturn expires;
    expires.frame(true, true, false);
    for (int i = 0; i < nav::MenuReturn::kReturnFrames; ++i) CHECK(expires.frame(false, false, true));
    CHECK(!expires.frame(false, false, true));
    // Cancel closed something inside the menu: the selection moved on, then
    // the menu closed by presenting.
    nav::MenuReturn inside;
    inside.frame(true, true, false);
    inside.moved();
    inside.frame(true, false, false);
    CHECK(!inside.frame(false, false, true));
    // Travelling forgets the Cancel.
    nav::MenuReturn forgot;
    forgot.frame(true, true, false);
    forgot.forget();
    CHECK(!forgot.frame(false, false, true));
}

TEST(save_returns_to_the_slot) {
    using At = nav::SaveReturn::At;
    // Saved: the popup, then the game selects the slot's Save button.
    nav::SaveReturn r;
    CHECK(!r.frame(At::SlotButton));  // no save yet
    r.saved();
    CHECK(!r.frame(At::Popup));
    CHECK(!r.frame(At::Nothing));
    CHECK(r.frame(At::SlotButton));
    CHECK(!r.armed());
    CHECK(!r.frame(At::SlotButton));  // once only
    // Straight to the slot button, no popup in between.
    nav::SaveReturn direct;
    direct.saved();
    CHECK(direct.frame(At::SlotButton));
}

TEST(save_return_ends_elsewhere) {
    using At = nav::SaveReturn::At;
    // The game already selects the slot.
    nav::SaveReturn slot;
    slot.saved();
    CHECK(!slot.frame(At::Popup));
    CHECK(!slot.frame(At::Slot));
    CHECK(!slot.frame(At::SlotButton));
    // The menu closed after saving: a later save menu is left alone.
    nav::SaveReturn closed;
    closed.saved();
    CHECK(!closed.frame(At::Other));
    CHECK(!closed.frame(At::SlotButton));
    // A popup left open for too long.
    nav::SaveReturn stale;
    stale.saved();
    for (int i = 0; i < nav::SaveReturn::kFrames; ++i) CHECK(!stale.frame(At::Popup));
    CHECK(!stale.armed());
    CHECK(!stale.frame(At::SlotButton));
}

TEST(seen_lines_load_and_add) {
    skip::SeenLines seen;
    seen.load("ep1|line:a\r\n\nep1|line:b\nep1|line:unfinished");
    CHECK(seen.size() == 2);
    CHECK(seen.contains("ep1|line:a") && seen.contains("ep1|line:b"));
    CHECK(!seen.contains("ep1|line:unfinished"));  // an interrupted write
    CHECK(seen.add("ep2|line:a"));
    CHECK(!seen.add("ep2|line:a"));  // already known: not appended again
    CHECK(!seen.add(""));
    CHECK(seen.contains("ep2|line:a") && !seen.contains("ep3|line:a"));
    skip::SeenLines empty;
    empty.load("");
    CHECK(empty.size() == 0);
}

TEST(seen_line_keys) {
    CHECK(skip::line_key("Case1", "line:0a1b") == "Case1|line:0a1b");
    CHECK(skip::line_key("", "line:0a1b") == "|line:0a1b");
    CHECK(skip::line_key("Case1", "").empty());  // no id: never recorded
    CHECK(skip::line_key("a\nb", "line:x\r") == "a b|line:x ");
}

TEST(skip_decides_one_step_per_frame) {
    skip::LineState s;
    s.held = s.has_line = s.seen = s.skippable_box = s.can_continue = true;
    s.typing = true;
    CHECK(skip::decide(s) == skip::Action::None);  // not taking input yet
    s.awaiting = true;
    CHECK(skip::decide(s) == skip::Action::FinishText);
    s.typing = false;
    CHECK(skip::decide(s) == skip::Action::Advance);
    s.can_continue = false;
    CHECK(skip::decide(s) == skip::Action::None);  // nothing to continue to (as A)
    s.can_continue = true;
    s.advanced = true;
    CHECK(skip::decide(s) == skip::Action::None);  // continued once per line
    s.advanced = false;
    auto without = [&](bool skip::LineState::*flag, bool value) {
        skip::LineState t = s;
        t.*flag = value;
        return skip::decide(t);
    };
    CHECK(without(&skip::LineState::held, false) == skip::Action::None);
    CHECK(without(&skip::LineState::seen, false) == skip::Action::None);       // unread line
    CHECK(without(&skip::LineState::no_skip, true) == skip::Action::None);     // the game's no-skip tag
    CHECK(without(&skip::LineState::skippable_box, false) == skip::Action::None);  // testimony
    CHECK(without(&skip::LineState::has_line, false) == skip::Action::None);   // a choice or other screen
}
