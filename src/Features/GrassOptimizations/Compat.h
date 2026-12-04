// Grass Optimizations port glue: the few Bottled Shaders framework pieces its bucket code (src/Features/
// GrassOptimizations/* there, GPL-3.0) is written against, reduced to what that code calls, so the ported files
// stay close to upstream: winrt::com_ptr, BS::thread_pool, Buffer / ConstantBuffer / Texture2D, DX::ThrowIfFailed.
#pragma once

#include <DirectXMath.h>
#include <DirectXPackedVector.h>
#include <d3d11_1.h>

#include <bit>
#include <numbers>
#include <numeric>
#include <variant>

#include "D3D.h"

#define STATIC_ASSERT_ALIGNAS_16(structName) \
	static_assert(sizeof(structName) % 16 == 0, #structName " is not a multiple of 16.");

// ---- winrt::com_ptr subset (owning COM pointer); C++/WinRT itself is not used by LiteShaders ----
namespace winrt
{
	template <class T>
	class com_ptr
	{
	public:
		com_ptr() = default;
		com_ptr(std::nullptr_t) noexcept {}
		com_ptr(const com_ptr& a_other) noexcept : ptr(a_other.ptr)
		{
			if (ptr)
				ptr->AddRef();
		}
		com_ptr(com_ptr&& a_other) noexcept : ptr(std::exchange(a_other.ptr, nullptr)) {}
		~com_ptr() { Release(); }

		com_ptr& operator=(com_ptr a_other) noexcept
		{
			std::swap(ptr, a_other.ptr);
			return *this;
		}
		com_ptr& operator=(std::nullptr_t) noexcept
		{
			Release();
			return *this;
		}

		T*     get() const noexcept { return ptr; }
		T*     operator->() const noexcept { return ptr; }
		explicit operator bool() const noexcept { return ptr != nullptr; }
		T**    put() noexcept
		{
			Release();
			return &ptr;
		}
		void** put_void() noexcept { return reinterpret_cast<void**>(put()); }
		void   attach(T* a_value) noexcept
		{
			Release();
			ptr = a_value;
		}
		void copy_from(T* a_value) noexcept
		{
			if (a_value)
				a_value->AddRef();
			Release();
			ptr = a_value;
		}

	private:
		void Release() noexcept
		{
			if (auto* p = std::exchange(ptr, nullptr))
				p->Release();
		}

		T* ptr = nullptr;
	};
}

// ---- BS::thread_pool subset: one worker, FIFO detach_task; the destructor runs the queued tasks, then joins ----
namespace BS
{
	template <class = void>
	class thread_pool
	{
	public:
		explicit thread_pool(std::size_t = 1) {}
		~thread_pool()
		{
			{
				std::scoped_lock lock(mutex);
				stop = true;
			}
			wake.notify_one();
			worker.join();
		}
		thread_pool(const thread_pool&) = delete;
		thread_pool& operator=(const thread_pool&) = delete;

		template <class F>
		void detach_task(F&& a_task)
		{
			{
				std::scoped_lock lock(mutex);
				jobs.emplace_back(std::forward<F>(a_task));
			}
			wake.notify_one();
		}

	private:
		void Run()
		{
			for (;;) {
				std::move_only_function<void()> job;
				{
					std::unique_lock lock(mutex);
					wake.wait(lock, [this] { return stop || !jobs.empty(); });
					if (jobs.empty())
						return;
					job = std::move(jobs.front());
					jobs.pop_front();
				}
				job();
			}
		}

		std::mutex                                   mutex;
		std::condition_variable                      wake;
		std::deque<std::move_only_function<void()>> jobs;
		bool                                         stop = false;
		std::thread                                  worker{ [this] { Run(); } };  // last: starts after the rest exists
	};
}

namespace DX
{
	inline void ThrowIfFailed(HRESULT a_hr)
	{
		if (FAILED(a_hr))
			throw std::runtime_error(std::format("D3D11 call failed: {:#x}", static_cast<std::uint32_t>(a_hr)));
	}
}

namespace Util
{
	inline void SetResourceName(ID3D11DeviceChild*, const char*, ...) {}  // debug names: not used by LiteShaders
}

// ---- Bottled Shaders Buffer.h subset ----
inline D3D11_BUFFER_DESC ConstantBufferDesc(std::uint32_t a_size, bool a_dynamic = true)
{
	D3D11_BUFFER_DESC desc{};
	desc.Usage = a_dynamic ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	desc.CPUAccessFlags = a_dynamic ? D3D11_CPU_ACCESS_WRITE : 0;
	desc.ByteWidth = (a_size + 63) & ~63u;
	return desc;
}

template <class T>
D3D11_BUFFER_DESC ConstantBufferDesc(bool a_dynamic = true)
{
	return ConstantBufferDesc(sizeof(T), a_dynamic);
}

class ConstantBuffer
{
public:
	explicit ConstantBuffer(const D3D11_BUFFER_DESC& a_desc, const char* = nullptr) :
		desc(a_desc)
	{
		DX::ThrowIfFailed(D3D::device->CreateBuffer(&desc, nullptr, resource.put()));
	}

	ID3D11Buffer* CB() const { return resource.get(); }

	void Update(const void* a_data, std::size_t a_size)
	{
		auto* ctx = D3D::context;
		if (desc.Usage == D3D11_USAGE_DYNAMIC) {
			D3D11_MAPPED_SUBRESOURCE mapped{};
			DX::ThrowIfFailed(ctx->Map(resource.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
			std::memcpy(mapped.pData, a_data, a_size);
			ctx->Unmap(resource.get(), 0);
		} else {
			ctx->UpdateSubresource(resource.get(), 0, nullptr, a_data, 0, 0);
		}
	}

	template <class T>
	void Update(const T& a_data)
	{
		Update(&a_data, sizeof(T));
	}

private:
	winrt::com_ptr<ID3D11Buffer> resource;
	D3D11_BUFFER_DESC            desc;
};

class Buffer
{
public:
	explicit Buffer(const D3D11_BUFFER_DESC& a_desc, D3D11_SUBRESOURCE_DATA* a_init = nullptr, const char* = nullptr) :
		desc(a_desc)
	{
		DX::ThrowIfFailed(D3D::device->CreateBuffer(&desc, a_init, resource.put()));
	}

	void CreateSRV(const D3D11_SHADER_RESOURCE_VIEW_DESC& a_desc) { DX::ThrowIfFailed(D3D::device->CreateShaderResourceView(resource.get(), &a_desc, srv.put())); }
	void CreateUAV(const D3D11_UNORDERED_ACCESS_VIEW_DESC& a_desc) { DX::ThrowIfFailed(D3D::device->CreateUnorderedAccessView(resource.get(), &a_desc, uav.put())); }

	D3D11_BUFFER_DESC                         desc;
	winrt::com_ptr<ID3D11Buffer>              resource;
	winrt::com_ptr<ID3D11ShaderResourceView>  srv;
	winrt::com_ptr<ID3D11UnorderedAccessView> uav;
};

class Texture2D
{
public:
	explicit Texture2D(const D3D11_TEXTURE2D_DESC& a_desc, const char* = nullptr) :
		desc(a_desc)
	{
		DX::ThrowIfFailed(D3D::device->CreateTexture2D(&desc, nullptr, resource.put()));
	}

	void CreateSRV(const D3D11_SHADER_RESOURCE_VIEW_DESC& a_desc) { DX::ThrowIfFailed(D3D::device->CreateShaderResourceView(resource.get(), &a_desc, srv.put())); }

	D3D11_TEXTURE2D_DESC                     desc;
	winrt::com_ptr<ID3D11Texture2D>          resource;
	winrt::com_ptr<ID3D11ShaderResourceView> srv;
};

// ---- engine singletons the bucket code reads (Bottled globals::game) ----
namespace GrassGlobals
{
	inline auto* Renderer() { return RE::BSGraphics::Renderer::GetSingleton(); }
	inline auto& ShadowState() { return RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData(); }
	inline auto& ShaderState() { return RE::BSShaderManager::State::GetSingleton(); }
	// incremented once per Present by GrassOptimizations::FrameBoundary (Bottled graphicsState->frameCount)
	inline std::atomic<std::uint32_t> frameCount{ 1 };
	inline std::uint32_t Frame() { return frameCount.load(std::memory_order_relaxed); }
	// compute shader from Data\Shaders\GrassOptimizations (REVERSE_Z when the depth buffer is reversed); null on failure
	ID3D11ComputeShader* CompileCS(const char* a_file);
}
