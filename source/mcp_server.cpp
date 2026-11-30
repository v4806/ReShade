/*
 * Copyright (C) 2026
 * SPDX-License-Identifier: BSD-3-Clause
 */

#if RESHADE_ADDON

#include "mcp_server.hpp"
#include "runtime.hpp"
#include "ini_file.hpp"
#include "dll_log.hpp"
#include "version.h"
#include <httplib.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using json = nlohmann::ordered_json;

extern bool resolve_path(std::filesystem::path &path, std::error_code &ec, const std::filesystem::path &base);

namespace
{
	constexpr const char *MCP_PROTOCOL_VERSION = "2025-06-18";
	constexpr size_t MAX_TOOL_RESULT_SIZE = 4 * 1024 * 1024;

	struct addon_tool
	{
		void *module = nullptr;
		std::string description;
		std::string input_schema;
		void *user_data = nullptr;
		reshade_mcp_tool_callback callback = nullptr;
	};

	struct pending_call
	{
		std::string name;
		json arguments;
		json result;
		bool done = false;
		std::mutex mutex;
		std::condition_variable condition;
	};

	template <typename F>
	std::string query_name(F &&query)
	{
		size_t size = 0;
		query(nullptr, &size);
		if (size == 0)
			return {};

		std::string value(size, '\0');
		query(value.data(), &size);
		value.resize(size);
		return value;
	}

	static std::string api_name(reshade::api::device_api api)
	{
		switch (api)
		{
		case reshade::api::device_api::d3d9: return "D3D9";
		case reshade::api::device_api::d3d10: return "D3D10";
		case reshade::api::device_api::d3d11: return "D3D11";
		case reshade::api::device_api::d3d12: return "D3D12";
		case reshade::api::device_api::opengl: return "OpenGL";
		case reshade::api::device_api::vulkan: return "Vulkan";
		default: return "Unknown";
		}
	}

	static std::string uniform_type_name(reshade::api::format format)
	{
		switch (format)
		{
		case reshade::api::format::r32_typeless:
			return "bool";
		case reshade::api::format::r16_sint:
		case reshade::api::format::r32_sint:
			return "int";
		case reshade::api::format::r16_uint:
		case reshade::api::format::r32_uint:
			return "uint";
		case reshade::api::format::r16_float:
		case reshade::api::format::r32_float:
			return "float";
		default:
			return "unknown";
		}
	}

	static std::string get_argument(const json &arguments, const char *name, const std::string &default_value = {})
	{
		const auto it = arguments.find(name);
		if (it == arguments.end() || it->is_null())
			return default_value;
		if (it->is_string())
			return it->get<std::string>();
		return it->dump();
	}

	static bool get_bool_argument(const json &arguments, const char *name, bool default_value = false)
	{
		const auto it = arguments.find(name);
		return it != arguments.end() && it->is_boolean() ? it->get<bool>() : default_value;
	}

	static uint32_t get_uint_argument(const json &arguments, const char *name, uint32_t default_value = 0)
	{
		const auto it = arguments.find(name);
		if (it == arguments.end())
			return default_value;
		if (it->is_number_unsigned())
			return it->get<uint32_t>();
		if (it->is_number_integer())
			return static_cast<uint32_t>(it->get<int64_t>());
		return default_value;
	}

	static json text_result(const json &value, bool is_error = false)
	{
		return json {
			{ "content", json::array({ json {
				{ "type", "text" },
				{ "text", value.is_string() ? value.get<std::string>() : value.dump(2) }
			} }) },
			{ "isError", is_error }
		};
	}

	static json object_schema(json properties, json required = json::array())
	{
		return json {
			{ "type", "object" },
			{ "properties", std::move(properties) },
			{ "required", std::move(required) },
			{ "additionalProperties", false }
		};
	}

	static json string_property(const char *description)
	{
		return json { { "type", "string" }, { "description", description } };
	}

	static json boolean_property(const char *description)
	{
		return json { { "type", "boolean" }, { "description", description } };
	}

	static json uint_property(const char *description)
	{
		return json { { "type", "integer" }, { "minimum", 0 }, { "description", description } };
	}

	static void append_tool(json &tools, const char *name, const char *description, json input_schema)
	{
		tools.push_back(json {
			{ "name", name },
			{ "description", description },
			{ "inputSchema", std::move(input_schema) }
		});
	}

