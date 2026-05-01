#include <obs-module.h>
#include <obs-frontend-api.h>
#include <util/deque.h>
#include <util/util_uint64.h>
#include <util/bmem.h>
#include <string.h>

#include "version.h"

OBS_DECLARE_MODULE()
OBS_MODULE_AUTHOR("basilisk256")
OBS_MODULE_USE_DEFAULT_LOCALE("obs-conditional-delay", "en-US")

/*
 * Conditional Render Delay Filter
 *
 * Adds a video render delay to the source the filter is attached to,
 * BUT only when a configured "trigger" source is visible in the current
 * program scene. When the trigger source isn't visible (or isn't in
 * program), the filter is a passthrough.
 *
 * Use case: a wide scene with [camera] + [intro browser source on
 * top]. The intro takes ~50ms to render its first opaque frame on cut,
 * during which the camera flashes through. Add this filter to the
 * camera, set the trigger to the intro source, and ~80ms delay. On
 * cut into the wide scene, the camera's first ~80ms are buffered (so
 * camera renders nothing) → the intro covers the canvas → no flash.
 * In other scenes the filter passes through, so the camera is live.
 *
 * Buffering logic adapted from OBS's built-in gpu_delay filter
 * (plugins/obs-filters/gpu-delay.c).
 */

#define S_TRIGGER "trigger_source"
#define S_DELAY_MS "delay_ms"

#define T_TRIGGER obs_module_text("TriggerSource")
#define T_DELAY_MS obs_module_text("DelayMs")

struct frame {
	gs_texrender_t *render;
	enum gs_color_space space;
};

struct cdf_data {
	obs_source_t *context;
	char *trigger_name;
	struct deque frames;
	uint64_t delay_ns;
	uint64_t interval_ns;
	uint32_t cx;
	uint32_t cy;
	bool target_valid;
	bool processed_frame;
	volatile bool trigger_visible; /* updated from frontend events */
};

/* ── Trigger visibility detection ───────────────────────── */

struct find_ctx {
	const char *name;
	bool found;
};

static bool find_visible_enum(obs_scene_t *scene, obs_sceneitem_t *item,
			      void *param)
{
	(void)scene;
	struct find_ctx *ctx = (struct find_ctx *)param;
	if (ctx->found)
		return false;

	if (!obs_sceneitem_visible(item))
		return true;

	obs_source_t *src = obs_sceneitem_get_source(item);
	if (!src)
		return true;

	const char *name = obs_source_get_name(src);
	if (name && strcmp(name, ctx->name) == 0) {
		ctx->found = true;
		return false;
	}

	if (obs_source_is_scene(src) || obs_source_is_group(src)) {
		obs_scene_t *child = obs_scene_from_source(src);
		if (!child)
			child = obs_group_from_source(src);
		if (child)
			obs_scene_enum_items(child, find_visible_enum, ctx);
	}
	return !ctx->found;
}

static bool trigger_visible_in_program(const char *trigger_name)
{
	if (!trigger_name || !*trigger_name)
		return false;
	obs_source_t *prog = obs_frontend_get_current_scene();
	if (!prog)
		return false;
	bool result = false;
	obs_scene_t *scene = obs_scene_from_source(prog);
	if (scene) {
		struct find_ctx ctx = {trigger_name, false};
		obs_scene_enum_items(scene, find_visible_enum, &ctx);
		result = ctx.found;
	}
	obs_source_release(prog);
	return result;
}

/* ── Frame-buffer management (adapted from gpu-delay.c) ──── */

static void free_textures(struct cdf_data *f)
{
	obs_enter_graphics();
	while (f->frames.size) {
		struct frame frame;
		deque_pop_front(&f->frames, &frame, sizeof(frame));
		gs_texrender_destroy(frame.render);
	}
	deque_free(&f->frames);
	obs_leave_graphics();
	/* Force the next check_interval() to re-run update_interval and
	 * reallocate the buffer. */
	f->interval_ns = 0;
}

static size_t num_frames(struct deque *buf)
{
	return buf->size / sizeof(struct frame);
}

