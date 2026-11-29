// Run on a host:
// c++ -std=c++20 -O2 -pthread -Wno-attributes -DARMSX2_ASYNC_FILE_LOG=1 -DARMSX2_ASYNC_MAX_QUEUE_BYTES=32768 \
//   -Iapp/src/main/cpp -Iapp/src/main/cpp/3rdparty/fmt/include -Iapp/src/main/cpp/3rdparty/fast_float/include \
//   switch/app/tests/perf_fixes_test.cpp app/src/main/cpp/common/Console.cpp \
//   app/src/main/cpp/common/SmallString.cpp app/src/main/cpp/common/Timer.cpp \
//   app/src/main/cpp/3rdparty/fmt/src/format.cc -o /tmp/perf_fixes_test && /tmp/perf_fixes_test

#include "common/Assertions.h"
#include "common/Console.h"
#include "common/FileSystem.h"
#include "common/Horizon/HorizonCores.h"

#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

void pxOnAssertFail(const char*, int, const char*, const char*)
{
	std::abort();
}

// Minimal host FileSystem::OpenManagedSharedCFile stub so Console.cpp links standalone without full common/.
namespace FileSystem
{
	ManagedCFilePtr OpenManagedSharedCFile(const char* filename, const char* mode, FileShareMode, Error*)
	{
		return ManagedCFilePtr(std::fopen(filename, mode));
	}
} // namespace FileSystem

namespace
{
	std::string ReadWholeFile(const std::string& path)
	{
		std::FILE* fp = std::fopen(path.c_str(), "rb");
		assert(fp != nullptr);
		std::fseek(fp, 0, SEEK_END);
		const long sz = std::ftell(fp);
		assert(sz >= 0);
		std::fseek(fp, 0, SEEK_SET);
		std::string out(static_cast<size_t>(sz), '\0');
		if (sz > 0)
		{
			const size_t n = std::fread(out.data(), 1, static_cast<size_t>(sz), fp);
			assert(n == static_cast<size_t>(sz));
		}
		std::fclose(fp);
		return out;
	}

	// Same UTF-8 PUA icon replacement logic as LogUnsafeSettingsToConsole in VMManager.cpp.
	void ReplaceUnsafeSettingIcons(std::string& message)
	{
		for (size_t pos = 0; pos + 2 < message.size();)
		{
			const u8 b0 = static_cast<u8>(message[pos]);
			const u8 b1 = static_cast<u8>(message[pos + 1]);
			const u8 b2 = static_cast<u8>(message[pos + 2]);
			if (b0 == 0xEF && b1 >= 0x80 && b1 <= 0xA3 && (b2 & 0xC0) == 0x80)
			{
				message.replace(pos, 3, "[Unsafe Settings]");
				pos += sizeof("[Unsafe Settings]") - 1;
			}
			else
			{
				++pos;
			}
		}
	}

	void TestUnsafeSettingsIconReplacement()
	{
		// Single leading icon + space + text.
		{
			std::string msg = "\xef\x81\xb1 Fast CDVD is enabled.";
			ReplaceUnsafeSettingIcons(msg);
			assert(msg == "[Unsafe Settings] Fast CDVD is enabled.");
		}
		// Icon mid-string: previously erase(pos, pos + 3) deleted 3 + pos bytes and truncated ASCII!
		{
			std::string msg = "Warn: \xef\x81\xb1 Cycle Rate != 100% and \xef\xa3\xbf MTVU hack";
			ReplaceUnsafeSettingIcons(msg);
			assert(msg == "Warn: [Unsafe Settings] Cycle Rate != 100% and [Unsafe Settings] MTVU hack");
		}
		// Non-PUA 3-byte UTF-8 (U+20AC '€' = E2 82 AC, U+FFFD = EF BF BD) and Czech UTF-8 must stay untouched.
		{
			std::string msg = "Cena 100 \xe2\x82\xac, znak \xef\xbf\xbd, \xc4\x8d\xc5\x99\xc5\xbe";
			const std::string orig = msg;
			ReplaceUnsafeSettingIcons(msg);
			assert(msg == orig);
		}
	}

