# ReShade MCP tool map

All tools execute on the active ReShade render thread. A call can time out if the target stops presenting or is shutting down.

## Core runtime tools

| Tool | Purpose | Key arguments |
|---|---|---|
| `reshade_get_status` | Read target, config, API, dimensions, effect and MCP state. | None |
| `reshade_list_techniques` | List loaded techniques. | Optional `effect` |
| `reshade_set_technique` | Enable or disable one technique. | `technique`, `enabled`, optional `effect` |
| `reshade_set_effects_enabled` | Enable or disable all effects. | `enabled` |
| `reshade_list_uniform_variables` | List editable uniforms and annotations. | Optional `effect` |
| `reshade_get_uniform_variable` | Read one uniform. | `variable`, optional `effect`, `array_index` |
| `reshade_set_uniform_variable` | Write one uniform. | `variable`, `values`, optional `effect`, `value_type`, `array_index` |
| `reshade_reset_uniform_variable` | Reset a uniform to its default. | `variable`, optional `effect` |
| `reshade_get_config` | Read runtime or global INI values. | Optional `scope`, `section`, `key` |
| `reshade_set_config` | Save and reload one runtime or global INI value. | `section`, `key`, `value`, optional `scope` |
| `reshade_get_preset` | Read the active preset path. | None |
| `reshade_list_presets` | List INI files in the ReShade `Presets` folder. | None |
| `reshade_set_preset` | Switch to a preset by path or name. | `path` |
| `reshade_save_preset` | Save the active preset. | None |
| `reshade_open_overlay` | Open or close the ReShade overlay. | `open` |
| `reshade_reload_effects` | Reload effects and optionally clear cache. | Optional `clear_cache` |
| `reshade_take_screenshot` | Request a ReShade screenshot. | Optional `postfix` |
| `reshade_set_preprocessor` | Set a global or per-effect preprocessor definition. | `name`, `value`, optional `effect` |

### Uniform values

`values` is a non-empty array. Boolean uniforms accept booleans or numbers. `value_type` can be `auto`, `bool`, `int`, `uint` or `float`; `auto` uses the runtime type.

### INI scopes

The default `scope` is `runtime`. Use `global` only for default settings outside the active runtime INI. A JSON `null` value removes the key.

## REST observation tools

| Tool | Purpose | Key arguments |
|---|---|---|
| `rest_get_status` | Read REST paths, edit state, capture options, keybindings and shader counts. | None |
| `rest_list_groups` | Return every group with full settings and hashes. | None |
| `rest_get_group` | Read one group. | `group_id` or `group_name` |
| `rest_list_techniques` | List techniques known to REST. | None |
| `rest_list_shaders` | Read hashes by stage and source. | Optional `stage`, `source`, group reference |
| `rest_get_hunt_state` | Read hunting state, collected and marked hashes, and preview metadata. | None |
| `rest_list_rest_variables` | List ReShade variables available for constant mapping. | None |
| `rest_get_group_resources` | Read group resource/view handles, format, size and state. | `group_id` or `group_name` |
| `rest_get_constant_buffer` | Read captured constant-buffer bytes as hex. | group reference, optional `offset`, `length` |
| `rest_start_draw_analysis` | Collect bounded draw state for classification. | Optional `frames` |
| `rest_get_draw_stats` | Read shader draw statistics and classification. | Optional `stage`, `classification`, `min_confidence`, `limit` |

`rest_list_shaders` uses these values:

- `stage`: `pixel`, `vertex`, `compute` or `all`.
- `source`: `collected`, `marked`, `known` or `group`.
- `source="group"` requires a group reference.

## REST group tools

| Tool | Purpose | Key arguments |
|---|---|---|
| `rest_create_group` | Create a group. | Optional `name`, `toggle_key`, `active` |
| `rest_update_group` | Update group, render-target, technique, binding and preview settings. | group reference plus fields to change |
| `rest_delete_group` | Delete a group and release resources. | `group_id` or `group_name` |
| `rest_set_group_active` | Enable or disable a group. | group reference, `active` |
| `rest_set_group_techniques` | Set technique filtering. | group reference, optional `allow_all_techniques`, `technique_exceptions`, `preferred_techniques` |