	static json core_tools()
	{
		json tools = json::array();

		append_tool(tools, "reshade_get_status",
			"Read the active ReShade runtime status, graphics API, paths and MCP endpoint.",
			object_schema(json::object()));

		append_tool(tools, "reshade_list_techniques",
			"List ReShade techniques, their effect file and enabled state.",
			object_schema(json {
				{ "effect", string_property("Optional effect file name filter.") }
			}));

		append_tool(tools, "reshade_set_technique",
			"Enable or disable one ReShade technique.",
			object_schema(json {
				{ "effect", string_property("Optional effect file name. Omit it to search all loaded effects.") },
				{ "technique", string_property("Technique name.") },
				{ "enabled", boolean_property("Whether the technique is enabled.") }
			}, json::array({ "technique", "enabled" })));

		append_tool(tools, "reshade_set_effects_enabled",
			"Enable or disable all ReShade effects for the active runtime.",
			object_schema(json {
				{ "enabled", boolean_property("Whether effects are enabled.") }
			}, json::array({ "enabled" })));

		append_tool(tools, "reshade_list_uniform_variables",
			"List editable ReShade effect uniforms and their types.",
			object_schema(json {
				{ "effect", string_property("Optional effect file name filter.") }
			}));

		append_tool(tools, "reshade_get_uniform_variable",
			"Read the current values of one ReShade effect uniform.",
			object_schema(json {
				{ "effect", string_property("Optional effect file name. Omit it to search all loaded effects.") },
				{ "variable", string_property("Uniform variable name.") },
				{ "array_index", uint_property("Optional array element index.") }
			}, json::array({ "variable" })));

		append_tool(tools, "reshade_set_uniform_variable",
			"Set one ReShade effect uniform value.",
			object_schema(json {
				{ "effect", string_property("Optional effect file name. Omit it to search all loaded effects.") },
				{ "variable", string_property("Uniform variable name.") },
				{ "values", json { { "type", "array" }, { "items", json { { "type", json::array({ "number", "boolean" }) } } } } },
				{ "value_type", json { { "type", "string" }, { "enum", json::array({ "auto", "bool", "int", "uint", "float" }) } } },
				{ "array_index", uint_property("Optional array element index.") }
			}, json::array({ "variable", "values" })));

		append_tool(tools, "reshade_reset_uniform_variable",
			"Reset one ReShade effect uniform to its default value.",
			object_schema(json {
				{ "effect", string_property("Optional effect file name. Omit it to search all loaded effects.") },
				{ "variable", string_property("Uniform variable name.") }
			}, json::array({ "variable" })));

		append_tool(tools, "reshade_get_config",
			"Read ReShade INI configuration. Omitting section returns all sections.",
			object_schema(json {
				{ "scope", json { { "type", "string" }, { "enum", json::array({ "runtime", "global" }) } } },
				{ "section", string_property("Optional INI section.") },
				{ "key", string_property("Optional INI key. Omitting it returns the whole section.") }
			}));

		append_tool(tools, "reshade_set_config",
			"Set or remove a ReShade INI value and reload the active runtime configuration.",
			object_schema(json {
				{ "scope", json { { "type", "string" }, { "enum", json::array({ "runtime", "global" }) } } },
				{ "section", string_property("INI section.") },
				{ "key", string_property("INI key.") },
				{ "value", json { { "description", "String, number, boolean, array of values, or null to remove." } } }
			}, json::array({ "section", "key", "value" })));

		append_tool(tools, "reshade_get_preset",
			"Read the active preset path.",
			object_schema(json::object()));

		append_tool(tools, "reshade_list_presets",
			"List INI preset files in the ReShade Presets folder.",
			object_schema(json::object()));

		append_tool(tools, "reshade_set_preset",
			"Load a ReShade preset by absolute path or by name in the Presets folder.",
			object_schema(json {
				{ "path", string_property("Absolute path or preset file name.") }
			}, json::array({ "path" })));

		append_tool(tools, "reshade_save_preset",
			"Save the active ReShade preset.",
			object_schema(json::object()));

		append_tool(tools, "reshade_open_overlay",
			"Open or close the ReShade in-game overlay.",
			object_schema(json {
				{ "open", boolean_property("Whether to open the overlay.") }
			}, json::array({ "open" })));

		append_tool(tools, "reshade_reload_effects",
			"Reload all effects, optionally clearing the effect cache first.",
			object_schema(json {
				{ "clear_cache", boolean_property("Clear the effect cache before reloading.") }
			}));

		append_tool(tools, "reshade_take_screenshot",
			"Request a ReShade screenshot.",
			object_schema(json {
				{ "postfix", string_property("Optional screenshot postfix.") }
			}));

		append_tool(tools, "reshade_set_preprocessor",
			"Set a global or per-effect ReShade preprocessor definition.",
			object_schema(json {
				{ "name", string_property("Preprocessor definition name.") },
				{ "value", string_property("Preprocessor definition value.") },
				{ "effect", string_property("Optional effect file name for an effect-specific definition.") }
			}, json::array({ "name", "value" })));

		return tools;
	}

