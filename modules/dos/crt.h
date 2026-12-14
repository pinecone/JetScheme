// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Kirill Zorin
//
// Multi-pass FP16 linear-light emulation of a 15 kHz Sega arcade CRT
// (Nanao MS8-26 chassis + Toshiba A63 26" curved slot-mask tube).
//
// Optical stages in physical order:
//   Pass 0: CRT 2.45 EOTF, Japanese P22 / 9300K colorimetry, P22 persistence (src WxH, RGBA16F)
//   Pass 1: Dual-scale bilinear-optimized separable Gaussian scatter pyramid
//           (320x240 medium phosphor bloom + 160x120 wide faceplate halation, RGBA16F)
//   Pass 2: Curved faceplate, radial corner RGB deconvergence, 15 kHz luminance-dependent
//           scanlines, pre-mask halation, DPI-adaptive staggered RGB slot mask, mask-aware
//           brightpass bloom, post-mask wide glass faceplate diffusion, tube vignette,
//           rounded bezel mask, hue-preserving highlight roll-off, sRGB encode (swapchain).

#pragma once

#include "sokol/sokol_gfx.h"

#include <cstdint>
#include <string>

namespace dos
{

	class ArcadeCrt
	{
	public:
		static constexpr int MED_WIDTH{320};
		static constexpr int MED_HEIGHT{240};
		static constexpr int WIDE_WIDTH{160};
		static constexpr int WIDE_HEIGHT{120};

		void init(int src_width, int src_height)
		{
			sg_sampler_desc nearest_desc{};
			nearest_desc.min_filter = SG_FILTER_NEAREST;
			nearest_desc.mag_filter = SG_FILTER_NEAREST;
			nearest_desc.wrap_u = SG_WRAP_CLAMP_TO_EDGE;
			nearest_desc.wrap_v = SG_WRAP_CLAMP_TO_EDGE;
			nearest_sampler_ = sg_make_sampler(&nearest_desc);

			sg_sampler_desc linear_desc{};
			linear_desc.min_filter = SG_FILTER_LINEAR;
			linear_desc.mag_filter = SG_FILTER_LINEAR;
			linear_desc.wrap_u = SG_WRAP_CLAMP_TO_EDGE;
			linear_desc.wrap_v = SG_WRAP_CLAMP_TO_EDGE;
			linear_sampler_ = sg_make_sampler(&linear_desc);

			med_h_ = make_target(MED_WIDTH, MED_HEIGHT);
			med_v_ = make_target(MED_WIDTH, MED_HEIGHT);
			wide_h_ = make_target(WIDE_WIDTH, WIDE_HEIGHT);
			wide_v_ = make_target(WIDE_WIDTH, WIDE_HEIGHT);

			ensure_source_targets(src_width, src_height);

			linearize_indexed_ = make_linearize_pipeline(true);
			linearize_rgba_ = make_linearize_pipeline(false);
			blur_med_ = make_blur_pipeline(false);
			blur_wide_ = make_blur_pipeline(true);
			present_ = make_present_pipeline();

			initialized_ = true;
		}

