#include <std_include.hpp>
#include "loader/component_loader.hpp"

#include "game/game.hpp"

#include "command.hpp"
#include "console.hpp"
#include "scheduler.hpp"

#include <utils/hook.hpp>

namespace lui
{
	namespace
	{
		uint64_t event_count{};
		uint64_t obituary_count{};

		bool begin_game_message_event_stub(int a1, const char* name, void* a3)
		{
			if (event_count > 30)
			{
				return false;
			}
			else
			{
				event_count++;
			}

			return utils::hook::invoke<bool>(0x140161A00, a1, name, a3);
		}

		void cg_entity_event_stub(void* a1, void* a2, unsigned int event_type, void* a4)
		{
			if (event_type == 140 && obituary_count++ >= 20)
			{
				return;
			}

			utils::hook::invoke<void>(0x1400ACB60, a1, a2, event_type, a4);
		}

		utils::hook::detour scr_update_screen_hook;
		std::atomic<bool> was_remote_screen_active{false};

		void vl_depot_loaded_stub(game::dvar_t* dvar, bool value)
		{
			utils::hook::invoke<void>(0x1404FCDF0, dvar, value); // Dvar_SetBool

			if (dvar->flags & 0x20000)
			{
				const auto controller = utils::hook::invoke<int>(0x140288BD0, 0); // CL_ControllerIndexFromClientNum
				utils::hook::invoke<void>(0x14016A500, controller, dvar, *game::hks::lua_state); // LUI_NotifyDvarChanged
			}
		}

		void db_load_wait_remote_screen_stub()
		{
			utils::hook::invoke<void>(0x1405FE410); // R_BeginRemoteScreenUpdate
			utils::hook::invoke<void>(0x14042BA40); // DB_WaitForWorker / Sys_WaitDatabaseThread
			utils::hook::invoke<void>(0x1405FE4C0); // R_EndRemoteScreenUpdate
		}

		void scr_update_screen_stub()
		{
			const bool remote_active = *reinterpret_cast<const int*>(0x14FE70A48) > 0; // g_remoteScreenUpdateNesting
			if (remote_active && !was_remote_screen_active.exchange(true, std::memory_order_acq_rel))
			{
				*reinterpret_cast<int*>(0x1431F25A8) = game::Sys_Milliseconds() - 64;
			}
			else if (!remote_active)
			{
				was_remote_screen_active.store(false, std::memory_order_release);
			}

			scr_update_screen_hook.invoke<void>();
		}

		void scr_draw_screen_field_stub(const int local_client_num, const int refresh_ui)
		{
			utils::hook::invoke<void>(0x14025B4D0, local_client_num, refresh_ui); // SCR_DrawScreenField

			if (*reinterpret_cast<const int*>(0x14FE70A48) <= 0 || // g_remoteScreenUpdateNesting
				!utils::hook::invoke<bool>(0x14042B120) || // Sys_IsRenderThread
				*reinterpret_cast<const int*>(0x142C1CB94) == 0) // scr_initialized
			{
				return;
			}

			const auto* lui_vm = *reinterpret_cast<void* const*>(0x1426D3D08); // LUI_luaVM
			if (!lui_vm)
			{
				return;
			}

			const auto connstate = *reinterpret_cast<const int*>(0x142D0BAA0); // clcState + 4
			const auto ui_fullscreen = utils::hook::invoke<int>(0x1404CCF00, local_client_num); // UI_IsFullscreen
			if (connstate == 0 || connstate == 10 || (connstate >= 3 && connstate <= 9 && ui_fullscreen != 0))
			{
				utils::hook::invoke<void>(0x1401781B0, local_client_num, 0); // LUI_CoD_UpdateAndDraw
			}
		}
	}

	class component final : public component_interface
	{
	public:
		void post_unpack() override
		{
			if (game::environment::is_dedi())
			{
				return;
			}

			if (game::environment::is_mp())
			{
				// Patch game message overflow
				utils::hook::call(0x14016324B, begin_game_message_event_stub);
				utils::hook::call(0x1400A124F, cg_entity_event_stub);

				// fix MPDepotMenu staying hidden until vlDepotLoaded is set
				utils::hook::call(0x1400DC0EE, vl_depot_loaded_stub);

				// keep Havok LUI connecting/loading screen rendering during DB stalls and map transitions
				utils::hook::call(0x1402BCFCF, db_load_wait_remote_screen_stub); // DB_LoadXAssets initial wait
				utils::hook::call(0x14025B75C, scr_draw_screen_field_stub); // SCR_UpdateFrame -> SCR_DrawScreenField
				scr_update_screen_hook.create(0x14025B850, scr_update_screen_stub); // SCR_UpdateScreen
				
				// lower loading screen throttle from 33ms (30fps) to 16ms (60fps)
				if (*reinterpret_cast<std::uint16_t*>(0x14025B87F) == 0xB841 &&
					*reinterpret_cast<std::uint32_t*>(0x14025B881) == 0x21)
				{
					utils::hook::set<std::uint32_t>(0x14025B881, 0x10);
				}

				// increase to 1.15 MP frontend LUI heap
				utils::hook::set<std::uint32_t>(0x1401751CC + 1, 0x900000);
				utils::hook::set<std::uint32_t>(0x140176570 + 1, 0x900000);
				utils::hook::set<std::uint32_t>(0x140176C1D + 2, 0x900000);
				utils::hook::set<std::uint32_t>(0x140175AB5 + 7, 0x20000);

				scheduler::loop([]()
				{
					if (event_count > 0)
					{
						event_count--;
					}
				}, scheduler::pipeline::lui, 50ms);

				scheduler::loop([]()
				{
					obituary_count = 0;
				}, scheduler::pipeline::lui, 0ms);
			}

			command::add("lui_open", [](const command::params& params)
			{
				if (params.size() <= 1)
				{
					console::info("usage: lui_open <name>\n");
					return;
				}

				game::LUI_OpenMenu(0, params[1], 0, 0, 0);
			});

			command::add("lui_close", [](const command::params& params)
			{
				if (params.size() <= 1)
				{
					console::info("usage: lui_close <name>\n");
					return;
				}

				game::LUI_LeaveMenuByName(0, params[1], 0, *game::hks::lua_state);
			});

			command::add("lui_open_popup", [](const command::params& params)
			{
				if (params.size() <= 1)
				{
					console::info("usage: lui_open_popup <name>\n");
					return;
				}

				game::LUI_OpenMenu(0, params[1], 1, 0, 0);
			});

			command::add("runMenuScript", [](const command::params& params)
			{
				const auto args_str = params.join(1);
				const auto* args = args_str.data();
				game::UI_RunMenuScript(0, &args);
			});
		}
	};
}

REGISTER_COMPONENT(lui::component)