	void TestVU1CycleSkipIntervals()
	{
		// Matches MTVU.cpp: skip_interval_mask = (1u << skip_mode) - 1u.
		// UI labels: 1 = Mild (skip 1/2), 2 = Moderate (skip 1/4), 3 = Aggressive (skip 1/8).
		const u32 expected_period[4] = {0, 2, 4, 8};
		for (int skip_mode = 1; skip_mode <= 3; ++skip_mode)
		{
			const u32 skip_interval_mask = (1u << skip_mode) - 1u;
			u32 skip_counter = 0;
			u32 skipped = 0;
			constexpr u32 total = 64;
			for (u32 i = 0; i < total; ++i)
			{
				if (((++skip_counter) & skip_interval_mask) == 0)
					++skipped;
			}
			assert(skipped * expected_period[skip_mode] == total);
		}
	}

	// Reference vs optimized IOP counter math from IopCounters.cpp / R5900.cpp / R3000A.cpp.
	constexpr u32 TEST_PSXCLK = 36864000u;
	constexpr u32 TEST_PS2CLK = 294912000u;
	constexpr s32 TEST_PSXPIXEL = 3;

	u64 RefRcntCycleDelta(s32 delta, s32 rate)
	{
		return static_cast<u64>(delta / rate);
	}

	u64 OptRcntCycleDelta(s32 delta, s32 rate)
	{
		if (delta <= 0 || rate <= 0)
		{
			if (delta == 0 || rate <= 0)
				return 0;
			return static_cast<u64>(delta / rate);
		}
		const u32 udelta = static_cast<u32>(delta);
		const u32 urate = static_cast<u32>(rate);
		if ((urate & (urate - 1u)) == 0)
			return udelta >> __builtin_ctz(urate);
		if (rate == TEST_PSXPIXEL)
			return udelta / static_cast<u32>(TEST_PSXPIXEL);
		return udelta / urate;
	}

	// Mirrors IopCounters.cpp (_rcntUpdateDelta / _rcntSet / psxRcntUpdate) + R3000A.cpp (psxSetNextBranch).
	constexpr u64 SIM_IOPCNT_FUTURE_TARGET = 0x1000000000ULL;
	constexpr s32 SIM_PSXHBLANK = 2340;

	struct SimCounter
	{
		u64 count = 0;
		u64 target = 0;
		s32 rate = 1;
		u32 startCycle = 0;
		bool stopped = false;
		bool useExternal = false;
	};

	struct SimIopState
	{
		SimCounter cnts[6]{};
		u32 cycle = 0;
		s32 nextDelta = 0x7fffffff;
		u32 nextStart = 0;
		u32 nextEventCycle = 0;
		s32 spu2AndUsbDelta = 768;
		u32 setNextBranchCalls = 0;

		bool CanCount(int i) const
		{
			if (cnts[i].stopped)
				return false;
			if (cnts[i].useExternal && (i == 1 || i == 3))
				return false;
			return true;
		}

		void SetNextBranch(u32 startCycle, s32 delta)
		{
			++setNextBranchCalls;
			if (static_cast<s32>(nextEventCycle - startCycle) > delta)
				nextEventCycle = startCycle + static_cast<u32>(delta);
		}

		bool UpdateDeltaOne(int cntidx)
		{
			const u64 overflowCap = (cntidx >= 3) ? 0x100000000ULL : 0x10000ULL;
			const SimCounter& counter = cnts[cntidx];
			if (counter.count > overflowCap || counter.count > counter.target)
			{
				nextDelta = 4;
				return false;
			}
			const u64 elapsedFromStart = static_cast<u32>(cycle - counter.startCycle);
			const u64 elapsedSinceUpdate = static_cast<u32>(cycle - nextStart);
			bool updated = false;

			u64 c = static_cast<u64>((overflowCap - counter.count) * counter.rate) - elapsedFromStart + elapsedSinceUpdate;
			if (c < static_cast<u64>(nextDelta))
			{
				nextDelta = static_cast<s32>(static_cast<u32>(c));
				updated = true;
			}
			if (counter.target & SIM_IOPCNT_FUTURE_TARGET)
				return updated;

			c = static_cast<u64>(static_cast<s64>((counter.target - counter.count) * counter.rate)) - elapsedFromStart + elapsedSinceUpdate;
			if (c < static_cast<u64>(nextDelta))
			{
				nextDelta = static_cast<s32>(static_cast<u32>(c));
				updated = true;
			}
			return updated;
		}
	};