		void render(
			sg_buffer quad,
			sg_view framebuffer_view,
			sg_view palette_view,
			bool indexed,
			int src_width,
			int src_height,
			int vp_width,
			int vp_height,
			sg_swapchain swapchain)
		{
			ensure_source_targets(src_width, src_height);

			const int safe_vp_w{vp_width > 0 ? vp_width : 1};
			const int safe_vp_h{vp_height > 0 ? vp_height : 1};
			const int prev_idx{1 - curr_idx_};

			// Pass 0: Linearize + CRT gamma + P22/9300K + P22 phosphor persistence
			{
				sg_pass pass{};
				pass.attachments.colors[0] = linear_[curr_idx_].att;
				pass.action.colors[0].load_action = SG_LOADACTION_DONTCARE;
				sg_begin_pass(&pass);

				sg_apply_pipeline(indexed ? linearize_indexed_.pipeline : linearize_rgba_.pipeline);

				sg_bindings bindings{};
				bindings.vertex_buffers[0] = quad;
				bindings.views[0] = framebuffer_view;
				if (indexed)
				{
					bindings.views[1] = palette_view;
					bindings.views[2] = linear_[prev_idx].tex;
				}
				else
				{
					bindings.views[1] = linear_[prev_idx].tex;
				}
				bindings.samplers[0] = nearest_sampler_;
				sg_apply_bindings(&bindings);

				LinearizeParams params{has_prev_ ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f};
				sg_apply_uniforms(0, sg_range{&params, sizeof(params)});
				sg_draw(0, 4, 1);
				sg_end_pass();
			}

			// Pass 1a: Medium scatter horizontal (linear_curr -> med_h)
			run_blur_pass(quad, blur_med_.pipeline, linear_[curr_idx_].tex, med_h_.att, 1.0f / static_cast<float>(MED_WIDTH), 0.0f);
			// Pass 1b: Medium scatter vertical (med_h -> med_v)
			run_blur_pass(quad, blur_med_.pipeline, med_h_.tex, med_v_.att, 0.0f, 1.0f / static_cast<float>(MED_HEIGHT));
			// Pass 1c: Wide glass halation horizontal (med_v -> wide_h)
			run_blur_pass(quad, blur_wide_.pipeline, med_v_.tex, wide_h_.att, 1.0f / static_cast<float>(WIDE_WIDTH), 0.0f);
			// Pass 1d: Wide glass halation vertical (wide_h -> wide_v)
			run_blur_pass(quad, blur_wide_.pipeline, wide_h_.tex, wide_v_.att, 0.0f, 1.0f / static_cast<float>(WIDE_HEIGHT));

			// Pass 2: Beam + scanlines + pre-mask halation + Toshiba slot mask +
			//         mask-aware bloom + post-mask glass diffusion + vignette + tone map -> swapchain
			{
				sg_pass pass{};
				pass.action.colors[0].load_action = SG_LOADACTION_CLEAR;
				pass.action.colors[0].clear_value = {0.0f, 0.0f, 0.0f, 1.0f};
				pass.swapchain = swapchain;
				sg_begin_pass(&pass);

				sg_apply_pipeline(present_.pipeline);

				sg_bindings bindings{};
				bindings.vertex_buffers[0] = quad;
				bindings.views[0] = linear_[curr_idx_].tex;
				bindings.views[1] = med_v_.tex;
				bindings.views[2] = wide_v_.tex;
				bindings.samplers[0] = nearest_sampler_;
				bindings.samplers[1] = linear_sampler_;
				sg_apply_bindings(&bindings);

				ViewportParams vp_params{
					static_cast<float>(src_width),
					static_cast<float>(src_height),
					static_cast<float>(safe_vp_w),
					static_cast<float>(safe_vp_h)};
				sg_apply_uniforms(0, sg_range{&vp_params, sizeof(vp_params)});
				sg_draw(0, 4, 1);
				sg_end_pass();
			}

			curr_idx_ = prev_idx;
			has_prev_ = true;
		}

		void shutdown()
		{
			if (!initialized_)
			{
				return;
			}
			destroy_target(linear_[0]);
			destroy_target(linear_[1]);
			destroy_target(med_h_);
			destroy_target(med_v_);
			destroy_target(wide_h_);
			destroy_target(wide_v_);
			destroy_stage(linearize_indexed_);
			destroy_stage(linearize_rgba_);
			destroy_stage(blur_med_);
			destroy_stage(blur_wide_);
			destroy_stage(present_);
			sg_destroy_sampler(nearest_sampler_);
			sg_destroy_sampler(linear_sampler_);
			initialized_ = false;
		}

	private:
		struct Target
		{
			sg_image image{};
			sg_view att{};
			sg_view tex{};
		};

		struct Stage
		{
			sg_shader shader{};
			sg_pipeline pipeline{};
		};

		struct LinearizeParams
		{
			float has_prev;
			float pad0;
			float pad1;
			float pad2;
		};

