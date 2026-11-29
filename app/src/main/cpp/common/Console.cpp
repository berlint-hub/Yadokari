// SPDX-FileCopyrightText: 2002-2025 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "common/Console.h"
#include "common/Assertions.h"
#include "common/FileSystem.h"
#include "common/SmallString.h"
#include "common/Timer.h"

#include "fmt/format.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>
#include <utility>

#ifdef _WIN32
#include "common/RedtapeWindows.h"
#else
#include <unistd.h>
#endif

#if defined(__ANDROID__)
#include <android/log.h>
#endif

using namespace std::string_view_literals;

// Dummy objects, need to get rid of them...
ConsoleLogWriter<LOGLEVEL_INFO> Console;
ConsoleLogWriter<LOGLEVEL_DEV> DevCon;

#ifdef _DEBUG
ConsoleLogWriter<LOGLEVEL_DEBUG> DbgConWriter;
#else
NullLogWriter DbgConWriter;
#endif

#define TIMESTAMP_FORMAT_STRING "[{:10.4f}] "
#define TIMESTAMP_PRINTF_STRING "[%10.4f] "

namespace Log
{
	static void WriteToConsole(LOGLEVEL level, ConsoleColors color, std::string_view message);
	static void WriteToDebug(LOGLEVEL level, ConsoleColors color, std::string_view message);
	static void WriteToFile(LOGLEVEL level, ConsoleColors color, std::string_view message);
#if defined(__ANDROID__)
	static void WriteToAndroidFile(LOGLEVEL level, ConsoleColors color, std::string_view message);
#endif

	static void UpdateMaxLevel();

	static void ExecuteCallbacks(LOGLEVEL level, ConsoleColors color, std::string_view message);

	static Common::Timer::Value s_start_timestamp = Common::Timer::GetCurrentValue();

	static LOGLEVEL s_max_level = LOGLEVEL_NONE;
	static LOGLEVEL s_console_level = LOGLEVEL_NONE;
	static LOGLEVEL s_debug_level = LOGLEVEL_NONE;
	static LOGLEVEL s_file_level = LOGLEVEL_NONE;
	static LOGLEVEL s_host_level = LOGLEVEL_NONE;
	static bool s_log_timestamps = true;

	static FileSystem::ManagedCFilePtr s_file_handle;
	static std::string s_file_path;
	static std::mutex s_file_mutex;

#if defined(__SWITCH__) || defined(ARMSX2_ASYNC_FILE_LOG)
	// The Switch log file lives on the SD card, whose write and FAT cluster-allocation
	// latency routinely spikes to 300-1000 ms. Keep emulation and GS threads completely
	// off stdio/SD locks by formatting into an in-memory double buffer and draining on a
	// helper-core background thread.
	static constexpr double SWITCH_FILE_FLUSH_INTERVAL_MS = 2000.0;
	static constexpr size_t SWITCH_FILE_BUFFER_SIZE = 256 * 1024;
	static constexpr size_t SWITCH_ASYNC_WAKE_BYTES = 64 * 1024;
#ifndef ARMSX2_ASYNC_MAX_QUEUE_BYTES
	static constexpr size_t SWITCH_ASYNC_MAX_QUEUE_BYTES = 4 * 1024 * 1024;
#else
	static constexpr size_t SWITCH_ASYNC_MAX_QUEUE_BYTES = ARMSX2_ASYNC_MAX_QUEUE_BYTES;
#endif

	static std::mutex s_file_config_mutex;

	// Declared after s_file_handle and s_file_mutex so reverse static destruction stops
	// and joins the worker before the underlying C file handle or mutex is destroyed.
	struct SwitchAsyncFileLogger
	{
		std::mutex queue_mutex;
		std::condition_variable queue_cv;
		std::condition_variable flush_done_cv;
		std::string pending_buf;
		std::string write_buf;
		u32 dropped_lines = 0;
		u64 enqueued_seq = 0;
		u64 flushed_seq = 0;
		u64 flush_target_seq = 0;
		bool flush_requested = false;
		bool stop_requested = false;
		bool worker_running = false;
		std::atomic<bool> active{false};
		std::thread worker;

		~SwitchAsyncFileLogger()
		{
			Stop();
		}

