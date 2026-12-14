// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Kirill Zorin

#include "dos.h"
#include "runtime.h"

#define SOKOL_GLCORE
#include "audio.h"
#include "crt.h"
#include "input.h"
#include "sokol/sokol_app.h"
#include "sokol/sokol_gfx.h"
#include "sokol/sokol_glue.h"
#include "sokol/sokol_log.h"

#include <cmath>
#include <string>
#include <string_view>

namespace
{

	constexpr int WINDOW_SCALE{3};
	constexpr double PIXEL_ASPECT{1.2};
	constexpr size_t PALETTE_COLORS{256};

	constexpr char VERTEX_SOURCE[]{
		R"(
#version 410
in vec2 pos;
out vec2 uv;
void main() {
  gl_Position = vec4(pos * 2.0 - 1.0, 0.0, 1.0);
  uv = vec2(pos.x, 1.0 - pos.y);
}
)"};

	constexpr char FRAGMENT_INPUTS[]{
		R"(
uniform sampler2D pixels;
#ifndef DIRECT_COLOR
uniform sampler2D palette;
#endif
in vec2 uv;
out vec4 color;
)"};

	constexpr char PLAIN_FRAGMENT_SOURCE[]{
		R"(
void main() {
#ifdef DIRECT_COLOR
  color = vec4(texture(pixels, uv).rgb, 1.0);
#else
  float index = texture(pixels, uv).r;
  color = texture(palette, vec2(index * (255.0 / 256.0) + (0.5 / 256.0), 0.5));
#endif
}
)"};

	// Adapted from Timothy Lottes's public-domain CRT shader (31 kHz VGA).
	constexpr char CRT_FRAGMENT_SOURCE[]{
		R"(
const float HARD_SCAN = -8.0;
const float HARD_PIXEL = -3.0;
const float BLOOM_AMOUNT = 0.15;
const float MASK_DARK = 0.5;
const float MASK_LIGHT = 1.5;
const float HARD_BLOOM_PIXEL = -1.5;
const float HARD_BLOOM_SCAN = -2.0;
const vec2 WARP = vec2(0.00375, 0.005);

vec3 decode(vec3 signal) {
  return mix(signal / 12.92, pow((signal + 0.055) / 1.055, vec3(2.4)),
             greaterThan(signal, vec3(0.04045)));
}

vec3 encode(vec3 light) {
  light = max(light, vec3(0.0));
  return mix(light * 12.92, 1.055 * pow(light, vec3(1.0 / 2.4)) - 0.055,
             greaterThanEqual(light, vec3(0.0031308)));
}

vec3 fetch(ivec2 position, int repeat) {
  ivec2 size = textureSize(pixels, 0);
  ivec2 raster = size * ivec2(1, repeat);
  if (any(lessThan(position, ivec2(0))) || any(greaterThanEqual(position, raster))) {
    return vec3(0.0);
  }
  position.y /= repeat;
#ifdef DIRECT_COLOR
  return decode(texelFetch(pixels, position, 0).rgb);
#else
  int index = int(texelFetch(pixels, position, 0).r * 255.0 + 0.5);
  return decode(texelFetch(palette, ivec2(index, 0), 0).rgb);
#endif
}

float gaussian(float distance, float hardness) {
  return exp2(hardness * distance * distance);
}

vec3 horizontal(ivec2 position, float distance, int radius, float hardness, int repeat) {
  vec3 light = vec3(0.0);
  float total = 0.0;
  for (int offset = -radius; offset <= radius; ++offset) {
    float weight = gaussian(distance + float(offset), hardness);
    light += fetch(position + ivec2(offset, 0), repeat) * weight;
    total += weight;
  }
  return light / total;
}

vec3 phosphors(vec2 position) {
  ivec2 cell = ivec2(floor(position * vec2(2.0, 1.0)));
  int phase = (cell.x + cell.y * 3) % 6;
  vec3 mask = vec3(MASK_DARK);
  if (phase < 2) {
    mask.r = MASK_LIGHT;
  } else if (phase < 4) {
    mask.g = MASK_LIGHT;
  } else {
    mask.b = MASK_LIGHT;
  }
  return mask;
}

void main() {
  vec2 size = vec2(textureSize(pixels, 0));
  vec2 output_size = 1.0 / fwidth(uv);
  float aspect = size.x / (size.y * PIXEL_HEIGHT);
  float output_aspect = output_size.x / output_size.y;
  vec2 fit = max(vec2(output_aspect / aspect, aspect / output_aspect), vec2(1.0));
  vec2 centered = (uv * 2.0 - 1.0) * fit;
  vec2 curved = centered * (1.0 + centered.yx * centered.yx * WARP);
  vec2 sample_uv = curved * 0.5 + 0.5;
  if (any(lessThan(sample_uv, vec2(0.0))) || any(greaterThan(sample_uv, vec2(1.0)))) {
    color = vec4(0.0, 0.0, 0.0, 1.0);
    return;
  }

  int repeat = size.y <= 240.0 ? 2 : 1;
  vec2 position = sample_uv * size * vec2(1.0, float(repeat));
  ivec2 center = ivec2(floor(position));
  vec2 distance = vec2(0.5) - fract(position);
  vec3 light = vec3(0.0);
  vec3 bloom = vec3(0.0);
  for (int row = -2; row <= 2; ++row) {
    ivec2 row_position = center + ivec2(0, row);
    float row_distance = distance.y + float(row);
    if (abs(row) <= 1) {
      int radius = row == 0 ? 2 : 1;
      vec3 row_color = horizontal(row_position, distance.x, radius, HARD_PIXEL, repeat);
      light += row_color * gaussian(row_distance, HARD_SCAN);
    }
    bool outer = abs(row) == 2;
    vec3 row_glow = horizontal(row_position, distance.x, outer ? 2 : 3,
                               outer ? HARD_PIXEL : HARD_BLOOM_PIXEL, repeat);
    bloom += row_glow * gaussian(row_distance, HARD_BLOOM_SCAN);
  }
  light = (light + bloom * BLOOM_AMOUNT) * phosphors(gl_FragCoord.xy);
  color = vec4(encode(light), 1.0);
}
)"};

