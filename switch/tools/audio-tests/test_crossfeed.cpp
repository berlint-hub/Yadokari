// SPDX-License-Identifier: GPL-3.0+
#include "../../../app/src/main/cpp/pcsx2/Host/HeadphoneCrossfeed.h"
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>

int main()
{
	HeadphoneCrossfeed filter;
	std::array<std::int16_t, 1024> mono;
	mono.fill(12345);
	filter.Process(mono.data(), mono.size() / 2);
	for (auto v : mono) assert(v == 12345);

	filter.Reset();
	std::array<std::int16_t, 1024> stereo{};
	for (std::size_t i = 0; i < stereo.size(); i += 2) stereo[i] = 20000;
	auto split = stereo;
	filter.Process(stereo.data(), stereo.size() / 2);
	assert(stereo[1022] > 16000 && stereo[1022] < 20000);
	assert(stereo[1023] > 0 && stereo[1023] < 4000);
	filter.Reset();
	filter.Process(split.data(), 100);
	filter.Process(split.data() + 200, split.size() / 2 - 100);
	assert(stereo == split);
	filter.Reset();
	std::array<std::int16_t, 2> silence{};
	filter.Process(silence.data(), 1);
	assert(silence[0] == 0 && silence[1] == 0);
	std::puts("crossfeed tests passed");
}
