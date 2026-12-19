#include <std_include.hpp>
#ifdef _DEBUG
#include "loader/component_loader.hpp"

#include "console.hpp"

#include <utils/flags.hpp>
#include <utils/string.hpp>

#include <renderdoc_app.h>

#include <shellapi.h>

namespace renderdoc
{
	namespace
	{
		std::vector<std::string> messages;

		std::filesystem::path get_flag_value(const std::wstring& flag)
		{
			std::filesystem::path value{};

			int num_args{};
			auto* const argv = CommandLineToArgvW(GetCommandLineW(), &num_args);
			if (!argv)
			{
				return value;
			}

			for (auto i = 0; i + 1 < num_args; ++i)
			{
				if (_wcsicmp(argv[i], flag.data()) == 0)
				{
					value = argv[i + 1];
					break;
				}
			}

			LocalFree(argv);
			return value;
		}

		std::filesystem::path from_flag()
		{
			const auto path = get_flag_value(L"-renderdoc_path");
			if (path.empty() || utils::string::to_lower(path.extension().string()) == ".dll")
			{
				return path;
			}

			return path / "renderdoc.dll";
		}

		std::filesystem::path from_exe_folder()
		{
			wchar_t exe[MAX_PATH]{};
			const auto len = GetModuleFileNameW(nullptr, exe, MAX_PATH);
			if (!len || len >= MAX_PATH)
			{
				return {};
			}

			return std::filesystem::path(exe).parent_path() / "renderdoc.dll";
		}

		std::filesystem::path from_registry()
		{
			wchar_t value[MAX_PATH]{};
			DWORD size = sizeof(value);
			if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Classes\\RenderDoc.RDCCapture.1\\DefaultIcon",
				nullptr, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, nullptr, value, &size) != ERROR_SUCCESS)
			{
				return {};
			}

			std::wstring ui = value;
			if (!ui.empty() && ui.front() == L'"')
			{
				ui = ui.substr(1, ui.find(L'"', 1) - 1);
			}

			const auto icon_index = ui.find(L',');
			if (icon_index != std::wstring::npos)
			{
				ui.resize(icon_index);
			}

			const std::filesystem::path ui_path = ui;
			return ui_path.has_parent_path() ? ui_path.parent_path() / "renderdoc.dll" : std::filesystem::path{};
		}

		std::filesystem::path from_program_files()
		{
			wchar_t folder[MAX_PATH]{};
			const auto len = GetEnvironmentVariableW(L"ProgramFiles", folder, MAX_PATH);
			if (!len || len >= MAX_PATH)
			{
				return {};
			}

			return std::filesystem::path(folder) / "RenderDoc" / "renderdoc.dll";
		}

		HMODULE load_renderdoc()
		{
			if (const auto loaded = GetModuleHandleW(L"renderdoc.dll"))
			{
				messages.emplace_back("renderdoc.dll already in the process (launched from RenderDoc)");
				return loaded;
			}

			for (const auto& candidate : { from_flag(), from_exe_folder(), from_registry(), from_program_files() })
			{
				std::error_code ec{};
				if (candidate.empty() || !std::filesystem::is_regular_file(candidate, ec))
				{
					continue;
				}

				if (const auto module = LoadLibraryW(candidate.wstring().data()))
				{
					messages.emplace_back("loaded " + candidate.string());
					return module;
				}

				messages.emplace_back(utils::string::va("LoadLibrary failed for %s (%lu)", candidate.string().data(), GetLastError()));
			}

			return nullptr;
		}

		std::string get_capture_template()
		{
			wchar_t exe[MAX_PATH]{};
			const auto len = GetModuleFileNameW(nullptr, exe, MAX_PATH);
			if (!len || len >= MAX_PATH)
			{
				return {};
			}

			const auto folder = std::filesystem::path(exe).parent_path() / "h1-mod" / "renderdoc" / "h1";
			return utils::string::convert(folder.wstring());
		}

		void load()
		{
			const auto module = load_renderdoc();
			if (!module)
			{
				messages.emplace_back("renderdoc.dll not found; install RenderDoc or pass -renderdoc_path <folder>");
				return;
			}

			const auto get_api = reinterpret_cast<pRENDERDOC_GetAPI>(GetProcAddress(module, "RENDERDOC_GetAPI"));
			RENDERDOC_API_1_6_0* api = nullptr;
			if (!get_api || get_api(eRENDERDOC_API_Version_1_6_0, reinterpret_cast<void**>(&api)) != 1 || !api)
			{
				messages.emplace_back("RENDERDOC_GetAPI 1.6.0 failed; RenderDoc is too old or not loaded");
				return;
			}

			int major{}, minor{}, patch{};
			api->GetAPIVersion(&major, &minor, &patch);

			const auto capture_template = get_capture_template();
			if (!capture_template.empty())
			{
				api->SetCaptureFilePathTemplate(capture_template.data());
			}

			RENDERDOC_InputButton keys[] = { eRENDERDOC_Key_F12, eRENDERDOC_Key_PrtScrn };
			api->SetCaptureKeys(keys, static_cast<int>(std::size(keys)));

			messages.emplace_back(utils::string::va("in-app API %d.%d.%d ready; F12 or PrintScreen captures to %s_*.rdc",
				major, minor, patch, api->GetCaptureFilePathTemplate()));
		}
	}

	class component final : public component_interface
	{
	public:
		void post_start() override
		{
			if (utils::flags::has_flag("renderdoc"))
			{
				load();
			}
		}

		void post_unpack() override
		{
			for (const auto& message : messages)
			{
				console::info("[RenderDoc] %s\n", message.data());
			}
		}
	};
}

REGISTER_COMPONENT(renderdoc::component)
#endif
