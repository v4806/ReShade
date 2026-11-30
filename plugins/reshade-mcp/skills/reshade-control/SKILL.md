---
name: reshade-control
description: Control a running ReShade runtime and ReshadeEffectShaderToggler through the installed ReShade MCP tools, including configuration, effects, uniforms, toggle groups, shader hashes, shader hunting and REST persistence.
---

# ReShade Control

Use the `reshade_*` and `rest_*` MCP tools as the only runtime control channel. Never find, focus, inspect, capture or send input to a game window.

## Preflight

1. Call `reshade_get_status` and `rest_get_status`.
2. Match `target`, `config` and `base_path` to the user's intended application. If they do not match, stop and report which target is connected.
3. Confirm `mcp.enabled` is true and that `rest_*` tools are present. If the endpoint or REST tools are missing, read [references/setup.md](references/setup.md).

Read [references/tool-map.md](references/tool-map.md) when exact tool names, arguments or return fields are needed.

## Operating rules

- Read current state before changing it. Prefer stable `group_id`; use `group_name` only for lookup.
- Keep mutations within the user's request. Ask before deleting groups, replacing existing hash sets, loading a file over current groups, or changing unrelated global settings.
- Read every mutation result back. A successful RPC alone is not proof that the requested runtime state persisted.
- Treat `isError`, timeout and validation messages as authoritative. Do not retry a render-thread timeout blindly; first check runtime status and reconnect state.
- Use decimal integers or `0x` strings for shader hashes. Hashes must be nonzero 32-bit values.

## Runtime control

Use `reshade_get_config` before `reshade_set_config`. Configuration writes save the selected scope and reload active runtime settings. Use the runtime scope unless the user explicitly asks for a global default.

Use `reshade_list_techniques` and `reshade_set_technique` for technique state. Use `reshade_list_uniform_variables`, `reshade_get_uniform_variable` and `reshade_set_uniform_variable` for editable effect parameters. Resolve the effect name when multiple effects expose the same variable name.

Use presets and screenshots only when requested. `reshade_set_preset` switches presets; it does not merely inspect one.

## Toggle groups and hashes

For direct hash assignment:

1. Find the target with `rest_get_group` or create it with `rest_create_group`.
2. Inspect the existing stage hashes with `rest_list_shaders` using `source="group"`.
3. Use `rest_set_group_shaders` with `operation="add"` for the requested hashes.
4. Read the group back with `rest_get_group`.

Use `operation="replace"` only when the user asked to replace or clear the full stage set. Pixel, vertex and compute hashes are separate.

## Shader hunting

1. Start collection with `rest_start_shader_hunt`.
2. Poll `rest_get_hunt_state` at a modest pace while `collection_frames_remaining` is nonzero. Do not assume collection finished immediately.
3. Navigate or select shaders with `rest_navigate_shader`, `rest_select_shader` and `rest_mark_shader`.
4. Finish with `rest_stop_shader_hunt` and `accept=true` to commit marked hashes.
5. Verify the saved hashes with `rest_get_group`, then use `rest_save` if persistence was requested.

Cancel with `accept=false` only when the user wants to leave stored group hashes unchanged.

## UI and 3D classification

Do not infer whether a shader is UI from its hash alone. Start `rest_start_draw_analysis` for enough presenting frames to cover the current screen, then poll `rest_get_draw_stats`.

Use `classification="ui_candidate"`, inspect `confidence`, `reasons`, `backbuffer_ratio`, depth and blend state ratios, average vertex count and the corresponding `*_state_known_ratio`. Do not accept a classification when the required target or pipeline-state ratios are too low.

After a complete analysis, `rest_create_ui_filter_group` can create a group from classified UI candidates. It includes off-screen UI target passes and small-batch no-depth-write uncertain draws by default; set `strict_backbuffer=true` only when direct back-buffer UI is the requested conservative subset. Keep it inactive if the user asked only for identification; activate it only when the request is to apply the filter now. Save and read back the created group when persistence is requested.

## Persistence and advanced settings

`rest_load` replaces the current group set, so inspect the file and current groups first. Prefer an explicit `file` name in both `rest_save` and `rest_load`, then call `rest_list_groups` to verify the result.

After changing texture-binding fields, call `rest_apply_texture_binding`. Read captured constant data with `rest_get_constant_buffer`; reads are bounded to 256 KiB per call and can be continued with `offset`.