		struct BlurParams
		{
			float step_x;
			float step_y;
			float pad0;
			float pad1;
		};

		struct ViewportParams
		{
			float src_w;
			float src_h;
			float vp_w;
			float vp_h;
		};

		static constexpr char OFFSCREEN_VERTEX_SOURCE[]{R"(
#version 410
in vec2 pos;
out vec2 uv;
void main() {
  gl_Position = vec4(pos * 2.0 - 1.0, 0.0, 1.0);
  uv = pos;
}
)"};

		static constexpr char SCREEN_VERTEX_SOURCE[]{R"(
#version 410
in vec2 pos;
out vec2 uv;
void main() {
  gl_Position = vec4(pos * 2.0 - 1.0, 0.0, 1.0);
  uv = vec2(pos.x, 1.0 - pos.y);
}
)"};

		// Pass 0: CRT 2.45 EOTF + Toshiba A63 Japanese P22 / 9300K phosphors + P22 afterglow.
		static constexpr char LINEARIZE_FRAGMENT_BODY[]{R"(
uniform sampler2D pixels;
#ifndef DIRECT_COLOR
uniform sampler2D palette;
#endif
uniform sampler2D prev_frame;
uniform vec4 linearize_params;

in vec2 uv;
out vec4 color;

// Exact CIE 1931 Japanese NTSC-J P22 phosphor gamut -> sRGB (Rec.709 D65):
//   Primaries: R=(0.625, 0.340), G=(0.280, 0.595), B=(0.155, 0.070)
//   Source white: 9300K+27MPCD (0.28315, 0.29711), 65% Bradford adapted to D65, Y=1.0.
// (Column-major in GLSL.)
const mat3 P22_ARCADE = mat3(
   0.95148,  0.01799, -0.00279,
  -0.02854,  0.96030,  0.01157,
   0.02697,  0.02529,  1.10327
);

// P22 phosphor persistence per 60 Hz frame: Y2O2S:Eu (red) decays slowest,
// followed by ZnS:Cu,Al (green), then ZnS:Ag (blue).
const vec3 P22_DECAY = vec3(0.055, 0.025, 0.010);

void main() {
  ivec2 coord = ivec2(gl_FragCoord.xy);
#ifdef DIRECT_COLOR
  vec3 signal = texelFetch(pixels, coord, 0).rgb;
#else
  int index = int(texelFetch(pixels, coord, 0).r * 255.0 + 0.5);
  vec3 signal = texelFetch(palette, ivec2(index, 0), 0).rgb;
#endif

  // True CRT power-law electron gun EOTF (~2.45 gamma, no sRGB shadow toe).
  vec3 linear = pow(max(signal, vec3(0.0)), vec3(2.45));
  linear = max(P22_ARCADE * linear, vec3(0.0));

  if (linearize_params.x > 0.5) {
    vec3 prev = texelFetch(prev_frame, coord, 0).rgb;
    linear = max(linear, prev * P22_DECAY);
  }
  color = vec4(linear, 1.0);
}
)"};

