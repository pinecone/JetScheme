// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Kirill Zorin

#pragma once

#include "midi.h"
#include "pcm.h"
#include "sokol/sokol_audio.h"
#include "sokol/sokol_log.h"
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wold-style-cast"
#include "ymfm/src/ymfm_opl.h"
#pragma clang diagnostic pop

#include <algorithm>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

namespace dos
{
	class Audio
	{
	public:
		// The Sound Blaster and PC speaker can play simultaneously.
		enum Channel { Digi, Pc };
		static constexpr int MAX_ATTENUATION{15};

		// Audio can run without a window, in which case cleanup_cb never runs.
		~Audio() { shutdown(); }

		void shutdown()
		{
			if (setup_called)
			{
				saudio_shutdown();
				for (Voice& voice : voices)
				{
					voice = {};
				}
				device_rate = 0;
				adlib_step = 0.0;
				pcm = {};
				midi = {};
				setup_called = false;
			}
		}

		void play(Channel channel, std::span<const uint8_t> samples, double rate)
		{
			if (!start())
			{
				return;
			}

			Voice fresh{{samples.begin(), samples.end()}, rate};
			const std::lock_guard held{lock};
			std::swap(voices[channel], fresh);
		}

		void stop(Channel channel)
		{
			const std::lock_guard held{lock};
			voices[channel].samples.clear();
		}

		bool playing(Channel channel)
		{
			const std::lock_guard held{lock};
			return !voices[channel].samples.empty();
		}

		void attenuate(int left, int right)
		{
			const std::lock_guard held{lock};
			gains[0] = static_cast<float>(MAX_ATTENUATION - left) / MAX_ATTENUATION;
			gains[1] = static_cast<float>(MAX_ATTENUATION - right) / MAX_ATTENUATION;
		}

		// Only the VM thread opens and closes devices. Construct and retire
		// their storage outside the lock shared with the callback.
		bool has_pcm() const { return pcm.open(); }
		bool has_midi() const { return midi.open(); }

		bool open_pcm(uint32_t rate, size_t capacity)
		{
			if (!start())
			{
				return false;
			}

			PcmStream stream{rate, device_rate, capacity};
			if (!stream.open())
			{
				return false;
			}

			const std::lock_guard held{lock};
			pcm = std::move(stream);
			return true;
		}

		size_t write_pcm(const uint8_t* bytes, size_t count)
		{
			const std::lock_guard held{lock};
			return pcm.write(bytes, count);
		}

		size_t queued_pcm()
		{
			const std::lock_guard held{lock};
			return pcm.queued();
		}

		void clear_pcm()
		{
			const std::lock_guard held{lock};
			pcm.clear();
		}

		void close_pcm()
		{
			PcmStream retired;
			const std::lock_guard held{lock};
			std::swap(pcm, retired);
		}

		bool open_midi(std::span<const uint8_t> bank)
		{
			MidiDevice device{bank};
			if (!device.open() || !start())
			{
				return false;
			}

			device.set_output_rate(device_rate);
			const std::lock_guard held{lock};
			midi = std::move(device);
			return true;
		}

		void write_midi(uint8_t status, uint8_t first, uint8_t second)
		{
			const std::lock_guard held{lock};
			midi.write(status, first, second);
		}

		void close_midi()
		{
			MidiDevice retired;
			const std::lock_guard held{lock};
			std::swap(midi, retired);
		}

		bool reset_adlib()
		{
			if (!start())
			{
				return false;
			}

			const std::lock_guard held{lock};
			init_adlib();
			return true;
		}

		bool write_adlib(uint8_t address, uint8_t data)
		{
			if (!start())
			{
				return false;
			}

			const std::lock_guard held{lock};
			if (adlib_step == 0.0)
			{
				init_adlib();
			}
			adlib.write_address(address);
			adlib.write_data(data);
			return true;
		}

	private:
		struct Voice
		{
			std::vector<uint8_t> samples;
			double rate{};
			// Keep integral rates exact across callback boundaries.
			double position{};

			float next(uint32_t device_rate)
			{
				if (samples.empty())
				{
					return 0.0f;
				}

				uint8_t sample{samples[static_cast<size_t>(position / device_rate)]};
				position += rate;
				if (position >= static_cast<double>(samples.size()) * device_rate)
				{
					samples.clear();
				}
				return (static_cast<float>(sample) - 128.0f) / 128.0f;
			}
		};

		bool start()
		{
			if (setup_called)
			{
				return device_rate != 0;
			}

			saudio_desc desc{};
			desc.user_data = this;
			desc.stream_userdata_cb = [](float* buffer, int frames, int channels, void* data)
			{
				static_cast<Audio*>(data)->mix(buffer, frames, channels);
			};
			desc.num_channels = 2;
			desc.buffer_frames = 512;
			desc.logger.func = slog_func;
			saudio_setup(&desc);
			if (!saudio_isvalid())
			{
				// ALSA can require an exact buffer size. Sokol needs shutdown
				// even after failed setup, before retrying with its default.
				saudio_shutdown();
				desc.buffer_frames = 0;
				saudio_setup(&desc);
			}

			// The final attempt also owns a shutdown, successful or not.
			setup_called = true;
			if (!saudio_isvalid() || saudio_channels() != 2)
			{
				return false;
			}

			const std::lock_guard held{lock};
			device_rate = static_cast<uint32_t>(saudio_sample_rate());
			return true;
		}

		void init_adlib()
		{
			constexpr uint32_t ADLIB_CLOCK{3579545};
			adlib.reset();
			adlib_step = static_cast<double>(adlib.sample_rate(ADLIB_CLOCK)) / device_rate;
			adlib_phase = 1.0;
			adlib_sample = 0.0f;
		}

		float next_adlib_sample()
		{
			adlib_phase += adlib_step;
			while (adlib_phase >= 1.0)
			{
				ymfm::ym3812::output_data output{};
				adlib.generate(&output);
				adlib_sample = static_cast<float>(output.data[0]) / 32768.0f;
				adlib_phase -= 1.0;
			}
			return adlib_sample;
		}

		void mix(float* buffer, int frames, int channels)
		{
			const std::lock_guard held{lock};
			// Sokol can call us during setup and shutdown, when querying
			// the backend's sample rate is not safe.
			if (!device_rate || channels != 2)
			{
				std::fill_n(buffer, frames * channels, 0.0f);
				return;
			}

			bool music{midi.open()};
			if (music)
			{
				midi.render(buffer, frames);
			}

			for (int frame{0}; frame < frames; ++frame)
			{
				float digi{voices[Digi].next(device_rate)};
				float pc{voices[Pc].next(device_rate)};
				float fm{adlib_step == 0.0 ? 0.0f : next_adlib_sample()};
				StereoSample stereo{pcm.next()};
				float left{digi * gains[0] + pc + fm + stereo.left};
				float right{digi * gains[1] + pc + fm + stereo.right};
				buffer[0] = std::clamp(left + (music ? buffer[0] : 0.0f), -1.0f, 1.0f);
				buffer[1] = std::clamp(right + (music ? buffer[1] : 0.0f), -1.0f, 1.0f);
				buffer += 2;
			}
		}

		std::mutex lock;
		bool setup_called{};
		uint32_t device_rate{};
		Voice voices[2];
		float gains[2]{1.0f, 1.0f};
		PcmStream pcm;
		MidiDevice midi;
		ymfm::ymfm_interface ymfm_interface;
		ymfm::ym3812 adlib{ymfm_interface};
		double adlib_step{};
		double adlib_phase{};
		float adlib_sample{};
	};
}
