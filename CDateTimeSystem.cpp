/*!
	\file
	\brief Class for synchronizing system time.
	\authors Bliznets R.A. (r.bliznets@gmail.com)
	\version 1.2.0.0
	\date 13.09.2024
*/

#include "CDateTimeSystem.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "CNvsSystem.h"
#include "esp_system.h"
#include <cstdio>
#include <ctime>

std::atomic<bool> CDateTimeSystem::mSync{false}; ///< Time synchronization flag (true - time is synchronized)
std::atomic<bool> CDateTimeSystem::mApproximate{false};
std::atomic<bool> CDateTimeSystem::mUpdateFlashApproximate{false};
std::atomic<bool> CDateTimeSystem::mUpdateFlashSync{false};

namespace
{
constexpr time_t kDefaultEpoch = 1766188805;
constexpr time_t kMinEpoch = 0;
constexpr uint64_t kMaxEpochU64 = 4102444800ULL; // 2100-01-01 00:00:00 UTC

bool isValidEpoch(time_t t)
{
	return (t >= kMinEpoch) && (static_cast<uint64_t>(t) <= kMaxEpochU64);
}

bool formatLocalTime(time_t t, char *buf, size_t bufSize)
{
	struct tm tmBuf{};
#if defined(_WIN32)
	if (localtime_s(&tmBuf, &t) != 0)
		return false;
#else
	if (localtime_r(&t, &tmBuf) == nullptr)
		return false;
#endif
	return std::strftime(buf, bufSize, "%Y-%m-%d %H:%M:%S", &tmBuf) > 0;
}
} // namespace

/**
 * @brief Initialize system time on startup
 *
 * Function loads saved time from NVS memory and sets system time.
 * If loading fails, sets default time (1726208190).
 */
void CDateTimeSystem::init()
{
	// If time is already synchronized, re-initialization is not required
	if (mSync.load())
		return;

	std::time_t now = kDefaultEpoch; // Default time (backup value)

	std::time_t restored = kDefaultEpoch;
	if (CNvsSystem::restore("timestamp", restored) != NVS_NONE && isValidEpoch(restored))
		now = restored;

	// Set system time
	timeval t = {.tv_sec = now, .tv_usec = 0};
	settimeofday(&t, nullptr);

	char tmbuf[32];
	if (formatLocalTime(now, tmbuf, sizeof(tmbuf)))
		ESP_LOGI("start date", "%s", tmbuf);
}

/**
 * @brief Set system time
 * @param now Time in UNIX timestamp format
 * @param force Force setting flag (ignores synchronization flag)
 * @param approximate Approximate synchronization flag (checks time monotonicity)
 * @return true if setting is successful, false if operation is blocked
 *
 * Function sets system time with various operation modes:
 * - Normal mode: sets time and saves it
 * - Force mode: ignores synchronization flag
 * - Approximate mode: checks that new time is not less than current
 */
bool CDateTimeSystem::setDateTime(time_t now, bool force, bool approximate)
{
	if (!isValidEpoch(now))
		return false;

	// Block if time is already synchronized and either not forced or new time is only approximate
	if (mSync.load() && (!force || approximate))
		return false;

	timeval t = {.tv_sec = now, .tv_usec = 0};

	if (approximate)
	{
		// Approximate synchronization - check time monotonicity
		timeval tv_start;
		gettimeofday(&tv_start, nullptr);
		if (tv_start.tv_sec > now)
			return false;

		if (settimeofday(&t, nullptr) != 0)
			return false;
		mApproximate.store(true);
	}
	else
	{
		// Precise synchronization - set time and save
		if (settimeofday(&t, nullptr) != 0)
			return false;
		mApproximate.store(false);
		mSync.store(true); // Mark time as synchronized
	}

	char tmbuf[32];
	if (formatLocalTime(now, tmbuf, sizeof(tmbuf)))
		ESP_LOGI("new date", "%s", tmbuf);
	return true;
}

/**
 * @brief Save current system time to NVS
 * @return true if saving is successful, false in case of error
 *
 * Function saves current system time to NVS flash memory
 * for recovery on device reboot.
 */
bool CDateTimeSystem::saveDateTime(bool forceSave)
{
	const bool synced = mSync.load();
	const bool approx = mApproximate.load();
	if (!forceSave)
	{
		if (synced)
		{
			if (mUpdateFlashSync.load())
				return false;
		}
		else if (approx && mUpdateFlashApproximate.load())
		{
			return false;
		}
	}
	timeval tv_start;
	gettimeofday(&tv_start, nullptr);
	if (CNvsSystem::save("timestamp", tv_start.tv_sec) != NVS_NONE)
	{
		if (synced)
			mUpdateFlashSync.store(true);
		else if (approx)
			mUpdateFlashApproximate.store(true);

		char tmbuf[32];
		if (formatLocalTime(tv_start.tv_sec, tmbuf, sizeof(tmbuf)))
			ESP_LOGI("save date", "%s", tmbuf);
		return true;
	}
	else
	{
		return false;
	}
}

/**
 * @brief Process time synchronization commands
 * @param cmd JSON command with synchronization parameters
 * @param answer JSON response with operation results
 *
 * Supported commands:
 * - "epoch": set time by UNIX timestamp
 * - "force": force save current time
 * - "approximate": approximate synchronization
 */
void CDateTimeSystem::command(json &cmd, json &answer)
{
	if (cmd.contains("sync") && cmd["sync"].is_object())
	{
		bool force = false;
		// Check force synchronization flag
		if (cmd["sync"].contains("force") && cmd["sync"]["force"].is_boolean())
		{
			force = cmd["sync"]["force"].template get<bool>();
		}

		bool approximate = false;
		// Check approximate synchronization flag
		if (cmd["sync"].contains("approximate") && cmd["sync"]["approximate"].is_boolean())
		{
			approximate = cmd["sync"]["approximate"].template get<bool>();
		}

		// Set time by timestamp
		if (cmd["sync"].contains("epoch"))
		{
			if (!cmd["sync"]["epoch"].is_number_unsigned())
			{
				answer["sync"]["error"] = "wrong param";
				return;
			}
			const uint64_t epochU64 = cmd["sync"]["epoch"].template get<uint64_t>();
			if (epochU64 > kMaxEpochU64)
			{
				answer["sync"]["error"] = "epoch out of range";
				return;
			}
			force = setDateTime(static_cast<time_t>(epochU64), force, approximate);
		}
		// Force save current time
		else if (cmd["sync"].contains("force"))
		{
			if (force)
			{
				force = saveDateTime();
			}
		}
		else
		{
			answer["sync"]["error"] = "wrong param";
			return;
		}

		// Form response
		answer["sync"]["result"] = force;
		timeval tv_start;
		gettimeofday(&tv_start, nullptr);
		answer["sync"]["epoch"] = tv_start.tv_sec;
		if (!mSync.load())
			answer["sync"]["sync"] = false;
	}
}

/**
 * @brief Log current system time
 *
 * Function outputs current system time in readable format
 * and time synchronization status to log.
 */
void CDateTimeSystem::log()
{
	timeval tv_start;
	gettimeofday(&tv_start, nullptr);
	time_t nowtime = tv_start.tv_sec;
	char tmbuf[64];

	if (!formatLocalTime(nowtime, tmbuf, sizeof(tmbuf)))
		std::snprintf(tmbuf, sizeof(tmbuf), "%lld", static_cast<long long>(nowtime));

	// Output time information and synchronization status to log
	ESP_LOGI("DateTimeSystem", "Time: %s (Sync: %s)", tmbuf, mSync.load() ? "true" : "false");
}
