// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Kirill Zorin

#include "../midi.h"

#include <cassert>

int main()
{
	for (int status{0}; status < 256; ++status)
	{
		bool channel{status >= 0x80 && status < 0xf0};
		assert(dos::MidiDevice::valid(status, 0, 0) == channel);
		assert(dos::MidiDevice::valid(status, 127, 127) == channel);
		assert(!dos::MidiDevice::valid(status, 128, 0));
		assert(!dos::MidiDevice::valid(status, 0, 128));
	}

	uint8_t header[]{'R', 'I', 'F', 'F', 4, 0, 0, 0, 's', 'f', 'b', 'k'};
	for (size_t length{0}; length <= sizeof(header); ++length)
	{
		dos::MidiDevice device{std::span{header}.first(length)};
		assert(!device.open());
	}
}