	static json config_to_json(const reshade::ini_file &config, const std::string &section, const std::string &key)
	{
		json result = json::object();
		std::vector<std::string> section_names;
		section_names.reserve(config.sections().size());

		for (const auto &[section_name, values] : config.sections())
		{
			if (section.empty() || section_name == section)
				section_names.push_back(section_name);
		}
		std::sort(section_names.begin(), section_names.end());

		for (const std::string &section_name : section_names)
		{
			const auto section_it = config.sections().find(section_name);
			json section_object = json::object();
			std::vector<std::string> key_names;
			key_names.reserve(section_it->second.size());

			for (const auto &[key_name, values] : section_it->second)
			{
				if (key.empty() || key_name == key)
					key_names.push_back(key_name);
			}
			std::sort(key_names.begin(), key_names.end());

			for (const std::string &key_name : key_names)
				section_object[key_name] = section_it->second.at(key_name);

			if (!section_object.empty())
				result[section_name] = std::move(section_object);
		}

		return result;
	}

	static json get_uniform_metadata(reshade::runtime *runtime, reshade::api::effect_uniform_variable variable)
	{
		reshade::api::format base_type = reshade::api::format::unknown;
		uint32_t rows = 0, columns = 0, array_length = 0;
		runtime->get_uniform_variable_type(variable, &base_type, &rows, &columns, &array_length);

		const std::string effect_name = query_name([runtime, variable](char *value, size_t *size) {
			runtime->get_uniform_variable_effect_name(variable, value, size);
		});
		const std::string variable_name = query_name([runtime, variable](char *value, size_t *size) {
			runtime->get_uniform_variable_name(variable, value, size);
		});

		json metadata {
			{ "effect", effect_name },
			{ "variable", variable_name },
			{ "type", uniform_type_name(base_type) },
			{ "rows", rows },
			{ "columns", columns },
			{ "array_length", array_length }
		};

		char label[256] = "";
		size_t label_size = sizeof(label);
		if (runtime->get_annotation_string_from_uniform_variable(variable, "ui_label", label, &label_size))
			metadata["label"] = label;

		label_size = sizeof(label);
		if (runtime->get_annotation_string_from_uniform_variable(variable, "ui_type", label, &label_size))
			metadata["ui_type"] = label;

		float annotation[4] = {};
		if (runtime->get_annotation_float_from_uniform_variable(variable, "ui_min", annotation, 4))
			metadata["ui_min"] = annotation[0];
		if (runtime->get_annotation_float_from_uniform_variable(variable, "ui_max", annotation, 4))
			metadata["ui_max"] = annotation[0];
		if (runtime->get_annotation_float_from_uniform_variable(variable, "ui_step", annotation, 4))
			metadata["ui_step"] = annotation[0];

		return metadata;
	}

	static json read_uniform_values(reshade::runtime *runtime, reshade::api::effect_uniform_variable variable, uint32_t array_index)
	{
		reshade::api::format base_type = reshade::api::format::unknown;
		uint32_t rows = 0, columns = 0, array_length = 0;
		runtime->get_uniform_variable_type(variable, &base_type, &rows, &columns, &array_length);

		const size_t count = std::max<size_t>(1, static_cast<size_t>(rows) * columns);
		json values = json::array();

		switch (base_type)
		{
		case reshade::api::format::r32_typeless:
			{
				std::unique_ptr<bool[]> data(new bool[count]);
				runtime->get_uniform_value_bool(variable, data.get(), count, array_index);
				for (size_t i = 0; i < count; ++i)
					values.push_back(data[i]);
			}
			break;
		case reshade::api::format::r16_sint:
		case reshade::api::format::r32_sint:
			{
				std::vector<int32_t> data(count);
				runtime->get_uniform_value_int(variable, data.data(), count, array_index);
				for (const int32_t value : data)
					values.push_back(value);
			}
			break;
		case reshade::api::format::r16_uint:
		case reshade::api::format::r32_uint:
			{
				std::vector<uint32_t> data(count);
				runtime->get_uniform_value_uint(variable, data.data(), count, array_index);
				for (const uint32_t value : data)
					values.push_back(value);
			}
			break;
		case reshade::api::format::r16_float:
		case reshade::api::format::r32_float:
			{
				std::vector<float> data(count);
				runtime->get_uniform_value_float(variable, data.data(), count, array_index);
				for (const float value : data)
					values.push_back(value);
			}
			break;
		default:
			break;
		}

		return values;
	}

