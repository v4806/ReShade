/*
 * Technique Blocker - a standalone ReShade add-on
 *
 * Lets you select the ReShade effect techniques (the "elements" ReShade renders
 * into the current frame) and block/intercept ReShade from rendering the selected ones.
 *
 * Usage: open the ReShade overlay (Home key by default), then use the
 * "Technique Blocker" window. Techniques are listed per effect; untick the ones
 * you want to block, tick them again to restore. Blocks are saved and persist
 * across sessions and effect reloads.
 */

#include <imgui.h>
#include <reshade.hpp>

#include <algorithm> // std::find, std::remove
#include <mutex>
#include <shared_mutex>
#include <string>
#include <vector>

#include <Windows.h>

using namespace reshade::api;

static std::shared_mutex s_mutex;
// List of blocked technique identifiers, stored as "effect_file|technique_name"
static std::vector<std::string> s_blocked;

static std::string get_technique_key(effect_runtime *runtime, effect_technique technique)
{
	char effect_name[128] = "";
	char technique_name[128] = "";
	runtime->get_technique_effect_name(technique, effect_name);
	runtime->get_technique_name(technique, technique_name);
	return std::string(effect_name) + '|' + technique_name;
}

static bool is_technique_blocked(const std::string &key)
{
	const std::shared_lock<std::shared_mutex> lock(s_mutex);
	return std::find(s_blocked.cbegin(), s_blocked.cend(), key) != s_blocked.cend();
}

// Intercept ReShade whenever it tries to enable a blocked technique, so it never gets rendered
static bool on_reshade_set_technique_state(effect_runtime *runtime, effect_technique technique, bool enabled)
{
	if (enabled && is_technique_blocked(get_technique_key(runtime, technique)))
		return true; // Do not allow ReShade to enable this technique

	return false;
}

static void save_blocked_list()
{
	std::string list;
	{
		const std::shared_lock<std::shared_mutex> lock(s_mutex);
		for (const std::string &key : s_blocked)
		{
			if (!list.empty())
				list += ',';
			list += key;
		}
	}

	reshade::set_config_value(nullptr, "TECHNIQUE_BLOCKER", "BlockedTechniques", list.c_str());
}

static void load_blocked_list()
{
	char list[4096] = "";
	size_t list_length = sizeof(list);
	if (!reshade::get_config_value(nullptr, "TECHNIQUE_BLOCKER", "BlockedTechniques", list, &list_length))
		return;

	const std::string value(list, list_length);

	const std::unique_lock<std::shared_mutex> lock(s_mutex);
	s_blocked.clear();

	for (size_t begin = 0, end; begin <= value.size(); begin = end + 1)
	{
		end = value.find(',', begin);
		if (end == std::string::npos)
			end = value.size();

		if (end > begin)
			s_blocked.push_back(value.substr(begin, end - begin));

		if (end == value.size())
			break;
	}
}

// Apply the blocked list when an effect runtime is created (e.g. when the game window appears)
static void on_init(effect_runtime *runtime)
{
	load_blocked_list();

	runtime->enumerate_techniques(nullptr, [](effect_runtime *runtime, effect_technique technique) {
		if (is_technique_blocked(get_technique_key(runtime, technique)))
			runtime->set_technique_state(technique, false);
	});
}

static void draw_overlay(effect_runtime *runtime)
{
	ImGui::TextUnformatted("勾选 = 渲染该效果，取消勾选 = 屏蔽该效果的渲染");

	if (ImGui::Button("全部恢复显示", ImVec2(-1, 0)))
	{
		{
			const std::unique_lock<std::shared_mutex> lock(s_mutex);
			s_blocked.clear();
		}
		save_blocked_list();

		// Re-enable all techniques
		runtime->enumerate_techniques(nullptr, [](effect_runtime *runtime, effect_technique technique) {
			runtime->set_technique_state(technique, true);
		});
	}

	ImGui::Spacing();
	ImGui::Separator();
	ImGui::Spacing();

	if (ImGui::BeginChild("##techniques", ImVec2(0, 0), ImGuiChildFlags_Borders, ImGuiWindowFlags_AlwaysVerticalScrollbar))
	{
		runtime->enumerate_techniques(nullptr, [](effect_runtime *runtime, effect_technique technique) {
			const std::string key = get_technique_key(runtime, technique);
			const bool blocked = is_technique_blocked(key);

			char effect_name[128] = "";
			char technique_name[128] = "";
			runtime->get_technique_effect_name(technique, effect_name);
			runtime->get_technique_name(technique, technique_name);

			ImGui::PushID(key.c_str());
			bool enabled = !blocked;
			if (ImGui::Checkbox(technique_name, &enabled))
			{
				if (enabled)
				{
					// Unblock: remove from the list and re-enable the technique
					{
						const std::unique_lock<std::shared_mutex> lock(s_mutex);
						s_blocked.erase(std::remove(s_blocked.begin(), s_blocked.end(), key), s_blocked.end());
					}
					save_blocked_list();
					runtime->set_technique_state(technique, true);
				}
				else
				{
					// Block: add to the list and disable the technique
					{
						const std::unique_lock<std::shared_mutex> lock(s_mutex);
						if (std::find(s_blocked.begin(), s_blocked.end(), key) == s_blocked.end())
							s_blocked.push_back(key);
					}
					save_blocked_list();
					runtime->set_technique_state(technique, false);
				}
			}
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("效果文件：%s", effect_name);
			ImGui::PopID();
		});
	}
	ImGui::EndChild();
}

static void register_addon()
{
	reshade::register_overlay("Technique Blocker", draw_overlay);
	reshade::register_event<reshade::addon_event::init_effect_runtime>(on_init);
	reshade::register_event<reshade::addon_event::reshade_set_technique_state>(on_reshade_set_technique_state);
}
static void unregister_addon()
{
	reshade::unregister_overlay("Technique Blocker", draw_overlay);
	reshade::unregister_event<reshade::addon_event::init_effect_runtime>(on_init);
	reshade::unregister_event<reshade::addon_event::reshade_set_technique_state>(on_reshade_set_technique_state);
}

extern "C" __declspec(dllexport) const char *NAME = "Technique Blocker";
extern "C" __declspec(dllexport) const char *DESCRIPTION = "选择当前画面帧中 ReShade 渲染的效果（技术），并屏蔽或拦截其渲染。";

BOOL APIENTRY DllMain(HMODULE hModule, DWORD fdwReason, LPVOID)
{
	switch (fdwReason)
	{
	case DLL_PROCESS_ATTACH:
		if (!reshade::register_addon(hModule))
			return FALSE;
		register_addon();
		break;
	case DLL_PROCESS_DETACH:
		unregister_addon();
		reshade::unregister_addon(hModule);
		break;
	}
	return TRUE;
}