		// Pass 1: Bilinear-optimized separable Gaussian blur (5 taps = 9-tap, 7 taps = 13-tap).
		static constexpr char BLUR_FRAGMENT_BODY[]{R"(
uniform sampler2D src_tex;
uniform vec4 blur_params;

in vec2 uv;
out vec4 color;

void main() {
  vec2 step_uv = blur_params.xy;
#ifdef WIDE_BLUR
  // 13-tap Gaussian (sigma ~ 3.6 texels at 160x120) packed into 7 bilinear fetches, exact unit sum.
  const float w0 = 0.11972;
  const float w12 = 0.21745;
  const float o12 = 1.47064;
  const float w34 = 0.14824;
  const float o34 = 3.43214;
  const float w56 = 0.07445;
  const float o56 = 5.39396;
  vec3 sum = texture(src_tex, uv).rgb * w0;
  sum += (texture(src_tex, uv + step_uv * o12).rgb + texture(src_tex, uv - step_uv * o12).rgb) * w12;
  sum += (texture(src_tex, uv + step_uv * o34).rgb + texture(src_tex, uv - step_uv * o34).rgb) * w34;
  sum += (texture(src_tex, uv + step_uv * o56).rgb + texture(src_tex, uv - step_uv * o56).rgb) * w56;
#else
  // 9-tap Gaussian (sigma ~ 2.1 texels at 320x240) packed into 5 bilinear fetches, exact unit sum.
  const float w0 = 0.20236;
  const float w12 = 0.30305;
  const float o12 = 1.40921;
  const float w34 = 0.09577;
  const float o34 = 3.29801;
  vec3 sum = texture(src_tex, uv).rgb * w0;
  sum += (texture(src_tex, uv + step_uv * o12).rgb + texture(src_tex, uv - step_uv * o12).rgb) * w12;
  sum += (texture(src_tex, uv + step_uv * o34).rgb + texture(src_tex, uv - step_uv * o34).rgb) * w34;
#endif
  color = vec4(sum, 1.0);
}
)"};

