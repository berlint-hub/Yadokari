// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// Copyright(c) 2026: PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-3.0+

// libnx audout backend for the Nintendo Switch (Horizon) port.
//
// audout is a push model with no data callback: buffers are submitted with
// audoutAppendAudioOutBuffer() and recycled once the hardware has consumed them
// (audoutWaitPlayFinish()).
//
// audout is fixed at 48 kHz / stereo / s16.
//
// On Switch, WriteChunk() on the EE/IOP thread (Core 0) only enqueues raw 64-frame
// stereo s16 chunks into a lock-free SPSC ring buffer. All audio post-processing
// (s16->float conversion, SoundTouch time-stretching, float->s16 conversion, volume
// scaling, and audout submission) runs on m_thread, which HorizonCores pins to Core 3.

#include "Host/AudioStream.h"

#include "Host/HeadphoneCrossfeed.h"

#include "common/Assertions.h"
#include "common/Console.h"
#include "common/Error.h"
#include "common/Horizon/Horizon.h"

#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>

namespace
{
	class HorizonAudioStream final : public AudioStream
	{
	public:
		HorizonAudioStream(u32 sample_rate, const AudioStreamParameters& parameters);
		~HorizonAudioStream() override;

		bool Initialize(bool stretch_enabled, Error* error);

		void WriteChunk(const SampleType* chunk) override;
		void EmptyBuffer() override;
		void SetStretchEnabled(bool enabled) override;

	private:
		static constexpr u32 NUM_CHANNELS = 2;
		// Frames per submitted buffer. 1024 frames * 2ch * 2 bytes = 4096 bytes (~21.3 ms at 48 kHz)
		static constexpr u32 BUFFER_FRAMES = 1024;
		static constexpr u64 BUFFER_BYTES = BUFFER_FRAMES * NUM_CHANNELS * sizeof(SampleType);
		static_assert((BUFFER_BYTES % 0x1000) == 0, "audout buffers must be a multiple of 0x1000");
		static constexpr u32 NUM_BUFFERS = 4;

		// Lock-free SPSC queue of raw 64-frame stereo chunks (512 * 256 B = 128 KB, ~682 ms)
		// written by Core 0 (EE/IOP SPU2) and drained on Core 3 (m_thread).
		static constexpr u32 RAW_QUEUE_CHUNKS = 512;
		static_assert((RAW_QUEUE_CHUNKS & (RAW_QUEUE_CHUNKS - 1)) == 0, "RAW_QUEUE_CHUNKS must be power of two");
		static constexpr u32 RAW_CHUNK_SAMPLES = CHUNK_SIZE * NUM_CHANNELS;

		void ThreadEntry();
		void DrainRawChunksLocked();
		void FillBuffer(AudioOutBuffer& buf);
		void Destroy();

		std::unique_ptr<SampleType[]> m_raw_chunks;
		alignas(64) std::atomic<u32> m_raw_wpos{0};
		alignas(64) std::atomic<u32> m_raw_rpos{0};
		std::mutex m_process_mutex;
		HeadphoneCrossfeed m_crossfeed;

		std::thread m_thread;
		std::atomic_bool m_quit{false};
		bool m_audout_open = false;

		std::array<AudioOutBuffer, NUM_BUFFERS> m_buffers = {};
		std::array<void*, NUM_BUFFERS> m_buffer_mem = {};
	};
} // namespace

HorizonAudioStream::HorizonAudioStream(u32 sample_rate, const AudioStreamParameters& parameters)
	: AudioStream(sample_rate, parameters)
{
}

HorizonAudioStream::~HorizonAudioStream()
{
	Destroy();
}

void HorizonAudioStream::WriteChunk(const SampleType* chunk)
{
	if (m_volume == 0)
		return;

	const u32 wpos = m_raw_wpos.load(std::memory_order_relaxed);
	const u32 rpos = m_raw_rpos.load(std::memory_order_acquire);
	if ((wpos - rpos) >= RAW_QUEUE_CHUNKS) [[unlikely]]
		return;

	SampleType* const dst = &m_raw_chunks[(wpos & (RAW_QUEUE_CHUNKS - 1u)) * RAW_CHUNK_SAMPLES];
	std::memcpy(dst, chunk, RAW_CHUNK_SAMPLES * sizeof(SampleType));
	m_raw_wpos.store(wpos + 1u, std::memory_order_release);
}

void HorizonAudioStream::DrainRawChunksLocked()
{
	u32 rpos = m_raw_rpos.load(std::memory_order_relaxed);
	const u32 wpos = m_raw_wpos.load(std::memory_order_acquire);
	while (rpos != wpos)
	{
		const SampleType* const src = &m_raw_chunks[(rpos & (RAW_QUEUE_CHUNKS - 1u)) * RAW_CHUNK_SAMPLES];
		AudioStream::WriteChunk(src);
		++rpos;
		m_raw_rpos.store(rpos, std::memory_order_release);
	}
}

void HorizonAudioStream::EmptyBuffer()
{
	std::lock_guard<std::mutex> lock(m_process_mutex);
	m_raw_rpos.store(m_raw_wpos.load(std::memory_order_acquire), std::memory_order_release);
	AudioStream::EmptyBuffer();
	m_crossfeed.Reset();
}

void HorizonAudioStream::SetStretchEnabled(bool enabled)
{
	std::lock_guard<std::mutex> lock(m_process_mutex);
	m_raw_rpos.store(m_raw_wpos.load(std::memory_order_acquire), std::memory_order_release);
	AudioStream::SetStretchEnabled(enabled);
	m_crossfeed.Reset();
}