	enum class ScreenEmulation
	{
		None,
		Crt,
		Arcade
	};

	struct Video
	{
		VmState* vm{};
		Atom frame_proc{};
		int width{};
		int height{};
		sg_pixel_format format{SG_PIXELFORMAT_NONE};
		sg_image framebuffer{};
		sg_image palette{};
		sg_view framebuffer_view{};
		sg_view palette_view{};
		sg_sampler sampler{};
		sg_pipeline indexed_pipeline{};
		sg_pipeline rgba_pipeline{};
		sg_buffer quad{};
		dos::ArcadeCrt arcade_crt;
		ScreenEmulation screen_emulation{ScreenEmulation::None};
		bool ready{};
		bool palette_dirty{};
		uint8_t rgba[PALETTE_COLORS * 4]{};
		dos::Input input;

		double pixel_height() const
		{
			return screen_emulation == ScreenEmulation::Arcade ? 1.0 : PIXEL_ASPECT;
		}
	};

	Video video{};
	dos::Audio audio;

	constexpr std::string_view MOUSE_NAMES[]{"left", "right", "middle"};
	static_assert(SAPP_MOUSEBUTTON_LEFT == 0 && SAPP_MOUSEBUTTON_RIGHT == 1 && SAPP_MOUSEBUTTON_MIDDLE == 2);

	struct KeyName
	{
		std::string_view name;
		sapp_keycode code;
	};