		// Pass 2 (fused final pass): Curvature + corner deconvergence + 15 kHz scanlines +
		// pre-mask halation + Toshiba A63 slot mask + mask-aware brightpass bloom +
		// post-mask wide glass faceplate diffusion + vignette + bezel + tone map + sRGB encode.
		static constexpr char PRESENT_FRAGMENT_BODY[]{R"(
uniform sampler2D linear_tex;
uniform sampler2D med_blur;
uniform sampler2D wide_blur;
uniform vec4 vp_params;

in vec2 uv;
out vec4 color;

const vec2 TUBE_WARP = vec2(0.018, 0.024);
// ~7.5 MHz -3 dB Nanao MS8-26 RGBS video amp bandwidth at 8 MHz System Multi 32 pixel clock.
const float HARD_PIXEL = -2.85;

float gaussian(float d, float hardness) {
  return exp2(hardness * d * d);
}

vec3 fetch_linear(ivec2 p, ivec2 size) {
  if (any(lessThan(p, ivec2(0))) || any(greaterThanEqual(p, size))) {
    return vec3(0.0);
  }
  return texelFetch(linear_tex, p, 0).rgb;
}

// Single-fetch 5-tap horizontal 15 kHz RGBS beam reconstruction with radial R/B deconvergence.
// Fetches each source texel once and evaluates shifted Gaussian weights for R (-deconv), G (0), B (+deconv).
vec3 sample_row_deconv(int cx, float dx, float deconv, int row, ivec2 size) {
  vec3 acc = vec3(0.0);
  vec3 total = vec3(0.0);
  for (int offset = -2; offset <= 2; ++offset) {
    vec3 texel = fetch_linear(ivec2(cx + offset, row), size);
    float base = dx + float(offset);
    vec3 w = vec3(
      gaussian(base + deconv, HARD_PIXEL),
      gaussian(base, HARD_PIXEL),
      gaussian(base - deconv, HARD_PIXEL));
    acc += texel * w;
    total += w;
  }
  return acc / total;
}

// Top-down physical Toshiba A63 slot mask parameterized by active tube pixel size and
// scanline pitch, with analytic energy normalization to a single physical transmission.
vec3 slot_mask(vec2 frag_xy, vec2 tube_px, float px_per_scanline) {
  const float DARK = 0.42;
  const float GUARD = 0.33;
  const float TARGET_GAIN = 0.72;

  int period_x = (tube_px.x >= 1800.0) ? 4 : 3;
  int period_y = (px_per_scanline < 4.2) ? 2 : period_x;
  float bridge = (period_y == 2) ? 0.85 : 0.74;

  ivec2 px = ivec2(floor(frag_xy));
  int triad = px.x / period_x;
  int col = px.x - triad * period_x;
  int stagger = (period_y == 4) ? 2 : 1;
  int slot_y = (px.y + (triad & 1) * stagger) % period_y;

  vec3 mask = vec3(DARK);
  if (col == 0) {
    mask.r = 1.0;
  } else if (col == 1) {
    mask.g = 1.0;
  } else if (col == 2) {
    mask.b = 1.0;
  } else {
    mask = vec3(GUARD);
  }
  if (slot_y == 0) {
    mask *= bridge;
  }

  float mean_col = (period_x == 4) ? (1.0 + 2.0 * DARK + GUARD) * 0.25 : (1.0 + 2.0 * DARK) / 3.0;
  float mean_row = (float(period_y - 1) + bridge) / float(period_y);
  return mask * (TARGET_GAIN / (mean_col * mean_row));
}

// Smooth rounded-rectangle bezel mask in [0, 1] tube UV space, AA width in active tube pixels.
float bezel_mask(vec2 sample_uv, vec2 tube_px) {
  vec2 p = abs(sample_uv - 0.5);
  float corner = 0.022;
  vec2 q = p - (vec2(0.5) - vec2(corner));
  float dist = length(max(q, vec2(0.0))) + min(max(q.x, q.y), 0.0) - corner;
  float aa = 1.5 / min(tube_px.x, tube_px.y);
  return 1.0 - smoothstep(-aa, aa, dist);
}

// Hue-preserving soft shoulder above 0.85 linear so bright arcade primaries
// (red cars, yellow signs, cyan sky) never hue-shift to flat white on SDR displays.
vec3 soft_shoulder(vec3 c) {
  float peak = max(c.r, max(c.g, c.b));
  const float knee = 0.85;
  if (peak <= knee) {
    return c;
  }
  float compressed = knee + (1.0 - knee) * ((peak - knee) / ((peak - knee) + (1.0 - knee) * 1.45));
  return c * (compressed / peak);
}

vec3 encode_srgb(vec3 linear) {
  linear = max(linear, vec3(0.0));
  return mix(linear * 12.92, 1.055 * pow(linear, vec3(1.0 / 2.4)) - 0.055,
             greaterThanEqual(linear, vec3(0.0031308)));
}

void main() {
  vec2 src_size = vp_params.xy;
  vec2 vp_size = vp_params.zw;

  float aspect = src_size.x / src_size.y;
  float output_aspect = vp_size.x / vp_size.y;
  vec2 fit = max(vec2(output_aspect / aspect, aspect / output_aspect), vec2(1.0));
  vec2 tube_px = vp_size / fit;
  vec2 centered = (uv * 2.0 - 1.0) * fit;
  vec2 curved = centered * (1.0 + centered.yx * centered.yx * TUBE_WARP);
  vec2 sample_uv = curved * 0.5 + 0.5;

  float inside = bezel_mask(sample_uv, tube_px);
  if (inside <= 0.0) {
    color = vec4(0.0, 0.0, 0.0, 1.0);
    return;
  }

  ivec2 isize = ivec2(src_size + 0.5);
  vec2 pos = sample_uv * src_size;
  int cx = int(floor(pos.x));
  int cy = int(floor(pos.y));
  float dx = 0.5 - fract(pos.x);
  float dy = 0.5 - fract(pos.y);

  // Subtle radial corner RGB deconvergence (~0.07% of tube width per r^2, resolution-independent).
  float r2 = dot(centered, centered);
  float deconv = 0.0007 * src_size.x * r2;

  vec3 scanlines = vec3(0.0);
  for (int row = -1; row <= 1; ++row) {
    vec3 row_col = sample_row_deconv(cx, dx, deconv, cy + row, isize);
    float d = dy + float(row);

    // Luminance-dependent 15 kHz beam spot widening (darks stay sharp, brights swell smoothly).
    float luma = dot(row_col, vec3(0.2126, 0.7152, 0.0722));
    vec3 beam_drive = mix(vec3(luma), row_col, 0.35);
    vec3 hardness = mix(vec3(-10.0), vec3(-4.2), sqrt(clamp(beam_drive, 0.0, 1.0)));

    vec3 weight = vec3(
      gaussian(d, hardness.r),
      gaussian(d, hardness.g),
      gaussian(d, hardness.b));
    scanlines += row_col * weight;
  }

  vec3 med = texture(med_blur, sample_uv).rgb;
  vec3 wide = texture(wide_blur, sample_uv).rgb;

  // 1. Pre-mask halation (scattered light exciting neighboring phosphors behind the slot mask).
  vec3 pre_halation = med * 0.09 + wide * 0.05;

  // 2. Toshiba A63 staggered RGB slot mask in linear float space (no clipping).
  vec3 masked = (scanlines + pre_halation) * slot_mask(gl_FragCoord.xy, tube_px, tube_px.y / src_size.y);

  // 3. Mask-aware brightpass bloom: recovers highlight energy lost to the slot mask
  //    without washing out darks or midtones.
  float med_luma = dot(med, vec3(0.2126, 0.7152, 0.0722));
  vec3 bloom = med * (0.12 + 0.14 * smoothstep(0.18, 1.0, med_luma));

  // 4. Post-mask wide glass faceplate diffusion (Toshiba A63 internal glass halation).
  vec3 diffusion = wide * 0.16;

  vec3 light = masked + bloom + diffusion;

  // 5. Curved faceplate glass vignette & anti-aliased bezel edge.
  float r2_norm = clamp(r2 * 0.5, 0.0, 1.0);
  float vignette = 1.0 - 0.11 * r2_norm * sqrt(r2_norm);
  light *= vignette * inside;

  color = vec4(encode_srgb(soft_shoulder(light)), 1.0);
}
)"};