		void Start()
		{
			std::unique_lock qlock(queue_mutex);
			if (worker_running)
				return;

			pending_buf.clear();
			write_buf.clear();
			pending_buf.reserve(SWITCH_FILE_BUFFER_SIZE);
			write_buf.reserve(SWITCH_FILE_BUFFER_SIZE);
			dropped_lines = 0;
			enqueued_seq = 0;
			flushed_seq = 0;
			flush_target_seq = 0;
			flush_requested = false;
			stop_requested = false;
			worker_running = true;
			active.store(true, std::memory_order_release);
			qlock.unlock();

			worker = std::thread([this]() { WorkerLoop(); });
		}

		void Stop()
		{
			active.store(false, std::memory_order_release);
			{
				std::lock_guard qlock(queue_mutex);
				if (!worker_running && !worker.joinable())
					return;
				stop_requested = true;
			}
			queue_cv.notify_one();
			if (worker.joinable())
				worker.join();
		}

		void Flush()
		{
			std::unique_lock qlock(queue_mutex);
			if (!worker_running)
				return;

			const u64 target = ++enqueued_seq;
			flush_target_seq = std::max(flush_target_seq, target);
			flush_requested = true;
			qlock.unlock();
			queue_cv.notify_one();

			qlock.lock();
			flush_done_cv.wait(qlock, [this, target]() {
				return !worker_running || flushed_seq >= target;
			});
		}

		void Enqueue(std::string_view message, bool log_timestamps, float timestamp_sec)
		{
			if (!active.load(std::memory_order_acquire)) [[unlikely]]
				return;

			char prefix[32];
			size_t prefix_len = 0;
			if (log_timestamps)
			{
				const int n = std::snprintf(prefix, sizeof(prefix), TIMESTAMP_PRINTF_STRING, timestamp_sec);
				if (n > 0)
					prefix_len = std::min<size_t>(static_cast<size_t>(n), sizeof(prefix) - 1);
			}

			const size_t total_len = prefix_len + message.size() + 1;

			bool should_wake = false;
			{
				std::lock_guard qlock(queue_mutex);
				if (!active.load(std::memory_order_relaxed)) [[unlikely]]
					return;

				if (pending_buf.size() + total_len > SWITCH_ASYNC_MAX_QUEUE_BYTES && !pending_buf.empty()) [[unlikely]]
				{
					should_wake = (++dropped_lines == 1);
				}
				else
				{
					const bool was_empty = pending_buf.empty() && dropped_lines == 0;
					if (dropped_lines > 0) [[unlikely]]
					{
						char drop_msg[96];
						const int dn = std::snprintf(drop_msg, sizeof(drop_msg),
							"[Log] Suppressed %u log lines (async SD queue full)\n", dropped_lines);
						if (dn > 0)
							pending_buf.append(drop_msg, static_cast<size_t>(dn));
						dropped_lines = 0;
					}

					if (prefix_len > 0)
						pending_buf.append(prefix, prefix_len);
					if (!message.empty()) [[likely]]
						pending_buf.append(message.data(), message.size());
					pending_buf.push_back('\n');
					++enqueued_seq;

					should_wake = was_empty || pending_buf.size() >= SWITCH_ASYNC_WAKE_BYTES;
				}
			}

			if (should_wake)
				queue_cv.notify_one();
		}

