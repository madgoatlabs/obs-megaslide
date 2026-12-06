// OBS Megaslide -- a directory-driven slideshow source for OBS.
//
// Slide order is computed by sequencer.hpp. This file is the OBS integration:
// it feeds that order through OBS transition sources (cut/fade/swipe/slide plus
// aspect scaling) and handles the source properties, timing and rescanning.
//
// Copyright (C) 2026  triggur
// SPDX-License-Identifier: GPL-2.0-or-later
#include <obs-module.h>
#include <util/platform.h>

#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "sequencer.hpp"

extern "C" {
#include <plugin-support.h>
}

// ---- settings keys ------------------------------------------------------
#define S_ROOT        "root"
#define S_SLIDE_TIME  "slide_time"      // ms on screen (per image)
#define S_TR_SPEED    "transition_speed"  // ms
#define S_TR_CUT      "tr_cut"
#define S_TR_FADE     "tr_fade"
#define S_TR_SWIPE    "tr_swipe"
#define S_TR_SLIDE    "tr_slide"
#define S_UPSCALE     "upscale_small"   // enlarge small images to fit (else native, centered)
#define S_BEHAVIOR    "playback_behavior"

#define BEHAVIOR_ALWAYS  "always_play"
#define BEHAVIOR_PAUSE   "pause_unpause"
#define BEHAVIOR_STOP    "stop_restart"

static const double RESCAN_INTERVAL = 3.0;   // seconds between tree re-scans

// a single enabled transition type: its OBS source + whether it's an instant cut
struct Trans {
    std::string key;            // "cut"/"fade"/"swipe"/"slide"
    obs_source_t *src = nullptr;
    bool is_cut = false;
};

enum class HideMode { Always, Pause, Stop };

struct megaslide {
    obs_source_t *self = nullptr;

    std::mutex mtx;

    // config
    std::string root_path;
    float slide_time = 8.0f;    // seconds on screen (incl. fade for non-cut)
    uint32_t tr_speed = 700;    // ms
    obs_transition_scale_type scale_type = OBS_TRANSITION_SCALE_MAX_ONLY;
    uint32_t cx = 1920, cy = 1080;
    HideMode hide_mode = HideMode::Always;

    // transition pool + which one is on screen
    std::vector<Trans> transitions;
    size_t tr_cursor = 0;
    obs_source_t *active = nullptr;   // currently-rendered transition (not owned beyond `transitions`)

    // the two most recent image sources (keep both alive through an animation)
    obs_source_t *showing = nullptr;
    obs_source_t *prev = nullptr;

    // sequencing
    mega::Registry registry;
    std::shared_ptr<mega::Directory> root;
    std::deque<std::string> pending;    // queued image paths (handles _slide bursts)

    float elapsed = 0.0f;
    float rescan_elapsed = 0.0f;
    bool active_on_screen = true;       // source shown in a scene
};

// ---- helpers ------------------------------------------------------------

static const char *transition_id_for(const std::string &key)
{
    if (key == "cut") return "cut_transition";
    if (key == "swipe") return "swipe_transition";
    if (key == "slide") return "slide_transition";
    return "fade_transition";
}

static obs_source_t *create_image_source(const std::string &path)
{
    obs_data_t *settings = obs_data_create();
    obs_data_set_string(settings, "file", path.c_str());
    obs_data_set_bool(settings, "unload", false);
    obs_source_t *src = obs_source_create_private("image_source", nullptr, settings);
    obs_data_release(settings);
    return src;
}

// (re)build the transition pool to match the enabled checkboxes. Caller holds mtx.
static void rebuild_transitions(struct megaslide *ms, obs_data_t *settings)
{
    std::vector<std::string> wanted;
    if (obs_data_get_bool(settings, S_TR_CUT)) wanted.push_back("cut");
    if (obs_data_get_bool(settings, S_TR_FADE)) wanted.push_back("fade");
    if (obs_data_get_bool(settings, S_TR_SWIPE)) wanted.push_back("swipe");
    if (obs_data_get_bool(settings, S_TR_SLIDE)) wanted.push_back("slide");
    if (wanted.empty()) wanted.push_back("cut");   // none checked -> quietly fall back to Cut

    // tear down the old pool
    for (auto &t : ms->transitions) {
        if (t.src) {
            obs_source_remove_active_child(ms->self, t.src);
            obs_source_release(t.src);
        }
    }
    ms->transitions.clear();
    ms->active = nullptr;
    ms->tr_cursor = 0;

    for (auto &key : wanted) {
        Trans t;
        t.key = key;
        t.is_cut = (key == "cut");
        t.src = obs_source_create_private(transition_id_for(key), nullptr, nullptr);
        if (!t.src) continue;
        obs_source_add_active_child(ms->self, t.src);
        obs_transition_set_size(t.src, ms->cx, ms->cy);
        obs_transition_set_alignment(t.src, OBS_ALIGN_CENTER);
        obs_transition_set_scale_type(t.src, ms->scale_type);
        ms->transitions.push_back(t);
    }
    if (!ms->transitions.empty()) ms->active = ms->transitions.front().src;
}