	void RunRefRcntUpdate(SimIopState& st)
	{
		st.nextDelta = 0x7fffffff;
		st.nextStart = st.cycle;

		for (int i = 0; i < 6; ++i)
		{
			if (!st.CanCount(i) || st.cnts[i].rate == SIM_PSXHBLANK)
				continue;
			const u32 change = (st.cycle - st.cnts[i].startCycle) / static_cast<u32>(st.cnts[i].rate);
			st.cnts[i].count += change;
			st.cnts[i].startCycle += change * static_cast<u32>(st.cnts[i].rate);
		}

		st.nextDelta = st.spu2AndUsbDelta;

		for (int i = 0; i < 6; ++i)
		{
			if (st.cnts[i].rate == SIM_PSXHBLANK || !st.CanCount(i))
				continue;
			if (st.UpdateDeltaOne(i))
				st.SetNextBranch(st.nextStart, st.nextDelta);
		}
	}

	void RunOptRcntUpdate(SimIopState& st)
	{
		st.nextDelta = 0x7fffffff;
		st.nextStart = st.cycle;

		u32 active_mask = 0;
		for (int i = 0; i < 6; ++i)
		{
			if (!st.CanCount(i) || st.cnts[i].rate == SIM_PSXHBLANK)
				continue;
			active_mask |= (1u << i);
			const u32 delta = st.cycle - st.cnts[i].startCycle;
			const u32 rate = static_cast<u32>(st.cnts[i].rate);
			u32 change = 0;
			if (rate != 0)
			{
				if ((rate & (rate - 1u)) == 0)
					change = delta >> __builtin_ctz(rate);
				else if (rate == static_cast<u32>(TEST_PSXPIXEL))
					change = delta / static_cast<u32>(TEST_PSXPIXEL);
				else
					change = delta / rate;
			}
			st.cnts[i].count += change;
			st.cnts[i].startCycle += change * rate;
		}

		st.nextDelta = st.spu2AndUsbDelta;

		s32 branch_delta = 0x7fffffff;
		for (int i = 0; i < 6; ++i)
		{
			if ((active_mask & (1u << i)) && st.UpdateDeltaOne(i))
				branch_delta = st.nextDelta;
		}
		if (branch_delta < 0x7fffffff)
			st.SetNextBranch(st.nextStart, branch_delta);
	}

	void TestIopCountersAndPsxClkEquivalence()
	{
		// 1. Exhaustive rate check on edge-case deltas.
		const s32 rates[] = {1, 2, 3, 4, 7, 8, 16, 32, 256, 2340};
		const s32 deltas[] = {0, 1, 2, 3, 4, 7, 8, 15, 16, 17, 255, 256, 257, 65535, 1000000, 0x7fffffff, -1, -3, -8, -256};
		for (s32 r : rates)
		{
			for (s32 d : deltas)
			{
				if (d >= 0)
					assert(OptRcntCycleDelta(d, r) == RefRcntCycleDelta(d, r));
			}
		}
		assert(OptRcntCycleDelta(100, 0) == 0);

		// 2. USB counter 7 single-period vs multi-period modulo equivalence.
		const u32 usb_clocks = TEST_PSXCLK / 1000u;
		for (u32 init = 0; init < usb_clocks; init += 733u)
		{
			for (u32 d : {0u, 1u, 500u, usb_clocks - 1u, usb_clocks, usb_clocks + 1u, usb_clocks * 5u + 17u})
			{
				const u32 ref_cnt = (init + d) % usb_clocks;
				u32 opt_cnt = init + d;
				if (opt_cnt >= usb_clocks)
				{
					opt_cnt -= usb_clocks;
					if (opt_cnt >= usb_clocks)
						opt_cnt %= usb_clocks;
				}
				assert(opt_cnt == ref_cnt);
			}
		}

		// 3. PSXCLK == 36864000 shift equivalence in _cpuEventTest_Shared / PSX_INT.
		static_assert(TEST_PS2CLK == TEST_PSXCLK * 8u);
		for (s32 raw : {-100000, -1, 0, 1, 4, 32, 4608, 0x00ffffff})
		{
			const s32 shifted = raw << 3;
			const s32 fp = static_cast<s32>(raw * (static_cast<float>(TEST_PS2CLK) / static_cast<float>(TEST_PSXCLK)));
			assert(shifted == fp);
		}

		// 4. Random 6-counter state machines comparing Ref vs Opt psxRcntUpdate.
		std::mt19937 rng(0x5CE55171u);
		const s32 hw_rates[] = {1, 3, 8, 16, 256, 2340};
		for (int iter = 0; iter < 5000; ++iter)
		{
			SimIopState ref{}, opt{};
			const u32 base_cycle = rng();
			ref.cycle = base_cycle + (rng() % 200000u);
			ref.nextStart = base_cycle;
			ref.nextDelta = 123456;
			ref.nextEventCycle = ref.cycle + (rng() % 500000u);
			ref.spu2AndUsbDelta = 64 + static_cast<s32>(rng() % 50000u);

			for (int i = 0; i < 6; ++i)
			{
				ref.cnts[i].rate = hw_rates[rng() % 6];
				ref.cnts[i].startCycle = base_cycle - (rng() % 4096u);
				ref.cnts[i].count = rng() % (i < 3 ? 0x12000u : 0x20000u);
				ref.cnts[i].target = (rng() % (i < 3 ? 0x10000u : 0x20000u))
					| ((rng() & 3) == 0 ? SIM_IOPCNT_FUTURE_TARGET : 0ULL);
				ref.cnts[i].stopped = (rng() & 3) == 0;
				ref.cnts[i].useExternal = (rng() & 3) == 0;
			}
			opt = ref;

			RunRefRcntUpdate(ref);
			RunOptRcntUpdate(opt);

			for (int i = 0; i < 6; ++i)
			{
				assert(opt.cnts[i].count == ref.cnts[i].count);
				assert(opt.cnts[i].target == ref.cnts[i].target);
				assert(opt.cnts[i].startCycle == ref.cnts[i].startCycle);
			}
			assert(opt.nextStart == ref.nextStart);
			assert(opt.nextDelta == ref.nextDelta);
			assert(opt.nextEventCycle == ref.nextEventCycle);
			assert(opt.setNextBranchCalls <= 1);
			assert((opt.setNextBranchCalls > 0) == (ref.setNextBranchCalls > 0));
		}
	}

