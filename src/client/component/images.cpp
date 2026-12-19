#include <std_include.hpp>
#include "loader/component_loader.hpp"

#include "console.hpp"
#include "filesystem.hpp"

#include "game/game.hpp"

#include <utils/hook.hpp>
#include <utils/string.hpp>
#include <utils/image.hpp>
#include <utils/io.hpp>
#include <utils/concurrency.hpp>

namespace images
{
	namespace
	{
		utils::hook::detour load_texture_hook;
		utils::hook::detour setup_texture_hook;
		utils::concurrency::container<std::unordered_map<std::string, std::string>> overriden_textures;

		std::mutex image_cache_mutex;
		std::unordered_map<std::string, std::string> cached_disk_images;
		std::atomic<std::uint64_t> cached_fs_generation{0};
		std::atomic<bool> has_overriden_textures{false};
		std::atomic<bool> has_disk_images{false};
		std::atomic<bool> cache_dirty{true};

		std::string normalize_stem(std::string stem)
		{
			std::transform(stem.begin(), stem.end(), stem.begin(), [](const unsigned char c)
			{
				return static_cast<char>(std::tolower(c));
			});
			return stem;
		}

		void refresh_image_cache_locked(const std::uint64_t generation)
		{
			cached_disk_images.clear();

			const auto search_paths = filesystem::get_search_paths();
			for (const auto& search_path : search_paths)
			{
				std::error_code ec{};
				const std::filesystem::path images_dir = std::filesystem::path(search_path) / "images";
				if (!std::filesystem::is_directory(images_dir, ec))
				{
					continue;
				}

				for (const auto& entry : std::filesystem::recursive_directory_iterator(images_dir, ec))
				{
					if (ec || !entry.is_regular_file(ec))
					{
						continue;
					}

					const auto& p = entry.path();
					auto ext = p.extension().string();
					std::transform(ext.begin(), ext.end(), ext.begin(), [](const unsigned char c)
					{
						return static_cast<char>(std::tolower(c));
					});
					if (ext != ".png")
					{
						continue;
					}

					auto rel = std::filesystem::relative(p, images_dir, ec);
					if (ec)
					{
						continue;
					}

					rel.replace_extension();
					const auto key = normalize_stem(rel.generic_string());
					cached_disk_images.try_emplace(key, p.generic_string());
				}
			}

			has_disk_images.store(!cached_disk_images.empty(), std::memory_order_release);
			cached_fs_generation.store(generation, std::memory_order_release);
			cache_dirty.store(false, std::memory_order_release);
		}

		void ensure_image_cache()
		{
			const auto generation = filesystem::get_generation();
			if (!cache_dirty.load(std::memory_order_acquire) &&
				cached_fs_generation.load(std::memory_order_acquire) == generation)
			{
				return;
			}

			std::lock_guard _(image_cache_mutex);
			const auto gen_now = filesystem::get_generation();
			if (!cache_dirty.load(std::memory_order_relaxed) &&
				cached_fs_generation.load(std::memory_order_relaxed) == gen_now)
			{
				return;
			}

			refresh_image_cache_locked(gen_now);
		}

		std::optional<std::string> load_image(game::GfxImage* image)
		{
			if (!image || !image->name || !image->name[0])
			{
				return {};
			}

			ensure_image_cache();

			const auto has_overrides = has_overriden_textures.load(std::memory_order_acquire);
			const auto has_disk = has_disk_images.load(std::memory_order_acquire);
			if (!has_overrides && !has_disk)
			{
				return {};
			}

			std::string data{};
			if (has_overrides)
			{
				overriden_textures.access([&](const std::unordered_map<std::string, std::string>& textures)
				{
					if (const auto i = textures.find(image->name); i != textures.end())
					{
						data = i->second;
					}
				});

				if (!data.empty())
				{
					return {std::move(data)};
				}
			}

			if (!has_disk)
			{
				return {};
			}

			std::string disk_path{};
			const auto key = normalize_stem(image->name);
			{
				std::lock_guard _(image_cache_mutex);
				const auto it = cached_disk_images.find(key);
				if (it != cached_disk_images.end())
				{
					disk_path = it->second;
				}
			}

			if (disk_path.empty() || !utils::io::read_file(disk_path, &data))
			{
				return {};
			}

			return {std::move(data)};
		}

		std::optional<utils::image> load_raw_image_from_file(game::GfxImage* image)
		{
			const auto image_file = load_image(image);
			if (!image_file)
			{
				return {};
			}

			return utils::image(*image_file);
		}

		bool load_custom_texture(game::GfxImage* image)
		{
			auto raw_image = load_raw_image_from_file(image);
			if (!raw_image)
			{
				return false;
			}

			image->mapType = game::MAPTYPE_2D;
			image->semantic = 2;
			image->category = 3;
			image->flags = 0;

			D3D11_SUBRESOURCE_DATA data{};
			data.SysMemPitch = raw_image->get_width() * 4;
			data.SysMemSlicePitch = data.SysMemPitch * raw_image->get_height();
			data.pSysMem = raw_image->get_buffer();

			game::Image_Setup(image, raw_image->get_width(), raw_image->get_height(), image->depth, image->numElements,
				image->mapType, DXGI_FORMAT_R8G8B8A8_UNORM, image->name, &data);

			return true;
		}

		void load_texture_stub(game::GfxImage* image, void* a2, int* a3)
		//void load_texture_stub(void* a1, game::GfxImage* image)
		{
			try
			{
				if (load_custom_texture(image))
				{
					return;
				}
			}
			catch (std::exception& e)
			{
				console::error("Failed to load image %s: %s\n", image->name, e.what());
			}

			load_texture_hook.invoke<void>(image, a2, a3);
			//load_texture_hook.invoke<void>(a1, image);
		}

		int setup_texture_stub(game::GfxImage* image, void* a2, void* a3)
		{
			if (*(int*)&image->picmip == -1) // resourceSize
			{
				return 0;
			}

			return setup_texture_hook.invoke<bool>(image, a2, a3);
		}

		void override_texture(std::string name, std::string data)
		{
			overriden_textures.access([&](std::unordered_map<std::string, std::string>& textures)
			{
				textures[std::move(name)] = std::move(data);
			});
			has_overriden_textures.store(true, std::memory_order_release);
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

			setup_texture_hook.create(SELECT_VALUE(0x140083300, 0x14008C320), setup_texture_stub); // Setup_Texture
			load_texture_hook.create(SELECT_VALUE(0x140082050, 0x14008B190), load_texture_stub);
			//load_texture_hook.create(SELECT_VALUE(0x14055F870, 0x1405DC050), load_texture_stub);
		}
	};
}

REGISTER_COMPONENT(images::component)