	static json execute_core_tool(reshade::runtime *runtime, const std::string &name, const json &arguments)
	{
		if (runtime == nullptr)
			return json { { "error", "No active ReShade runtime is available." } };

		if (name == "reshade_get_status")
		{
			uint32_t width = 0, height = 0;
			runtime->get_screenshot_width_and_height(&width, &height);

			return json {
				{ "target", g_target_executable_path.u8string() },
				{ "config", runtime->get_config_path().u8string() },
				{ "api", api_name(runtime->get_device()->get_api()) },
				{ "width", width },
				{ "height", height },
				{ "effects_enabled", runtime->get_effects_state() },
				{ "effects_loading", runtime->is_loading() },
				{ "overlay_open", runtime->is_overlay_open() },
				{ "mcp", json {
					{ "enabled", runtime->is_mcp_enabled() },
					{ "endpoint", "http://127.0.0.1:" + std::to_string(runtime->get_mcp_port()) + "/mcp" }
				} }
			};
		}

		if (name == "reshade_list_techniques")
		{
			const std::string effect_filter = get_argument(arguments, "effect");
			json result = json::array();

			struct technique_context
			{
				const std::string &effect_filter;
				json &result;
			} context { effect_filter, result };

			runtime->enumerate_techniques(nullptr, [](reshade::api::effect_runtime *active_runtime, reshade::api::effect_technique technique, void *user_data) {
				auto &context = *static_cast<technique_context *>(user_data);
				const std::string effect_name = query_name([active_runtime, technique](char *value, size_t *size) {
					active_runtime->get_technique_effect_name(technique, value, size);
				});
				if (!context.effect_filter.empty() && effect_name != context.effect_filter)
					return;

				const std::string technique_name = query_name([active_runtime, technique](char *value, size_t *size) {
					active_runtime->get_technique_name(technique, value, size);
				});
				context.result.push_back(json {
					{ "effect", effect_name },
					{ "technique", technique_name },
					{ "enabled", active_runtime->get_technique_state(technique) }
				});
			}, &context);

			return result;
		}

		if (name == "reshade_set_technique")
		{
			const std::string effect_name = get_argument(arguments, "effect");
			const std::string technique_name = get_argument(arguments, "technique");
			const auto technique = runtime->find_technique(
				effect_name.empty() ? nullptr : effect_name.c_str(), technique_name.c_str());
			if (technique == 0)
				return json { { "error", "Technique was not found." } };

			runtime->set_technique_state(technique, get_bool_argument(arguments, "enabled"));
			return json {
				{ "effect", query_name([runtime, technique](char *value, size_t *size) {
					runtime->get_technique_effect_name(technique, value, size);
				}) },
				{ "technique", technique_name },
				{ "enabled", runtime->get_technique_state(technique) }
			};
		}

		if (name == "reshade_set_effects_enabled")
		{
			runtime->set_effects_state(get_bool_argument(arguments, "enabled"));
			return json { { "enabled", runtime->get_effects_state() } };
		}

		if (name == "reshade_list_uniform_variables")
		{
			const std::string effect_filter = get_argument(arguments, "effect");
			json result = json::array();

			struct uniform_context
			{
				reshade::runtime *runtime;
				const std::string &effect_filter;
				json &result;
			} context { runtime, effect_filter, result };

			runtime->enumerate_uniform_variables(nullptr, [](reshade::api::effect_runtime *, reshade::api::effect_uniform_variable variable, void *user_data) {
				auto &context = *static_cast<uniform_context *>(user_data);
				json metadata = get_uniform_metadata(context.runtime, variable);
				if (context.effect_filter.empty() || metadata["effect"].get<std::string>() == context.effect_filter)
					context.result.push_back(std::move(metadata));
			}, &context);
			return result;
		}

		if (name == "reshade_get_uniform_variable" || name == "reshade_reset_uniform_variable")
		{
			const std::string effect_name = get_argument(arguments, "effect");
			const std::string variable_name = get_argument(arguments, "variable");
			const auto variable = runtime->find_uniform_variable(
				effect_name.empty() ? nullptr : effect_name.c_str(), variable_name.c_str());
			if (variable == 0)
				return json { { "error", "Uniform variable was not found." } };

			if (name == "reshade_reset_uniform_variable")
			{
				runtime->reset_uniform_value(variable);
				return json {
					{ "effect", query_name([runtime, variable](char *value, size_t *size) {
						runtime->get_uniform_variable_effect_name(variable, value, size);
					}) },
					{ "variable", variable_name },
					{ "reset", true }
				};
			}

			json metadata = get_uniform_metadata(runtime, variable);
			metadata["array_index"] = get_uint_argument(arguments, "array_index", 0);
			metadata["values"] = read_uniform_values(runtime, variable, metadata["array_index"].get<uint32_t>());
			return metadata;
		}

		if (name == "reshade_set_uniform_variable")
		{
			const std::string effect_name = get_argument(arguments, "effect");
			const std::string variable_name = get_argument(arguments, "variable");
			const auto variable = runtime->find_uniform_variable(
				effect_name.empty() ? nullptr : effect_name.c_str(), variable_name.c_str());
			if (variable == 0)
				return json { { "error", "Uniform variable was not found." } };

			const auto values_it = arguments.find("values");
			if (values_it == arguments.end() || !values_it->is_array() || values_it->empty())
				return json { { "error", "The values argument must be a non-empty array." } };

			std::string value_type = get_argument(arguments, "value_type", "auto");
			if (value_type == "auto")
			{
				reshade::api::format base_type = reshade::api::format::unknown;
				runtime->get_uniform_variable_type(variable, &base_type, nullptr, nullptr, nullptr);
				value_type = uniform_type_name(base_type);
			}

			const size_t count = values_it->size();
			const uint32_t array_index = get_uint_argument(arguments, "array_index", 0);

			if (value_type == "bool")
			{
				std::unique_ptr<bool[]> data(new bool[count]);
				for (size_t i = 0; i < count; ++i)
					data[i] = (*values_it)[i].is_boolean() ? (*values_it)[i].get<bool>() : static_cast<bool>((*values_it)[i].get<double>());
				runtime->set_uniform_value_bool(variable, data.get(), count, array_index);
			}
			else if (value_type == "int")
			{
				std::vector<int32_t> data(count);
				for (size_t i = 0; i < count; ++i)
					data[i] = (*values_it)[i].get<int32_t>();
				runtime->set_uniform_value_int(variable, data.data(), count, array_index);
			}
			else if (value_type == "uint")
			{
				std::vector<uint32_t> data(count);
				for (size_t i = 0; i < count; ++i)
					data[i] = (*values_it)[i].get<uint32_t>();
				runtime->set_uniform_value_uint(variable, data.data(), count, array_index);
			}
			else
			{
				std::vector<float> data(count);
				for (size_t i = 0; i < count; ++i)
					data[i] = (*values_it)[i].get<float>();
				runtime->set_uniform_value_float(variable, data.data(), count, array_index);
			}

			json result = get_uniform_metadata(runtime, variable);
			result["array_index"] = array_index;
			result["values"] = read_uniform_values(runtime, variable, array_index);
			return result;
		}

		if (name == "reshade_get_config" || name == "reshade_set_config")
		{
			const std::string scope = get_argument(arguments, "scope", "runtime");
			reshade::ini_file &config = scope == "global"
				? reshade::global_config()
				: reshade::ini_file::load_cache(runtime->get_config_path());

			if (name == "reshade_get_config")
			{
				return config_to_json(config, get_argument(arguments, "section"), get_argument(arguments, "key"));
			}

			const std::string section = get_argument(arguments, "section");
			const std::string key = get_argument(arguments, "key");
			if (section.empty() || key.empty())
				return json { { "error", "section and key are required." } };

			const auto value_it = arguments.find("value");
			if (value_it == arguments.end() || value_it->is_null())
			{
				config.remove_key(section, key);
			}
			else
			{
				std::vector<std::string> values;
				if (value_it->is_array())
				{
					for (const auto &value : *value_it)
						values.push_back(value.is_string() ? value.get<std::string>() : value.dump());
				}
				else
				{
					values.push_back(value_it->is_string() ? value_it->get<std::string>() : value_it->dump());
				}

				config.set(section, key, values);
			}

			config.save();
			runtime->load_config();
			return json {
				{ "scope", scope },
				{ "section", section },
				{ "key", key },
				{ "saved", true }
			};
		}

		if (name == "reshade_get_preset")
		{
			return json {
				{ "path", query_name([runtime](char *value, size_t *size) {
					runtime->get_current_preset_path(value, size);
				}) }
			};
		}

		if (name == "reshade_list_presets")
		{
			json result = json::array();
			std::error_code ec;
			const std::filesystem::path preset_directory = g_reshade_dll_path.parent_path() / L"Presets";
			for (const auto &entry : std::filesystem::directory_iterator(
				preset_directory, std::filesystem::directory_options::skip_permission_denied, ec))
			{
				if (entry.is_regular_file(ec) && entry.path().extension() == L".ini")
					result.push_back(entry.path().u8string());
			}
			std::sort(result.begin(), result.end());
			return result;
		}

		if (name == "reshade_set_preset")
		{
			std::filesystem::path path = std::filesystem::u8path(get_argument(arguments, "path"));
			std::error_code ec;
			if (path.is_relative())
				path = g_reshade_dll_path.parent_path() / L"Presets" / path;
			resolve_path(path, ec, g_reshade_base_path);
			runtime->set_current_preset_path(path.u8string().c_str());
			return json { { "path", path.u8string() } };
		}

		if (name == "reshade_save_preset")
		{
			runtime->save_current_preset();
			return json { { "saved", true } };
		}

		if (name == "reshade_open_overlay")
		{
			const bool open = get_bool_argument(arguments, "open");
			return json { { "opened", runtime->open_overlay(open, reshade::api::input_source::none) }, { "open", open } };
		}

		if (name == "reshade_reload_effects")
		{
			if (get_bool_argument(arguments, "clear_cache"))
				runtime->clear_cached_effects();
			runtime->reload_all_effects();
			return json { { "reloading", true } };
		}

		if (name == "reshade_take_screenshot")
		{
			const std::string postfix = get_argument(arguments, "postfix");
			runtime->save_screenshot(postfix.empty() ? nullptr : postfix.c_str());
			return json { { "requested", true }, { "postfix", postfix } };
		}

		if (name == "reshade_set_preprocessor")
		{
			const std::string definition_name = get_argument(arguments, "name");
			const std::string definition_value = get_argument(arguments, "value");
			const std::string effect_name = get_argument(arguments, "effect");
			if (definition_name.empty())
				return json { { "error", "name is required." } };

			if (effect_name.empty())
				runtime->set_preprocessor_definition(definition_name.c_str(), definition_value.c_str());
			else
				runtime->set_preprocessor_definition_for_effect(effect_name.c_str(), definition_name.c_str(), definition_value.c_str());

			return json { { "name", definition_name }, { "value", definition_value }, { "effect", effect_name } };
		}

		return json { { "error", "Unknown ReShade MCP tool." } };
	}