	constexpr KeyName KEY_NAMES[]{
		{"up", SAPP_KEYCODE_UP},
		{"down", SAPP_KEYCODE_DOWN},
		{"left", SAPP_KEYCODE_LEFT},
		{"right", SAPP_KEYCODE_RIGHT},
		{"escape", SAPP_KEYCODE_ESCAPE},
		{"space", SAPP_KEYCODE_SPACE},
		{"enter", SAPP_KEYCODE_ENTER},
		{"tab", SAPP_KEYCODE_TAB},
		{"backspace", SAPP_KEYCODE_BACKSPACE},
		{"control", SAPP_KEYCODE_LEFT_CONTROL},
		{"alt", SAPP_KEYCODE_LEFT_ALT},
		{"shift", SAPP_KEYCODE_LEFT_SHIFT},
		{"right-control", SAPP_KEYCODE_RIGHT_CONTROL},
		{"right-alt", SAPP_KEYCODE_RIGHT_ALT},
		{"right-shift", SAPP_KEYCODE_RIGHT_SHIFT},
		{"caps-lock", SAPP_KEYCODE_CAPS_LOCK},
		{"pause", SAPP_KEYCODE_PAUSE},
		{"insert", SAPP_KEYCODE_INSERT},
		{"delete", SAPP_KEYCODE_DELETE},
		{"home", SAPP_KEYCODE_HOME},
		{"end", SAPP_KEYCODE_END},
		{"page-up", SAPP_KEYCODE_PAGE_UP},
		{"page-down", SAPP_KEYCODE_PAGE_DOWN},
		{"minus", SAPP_KEYCODE_MINUS},
		{"equal", SAPP_KEYCODE_EQUAL},
		{"left-bracket", SAPP_KEYCODE_LEFT_BRACKET},
		{"right-bracket", SAPP_KEYCODE_RIGHT_BRACKET},
		{"semicolon", SAPP_KEYCODE_SEMICOLON},
		{"apostrophe", SAPP_KEYCODE_APOSTROPHE},
		{"grave", SAPP_KEYCODE_GRAVE_ACCENT},
		{"backslash", SAPP_KEYCODE_BACKSLASH},
		{"comma", SAPP_KEYCODE_COMMA},
		{"period", SAPP_KEYCODE_PERIOD},
		{"slash", SAPP_KEYCODE_SLASH},
		{"f1", SAPP_KEYCODE_F1},
		{"f2", SAPP_KEYCODE_F2},
		{"f3", SAPP_KEYCODE_F3},
		{"f4", SAPP_KEYCODE_F4},
		{"f5", SAPP_KEYCODE_F5},
		{"f6", SAPP_KEYCODE_F6},
		{"f7", SAPP_KEYCODE_F7},
		{"f8", SAPP_KEYCODE_F8},
		{"f9", SAPP_KEYCODE_F9},
		{"f10", SAPP_KEYCODE_F10},
		{"f11", SAPP_KEYCODE_F11},
		{"f12", SAPP_KEYCODE_F12}};

	dos::Audio::Channel voice_index(VmState& s, Atom channel)
	{
		const std::string& name{*slow_unbox<Symbol>(s, channel)};

		if (name == "digi")
		{
			return dos::Audio::Digi;
		}
		if (name == "pc")
		{
			return dos::Audio::Pc;
		}

		JET_DIE(&s, "sound channel: unknown channel '{}', expected 'digi or 'pc", name);
	}

	void set_framebuffer(int width, int height, sg_pixel_format format)
	{
		if (width == video.width && height == video.height && format == video.format)
		{
			return;
		}

		if (format != SG_PIXELFORMAT_NONE)
		{
			sg_image_desc image{};
			image.type = SG_IMAGETYPE_2D;
			image.usage.stream_update = true;
			image.width = width;
			image.height = height;
			image.pixel_format = format;
			sg_image framebuffer{sg_make_image(&image)};
			JET_DIE_UNLESS(video.vm, sg_query_image_state(framebuffer) == SG_RESOURCESTATE_VALID, "framebuffer: image creation failed");

			sg_view_desc view{};
			view.texture.image = framebuffer;
			sg_view framebuffer_view{sg_make_view(&view)};
			JET_DIE_UNLESS(video.vm, sg_query_view_state(framebuffer_view) == SG_RESOURCESTATE_VALID, "framebuffer: view creation failed");

			if (video.format != SG_PIXELFORMAT_NONE)
			{
				sg_destroy_view(video.framebuffer_view);
				sg_destroy_image(video.framebuffer);
			}
			video.framebuffer = framebuffer;
			video.framebuffer_view = framebuffer_view;
		}
		video.format = format;
		video.width = width;
		video.height = height;
	}

