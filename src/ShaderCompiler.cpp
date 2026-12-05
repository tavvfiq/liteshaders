// HLSL compile service: include handler, worker pool, and a timestamp-based hot-reload watcher.
#include "ShaderCompiler.h"

namespace
{
	// Resolves #include "X" relative to the including file first, then Data\Shaders (the root the
	// Community Shaders HLSL tree expects: includes look like "Common/SharedData.hlsli").
	class Includer final : public ID3DInclude
	{
	public:
		explicit Includer(std::filesystem::path a_dir) : dirs{ std::move(a_dir) } {}

		HRESULT __stdcall Open(D3D_INCLUDE_TYPE, LPCSTR a_name, LPCVOID a_parent, LPCVOID* a_data, UINT* a_bytes) override
		{
			std::filesystem::path base = root;
			if (a_parent) {
				if (auto it = parents.find(a_parent); it != parents.end())
					base = it->second;
			}
			for (const auto& dir : { base, root, dirs }) {
				const auto candidate = dir / a_name;
				std::ifstream in(candidate, std::ios::binary);
				if (!in)
					continue;
				auto buffer = std::make_unique<std::string>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
				*a_data = buffer->data();
				*a_bytes = static_cast<UINT>(buffer->size());
				parents[buffer->data()] = candidate.parent_path();
				storage.push_back(std::move(buffer));
				return S_OK;
			}
			return E_FAIL;
		}

		HRESULT __stdcall Close(LPCVOID) override { return S_OK; }

		std::filesystem::path root = std::filesystem::path("Data") / "Shaders";
		std::filesystem::path dirs;

	private:
		std::vector<std::unique_ptr<std::string>>             storage;
		std::unordered_map<LPCVOID, std::filesystem::path>    parents;
	};

	std::mutex              g_queueLock;
	std::condition_variable_any g_queueCv;  // _any: waits on the jthread stop token
	std::deque<std::function<void()>> g_queue;
	// precompile lane (ShaderCache prewarm): taken only when g_queue is empty and by at most g_backgroundCap workers,
	// so shaders a draw is waiting for go first and the game keeps CPU for itself
	std::deque<std::function<void()>> g_background;
	std::size_t g_backgroundRunning = 0;  // under g_queueLock
	std::size_t g_backgroundCap = 1;
	std::vector<std::jthread> g_workers;
	std::atomic<std::size_t> g_pending{ 0 };
	std::atomic<std::size_t> g_finished{ 0 };  // jobs completed since start (progress bar)
	std::atomic<std::uint32_t> g_generation{ 1 };

	std::mutex g_errorLock;
	std::unordered_set<std::size_t> g_seenErrors;

	// hot reload: newest mtime seen under Data\Shaders
	std::filesystem::file_time_type g_newest{};      // render thread only
	std::atomic<long long> g_newestStamp{ 0 };       // copy read by workers for cache keys
	std::chrono::steady_clock::time_point g_lastPoll{};

	// disk cache: Data\ShaderCache\LiteShaders\<tree stamp>\<hash>.bin, keyed by everything that affects the output.
	// The tree stamp (newest .hlsl/.hlsli mtime) invalidates the whole cache when any source changes; one folder per
	// stamp so Start can delete the older generations (review CORE-1: the flat folder grew without bound, 418 MB seen).
	std::filesystem::path CacheRoot() { return std::filesystem::path("Data") / "ShaderCache" / "LiteShaders"; }
	std::filesystem::path CacheDir() { return CacheRoot() / std::format("{:016X}", static_cast<std::uint64_t>(g_newestStamp.load())); }

	// everything in the cache root but the current generation folder: older generations and pre-0.30.5 loose .bin
	// files. Listed first, deleted after, on a detached thread (thousands of files through MO2's VFS take a while;
	// a folder a later hot reload creates is not in the list).
	void PruneCache()
	{
		std::thread([keep = CacheDir().filename()] {
			// detached: nothing may escape (std::terminate); directory_iterator's ++ throws even with the ec constructor
			try {
				std::error_code                    ec;
				std::vector<std::filesystem::path> stale;
				for (const auto& e : std::filesystem::directory_iterator(CacheRoot(), ec))
					if (e.path().filename() != keep)
						stale.push_back(e.path());
				std::uintmax_t removed = 0;
				for (const auto& p : stale) {
					const auto n = std::filesystem::remove_all(p, ec);
					if (n != static_cast<std::uintmax_t>(-1))
						removed += n;
					else
						logger::warn("shader cache: cannot remove {} ({})", p.string(), ec.message());
				}
				if (!stale.empty())
					logger::info("shader cache: removed {} files / folders of older generations (kept {})", removed, keep.string());
			} catch (const std::exception& e) {
				logger::warn("shader cache: prune of older generations stopped ({})", e.what());
			}
		}).detach();
	}