/* Reset the buffer's texrenders to fresh/empty without freeing the
 * deque structure. After this the buffer is allocated but every
 * texrender is empty (gs_texrender_get_texture() returns NULL → drawn
 * as nothing). Used on disengage so re-engage is instant. */
static void reset_buffer_contents(struct cdf_data *f)
{
	obs_enter_graphics();
	size_t n = num_frames(&f->frames);
	for (size_t i = 0; i < n; i++) {
		struct frame *fr =
			deque_data(&f->frames, i * sizeof(struct frame));
		if (fr->render) {
			gs_texrender_destroy(fr->render);
			fr->render = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
		}
	}
	obs_leave_graphics();
}

static void update_interval(struct cdf_data *f, uint64_t new_interval_ns)
{
	if (!f->target_valid) {
		free_textures(f);
		return;
	}

	f->interval_ns = new_interval_ns;
	size_t num = (size_t)(f->delay_ns / new_interval_ns);
	if (num == 0)
		num = 1;

	if (num > num_frames(&f->frames)) {
		size_t prev_num = num_frames(&f->frames);
		obs_enter_graphics();
		deque_upsize(&f->frames, num * sizeof(struct frame));
		for (size_t i = prev_num; i < num; i++) {
			struct frame *fr = deque_data(&f->frames,
						      i * sizeof(struct frame));
			fr->render = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
		}
		obs_leave_graphics();
	} else if (num < num_frames(&f->frames)) {
		obs_enter_graphics();
		while (num_frames(&f->frames) > num) {
			struct frame frame;
			deque_pop_front(&f->frames, &frame, sizeof(frame));
			gs_texrender_destroy(frame.render);
		}
		obs_leave_graphics();
	}
}

static inline void check_interval(struct cdf_data *f)
{
	struct obs_video_info ovi = {0};
	obs_get_video_info(&ovi);
	uint64_t interval_ns =
		util_mul_div64(ovi.fps_den, 1000000000ULL, ovi.fps_num);
	if (interval_ns != f->interval_ns)
		update_interval(f, interval_ns);
}

static inline bool check_size(struct cdf_data *f)
{
	obs_source_t *target = obs_filter_get_target(f->context);
	uint32_t cx, cy;

	f->target_valid = !!target;
	if (!f->target_valid)
		return true;

	cx = obs_source_get_base_width(target);
	cy = obs_source_get_base_height(target);
	f->target_valid = !!cx && !!cy;
	if (!f->target_valid)
		return true;

	if (cx != f->cx || cy != f->cy) {
		f->cx = cx;
		f->cy = cy;
		f->interval_ns = 0;
		free_textures(f);
		check_interval(f);
		return true;
	}
	return false;
}

/* ── Properties / settings ─────────────────────────────── */

static bool source_list_cb(void *param, obs_source_t *source)
{
	obs_property_t *list = (obs_property_t *)param;
	const char *name = obs_source_get_name(source);
	if (!name || !*name)
		return true;
	uint32_t flags = obs_source_get_output_flags(source);
	/* Only list sources with video output (the things you'd want to
	 * key off of as a "becomes visible" trigger). */
	if (flags & OBS_SOURCE_VIDEO)
		obs_property_list_add_string(list, name, name);
	return true;
}