		void WorkerLoop()
		{
			Common::Timer::Value last_flush_time = Common::Timer::GetCurrentValue();

			for (;;)
			{
				{
					std::unique_lock qlock(queue_mutex);
					queue_cv.wait(qlock, [this]() {
						return !pending_buf.empty() || dropped_lines > 0 || flush_requested || stop_requested;
					});

					if (!stop_requested && !flush_requested && dropped_lines == 0 && pending_buf.size() < SWITCH_ASYNC_WAKE_BYTES)
					{
						const double elapsed_ms =
							Common::Timer::ConvertValueToMilliseconds(Common::Timer::GetCurrentValue() - last_flush_time);
						if (elapsed_ms < SWITCH_FILE_FLUSH_INTERVAL_MS)
						{
							const int remain_ms = std::max(1, static_cast<int>(SWITCH_FILE_FLUSH_INTERVAL_MS - elapsed_ms));
							queue_cv.wait_for(qlock, std::chrono::milliseconds(remain_ms), [this]() {
								return stop_requested || flush_requested || dropped_lines > 0 ||
									pending_buf.size() >= SWITCH_ASYNC_WAKE_BYTES;
							});
						}
					}
				}

				// Lock order is strictly s_file_mutex -> queue_mutex so TryFlushFileForCrash
				// can drain pending_buf without any window where unwritten bytes sit outside pending_buf.
				u32 dropped = 0;
				u64 seq = 0;
				bool force_flush = false;
				{
					std::lock_guard flock(s_file_mutex);
					{
						std::lock_guard qlock(queue_mutex);
						write_buf.clear();
						std::swap(pending_buf, write_buf);
						dropped = std::exchange(dropped_lines, 0);
						seq = enqueued_seq;
						force_flush = flush_requested || stop_requested;
					}

					if (s_file_handle)
					{
						if (!write_buf.empty())
							std::fwrite(write_buf.data(), 1, write_buf.size(), s_file_handle.get());
						if (dropped > 0)
							std::fprintf(s_file_handle.get(), "[Log] Suppressed %u log lines (async SD queue full)\n", dropped);

						const Common::Timer::Value now = Common::Timer::GetCurrentValue();
						if (force_flush ||
							Common::Timer::ConvertValueToMilliseconds(now - last_flush_time) >= SWITCH_FILE_FLUSH_INTERVAL_MS)
						{
							std::fflush(s_file_handle.get());
							last_flush_time = now;
						}
					}
					write_buf.clear();
				}

				{
					std::lock_guard qlock(queue_mutex);
					flushed_seq = seq;
					if (flush_requested && flushed_seq >= flush_target_seq)
						flush_requested = false;

					if (stop_requested && pending_buf.empty() && dropped_lines == 0 && !flush_requested)
					{
						worker_running = false;
						flush_done_cv.notify_all();
						break;
					}
					flush_done_cv.notify_all();
				}
			}
		}
	};

	static SwitchAsyncFileLogger s_async_logger;
#endif

	static HostCallbackType s_host_callback;

	// Ceiling on lines/second for any one throttled call site.
	static constexpr u32 THROTTLE_LINES_PER_SECOND = 8;
	static constexpr double THROTTLE_WINDOW_MS = 1000.0;

#ifdef _WIN32
	static HANDLE s_hConsoleStdIn = NULL;
	static HANDLE s_hConsoleStdOut = NULL;
	static HANDLE s_hConsoleStdErr = NULL;
#endif
#if defined(__ANDROID__)
	static FileSystem::ManagedCFilePtr s_android_file_handle;
	static std::string s_android_file_path;
	static std::mutex s_android_file_mutex;
	static LOGLEVEL s_android_file_level = LOGLEVEL_NONE;
#endif
} // namespace Log

float Log::GetCurrentMessageTime()
{
	return static_cast<float>(Common::Timer::ConvertValueToSeconds(Common::Timer::GetCurrentValue() - s_start_timestamp));
}

