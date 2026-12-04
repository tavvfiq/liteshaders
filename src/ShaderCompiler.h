// HLSL compilation: D3DCompileFromFile-style compile with an include handler rooted at Data\Shaders,
// plus a small worker pool so vanilla-replacement permutations compile off the render thread.
#pragma once

namespace ShaderCompiler
{
	using Defines = std::vector<std::pair<std::string, std::string>>;

	struct Request
	{
		std::filesystem::path file;    // absolute or relative to the game folder
		std::string           entry = "main";
		std::string           target;  // "vs_5_0", "ps_5_0", "cs_5_0"
		Defines               defines;
	};

	// Blocking compile. Returns bytecode or nullptr; errors go to the log (once per unique message).
	ComPtr<ID3DBlob> Compile(const Request& a_request, std::string* a_errors = nullptr);

	// Background pool. Jobs run in FIFO order on (hardware threads - 2) workers, min 1. a_background = precompile
	// lane: runs only while no normal job waits, on at most half the workers.
	void Start();
	void Stop();
	void Enqueue(std::function<void()> a_job, bool a_background = false);
	std::size_t Pending();
	std::size_t Finished();  // background jobs completed since Start (compile progress bar)

	// Bumped whenever a watched .hlsl/.hlsli under Data\Shaders changes (hot reload).
	std::uint32_t Generation();
	void          PollFileChanges();  // cheap; call from the render thread at most a few times per second
	void          ForceReload();      // menu button
}