	void init_cb()
	{
		sg_desc setup{};
		setup.logger.func = slog_func;
		setup.environment = sglue_environment();
		sg_setup(&setup);
		int limit{sg_query_limits().max_image_size_2d};
		JET_DIE_UNLESS(video.vm, video.width <= limit && video.height <= limit, "frame-loop: framebuffer exceeds {}", limit);

		sg_image_desc palette_image{};
		palette_image.type = SG_IMAGETYPE_2D;
		palette_image.usage.stream_update = true;
		palette_image.width = static_cast<int>(PALETTE_COLORS);
		palette_image.height = 1;
		palette_image.pixel_format = SG_PIXELFORMAT_RGBA8;
		video.palette = sg_make_image(&palette_image);

		sg_view_desc palette_view{};
		palette_view.texture.image = video.palette;
		video.palette_view = sg_make_view(&palette_view);

		sg_sampler_desc sampler{};
		sampler.min_filter = SG_FILTER_NEAREST;
		sampler.mag_filter = SG_FILTER_NEAREST;
		sampler.wrap_u = SG_WRAP_CLAMP_TO_EDGE;
		sampler.wrap_v = SG_WRAP_CLAMP_TO_EDGE;
		video.sampler = sg_make_sampler(&sampler);

		static const float corners[]{0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f};
		sg_buffer_desc quad{};
		quad.size = sizeof(corners);
		quad.usage.vertex_buffer = true;
		quad.usage.immutable = true;
		quad.data.ptr = corners;
		quad.data.size = sizeof(corners);
		video.quad = sg_make_buffer(&quad);

		if (video.screen_emulation == ScreenEmulation::Arcade)
		{
			video.arcade_crt.init(video.width, video.height);
		}
		else
		{
			auto&& make_pipeline = [](bool indexed)
			{
				std::string fragment_source{"#version 410\n"};
				if (!indexed)
				{
					fragment_source += "#define DIRECT_COLOR\n";
				}
				fragment_source += "#define PIXEL_HEIGHT " + std::to_string(video.pixel_height()) + "\n";
				fragment_source += FRAGMENT_INPUTS;
				fragment_source += video.screen_emulation == ScreenEmulation::None ? PLAIN_FRAGMENT_SOURCE : CRT_FRAGMENT_SOURCE;

				sg_shader_desc shader{};
				shader.vertex_func.source = VERTEX_SOURCE;
				shader.fragment_func.source = fragment_source.c_str();
				shader.attrs[0].base_type = SG_SHADERATTRBASETYPE_FLOAT;
				shader.attrs[0].glsl_name = "pos";
				shader.samplers[0].stage = SG_SHADERSTAGE_FRAGMENT;
				shader.samplers[0].sampler_type = SG_SAMPLERTYPE_FILTERING;
				for (size_t slot{0}; slot < (indexed ? 2u : 1u); slot++)
				{
					shader.views[slot].texture.stage = SG_SHADERSTAGE_FRAGMENT;
					shader.views[slot].texture.image_type = SG_IMAGETYPE_2D;
					shader.views[slot].texture.sample_type = SG_IMAGESAMPLETYPE_FLOAT;
					shader.texture_sampler_pairs[slot].stage = SG_SHADERSTAGE_FRAGMENT;
					shader.texture_sampler_pairs[slot].view_slot = static_cast<uint8_t>(slot);
					shader.texture_sampler_pairs[slot].sampler_slot = 0;
				}
				shader.texture_sampler_pairs[0].glsl_name = "pixels";
				if (indexed)
				{
					shader.texture_sampler_pairs[1].glsl_name = "palette";
				}

				sg_pipeline_desc pipeline{};
				pipeline.shader = sg_make_shader(&shader);
				pipeline.layout.attrs[0].format = SG_VERTEXFORMAT_FLOAT2;
				pipeline.primitive_type = SG_PRIMITIVETYPE_TRIANGLE_STRIP;
				return sg_make_pipeline(&pipeline);
			};

			video.indexed_pipeline = make_pipeline(true);
			video.rgba_pipeline = make_pipeline(false);
		}

		video.ready = true;
		video.palette_dirty = true;
	}

	void frame_cb()
	{
		jet_enter_vm(*video.vm, video.frame_proc, nullptr, 0);
		video.input.finish_frame();
	}

	void event_cb(const sapp_event* event)
	{
		video.input.handle(*event);
	}

	void cleanup_cb()
	{
		video.arcade_crt.shutdown();
		sg_shutdown();
		audio.shutdown();
	}

} // namespace