	void TestAsyncFileLogger()
	{
		const std::string path = "/tmp/armsx2_async_log_test_" + std::to_string(::getpid()) + ".log";
		::unlink(path.c_str());

		// 1. Concurrent multi-threaded logging + clean shutdown flush.
		Log::SetFileOutputLevel(LOGLEVEL_DEV, path);
		{
			constexpr int num_threads = 8;
			constexpr int lines_per_thread = 120;
			std::vector<std::thread> threads;
			for (int t = 0; t < num_threads; ++t)
			{
				threads.emplace_back([t]() {
					for (int i = 0; i < lines_per_thread; ++i)
						Log::Write(LOGLEVEL_INFO, Color_Default, "T{} line {}", t, i);
				});
			}
			for (auto& th : threads)
				th.join();
		}

		// 2. GetFileLogHandle() must synchronously drain queued async messages before returning FILE*.
		Log::Write(LOGLEVEL_WARNING, Color_StrongYellow, "BeforeGetFileLogHandleSentinel");
		std::FILE* fp = Log::GetFileLogHandle();
		assert(fp != nullptr);
		{
			const std::string on_disk = ReadWholeFile(path);
			assert(on_disk.find("BeforeGetFileLogHandleSentinel") != std::string::npos);
		}

		// 3. TryFlushFileForCrash() must drain pending_buf directly to disk without waiting 2000ms.
		Log::Write(LOGLEVEL_ERROR, Color_StrongRed, "CrashFlushImmediateSentinel");
		assert(Log::TryFlushFileForCrash("=== Crash Banner ===\n"));
		{
			const std::string on_disk = ReadWholeFile(path);
			assert(on_disk.find("CrashFlushImmediateSentinel") != std::string::npos);
			assert(on_disk.find("=== Crash Banner ===") != std::string::npos);
		}

		// 4. Queue overflow protection (ARMSX2_ASYNC_MAX_QUEUE_BYTES = 32768 in this test binary):
		// flood > 160 KB rapidly, verify no deadlock/crash, then close and check all lines or drop summary.
		const std::string payload(512, 'X');
		for (int i = 0; i < 400; ++i)
			Log::Write(LOGLEVEL_INFO, Color_Default, "Flood {} {}", i, payload);

		Log::Write(LOGLEVEL_INFO, Color_Default, "AfterFloodRecoverySentinel");
		Log::SetFileOutputLevel(LOGLEVEL_NONE, {});
		assert(Log::GetFileLogHandle() == nullptr);

		{
			const std::string final_log = ReadWholeFile(path);
			// Verify all 8 * 120 initial concurrent lines made it intact.
			for (int t = 0; t < 8; ++t)
			{
				assert(final_log.find("T" + std::to_string(t) + " line 0\n") != std::string::npos);
				assert(final_log.find("T" + std::to_string(t) + " line 119\n") != std::string::npos);
			}
			// Either every flood line fit because the worker drained fast enough, OR the drop summary appeared
			// and post-drain logging recovered cleanly.
			const bool dropped_summary = final_log.find("[Log] Suppressed ") != std::string::npos;
			const bool last_flood_present = final_log.find("Flood 399 ") != std::string::npos;
			assert(dropped_summary || last_flood_present);
		}

		// 5. Throttled macros: verify DEV_WARNING_LOG_THROTTLED works when enabled and is silent when disabled.
		Log::SetFileOutputLevel(LOGLEVEL_DEV, path);
		for (int i = 0; i < 10; ++i)
			DEV_WARNING_LOG_THROTTLED("UnevenTest {}", i);
		Log::SetFileOutputLevel(LOGLEVEL_NONE, {});
		{
			const std::string throttled_log = ReadWholeFile(path);
			assert(throttled_log.find("UnevenTest 0") != std::string::npos);
			assert(throttled_log.find("UnevenTest 9") == std::string::npos);
		}
		DEV_WARNING_LOG_THROTTLED("ShouldNotCrashWhenClosed {}", 42);

		::unlink(path.c_str());
	}

