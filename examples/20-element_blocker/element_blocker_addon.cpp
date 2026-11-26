/*
 * Element Blocker - a standalone ReShade add-on
 *
 * Lists a hash of every element (draw call) rendered into the current frame
 * (models, UI, sprites, ...), then lets you pick one with the up/down arrow keys
 * to block ReShade effects on it: when a blocked element is about to be drawn,
 * ReShade's effects are rendered first, so the element is drawn on top of the
 * processed frame and keeps its original (game) appearance - it no longer
 * receives the effects. This add-on works fully on its own and does not modify
 * ReShade itself.
 *
 * Usage: open the ReShade overlay (Home key by default), then use the
 * "Element Blocker" window. Move the selection with the up/down arrow keys;
 * the highlighted element is blocked immediately. Blocked elements are saved
 * and persist across sessions.
 */

#include <imgui.h>
#include <reshade.hpp>

#include <algorithm> // std::sort
#include <cstdio>    // std::snprintf
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <Windows.h>

using namespace reshade::api;

// Per command list state, tracked via events, used to build a per-draw hash.
// Note: the pipeline is split into per-stage handles (VS/PS/InputLayout) because
// in D3D11 they are separate objects and their bind order is not guaranteed.
// This hash must match the one computed by the ReShade core (D3D11 backend).
struct __declspec(uuid("6f2c8e1a-4b3d-4f9e-a5c7-0d1e2f3a4b5c")) command_state
{
	pipeline vs_pipeline = {};
	pipeline ps_pipeline = {};
	pipeline il_pipeline = {};
	resource index_buffer = {};
	uint32_t index_size = 0;
	std::vector<resource> vertex_buffers;
	resource_view render_target = {};
};

static uint64_t hash_command_state(const command_state &state)
{
	uint64_t h = 0xcbf29ce484222325ULL; // FNV-1a offset basis
	const auto mix = [&h](uint64_t v) {
		h ^= v;
		h *= 0x100000001b3ULL;
	};

	mix(state.ps_pipeline.handle);
	mix(state.vs_pipeline.handle);
	mix(state.il_pipeline.handle);
	mix(state.render_target.handle);
	mix(state.index_buffer.handle);
	mix(state.index_size);
	if (!state.vertex_buffers.empty())
		mix(state.vertex_buffers.front().handle);

	return h;
}

struct draw_stats
{
	uint64_t draw_count = 0;
	uint64_t vertex_count = 0;
};

static std::shared_mutex s_mutex;
static std::unordered_set<uint64_t> s_blocked;           // hashes whose rendering is blocked
static uint64_t s_selected_hash = 0;                     // hash currently highlighted in the list
static bool s_has_selection = false;
static std::unordered_map<uint64_t, draw_stats> s_curr_stats;    // stats accumulated for the current frame
static std::unordered_map<uint64_t, draw_stats> s_pending_stats; // stats of the last completed frame (not shown directly)
static std::unordered_map<uint64_t, draw_stats> s_display_stats; // frozen snapshot shown in the overlay
static bool s_overlay_visible_last_frame = false;
static bool s_need_snapshot = true;

static effect_runtime *s_main_runtime = nullptr;     // current main effect runtime
static resource_view s_current_main_rtv = {};        // current main render target
static bool s_effects_rendered_early = false;        // effects were rendered before a blocked element this frame

// --- command list state tracking ---

static void on_init_command_list(command_list *cmd_list)
{
	cmd_list->create_private_data<command_state>();
}
static void on_destroy_command_list(command_list *cmd_list)
{
	cmd_list->destroy_private_data<command_state>();
}
static void on_bind_pipeline(command_list *cmd_list, pipeline_stage stages, pipeline pipeline)
{
	auto &state = *cmd_list->get_private_data<command_state>();
	if ((stages & pipeline_stage::vertex_shader) != 0)
		state.vs_pipeline = pipeline;
	if ((stages & pipeline_stage::pixel_shader) != 0)
		state.ps_pipeline = pipeline;
	if ((stages & pipeline_stage::input_assembler) != 0)
		state.il_pipeline = pipeline;
}
static void on_bind_index_buffer(command_list *cmd_list, resource buffer, uint64_t, uint32_t index_size)
{
	auto &state = *cmd_list->get_private_data<command_state>();
	state.index_buffer = buffer;
	state.index_size = index_size;
}
static void on_bind_vertex_buffers(command_list *cmd_list, uint32_t first, uint32_t count, const resource *buffers, const uint64_t *, const uint32_t *)
{
	auto &state = *cmd_list->get_private_data<command_state>();
	if (state.vertex_buffers.size() < first + count)
		state.vertex_buffers.resize(first + count);
	for (uint32_t i = 0; i < count; ++i)
		state.vertex_buffers[first + i] = buffers[i];
}
static void on_bind_render_targets_and_depth_stencil(command_list *cmd_list, uint32_t count, const resource_view *rtvs, resource_view)
{
	auto &state = *cmd_list->get_private_data<command_state>();
	state.render_target = count > 0 ? rtvs[0] : resource_view {};
	s_current_main_rtv = state.render_target;
}