static Atom frame_loop(
	VmState& s,
	Atom title,
	Atom width,
	Atom height,
	Atom emulation,
	Atom fullscreen,
	Atom frame)
{
	JET_DIE_UNLESS(&s, video.vm == nullptr, "frame-loop: already running");

	const std::string& emulation_name{*slow_unbox<Symbol>(s, emulation)};
	if (emulation_name == "none")
	{
		video.screen_emulation = ScreenEmulation::None;
	}
	else if (emulation_name == "crt")
	{
		video.screen_emulation = ScreenEmulation::Crt;
	}
	else if (emulation_name == "arcade")
	{
		video.screen_emulation = ScreenEmulation::Arcade;
	}
	else
	{
		JET_DIE(&s, "frame-loop: unknown screen emulation '{}', expected 'none', 'crt' or 'arcade'", emulation_name);
	}

	double columns{slow_unbox<Number>(s, width)};
	double rows{slow_unbox<Number>(s, height)};
	JET_DIE_UNLESS(
		&s,
		columns >= 1 && columns <= INT32_MAX / WINDOW_SCALE && columns == std::floor(columns)
		&& rows >= 1 && rows <= INT32_MAX / (WINDOW_SCALE * video.pixel_height()) && rows == std::floor(rows),
		"frame-loop: invalid window dimensions {}x{}", columns, rows);
	video.vm = &s;
	video.frame_proc = frame;
	video.width = static_cast<int>(columns);
	video.height = static_cast<int>(rows);
	JET_DIE_UNLESS(&s, is_type<jet::Type::Boolean>(fullscreen), "frame-loop: fullscreen expects a boolean");

	s.stack_top = s.stack_base + s.frames.back().top;

	sapp_desc app{};
	app.init_cb = init_cb;
	app.frame_cb = frame_cb;
	app.cleanup_cb = cleanup_cb;
	app.event_cb = event_cb;
	app.width = video.width * WINDOW_SCALE;
	app.height = static_cast<int>(video.height * WINDOW_SCALE * video.pixel_height());
	app.high_dpi = true;
	app.fullscreen = unbox<bool>(fullscreen);
	app.window_title = slow_unbox<String>(s, title)->c_str();
	app.logger.func = slog_func;
	sapp_run(&app);

	vm_exit(s, 0);
}

static Number output_width(VmState& vm)
{
	JET_DIE_UNLESS(&vm, video.ready, "output-width: no window; call frame-loop first");
	return Number::from_ieee(sapp_width());
}

static Number output_height(VmState& vm)
{
	JET_DIE_UNLESS(&vm, video.ready, "output-height: no window; call frame-loop first");
	return Number::from_ieee(sapp_height());
}

static Atom set_framebuffer_size(VmState& vm, Atom width, Atom height)
{
	JET_DIE_UNLESS(&vm, video.ready, "set-framebuffer-size: no window; call frame-loop first");
	double columns{static_cast<double>(slow_unbox<Number>(vm, width))};
	double rows{static_cast<double>(slow_unbox<Number>(vm, height))};
	int limit{sg_query_limits().max_image_size_2d};
	JET_DIE_UNLESS(
		&vm,
		columns >= 1 && columns <= limit && columns == std::floor(columns)
		&& rows >= 1 && rows <= limit && rows == std::floor(rows),
		"set-framebuffer-size: dimensions must be integers from 1 to {}",
		limit);
	set_framebuffer(static_cast<int>(columns), static_cast<int>(rows), video.format);
	return Atom{};
}

static Atom present(VmState& state, Atom pixels, sg_pixel_format format)
{
	bool indexed{format == SG_PIXELFORMAT_R8};
	const char* name{indexed ? "display-framebuffer" : "display-framebuffer-rgba"};
	JET_DIE_UNLESS(&state, video.ready, "{}: no window; call frame-loop first", name);

	const ByteVector& bytes{*slow_unbox<ByteVector>(state, pixels)};
	size_t stride{indexed ? 1u : 4u};
	size_t width{static_cast<size_t>(video.width)};
	size_t height{static_cast<size_t>(video.height)};
	JET_DIE_UNLESS(&state, width <= SIZE_MAX / stride / height, "{}: framebuffer too large", name);
	size_t expected{width * height * stride};
	JET_DIE_UNLESS(&state, bytes.size() == expected, "{}: {} bytes, expected {}", name, bytes.size(), expected);

	set_framebuffer(video.width, video.height, format);

	sg_image_data upload{};
	upload.mip_levels[0] = sg_range{bytes.data(), bytes.size()};
	sg_update_image(video.framebuffer, &upload);

	if (indexed && video.palette_dirty)
	{
		sg_image_data palette_upload{};
		palette_upload.mip_levels[0] = sg_range{video.rgba, sizeof(video.rgba)};
		sg_update_image(video.palette, &palette_upload);
		video.palette_dirty = false;
	}

	if (video.screen_emulation == ScreenEmulation::Arcade)
	{
		video.arcade_crt.render(
			video.quad,
			video.framebuffer_view,
			video.palette_view,
			indexed,
			video.width,
			video.height,
			sapp_width(),
			sapp_height(),
			sglue_swapchain());
	}
	else
	{
		sg_pass pass{};
		pass.action.colors[0].load_action = SG_LOADACTION_CLEAR;
		pass.action.colors[0].clear_value = {0.0f, 0.0f, 0.0f, 1.0f};
		pass.swapchain = sglue_swapchain();
		sg_begin_pass(&pass);

		sg_bindings bindings{};
		bindings.vertex_buffers[0] = video.quad;
		bindings.views[0] = video.framebuffer_view;
		if (indexed)
		{
			bindings.views[1] = video.palette_view;
		}
		bindings.samplers[0] = video.sampler;
		sg_apply_pipeline(indexed ? video.indexed_pipeline : video.rgba_pipeline);
		sg_apply_bindings(&bindings);
		sg_draw(0, 4, 1);

		sg_end_pass();
	}
	sg_commit();

	return Atom{};
}

