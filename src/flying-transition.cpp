/*
FlyingLayers for OBS Studio
Copyright (C) 2026 YearNorth

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

#include "flying-transition.h"

#include "effect.h"
#include "layout.h"
#include "strings.h"

#include <obs-module.h>
#include <plugin-support.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <initializer_list>
#include <mutex>
#include <utility>
#include <vector>

namespace {

// ---- Settings ---------------------------------------------------------------

constexpr const char *kEasing = "easing";
constexpr const char *kBezierX1 = "bezier_x1";
constexpr const char *kBezierY1 = "bezier_y1";
constexpr const char *kBezierX2 = "bezier_x2";
constexpr const char *kBezierY2 = "bezier_y2";
constexpr const char *kTimingMode = "timing_mode";
constexpr const char *kCascade = "cascade";
constexpr const char *kCascadeOrder = "cascade_order";
constexpr const char *kExitPortion = "exit_portion";
constexpr const char *kEnterPortion = "enter_portion";
constexpr const char *kEnterEffect = "enter_effect";
constexpr const char *kExitEffect = "exit_effect";
constexpr const char *kSlideEdge = "slide_edge";
constexpr const char *kMotionFade = "motion_fade";
constexpr const char *kMotionBlur = "motion_blur";
constexpr const char *kShutterAngle = "shutter_angle";

// How a layer that is only in one of the two scenes comes in or goes out.
// Values are stored in the settings: only append.
enum class Appear : int {
	Fade = 0,
	Zoom,
	Slide,
	Cut,
	Wipe,
};

// Order in which layers start when the cascade is on.
enum class CascadeOrder : int {
	StackUp = 0, // bottom layer first
	StackDown,   // top layer first
	LeftToRight,
	RightToLeft,
	TopToBottom,
	BottomToTop,
};

enum class Role {
	Fly,
	Enter,
	Exit,
};

struct Settings {
	fl::Easing easing = fl::Easing::EaseInOut;
	fl::Bezier bezier;
	fl::CurveEnds ends; // from easing and bezier
	fl::Timing timing;
	CascadeOrder cascadeOrder = CascadeOrder::StackUp;
	Appear enter = Appear::Fade;
	Appear exit = Appear::Fade;
	fl::Edge edge = fl::Edge::Auto;
	bool motionFade = true;
	bool motionBlur = false;
	float shutter = 0.5f; // share of a frame interval the shutter is open (180 degrees)
};

// ---- Scene items ----------------------------------------------------------

// A layer of the transition: the scene item in scene A and in scene B
// (either can be missing). Holds a reference to each item.
struct PlannedLayer {
	obs_sceneitem_t *a = nullptr;
	obs_sceneitem_t *b = nullptr;
	// When a side of the transition is a single source instead of a
	// scene, that source is one full-frame layer (referenced here).
	obs_source_t *wholeA = nullptr;
	obs_source_t *wholeB = nullptr;
	gs_texrender_t *content = nullptr; // the layer's own texture, kept for the whole transition
};

// What one scene item looks like right now.
struct LayerState {
	obs_source_t *source = nullptr; // not owned: kept alive by the item
	fl::Layout layout;
	bool nestedScene = false; // drawn through a texture so it is clipped like OBS does
};

// One layer for the current frame.
struct FrameLayer {
	Role role = Role::Fly;
	LayerState a;
	LayerState b;
	fl::Window window;
	size_t plan = 0; // index in the plan

	const LayerState &shown() const { return role == Role::Exit ? a : b; }
};

bool collectItem(obs_scene_t *, obs_sceneitem_t *item, void *param)
{
	obs_sceneitem_addref(item);
	static_cast<std::vector<obs_sceneitem_t *> *>(param)->push_back(item);
	return true;
}

// How a transition shows a single source: its size, scaling and alignment.
struct Frame {
	float width = 0.0f;
	float height = 0.0f;
	obs_transition_scale_type scaleType = OBS_TRANSITION_SCALE_MAX_ONLY;
	uint32_t alignment = OBS_ALIGN_LEFT | OBS_ALIGN_TOP;
};

bool readWholeSource(obs_source_t *source, const Frame &frame, LayerState &out)
{
	if (!source || !fl::fitLayout(obs_source_get_width(source), obs_source_get_height(source), frame.width,
				      frame.height, frame.scaleType, frame.alignment, out.layout))
		return false;
	out.source = source;
	out.nestedScene = false;
	return true;
}

bool readLayer(obs_sceneitem_t *item, LayerState &out)
{
	if (!item || !obs_sceneitem_visible(item) || !obs_sceneitem_get_scene(item))
		return false;

	obs_source_t *source = obs_sceneitem_get_source(item);
	if (!source)
		return false;

	obs_transform_info info;
	obs_sceneitem_get_info2(item, &info);
	obs_sceneitem_crop crop;
	obs_sceneitem_get_crop(item, &crop);

	if (!fl::computeLayout(info, crop, obs_source_get_width(source), obs_source_get_height(source), out.layout))
		return false;

	out.source = source;
	out.nestedScene = obs_source_get_type(source) == OBS_SOURCE_TYPE_SCENE && !obs_sceneitem_is_group(item);
	return true;
}

// Applies an entry/exit effect. `away` is 0 with the layer in place and 1
// with the layer gone; overshooting curves can take it a little outside,
// which is fine for a movement. `calmAway` goes the same way on the calm
// counterpart of the curve, always within 0..1 and never turning back: it
// drives what cannot overshoot (opacity, the wipe), which would otherwise
// show the bounce as flicker or as the layer coming back after it has gone.
// Changes `layout` and returns the opacity.
float appear(fl::Layout &layout, Appear effect, float away, float calmAway, float progress, bool exiting,
	     const Settings &settings, float canvasW, float canvasH)
{
	const float clamped = std::clamp(calmAway, 0.0f, 1.0f);
	const float fade = settings.motionFade ? 1.0f - clamped : 1.0f;

	switch (effect) {
	case Appear::Zoom: {
		const float s = std::max(1.0f - away, 0.0f);
		layout.sx *= s;
		layout.sy *= s;
		return fade;
	}
	case Appear::Slide: {
		float dx, dy;
		fl::offscreenOffset(layout, settings.edge, canvasW, canvasH, dx, dy);
		layout.cx += dx * away;
		layout.cy += dy * away;
		return fade;
	}
	case Appear::Wipe: {
		// Wiped out completely: nothing to draw. wipe() keeps a sliver
		// of the layer, which would still light a line of pixels.
		if (clamped >= 1.0f)
			return 0.0f;
		const fl::Edge edge = fl::resolveEdge(layout, settings.edge, canvasW, canvasH);
		const bool horizontal = edge == fl::Edge::Left || edge == fl::Edge::Right;
		// Part still shown, in canvas pixels across the wipe: thinner
		// than a pixel it is drawn as that much of a pixel, else its
		// edge lights a dotted line at full brightness.
		const float shown = (1.0f - clamped) * (horizontal ? layout.contentW * fabsf(layout.sx)
								   : layout.contentH * fabsf(layout.sy));
		fl::wipe(layout, edge, clamped);
		return std::min(shown, 1.0f);
	}
	case Appear::Cut:
		return (exiting ? progress < 0.5f : progress >= 0.5f) ? 1.0f : 0.0f;
	case Appear::Fade:
	default:
		return 1.0f - clamped;
	}
}

// Placement and opacity of a layer at transition time t.
float evaluate(const FrameLayer &layer, float t, const Settings &settings, float canvasW, float canvasH,
	       fl::Layout &out)
{
	const float progress = fl::localProgress(layer.window, t);
	const float k = fl::applyEasing(settings.easing, progress, settings.bezier);

	switch (layer.role) {
	case Role::Fly:
		out = fl::interpolate(layer.a.layout, layer.b.layout, k);
		return 1.0f;
	case Role::Enter: {
		// Not shown before the curve has left 0 for good.
		const float in = progress <= settings.ends.leave ? std::min(k, 0.0f) : k;
		const float calm = fl::applyCalmEasing(settings.easing, progress, settings.bezier);
		out = layer.b.layout;
		return appear(out, settings.enter, 1.0f - in, 1.0f - calm, progress, false, settings, canvasW, canvasH);
	}
	case Role::Exit:
	default: {
		// Once gone, gone: an elastic curve swinging back below 1 would
		// bring the layer back for a moment.
		const float away = progress >= settings.ends.arrive ? std::max(k, 1.0f) : k;
		const float calm = fl::applyCalmEasing(settings.easing, progress, settings.bezier);
		out = layer.a.layout;
		return appear(out, settings.exit, away, calm, progress, true, settings, canvasW, canvasH);
	}
	}
}

// Largest distance travelled by a corner of the layer between two
// placements, in scene pixels. Uses the whole source, so a change of crop
// alone (wipe) is not movement and gets no motion blur.
float travel(const fl::Layout &from, const fl::Layout &to)
{
	vec2 a[4], b[4];
	fl::sourceCorners(from, a);
	fl::sourceCorners(to, b);
	float most = 0.0f;
	for (int i = 0; i < 4; ++i)
		most = std::max(most, vec2_dist(&a[i], &b[i]));
	return most;
}

// ---- The transition
// ----------------------------------------------------------

class FlyingTransition {
public:
	FlyingTransition(obs_data_t *settings, obs_source_t *self) : self_(self)
	{
		char *errors = nullptr;
		obs_enter_graphics();
		effect_ = gs_effect_create(kFlyingLayersEffect, "flying-layers.effect", &errors);
		obs_leave_graphics();

		if (effect_) {
			imageParam_ = gs_effect_get_param_by_name(effect_, "image");
			opacityParam_ = gs_effect_get_param_by_name(effect_, "opacity");
			uvOffsetParam_ = gs_effect_get_param_by_name(effect_, "uv_offset");
			uvScaleParam_ = gs_effect_get_param_by_name(effect_, "uv_scale");
			weightParam_ = gs_effect_get_param_by_name(effect_, "weight");
		}
		if (!ready())
			obs_log(LOG_ERROR, "could not compile the shader, falling back to a cut: %s",
				errors ? errors : "unknown error");
		bfree(errors);

		update(settings);
	}

	~FlyingTransition()
	{
		obs_enter_graphics();
		clearPlan();
		if (accumulator_)
			gs_texrender_destroy(accumulator_);
		if (effect_)
			gs_effect_destroy(effect_);
		obs_leave_graphics();
	}

	// False only if the shader failed to compile: the transition then
	// works as a cut instead of failing to be created.
	bool ready() const
	{
		return effect_ && imageParam_ && opacityParam_ && uvOffsetParam_ && uvScaleParam_ && weightParam_;
	}
	obs_source_t *source() const { return self_; }

	void update(obs_data_t *data)
	{
		Settings s;
		s.easing = (fl::Easing)obs_data_get_int(data, kEasing);
		s.bezier.x1 = (float)obs_data_get_double(data, kBezierX1);
		s.bezier.y1 = (float)obs_data_get_double(data, kBezierY1);
		s.bezier.x2 = (float)obs_data_get_double(data, kBezierX2);
		s.bezier.y2 = (float)obs_data_get_double(data, kBezierY2);
		s.ends = fl::curveEnds(s.easing, s.bezier);
		s.timing.sequenced = obs_data_get_int(data, kTimingMode) == 1;
		s.timing.exitPortion = (float)obs_data_get_int(data, kExitPortion) / 100.0f;
		s.timing.enterPortion = (float)obs_data_get_int(data, kEnterPortion) / 100.0f;
		s.timing.cascade = (float)obs_data_get_int(data, kCascade) / 100.0f;
		s.cascadeOrder = (CascadeOrder)obs_data_get_int(data, kCascadeOrder);
		s.enter = (Appear)obs_data_get_int(data, kEnterEffect);
		s.exit = (Appear)obs_data_get_int(data, kExitEffect);
		s.edge = (fl::Edge)obs_data_get_int(data, kSlideEdge);
		s.motionFade = obs_data_get_bool(data, kMotionFade);
		s.motionBlur = obs_data_get_bool(data, kMotionBlur);
		s.shutter = std::clamp((float)obs_data_get_int(data, kShutterAngle), 1.0f, 360.0f) / 360.0f;

		std::lock_guard<std::mutex> lock(settingsMutex_);
		settings_ = s;
	}

	void transitionStarted() { replan_ = true; }

	void render()
	{
		obs_source_t *sourceA = obs_transition_get_source(self_, OBS_TRANSITION_SOURCE_A);
		obs_source_t *sourceB = obs_transition_get_source(self_, OBS_TRANSITION_SOURCE_B);
		const float t = obs_transition_get_time(self_);

		// Scenes give their layers; any other source is one layer.
		obs_scene_t *sceneA = obs_scene_from_source(sourceA);
		obs_scene_t *sceneB = obs_scene_from_source(sourceB);
		const bool transitioning = sourceB && t < 1.0f && ready();

		const bool previousSrgb = gs_set_linear_srgb(true);

		if (transitioning) {
			renderFlying(sourceA, sourceB, sceneA, sceneB, t);
		} else {
			// Idle, or the transition has just reached the end: let
			// OBS draw the scene and finish the transition.
			clearPlan();
			obs_transition_video_render_direct(self_, OBS_TRANSITION_SOURCE_B);
		}

		gs_set_linear_srgb(previousSrgb);

		obs_source_release(sourceA);
		obs_source_release(sourceB);
	}

	static obs_properties_t *properties();
	static void defaults(obs_data_t *settings);

private:
	// ---- Pairing ------------------------------------------------------

	void clearPlan()
	{
		for (PlannedLayer &layer : plan_) {
			obs_sceneitem_release(layer.a);
			obs_sceneitem_release(layer.b);
			obs_source_release(layer.wholeA);
			obs_source_release(layer.wholeB);
			if (layer.content)
				gs_texrender_destroy(layer.content);
		}
		plan_.clear();
		planA_ = nullptr;
		planB_ = nullptr;
		lastFrameTime_ = 0;
		haveFrameStep_ = false;
	}

	// Pairs the layers of the two scenes. Runs once per transition, on the
	// first frame; every frame then only reads the items' transforms.
	void buildPlan(obs_source_t *sourceA, obs_source_t *sourceB, obs_scene_t *sceneA, obs_scene_t *sceneB)
	{
		clearPlan();

		// Each side is the items of a scene, or a single source as one
		// layer (a null item in the list stands for it).
		std::vector<obs_sceneitem_t *> itemsA;
		std::vector<obs_sceneitem_t *> itemsB;
		if (sceneA)
			obs_scene_enum_items(sceneA, collectItem, &itemsA);
		else if (sourceA)
			itemsA.push_back(nullptr);
		if (sceneB)
			obs_scene_enum_items(sceneB, collectItem, &itemsB);
		else
			itemsB.push_back(nullptr);

		// Layers are the same when they show the same source. Names are
		// unique in OBS and survive the scene duplication of Studio Mode.
		auto keys = [](const std::vector<obs_sceneitem_t *> &items, obs_source_t *whole) {
			std::vector<const char *> out;
			out.reserve(items.size());
			for (obs_sceneitem_t *item : items)
				out.push_back(obs_source_get_name(item ? obs_sceneitem_get_source(item) : whole));
			return out;
		};

		const std::vector<fl::Pair> order = fl::planLayers(keys(itemsA, sourceA), keys(itemsB, sourceB));

		// Until the layers are halfway through their flight they are drawn
		// in the order of scene A, then in the order of B: the first frame
		// is scene A and the last one scene B, stacking included.
		const std::vector<int> orderA = fl::orderOfA(order);
		rankA_.assign(order.size(), 0);
		for (size_t rank = 0; rank < orderA.size(); ++rank)
			rankA_[(size_t)orderA[rank]] = rank;

		plan_.reserve(order.size());
		for (const fl::Pair &pair : order) {
			PlannedLayer layer;
			if (pair.a >= 0) {
				layer.a = itemsA[(size_t)pair.a];
				if (layer.a)
					obs_sceneitem_addref(layer.a);
				else
					layer.wholeA = obs_source_get_ref(sourceA);
			}
			if (pair.b >= 0) {
				layer.b = itemsB[(size_t)pair.b];
				if (layer.b)
					obs_sceneitem_addref(layer.b);
				else
					layer.wholeB = obs_source_get_ref(sourceB);
			}
			plan_.push_back(layer);
		}

		for (obs_sceneitem_t *item : itemsA)
			obs_sceneitem_release(item);
		for (obs_sceneitem_t *item : itemsB)
			obs_sceneitem_release(item);

		planA_ = sourceA;
		planB_ = sourceB;
	}

	// ---- Timing -------------------------------------------------------

	// Reads every layer for this frame and gives it its time window.
	void prepareFrame(const Settings &settings, const Frame &view, obs_source_t *sourceA, obs_source_t *sourceB)
	{
		// Where OBS puts each scene in the frame: a scene of another size
		// (smaller, larger or wider than the transition) is scaled and
		// aligned like a single source, and its layers go with it.
		fl::Layout fitA, fitB;
		const bool fitsA = sourceA && fl::fitLayout(obs_source_get_width(sourceA), obs_source_get_height(sourceA),
							    view.width, view.height, view.scaleType, view.alignment, fitA);
		const bool fitsB = sourceB && fl::fitLayout(obs_source_get_width(sourceB), obs_source_get_height(sourceB),
							    view.width, view.height, view.scaleType, view.alignment, fitB);

		frame_.clear();
		for (size_t i = 0; i < plan_.size(); ++i) {
			FrameLayer layer;
			layer.plan = i;
			const PlannedLayer &planned = plan_[i];
			const bool hasA = planned.wholeA ? readWholeSource(planned.wholeA, view, layer.a)
							 : readLayer(planned.a, layer.a);
			const bool hasB = planned.wholeB ? readWholeSource(planned.wholeB, view, layer.b)
							 : readLayer(planned.b, layer.b);
			if (hasA && planned.a && fitsA)
				fl::placeInFrame(layer.a.layout, fitA);
			if (hasB && planned.b && fitsB)
				fl::placeInFrame(layer.b.layout, fitB);
			if (hasA && hasB)
				layer.role = Role::Fly;
			else if (hasB)
				layer.role = Role::Enter;
			else if (hasA)
				layer.role = Role::Exit;
			else
				continue;
			frame_.push_back(layer);
		}

		fl::Window exit, fly, enter;
		fl::groupWindows(settings.timing, exit, fly, enter);

		// Layers of each group start one after another when the cascade is
		// on. The order depends only on the two scenes, so it does not
		// change from one frame to the next.
		for (Role role : {Role::Exit, Role::Fly, Role::Enter}) {
			order_.clear();
			for (size_t i = 0; i < frame_.size(); ++i)
				if (frame_[i].role == role)
					order_.push_back(i);

			sortForCascade(settings.cascadeOrder);

			const fl::Window &group = role == Role::Exit ? exit : role == Role::Fly ? fly : enter;
			for (size_t rank = 0; rank < order_.size(); ++rank)
				frame_[order_[rank]].window = fl::cascadeWindow(group, settings.timing.cascade,
										(int)rank, (int)order_.size());
		}
	}

	void sortForCascade(CascadeOrder order)
	{
		// Position where the layer is in its scene (the destination for
		// layers flying or coming in, the start for layers going out).
		auto centre = [this](size_t i, bool x) {
			const fl::Layout &l = frame_[i].shown().layout;
			return x ? l.cx : l.cy;
		};
		auto by = [&](bool x, bool ascending) {
			std::stable_sort(order_.begin(), order_.end(), [&](size_t p, size_t q) {
				return ascending ? centre(p, x) < centre(q, x) : centre(p, x) > centre(q, x);
			});
		};
		switch (order) {
		case CascadeOrder::StackDown:
			std::reverse(order_.begin(), order_.end());
			break;
		case CascadeOrder::LeftToRight:
			by(true, true);
			break;
		case CascadeOrder::RightToLeft:
			by(true, false);
			break;
		case CascadeOrder::TopToBottom:
			by(false, true);
			break;
		case CascadeOrder::BottomToTop:
			by(false, false);
			break;
		case CascadeOrder::StackUp:
		default:
			break; // the plan is already bottom to top
		}
	}

	// Progress made by the transition between the previous frame and this
	// one, used for motion blur. Works with timed transitions and with the
	// T-bar alike. Negative when the T-bar is pulled back, so the blur
	// trails the layers in the way they move. Rendering the same frame twice
	// does not change it.
	float frameStep(float t)
	{
		const uint64_t frameTime = obs_get_video_frame_time();
		if (frameTime != lastFrameTime_) {
			if (lastFrameTime_ != 0) {
				frameStep_ = t - lastT_;
				haveFrameStep_ = true;
			}
			lastFrameTime_ = frameTime;
			lastT_ = t;
		}
		if (haveFrameStep_)
			return frameStep_;
		// First frame of a timed transition: t is the time since the
		// start, less than one frame, so it is a fair estimate of the step.
		return t < 0.25f ? t : 0.0f;
	}

	// ---- Drawing ------------------------------------------------------

	void renderFlying(obs_source_t *sourceA, obs_source_t *sourceB, obs_scene_t *sceneA, obs_scene_t *sceneB,
			  float t)
	{
		if (replan_.exchange(false) || planA_ != sourceA || planB_ != sourceB)
			buildPlan(sourceA, sourceB, sceneA, sceneB);

		Settings settings;
		{
			std::lock_guard<std::mutex> lock(settingsMutex_);
			settings = settings_;
		}

		// The transition's own size (the canvas for the main output, or
		// the largest of the two sources when nobody set one, as in OBS).
		Frame view;
		uint32_t w = 0, h = 0;
		obs_transition_get_size(self_, &w, &h);
		if (!w || !h) {
			w = obs_source_get_width(self_);
			h = obs_source_get_height(self_);
		}
		view.width = (float)w;
		view.height = (float)h;
		view.scaleType = obs_transition_get_scale_type(self_);
		view.alignment = obs_transition_get_alignment(self_);
		const float canvasW = view.width;
		const float canvasH = view.height;
		const float shutterOpen = settings.motionBlur ? frameStep(t) * settings.shutter : 0.0f;

		prepareFrame(settings, view, sourceA, sourceB);

		gs_blend_state_push();
		gs_reset_blend_state();

		fl::Window exitWindow, flyWindow, enterWindow;
		fl::groupWindows(settings.timing, exitWindow, flyWindow, enterWindow);
		drawOrder_.resize(frame_.size());
		for (size_t i = 0; i < frame_.size(); ++i)
			drawOrder_[i] = i;
		if (t < flyWindow.start + flyWindow.length * 0.5f)
			std::sort(drawOrder_.begin(), drawOrder_.end(), [this](size_t x, size_t y) {
				return rankA_[frame_[x].plan] < rankA_[frame_[y].plan];
			});

		for (size_t index : drawOrder_) {
			const FrameLayer &layer = frame_[index];
			fl::Layout layout;
			const float opacity = evaluate(layer, t, settings, canvasW, canvasH, layout);

			if (shutterOpen != 0.0f && drawBlurred(layer, t - shutterOpen, t, settings, canvasW, canvasH))
				continue;

			drawLayer(layer, layout, opacity);
		}

		gs_blend_state_pop();
	}

	// The part of the source a layer's texture holds, in source pixels.
	struct Region {
		float x = 0.0f, y = 0.0f, w = 1.0f, h = 1.0f;
	};

	// The smallest region that holds what `layout` shows: the whole source
	// without crop, else the visible part.
	static Region visibleRegion(const fl::Layout &layout)
	{
		if (!layout.hasCrop())
			return {0.0f, 0.0f, layout.srcW, layout.srcH};
		return {layout.cropL, layout.cropT, layout.contentW, layout.contentH};
	}

	static Region united(const Region &a, const Region &b)
	{
		const float x0 = std::min(a.x, b.x), y0 = std::min(a.y, b.y);
		const float x1 = std::max(a.x + a.w, b.x + b.w), y1 = std::max(a.y + a.h, b.y + b.h);
		return {x0, y0, x1 - x0, y1 - y0};
	}

	// Renders the part `want` of the source into the layer's own texture,
	// at full size, and sets region_ to the part it holds. This is the way
	// OBS draws a scene item through a texture (obs-scene.c, render_item:
	// cropped items, nested scenes): a texture as big as what is left, the
	// source scaled by its size over that and moved back by the crop. So a
	// layer looks in flight as it does in the scene, edges included, and
	// filters that follow the item's crop, such as the Style filter of
	// SimpleTools, read it from there.
	gs_texture_t *renderContent(const FrameLayer &layer, const Region &want)
	{
		const LayerState &state = layer.shown();
		const float srcW = state.layout.srcW;
		const float srcH = state.layout.srcH;

		const uint32_t w = std::max(1u, (uint32_t)ceilf(want.w - 1e-3f));
		const uint32_t h = std::max(1u, (uint32_t)ceilf(want.h - 1e-3f));
		const Region region{want.x, want.y, (float)w, (float)h};

		const gs_color_space space = gs_get_color_space();
		const gs_color_format format = gs_get_format_from_space(space);

		gs_texrender_t *&texrender = plan_[layer.plan].content;
		if (texrender && gs_texrender_get_format(texrender) != format) {
			gs_texrender_destroy(texrender);
			texrender = nullptr;
		}
		if (!texrender)
			texrender = gs_texrender_create(format, GS_ZS_NONE);
		if (!texrender)
			return nullptr;

		gs_texrender_reset(texrender);
		if (gs_texrender_begin_with_color_space(texrender, w, h, space)) {
			vec4 clear;
			vec4_zero(&clear);
			gs_clear(GS_CLEAR_COLOR, &clear, 0.0f, 0);
			gs_ortho(0.0f, srcW, 0.0f, srcH, -100.0f, 100.0f);
			gs_matrix_scale3f(srcW / (float)w, srcH / (float)h, 1.0f);
			gs_matrix_translate3f(-region.x, -region.y, 0.0f);

			gs_blend_state_push();
			gs_reset_blend_state();
			obs_source_video_render(state.source);
			gs_blend_state_pop();

			gs_texrender_end(texrender);
		}
		region_ = region;
		return gs_texrender_get_texture(texrender);
	}

	void setUv(float offsetX, float offsetY, float scaleX, float scaleY)
	{
		vec2 offset, scale;
		vec2_set(&offset, offsetX, offsetY);
		vec2_set(&scale, scaleX, scaleY);
		gs_effect_set_vec2(uvOffsetParam_, &offset);
		gs_effect_set_vec2(uvScaleParam_, &scale);
	}

	// A fading layer in SDR: its opacity is applied to gamma-encoded values,
	// like the Fade transition of OBS, so a half fade looks half as bright.
	// In HDR, and at full opacity, everything is linear.
	static bool gammaFade(float opacity) { return opacity < 0.999f && gs_get_color_space() == GS_CS_SRGB; }

	// Draws a premultiplied texture with an opacity. The texture is read as
	// sRGB, so it is filtered in linear light; at full opacity it is also
	// blended in linear light. That is how OBS draws a scene item through a
	// texture (obs_source_draw), so edges look the same as in the scene.
	void drawTexture(gs_texture_t *texture, float opacity, uint32_t cx, uint32_t cy)
	{
		const bool fade = gammaFade(opacity);
		const bool previous = gs_framebuffer_srgb_enabled();
		gs_enable_framebuffer_srgb(!fade);

		gs_effect_set_texture_srgb(imageParam_, texture);
		gs_effect_set_float(opacityParam_, opacity);

		while (gs_effect_loop(effect_, fade ? "DrawFade" : "Draw"))
			gs_draw_sprite(texture, 0, cx, cy);

		gs_enable_framebuffer_srgb(previous);
	}

	// Matrix that maps the unit square to the visible part of a layer.
	static void contentMatrix(const fl::Layout &layout, matrix4 &out)
	{
		matrix4 place;
		fl::layoutMatrix(layout, place);
		matrix4 size;
		matrix4_identity(&size);
		matrix4_scale3f(&size, &size, layout.contentW, layout.contentH, 1.0f);
		matrix4_mul(&out, &size, &place);
	}

	// The part of the texture (region_) that `layout` shows.
	void setCropUv(const fl::Layout &layout)
	{
		const Region &r = region_;
		setUv((layout.cropL - r.x) / r.w, (layout.cropT - r.y) / r.h, layout.contentW / r.w,
		      layout.contentH / r.h);
	}

	void drawLayer(const FrameLayer &layer, const fl::Layout &layout, float opacity)
	{
		if (opacity <= 0.001f || fabsf(layout.sx) < 1e-6f || fabsf(layout.sy) < 1e-6f)
			return;

		const LayerState &state = layer.shown();
		const bool useTexture = state.nestedScene || layout.hasCrop() || opacity < 0.999f;
		if (!useTexture) {
			// Fast path: draw the source straight onto the output.
			matrix4 transform;
			fl::layoutMatrix(layout, transform);
			gs_matrix_push();
			gs_matrix_mul(&transform);
			obs_source_video_render(state.source);
			gs_matrix_pop();
			return;
		}

		gs_texture_t *content = renderContent(layer, visibleRegion(layout));
		if (!content)
			return;

		matrix4 transform;
		contentMatrix(layout, transform);
		gs_matrix_push();
		gs_matrix_mul(&transform);

		// The texture holds premultiplied alpha.
		gs_blend_state_push();
		gs_blend_function_separate(GS_BLEND_ONE, GS_BLEND_INVSRCALPHA, GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
		setCropUv(layout);
		drawTexture(content, opacity, 1, 1);
		gs_blend_state_pop();

		gs_matrix_pop();
	}

	// Canvas-sized floating point texture where motion blur samples are
	// summed. Allocated once; each layer only uses the area it sweeps.
	gs_texrender_t *accumulator(uint32_t w, uint32_t h, gs_color_space space)
	{
		if (!accumulator_)
			accumulator_ = gs_texrender_create(GS_RGBA16F, GS_ZS_NONE);
		gs_texrender_reset(accumulator_);
		if (!accumulator_ || !gs_texrender_begin_with_color_space(accumulator_, w, h, space))
			return nullptr;
		return accumulator_;
	}

	// Motion blur: averages the layer over the time the shutter is open
	// (from t0 to t1), the way a camera does. The source is rendered once;
	// only its texture is drawn several times. Returns false when the layer
	// does not move, so it is drawn normally. The threshold is half a
	// pixel: below it the blurred and the sharp picture look the same, so
	// the blur fades out instead of switching off.
	bool drawBlurred(const FrameLayer &layer, float t0, float t1, const Settings &settings, float canvasW,
			 float canvasH)
	{
		fl::Layout start, end;
		const float opacityStart = evaluate(layer, t0, settings, canvasW, canvasH, start);
		const float opacityEnd = evaluate(layer, t1, settings, canvasW, canvasH, end);
		if (opacityStart <= 0.001f && opacityEnd <= 0.001f)
			return false;

		const float distance = travel(start, end);
		if (distance < 0.5f)
			return false;

		// About one sample per pixel of travel, which hides the steps.
		const int samples = std::clamp((int)ceilf(distance), 2, 40);
		samples_.clear();
		fl::Rect area{INFINITY, INFINITY, -INFINITY, -INFINITY};
		for (int i = 0; i < samples; ++i) {
			const float t = t0 + (t1 - t0) * (float)i / (float)(samples - 1);
			Sample sample;
			sample.opacity = evaluate(layer, t, settings, canvasW, canvasH, sample.layout);
			if (sample.opacity <= 0.001f || fabsf(sample.layout.sx) < 1e-6f ||
			    fabsf(sample.layout.sy) < 1e-6f)
				sample.opacity = 0.0f;
			else {
				const fl::Rect r = fl::layoutBounds(sample.layout);
				area.minX = std::min(area.minX, r.minX);
				area.minY = std::min(area.minY, r.minY);
				area.maxX = std::max(area.maxX, r.maxX);
				area.maxY = std::max(area.maxY, r.maxY);
			}
			samples_.push_back(sample);
		}

		// Only the part on the canvas matters.
		const float x0 = floorf(std::max(area.minX, 0.0f));
		const float y0 = floorf(std::max(area.minY, 0.0f));
		const float x1 = ceilf(std::min(area.maxX, canvasW));
		const float y1 = ceilf(std::min(area.maxY, canvasH));
		if (x1 <= x0 || y1 <= y0)
			return true; // nothing visible

		// One texture for all the samples: what any of them shows.
		if (samples_.empty())
			return true;
		Region want = visibleRegion(samples_.front().layout);
		for (const auto &sample : samples_)
			want = united(want, visibleRegion(sample.layout));
		gs_texture_t *content = renderContent(layer, want);
		if (!content)
			return true;

		const uint32_t cw = (uint32_t)canvasW;
		const uint32_t ch = (uint32_t)canvasH;
		const float w = x1 - x0;
		const float h = y1 - y0;
		const gs_color_space space = gs_get_color_space();
		const gs_color_space linearSpace = space == GS_CS_SRGB ? GS_CS_SRGB_16F : space;

		// A fading layer has its opacity applied as when it is drawn sharp
		// (see gammaFade), so it keeps its brightness when the blur turns
		// on or off. Decided here: the accumulator has its own color space.
		bool fade = false;
		for (const Sample &sample : samples_)
			fade |= sample.opacity > 0.0f && gammaFade(sample.opacity);

		gs_texrender_t *sum = accumulator(cw, ch, linearSpace);
		if (!sum)
			return true;

		gs_ortho(0.0f, canvasW, 0.0f, canvasH, -100.0f, 100.0f);
		gs_blend_state_push();
		const bool previous = gs_framebuffer_srgb_enabled();
		gs_enable_framebuffer_srgb(false);

		// Clear only the swept area: draw zeros over it.
		gs_blend_function(GS_BLEND_ONE, GS_BLEND_ZERO);
		gs_effect_set_texture(imageParam_, content);
		gs_effect_set_float(opacityParam_, 0.0f);
		setUv(0.0f, 0.0f, 1.0f, 1.0f);
		gs_matrix_push();
		gs_matrix_translate3f(x0, y0, 0.0f);
		gs_matrix_scale3f(w, h, 1.0f);
		while (gs_effect_loop(effect_, "Draw"))
			gs_draw_sprite(content, 0, 1, 1);
		gs_matrix_pop();

		// Sum of the samples, each weighted 1/N, in linear light; for a
		// fading layer, each faded as when drawn sharp.
		gs_blend_function(GS_BLEND_ONE, GS_BLEND_ONE);
		for (const Sample &sample : samples_) {
			if (sample.opacity <= 0.0f)
				continue;
			// Effect parameters are consumed by each pass: set them
			// again for every sample.
			gs_effect_set_texture_srgb(imageParam_, content);
			matrix4 transform;
			contentMatrix(sample.layout, transform);
			gs_matrix_push();
			gs_matrix_mul(&transform);
			setCropUv(sample.layout);
			if (fade) {
				gs_effect_set_float(opacityParam_, sample.opacity);
				gs_effect_set_float(weightParam_, 1.0f / (float)samples);
			} else {
				gs_effect_set_float(opacityParam_, sample.opacity / (float)samples);
			}
			while (gs_effect_loop(effect_, fade ? "DrawToLinear" : "Draw"))
				gs_draw_sprite(content, 0, 1, 1);
			gs_matrix_pop();
		}

		gs_enable_framebuffer_srgb(previous);
		gs_blend_state_pop();
		gs_texrender_end(sum);

		gs_texture_t *blurred = gs_texrender_get_texture(sum);
		if (!blurred)
			return true;

		// Composite the swept area over the output: in linear light, or
		// encoded again and blended in gamma for a fading layer in SDR.
		gs_blend_state_push();
		gs_blend_function_separate(GS_BLEND_ONE, GS_BLEND_INVSRCALPHA, GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
		const bool previousOut = gs_framebuffer_srgb_enabled();
		gs_enable_framebuffer_srgb(!fade);
		gs_effect_set_texture(imageParam_, blurred);
		gs_effect_set_float(opacityParam_, 1.0f);
		setUv(x0 / canvasW, y0 / canvasH, w / canvasW, h / canvasH);
		gs_matrix_push();
		gs_matrix_translate3f(x0, y0, 0.0f);
		gs_matrix_scale3f(w, h, 1.0f);
		while (gs_effect_loop(effect_, fade ? "DrawFromLinear" : "Draw"))
			gs_draw_sprite(blurred, 0, 1, 1);
		gs_matrix_pop();
		gs_enable_framebuffer_srgb(previousOut);
		gs_blend_state_pop();
		return true;
	}

	struct Sample {
		fl::Layout layout;
		float opacity = 0.0f;
	};

	obs_source_t *self_;
	gs_effect_t *effect_ = nullptr;
	gs_eparam_t *imageParam_ = nullptr;
	gs_eparam_t *opacityParam_ = nullptr;
	gs_eparam_t *uvOffsetParam_ = nullptr;
	gs_eparam_t *uvScaleParam_ = nullptr;
	gs_eparam_t *weightParam_ = nullptr;

	// Written by the UI thread, read by the graphics thread.
	std::mutex settingsMutex_;
	Settings settings_;
	std::atomic<bool> replan_{true};

	// Graphics thread only.
	std::vector<PlannedLayer> plan_;
	obs_source_t *planA_ = nullptr; // identity only, not referenced
	obs_source_t *planB_ = nullptr;
	std::vector<FrameLayer> frame_;
	std::vector<size_t> order_;
	std::vector<size_t> rankA_;     // per plan entry: its place in the order of scene A
	std::vector<size_t> drawOrder_; // indices in frame_, bottom to top
	std::vector<Sample> samples_;
	gs_texrender_t *accumulator_ = nullptr;
	Region region_; // What the layer texture holds (renderContent).
	uint64_t lastFrameTime_ = 0;
	float lastT_ = 0.0f;
	float frameStep_ = 0.0f;
	bool haveFrameStep_ = false;
};

// ---- Properties
// ----------------------------------------------------------------

void addList(obs_properties_t *props, const char *key, const char *label,
	     std::initializer_list<std::pair<const char *, int>> items)
{
	obs_property_t *list =
		obs_properties_add_list(props, key, fl::text(label), OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	for (const auto &item : items)
		obs_property_list_add_int(list, fl::text(item.first), item.second);
}

void addAppearList(obs_properties_t *props, const char *key, const char *label)
{
	addList(props, key, label,
		{{"FlyingLayers.Appear.Fade", (int)Appear::Fade},
		 {"FlyingLayers.Appear.Zoom", (int)Appear::Zoom},
		 {"FlyingLayers.Appear.Slide", (int)Appear::Slide},
		 {"FlyingLayers.Appear.Wipe", (int)Appear::Wipe},
		 {"FlyingLayers.Appear.Cut", (int)Appear::Cut}});
}

// Shows or hides an option. Returns true if that changed anything.
bool setVisible(obs_properties_t *props, const char *key, bool visible)
{
	obs_property_t *p = obs_properties_get(props, key);
	if (!p || obs_property_visible(p) == visible)
		return false;
	obs_property_set_visible(p, visible);
	return true;
}

// Shows only the options that apply to the current choices. Returns true
// only when an option appears or disappears: returning true makes OBS
// rebuild the whole panel, which would interrupt a slider being dragged.
bool refreshVisibility(obs_properties_t *props, obs_property_t *, obs_data_t *settings)
{
	bool changed = false;
	const bool custom = obs_data_get_int(settings, kEasing) == (int)fl::Easing::Custom;
	for (const char *key : {kBezierX1, kBezierY1, kBezierX2, kBezierY2})
		changed |= setVisible(props, key, custom);

	changed |= setVisible(props, kCascadeOrder, obs_data_get_int(settings, kCascade) > 0);

	auto uses = [settings](Appear effect) {
		return obs_data_get_int(settings, kEnterEffect) == (int)effect ||
		       obs_data_get_int(settings, kExitEffect) == (int)effect;
	};
	changed |= setVisible(props, kSlideEdge, uses(Appear::Slide) || uses(Appear::Wipe));
	changed |= setVisible(props, kMotionFade, uses(Appear::Zoom) || uses(Appear::Slide));
	changed |= setVisible(props, kShutterAngle, obs_data_get_bool(settings, kMotionBlur));
	return changed;
}

obs_properties_t *FlyingTransition::properties()
{
	obs_properties_t *props = obs_properties_create();

	// Motion curve
	obs_properties_t *curve = obs_properties_create();
	addList(curve, kEasing, "FlyingLayers.Easing",
		{{"FlyingLayers.Easing.Linear", (int)fl::Easing::Linear},
		 {"FlyingLayers.Easing.EaseIn", (int)fl::Easing::EaseIn},
		 {"FlyingLayers.Easing.EaseOut", (int)fl::Easing::EaseOut},
		 {"FlyingLayers.Easing.EaseInOut", (int)fl::Easing::EaseInOut},
		 {"FlyingLayers.Easing.Smooth", (int)fl::Easing::Smooth},
		 {"FlyingLayers.Easing.BackOut", (int)fl::Easing::BackOut},
		 {"FlyingLayers.Easing.BackInOut", (int)fl::Easing::BackInOut},
		 {"FlyingLayers.Easing.ElasticOut", (int)fl::Easing::ElasticOut},
		 {"FlyingLayers.Easing.Custom", (int)fl::Easing::Custom}});
	obs_properties_add_float_slider(curve, kBezierX1, fl::text("FlyingLayers.Bezier.X1"), 0.0, 1.0, 0.01);
	obs_properties_add_float_slider(curve, kBezierY1, fl::text("FlyingLayers.Bezier.Y1"), -1.0, 2.0, 0.01);
	obs_properties_add_float_slider(curve, kBezierX2, fl::text("FlyingLayers.Bezier.X2"), 0.0, 1.0, 0.01);
	obs_properties_add_float_slider(curve, kBezierY2, fl::text("FlyingLayers.Bezier.Y2"), -1.0, 2.0, 0.01);
	obs_properties_add_group(props, "group_curve", fl::text("FlyingLayers.Group.Curve"), OBS_GROUP_NORMAL, curve);

	// Timing
	obs_properties_t *timing = obs_properties_create();
	addList(timing, kTimingMode, "FlyingLayers.TimingMode",
		{{"FlyingLayers.TimingMode.Together", 0}, {"FlyingLayers.TimingMode.Sequenced", 1}});
	obs_property_t *exitPortion =
		obs_properties_add_int_slider(timing, kExitPortion, fl::text("FlyingLayers.ExitPortion"), 5, 100, 5);
	obs_property_int_set_suffix(exitPortion, " %");
	obs_property_t *enterPortion =
		obs_properties_add_int_slider(timing, kEnterPortion, fl::text("FlyingLayers.EnterPortion"), 5, 100, 5);
	obs_property_int_set_suffix(enterPortion, " %");
	obs_property_t *cascade =
		obs_properties_add_int_slider(timing, kCascade, fl::text("FlyingLayers.Cascade"), 0, 90, 5);
	obs_property_int_set_suffix(cascade, " %");
	addList(timing, kCascadeOrder, "FlyingLayers.CascadeOrder",
		{{"FlyingLayers.CascadeOrder.StackUp", (int)CascadeOrder::StackUp},
		 {"FlyingLayers.CascadeOrder.StackDown", (int)CascadeOrder::StackDown},
		 {"FlyingLayers.CascadeOrder.LeftToRight", (int)CascadeOrder::LeftToRight},
		 {"FlyingLayers.CascadeOrder.RightToLeft", (int)CascadeOrder::RightToLeft},
		 {"FlyingLayers.CascadeOrder.TopToBottom", (int)CascadeOrder::TopToBottom},
		 {"FlyingLayers.CascadeOrder.BottomToTop", (int)CascadeOrder::BottomToTop}});
	obs_properties_add_group(props, "group_timing", fl::text("FlyingLayers.Group.Timing"), OBS_GROUP_NORMAL,
				 timing);

	// Layers coming in and going out
	obs_properties_t *appearing = obs_properties_create();
	addAppearList(appearing, kEnterEffect, "FlyingLayers.Enter");
	addAppearList(appearing, kExitEffect, "FlyingLayers.Exit");
	addList(appearing, kSlideEdge, "FlyingLayers.SlideEdge",
		{{"FlyingLayers.Edge.Auto", (int)fl::Edge::Auto},
		 {"FlyingLayers.Edge.Left", (int)fl::Edge::Left},
		 {"FlyingLayers.Edge.Right", (int)fl::Edge::Right},
		 {"FlyingLayers.Edge.Top", (int)fl::Edge::Top},
		 {"FlyingLayers.Edge.Bottom", (int)fl::Edge::Bottom}});
	obs_properties_add_bool(appearing, kMotionFade, fl::text("FlyingLayers.MotionFade"));
	obs_properties_add_group(props, "group_appear", fl::text("FlyingLayers.Group.Appear"), OBS_GROUP_NORMAL,
				 appearing);

	// Motion blur
	obs_properties_t *blur = obs_properties_create();
	obs_properties_add_bool(blur, kMotionBlur, fl::text("FlyingLayers.MotionBlur"));
	obs_property_t *shutter =
		obs_properties_add_int_slider(blur, kShutterAngle, fl::text("FlyingLayers.ShutterAngle"), 30, 360, 15);
	obs_property_int_set_suffix(shutter, "°");
	obs_properties_add_group(props, "group_blur", fl::text("FlyingLayers.Group.Blur"), OBS_GROUP_NORMAL, blur);

	for (const char *key : {kEasing, kCascade, kEnterEffect, kExitEffect, kMotionBlur})
		obs_property_set_modified_callback(obs_properties_get(props, key), refreshVisibility);

	return props;
}

void FlyingTransition::defaults(obs_data_t *settings)
{
	obs_data_set_default_int(settings, kEasing, (int)fl::Easing::EaseInOut);
	obs_data_set_default_double(settings, kBezierX1, 0.25);
	obs_data_set_default_double(settings, kBezierY1, 0.1);
	obs_data_set_default_double(settings, kBezierX2, 0.25);
	obs_data_set_default_double(settings, kBezierY2, 1.0);
	obs_data_set_default_int(settings, kTimingMode, 0);
	obs_data_set_default_int(settings, kExitPortion, 100);
	obs_data_set_default_int(settings, kEnterPortion, 100);
	obs_data_set_default_int(settings, kCascade, 0);
	obs_data_set_default_int(settings, kCascadeOrder, (int)CascadeOrder::StackUp);
	obs_data_set_default_int(settings, kEnterEffect, (int)Appear::Fade);
	obs_data_set_default_int(settings, kExitEffect, (int)Appear::Fade);
	obs_data_set_default_int(settings, kSlideEdge, (int)fl::Edge::Auto);
	obs_data_set_default_bool(settings, kMotionFade, true);
	obs_data_set_default_bool(settings, kMotionBlur, false);
	obs_data_set_default_int(settings, kShutterAngle, 180);
}

// ---- obs_source_info callbacks ---------------------------------------------

const char *ftGetName(void *)
{
	return fl::text("FlyingLayers.Title");
}

void *ftCreate(obs_data_t *settings, obs_source_t *source)
{
	return new FlyingTransition(settings, source);
}

void ftDestroy(void *data)
{
	delete static_cast<FlyingTransition *>(data);
}

void ftUpdate(void *data, obs_data_t *settings)
{
	static_cast<FlyingTransition *>(data)->update(settings);
}

void ftVideoRender(void *data, gs_effect_t *)
{
	static_cast<FlyingTransition *>(data)->render();
}

float ftMixA(void *, float t)
{
	return 1.0f - t;
}

float ftMixB(void *, float t)
{
	return t;
}

bool ftAudioRender(void *data, uint64_t *tsOut, struct obs_source_audio_mix *audio, uint32_t mixers, size_t channels,
		   size_t sampleRate)
{
	// Normal crossfade, like the Fade transition.
	obs_source_t *self = static_cast<FlyingTransition *>(data)->source();
	return obs_transition_audio_render(self, tsOut, audio, mixers, channels, sampleRate, ftMixA, ftMixB);
}

enum gs_color_space ftColorSpace(void *data, size_t count, const enum gs_color_space *preferred)
{
	obs_source_t *self = static_cast<FlyingTransition *>(data)->source();
	const enum gs_color_space transitionSpace = obs_transition_video_get_color_space(self);

	enum gs_color_space space = transitionSpace;
	for (size_t i = 0; i < count; ++i) {
		space = preferred[i];
		if (space == transitionSpace)
			break;
	}
	return space;
}

obs_properties_t *ftProperties(void *)
{
	return FlyingTransition::properties();
}

void ftDefaults(obs_data_t *settings)
{
	FlyingTransition::defaults(settings);
}

void ftTransitionStart(void *data)
{
	static_cast<FlyingTransition *>(data)->transitionStarted();
}

} // namespace

void flying_layers_register_transition()
{
	obs_source_info info = {};
	info.id = "flying_layers_transition";
	info.type = OBS_SOURCE_TYPE_TRANSITION;
	info.get_name = ftGetName;
	info.create = ftCreate;
	info.destroy = ftDestroy;
	info.update = ftUpdate;
	info.video_render = ftVideoRender;
	info.audio_render = ftAudioRender;
	info.get_properties = ftProperties;
	info.get_defaults = ftDefaults;
	info.transition_start = ftTransitionStart;
	info.video_get_color_space = ftColorSpace;
	obs_register_source(&info);
}