// Tracks the current main render target view (used as the target for early effect rendering)
static bool on_begin_render_pass(command_list *, uint32_t count, const render_pass_render_target_desc *rts, const render_pass_depth_stencil_desc *, render_pass_flags)
{
	s_current_main_rtv = (count != 0) ? rts[0].view : resource_view {};
	return false;
}

static void on_init_effect_runtime(effect_runtime *runtime)
{
	s_main_runtime = runtime;
}
static void on_destroy_effect_runtime(effect_runtime *runtime)
{
	if (s_main_runtime == runtime)
		s_main_runtime = nullptr;
}

// --- draw call handling ---
// Blocked elements are NOT skipped: the game keeps drawing them normally.
// Instead, right before a blocked element is drawn, ReShade's effects are
// rendered into the current render target, so the element is drawn on top of
// the processed frame and keeps its original (game) appearance.
// This is the REST-style "render effects at a specific draw call" approach and
// works purely as an add-on without modifying ReShade itself.

static void render_effects_before_blocked_element(command_list *cmd_list)
{
	if (s_main_runtime == nullptr || s_effects_rendered_early || s_current_main_rtv == 0)
		return;

	s_effects_rendered_early = true;

	// Render all enabled effects into the current render target. Since the blocked
	// element has not been drawn yet, it is not part of the effect input, and it
	// will be drawn on top afterwards, keeping its original appearance.
	// ReShade itself saves/restores the command list state when not called from present.
	s_main_runtime->render_effects(cmd_list, s_current_main_rtv, s_current_main_rtv);
}

static bool on_draw(command_list *cmd_list, uint32_t vertex_count, uint32_t instance_count, uint32_t, uint32_t)
{
	auto &state = *cmd_list->get_private_data<command_state>();
	const uint64_t hash = hash_command_state(state);

	bool blocked;
	{
		const std::unique_lock<std::shared_mutex> lock(s_mutex);
		blocked = s_blocked.find(hash) != s_blocked.end();
		if (!blocked && s_curr_stats.size() < 8192)
		{
			draw_stats &stats = s_curr_stats[hash];
			stats.draw_count++;
			stats.vertex_count += static_cast<uint64_t>(vertex_count) * instance_count;
		}
	}

	if (blocked)
		render_effects_before_blocked_element(cmd_list);

	return false; // Never skip the game's own draw call
}
static bool on_draw_indexed(command_list *cmd_list, uint32_t index_count, uint32_t instance_count, uint32_t, int32_t, uint32_t)
{
	auto &state = *cmd_list->get_private_data<command_state>();
	const uint64_t hash = hash_command_state(state);

	bool blocked;
	{
		const std::unique_lock<std::shared_mutex> lock(s_mutex);
		blocked = s_blocked.find(hash) != s_blocked.end();
		if (!blocked && s_curr_stats.size() < 8192)
		{
			draw_stats &stats = s_curr_stats[hash];
			stats.draw_count++;
			stats.vertex_count += static_cast<uint64_t>(index_count) * instance_count;
		}
	}

	if (blocked)
		render_effects_before_blocked_element(cmd_list);

	return false; // Never skip the game's own draw call
}
static bool on_draw_or_dispatch_indirect(command_list *, indirect_command, resource, uint64_t, uint32_t, uint32_t)
{
	return false;
}

// Called every presented frame: stash the latest frame stats, and detect when the overlay was just opened
static void on_present(command_queue *, swapchain *, const rect *, const rect *, uint32_t, const rect *)
{
	s_effects_rendered_early = false; // Reset for the next frame

	const std::unique_lock<std::shared_mutex> lock(s_mutex);
	s_pending_stats.swap(s_curr_stats);
	s_curr_stats.clear();

	// The overlay callback runs after this present event, so if the overlay was not visible
	// on the previous frame, it is opening right now -> take a snapshot of the latest frame.
	if (!s_overlay_visible_last_frame)
		s_need_snapshot = true;
	s_overlay_visible_last_frame = false;
}

// --- persistence ---

static void save_blocked_hashes(const std::unordered_set<uint64_t> &blocked)
{
	std::string list;
	for (const uint64_t hash : blocked)
	{
		if (!list.empty())
			list += ',';
		char buf[24];
		std::snprintf(buf, sizeof(buf), "0x%llX", static_cast<unsigned long long>(hash));
		list += buf;
	}

	reshade::set_config_value(nullptr, "ELEMENT_BLOCKER", "BlockedHashes", list.c_str());
}

