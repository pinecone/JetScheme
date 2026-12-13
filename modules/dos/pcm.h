// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Kirill Zorin

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>

namespace dos
{
	struct StereoSample
	{
		float left;
		float right;
	};

	class PcmStream
	{
		struct Frame
		{
			int16_t left;
			int16_t right;
		};

		std::unique_ptr<Frame[]> frames;
		size_t capacity{};
		size_t head{};
		size_t count{};
		uint32_t source_rate{};
		uint32_t device_rate{};
		// Position relative to head, in units of 1/device_rate. Downsampling
		// can advance beyond the current write, into a subsequent buffer.
		uint64_t phase{};

		// A read or write advances by at most one buffer length.
		size_t wrap(size_t index) const
		{
			return index < capacity ? index : index - capacity;
		}

		void consume()
		{
			if (phase < device_rate)
			{
				return;
			}

			size_t advance{std::min<size_t>(count, phase / device_rate)};
			head = wrap(head + advance);
			count -= advance;
			phase -= advance * device_rate;
		}

		static int16_t decode(const uint8_t* bytes)
		{
			return static_cast<int16_t>(bytes[0] | (bytes[1] << 8));
		}

	public:
		static constexpr size_t FRAME_BYTES{4};

		PcmStream() = default;
		PcmStream(uint32_t source, uint32_t device, size_t length)
			: frames{new (std::nothrow) Frame[length]}, capacity{length}, source_rate{source}, device_rate{device}
		{
		}

		bool open() const { return frames != nullptr; }
		size_t queued() const { return count; }

		void clear()
		{
			head = 0;
			count = 0;
			phase = 0;
		}

		size_t write(const uint8_t* bytes, size_t requested)
		{
			size_t accepted{std::min(requested, capacity - count)};
			for (size_t index{0}; index < accepted; index++)
			{
				frames[wrap(head + count + index)] = Frame{decode(bytes), decode(bytes + 2)};
				bytes += FRAME_BYTES;
			}
			count += accepted;
			consume();
			return accepted;
		}

		StereoSample next()
		{
			if (count == 0)
			{
				phase = 0;
				return {};
			}

			Frame first{frames[head]};
			// A write boundary is not a transition to silence. Hold the last
			// frame until its interval ends if the next write hasn't arrived.
			Frame second{count > 1 ? frames[head + 1 == capacity ? 0 : head + 1] : first};
			float fraction{static_cast<float>(phase) / device_rate};
			StereoSample sample{
				(first.left + fraction * (second.left - first.left)) / 32768.0f,
				(first.right + fraction * (second.right - first.right)) / 32768.0f};

			phase += source_rate;
			consume();
			return sample;
		}
	};
}
