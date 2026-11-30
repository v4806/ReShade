/*
 * Copyright (C) 2026
 * SPDX-License-Identifier: BSD-3-Clause
 */

#pragma once

#if RESHADE_ADDON

#include "reshade.hpp"

namespace reshade
{
	class runtime;

	namespace mcp
	{
		bool register_tool(void *module, const reshade_mcp_tool_desc *tool, reshade_mcp_tool_callback callback);
		void unregister_tools(void *module);

		void process(runtime *runtime);
		void shutdown();
	}
}

#endif
