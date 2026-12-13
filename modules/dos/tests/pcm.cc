// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Kirill Zorin

#include "../pcm.h"

#include <cassert>
#include <vector>

static void expect(dos::PcmStream& stream, int left, int right)
{
	dos::StereoSample sample{stream.next()};
	assert(sample.left == left / 32768.0f);
	assert(sample.right == right / 32768.0f);
}

int main()
{
	uint8_t bytes[]{0, 128, 255, 127, 0, 64, 0, 192, 0, 32, 0, 224};
	dos::PcmStream stream{};
	assert(!stream.open());
	expect(stream, 0, 0);

	stream = dos::PcmStream{11025, 11025, 2};
	assert(stream.write(bytes, 3) == 2);
	assert(stream.write(bytes, 1) == 0);
	bytes[0] = 1;
	expect(stream, -32768, 32767);
	assert(stream.write(bytes + 8, 1) == 1);
	expect(stream, 16384, -16384);
	expect(stream, 8192, -8192);
	assert(stream.queued() == 0);
	expect(stream, 0, 0);

	stream = dos::PcmStream{11025, 22050, 2};
	assert(stream.write(bytes + 4, 2) == 2);
	expect(stream, 16384, -16384);
	expect(stream, 12288, -12288);
	expect(stream, 8192, -8192);
	assert(stream.write(bytes + 4, 1) == 1);
	expect(stream, 12288, -12288);
	expect(stream, 16384, -16384);
	stream.clear();
	assert(stream.write(bytes + 8, 1) == 1);
	expect(stream, 8192, -8192);
	expect(stream, 8192, -8192);
	expect(stream, 0, 0);

	stream = dos::PcmStream{48000, 24000, 1};
	assert(stream.write(bytes + 4, 1) == 1);
	expect(stream, 16384, -16384);
	assert(stream.write(bytes, 1) == 1);
	assert(stream.write(bytes + 8, 1) == 1);
	expect(stream, 8192, -8192);
	expect(stream, 0, 0);
	assert(stream.write(bytes + 4, 1) == 1);
	expect(stream, 16384, -16384);

	// Interpolate across the ring boundary, then advance a whole ring.
	stream = dos::PcmStream{5, 2, 3};
	assert(stream.write(bytes, 3) == 3);
	expect(stream, -32767, 32767);
	assert(stream.write(bytes + 4, 2) == 2);
	expect(stream, 12288, -12288);
	assert(stream.queued() == 0);
	assert(stream.write(bytes, 3) == 3);
	expect(stream, -32767, 32767);

	// At Sokol's default rate a 2048-frame callback drains exactly one
	// 512-frame source block. There is no lookahead at the boundary.
	std::vector<uint8_t> block(512 * 4);
	for (size_t offset{0}; offset < block.size(); offset += 4)
	{
		block[offset + 1] = 64;
		block[offset + 3] = 192;
	}
	stream = dos::PcmStream{11025, 44100, 2048};
	for (int callback{0}; callback < 5; ++callback)
	{
		assert(stream.write(block.data(), 512) == 512);
		for (int frame{0}; frame < 2048; ++frame)
		{
			expect(stream, 16384, -16384);
		}
		assert(stream.queued() == 0);
	}
	expect(stream, 0, 0);

	std::vector<uint8_t> source(11025 * 4);
	for (size_t index{0}; index < source.size(); index++)
	{
		source[index] = static_cast<uint8_t>(index);
	}

	dos::PcmStream whole{11025, 48000, 11025};
	dos::PcmStream split{11025, 48000, 257};
	assert(whole.write(source.data(), 11025) == 11025);
	size_t written{0};
	for (size_t frame{0}; frame < 48000; frame++)
	{
		if (frame % 512 == 0)
		{
			written += split.write(source.data() + written * 4, 11025 - written);
		}
		dos::StereoSample expected{whole.next()};
		dos::StereoSample actual{split.next()};
		assert(actual.left == expected.left && actual.right == expected.right);
		assert(whole.queued() == 11025 - (frame + 1) * 11025 / 48000);
	}
	assert(written == 11025 && split.queued() == 0);
}