static Atom display_framebuffer(VmState& state, Atom pixels)
{
	return present(state, pixels, SG_PIXELFORMAT_R8);
}

static Atom display_framebuffer_rgba(VmState& state, Atom pixels)
{
	return present(state, pixels, SG_PIXELFORMAT_RGBA8);
}

static Atom set_palette(VmState& s, Atom colors)
{
	ByteVector& bytes{*slow_unbox<ByteVector>(s, colors)};
	JET_DIE_UNLESS(
		&s,
		bytes.size() == PALETTE_COLORS * 3,
		"set-palette: {} bytes, expected {}",
		bytes.size(),
		PALETTE_COLORS * 3);

	for (size_t index{0}; index < PALETTE_COLORS; index++)
	{
		for (size_t channel{0}; channel < 3; channel++)
		{
			uint8_t six_bit{bytes[index * 3 + channel]};
			video.rgba[index * 4 + channel] = static_cast<uint8_t>((six_bit << 2) | (six_bit >> 4));
		}
		video.rgba[index * 4 + 3] = 255;
	}

	// sokol allows one update per image and frame, and a fade sets the palette many times per frame,
	// so the upload waits for the next framebuffer display.
	video.palette_dirty = true;

	return Atom{};
}

static Atom play_sound(VmState& s, Atom channel, Atom pcm, Atom rate)
{
	dos::Audio::Channel slot{voice_index(s, channel)};
	const ByteVector& bytes{*slow_unbox<ByteVector>(s, pcm)};
	double hertz{slow_unbox<Number>(s, rate)};
	JET_DIE_UNLESS(&s, hertz > 0.0, "play-sound: rate is {}", hertz);
	JET_DIE_UNLESS(&s, !bytes.empty(), "play-sound: no samples");

	audio.play(slot, bytes, hertz);
	return Atom{};
}

static bool pcm_open(VmState& state, Atom rate, Atom capacity)
{
	uint64_t hertz{slow_unbox<uint64_t>(state, rate)};
	uint64_t length{slow_unbox<uint64_t>(state, capacity)};
	JET_DIE_UNLESS(&state, hertz > 0 && hertz <= UINT32_MAX, "pcm-open: invalid sample rate {}", hertz);
	JET_DIE_UNLESS(&state, length > 0 && length <= UINT32_MAX, "pcm-open: invalid capacity {}", length);
	JET_DIE_UNLESS(&state, !audio.has_pcm(), "pcm-open: stream already open");

	return audio.open_pcm(static_cast<uint32_t>(hertz), length);
}

static Number pcm_write(VmState& state, Atom samples, Atom start, Atom count)
{
	const ByteVector& bytes{*slow_unbox<ByteVector>(state, samples)};
	uint64_t offset{slow_unbox<uint64_t>(state, start)};
	uint64_t requested{slow_unbox<uint64_t>(state, count)};
	size_t length{bytes.size() / dos::PcmStream::FRAME_BYTES};
	JET_DIE_UNLESS(&state, bytes.size() % dos::PcmStream::FRAME_BYTES == 0, "pcm-write: incomplete stereo frame");
	JET_DIE_UNLESS(&state, offset <= length && requested <= length - offset, "pcm-write: invalid frame range");
	JET_DIE_UNLESS(&state, audio.has_pcm(), "pcm-write: stream not open");

	return Number::trusted(audio.write_pcm(bytes.data() + offset * dos::PcmStream::FRAME_BYTES, requested));
}