Set `match_ui_draws=true` through `rest_update_group` for live back-buffer UI matching without shader hashes. This ignores hash matching for that group; use `allow_all_techniques=true` to route every enabled preset technique.
| `rest_set_group_constants` | Set constant extraction, SRV and variable mappings. | group reference plus constant fields |
| `rest_apply_texture_binding` | Rebuild texture bindings after setting changes. | `group_id` or `group_name` |
| `rest_create_ui_filter_group` | Create a group from classified UI pixel shaders. | Optional `name`, `min_confidence`, `max_hashes`, `strict_backbuffer`, `active` |

Important group fields:

- `toggle_key`: combined virtual-key code.
- `invocation_location`: `0` before draw, `1` after draw, `2` on render-target change.
- `match_swapchain_resolution`: `0` resolution, `1` aspect ratio, `2` extended aspect ratio, `3` none.
- `binding_srv_shader_stage` and `constant_shader_stage`: `0` pixel, `1` vertex, `2` compute.
- `constant_variables`: array of `{name, offset, use_previous_value}` objects.

## REST shader and hunt tools

| Tool | Purpose | Key arguments |
|---|---|---|
| `rest_set_group_shaders` | Mutate one stage hash set. | group reference, `stage`, `operation`, `hashes` |
| `rest_start_shader_hunt` | Begin collection and preview for a group. | `group_id` or `group_name` |
| `rest_stop_shader_hunt` | Commit or cancel the active hunt. | `accept`, optional matching group reference |
| `rest_select_shader` | Select a collected shader. | `stage`, `index` or `hash` |
| `rest_mark_shader` | Mark or unmark a shader. | `stage`, optional `hash`, `marked` |
| `rest_navigate_shader` | Navigate collected shaders. | `stage`, optional `direction`, `marked_only` |

`rest_set_group_shaders` operations:

- `add`: preserve the current set and add hashes.
- `remove`: preserve the current set and remove hashes.
- `replace`: replace the stage with exactly the supplied set. An empty array clears it.

## REST global and persistence tools

| Tool | Purpose | Key arguments |
|---|---|---|
| `rest_set_global` | Set resource shim, constant-copy method, descriptors, reload prevention, capture options, opacity, tab and keybindings. | Any supported global field |
| `rest_save` | Save all groups and general settings. | Optional `file` |
| `rest_load` | Replace current groups from an INI file. | Optional `file` |

Default REST files use `REST_<target>.ini` in the add-on directory. Explicit file names are resolved in that directory.

## Readback expectations

- Group mutations return the complete updated group.
- Hunt tools return PIXEL, VERTEX and COMPUTE state plus collection frames remaining.
- `rest_save` reports the requested file name; verify the file exists when persistence matters.
- `rest_load` returns REST status; call `rest_list_groups` and inspect the restored IDs, names and hashes.

## Draw-state classification

`rest_get_draw_stats` reports these key ratios for each observed shader:

- `backbuffer_ratio` and `offscreen_ratio`: where the draw writes.
- `depth_bound_ratio`, `depth_test_ratio`, `depth_write_ratio`: depth behavior.
- `blend_ratio`, `scissor_ratio`: output-merger and clipping behavior.
- `target_known_ratio`, `blend_state_known_ratio`, `depth_state_known_ratio`, `rasterizer_state_known_ratio`: confidence that the source state was actually captured.
- `average_vertices`, topology mask, viewport/scissor ranges and paired shader hashes.

Classifications are `ui_candidate`, `3d_candidate`, `mixed`, `uncertain` or `unknown`. Treat them as evidence-based candidates, not identity guarantees. For UI filtering, require completed collection and preferably confidence at or above `0.7` with sufficient state-known ratios.