	std::filesystem::path CachePath(const ShaderCompiler::Request& a_request)
	{
		std::string key = std::format("{}|{}|{}|{}|{}|", a_request.file.generic_string(), a_request.entry, a_request.target,
			g_newestStamp.load(), "LiteShaders-0.5.0");
		for (const auto& [n, v] : a_request.defines)
			key += n + "=" + v + ";";
		const auto hash = std::hash<std::string>{}(key);
		return CacheDir() / std::format("{:016X}.bin", hash);
	}

	ComPtr<ID3DBlob> LoadCached(const std::filesystem::path& a_path)
	{
		std::ifstream in(a_path, std::ios::binary | std::ios::ate);
		if (!in)
			return nullptr;
		const auto size = static_cast<std::size_t>(in.tellg());
		if (size == 0)
			return nullptr;
		ComPtr<ID3DBlob> blob;
		if (FAILED(D3DCreateBlob(size, &blob)))
			return nullptr;
		in.seekg(0);
		in.read(static_cast<char*>(blob->GetBufferPointer()), static_cast<std::streamsize>(size));
		return in ? blob : nullptr;
	}

	// review CORE-6: a cache file cut short (disk full, killed mid-write) or damaged used to become a permanent shader
	// failure (CreateShader fails, the entry is marked failed, nothing compiles it again). A DXBC container starts with
	// "DXBC" and stores its own total size at byte 24: both must match. shortcut: no checksum check, add the DXBC MD5
	// test if a corrupted-but-complete file is ever seen.
	bool ValidBlob(ID3DBlob* a_blob)
	{
		const auto* bytes = static_cast<const std::uint8_t*>(a_blob->GetBufferPointer());
		const auto  size = a_blob->GetBufferSize();
		if (size < 32 || std::memcmp(bytes, "DXBC", 4) != 0)
			return false;
		std::uint32_t total = 0;
		std::memcpy(&total, bytes + 24, 4);
		return total == size;
	}

	void StoreCached(const std::filesystem::path& a_path, ID3DBlob* a_blob)
	{
		std::error_code ec;
		std::filesystem::create_directories(a_path.parent_path(), ec);
		const auto tmp = std::filesystem::path(a_path).concat(std::format(".{}.tmp", GetCurrentThreadId()));
		{
			std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
			out.write(static_cast<const char*>(a_blob->GetBufferPointer()), static_cast<std::streamsize>(a_blob->GetBufferSize()));
			out.flush();
			if (!out.good()) {  // review CORE-6: never rename a short write into place
				out.close();
				std::filesystem::remove(tmp, ec);
				logger::warn("shader cache: write of {} failed, not cached", a_path.filename().string());
				return;
			}
		}
		std::filesystem::rename(tmp, a_path, ec);
		if (ec)
			std::filesystem::remove(tmp, ec);
	}

	// Returns the newest mtime and, through a_hash, a hash over (path, size, mtime) of every source file,
	// so replacing a file with an older one (MO2 priority swap, downgrade) still invalidates the cache.
	std::filesystem::file_time_type ScanNewest(std::size_t* a_hash = nullptr)
	{
		std::filesystem::file_time_type newest{};
		std::size_t hash = 0;
		std::error_code ec;
		const auto root = std::filesystem::path("Data") / "Shaders";
		for (auto it = std::filesystem::recursive_directory_iterator(root, ec); !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
			const auto ext = it->path().extension();
			if (ext != ".hlsl" && ext != ".hlsli")
				continue;
			const auto t = it->last_write_time(ec);
			if (ec)
				continue;
			if (t > newest)
				newest = t;
			const auto size = it->file_size(ec);
			const auto key = std::format("{}|{}|{}", it->path().generic_string(), ec ? 0 : size, t.time_since_epoch().count());
			hash ^= std::hash<std::string>{}(key) + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
		}
		if (a_hash)
			*a_hash = hash;
		return newest;
	}
}