// pick the transition for this advance. Caller holds mtx.
static Trans *choose_transition(struct megaslide *ms)
{
    if (ms->transitions.empty()) return nullptr;
    size_t idx = ms->tr_cursor % ms->transitions.size();   // round-robin through the checked set
    ms->tr_cursor++;
    return &ms->transitions[idx];
}

// show `path` using the next transition. Caller holds mtx.
static void do_transition(struct megaslide *ms, const std::string &path)
{
    obs_source_t *next = create_image_source(path);
    if (!next) return;
    Trans *t = choose_transition(ms);
    if (!t) {
        obs_source_release(next);
        return;
    }
    if (t->is_cut) {
        obs_transition_set(t->src, next);
    } else {
        // Point this transition's "from" at the current image (we may have just
        // round-robined to a different transition), then animate across to next.
        if (ms->showing)
            obs_transition_set(t->src, ms->showing);
        obs_transition_start(t->src, OBS_TRANSITION_MODE_AUTO, ms->tr_speed, next);
    }
    ms->active = t->src;

    if (ms->prev)
        obs_source_release(ms->prev);
    ms->prev = ms->showing;
    ms->showing = next;
}

// rebuild the tree, preserving cursors. Caller holds mtx.
static void rescan_tree(struct megaslide *ms)
{
    if (ms->root_path.empty()) {
        ms->root.reset();
        ms->registry.clear();
        return;
    }
    mega::Registry newreg;
    mega::Warnings w;
    std::shared_ptr<mega::Directory> newroot;
    if (ms->root)
        newroot = mega::rescan(ms->root_path, ms->registry, newreg, w);
    else
        newroot = mega::build(ms->root_path, newreg, w);
    ms->root = newroot;
    ms->registry = std::move(newreg);
    for (auto &msg : w) {
        if (msg.find("ALIAS") != std::string::npos)
            obs_log(LOG_WARNING, "[megaslide] %s", msg.c_str());
    }
}

// advance to the next image. Caller holds mtx.
static void advance(struct megaslide *ms)
{
    if (ms->pending.empty() && ms->root) {
        auto burst = ms->root->next_slide();
        for (auto &p : burst) ms->pending.push_back(p);
    }
    if (ms->pending.empty()) return;        // nothing to show -- hold current frame
    std::string path = ms->pending.front();
    ms->pending.pop_front();
    do_transition(ms, path);
}

// ---- source callbacks ---------------------------------------------------

static const char *ss_getname(void *)
{
    return "Megaslide";
}

static void ss_update(void *data, obs_data_t *settings)
{
    auto *ms = static_cast<struct megaslide *>(data);
    std::lock_guard<std::mutex> lock(ms->mtx);

    ms->root_path = obs_data_get_string(settings, S_ROOT);
    ms->tr_speed = (uint32_t)obs_data_get_int(settings, S_TR_SPEED);

    // Overall fit/stretch/crop is the scene item's job; the one per-image choice
    // OBS can't make for us is whether to enlarge images smaller than the frame.
    ms->scale_type = obs_data_get_bool(settings, S_UPSCALE) ? OBS_TRANSITION_SCALE_ASPECT
                                                            : OBS_TRANSITION_SCALE_MAX_ONLY;

    struct obs_video_info ovi;          // render at the OBS canvas resolution
    if (obs_get_video_info(&ovi)) {
        ms->cx = ovi.base_width;
        ms->cy = ovi.base_height;
    }

    std::string behavior = obs_data_get_string(settings, S_BEHAVIOR);
    if (behavior == BEHAVIOR_PAUSE) ms->hide_mode = HideMode::Pause;
    else if (behavior == BEHAVIOR_STOP) ms->hide_mode = HideMode::Stop;
    else ms->hide_mode = HideMode::Always;

    rebuild_transitions(ms, settings);
    rescan_tree(ms);

    // on-screen dwell: non-instant transitions overlap the fade, so add its duration
    bool only_cut = true;
    for (auto &t : ms->transitions) {
        if (!t.is_cut) only_cut = false;
    }
    int dwell = (int)obs_data_get_int(settings, S_SLIDE_TIME);
    if (dwell < 50) dwell = 50;
    if (!only_cut) dwell += (int)ms->tr_speed;
    ms->slide_time = (float)dwell / 1000.0f;

    // reset playback so the first image shows promptly on the next tick
    ms->pending.clear();
    ms->elapsed = ms->slide_time + 1.0f;
    ms->rescan_elapsed = 0.0f;
}

