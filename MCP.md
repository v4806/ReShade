# ReShade MCP server

This ReShade build includes an optional Model Context Protocol server. It lets Codex and other MCP clients read and change ReShade state through tools instead of clicking the overlay.

The server is disabled by default. When enabled, it listens only on `127.0.0.1` at:

```text
http://127.0.0.1:19881/mcp
```

## Enable the server

Open the ReShade overlay and go to **Settings**. Enable **Enable MCP server** and set **MCP port**. The setting is saved in the active runtime configuration under:

```ini
[MCP]
Enabled=1
Port=19881
```

The runtime configuration is stored in `reshade_config\<target executable>.ini` next to the ReShade DLL. A port change or disable takes effect while the target application is running.

## Configure Codex

Add this to the Codex configuration file:

```toml
[mcp_servers.reshade]
url = "http://127.0.0.1:19881/mcp"
startup_timeout_sec = 20
tool_timeout_sec = 45
```

Restart Codex after changing the configuration. The endpoint is available after the target application has created its ReShade runtime.

## Core tools

The built-in tools cover the active ReShade runtime:

- Runtime status, graphics API, paths and endpoint state.
- Technique discovery and enable/disable controls.
- Global effect enable/disable controls.
- Uniform variable discovery, current values, updates and resets.
- Runtime and global INI configuration reads and writes.
- Preset listing, loading, switching and saving.
- Overlay open/close, effect reload, cache clearing and screenshots.
- Global and per-effect preprocessor definitions.

Tool calls that touch ReShade state are queued to the render thread. The HTTP listener only receives requests and waits for the render thread to complete them.

## Add-on tools

Add-ons can register additional tools with `ReShadeRegisterMCPTool` or `ReShadeRegisterMCPToolForAddon`. Registered tools appear in the same `tools/list` response and are removed automatically when the add-on unloads.

The callback receives an arguments JSON object and must write one UTF-8 JSON result of at most 4 MiB. It is called once per tool call on the render thread.

The REST add-on registers `rest_*` tools for shader groups, techniques, shader hashes, hunting, constants, texture bindings and REST INI persistence. See that project's `MCP.md` for the tool reference.

## Security

The listener is bound to the IPv4 loopback address only and does not expose an authentication layer. Do not proxy or forward the port outside the local machine.