namespace ShaderCompiler
{
	ComPtr<ID3DBlob> Compile(const Request& a_request, std::string* a_errors)
	{
		const auto cachePath = CachePath(a_request);
		if (auto cached = LoadCached(cachePath)) {
			if (ValidBlob(cached.Get()))
				return cached;
			std::error_code ec;
			std::filesystem::remove(cachePath, ec);  // damaged: compile from source below and store a good copy
			logger::warn("shader cache: {} is damaged, recompiling {}", cachePath.filename().string(), a_request.file.filename().string());
		}

		std::vector<D3D_SHADER_MACRO> macros;
		macros.reserve(a_request.defines.size() + 1);
		for (const auto& [name, value] : a_request.defines)
			macros.push_back({ name.c_str(), value.c_str() });
		macros.push_back({ nullptr, nullptr });

		std::ifstream in(a_request.file, std::ios::binary);
		if (!in) {
			logger::error("shader: cannot open {}", a_request.file.string());
			return nullptr;
		}
		const std::string source((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

		Includer includer(a_request.file.parent_path());
		ComPtr<ID3DBlob> code, errors;
		// O3 + no debug info matches release CS builds; skip validation is not used (we want errors)
		constexpr UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_ENABLE_STRICTNESS;  // CS's release flags
		const auto fileName = a_request.file.string();
		const HRESULT hr = D3DCompile(source.data(), source.size(), fileName.c_str(), macros.data(), &includer,
			a_request.entry.c_str(), a_request.target.c_str(), flags, 0, &code, &errors);

		if (errors && errors->GetBufferSize() > 0) {
			std::string text(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize());
			if (a_errors)
				*a_errors = text;
			if (FAILED(hr)) {
				const auto key = std::hash<std::string>{}(text);
				std::scoped_lock lock(g_errorLock);
				if (g_seenErrors.insert(key).second) {
					std::string defs;
					for (const auto& [n, v] : a_request.defines)
						defs += std::format("{}={} ", n, v);
					logger::error("shader compile failed: {} [{}] defines: {}\n{}", fileName, a_request.target, defs, text);
				}
			}
		}
		if (FAILED(hr))
			return nullptr;
		// strip reflection-irrelevant debug data like CS does, then cache
		ComPtr<ID3DBlob> stripped;
		if (SUCCEEDED(D3DStripShader(code->GetBufferPointer(), code->GetBufferSize(), D3DCOMPILER_STRIP_DEBUG_INFO | D3DCOMPILER_STRIP_TEST_BLOBS | D3DCOMPILER_STRIP_PRIVATE_DATA, &stripped)))
			code = stripped;
		StoreCached(cachePath, code.Get());
		return code;
	}

	void Start()
	{
		if (!g_workers.empty())
			return;
		const auto count = std::max(1u, std::thread::hardware_concurrency() > 2 ? std::thread::hardware_concurrency() - 2 : 1u);
		for (unsigned i = 0; i < count; ++i) {
			g_workers.emplace_back([](std::stop_token a_stop) {
				SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
				while (!a_stop.stop_requested()) {
					std::function<void()> job;
					bool background = false;
					{
						std::unique_lock lock(g_queueLock);
						g_queueCv.wait(lock, a_stop, [&] { return !g_queue.empty() || (!g_background.empty() && g_backgroundRunning < g_backgroundCap); });
						if (a_stop.stop_requested())
							return;
						background = g_queue.empty();
						auto& from = background ? g_background : g_queue;
						job = std::move(from.front());
						from.pop_front();
						if (background)
							++g_backgroundRunning;
					}
					try {
						job();
					} catch (const std::exception& e) {
						logger::error("shader worker job threw: {}", e.what());
					}
					if (background) {
						std::scoped_lock lock(g_queueLock);
						--g_backgroundRunning;
						g_queueCv.notify_one();  // a capped worker may now take the next background job
					}
					++g_finished;  // before the pending drop, so finished + pending never undercounts a batch
					--g_pending;
				}
			});
		}
		std::size_t treeHash = 0;
		g_newest = ScanNewest(&treeHash);
		g_newestStamp = static_cast<long long>(treeHash);
		PruneCache();  // after the stamp: keeps this generation's folder
		g_backgroundCap = std::max(1u, count / 2);
		logger::info("shader compiler: {} worker threads ({} for background precompile)", count, g_backgroundCap);
	}

	void Stop()
	{
		for (auto& w : g_workers)
			w.request_stop();
		g_queueCv.notify_all();
		g_workers.clear();
	}

	void Enqueue(std::function<void()> a_job, bool a_background)
	{
		++g_pending;
		{
			std::scoped_lock lock(g_queueLock);
			(a_background ? g_background : g_queue).push_back(std::move(a_job));
		}
		g_queueCv.notify_one();
	}

	std::size_t Pending() { return g_pending.load(); }
	std::size_t Finished() { return g_finished.load(); }

	std::uint32_t Generation() { return g_generation.load(); }

	void PollFileChanges()
	{
		const auto now = std::chrono::steady_clock::now();
		if (now - g_lastPoll < 1s)
			return;
		g_lastPoll = now;
		std::size_t treeHash = 0;
		const auto newest = ScanNewest(&treeHash);
		if (static_cast<long long>(treeHash) != g_newestStamp.load()) {
			g_newest = newest;
			g_newestStamp = static_cast<long long>(treeHash);
			ForceReload();
		}
	}

	void ForceReload()
	{
		{
			std::scoped_lock lock(g_errorLock);
			g_seenErrors.clear();
		}
		++g_generation;
		logger::info("shaders: reload requested (generation {})", g_generation.load());
	}
}