	class server
	{
	public:
		bool register_tool(void *module, const reshade_mcp_tool_desc *tool, reshade_mcp_tool_callback callback)
		{
			if (module == nullptr || tool == nullptr || tool->name == nullptr || *tool->name == '\0' || callback == nullptr)
				return false;

			const std::unique_lock<std::shared_mutex> lock(_tools_mutex);
			if (_addon_tools.find(tool->name) != _addon_tools.end())
				return false;

			_addon_tools.emplace(tool->name, addon_tool {
				module,
				tool->description != nullptr ? tool->description : "",
				tool->input_schema != nullptr ? tool->input_schema : "{\"type\":\"object\"}",
				tool->user_data,
				callback
			});
			return true;
		}

		void unregister_tools(void *module)
		{
			if (module == nullptr)
				return;

			const std::unique_lock<std::shared_mutex> lock(_tools_mutex);
			for (auto it = _addon_tools.begin(); it != _addon_tools.end();)
			{
				if (it->second.module == module)
					it = _addon_tools.erase(it);
				else
					++it;
			}
		}

		void process(reshade::runtime *runtime)
		{
			_runtime = runtime;
			update_server_state(runtime);
			process_pending_calls(runtime);
		}

		void shutdown()
		{
			{
				const std::unique_lock<std::mutex> lock(_pending_mutex);
				_shutting_down = true;
				for (const auto &call : _pending_calls)
				{
					const std::unique_lock<std::mutex> call_lock(call->mutex);
					if (!call->done)
					{
						call->result = json { { "error", "ReShade is shutting down." } };
						call->done = true;
						call->condition.notify_one();
					}
				}
				_pending_calls.clear();
			}
			stop_server();
		}

