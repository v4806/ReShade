/*
 * Copyright (C) 2024 Patrick Mours
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "runtime.hpp"
#include "runtime_manager.hpp"
#include "dll_log.hpp"
#include "ini_file.hpp"
#include <cassert>
#include <unordered_set>
#include <unordered_map>
#include <chrono>
#include <cstring>
#include <Windows.h>

static std::shared_mutex s_runtime_config_names_mutex;
static std::unordered_set<std::string> s_runtime_config_names;

// Deferred effect runtime creation, used to implement the 'StartupDelay' feature:
// After ReShade has been injected into the game, it does not intervene immediately. Effect runtime
// creation is deferred until the configured delay (counted from the moment the target program window
// appears) has elapsed, so the game has time to finish its startup (initialize rendering threads,
// pipelines, etc.) and stabilize before ReShade takes over.
// The deferred creation is performed on the presentation thread inside 'present_effect_runtime',
// which is the thread that owns the swap chain and graphics device, so creating resources there is safe.
struct pending_runtime_creation
{
	std::filesystem::path config_path;
	reshade::api::command_queue *graphics_queue;
	std::chrono::steady_clock::time_point window_visible_time; // Set to 'min()' until the target program window has appeared
	float delay; // Delay in seconds, counted from when the target program window appears
	bool vr;
};
static std::shared_mutex s_pending_runtimes_mutex;
static std::unordered_map<reshade::api::swapchain *, pending_runtime_creation> s_pending_runtimes;

void reshade::create_effect_runtime(api::swapchain *swapchain, api::command_queue *graphics_queue, bool vr)
{
	if (graphics_queue == nullptr || swapchain->get_private_data<reshade::runtime>() != nullptr)
		return;

	assert((graphics_queue->get_type() & api::command_queue_type::graphics) != 0);

	// Try to find a unique configuration name for this effect runtime instance
	std::string config_name = "ReShade";
	if (vr)
		config_name += "VR";
	{
		const std::string config_name_base = config_name;

		const std::unique_lock<std::shared_mutex> lock(s_runtime_config_names_mutex);

		if (size_t max_runtimes = std::numeric_limits<size_t>::max();
			global_config().get("INSTALL", "MaxEffectRuntimes", max_runtimes) &&
			s_runtime_config_names.size() >= max_runtimes)
			return;

		for (int attempt = 1; attempt < 100 && s_runtime_config_names.find(config_name) != s_runtime_config_names.end(); ++attempt)
			config_name = config_name_base + std::to_string(attempt + 1);

		assert(s_runtime_config_names.find(config_name) == s_runtime_config_names.end());
		s_runtime_config_names.insert(config_name);
	}

	// The config file is stored in the 'reshade_config' folder next to the ReShade DLL and is named after the
	// target executable (e.g. 'reshade_config\Endfield.ini'). Additional effect runtime instances use the same
	// name with a suffix (e.g. 'Endfield2.ini' or 'EndfieldVR.ini').
	std::filesystem::path config_path = reshade::global_config_path();
	if (const std::string config_name_suffix = config_name.substr(std::strlen("ReShade")); !config_name_suffix.empty())
		config_path = config_path.parent_path() / (config_path.stem().wstring() + std::filesystem::u8path(config_name_suffix).wstring() + L".ini");

	const ini_file &config = ini_file::load_cache(config_path);
	if (config.get("GENERAL", "Disable"))
		return;

	// Defer runtime creation until the game has stabilized if a startup delay is set.
	// A default of 15 seconds is used when no delay was configured, but it can be customized
	// through the settings panel or by setting the 'StartupDelay' option (a value of zero disables it)
	float startup_delay = 15.0f;
	config.get("GENERAL", "StartupDelay", startup_delay);

	if (startup_delay > 0.0f)
	{
		reshade::log::message(reshade::log::level::info,
			"Delaying effect runtime initialization on runtime '%s' by %.1f seconds ('StartupDelay') ...",
			config.path().u8string().c_str(), startup_delay);

		const std::unique_lock<std::shared_mutex> lock(s_pending_runtimes_mutex);
		s_pending_runtimes.emplace(swapchain, pending_runtime_creation {
			config.path(), graphics_queue,
			std::chrono::steady_clock::time_point::min(), // Window has not appeared yet, so the delay clock starts at 'min()'
			startup_delay, vr });

		return;
	}

	swapchain->create_private_data<reshade::runtime>(swapchain, graphics_queue, config.path(), vr);
}
void reshade::destroy_effect_runtime(api::swapchain *swapchain)
{
	// Clean up a deferred runtime creation first, so that it cannot race with the destruction below
	{
		const std::unique_lock<std::shared_mutex> lock(s_pending_runtimes_mutex);

		if (const auto it = s_pending_runtimes.find(swapchain); it != s_pending_runtimes.end())
		{
			const std::string config_name = it->second.config_path.stem().u8string();

			s_pending_runtimes.erase(it);

			// Free up the configuration name that was reserved in 'create_effect_runtime' for reuse
			const std::unique_lock<std::shared_mutex> config_name_lock(s_runtime_config_names_mutex);
			s_runtime_config_names.erase(config_name);
		}
	}

	if (const auto runtime = swapchain->get_private_data<reshade::runtime>())
	{
		const std::string config_name = runtime->get_config_path().stem().u8string();

		// Free up the configuration name of this effect runtime instance for reuse
		const std::unique_lock<std::shared_mutex> lock(s_runtime_config_names_mutex);

		s_runtime_config_names.erase(config_name);
	}

	swapchain->destroy_private_data<reshade::runtime>();
}

void reshade::init_effect_runtime(api::swapchain *swapchain)
{
	if (const auto runtime = swapchain->get_private_data<reshade::runtime>())
		runtime->on_init();
}
void reshade::reset_effect_runtime(api::swapchain *swapchain)
{
	if (const auto runtime = swapchain->get_private_data<reshade::runtime>())
		runtime->on_reset();
}
void reshade::present_effect_runtime(api::swapchain *swapchain)
{
	// If effect runtime creation was deferred due to 'StartupDelay', create and initialize it now that the delay has elapsed
	// This is done on the presentation thread, which owns the swap chain and graphics device, so creating resources here is safe
	{
		const std::unique_lock<std::shared_mutex> lock(s_pending_runtimes_mutex);

		if (const auto it = s_pending_runtimes.find(swapchain); it != s_pending_runtimes.end())
		{
			const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();

			// Start the delay clock only once the target program window has actually appeared (i.e. is visible)
			if (it->second.window_visible_time == std::chrono::steady_clock::time_point::min())
			{
				const HWND hwnd = static_cast<HWND>(swapchain->get_hwnd());
				// If there is no window (e.g. VR), treat it as visible immediately
				if (hwnd != nullptr && !IsWindowVisible(hwnd))
					return; // The window has not appeared yet, so keep waiting

				it->second.window_visible_time = now;
			}

			// Still within the delay window, so do not intervene in the game yet
			if (now - it->second.window_visible_time < std::chrono::milliseconds(static_cast<long long>(it->second.delay * 1000.0f)))
				return;

			pending_runtime_creation ready = it->second;
			s_pending_runtimes.erase(it);

			reshade::log::message(reshade::log::level::info,
				"Startup delay elapsed, creating effect runtime on runtime '%s' ...",
				ready.config_path.u8string().c_str());

			// Create the runtime while holding the pending mutex, so that 'destroy_effect_runtime' cannot destroy it concurrently
			swapchain->create_private_data<reshade::runtime>(swapchain, ready.graphics_queue, ready.config_path, ready.vr);
			init_effect_runtime(swapchain);
		}
	}

	if (const auto runtime = swapchain->get_private_data<reshade::runtime>())
		runtime->on_present();
}
