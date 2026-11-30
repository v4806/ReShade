# ReShade MCP setup

Use this reference only when the ReShade endpoint is unavailable or REST tools are missing.

## Checklist

1. ReShade must be a build that contains the MCP server.
2. The target application must be running and ReShade must have created an effect runtime.
3. ReShade settings must have **Enable MCP server** checked.
4. The configured port must match the Codex plugin URL, normally `19881`.
5. For REST tools, `ReshadeEffectShaderToggler.addon64` must be loaded from ReShade's add-on search path.

## Expected endpoint

```text
http://127.0.0.1:19881/mcp
```

The listener is loopback-only. It starts after the active ReShade runtime processes a frame.

## Runtime configuration

The active configuration is stored under:

```text
reshade_config\<target executable>.ini
```

Required section:

```ini
[MCP]
Enabled=1
Port=19881
```

Prefer changing this through the ReShade overlay or `reshade_set_config`. If editing the INI directly, restart the target after a port change.

## REST add-on

Place the 64-bit add-on in the folder configured by:

```ini
[ADDON]
AddonPath=.\Addons
```

With the default ReShade path contract this is the `Addons` folder next to the ReShade DLL. Verify ReShade's add-on list shows `Reshade Effect Shader Toggler`; then check that `rest_get_status` is available.

## Codex-side checks

The installed plugin defines a streamable HTTP MCP server named `reshade`:

```toml
[mcp_servers.reshade]
url = "http://127.0.0.1:19881/mcp"
startup_timeout_sec = 20
tool_timeout_sec = 45
```

After plugin installation or configuration changes, restart Codex so it reloads MCP servers and skills.

## Failure routing

- No endpoint: check that the target is rendering, ReShade MCP is enabled and the port is correct.
- Core tools work but REST tools are absent: ReShade is reachable, but the REST add-on failed to load.
- Status target is wrong: another ReShade target owns the configured port. Stop the wrong target or change ports deliberately; do not guess.
- Calls time out: the game may be paused, minimized or no longer presenting. Check runtime status before retrying.