static Number pcm_queued(VmState& state)
{
	JET_DIE_UNLESS(&state, audio.has_pcm(), "pcm-queued: stream not open");
	return Number::trusted(audio.queued_pcm());
}

static Atom pcm_clear(VmState& state)
{
	JET_DIE_UNLESS(&state, audio.has_pcm(), "pcm-clear: stream not open");
	audio.clear_pcm();
	return Atom{};
}

static Atom pcm_close(VmState&)
{
	audio.close_pcm();
	return Atom{};
}

static bool midi_open(VmState& state, Atom bank)
{
	const ByteVector& bytes{*slow_unbox<ByteVector>(state, bank)};
	JET_DIE_UNLESS(&state, !audio.has_midi(), "midi-open: device already open");
	return audio.open_midi(bytes);
}

static Atom midi_write(VmState& state, Atom status, Atom first, Atom second)
{
	uint8_t command{as_uint8_or_die(state, status)};
	uint8_t data1{as_uint8_or_die(state, first)};
	uint8_t data2{as_uint8_or_die(state, second)};
	JET_DIE_UNLESS(&state, dos::MidiDevice::valid(command, data1, data2), "midi-write: invalid channel message");
	JET_DIE_UNLESS(&state, audio.has_midi(), "midi-write: device not open");

	audio.write_midi(command, data1, data2);
	return Atom{};
}

static Atom midi_close(VmState&)
{
	audio.close_midi();
	return Atom{};
}

static bool adlib_reset(VmState&)
{
	return audio.reset_adlib();
}

static Atom adlib_write(VmState& s, Atom register_value, Atom data_value)
{
	uint8_t register_byte{as_uint8_or_die(s, register_value)};
	uint8_t data_byte{as_uint8_or_die(s, data_value)};
	JET_DIE_UNLESS(&s, audio.write_adlib(register_byte, data_byte), "adlib-write: audio device is unavailable");
	return Atom{};
}

static Atom set_sound_attenuation(VmState& s, Atom left, Atom right)
{
	int left_step{static_cast<int>(slow_unbox<Number>(s, left))};
	int right_step{static_cast<int>(slow_unbox<Number>(s, right))};
	JET_DIE_UNLESS(
		&s,
		left_step >= 0 && left_step <= dos::Audio::MAX_ATTENUATION &&
		right_step >= 0 && right_step <= dos::Audio::MAX_ATTENUATION,
		"set-sound-attenuation: {} and {}, expected 0 to {}",
		left_step,
		right_step,
		dos::Audio::MAX_ATTENUATION);

	audio.attenuate(left_step, right_step);
	return Atom{};
}

static Atom stop_sound(VmState& s, Atom channel)
{
	audio.stop(voice_index(s, channel));
	return Atom{};
}

static bool sound_playing(VmState& s, Atom channel)
{
	return audio.playing(voice_index(s, channel));
}

static Atom button_event(VmState& state, bool down, std::string_view name)
{
	Atom fields[]{box(state.symbols.intern(down ? "down" : "up")), box(state.symbols.intern(name))};
	return vector_ctor(state, fields, fields + 2);
}

static bool key_down(VmState& state, Atom key)
{
	const std::string& name{*slow_unbox<Symbol>(state, key)};
	if (name.size() == 1)
	{
		if (name[0] >= 'a' && name[0] <= 'z')
		{
			return video.input.keyboard.down(static_cast<sapp_keycode>(SAPP_KEYCODE_A + name[0] - 'a'));
		}
		if (name[0] >= '0' && name[0] <= '9')
		{
			return video.input.keyboard.down(static_cast<sapp_keycode>(SAPP_KEYCODE_0 + name[0] - '0'));
		}
	}
	for (const auto& [label, code] : KEY_NAMES)
	{
		if (label == name)
		{
			return video.input.keyboard.down(code);
		}
	}
	JET_DIE(&state, "key-down?: unknown key '{}'", name);
}