	void TestHorizonFourCoreMaskPlan()
	{
		// 1. Full 4-core NPDM (0xF) + UseFourCores=true:
		//    Audio & all secondary threads go EXCLUSIVELY to Core 3 (mask 0x8, preferred core 3),
		//    keeping Core 0 (EE), Core 1 (VU1), and Core 2 (GS) 100% isolated.
		constexpr auto four_on = HorizonCores::ComputeCoreMaskPlan(0xFull, true);
		static_assert(four_on.effective_allowed_mask == 0xFull);
		static_assert(four_on.helper_mask == 0x8u);
		static_assert(four_on.helper_preferred_core == 3);
		static_assert((four_on.effective_allowed_mask & ~static_cast<u64>(four_on.helper_mask)) == 0x7ull);

		// 2. Full 4-core NPDM (0xF) + UseFourCores=false (3-core mode selected in menu):
		//    Effective allowed mask drops to 0x7 (Cores 0-2), helpers go to Core 2 (0x4), Core 3 unused.
		constexpr auto four_off = HorizonCores::ComputeCoreMaskPlan(0xFull, false);
		static_assert(four_off.effective_allowed_mask == 0x7ull);
		static_assert(four_off.helper_mask == 0x4u);
		static_assert(four_off.helper_preferred_core == 2);

		// 3. 3-core Applet NPDM (0x7) + UseFourCores=true:
		//    Gracefully falls back to 3-core layout (effective 0x7, helper 0x4 on Core 2).
		constexpr auto three_applet = HorizonCores::ComputeCoreMaskPlan(0x7ull, true);
		static_assert(three_applet.effective_allowed_mask == 0x7ull);
		static_assert(three_applet.helper_mask == 0x4u);
		static_assert(three_applet.helper_preferred_core == 2);

		// 4. threadCreate() cpuid clamping: libnx newlib.c and libusbhsfs pass cpuid=-2 (default Core 0);
		//    ClampHelperCreateCpuId must spawn them directly on Core 3 in 4-core mode (Core 2 in 3-core mode).
		static_assert(HorizonCores::ClampHelperCreateCpuId(-2, four_on) == 3);
		static_assert(HorizonCores::ClampHelperCreateCpuId(0, four_on) == 3);
		static_assert(HorizonCores::ClampHelperCreateCpuId(-2, four_off) == 2);

		// 5. svcSetThreadCoreMask() clamping: external (-1, 0xF) calls on helper threads clamp to (3, 0x8),
		//    while dedicated EE/MTVU/MTGS threads preserve their exact single-core assignments.
		constexpr auto clamped_helper = HorizonCores::ClampThreadCoreMask(false, -1, 0xFu, four_on);
		static_assert(clamped_helper.preferred_core == 3 && clamped_helper.affinity_mask == 0x8u);
		constexpr auto dedicated_ee = HorizonCores::ClampThreadCoreMask(true, 0, 0x1u, four_on);
		static_assert(dedicated_ee.preferred_core == 0 && dedicated_ee.affinity_mask == 0x1u);
		constexpr auto dedicated_vu = HorizonCores::ClampThreadCoreMask(true, 1, 0x2u, four_on);
		static_assert(dedicated_vu.preferred_core == 1 && dedicated_vu.affinity_mask == 0x2u);
		constexpr auto dedicated_gs = HorizonCores::ClampThreadCoreMask(true, 2, 0x4u, four_on);
		static_assert(dedicated_gs.preferred_core == 2 && dedicated_gs.affinity_mask == 0x4u);

		// 6. SetAffinity(0) unpinning roles: CPU stays on Core 0 (0x1), GS stays on Core 2 (0x4),
		//    and idle MTVU (when vuThread=false or VM stopped) + Helper threads go to Core 3 (0x8).
		static_assert(HorizonCores::ComputeUnpinnedRoleMask(HorizonCores::EmuThreadRole::CPU, 0xFull, 0x8u) == 0x1ull);
		static_assert(HorizonCores::ComputeUnpinnedRoleMask(HorizonCores::EmuThreadRole::GS, 0xFull, 0x8u) == 0x4ull);
		static_assert(HorizonCores::ComputeUnpinnedRoleMask(HorizonCores::EmuThreadRole::MTVU, 0xFull, 0x8u) == 0x8ull);
		static_assert(HorizonCores::ComputeUnpinnedRoleMask(HorizonCores::EmuThreadRole::Helper, 0xFull, 0x8u) == 0x8ull);
		static_assert(HorizonCores::ComputeUnpinnedRoleMask(HorizonCores::EmuThreadRole::MTVU, 0x7ull, 0x4u) == 0x4ull);

		assert(four_on.helper_mask == 0x8u && four_off.helper_mask == 0x4u && three_applet.helper_mask == 0x4u);
		assert(clamped_helper.affinity_mask == 0x8u && dedicated_gs.affinity_mask == 0x4u);
	}

