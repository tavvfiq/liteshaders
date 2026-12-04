// DebugQuery: live query channel for debugging a running game without probe builds (user request 2026-12-04).
// While the debug log is on, the DLL polls <SKSE log dir>/LiteShaders_query.txt a few times a second, runs each line as
// a command, appends the answers to LiteShaders_query_out.txt and deletes the query file. Texture dumps go to
// <SKSE log dir>/LiteShaders_dumps/*.dds (tools/dds_view.py turns them into PNGs). Commands: see the "help" answer.
#pragma once

namespace DebugQuery
{
	void Poll();  // Present, render thread: reads and runs pending commands, finishes a draw recording

	// a capture point in the frame: "fp" after RenderFirstPersonView, "post" before the HDR tonemap, "present" before
	// Present. Dumps the textures queued for that point.
	void Point(std::string_view a_point);

	// SetDirtyStates (render thread), after ReverseZ::BeforeDraw: records the draw while a "draws" query runs
	void OnDraw(bool a_firstPersonView, int a_shaderType, std::uint32_t a_pixel, std::uint32_t a_vertex);
}