static void *ss_create(obs_data_t *settings, obs_source_t *source)
{
    auto *ms = new megaslide();
    ms->self = source;
    ss_update(ms, settings);
    return ms;
}

static void ss_destroy(void *data)
{
    auto *ms = static_cast<struct megaslide *>(data);
    {
        std::lock_guard<std::mutex> lock(ms->mtx);
        for (auto &t : ms->transitions) {
            if (t.src) {
                obs_source_remove_active_child(ms->self, t.src);
                obs_source_release(t.src);
            }
        }
        if (ms->showing) obs_source_release(ms->showing);
        if (ms->prev) obs_source_release(ms->prev);
    }
    delete ms;
}

static void ss_defaults(obs_data_t *settings)
{
    obs_data_set_default_int(settings, S_SLIDE_TIME, 8000);
    obs_data_set_default_int(settings, S_TR_SPEED, 700);
    obs_data_set_default_bool(settings, S_TR_FADE, true);
    obs_data_set_default_bool(settings, S_TR_CUT, false);
    obs_data_set_default_bool(settings, S_TR_SWIPE, false);
    obs_data_set_default_bool(settings, S_TR_SLIDE, false);
    obs_data_set_default_bool(settings, S_UPSCALE, false);
    obs_data_set_default_string(settings, S_BEHAVIOR, BEHAVIOR_ALWAYS);
}

static obs_properties_t *ss_properties(void *)
{
    obs_properties_t *p = obs_properties_create();

    obs_properties_add_path(p, S_ROOT, "Image root folder", OBS_PATH_DIRECTORY, nullptr, nullptr);

    obs_properties_add_bool(p, S_UPSCALE, "Enlarge small images to fit (else shown at native size, centered)");

    obs_property_t *beh = obs_properties_add_list(p, S_BEHAVIOR, "Visibility Behavior", OBS_COMBO_TYPE_LIST,
                                                  OBS_COMBO_FORMAT_STRING);
    obs_property_list_add_string(beh, "Always play even when not visible", BEHAVIOR_ALWAYS);
    obs_property_list_add_string(beh, "Pause when not visible, unpause when visible", BEHAVIOR_PAUSE);
    obs_property_list_add_string(beh, "Stop when not visible, restart when visible", BEHAVIOR_STOP);

    obs_property_t *st = obs_properties_add_int(p, S_SLIDE_TIME, "Time per image", 50, 3600000, 50);
    obs_property_int_set_suffix(st, " ms");

    obs_property_t *ts = obs_properties_add_int(p, S_TR_SPEED, "Transition speed", 0, 3600000, 50);
    obs_property_int_set_suffix(ts, " ms");

    // transition checkboxes -- check several to vary the wipe each slide
    obs_properties_add_bool(p, S_TR_CUT, "Transition: Cut");
    obs_properties_add_bool(p, S_TR_FADE, "Transition: Fade");
    obs_properties_add_bool(p, S_TR_SWIPE, "Transition: Swipe");
    obs_properties_add_bool(p, S_TR_SLIDE, "Transition: Slide");

    return p;
}

