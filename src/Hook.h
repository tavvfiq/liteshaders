// Hook helpers: call-site thunks via the SKSE trampoline, function-entry detours via MS Detours,
// and vtable-entry detours. Same pattern Community Shaders uses (include/PCH.h there): each hook is a
// struct with a static thunk() and a static REL::Relocation `func` holding the original.
#pragma once

#include <detours.h>

namespace hook
{
	// Replace a 5-byte (E8 rel32) or 6-byte (FF15 [rip]) call at a_src with a call to T::thunk.
	template <class T, std::size_t Size = 5>
	void call(std::uintptr_t a_src)
	{
		auto& trampoline = SKSE::GetTrampoline();
		if constexpr (Size == 6) {
			T::func = *reinterpret_cast<std::uintptr_t*>(trampoline.write_call<6>(a_src, T::thunk));
		} else {
			T::func = trampoline.write_call<Size>(a_src, T::thunk);
		}
	}

	// One Detours transaction; aborts cleanly on any failure so later hooks can still install.
	inline LONG attach(PVOID* a_target, PVOID a_thunk)
	{
		LONG result = DetourTransactionBegin();
		if (result != NO_ERROR) {
			DetourTransactionAbort();
			return result;
		}
		result = DetourUpdateThread(GetCurrentThread());
		if (result == NO_ERROR)
			result = DetourAttach(a_target, a_thunk);
		if (result == NO_ERROR)
			result = DetourTransactionCommit();
		else
			DetourTransactionAbort();
		return result;
	}

	// Detour the entry of the function at a_address; T::func becomes the trampoline to the original.
	// Returns false (and leaves func = 0) on failure so callers can disable the dependent feature.
	template <class T>
	bool detour(std::uintptr_t a_address)
	{
		T::func = a_address;
		const auto result = attach(reinterpret_cast<PVOID*>(&T::func), reinterpret_cast<PVOID>(T::thunk));
		if (result != NO_ERROR) {
			logger::error("detour failed at {:#x} (error {})", a_address, result);
			T::func = 0;
			return false;
		}
		return true;
	}

	template <class T>
	bool detour(REL::RelocationID a_id)
	{
		return detour<T>(a_id.address());
	}

	// Hook-target gate (skyrim-skse-commonlib): a call-site thunk must land on an E8 rel32 call.
	inline bool IsCall(std::uintptr_t a_addr)
	{
		const auto byte = *reinterpret_cast<const std::uint8_t*>(a_addr);
		if (byte != 0xE8) {
			logger::error("hook site {:#x} (base+{:#x}): expected E8 call, found {:02X}; ABORTED", a_addr, a_addr - REL::Module::get().base(), byte);
			return false;
		}
		return true;
	}

	// Verified call-site thunk: writes only when a_addr holds an E8 call; logs the outcome.
	template <class T>
	bool CallSite(const char* a_name, std::uintptr_t a_addr)
	{
		if (!IsCall(a_addr))
			return false;
		call<T>(a_addr);
		logger::info("hook {} at base+{:#x}", a_name, a_addr - REL::Module::get().base());
		return true;
	}

	// SE 1.5.97 / AE 1.6.x / AE 1.7.99+ offset selection (CS Util::VersionedRelocation::Select)
	template <class T>
	T Select(T a_se, T a_ae, T a_ae1799)
	{
		if (REL::Module::IsAE() && REL::Module::IsAtLeast(SKSE::RUNTIME_SSE_1_7_99))
			return a_ae1799;
		return REL::Module::IsAE() ? a_ae : a_se;
	}

	// Detour the function a COM object's vtable slot points at (Present, ResizeBuffers, ...).
	// Detouring the function body instead of swapping the slot keeps working when overlays
	// (Steam, ReShade, RTSS) re-read the vtable.
	template <std::size_t Index, class T>
	bool detour_vfunc(void* a_object)
	{
		const auto vtable = *reinterpret_cast<std::uintptr_t**>(a_object);
		return detour<T>(vtable[Index]);
	}
}
