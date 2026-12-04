// ImGui overlay: Win32 + DX11 backends, drawn in the Present hook. Input comes from the engine's own
// InputEvents (Skyrim reads keyboard/mouse through DirectInput, so window messages are unreliable):
// Hooks.cpp feeds every polled event batch to ProcessInput, and drops the batch while the menu is open.
#pragma once

namespace Menu
{
	void Init();                 // after D3D::Capture
	void Render();               // once per frame from Present, before the original Present
	bool IsOpen();
	bool WantsInput();           // true while open: game input is dropped
	void ProcessInput(RE::InputEvent* const* a_events);  // input thread; queues events for Render
	void OnResizeBegin();        // ResizeBuffers: drop backbuffer refs
}