	private:
		void update_server_state(reshade::runtime *runtime)
		{
			if (runtime == nullptr)
			{
				stop_server();
				return;
			}

			const bool should_run = runtime->is_mcp_enabled();
			const uint16_t requested_port = static_cast<uint16_t>(runtime->get_mcp_port());

			if (_running && (!should_run || requested_port != _port))
				stop_server();
			if (should_run && !_running)
				start_server(requested_port);
		}

		void start_server(uint16_t port)
		{
			_server = std::make_unique<httplib::Server>();
			_server->new_task_queue = [] { return new httplib::ThreadPool(4); };

			_server->Post("/mcp", [this](const httplib::Request &request, httplib::Response &response) {
				response.set_header("MCP-Protocol-Version", MCP_PROTOCOL_VERSION);
				response.set_header("Cache-Control", "no-store");

				const json document = json::parse(request.body, nullptr, false);
				if (document.is_discarded())
				{
					response.set_content(json_rpc_error(nullptr, -32700, "Parse error").dump(), "application/json");
					return;
				}

				if (document.is_array())
				{
					json responses = json::array();
					for (const auto &item : document)
					{
						if (json result; process_rpc(item, result) && !result.is_null())
							responses.push_back(std::move(result));
					}
					if (responses.empty())
					{
						response.status = 202;
						return;
					}
					response.set_content(responses.dump(), "application/json");
					return;
				}

				json result;
				if (!process_rpc(document, result) || result.is_null())
				{
					response.status = 202;
					return;
				}
				response.set_content(result.dump(), "application/json");
			});

			_server->Get("/mcp", [](const httplib::Request &, httplib::Response &response) {
				response.status = 405;
				response.set_header("Allow", "POST, DELETE, OPTIONS");
			});
			_server->Delete("/mcp", [](const httplib::Request &, httplib::Response &response) {
				response.status = 204;
			});
			_server->Options("/mcp", [](const httplib::Request &, httplib::Response &response) {
				response.status = 204;
				response.set_header("Allow", "POST, DELETE, OPTIONS");
			});

			if (!_server->bind_to_port("127.0.0.1", port))
			{
				reshade::log::message(reshade::log::level::error, "Failed to bind ReShade MCP server to 127.0.0.1:%u.", port);
				_server.reset();
				return;
			}

			_port = port;
			_running = true;
			_server_thread = std::thread([this]() {
				_server->listen_after_bind();
				_running = false;
			});

			reshade::log::message(reshade::log::level::info, "ReShade MCP server listening at http://127.0.0.1:%u/mcp.", port);
		}