static void load_blocked_hashes()
{
	char list[8192] = "";
	size_t list_length = sizeof(list);
	if (!reshade::get_config_value(nullptr, "ELEMENT_BLOCKER", "BlockedHashes", list, &list_length))
		return;

	const std::unique_lock<std::shared_mutex> lock(s_mutex);
	s_blocked.clear();
	s_has_selection = false;
	s_selected_hash = 0;

	// Single-selection mode: only the first stored hash is restored as the selection
	const std::string value(list, list_length);
	for (size_t begin = 0, end; begin <= value.size(); begin = end + 1)
	{
		end = value.find(',', begin);
		if (end == std::string::npos)
			end = value.size();

		if (end > begin && !s_has_selection)
		{
			s_selected_hash = std::stoull(value.substr(begin, end - begin), nullptr, 16);
			s_blocked.insert(s_selected_hash);
			s_has_selection = true;
		}

		if (end == value.size())
			break;
	}
}

// --- overlay ---

static void draw_overlay(effect_runtime *)
{
	// The overlay is being drawn right now, so it is visible this frame
	s_overlay_visible_last_frame = true;

	// Snapshot the frame that was displayed the moment the overlay was opened
	if (s_need_snapshot)
	{
		const std::unique_lock<std::shared_mutex> lock(s_mutex);
		s_display_stats = s_pending_stats;
		s_need_snapshot = false;
	}

	ImGui::TextUnformatted("用上下方向键（↑/↓）移动光标，光标所在的元素立即被屏蔽。");
	ImGui::TextUnformatted("屏蔽 = 该元素仍由游戏渲染，但 ReShade 效果不再作用于它（效果提前渲染）。");
	ImGui::TextUnformatted("列表为打开本面板那一帧的元素；可点\"刷新列表\"重新截取。");

	// Build the sorted element list once per frame
	std::vector<std::pair<uint64_t, draw_stats>> items;
	{
		const std::shared_lock<std::shared_mutex> lock(s_mutex);
		items.assign(s_display_stats.begin(), s_display_stats.end());
	}
	std::sort(items.begin(), items.end(),
		[](const std::pair<uint64_t, draw_stats> &a, const std::pair<uint64_t, draw_stats> &b) {
			return a.second.draw_count > b.second.draw_count;
		});

	// Keyboard navigation: the highlighted element is the one that is blocked
	if (ImGui::IsKeyPressed(ImGuiKey_UpArrow) || ImGui::IsKeyPressed(ImGuiKey_DownArrow))
	{
		if (!items.empty())
		{
			int index = -1;
			{
				const std::shared_lock<std::shared_mutex> lock(s_mutex);
				if (s_has_selection)
					for (int i = 0; i < static_cast<int>(items.size()); ++i)
						if (items[i].first == s_selected_hash) { index = i; break; }
			}

			if (ImGui::IsKeyPressed(ImGuiKey_UpArrow))
				index = (index <= 0) ? static_cast<int>(items.size()) - 1 : index - 1;
			else
				index = (index < 0 || index >= static_cast<int>(items.size()) - 1) ? 0 : index + 1;

			const uint64_t new_hash = items[index].first;
			{
				const std::unique_lock<std::shared_mutex> lock(s_mutex);
				s_selected_hash = new_hash;
				s_has_selection = true;
				s_blocked.clear();
				s_blocked.insert(new_hash);
			}
			save_blocked_hashes({ new_hash });
		}
	}

	// Currently blocked element
	{
		uint64_t selected = 0;
		bool has_selection = false;
		{
			const std::shared_lock<std::shared_mutex> lock(s_mutex);
			selected = s_selected_hash;
			has_selection = s_has_selection;
		}

		char header[64];
		if (has_selection)
			std::snprintf(header, sizeof(header), "当前屏蔽  0x%016llX", static_cast<unsigned long long>(selected));
		else
			std::snprintf(header, sizeof(header), "当前屏蔽（无）");

		if (ImGui::CollapsingHeader(header, ImGuiTreeNodeFlags_DefaultOpen))
		{
			if (has_selection && ImGui::Button("解除屏蔽", ImVec2(-1, 0)))
			{
				{
					const std::unique_lock<std::shared_mutex> lock(s_mutex);
					s_blocked.clear();
					s_has_selection = false;
					s_selected_hash = 0;
				}
				save_blocked_hashes({});
			}
		}
	}

	ImGui::Spacing();
	ImGui::Separator();
	ImGui::Spacing();

	ImGui::TextUnformatted("元素列表（↑/↓ 选择并屏蔽）：");
	if (ImGui::Button("刷新列表", ImVec2(-1, 0)))
	{
		const std::unique_lock<std::shared_mutex> lock(s_mutex);
		s_display_stats = s_pending_stats;
	}
	if (ImGui::Button("清空统计", ImVec2(-1, 0)))
	{
		const std::unique_lock<std::shared_mutex> lock(s_mutex);
		s_display_stats.clear();
		s_pending_stats.clear();
		s_curr_stats.clear();
		s_need_snapshot = true;
	}
	ImGui::Spacing();

	if (ImGui::BeginChild("##elements", ImVec2(0, 0), ImGuiChildFlags_Borders, ImGuiWindowFlags_AlwaysVerticalScrollbar))
	{
		for (int i = 0; i < static_cast<int>(items.size()); ++i)
		{
			const auto &[hash, stats] = items[i];
			const bool selected = s_has_selection && hash == s_selected_hash;
			char label[128];
			std::snprintf(label, sizeof(label),
				"0x%016llX    绘制 %llu    顶点 %llu",
				static_cast<unsigned long long>(hash),
				static_cast<unsigned long long>(stats.draw_count),
				static_cast<unsigned long long>(stats.vertex_count));

			if (ImGui::Selectable(label, selected))
			{
				{
					const std::unique_lock<std::shared_mutex> lock(s_mutex);
					s_selected_hash = hash;
					s_has_selection = true;
					s_blocked.clear();
					s_blocked.insert(hash);
				}
				save_blocked_hashes({ hash });
			}
		}
	}
	ImGui::EndChild();
}