static void ss_video_tick(void *data, float seconds)
{
    auto *ms = static_cast<struct megaslide *>(data);
    std::lock_guard<std::mutex> lock(ms->mtx);

    ms->rescan_elapsed += seconds;
    if (ms->rescan_elapsed >= RESCAN_INTERVAL) {
        ms->rescan_elapsed = 0.0f;
        rescan_tree(ms);
    }

    if (ms->transitions.empty() || ms->slide_time <= 0.0f) return;
    // Pause and Stop both hold while hidden; Stop additionally restarts on show (see ss_activate).
    if (ms->hide_mode != HideMode::Always && !ms->active_on_screen) return;

    ms->elapsed += seconds;
    if (ms->elapsed > ms->slide_time) {
        ms->elapsed -= ms->slide_time;
        advance(ms);
    }
}

static void ss_video_render(void *data, gs_effect_t *effect)
{
    auto *ms = static_cast<struct megaslide *>(data);
    obs_source_t *tr = nullptr;
    {
        std::lock_guard<std::mutex> lock(ms->mtx);
        if (ms->active) tr = obs_source_get_ref(ms->active);
    }
    if (tr) {
        obs_source_video_render(tr);
        obs_source_release(tr);
    }
    UNUSED_PARAMETER(effect);
}

static uint32_t ss_width(void *data)
{
    auto *ms = static_cast<struct megaslide *>(data);
    return ms->active ? ms->cx : 0;
}

static uint32_t ss_height(void *data)
{
    auto *ms = static_cast<struct megaslide *>(data);
    return ms->active ? ms->cy : 0;
}

static void ss_activate(void *data)
{
    auto *ms = static_cast<struct megaslide *>(data);
    std::lock_guard<std::mutex> lock(ms->mtx);
    ms->active_on_screen = true;

    if (ms->hide_mode == HideMode::Stop) {
        // restart from the top: a fresh build resets every directory's cursor
        ms->pending.clear();
        ms->root.reset();
        ms->registry.clear();
        rescan_tree(ms);
        ms->elapsed = ms->slide_time + 1.0f;   // show the first image right away
    }
}

static void ss_deactivate(void *data)
{
    auto *ms = static_cast<struct megaslide *>(data);
    std::lock_guard<std::mutex> lock(ms->mtx);
    ms->active_on_screen = false;
}

static void ss_enum_sources(void *data, obs_source_enum_proc_t cb, void *param)
{
    auto *ms = static_cast<struct megaslide *>(data);
    std::lock_guard<std::mutex> lock(ms->mtx);
    for (auto &t : ms->transitions) {
        if (t.src) cb(ms->self, t.src, param);
    }
}

// Required because the source is OBS_SOURCE_COMPOSITE. Images are silent, so we
// render no audio.
static bool ss_audio_render(void *, uint64_t *, struct obs_source_audio_mix *, uint32_t, size_t, size_t)
{
    return false;
}

// ---- registration -------------------------------------------------------

static struct obs_source_info megaslide_info = {};

extern "C" {

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE(PLUGIN_NAME, "en-US")

MODULE_EXPORT const char *obs_module_description(void)
{
    return "Megaslide -- directory-driven slideshow source with fine-grained control over playback order";
}

MODULE_EXPORT bool obs_module_load(void)
{
    megaslide_info.id = "megaslide_source";
    megaslide_info.type = OBS_SOURCE_TYPE_INPUT;
    megaslide_info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_COMPOSITE;
    megaslide_info.get_name = ss_getname;
    megaslide_info.create = ss_create;
    megaslide_info.destroy = ss_destroy;
    megaslide_info.update = ss_update;
    megaslide_info.get_defaults = ss_defaults;
    megaslide_info.get_properties = ss_properties;
    megaslide_info.activate = ss_activate;
    megaslide_info.deactivate = ss_deactivate;
    megaslide_info.video_tick = ss_video_tick;
    megaslide_info.video_render = ss_video_render;
    megaslide_info.get_width = ss_width;
    megaslide_info.get_height = ss_height;
    megaslide_info.enum_active_sources = ss_enum_sources;
    megaslide_info.audio_render = ss_audio_render;
    megaslide_info.icon_type = OBS_ICON_TYPE_SLIDESHOW;
    obs_register_source(&megaslide_info);

    obs_log(LOG_INFO, "megaslide loaded (version %s)", PLUGIN_VERSION);
    return true;
}

MODULE_EXPORT void obs_module_unload(void)
{
    obs_log(LOG_INFO, "megaslide unloaded");
}

}  // extern "C"
