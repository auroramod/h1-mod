#include <std_include.hpp>
#include "loader/component_loader.hpp"
#include "game_module.hpp"
#include "driver_profile.hpp"

#include <utils/hook.hpp>
#include <game/game.hpp>

namespace game_module
{
	namespace
	{
		utils::hook::detour handle_a_hook;
		utils::hook::detour handle_w_hook;
		utils::hook::detour handle_ex_a_hook;
		utils::hook::detour handle_ex_w_hook;
		utils::hook::detour file_name_a_hook;
		utils::hook::detour file_name_w_hook;

		decltype(&GetModuleHandleA) orig_get_module_handle_a = &GetModuleHandleA;
		decltype(&GetModuleHandleW) orig_get_module_handle_w = &GetModuleHandleW;
		decltype(&GetModuleHandleExA) orig_get_module_handle_ex_a = &GetModuleHandleExA;
		decltype(&GetModuleHandleExW) orig_get_module_handle_ex_w = &GetModuleHandleExW;
		decltype(&GetModuleFileNameA) orig_get_module_file_name_a = &GetModuleFileNameA;
		decltype(&GetModuleFileNameW) orig_get_module_file_name_w = &GetModuleFileNameW;

		std::wstring host_path;
		std::wstring host_loader_name;

		template <typename T>
		DWORD copy_host_path(T* filename, const DWORD size)
		{
			if (!filename || size == 0)
			{
				SetLastError(ERROR_INSUFFICIENT_BUFFER);
				return 0;
			}

			std::basic_string<T> path(host_path.begin(), host_path.end());
			const auto length = static_cast<DWORD>(std::min<std::size_t>(path.size(), size - 1));
			std::memcpy(filename, path.data(), length * sizeof(T));
			filename[length] = 0;

			SetLastError(length < path.size() ? ERROR_INSUFFICIENT_BUFFER : ERROR_SUCCESS);
			return length < path.size() ? size : length;
		}

		HMODULE __stdcall get_module_handle_a(const LPCSTR module_name)
		{
			if (!module_name)
			{
				return get_game_module();
			}

			return orig_get_module_handle_a(module_name);
		}

		HMODULE __stdcall get_module_handle_w(const LPWSTR module_name)
		{
			if (!module_name)
			{
				return get_game_module();
			}

			return orig_get_module_handle_w(module_name);
		}

		BOOL __stdcall get_module_handle_ex_a(const DWORD flags, const LPCSTR module_name, HMODULE* hmodule)
		{
			if (!module_name)
			{
				*hmodule = get_game_module();
				return TRUE;
			}

			return orig_get_module_handle_ex_a(flags, module_name, hmodule);
		}

		BOOL __stdcall get_module_handle_ex_w(const DWORD flags, const LPCWSTR module_name, HMODULE* hmodule)
		{
			if (!module_name)
			{
				*hmodule = get_game_module();
				return TRUE;
			}

			return orig_get_module_handle_ex_w(flags, module_name, hmodule);
		}

		DWORD __stdcall get_module_file_name_a(HMODULE hmodule, const LPSTR filename, const DWORD size)
		{
			DWORD result{};
			if (driver_profile::get_module_file_name(_ReturnAddress(), hmodule, filename, size, &result))
			{
				return result;
			}

			if (!hmodule || utils::nt::library(hmodule) == get_game_module())
			{
				hmodule = get_host_module();
			}

			if (!host_path.empty() && utils::nt::library(hmodule) == get_host_module())
			{
				return copy_host_path(filename, size);
			}

			return orig_get_module_file_name_a(hmodule, filename, size);
		}

		DWORD __stdcall get_module_file_name_w(HMODULE hmodule, const LPWSTR filename, const DWORD size)
		{
			DWORD result{};
			if (driver_profile::get_module_file_name(_ReturnAddress(), hmodule, filename, size, &result))
			{
				return result;
			}

			if (!hmodule || utils::nt::library(hmodule) == get_game_module())
			{
				hmodule = get_host_module();
			}

			if (!host_path.empty() && utils::nt::library(hmodule) == get_host_module())
			{
				return copy_host_path(filename, size);
			}

			return orig_get_module_file_name_w(hmodule, filename, size);
		}