// --- registration ---

static void register_addon()
{
	reshade::register_overlay("Element Blocker", draw_overlay);

	reshade::register_event<reshade::addon_event::init_command_list>(on_init_command_list);
	reshade::register_event<reshade::addon_event::destroy_command_list>(on_destroy_command_list);
	reshade::register_event<reshade::addon_event::bind_pipeline>(on_bind_pipeline);
	reshade::register_event<reshade::addon_event::bind_index_buffer>(on_bind_index_buffer);
	reshade::register_event<reshade::addon_event::bind_vertex_buffers>(on_bind_vertex_buffers);
	reshade::register_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(on_bind_render_targets_and_depth_stencil);
	reshade::register_event<reshade::addon_event::begin_render_pass>(on_begin_render_pass);
	reshade::register_event<reshade::addon_event::init_effect_runtime>(on_init_effect_runtime);
	reshade::register_event<reshade::addon_event::destroy_effect_runtime>(on_destroy_effect_runtime);
	reshade::register_event<reshade::addon_event::draw>(on_draw);
	reshade::register_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
	reshade::register_event<reshade::addon_event::draw_or_dispatch_indirect>(on_draw_or_dispatch_indirect);
	reshade::register_event<reshade::addon_event::present>(on_present);
}
static void unregister_addon()
{
	reshade::unregister_overlay("Element Blocker", draw_overlay);

	reshade::unregister_event<reshade::addon_event::init_command_list>(on_init_command_list);
	reshade::unregister_event<reshade::addon_event::destroy_command_list>(on_destroy_command_list);
	reshade::unregister_event<reshade::addon_event::bind_pipeline>(on_bind_pipeline);
	reshade::unregister_event<reshade::addon_event::bind_index_buffer>(on_bind_index_buffer);
	reshade::unregister_event<reshade::addon_event::bind_vertex_buffers>(on_bind_vertex_buffers);
	reshade::unregister_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(on_bind_render_targets_and_depth_stencil);
	reshade::unregister_event<reshade::addon_event::begin_render_pass>(on_begin_render_pass);
	reshade::unregister_event<reshade::addon_event::init_effect_runtime>(on_init_effect_runtime);
	reshade::unregister_event<reshade::addon_event::destroy_effect_runtime>(on_destroy_effect_runtime);
	reshade::unregister_event<reshade::addon_event::draw>(on_draw);
	reshade::unregister_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
	reshade::unregister_event<reshade::addon_event::draw_or_dispatch_indirect>(on_draw_or_dispatch_indirect);
	reshade::unregister_event<reshade::addon_event::present>(on_present);
}

extern "C" __declspec(dllexport) const char *NAME = "Element Blocker";
extern "C" __declspec(dllexport) const char *DESCRIPTION = "列出当前画面各元素（绘制调用）的哈希，用上下方向键选择后屏蔽对应元素的渲染。";

BOOL APIENTRY DllMain(HMODULE hModule, DWORD fdwReason, LPVOID)
{
	switch (fdwReason)
	{
	case DLL_PROCESS_ATTACH:
		if (!reshade::register_addon(hModule))
			return FALSE;
		load_blocked_hashes();
		register_addon();
		break;
	case DLL_PROCESS_DETACH:
		unregister_addon();
		reshade::unregister_addon(hModule);
		break;
	}
	return TRUE;
}
