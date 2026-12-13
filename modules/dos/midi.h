// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Kirill Zorin

#pragma once

#include "tinysoundfont/tsf.h"

#include <climits>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>

namespace dos
{
	class MidiDevice
	{
		std::unique_ptr<tsf, decltype(&tsf_close)> synth{nullptr, tsf_close};

		// tsf_load_memory casts incompatible callback types. Keep this view
		// local to tsf_load; the synth owns its decoded sample data.
		struct Bank
		{
			std::span<const uint8_t> remaining;

			static int read(void* data, void* output, unsigned size)
			{
				Bank& bank{*static_cast<Bank*>(data)};
				if (size > bank.remaining.size())
				{
					return 0;
				}
				std::memcpy(output, bank.remaining.data(), size);
				bank.remaining = bank.remaining.subspan(size);
				return static_cast<int>(size);
			}

			static int skip(void* data, unsigned size)
			{
				Bank& bank{*static_cast<Bank*>(data)};
				if (size > bank.remaining.size())
				{
					return 0;
				}
				bank.remaining = bank.remaining.subspan(size);
				return 1;
			}
		};

	public:
		MidiDevice() = default;

		explicit MidiDevice(std::span<const uint8_t> bytes)
		{
			if (bytes.size() < 12 || bytes.size() > INT_MAX || std::memcmp(bytes.data(), "RIFF", 4) != 0)
			{
				return;
			}
			uint32_t length{};
			std::memcpy(&length, bytes.data() + 4, sizeof(length));
			if (length != bytes.size() - 8 || std::memcmp(bytes.data() + 8, "sfbk", 4) != 0)
			{
				return;
			}

			Bank bank{bytes};
			tsf_stream stream{&bank, Bank::read, Bank::skip};
			synth.reset(tsf_load(&stream));
			// Initializing channel 15 allocates all 16 channels with preset index 0.
			if (!synth || tsf_get_presetcount(synth.get()) < 1 || !tsf_set_max_voices(synth.get(), 128) ||
				!tsf_channel_set_presetindex(synth.get(), 15, 0))
			{
				synth.reset();
				return;
			}

			tsf_channel_set_presetnumber(synth.get(), 9, 0, 1);
		}

		bool open() const { return synth != nullptr; }

		void set_output_rate(uint32_t rate)
		{
			tsf_set_output(synth.get(), TSF_STEREO_INTERLEAVED, static_cast<int>(rate), -6.0f);
		}

		bool has_preset(int channel, int bank, int program) const
		{
			return tsf_channel_get_preset_index(synth.get(), channel) == tsf_get_presetindex(synth.get(), bank, program);
		}

		static bool valid(uint8_t status, uint8_t first, uint8_t second)
		{
			return status >= 0x80 && status < 0xf0 && first < 128 && second < 128;
		}

		void write(uint8_t status, uint8_t first, uint8_t second)
		{
			int channel{status & 15};
			switch (status & 0xf0)
			{
			case 0x80:
				tsf_channel_note_off(synth.get(), channel, first);
				break;
			case 0x90:
				tsf_channel_note_on(synth.get(), channel, first, second / 127.0f);
				break;
			case 0xb0:
				tsf_channel_midi_control(synth.get(), channel, first, second);
				break;
			case 0xc0:
				tsf_channel_set_presetnumber(synth.get(), channel, first, channel == 9);
				break;
			case 0xe0:
				tsf_channel_set_pitchwheel(synth.get(), channel, first | (second << 7));
				break;
			}
		}

		void render(float* stereo, int frames)
		{
			tsf_render_float(synth.get(), stereo, frames, 0);
		}
	};
}