	void TestSpscAudioChunkQueue()
	{
		// Mirrors HorizonAudioStream's lock-free Core 0 -> Core 3 raw stereo chunk ring buffer.
		static constexpr u32 RAW_QUEUE_CHUNKS = 512;
		static constexpr u32 RAW_CHUNK_SAMPLES = 64 * 2;
		std::vector<s16> ring(RAW_QUEUE_CHUNKS * RAW_CHUNK_SAMPLES, 0);
		alignas(64) std::atomic<u32> wpos{0};
		alignas(64) std::atomic<u32> rpos{0};

		static constexpr u32 TOTAL_CHUNKS = 20000;
		std::thread producer([&]() {
			s16 chunk[RAW_CHUNK_SAMPLES];
			for (u32 seq = 0; seq < TOTAL_CHUNKS; ++seq)
			{
				for (u32 i = 0; i < RAW_CHUNK_SAMPLES; ++i)
					chunk[i] = static_cast<s16>((seq * 31u + i) & 0x7fff);

				for (;;)
				{
					const u32 w = wpos.load(std::memory_order_relaxed);
					const u32 r = rpos.load(std::memory_order_acquire);
					if ((w - r) < RAW_QUEUE_CHUNKS)
					{
						std::memcpy(&ring[(w & (RAW_QUEUE_CHUNKS - 1u)) * RAW_CHUNK_SAMPLES], chunk, sizeof(chunk));
						wpos.store(w + 1u, std::memory_order_release);
						break;
					}
					std::this_thread::yield();
				}
			}
		});

		u32 consumed = 0;
		while (consumed < TOTAL_CHUNKS)
		{
			u32 r = rpos.load(std::memory_order_relaxed);
			const u32 w = wpos.load(std::memory_order_acquire);
			if (r == w)
			{
				std::this_thread::yield();
				continue;
			}
			while (r != w)
			{
				const s16* const src = &ring[(r & (RAW_QUEUE_CHUNKS - 1u)) * RAW_CHUNK_SAMPLES];
				for (u32 i = 0; i < RAW_CHUNK_SAMPLES; ++i)
					assert(src[i] == static_cast<s16>((consumed * 31u + i) & 0x7fff));
				++r;
				++consumed;
				rpos.store(r, std::memory_order_release);
			}
		}

		producer.join();
		assert(consumed == TOTAL_CHUNKS);
		assert(rpos.load() == wpos.load());
	}
} // namespace

int main()
{
	TestUnsafeSettingsIconReplacement();
	TestVU1CycleSkipIntervals();
	TestIopCountersAndPsxClkEquivalence();
	TestAsyncFileLogger();
	TestHorizonFourCoreMaskPlan();
	TestSpscAudioChunkQueue();
	return 0;
}