		static Target make_target(int width, int height)
		{
			sg_image_desc img{};
			img.type = SG_IMAGETYPE_2D;
			img.usage.color_attachment = true;
			img.width = width;
			img.height = height;
			img.pixel_format = SG_PIXELFORMAT_RGBA16F;
			img.sample_count = 1;

			Target t{};
			t.image = sg_make_image(&img);

			sg_view_desc att{};
			att.color_attachment.image = t.image;
			t.att = sg_make_view(&att);

			sg_view_desc tex{};
			tex.texture.image = t.image;
			t.tex = sg_make_view(&tex);
			return t;
		}

		static void destroy_target(Target& t)
		{
			if (t.att.id != SG_INVALID_ID)
			{
				sg_destroy_view(t.att);
			}
			if (t.tex.id != SG_INVALID_ID)
			{
				sg_destroy_view(t.tex);
			}
			if (t.image.id != SG_INVALID_ID)
			{
				sg_destroy_image(t.image);
			}
			t = {};
		}

		static void destroy_stage(Stage& s)
		{
			if (s.pipeline.id != SG_INVALID_ID)
			{
				sg_destroy_pipeline(s.pipeline);
			}
			if (s.shader.id != SG_INVALID_ID)
			{
				sg_destroy_shader(s.shader);
			}
			s = {};
		}

		void ensure_source_targets(int width, int height)
		{
			if (width == src_width_ && height == src_height_ && linear_[0].image.id != SG_INVALID_ID)
			{
				return;
			}
			destroy_target(linear_[0]);
			destroy_target(linear_[1]);
			linear_[0] = make_target(width, height);
			linear_[1] = make_target(width, height);
			src_width_ = width;
			src_height_ = height;
			curr_idx_ = 0;
			has_prev_ = false;
		}

		void run_blur_pass(
			sg_buffer quad,
			sg_pipeline pipeline,
			sg_view src_tex,
			sg_view dst_att,
			float step_x,
			float step_y) const
		{
			sg_pass pass{};
			pass.attachments.colors[0] = dst_att;
			pass.action.colors[0].load_action = SG_LOADACTION_DONTCARE;
			sg_begin_pass(&pass);

			sg_apply_pipeline(pipeline);

			sg_bindings bindings{};
			bindings.vertex_buffers[0] = quad;
			bindings.views[0] = src_tex;
			bindings.samplers[0] = linear_sampler_;
			sg_apply_bindings(&bindings);

			BlurParams params{step_x, step_y, 0.0f, 0.0f};
			sg_apply_uniforms(0, sg_range{&params, sizeof(params)});
			sg_draw(0, 4, 1);
			sg_end_pass();
		}

