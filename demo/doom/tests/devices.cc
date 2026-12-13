// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Kirill Zorin

#include "runtime.h"

#define SOKOL_GLCORE
#include "sokol/sokol_app.h"
#include "../../../modules/dos/audio.h"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <span>
#include <string_view>
#include <vector>

void check_soundfont(std::span<const uint8_t> bank);

namespace
{
	struct AudioBackend
	{
		static constexpr size_t MAX_FRAMES{2048};
		saudio_desc desc{};
		int rate{};
		int attempts{};
		int reject_attempts{};
		float samples[MAX_FRAMES * 2]{};

		// The next callback overwrites the returned samples.
		std::span<const float> render(size_t frames)
		{
			assert(saudio_isvalid() && frames > 0 && frames <= MAX_FRAMES);
			desc.stream_userdata_cb(samples, static_cast<int>(frames), desc.num_channels, desc.user_data);
			return {samples, frames * 2};
		}
	};

	struct MixComparison
	{
		std::vector<float> effects;
		std::vector<float> music;
		size_t compared{};

		bool capture(std::string_view source, std::span<const float> samples)
		{
			if (source != "mix")
			{
				assert(source == "effects" || source == "music");
				std::vector<float>& recording{source == "effects" ? effects : music};
				recording.insert(recording.end(), samples.begin(), samples.end());
				return false;
			}

			assert(compared + samples.size() <= effects.size() && effects.size() == music.size());
			bool overlap{};
			for (float sample : samples)
			{
				overlap |= effects[compared] != 0 && music[compared] != 0;
				assert(sample == std::clamp(effects[compared] + music[compared], -1.0f, 1.0f));
				++compared;
			}
			return overlap;
		}

		void finish()
		{
			assert(compared > 0 && compared == effects.size() && compared == music.size());
			effects.clear();
			music.clear();
			compared = 0;
		}
	};

	AudioBackend backend;
	MixComparison mix;

	void check_setup()
	{
		// A complete RIFF header with no presets reaches the SoundFont loader.
		const uint8_t empty_bank[]{'R', 'I', 'F', 'F', 4, 0, 0, 0, 's', 'f', 'b', 'k'};
		for (int rejected : {0, 1, 2})
		{
			backend = {.rate = 44100, .reject_attempts = rejected};
			dos::Audio mixer;
			assert(!mixer.open_midi(empty_bank));
			assert(!mixer.has_midi() && backend.attempts == 0);

			assert(mixer.open_pcm(11025, 512) == (rejected < 2));
			assert(mixer.reset_adlib() == (rejected < 2));
			assert(backend.attempts == (rejected == 0 ? 1 : 2));
			mixer.shutdown();
			assert(!backend.desc.stream_userdata_cb);
		}
		backend = {};
	}

	Atom set_rate(VmState& state, Atom rate)
	{
		if (backend.desc.stream_userdata_cb)
		{
			// The mixer caches the device rate until shutdown.
			static_cast<dos::Audio*>(backend.desc.user_data)->shutdown();
		}
		backend = {.rate = static_cast<int>(slow_unbox<uint64_t>(state, rate))};
		return {};
	}

	Atom check_bank(VmState& state, Atom bytes)
	{
		check_soundfont(*slow_unbox<ByteVector>(state, bytes));
		return {};
	}

	Atom check_voice(VmState& state, Atom count, Atom left, Atom right)
	{
		double expected_left{slow_unbox<Number>(state, left)};
		double expected_right{slow_unbox<Number>(state, right)};
		std::span<const float> samples{backend.render(slow_unbox<uint64_t>(state, count))};
		for (size_t index{0}; index < samples.size(); index += 2)
		{
			assert(samples[index] == expected_left);
			assert(samples[index + 1] == expected_right);
		}
		return {};
	}

	Atom check_audible_mono(VmState& state, Atom count)
	{
		std::span<const float> samples{backend.render(slow_unbox<uint64_t>(state, count))};
		bool audible{};
		for (size_t index{0}; index < samples.size(); index += 2)
		{
			assert(samples[index] == samples[index + 1]);
			audible |= samples[index] != 0.0f;
		}
		assert(audible);
		return {};
	}

	Number rising_crossings(VmState&)
	{
		// Skip the first 100 ms of attack and count the next 400 ms.
		int crossings{};
		float previous{};
		for (int start{0}; start < backend.rate / 2; start += 512)
		{
			int frames{std::min(512, backend.rate / 2 - start)};
			std::span<const float> samples{backend.render(frames)};
			for (int frame{0}; frame < frames; ++frame)
			{
				float sample{samples[2 * frame]};
				if (start + frame >= backend.rate / 10 && previous < 0 && sample >= 0)
				{
					++crossings;
				}
				previous = sample;
			}
		}
		return Number::trusted(crossings);
	}

	Number signal_frames(VmState& state, Atom count)
	{
		std::span<const float> samples{backend.render(slow_unbox<uint64_t>(state, count))};
		size_t played{};
		while (played < samples.size() / 2 && samples[2 * played] > 0 && samples[2 * played + 1] > 0)
		{
			++played;
		}
		for (size_t index{2 * played}; index < samples.size(); ++index)
		{
			assert(samples[index] == 0);
		}
		return Number::trusted(played);
	}

	bool capture(VmState& state, Atom pass, Atom count)
	{
		const std::string& source{*slow_unbox<Symbol>(state, pass)};
		return mix.capture(source, backend.render(slow_unbox<uint64_t>(state, count)));
	}

