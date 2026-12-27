#include <std_include.hpp>
#include "loader/component_loader.hpp"

#include "images.hpp"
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
		utils::hook::detour load_stream_info_hook;
		utils::concurrency::container<std::unordered_map<std::string, std::string>> overriden_textures;

		struct image_directories
		{
			std::vector<std::string> search_paths;
			std::vector<std::string> directories;
		};

		utils::concurrency::container<image_directories> image_directory_cache;

		bool read_image_file(const std::string& name, std::string* data)
		{
			auto search_paths = filesystem::get_search_paths();
			const auto directories = image_directory_cache.access<std::vector<std::string>>([&](image_directories& cache)
			{
				if (cache.search_paths != search_paths)
				{
					cache.directories.clear();
					for (const auto& path : search_paths)
					{
						auto directory = path + "/images";
						if (utils::io::directory_exists(directory))
						{
							cache.directories.emplace_back(std::move(directory));
						}
					}

					cache.search_paths = std::move(search_paths);
				}

				return cache.directories;
			});

			for (const auto& directory : directories)
			{
				if (utils::io::read_file(directory + "/" + name + ".png", data))
				{
					return true;
				}
			}

			return false;
		}

		std::optional<std::string> load_image(game::GfxImage* image)
		{
			std::string data{};
			overriden_textures.access([&](const std::unordered_map<std::string, std::string>& textures)
			{
				if (const auto i = textures.find(image->name); i != textures.end())
				{
					data = i->second;
				}
			});

			if (data.empty() && !read_image_file(image->name, &data))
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

		void clear_stream_info(game::GfxImage* image)
		{
			utils::hook::invoke<void>(SELECT_VALUE(0x1FB010_b, 0x3A0F70_b), image);
			image->streamed = 0;
			std::memset(image->streams, 0, sizeof(image->streams));
		}

		bool load_custom_texture(game::GfxImage* image)
		{
			if (!image->name || *game::d3d11_device == nullptr)
			{
				return false;
			}

			auto raw_image = load_raw_image_from_file(image);
			if (!raw_image)
			{
				return false;
			}

			if (image->streamed)
			{
				clear_stream_info(image);
			}

			image->texture = {};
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

		bool try_load_custom_texture(game::GfxImage* image)
		{
			try
			{
				return load_custom_texture(image);
			}
			catch (const std::exception& e)
			{
				console::error("Failed to load image %s: %s\n", image->name, e.what());
			}

			return false;
		}

		void load_texture_stub(void* load_def, game::GfxImage* image)
		{
			if (!image->streamed && try_load_custom_texture(image))
			{
				return;
			}

			load_texture_hook.invoke<void>(load_def, image);
		}

		void load_stream_info_stub(game::GfxImage* image)
		{
			load_stream_info_hook.invoke<void>(image);

			if (image->streamed)
			{
				try_load_custom_texture(image);
			}
		}

		int setup_texture_stub(game::GfxImage* image, void* a2, void* a3)
		{
			if (*(int*)&image->picmip == -1) // resourceSize
			{
				return 0;
			}

			return setup_texture_hook.invoke<bool>(image, a2, a3);
		}
	}

	void override_texture(std::string name, std::string data)
	{
		overriden_textures.access([&](std::unordered_map<std::string, std::string>& textures)
		{
			textures[std::move(name)] = std::move(data);
		});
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

			setup_texture_hook.create(SELECT_VALUE(0x83300_b, 0xA4AA0_b), setup_texture_stub);
			load_texture_hook.create(SELECT_VALUE(0x55F870_b, 0x6829C0_b), load_texture_stub);
			load_stream_info_hook.create(SELECT_VALUE(0x1FAC40_b, 0x3A0BA0_b), load_stream_info_stub);
		}
	};
}

REGISTER_COMPONENT(images::component)