static Atom dequeue_key_event(VmState& state)
{
	while (const dos::Keyboard::Event* event = video.input.keyboard.dequeue())
	{
		if (event->code >= SAPP_KEYCODE_A && event->code <= SAPP_KEYCODE_Z)
		{
			constexpr std::string_view letters{"abcdefghijklmnopqrstuvwxyz"};
			return button_event(state, event->down, letters.substr(event->code - SAPP_KEYCODE_A, 1));
		}
		if (event->code >= SAPP_KEYCODE_0 && event->code <= SAPP_KEYCODE_9)
		{
			constexpr std::string_view digits{"0123456789"};
			return button_event(state, event->down, digits.substr(event->code - SAPP_KEYCODE_0, 1));
		}
		for (const auto& [name, code] : KEY_NAMES)
		{
			if (event->code == code)
			{
				return button_event(state, event->down, name);
			}
		}
	}
	return box(false);
}

static Number get_mouse_motion_x(VmState&)
{
	double delta{video.input.dx};
	video.input.dx = 0.0;
	return Number::from_ieee(delta);
}

static Number get_mouse_motion_y(VmState&)
{
	double delta{video.input.dy};
	video.input.dy = 0.0;
	return Number::from_ieee(delta);
}

static bool mouse_button_down(VmState& state, Atom button)
{
	const std::string& name{*slow_unbox<Symbol>(state, button)};
	for (size_t index{0}; index < std::size(MOUSE_NAMES); ++index)
	{
		if (MOUSE_NAMES[index] == name)
		{
			return video.input.mouse.down(static_cast<sapp_mousebutton>(index));
		}
	}
	JET_DIE(&state, "mouse-button-down?: unknown button '{}'", name);
}

static Atom dequeue_mouse_event(VmState& state)
{
	const dos::MouseButtons::Event* event{video.input.mouse.dequeue()};
	return event ? button_event(state, event->down, MOUSE_NAMES[event->code]) : box(false);
}

static Atom set_window_title(VmState& s, Atom title)
{
	sapp_set_window_title(slow_unbox<String>(s, title)->c_str());
	return Atom{};
}

static Atom request_quit(VmState&)
{
	sapp_request_quit();
	return Atom{};
}

void init_dos(VmState& s)
{
	Env& env{s.env};
	env.bind("dos:frame-loop", make_prim<frame_loop>(s));
	env.bind("dos:output-width", make_prim<output_width>(s));
	env.bind("dos:output-height", make_prim<output_height>(s));
	env.bind("dos:set-framebuffer-size", make_prim<set_framebuffer_size>(s));
	env.bind("dos:display-framebuffer", make_prim<display_framebuffer>(s));
	env.bind("dos:display-framebuffer-rgba", make_prim<display_framebuffer_rgba>(s));
	env.bind("dos:set-palette", make_prim<set_palette>(s));
	env.bind("dos:key-down?", make_prim<key_down>(s));
	env.bind("dos:dequeue-key-event", make_prim<dequeue_key_event>(s));
	env.bind("dos:get-mouse-motion-x", make_prim<get_mouse_motion_x>(s));
	env.bind("dos:get-mouse-motion-y", make_prim<get_mouse_motion_y>(s));
	env.bind("dos:mouse-button-down?", make_prim<mouse_button_down>(s));
	env.bind("dos:dequeue-mouse-event", make_prim<dequeue_mouse_event>(s));
	env.bind("dos:play-sound", make_prim<play_sound>(s));
	env.bind("dos:stop-sound", make_prim<stop_sound>(s));
	env.bind("dos:pcm-open", make_prim<pcm_open>(s));
	env.bind("dos:pcm-write", make_prim<pcm_write>(s));
	env.bind("dos:pcm-queued", make_prim<pcm_queued>(s));
	env.bind("dos:pcm-clear", make_prim<pcm_clear>(s));
	env.bind("dos:pcm-close", make_prim<pcm_close>(s));
	env.bind("dos:midi-open", make_prim<midi_open>(s));
	env.bind("dos:midi-write", make_prim<midi_write>(s));
	env.bind("dos:midi-close", make_prim<midi_close>(s));
	env.bind("dos:adlib-reset", make_prim<adlib_reset>(s));
	env.bind("dos:adlib-write", make_prim<adlib_write>(s));
	env.bind("dos:set-sound-attenuation", make_prim<set_sound_attenuation>(s));
	env.bind("dos:sound-playing?", make_prim<sound_playing>(s));
	env.bind("dos:set-window-title", make_prim<set_window_title>(s));
	env.bind("dos:request-quit", make_prim<request_quit>(s));
}