		static Stage make_offscreen_stage(const sg_shader_desc& shd)
		{
			Stage s{};
			s.shader = sg_make_shader(&shd);
			sg_pipeline_desc desc{};
			desc.shader = s.shader;
			desc.layout.attrs[0].format = SG_VERTEXFORMAT_FLOAT2;
			desc.primitive_type = SG_PRIMITIVETYPE_TRIANGLE_STRIP;
			desc.colors[0].pixel_format = SG_PIXELFORMAT_RGBA16F;
			desc.depth.pixel_format = SG_PIXELFORMAT_NONE;
			desc.sample_count = 1;
			s.pipeline = sg_make_pipeline(&desc);
			return s;
		}

		static Stage make_linearize_pipeline(bool indexed)
		{
			std::string frag{"#version 410\n"};
			if (!indexed)
			{
				frag += "#define DIRECT_COLOR\n";
			}
			frag += LINEARIZE_FRAGMENT_BODY;

			sg_shader_desc shd{};
			shd.vertex_func.source = OFFSCREEN_VERTEX_SOURCE;
			shd.fragment_func.source = frag.c_str();
			shd.attrs[0].base_type = SG_SHADERATTRBASETYPE_FLOAT;
			shd.attrs[0].glsl_name = "pos";

			shd.uniform_blocks[0].stage = SG_SHADERSTAGE_FRAGMENT;
			shd.uniform_blocks[0].size = sizeof(LinearizeParams);
			shd.uniform_blocks[0].glsl_uniforms[0].type = SG_UNIFORMTYPE_FLOAT4;
			shd.uniform_blocks[0].glsl_uniforms[0].glsl_name = "linearize_params";

			shd.samplers[0].stage = SG_SHADERSTAGE_FRAGMENT;
			shd.samplers[0].sampler_type = SG_SAMPLERTYPE_FILTERING;

			const uint8_t count{indexed ? uint8_t{3} : uint8_t{2}};
			for (uint8_t i{0}; i < count; ++i)
			{
				shd.views[i].texture.stage = SG_SHADERSTAGE_FRAGMENT;
				shd.views[i].texture.image_type = SG_IMAGETYPE_2D;
				shd.views[i].texture.sample_type = SG_IMAGESAMPLETYPE_FLOAT;
				shd.texture_sampler_pairs[i].stage = SG_SHADERSTAGE_FRAGMENT;
				shd.texture_sampler_pairs[i].view_slot = i;
				shd.texture_sampler_pairs[i].sampler_slot = 0;
			}
			shd.texture_sampler_pairs[0].glsl_name = "pixels";
			if (indexed)
			{
				shd.texture_sampler_pairs[1].glsl_name = "palette";
				shd.texture_sampler_pairs[2].glsl_name = "prev_frame";
			}
			else
			{
				shd.texture_sampler_pairs[1].glsl_name = "prev_frame";
			}

			return make_offscreen_stage(shd);
		}