	Atom finish_mix(VmState&)
	{
		mix.finish();
		return {};
	}

	void keyboard(const sapp_desc& app, sapp_event_type type)
	{
		sapp_event event{};
		event.type = type;
		for (char code : std::string_view{"ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"})
		{
			event.key_code = static_cast<sapp_keycode>(code);
			app.event_cb(&event);
		}
		for (sapp_keycode code : {SAPP_KEYCODE_WORLD_1, SAPP_KEYCODE_F12, SAPP_KEYCODE_RIGHT_CONTROL})
		{
			event.key_code = code;
			app.event_cb(&event);
		}
	}

	void mouse(const sapp_desc& app, int tic)
	{
		auto&& send = [&](sapp_event_type type, sapp_mousebutton button, float horizontal = 0, float vertical = 0)
		{
			sapp_event event{};
			event.type = type;
			event.mouse_button = button;
			event.mouse_dx = horizontal;
			event.mouse_dy = vertical;
			app.event_cb(&event);
		};

		if (tic < 2)
		{
			for (int tap{0}; tap <= tic; ++tap)
			{
				send(SAPP_EVENTTYPE_MOUSE_DOWN, SAPP_MOUSEBUTTON_LEFT);
				send(SAPP_EVENTTYPE_MOUSE_UP, SAPP_MOUSEBUTTON_LEFT);
			}
		}
		else if (tic == 2)
		{
			send(SAPP_EVENTTYPE_MOUSE_DOWN, SAPP_MOUSEBUTTON_LEFT);
		}
		else if (tic == 4)
		{
			send(SAPP_EVENTTYPE_MOUSE_DOWN, SAPP_MOUSEBUTTON_MIDDLE);
			send(SAPP_EVENTTYPE_MOUSE_DOWN, SAPP_MOUSEBUTTON_RIGHT);
			send(SAPP_EVENTTYPE_MOUSE_MOVE, SAPP_MOUSEBUTTON_INVALID, 8, 9);
			send(SAPP_EVENTTYPE_UNFOCUSED, SAPP_MOUSEBUTTON_INVALID);
		}
		else if (tic == 5 || tic == 11 || tic == 41)
		{
			send(SAPP_EVENTTYPE_MOUSE_DOWN, SAPP_MOUSEBUTTON_RIGHT);
		}
		else if (tic == 6 || tic == 12)
		{
			send(SAPP_EVENTTYPE_MOUSE_UP, SAPP_MOUSEBUTTON_RIGHT);
		}
		else if (tic == 13 || tic == 19)
		{
			send(SAPP_EVENTTYPE_MOUSE_MOVE, SAPP_MOUSEBUTTON_INVALID, 0, tic == 13 ? 8 : -8);
		}
		else if (tic == 24)
		{
			send(SAPP_EVENTTYPE_MOUSE_DOWN, SAPP_MOUSEBUTTON_LEFT);
			send(SAPP_EVENTTYPE_MOUSE_UP, SAPP_MOUSEBUTTON_LEFT);
			send(SAPP_EVENTTYPE_MOUSE_DOWN, SAPP_MOUSEBUTTON_RIGHT);
			send(SAPP_EVENTTYPE_MOUSE_UP, SAPP_MOUSEBUTTON_RIGHT);
		}
		else if (tic == 47)
		{
			send(SAPP_EVENTTYPE_MOUSE_UP, SAPP_MOUSEBUTTON_RIGHT);
		}
	}
}

void saudio_setup(const saudio_desc* desc)
{
	assert(!backend.desc.stream_userdata_cb && desc->num_channels == 2 && desc->stream_userdata_cb);
	assert(desc->buffer_frames == (backend.attempts == 0 ? 512 : 0));
	backend.desc = *desc;
	++backend.attempts;
	if (!saudio_isvalid())
	{
		return;
	}

	backend.samples[0] = backend.samples[1] = 1;
	std::span<const float> samples{backend.render(1)};
	assert(samples[0] == 0 && samples[1] == 0);
}

void saudio_shutdown()
{
	assert(backend.desc.stream_userdata_cb);
	backend.desc = {};
}

bool saudio_isvalid() { return backend.desc.stream_userdata_cb && backend.attempts > backend.reject_attempts; }
int saudio_sample_rate() { return backend.rate; }
int saudio_channels() { return backend.desc.num_channels; }

void init_devices(VmState& state)
{
	check_setup();

	state.env.bind("test:set-rate", make_prim<set_rate>(state));
	state.env.bind("test:check-bank", make_prim<check_bank>(state));
	state.env.bind("test:rising-crossings", make_prim<rising_crossings>(state));
	state.env.bind("test:signal-frames", make_prim<signal_frames>(state));
	state.env.bind("test:voice", make_prim<check_voice>(state));
	state.env.bind("test:audible-mono", make_prim<check_audible_mono>(state));
	state.env.bind("test:capture", make_prim<capture>(state));
	state.env.bind("test:finish-mix", make_prim<finish_mix>(state));
}

void sapp_run(const sapp_desc* app)
{
	for (int tic{0}; tic < 48; ++tic)
	{
		if (tic < 2)
		{
			keyboard(*app, tic == 0 ? SAPP_EVENTTYPE_KEY_DOWN : SAPP_EVENTTYPE_KEY_UP);
		}
		mouse(*app, tic);
		app->frame_cb();
	}

	std::printf("Input, voices, SoundFont, AdLib and stereo scheduling checks passed (44100 and 48000 Hz).\n");
}
