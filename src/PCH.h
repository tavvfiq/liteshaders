// Precompiled header: CommonLib, SKSE, D3D11 and the std pieces every LiteShaders source file uses.
#pragma once

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <spdlog/sinks/basic_file_sink.h>

#include <Windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace std::literals;
using Microsoft::WRL::ComPtr;

namespace logger = SKSE::log;

// CommonLib wraps D3D11 in REX::W32 types; these casts convert to the real Windows SDK interfaces
template <class To, class From>
inline To* d3d_cast(From* a_ptr) noexcept
{
	return reinterpret_cast<To*>(a_ptr);
}