		void rename_host_loader_entry()
		{
			const auto* peb = reinterpret_cast<PPEB>(__readgsqword(0x60));
			auto* const head = &peb->Ldr->InMemoryOrderModuleList;
			for (auto* link = head->Flink; link != head; link = link->Flink)
			{
				auto* entry = CONTAINING_RECORD(link, LDR_DATA_TABLE_ENTRY, InMemoryOrderLinks);
				if (entry->DllBase != get_host_module().get_ptr())
				{
					continue;
				}

				wchar_t buffer[MAX_PATH]{};
				GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
				host_path = buffer;
				host_loader_name = std::filesystem::path(host_path).replace_filename("h1_sp64_ship.exe").wstring();

				entry->FullDllName.Buffer = host_loader_name.data();
				entry->FullDllName.Length = static_cast<USHORT>(host_loader_name.size() * sizeof(wchar_t));
				entry->FullDllName.MaximumLength = static_cast<USHORT>(entry->FullDllName.Length + sizeof(wchar_t));

				file_name_a_hook.create(&GetModuleFileNameA, &get_module_file_name_a);
				file_name_w_hook.create(&GetModuleFileNameW, &get_module_file_name_w);
				orig_get_module_file_name_a = file_name_a_hook.get<std::remove_pointer_t<decltype(orig_get_module_file_name_a)>>();
				orig_get_module_file_name_w = file_name_w_hook.get<std::remove_pointer_t<decltype(orig_get_module_file_name_w)>>();
				return;
			}
		}

		void hook_module_resolving()
		{
			if (game::environment::is_sp())
			{
				// SP is still the 1.15 binary, so we keep global detours there
			handle_a_hook.create(&GetModuleHandleA, &get_module_handle_a);
			handle_w_hook.create(&GetModuleHandleW, &get_module_handle_w);
				handle_ex_a_hook.create(&GetModuleHandleExA, &get_module_handle_ex_a);
			handle_ex_w_hook.create(&GetModuleHandleExW, &get_module_handle_ex_w);
			file_name_a_hook.create(&GetModuleFileNameA, &get_module_file_name_a);
			file_name_w_hook.create(&GetModuleFileNameW, &get_module_file_name_w);

				orig_get_module_handle_a = handle_a_hook.get<std::remove_pointer_t<decltype(orig_get_module_handle_a)>>();
				orig_get_module_handle_w = handle_w_hook.get<std::remove_pointer_t<decltype(orig_get_module_handle_w)>>();
				orig_get_module_handle_ex_a = handle_ex_a_hook.get<std::remove_pointer_t<decltype(orig_get_module_handle_ex_a)>>();
				orig_get_module_handle_ex_w = handle_ex_w_hook.get<std::remove_pointer_t<decltype(orig_get_module_handle_ex_w)>>();
				orig_get_module_file_name_a = file_name_a_hook.get<std::remove_pointer_t<decltype(orig_get_module_file_name_a)>>();
				orig_get_module_file_name_w = file_name_w_hook.get<std::remove_pointer_t<decltype(orig_get_module_file_name_w)>>();
				return;
			}

			// patch the game's IAT only (GetModuleHandleExA is not imported by 1.04 mp)
			utils::hook::set(0x14080F4C0, get_module_handle_a);
			utils::hook::set(0x14080F5A0, get_module_handle_w);
			utils::hook::set(0x14080F230, get_module_handle_ex_w);
			utils::hook::set(0x14080F4B8, get_module_file_name_a);
			utils::hook::set(0x14080F5E8, get_module_file_name_w);
		}
	}

	utils::nt::library get_game_module()
	{
		static utils::nt::library game{HMODULE(game::base_address)};
		return game;
	}

	utils::nt::library get_host_module()
	{
		static utils::nt::library host{};
		return host;
	}

	class component final : public component_interface
	{
	public:
		void post_start() override
		{
			get_host_module();
		}

		void post_load() override
		{
#ifdef INJECT_HOST_AS_LIB
			hook_module_resolving();
#else
			assert(get_host_module() == get_game_module());

			if (game::environment::is_sp())
			{
				rename_host_loader_entry();
			}
#endif
		}
	};
}

REGISTER_COMPONENT(game_module::component)
