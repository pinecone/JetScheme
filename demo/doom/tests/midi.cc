// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Kirill Zorin

#include "../../../modules/dos/midi.h"

#include <cassert>
#include <cmath>

static float render(dos::MidiDevice& device)
{
	float samples[2048 * 2];
	device.render(samples, 2048);
	float energy{};
	for (float sample : samples)
	{
		assert(std::isfinite(sample));
		energy += sample * sample;
	}
	return energy;
}

void check_soundfont(std::span<const uint8_t> bank)
{
	assert(bank.size() > 100);
	dos::MidiDevice truncated{bank.first(100)};
	assert(!truncated.open());
	dos::MidiDevice device{bank};
	assert(device.open());
	device.set_output_rate(48000);
	assert(render(device) == 0);
	assert(device.has_preset(9, 128, 0));

	// An unknown program leaves the previous preset audible.
	for (int program{0}; program < 128; ++program)
	{
		device.write(0xc0, program, 0);
		assert(device.has_preset(0, 0, program));
	}
	device.write(0xc9, 8, 0);
	assert(device.has_preset(9, 128, 8));
	device.write(0xc9, 0, 0);
	assert(device.has_preset(9, 128, 0));

	auto&& check_note = [&](int channel, int key)
	{
		device.write(0x90 | channel, key, 108);
		assert(render(device) > 0);
		device.write(0xb0 | channel, 120, 0);
		render(device);
		assert(render(device) == 0);
	};
	device.write(0xc0, 29, 0);
	check_note(0, 40);
	for (int key{35}; key <= 81; ++key)
	{
		check_note(9, key);
	}

	device.write(0xcf, 0, 0);
	device.write(0xbf, 10, 0);
	device.write(0x9f, 60, 110);
	device.write(0xef, 127, 127);
	float stereo[2048];
	device.render(stereo, 1024);
	float left{}, right{};
	for (int frame{0}; frame < 1024; ++frame)
	{
		left += std::abs(stereo[frame * 2]);
		right += std::abs(stereo[frame * 2 + 1]);
	}
	assert(left > right);
	device.write(0x8f, 60, 0);
	device = {};
	assert(!device.open());
}