void HorizonAudioStream::FillBuffer(AudioOutBuffer& buf)
{
	{
		std::lock_guard<std::mutex> lock(m_process_mutex);
		DrainRawChunksLocked();
		if (m_paused)
		{
			std::memset(buf.buffer, 0, BUFFER_BYTES);
			m_crossfeed.Reset();
		}
		else
		{
			ReadFrames(static_cast<SampleType*>(buf.buffer), BUFFER_FRAMES);
			if (m_volume == 0)
				m_crossfeed.Reset();
			else if (m_parameters.headphone_crossfeed)
				m_crossfeed.Process(static_cast<SampleType*>(buf.buffer), BUFFER_FRAMES);
		}
	}
	buf.data_size = BUFFER_BYTES;
	buf.data_offset = 0;
}

void HorizonAudioStream::ThreadEntry()
{
	// Above EE/helper threads (0x2C, lower is higher on Horizon): this thread runs on Core 3
	// (via HorizonCores), so elevated priority ensures audio post-processing + audout refill
	// preempt background SD/USB/shader work on Core 3 without ever touching Cores 0-2.
	svcSetThreadPriority(CUR_THREAD_HANDLE, 0x2A);

	// Prime and queue all buffers before first completion.
	for (AudioOutBuffer& buf : m_buffers)
	{
		FillBuffer(buf);
		audoutAppendAudioOutBuffer(&buf);
	}

	while (!m_quit.load(std::memory_order_relaxed))
	{
		AudioOutBuffer* released = nullptr;
		u32 released_count = 0;
		// 10ms timeout keeps SoundTouch chunk draining smooth on Core 3 and shutdown responsive.
		const Result rc = audoutWaitPlayFinish(&released, &released_count, 10'000'000ULL);
		if (R_FAILED(rc) || released_count == 0)
		{
			if (m_raw_rpos.load(std::memory_order_relaxed) != m_raw_wpos.load(std::memory_order_acquire))
			{
				std::lock_guard<std::mutex> lock(m_process_mutex);
				DrainRawChunksLocked();
			}
			continue;
		}

		for (AudioOutBuffer* buf = released; buf != nullptr;)
		{
			AudioOutBuffer* const next = buf->next;
			FillBuffer(*buf);
			audoutAppendAudioOutBuffer(buf);
			buf = next;
		}
	}
}

bool HorizonAudioStream::Initialize(bool stretch_enabled, Error* error)
{
	m_raw_chunks = std::make_unique<SampleType[]>(RAW_QUEUE_CHUNKS * RAW_CHUNK_SAMPLES);
	m_raw_wpos.store(0, std::memory_order_relaxed);
	m_raw_rpos.store(0, std::memory_order_relaxed);

	BaseInitialize(&StereoSampleReaderImpl, stretch_enabled);

	Result rc = audoutInitialize();
	if (R_FAILED(rc))
	{
		Error::SetStringFmt(error, "audoutInitialize() failed: 0x{:08x}", rc);
		return false;
	}
	m_audout_open = true;

	rc = audoutStartAudioOut();
	if (R_FAILED(rc))
	{
		Error::SetStringFmt(error, "audoutStartAudioOut() failed: 0x{:08x}", rc);
		return false;
	}

	const u32 device_rate = audoutGetSampleRate();
	if (m_sample_rate != device_rate)
	{
		Console.Warning("stream rate %u != device rate %u. audout does not support resampling, "
						"pitch may be off.", m_sample_rate, device_rate);
	}

	for (u32 i = 0; i < NUM_BUFFERS; i++)
	{
		void* const mem = std::aligned_alloc(0x1000, BUFFER_BYTES);
		if (!mem)
		{
			Error::SetStringView(error, "Failed to allocate audout sample buffer.");
			return false;
		}

		std::memset(mem, 0, BUFFER_BYTES);
		m_buffer_mem[i] = mem;
		m_buffers[i].next = nullptr;
		m_buffers[i].buffer = mem;
		m_buffers[i].buffer_size = BUFFER_BYTES;
		m_buffers[i].data_size = BUFFER_BYTES;
		m_buffers[i].data_offset = 0;
	}

	Console.WriteLn("audout started: %u Hz, %u channels, %u x %u-frame buffers (Core 3 SoundTouch offload active).",
		device_rate, audoutGetChannelCount(), NUM_BUFFERS, BUFFER_FRAMES);

	m_quit.store(false, std::memory_order_relaxed);
	m_thread = std::thread(&HorizonAudioStream::ThreadEntry, this);
	return true;
}

void HorizonAudioStream::Destroy()
{
	if (m_thread.joinable())
	{
		m_quit.store(true, std::memory_order_relaxed);
		m_thread.join();
	}

	if (m_audout_open)
	{
		audoutStopAudioOut();
		audoutExit();
		m_audout_open = false;
	}

	for (void*& mem : m_buffer_mem)
	{
		std::free(mem);
		mem = nullptr;
	}

	m_raw_chunks.reset();
}

std::unique_ptr<AudioStream> AudioStream::CreateHorizonAudioStream(u32 sample_rate,
	const AudioStreamParameters& parameters, bool stretch_enabled, Error* error)
{
	AudioStreamParameters params = parameters;
	params.expansion_mode = AudioExpansionMode::Disabled;

	std::unique_ptr<HorizonAudioStream> stream = std::make_unique<HorizonAudioStream>(sample_rate, params);
	if (!stream->Initialize(stretch_enabled, error))
		stream.reset();

	return stream;
}