		void stop_server()
		{
			if (!_running && !_server_thread.joinable())
				return;

			if (_server != nullptr)
				_server->stop();
			if (_server_thread.joinable())
				_server_thread.join();
			_server.reset();
			_running = false;
			_port = 0;
		}

		bool process_rpc(const json &request, json &response)
		{
			if (!request.is_object())
			{
				response = json_rpc_error(nullptr, -32600, "Invalid Request");
				return true;
			}

			const auto id_it = request.find("id");
			const json id = id_it != request.end() ? *id_it : json(nullptr);
			const std::string method = get_argument(request, "method");
			const bool notification = id.is_null();

			if (method == "initialize")
			{
				response = json_rpc_result(id, json {
					{ "protocolVersion", MCP_PROTOCOL_VERSION },
					{ "capabilities", json { { "tools", json { { "listChanged", false } } } } },
					{ "serverInfo", json {
						{ "name", "reshade" },
						{ "version", VERSION_STRING_PRODUCT }
					} },
					{ "instructions", "Control the active ReShade runtime and registered add-ons. Tool calls are executed on the render thread." }
				});
				return true;
			}

			if (method == "notifications/initialized" || method == "notifications/cancelled")
			{
				response = nullptr;
				return true;
			}

			if (method == "ping")
			{
				response = notification ? json(nullptr) : json_rpc_result(id, json::object());
				return true;
			}

			if (method == "tools/list")
			{
				response = notification ? json(nullptr) : json_rpc_result(id, json { { "tools", list_tools() } });
				return true;
			}

			if (method == "tools/call")
			{
				const auto params_it = request.find("params");
				if (params_it == request.end() || !params_it->is_object())
				{
					response = json_rpc_error(id, -32602, "Invalid params");
					return true;
				}

				const std::string name = get_argument(*params_it, "name");
				const auto arguments_it = params_it->find("arguments");
				const json arguments = arguments_it != params_it->end() && arguments_it->is_object() ? *arguments_it : json::object();

				json tool_result = call_tool(name, arguments);
				response = notification ? json(nullptr) : json_rpc_result(id, std::move(tool_result));
				return true;
			}

			response = json_rpc_error(id, -32601, "Method not found");
			return true;
		}