__ri void Log::WriteToConsole(LOGLEVEL level, ConsoleColors color, std::string_view message)
{
#if defined(__ANDROID__)
    __android_log_print(ANDROID_LOG_DEBUG, "NDK_LOG", "%s", std::string(message).c_str());
#else
	static constexpr std::string_view s_ansi_color_codes[ConsoleColors_Count] = {
		"\033[0m"sv, // default
		"\033[30m\033[1m"sv, // black
		"\033[32m"sv, // green
		"\033[31m"sv, // red
		"\033[34m"sv, // blue
		"\033[35m"sv, // magenta
		"\033[35m"sv, // orange (FIXME)
		"\033[37m"sv, // gray
		"\033[36m"sv, // cyan
		"\033[33m"sv, // yellow
		"\033[37m"sv, // white
		"\033[30m\033[1m"sv, // strong black
		"\033[31m\033[1m"sv, // strong red
		"\033[32m\033[1m"sv, // strong green
		"\033[34m\033[1m"sv, // strong blue
		"\033[35m\033[1m"sv, // strong magenta
		"\033[35m\033[1m"sv, // strong orange (FIXME)
		"\033[37m\033[1m"sv, // strong gray
		"\033[36m\033[1m"sv, // strong cyan
		"\033[33m\033[1m"sv, // strong yellow
		"\033[37m\033[1m"sv, // strong white
	};

	static constexpr size_t BUFFER_SIZE = 512;

	SmallStackString<BUFFER_SIZE> buffer;
	buffer.reserve(32 + message.length());
	buffer.append(s_ansi_color_codes[color]);

	if (s_log_timestamps)
		buffer.append_format(TIMESTAMP_FORMAT_STRING, Log::GetCurrentMessageTime());

	buffer.append(message);
	buffer.append('\n');

#ifdef _WIN32
	const HANDLE hOutput = (level <= LOGLEVEL_WARNING) ? s_hConsoleStdErr : s_hConsoleStdOut;

	// Convert to UTF-16 first so Unicode characters display correctly. NT is going to do it anyway...
	wchar_t wbuf[BUFFER_SIZE];
	wchar_t* wmessage_buf = wbuf;
	int wmessage_buflen = static_cast<int>(std::size(wbuf) - 1);
	if (buffer.length() >= std::size(wbuf))
	{
		wmessage_buflen = static_cast<int>(buffer.length());
		wmessage_buf = static_cast<wchar_t*>(std::malloc(static_cast<size_t>(wmessage_buflen) * sizeof(wchar_t)));
		if (!wmessage_buf)
			return;
	}

	const int wmessage_size = MultiByteToWideChar(CP_UTF8, 0, buffer.data(), static_cast<int>(buffer.length()), wmessage_buf, wmessage_buflen);
	if (wmessage_size <= 0)
		goto cleanup;

	DWORD chars_written;
	WriteConsoleW(hOutput, wmessage_buf, static_cast<DWORD>(wmessage_size), &chars_written, nullptr);

cleanup:
	if (wmessage_buf != wbuf)
		std::free(wmessage_buf);
#else
	const int fd = (level <= LOGLEVEL_WARNING) ? STDERR_FILENO : STDOUT_FILENO;
	write(fd, buffer.data(), buffer.length());
#endif

#endif
}

bool Log::IsConsoleOutputEnabled()
{
	return (s_console_level > LOGLEVEL_NONE);
}

