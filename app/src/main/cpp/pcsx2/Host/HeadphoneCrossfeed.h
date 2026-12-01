// SPDX-FileCopyrightText: 2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

// Gentle, low-frequency crossfeed. Convex mixing avoids boosting full-scale signals.
// The one-pole filter is approximately 700 Hz at the 48 kHz audout output rate.
class HeadphoneCrossfeed
{
public:
	void Reset() { m_left = m_right = 0.0f; }

	void Process(std::int16_t* samples, std::size_t frames)
	{
		for (std::size_t i = 0; i < frames; i++)
		{
			const float left = samples[2 * i];
			const float right = samples[2 * i + 1];
			m_left += 0.0876f * (left - m_left);
			m_right += 0.0876f * (right - m_right);
			const float out_left = left + 0.15f * (m_right - m_left);
			const float out_right = right + 0.15f * (m_left - m_right);
			samples[2 * i] = static_cast<std::int16_t>(std::clamp(out_left, -32768.0f, 32767.0f));
			samples[2 * i + 1] = static_cast<std::int16_t>(std::clamp(out_right, -32768.0f, 32767.0f));
		}
	}
private:
	float m_left = 0.0f;
	float m_right = 0.0f;
};