static obs_properties_t *cdf_get_properties(void *data)
{
	(void)data;
	obs_properties_t *props = obs_properties_create();

	obs_property_t *list = obs_properties_add_list(
		props, S_TRIGGER, T_TRIGGER, OBS_COMBO_TYPE_LIST,
		OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(list, "(none)", "");
	obs_enum_sources(source_list_cb, list);
	obs_enum_scenes(source_list_cb, list);

	obs_property_t *p = obs_properties_add_int(props, S_DELAY_MS,
						   T_DELAY_MS, 0, 10000, 1);
	obs_property_int_set_suffix(p, " ms");

	return props;
}

static void cdf_get_defaults(obs_data_t *settings)
{
	obs_data_set_default_int(settings, S_DELAY_MS, 80);
	obs_data_set_default_string(settings, S_TRIGGER, "");
}

static void cdf_update(void *data, obs_data_t *s)
{
	struct cdf_data *f = (struct cdf_data *)data;

	const char *new_trigger = obs_data_get_string(s, S_TRIGGER);
	bfree(f->trigger_name);
	f->trigger_name = (new_trigger && *new_trigger) ? bstrdup(new_trigger)
							: NULL;

	f->delay_ns = (uint64_t)obs_data_get_int(s, S_DELAY_MS) * 1000000ULL;

	/* Force buffer rebuild on next tick. */
	f->cx = 0;
	f->cy = 0;
	f->interval_ns = 0;
	free_textures(f);

	f->trigger_visible = trigger_visible_in_program(f->trigger_name);
}

/* ── Source lifecycle ──────────────────────────────────── */

static const char *cdf_get_name(void *unused)
{
	(void)unused;
	return obs_module_text("ConditionalRenderDelay");
}

static void *cdf_create(obs_data_t *settings, obs_source_t *context)
{
	struct cdf_data *f = bzalloc(sizeof(*f));
	f->context = context;
	obs_source_update(context, settings);
	return f;
}

static void cdf_destroy(void *data)
{
	struct cdf_data *f = (struct cdf_data *)data;
	free_textures(f);
	bfree(f->trigger_name);
	bfree(f);
}

static void cdf_video_tick(void *data, float t)
{
	(void)t;
	struct cdf_data *f = (struct cdf_data *)data;
	f->processed_frame = false;

	/* Re-evaluate trigger visibility every frame. Scene-change events
	 * fire AFTER the cut completes; checking per-tick means the filter
	 * engages on the very first frame of the new scene rather than
	 * lagging by one frame. Cost is one scene walk per frame —
	 * microseconds. */
	bool prev = f->trigger_visible;
	f->trigger_visible = trigger_visible_in_program(f->trigger_name);
	if (prev != f->trigger_visible)
		blog(LOG_INFO,
		     "[Conditional Delay] trigger='%s' visible=%d (tick), "
		     "delay=%llums, interval_ns=%llu, frames=%zu",
		     f->trigger_name ? f->trigger_name : "(none)",
		     (int)f->trigger_visible,
		     (unsigned long long)(f->delay_ns / 1000000ULL),
		     (unsigned long long)f->interval_ns,
		     f->frames.size / sizeof(struct frame));

	if (check_size(f))
		return;
	check_interval(f);
}

/* ── Render path ───────────────────────────────────────── */

static const char *get_tech_name_and_multiplier(
	enum gs_color_space current_space, enum gs_color_space source_space,
	float *multiplier)
{
	const char *tech_name = "Draw";
	*multiplier = 1.f;

	switch (source_space) {
	case GS_CS_SRGB:
	case GS_CS_SRGB_16F:
		if (current_space == GS_CS_709_SCRGB) {
			tech_name = "DrawMultiply";
			*multiplier =
				obs_get_video_sdr_white_level() / 80.0f;
		}
		break;
	case GS_CS_709_EXTENDED:
		switch (current_space) {
		case GS_CS_SRGB:
		case GS_CS_SRGB_16F:
			tech_name = "DrawTonemap";
			break;
		case GS_CS_709_SCRGB:
			tech_name = "DrawMultiply";
			*multiplier =
				obs_get_video_sdr_white_level() / 80.0f;
			break;
		default:
			break;
		}
		break;
	case GS_CS_709_SCRGB:
		switch (current_space) {
		case GS_CS_SRGB:
		case GS_CS_SRGB_16F:
			tech_name = "DrawMultiplyTonemap";
			*multiplier =
				80.0f / obs_get_video_sdr_white_level();
			break;
		case GS_CS_709_EXTENDED:
			tech_name = "DrawMultiply";
			*multiplier =
				80.0f / obs_get_video_sdr_white_level();
			break;
		default:
			break;
		}
	}
	return tech_name;
}

static void draw_transparent(uint32_t cx, uint32_t cy)
{
	/* Render a fully transparent quad over our entire output, with
	 * additive-zero blend (src=ONE, dst=ZERO) so we actually OVERWRITE
	 * the framebuffer rather than alpha-compositing onto it. Without
	 * this, "drawing nothing" leaves the previous filter's output
	 * (= the camera) intact in the framebuffer, which is why the
	 * camera was still showing during the supposed delay window. */
	gs_effect_t *solid = obs_get_base_effect(OBS_EFFECT_SOLID);
	gs_eparam_t *color = gs_effect_get_param_by_name(solid, "color");
	struct vec4 transparent;
	vec4_zero(&transparent);
	gs_effect_set_vec4(color, &transparent);

	gs_blend_state_push();
	gs_blend_function(GS_BLEND_ONE, GS_BLEND_ZERO);

	while (gs_effect_loop(solid, "Solid"))
		gs_draw_sprite(NULL, 0, cx, cy);

	gs_blend_state_pop();
}

static void draw_frame(struct cdf_data *f)
{
	struct frame frame;
	deque_peek_front(&f->frames, &frame, sizeof(frame));

	gs_texture_t *tex = gs_texrender_get_texture(frame.render);
	if (!tex) {
		/* Empty buffer slot — actively render transparent so the
		 * camera (which the previous filter wrote into the
		 * framebuffer) is overwritten and doesn't show through. */
		draw_transparent(f->cx, f->cy);
		return;
	}

	const enum gs_color_space current_space = gs_get_color_space();
	float multiplier;
	const char *technique = get_tech_name_and_multiplier(
		current_space, frame.space, &multiplier);

	gs_effect_t *effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	const bool previous = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(true);
	gs_effect_set_texture_srgb(
		gs_effect_get_param_by_name(effect, "image"), tex);
	gs_effect_set_float(
		gs_effect_get_param_by_name(effect, "multiplier"), multiplier);
	while (gs_effect_loop(effect, technique))
		gs_draw_sprite(tex, 0, f->cx, f->cy);
	gs_enable_framebuffer_srgb(previous);
}

static void cdf_video_render(void *data, gs_effect_t *effect)
{
	(void)effect;
	struct cdf_data *f = (struct cdf_data *)data;

	bool prev = f->trigger_visible;
	f->trigger_visible = trigger_visible_in_program(f->trigger_name);
	if (prev != f->trigger_visible)
		blog(LOG_INFO,
		     "[Conditional Delay] trigger='%s' visible=%d (render)",
		     f->trigger_name ? f->trigger_name : "(none)",
		     (int)f->trigger_visible);

	/* Passthrough when trigger isn't visible in program scene. */
	if (!f->trigger_visible) {
		obs_source_skip_video_filter(f->context);
		if (f->frames.size > 0)
			reset_buffer_contents(f);
		return;
	}

	obs_source_t *target = obs_filter_get_target(f->context);
	obs_source_t *parent = obs_filter_get_parent(f->context);

	if (!f->target_valid || !target || !parent) {
		/* Can't do anything; render transparent so camera doesn't
		 * show through. */
		draw_transparent(
			obs_source_get_base_width(target),
			obs_source_get_base_height(target));
		return;
	}

	if (!f->frames.size) {
		/* Buffer not yet allocated this tick — render transparent. */
		draw_transparent(f->cx, f->cy);
		return;
	}

	if (f->processed_frame) {
		draw_frame(f);
		return;
	}

	struct frame frame;
	deque_pop_front(&f->frames, &frame, sizeof(frame));

	const enum gs_color_space preferred_spaces[] = {
		GS_CS_SRGB,
		GS_CS_SRGB_16F,
		GS_CS_709_EXTENDED,
	};
	const enum gs_color_space space = obs_source_get_color_space(
		target, OBS_COUNTOF(preferred_spaces), preferred_spaces);
	const enum gs_color_format format = gs_get_format_from_space(space);
	if (gs_texrender_get_format(frame.render) != format) {
		gs_texrender_destroy(frame.render);
		frame.render = gs_texrender_create(format, GS_ZS_NONE);
	}

	gs_texrender_reset(frame.render);

	gs_blend_state_push();
	gs_blend_function(GS_BLEND_ONE, GS_BLEND_ZERO);

	if (gs_texrender_begin_with_color_space(frame.render, f->cx, f->cy,
						space)) {
		uint32_t parent_flags = obs_source_get_output_flags(target);
		bool custom_draw = (parent_flags & OBS_SOURCE_CUSTOM_DRAW) != 0;
		bool async = (parent_flags & OBS_SOURCE_ASYNC) != 0;
		struct vec4 clear_color;
		vec4_zero(&clear_color);
		gs_clear(GS_CLEAR_COLOR, &clear_color, 0.0f, 0);
		gs_ortho(0.0f, (float)f->cx, 0.0f, (float)f->cy, -100.0f,
			 100.0f);

		if (target == parent && !custom_draw && !async)
			obs_source_default_render(target);
		else
			obs_source_video_render(target);

		gs_texrender_end(frame.render);
		frame.space = space;
	}

	gs_blend_state_pop();

	deque_push_back(&f->frames, &frame, sizeof(frame));
	draw_frame(f);
	f->processed_frame = true;
}

static enum gs_color_space cdf_get_color_space(
	void *data, size_t count, const enum gs_color_space *preferred_spaces)
{
	struct cdf_data *f = (struct cdf_data *)data;
	if (!f->trigger_visible || !f->target_valid || !f->frames.size)
		return (count > 0) ? preferred_spaces[0] : GS_CS_SRGB;

	struct frame frame;
	deque_peek_front(&f->frames, &frame, sizeof(frame));
	enum gs_color_space space = frame.space;
	for (size_t i = 0; i < count; ++i) {
		space = preferred_spaces[i];
		if (space == frame.space)
			break;
	}
	return space;
}

/* ── Filter registration & module entry ─────────────────── */

static struct cdf_data *g_instances[256] = {0};
static size_t g_instance_count = 0;

static void register_instance(struct cdf_data *f)
{
	if (g_instance_count < 256)
		g_instances[g_instance_count++] = f;
}

static void unregister_instance(struct cdf_data *f)
{
	for (size_t i = 0; i < g_instance_count; ++i) {
		if (g_instances[i] == f) {
			g_instances[i] =
				g_instances[--g_instance_count];
			g_instances[g_instance_count] = NULL;
			return;
		}
	}
}

static void *cdf_create_tracked(obs_data_t *settings, obs_source_t *context)
{
	struct cdf_data *f = (struct cdf_data *)cdf_create(settings, context);
	register_instance(f);
	return f;
}

static void cdf_destroy_tracked(void *data)
{
	struct cdf_data *f = (struct cdf_data *)data;
	unregister_instance(f);
	cdf_destroy(data);
}

static void on_frontend_event(enum obs_frontend_event ev, void *unused)
{
	(void)unused;
	if (ev != OBS_FRONTEND_EVENT_SCENE_CHANGED &&
	    ev != OBS_FRONTEND_EVENT_FINISHED_LOADING)
		return;
	for (size_t i = 0; i < g_instance_count; ++i) {
		struct cdf_data *f = g_instances[i];
		if (!f)
			continue;
		bool prev = f->trigger_visible;
		f->trigger_visible =
			trigger_visible_in_program(f->trigger_name);
		if (prev != f->trigger_visible)
			blog(LOG_INFO,
			     "[Conditional Delay] trigger='%s' visible=%d "
			     "(scene change)",
			     f->trigger_name ? f->trigger_name : "(none)",
			     (int)f->trigger_visible);
	}
}

static struct obs_source_info conditional_delay_filter = {
	.id = "conditional_render_delay",
	.type = OBS_SOURCE_TYPE_FILTER,
	.output_flags = OBS_SOURCE_VIDEO,
	.get_name = cdf_get_name,
	.create = cdf_create_tracked,
	.destroy = cdf_destroy_tracked,
	.update = cdf_update,
	.get_defaults = cdf_get_defaults,
	.get_properties = cdf_get_properties,
	.video_tick = cdf_video_tick,
	.video_render = cdf_video_render,
	.video_get_color_space = cdf_get_color_space,
};

bool obs_module_load(void)
{
	obs_register_source(&conditional_delay_filter);
	obs_frontend_add_event_callback(on_frontend_event, NULL);
	blog(LOG_INFO, "[Conditional Delay] Plugin loaded (version %s)",
	     PROJECT_VERSION);
	return true;
}

void obs_module_unload(void)
{
	/* nothing — frontend callback array gets cleaned up by OBS */
}