		json list_tools()
		{
			json tools = core_tools();

			const std::shared_lock<std::shared_mutex> lock(_tools_mutex);
			for (const auto &[name, tool] : _addon_tools)
			{
				json schema = json::parse(tool.input_schema, nullptr, false);
				if (schema.is_discarded() || !schema.is_object())
					schema = object_schema(json::object());

				append_tool(tools, name.c_str(), tool.description.c_str(), std::move(schema));
			}

			return tools;
		}

		json call_tool(const std::string &name, const json &arguments)
		{
			if (_shutting_down)
				return text_result(json { { "error", "ReShade is shutting down." } }, true);

			const auto call = std::make_shared<pending_call>();
			call->name = name;
			call->arguments = arguments;

			{
				const std::unique_lock<std::mutex> lock(_pending_mutex);
				_pending_calls.push_back(call);
			}

			std::unique_lock<std::mutex> lock(call->mutex);
			if (!call->condition.wait_for(lock, std::chrono::seconds(30), [&call]() { return call->done; }))
				return text_result(json { { "error", "Timed out waiting for the ReShade render thread." } }, true);

			return std::move(call->result);
		}

		void process_pending_calls(reshade::runtime *runtime)
		{
			std::deque<std::shared_ptr<pending_call>> calls;
			{
				const std::unique_lock<std::mutex> lock(_pending_mutex);
				calls.swap(_pending_calls);
			}

			for (const auto &call : calls)
			{
				json payload;
				bool is_error = false;

				if (call->name.rfind("reshade_", 0) == 0)
				{
					payload = execute_core_tool(runtime, call->name, call->arguments);
					is_error = payload.contains("error");
				}
				else
				{
					addon_tool tool;
					bool found = false;
					{
						const std::shared_lock<std::shared_mutex> lock(_tools_mutex);
						if (const auto it = _addon_tools.find(call->name); it != _addon_tools.end())
						{
							tool = it->second;
							found = true;
						}
					}

					if (!found)
					{
						payload = json { { "error", "Unknown tool." } };
						is_error = true;
					}
					else
					{
						const std::string arguments_json = call->arguments.dump();
						std::vector<char> result(MAX_TOOL_RESULT_SIZE + 1, '\0');
						size_t actual_size = result.size();

						// Call once: mutation tools must not be executed during a separate size-query pass.
						const bool success = tool.callback(arguments_json.c_str(), tool.user_data, result.data(), &actual_size);
						is_error = !success || actual_size > MAX_TOOL_RESULT_SIZE;
						if (is_error)
						{
							payload = json { { "error", actual_size > MAX_TOOL_RESULT_SIZE
								? "Add-on tool result exceeded the size limit."
								: "Add-on tool failed to write its result." } };
						}
						else
						{
							result[std::min(actual_size, MAX_TOOL_RESULT_SIZE)] = '\0';
							const json parsed = json::parse(result.data(), nullptr, false);
							payload = parsed.is_discarded() ? json(result.data()) : parsed;
							is_error = payload.is_object() && payload.find("error") != payload.end();
						}
					}
				}

				const std::unique_lock<std::mutex> lock(call->mutex);
				call->result = text_result(payload, is_error);
				call->done = true;
				call->condition.notify_one();
			}
		}

		static json json_rpc_result(const json &id, json result)
		{
			return json { { "jsonrpc", "2.0" }, { "id", id }, { "result", std::move(result) } };
		}

		static json json_rpc_error(const json &id, int code, const char *message)
		{
			return json {
				{ "jsonrpc", "2.0" },
				{ "id", id },
				{ "error", json { { "code", code }, { "message", message } } }
			};
		}

		std::shared_mutex _tools_mutex;
		std::unordered_map<std::string, addon_tool> _addon_tools;
		std::mutex _pending_mutex;
		std::deque<std::shared_ptr<pending_call>> _pending_calls;
		std::atomic<bool> _shutting_down = false;
		reshade::runtime *_runtime = nullptr;

		std::unique_ptr<httplib::Server> _server;
		std::thread _server_thread;
		std::atomic<bool> _running = false;
		uint16_t _port = 0;
	};

	server &get_server()
	{
		static server instance;
		return instance;
	}
}

bool reshade::mcp::register_tool(void *module, const reshade_mcp_tool_desc *tool, reshade_mcp_tool_callback callback)
{
	return get_server().register_tool(module, tool, callback);
}

void reshade::mcp::unregister_tools(void *module)
{
	get_server().unregister_tools(module);
}

void reshade::mcp::process(reshade::runtime *runtime)
{
	get_server().process(runtime);
}

void reshade::mcp::shutdown()
{
	get_server().shutdown();
}

#endif
