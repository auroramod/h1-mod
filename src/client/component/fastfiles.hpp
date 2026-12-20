#pragma once
#include "game/game.hpp"
#include <utils/hook.hpp>

#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>

namespace fastfiles
{
	struct fastfile_index_t
	{
		std::mutex mutex;
		std::uint64_t generation = 0;
		std::string language;
		std::unordered_map<std::string, std::string> files;

		static std::string to_lower_copy(std::string s);

		void scan_directory(const std::filesystem::path& dir, const std::string& prefix);

		bool lookup(const std::string& rel_key, std::string* out_path);
	};

	bool exists(const std::string& zone, bool ignore_usermap = false);
	bool resolve_fastfile_path(const std::string& filename, bool check_loc_folder, std::string* out_path);
	std::string get_current_fastfile();
	std::string get_load_state();
	void enum_assets(game::XAssetType type, const std::function<void(game::XAssetHeader)>& callback, bool include_override);
	void close_fastfile_handles();
	std::string get_zone_name(unsigned int index);

	void set_usermap(const std::string& usermap);
	void clear_usermap();
	bool usermap_exists(const std::string& name);
	bool is_stock_map(const std::string& name);
	game::map_t* get_maps();
	void enum_asset_entries(game::XAssetType type, const std::function<void(game::XAssetEntry*)>& callback, bool include_override);
}