void Log::SetConsoleOutputLevel(LOGLEVEL level)
{
	if (s_console_level == level)
		return;

	const bool was_enabled = (s_console_level > LOGLEVEL_NONE);
	const bool now_enabled = (level > LOGLEVEL_NONE);
	s_console_level = level;
	UpdateMaxLevel();

	if (was_enabled == now_enabled)
		return;

		// Worst that happens here is we write to a bad handle..

#if defined(_WIN32)
	static constexpr auto enable_virtual_terminal_processing = [](HANDLE hConsole) {
		DWORD old_mode;
		if (!GetConsoleMode(hConsole, &old_mode))
			return;

		// already enabled?
		if (old_mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING)
			return;

		SetConsoleMode(hConsole, old_mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
	};

	// On windows, no console is allocated by default on a windows based application
	static bool console_was_allocated = false;
	static HANDLE old_stdin = NULL;
	static HANDLE old_stdout = NULL;
	static HANDLE old_stderr = NULL;

	if (now_enabled)
	{
		old_stdin = GetStdHandle(STD_INPUT_HANDLE);
		old_stdout = GetStdHandle(STD_OUTPUT_HANDLE);
		old_stderr = GetStdHandle(STD_ERROR_HANDLE);

		if (!old_stdout)
		{
			// Attach to the parent console if we're running from a command window
			if (!AttachConsole(ATTACH_PARENT_PROCESS) && !AllocConsole())
				return;

			s_hConsoleStdIn = GetStdHandle(STD_INPUT_HANDLE);
			s_hConsoleStdOut = GetStdHandle(STD_OUTPUT_HANDLE);
			s_hConsoleStdErr = GetStdHandle(STD_ERROR_HANDLE);

			enable_virtual_terminal_processing(s_hConsoleStdOut);
			enable_virtual_terminal_processing(s_hConsoleStdErr);

			std::FILE* fp;
			freopen_s(&fp, "CONIN$", "r", stdin);
			freopen_s(&fp, "CONOUT$", "w", stdout);
			freopen_s(&fp, "CONOUT$", "w", stderr);

			console_was_allocated = true;
		}
		else
		{
			s_hConsoleStdIn = old_stdin;
			s_hConsoleStdOut = old_stdout;
			s_hConsoleStdErr = old_stderr;
		}
	}
	else
	{
		if (console_was_allocated)
		{
			console_was_allocated = false;

			std::FILE* fp;
			freopen_s(&fp, "NUL:", "w", stderr);
			freopen_s(&fp, "NUL:", "w", stdout);
			freopen_s(&fp, "NUL:", "w", stdin);

			SetStdHandle(STD_ERROR_HANDLE, old_stderr);
			SetStdHandle(STD_OUTPUT_HANDLE, old_stdout);
			SetStdHandle(STD_INPUT_HANDLE, old_stdin);

			s_hConsoleStdIn = NULL;
			s_hConsoleStdOut = NULL;
			s_hConsoleStdErr = NULL;

			FreeConsole();
		}
	}
#endif
}

__ri void Log::WriteToDebug(LOGLEVEL level, ConsoleColors color, std::string_view message)
{
#ifdef _WIN32
	static constexpr size_t BUFFER_SIZE = 512;

	// Convert to UTF-16 first so Unicode characters display correctly. NT is going to do it anyway...
	wchar_t wbuf[BUFFER_SIZE];
	wchar_t* wmessage_buf = wbuf;
	int wmessage_buflen = static_cast<int>(std::size(wbuf) - 1);
	if (message.length() >= std::size(wbuf))
	{
		wmessage_buflen = static_cast<int>(message.length());
		wmessage_buf = static_cast<wchar_t*>(std::malloc((static_cast<size_t>(wmessage_buflen) + 2) * sizeof(wchar_t)));
		if (!wmessage_buf)
			return;
	}

	int wmessage_size = 0;
	if (!message.empty()) [[likely]]
	{
		wmessage_size = MultiByteToWideChar(CP_UTF8, 0, message.data(), static_cast<int>(message.length()), wmessage_buf, wmessage_buflen);
		if (wmessage_size <= 0)
			goto cleanup;
	}

	wmessage_buf[wmessage_size++] = L'\n';
	wmessage_buf[wmessage_size++] = 0;
	OutputDebugStringW(wmessage_buf);

cleanup:
	if (wmessage_buf != wbuf)
		std::free(wmessage_buf);
#endif
}

bool Log::IsDebugOutputAvailable()
{
#ifdef _WIN32
	return IsDebuggerPresent();
#else
	return false;
#endif
}

bool Log::IsDebugOutputEnabled()
{
	return (s_console_level > LOGLEVEL_NONE);
}

void Log::SetDebugOutputLevel(LOGLEVEL level)
{
	s_debug_level = level;
	UpdateMaxLevel();
}

__ri void Log::WriteToFile(LOGLEVEL level, ConsoleColors color, std::string_view message)
{
#if defined(__SWITCH__) || defined(ARMSX2_ASYNC_FILE_LOG)
	const bool ts = s_log_timestamps;
	s_async_logger.Enqueue(message, ts, ts ? GetCurrentMessageTime() : 0.0f);
#else
	std::unique_lock lock(s_file_mutex);
	if (!s_file_handle) [[unlikely]]
		return;

	if (!message.empty()) [[likely]]
	{
		if (s_log_timestamps)
		{
			std::fprintf(s_file_handle.get(), TIMESTAMP_PRINTF_STRING "%.*s\n", GetCurrentMessageTime(),
				static_cast<int>(message.size()), message.data());
		}
		else
		{
			std::fprintf(s_file_handle.get(), "%.*s\n", static_cast<int>(message.size()), message.data());
		}
	}
	else
	{
		if (s_log_timestamps)
		{
			std::fprintf(s_file_handle.get(), TIMESTAMP_PRINTF_STRING "\n", GetCurrentMessageTime());
		}
		else
		{
			std::fputc('\n', s_file_handle.get());
		}
	}

	std::fflush(s_file_handle.get());
#endif
}

#if defined(__SWITCH__) || defined(ARMSX2_ASYNC_FILE_LOG)
bool Log::TryFlushFileForCrash(const char* text)
{
	std::unique_lock file_lock(s_file_mutex, std::try_to_lock);
	if (!file_lock.owns_lock() || !s_file_handle)
		return false;

	{
		std::unique_lock queue_lock(s_async_logger.queue_mutex, std::try_to_lock);
		if (queue_lock.owns_lock())
		{
			if (!s_async_logger.pending_buf.empty())
			{
				std::fwrite(s_async_logger.pending_buf.data(), 1, s_async_logger.pending_buf.size(), s_file_handle.get());
				s_async_logger.pending_buf.clear();
			}
			if (s_async_logger.dropped_lines > 0)
			{
				std::fprintf(s_file_handle.get(), "[Log] Suppressed %u log lines (async SD queue full)\n",
					s_async_logger.dropped_lines);
				s_async_logger.dropped_lines = 0;
			}
		}
	}

	if (text)
		std::fputs(text, s_file_handle.get());
	std::fflush(s_file_handle.get());
	return true;
}
#endif

bool Log::IsFileOutputEnabled()
{
	return (s_file_level > LOGLEVEL_NONE);
}

bool Log::ThrottleAdmit(ThrottleState& state, u32& out_suppressed)
{
	out_suppressed = 0;

	const Common::Timer::Value now = Common::Timer::GetCurrentValue();
	const u64 window_start = state.window_start.load(std::memory_order_relaxed);

	if (window_start == 0 ||
		Common::Timer::ConvertValueToMilliseconds(now - window_start) >= THROTTLE_WINDOW_MS)
	{
		state.window_start.store(static_cast<u64>(now), std::memory_order_relaxed);
		state.emitted_this_window.store(1, std::memory_order_relaxed);
		out_suppressed = state.suppressed.exchange(0, std::memory_order_relaxed);
		return true;
	}

	if (state.emitted_this_window.fetch_add(1, std::memory_order_relaxed) < THROTTLE_LINES_PER_SECOND)
	{
		out_suppressed = state.suppressed.exchange(0, std::memory_order_relaxed);
		return true;
	}

	state.suppressed.fetch_add(1, std::memory_order_relaxed);
	return false;
}

bool Log::SetFileOutputLevel(LOGLEVEL level, std::string path)
{
#if defined(__SWITCH__) || defined(ARMSX2_ASYNC_FILE_LOG)
	std::lock_guard config_lock(s_file_config_mutex);

	const bool new_enabled = (level > LOGLEVEL_NONE && !path.empty());
	if (new_enabled)
	{
		bool need_reopen = false;
		{
			std::lock_guard flock(s_file_mutex);
			need_reopen = (!s_file_handle || s_file_path != path);
		}

		if (need_reopen)
		{
			s_async_logger.Stop();

			bool opened = false;
			{
				std::lock_guard flock(s_file_mutex);
				s_file_handle.reset();
				s_file_handle = FileSystem::OpenManagedSharedCFile(path.c_str(), "wb", FileSystem::FileShareMode::DenyWrite);
				if (s_file_handle)
				{
					s_file_path = std::move(path);
					std::setvbuf(s_file_handle.get(), nullptr, _IOFBF, SWITCH_FILE_BUFFER_SIZE);
					opened = true;
				}
				else
				{
					s_file_path = {};
					if (IsConsoleOutputEnabled())
						WriteToConsole(LOGLEVEL_ERROR, Color_StrongRed, TinyString::from_format("Failed to open log file '{}'", path));
				}
			}

			if (opened)
				s_async_logger.Start();
		}
	}
	else
	{
		s_async_logger.Stop();
		std::lock_guard flock(s_file_mutex);
		s_file_handle.reset();
		s_file_path = {};
	}

	{
		std::lock_guard flock(s_file_mutex);
		s_file_level = s_file_handle ? level : LOGLEVEL_NONE;
	}
	UpdateMaxLevel();
	return IsFileOutputEnabled();
#else
	std::unique_lock lock(s_file_mutex);

	const bool was_enabled = (s_file_level > LOGLEVEL_NONE);
	const bool new_enabled = (level > LOGLEVEL_NONE && !path.empty());
	if (was_enabled != new_enabled || (new_enabled && path == s_file_path))
	{
		if (new_enabled)
		{
			if (!s_file_handle || s_file_path != path)
			{
				s_file_handle.reset();
				s_file_handle = FileSystem::OpenManagedSharedCFile(path.c_str(), "wb", FileSystem::FileShareMode::DenyWrite);
				if (s_file_handle)
				{
					s_file_path = std::move(path);
				}
				else
				{
					s_file_path = {};

					if (IsConsoleOutputEnabled())
						WriteToConsole(LOGLEVEL_ERROR, Color_StrongRed, TinyString::from_format("Failed to open log file '{}'", path));
				}
			}
		}
		else
		{
			s_file_handle.reset();
			s_file_path = {};
		}
	}

	s_file_level = s_file_handle ? level : LOGLEVEL_NONE;
	UpdateMaxLevel();
	return IsFileOutputEnabled();
#endif
}

std::FILE* Log::GetFileLogHandle()
{
#if defined(__SWITCH__) || defined(ARMSX2_ASYNC_FILE_LOG)
	s_async_logger.Flush();
#endif
	std::unique_lock lock(s_file_mutex);
	return s_file_handle.get();
}

#if defined(__ANDROID__)
bool Log::SetAndroidFileOutputLevel(LOGLEVEL level, std::string path)
{
	std::unique_lock lock(s_android_file_mutex);

	const bool enable = (level > LOGLEVEL_NONE) && !path.empty();
	if (!enable)
	{
		s_android_file_handle.reset();
		s_android_file_path.clear();
		s_android_file_level = LOGLEVEL_NONE;
		UpdateMaxLevel();
		return false;
	}

	if (!s_android_file_handle || s_android_file_path != path)
	{
		s_android_file_handle.reset();

		const size_t slash_pos = path.find_last_of(FS_OSPATH_SEPARATOR_CHARACTER);
		if (slash_pos != std::string::npos)
		{
			std::string directory = path.substr(0, slash_pos);
			FileSystem::EnsureDirectoryExists(directory.c_str(), true);
		}

		s_android_file_handle = FileSystem::OpenManagedSharedCFile(path.c_str(), "wb", FileSystem::FileShareMode::DenyWrite);
		if (!s_android_file_handle)
		{
			s_android_file_path.clear();
			s_android_file_level = LOGLEVEL_NONE;
			UpdateMaxLevel();
			__android_log_print(ANDROID_LOG_ERROR, "NDK_LOG", "Failed to open Android log file '%s'", path.c_str());
			return false;
		}

		s_android_file_path = std::move(path);
	}

	s_android_file_level = level;
	UpdateMaxLevel();
	return true;
}
#endif

bool Log::IsHostOutputEnabled()
{
	return (s_host_level > LOGLEVEL_NONE);
}

void Log::SetHostOutputLevel(LOGLEVEL level, HostCallbackType callback)
{
	s_host_callback = callback;
	s_host_level = callback ? level : LOGLEVEL_NONE;
	UpdateMaxLevel();
}

bool Log::AreTimestampsEnabled()
{
	return s_log_timestamps;
}

void Log::SetTimestampsEnabled(bool enabled)
{
	s_log_timestamps = enabled;
}

LOGLEVEL Log::GetMaxLevel()
{
	return s_max_level;
}

__ri void Log::UpdateMaxLevel()
{
#if defined(__ANDROID__)
	s_max_level = std::max(s_console_level, std::max(s_debug_level, std::max(s_file_level, std::max(s_host_level, s_android_file_level))));
#else
	s_max_level = std::max(s_console_level, std::max(s_debug_level, std::max(s_file_level, s_host_level)));
#endif
}

void Log::ExecuteCallbacks(LOGLEVEL level, ConsoleColors color, std::string_view message)
{
	// TODO: Cache the message time.

#if defined(__ANDROID__)
    __android_log_print(ANDROID_LOG_DEBUG, "NDK_LOG", "%s", std::string(message).c_str());

	if (level <= s_android_file_level)
		WriteToAndroidFile(level, color, message);

	if (level <= s_file_level)
		WriteToFile(level, color, message);

	if (level <= s_host_level)
	{
		const HostCallbackType callback = s_host_callback;
		if (callback)
			s_host_callback(level, color, message);
	}

	return;
#else
	// Split newlines into separate messages.
	std::string_view::size_type start_pos = 0;
	if (std::string_view::size_type end_pos = message.find('\n'); end_pos != std::string::npos) [[unlikely]]
	{
		for (;;)
		{
			std::string_view message_line;
			if (start_pos != end_pos)
				message_line = message.substr(start_pos, (end_pos == std::string_view::npos) ? end_pos : end_pos - start_pos);

			ExecuteCallbacks(level, color, message_line);

			if (end_pos == std::string_view::npos)
				return;

			start_pos = end_pos + 1;
			end_pos = message.find('\n', start_pos);
		}
		return;
	}

	pxAssert(level > LOGLEVEL_NONE);
	if (level <= s_console_level)
		WriteToConsole(level, color, message);

	if (level <= s_debug_level)
		WriteToDebug(level, color, message);

	if (level <= s_file_level)
		WriteToFile(level, color, message);

	if (level <= s_host_level)
	{
		// double check in case of race here
		const HostCallbackType callback = s_host_callback;
		if (callback)
			s_host_callback(level, color, message);
	}
#endif
}

#if defined(__ANDROID__)
__ri void Log::WriteToAndroidFile(LOGLEVEL level, ConsoleColors color, std::string_view message)
{
	std::unique_lock lock(s_android_file_mutex);
	if (!s_android_file_handle)
		return;

	(void)level;
	(void)color;

	if (!message.empty()) [[likely]]
	{
		if (s_log_timestamps)
		{
			std::fprintf(s_android_file_handle.get(), TIMESTAMP_PRINTF_STRING "%.*s\n", GetCurrentMessageTime(),
				static_cast<int>(message.size()), message.data());
		}
		else
		{
			std::fprintf(s_android_file_handle.get(), "%.*s\n", static_cast<int>(message.size()), message.data());
		}
	}
	else
	{
		if (s_log_timestamps)
		{
			std::fprintf(s_android_file_handle.get(), TIMESTAMP_PRINTF_STRING "\n", GetCurrentMessageTime());
		}
		else
		{
			std::fputc('\n', s_android_file_handle.get());
		}
	}

	std::fflush(s_android_file_handle.get());
}
#endif

void Log::Write(LOGLEVEL level, ConsoleColors color, std::string_view message)
{
	if (level > s_max_level)
		return;

	ExecuteCallbacks(level, color, message);
}

void Log::Writef(LOGLEVEL level, ConsoleColors color, const char* format, ...)
{
	std::va_list ap;
	va_start(ap, format);
	Writev(level, color, format, ap);
	va_end(ap);
}

void Log::Writev(LOGLEVEL level, ConsoleColors color, const char* format, va_list ap)
{
	if (level > s_max_level)
		return;

	std::va_list ap_copy;
	va_copy(ap_copy, ap);

#ifdef _WIN32
	const u32 required_size = static_cast<u32>(_vscprintf(format, ap_copy));
#else
	const u32 required_size = std::vsnprintf(nullptr, 0, format, ap_copy);
#endif
	va_end(ap_copy);

	if (required_size < 512)
	{
		char buffer[512];
		const int len = std::vsnprintf(buffer, std::size(buffer), format, ap);
		if (len > 0)
			ExecuteCallbacks(level, color, std::string_view(buffer, static_cast<size_t>(len)));
	}
	else
	{
		char* buffer = new char[required_size + 1];
		const int len = std::vsnprintf(buffer, required_size + 1, format, ap);
		if (len > 0)
			ExecuteCallbacks(level, color, std::string_view(buffer, static_cast<size_t>(len)));
		delete[] buffer;
	}
}

void Log::WriteFmtArgs(LOGLEVEL level, ConsoleColors color, fmt::string_view fmt, fmt::format_args args)
{
	if (level > s_max_level)
		return;

	fmt::memory_buffer buffer;
	fmt::vformat_to(std::back_inserter(buffer), fmt, args);

	ExecuteCallbacks(level, color, std::string_view(buffer.data(), buffer.size()));
}