		static Stage make_blur_pipeline(bool wide)
		{
			std::string frag{"#version 410\n"};
			if (wide)
			{
				frag += "#define WIDE_BLUR\n";
			}
			frag += BLUR_FRAGMENT_BODY;

			sg_shader_desc shd{};
			shd.vertex_func.source = OFFSCREEN_VERTEX_SOURCE;
			shd.fragment_func.source = frag.c_str();
			shd.attrs[0].base_type = SG_SHADERATTRBASETYPE_FLOAT;
			shd.attrs[0].glsl_name = "pos";

			shd.uniform_blocks[0].stage = SG_SHADERSTAGE_FRAGMENT;
			shd.uniform_blocks[0].size = sizeof(BlurParams);
			shd.uniform_blocks[0].glsl_uniforms[0].type = SG_UNIFORMTYPE_FLOAT4;
			shd.uniform_blocks[0].glsl_uniforms[0].glsl_name = "blur_params";

			shd.samplers[0].stage = SG_SHADERSTAGE_FRAGMENT;
			shd.samplers[0].sampler_type = SG_SAMPLERTYPE_FILTERING;
			shd.views[0].texture.stage = SG_SHADERSTAGE_FRAGMENT;
			shd.views[0].texture.image_type = SG_IMAGETYPE_2D;
			shd.views[0].texture.sample_type = SG_IMAGESAMPLETYPE_FLOAT;
			shd.texture_sampler_pairs[0].stage = SG_SHADERSTAGE_FRAGMENT;
			shd.texture_sampler_pairs[0].view_slot = 0;
			shd.texture_sampler_pairs[0].sampler_slot = 0;
			shd.texture_sampler_pairs[0].glsl_name = "src_tex";

			return make_offscreen_stage(shd);
		}

		static Stage make_present_pipeline()
		{
			std::string frag{"#version 410\n"};
			frag += PRESENT_FRAGMENT_BODY;

			sg_shader_desc shd{};
			shd.vertex_func.source = SCREEN_VERTEX_SOURCE;
			shd.fragment_func.source = frag.c_str();
			shd.attrs[0].base_type = SG_SHADERATTRBASETYPE_FLOAT;
			shd.attrs[0].glsl_name = "pos";

			shd.uniform_blocks[0].stage = SG_SHADERSTAGE_FRAGMENT;
			shd.uniform_blocks[0].size = sizeof(ViewportParams);
			shd.uniform_blocks[0].glsl_uniforms[0].type = SG_UNIFORMTYPE_FLOAT4;
			shd.uniform_blocks[0].glsl_uniforms[0].glsl_name = "vp_params";

			shd.samplers[0].stage = SG_SHADERSTAGE_FRAGMENT;
			shd.samplers[0].sampler_type = SG_SAMPLERTYPE_FILTERING;
			shd.samplers[1].stage = SG_SHADERSTAGE_FRAGMENT;
			shd.samplers[1].sampler_type = SG_SAMPLERTYPE_FILTERING;

			for (uint8_t i{0}; i < 3; ++i)
			{
				shd.views[i].texture.stage = SG_SHADERSTAGE_FRAGMENT;
				shd.views[i].texture.image_type = SG_IMAGETYPE_2D;
				shd.views[i].texture.sample_type = SG_IMAGESAMPLETYPE_FLOAT;
				shd.texture_sampler_pairs[i].stage = SG_SHADERSTAGE_FRAGMENT;
				shd.texture_sampler_pairs[i].view_slot = i;
				shd.texture_sampler_pairs[i].sampler_slot = (i == 0) ? uint8_t{0} : uint8_t{1};
			}
			shd.texture_sampler_pairs[0].glsl_name = "linear_tex";
			shd.texture_sampler_pairs[1].glsl_name = "med_blur";
			shd.texture_sampler_pairs[2].glsl_name = "wide_blur";

			Stage s{};
			s.shader = sg_make_shader(&shd);
			sg_pipeline_desc desc{};
			desc.shader = s.shader;
			desc.layout.attrs[0].format = SG_VERTEXFORMAT_FLOAT2;
			desc.primitive_type = SG_PRIMITIVETYPE_TRIANGLE_STRIP;
			s.pipeline = sg_make_pipeline(&desc);
			return s;
		}

		bool initialized_{false};
		int src_width_{0};
		int src_height_{0};
		int curr_idx_{0};
		bool has_prev_{false};

		sg_sampler nearest_sampler_{};
		sg_sampler linear_sampler_{};
		Target linear_[2]{};
		Target med_h_{};
		Target med_v_{};
		Target wide_h_{};
		Target wide_v_{};
		Stage linearize_indexed_{};
		Stage linearize_rgba_{};
		Stage blur_med_{};
		Stage blur_wide_{};
		Stage present_{};
	};

} // namespace dos
