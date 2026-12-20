#include <std_include.hpp>
#include "loader/component_loader.hpp"
#include "optimization.hpp"

#include "console.hpp"
#include "fastfiles.hpp"

#include "game/dvars.hpp"
#include "game/game.hpp"

#include <utils/hook.hpp>
#include <utils/properties.hpp>

#include <algorithm>
#include <atomic>
#include <bcrypt.h>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <intrin.h>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <vector>
#include <wmmintrin.h>
#include <zlib.h>

#pragma comment(lib, "bcrypt.lib")

#ifndef BCRYPT_HASH_REUSABLE_FLAG
#define BCRYPT_HASH_REUSABLE_FLAG 0x00000020
#endif

namespace optimization
{
	namespace
	{
		using load_clock = std::chrono::steady_clock;

		constexpr std::uint64_t sector_size = 0x1000;
		constexpr std::uint64_t sector_mask = sector_size - 1;
		constexpr std::uint64_t xfile_header_size = 0x48;

		constexpr std::uint64_t retail_read_stage = 0x40000;
		constexpr std::uint64_t max_read_stage = 16 * 1024 * 1024;
		constexpr std::uint64_t sound_read_window = 16 * 1024 * 1024;
		constexpr std::uint64_t async_sound_window = 4 * 1024 * 1024;
		constexpr std::uint64_t sound_read_max_gap = 2 * 1024 * 1024;

		constexpr std::uintptr_t addr_db_block_decompress_zlib = 0x14028D2F0;
		constexpr std::uintptr_t addr_zone_load_list = 0x145122460;
		constexpr std::size_t zone_load_entry_size = 0x48;

		constexpr std::uintptr_t addr_g_dbReadXFilePtr = 0x14338E000;
		constexpr std::uintptr_t addr_g_dbReadEndOffset = 0x14338E008;
		constexpr std::uintptr_t addr_g_loadOutstandingRead = 0x14338E014;
		constexpr std::uintptr_t addr_db_xfileReadPending = 0x14338E01C;
		constexpr std::uintptr_t addr_g_load = 0x14338E020;
		constexpr std::uintptr_t addr_g_dbReadBuf = 0x14338F000;

		constexpr std::uintptr_t addr_g_dbAuthState = 0x14326A810;
		constexpr std::uintptr_t addr_g_lzxDecmpContext = 0x143247F80;
		constexpr std::uintptr_t addr_image_stream_files = 0x145332C90;
		constexpr std::uintptr_t addr_rijndael_skey = 0x14083D6C0;
		constexpr std::uintptr_t addr_fastfile_magic_signed = 0x14083D8E8;
		constexpr std::uintptr_t addr_fastfile_magic_unsigned = 0x14083D8F8;
		constexpr std::uintptr_t addr_r_loadForRenderer = 0x14FD61BE0;

		inline bool is_enabled(const game::dvar_t* dvar)
		{
			return dvar != nullptr && dvar->current.enabled;
		}

		inline std::uint64_t align_down(const std::uint64_t value, const std::uint64_t alignment)
		{
			return value & ~(alignment - 1);
		}

		inline std::uint64_t align_up(const std::uint64_t value, const std::uint64_t alignment)
		{
			return (value + alignment - 1) & ~(alignment - 1);
		}

		inline int make_sound_pak_key(const game::PackedLoadedSound* sound)
		{
			return sound->isLocalized | (sound->fileIndex << 16);
		}

		inline std::int64_t ns_since(const load_clock::time_point& start)
		{
			return std::chrono::duration_cast<std::chrono::nanoseconds>(load_clock::now() - start).count();
		}

		inline std::int64_t now_ms()
		{
			return std::chrono::duration_cast<std::chrono::milliseconds>(load_clock::now().time_since_epoch()).count();
		}

		utils::hook::detour db_read_x_file_hook;
		utils::hook::detour db_read_x_file_stage_hook;
		utils::hook::detour db_wait_x_file_stage_hook;
		utils::hook::detour pmem_commit_memory_hook;
		utils::hook::detour pmem_decommit_memory_hook;
		utils::hook::detour sys_temp_priority_begin_hook;
		utils::hook::detour sd_start_alias_hook;
		utils::hook::detour db_post_load_x_zone_hook;

		game::dvar_t* db_verify_zone_hashes = nullptr;
		game::dvar_t* db_coalesce_sound_reads = nullptr;
		game::dvar_t* db_prefault_zone_memory = nullptr;
		game::dvar_t* db_throttle_streaming_on_load = nullptr;
		game::dvar_t* db_large_read_buffers = nullptr;
		game::dvar_t* db_read_stage_mb = nullptr;
		game::dvar_t* db_prefetch_zones = nullptr;
		game::dvar_t* db_prefetch_max_mb = nullptr;
		game::dvar_t* db_prefetch_concurrent = nullptr;
		game::dvar_t* db_parallel_zone_load = nullptr;
		game::dvar_t* db_async_sound_reads = nullptr;
		game::dvar_t* db_parallel_shaders = nullptr;
		game::dvar_t* db_fast_pak_headers = nullptr;
		game::dvar_t* db_pak_header_cache = nullptr;
		game::dvar_t* db_profile_loads = nullptr;

		char current_zone[256]{};
		load_clock::time_point zone_load_start{};
		std::atomic<DWORD> loader_thread{0};
		std::atomic<DWORD> pipeline_thread_id{0};
		std::atomic<int> zone_loads_in_flight{0};
		std::atomic<std::int64_t> last_zone_end_ms{0};
		std::atomic<bool> initial_boot_done{false};
		std::atomic<bool> in_db_load_x_file{false};
		zone_profile_t profile;

		std::mutex& zone_load_mutex = *new std::mutex();
		std::condition_variable& zone_load_cv = *new std::condition_variable();
		worker_pool_t& worker_pool = *new worker_pool_t();
		worker_pool_t& shader_pool = *new worker_pool_t();

		std::uint8_t* large_read_buf = nullptr;
		std::uint64_t active_read_stage = 2 * 1024 * 1024;
		zone_prefetch_t& zone_prefetch = *new zone_prefetch_t();

		inline std::uint64_t compute_read_stage()
		{
			const int mb = db_read_stage_mb ? std::clamp(db_read_stage_mb->current.integer, 1, 16) : 2;
			return static_cast<std::uint64_t>(mb) * 1024 * 1024;
		}

		inline bool is_loader_or_pipeline_thread()
		{
			const auto tid = GetCurrentThreadId();
			return tid == loader_thread.load(std::memory_order_relaxed) ||
				tid == pipeline_thread_id.load(std::memory_order_relaxed);
		}

		BCRYPT_ALG_HANDLE get_sha256_algorithm()
		{
			static const auto algorithm = []() -> BCRYPT_ALG_HANDLE
			{
				BCRYPT_ALG_HANDLE handle{};
				return BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&handle, BCRYPT_SHA256_ALGORITHM, nullptr, 0))
					? handle
					: nullptr;
			}();
			return algorithm;
		}

		bool compute_sha256_cng(const std::uint8_t* data, const std::size_t size, std::uint8_t digest[32])
		{
			const auto alg = get_sha256_algorithm();
			if (!alg)
			{
				return false;
			}

			struct thread_hash_t
			{
				BCRYPT_HASH_HANDLE handle = nullptr;
				bool tried = false;

				~thread_hash_t()
				{
					if (handle)
					{
						BCryptDestroyHash(handle);
					}
				}
			};

			thread_local thread_hash_t tls_hash;
			if (!tls_hash.tried)
			{
				tls_hash.tried = true;
				BCRYPT_HASH_HANDLE handle = nullptr;
				if (BCRYPT_SUCCESS(BCryptCreateHash(alg, &handle, nullptr, 0, nullptr, 0, BCRYPT_HASH_REUSABLE_FLAG)))
				{
					tls_hash.handle = handle;
				}
			}

			if (tls_hash.handle &&
				BCRYPT_SUCCESS(BCryptHashData(tls_hash.handle, const_cast<PUCHAR>(data), static_cast<ULONG>(size), 0)) &&
				BCRYPT_SUCCESS(BCryptFinishHash(tls_hash.handle, digest, 32, 0)))
			{
				return true;
			}

			return BCRYPT_SUCCESS(BCryptHash(alg, nullptr, 0, const_cast<PUCHAR>(data), static_cast<ULONG>(size), digest, 32));
		}

		int verify_zone_chunk(const std::uint8_t* expected, const std::uint8_t* data)
		{
			constexpr std::size_t chunk_size = 0x4000;

			if (db_verify_zone_hashes && !db_verify_zone_hashes->current.enabled)
			{
				return 0;
			}

			const auto prof = is_enabled(db_profile_loads);
			const auto t0 = prof ? load_clock::now() : load_clock::time_point{};

			std::uint8_t digest[32]{};
			if (!compute_sha256_cng(data, chunk_size, digest))
			{
				alignas(16) std::uint8_t state[0x100]{};
				game::mp::sha256_init(state);
				game::mp::sha256_process(state, data, chunk_size);
				game::mp::sha256_done(state, digest);
			}

			if (prof)
			{
				profile.hash_ns.fetch_add(ns_since(t0), std::memory_order_relaxed);
			}

			return std::memcmp(expected, digest, sizeof(digest));
		}

		void* verify_zone_chunk_stub(const std::size_t resume)
		{
			return utils::hook::assemble([resume](utils::hook::assembler& a)
			{
				a.mov(rcx, rbx); // rbx holds the expected hash
				a.mov(rdx, r12); // r12 has the chunk
				a.call_aligned(verify_zone_chunk);
				a.jmp(resume);
			});
		}

		inline bool is_large_read_buf_ptr(const std::uint8_t* ptr)
		{
			return large_read_buf != nullptr &&
				ptr >= large_read_buf &&
				ptr < large_read_buf + 2 * max_read_stage;
		}

		void db_read_x_file_stage_stub()
		{
			auto* g_load = reinterpret_cast<db_load_data_t*>(addr_g_load);
			auto* file = g_load->file;
			const bool use_large = is_enabled(db_large_read_buffers) &&
				large_read_buf != nullptr &&
				file != nullptr &&
				file->dcache_file == 0;

			if (!use_large)
			{
				db_read_x_file_stage_hook.invoke<void>();
				return;
			}

			game::mp::Sys_WaitDatabaseThread();

			if (g_load->file_buffer == reinterpret_cast<std::uint8_t*>(addr_g_dbReadBuf))
			{
				g_load->file_buffer = large_read_buf;
			}

			const auto stage_cap = is_large_read_buf_ptr(g_load->file_buffer) ? active_read_stage : retail_read_stage;
			const auto read_size = static_cast<std::uint32_t>(std::min<std::uint64_t>(g_load->read_size, stage_cap));

			if (zone_prefetch.active_file && zone_prefetch.active_db_file == file && file->dcache_file == 0)
			{
				const auto& buf = zone_prefetch.active_file->data;
				g_load->read_error = 0;
				if (g_load->offset >= buf.size())
				{
					g_load->completed_size = 0;
					*reinterpret_cast<volatile int*>(addr_g_loadOutstandingRead) = 2;
					return;
				}

				const auto avail = buf.size() - static_cast<std::size_t>(g_load->offset);
				const auto copy_size = static_cast<std::uint32_t>(std::min<std::uint64_t>(avail, read_size));
				std::memcpy(g_load->file_buffer, buf.data() + g_load->offset, copy_size);
				g_load->completed_size = copy_size;
				*reinterpret_cast<volatile int*>(addr_g_loadOutstandingRead) = 2;
				return;
			}

			if (!file->handle && !file->dcache_file)
			{
				g_load->read_error = 0;
				if (!file->memory_buffer_size)
				{
					g_load->completed_size = 0;
					return;
				}

				const auto copy_size = static_cast<std::uint32_t>(std::min<std::uint64_t>(file->memory_buffer_size, read_size));
				std::memmove(g_load->file_buffer, file->memory_buffer, copy_size);
				file->memory_buffer += copy_size;
				file->memory_buffer_size -= copy_size;
				g_load->completed_size = copy_size;
				*reinterpret_cast<volatile int*>(addr_g_loadOutstandingRead) = 2;
				return;
			}

			*reinterpret_cast<db_file_t**>(addr_g_dbReadXFilePtr) = file;
			*reinterpret_cast<std::uint64_t*>(addr_g_dbReadEndOffset) = g_load->offset + read_size;

			const auto db_fs = *game::db_fs;
			const auto result = db_fs->vftbl->Read(db_fs, file->handle, g_load->offset, read_size, g_load->file_buffer);
			*reinterpret_cast<std::uint8_t*>(addr_db_xfileReadPending) = 1;

			if (result == 0)
			{
				*reinterpret_cast<volatile int*>(addr_g_loadOutstandingRead) = 1;
			}
			else if (result != 1)
			{
				game::Sys_Error("Read error of file '%s' (0x%08x)", file->name, static_cast<int>(result));
			}
		}

		void db_wait_x_file_stage_stub()
		{
			auto* g_load = reinterpret_cast<db_load_data_t*>(addr_g_load);
			const bool prof = is_enabled(db_profile_loads) && is_loader_or_pipeline_thread();
			const auto t0 = prof ? load_clock::now() : load_clock::time_point{};

			if (!is_large_read_buf_ptr(g_load->file_buffer))
			{
				db_wait_x_file_stage_hook.invoke<void>();
				if (prof)
				{
					profile.io_wait_ns.fetch_add(ns_since(t0), std::memory_order_relaxed);
					profile.io_bytes.fetch_add(g_load->completed_size, std::memory_order_relaxed);
				}
				return;
			}

			auto* outstanding = reinterpret_cast<volatile int*>(addr_g_loadOutstandingRead);
			if (*outstanding == 0)
			{
				game::mp::DB_DirtyDiscError();
			}

			int read_result = g_load->read_error;
			if (*outstanding == 1)
			{
				*reinterpret_cast<std::uint8_t*>(addr_db_xfileReadPending) = 0;
				if (g_load->file != nullptr)
				{
					const auto db_fs = *game::db_fs;
					read_result = db_fs->vftbl->Tell(db_fs, g_load->file->handle, &g_load->completed_size);
					g_load->read_error = read_result;
				}
			}

			const std::uint64_t stage_read_size = (read_result == 2) ? 0 : g_load->completed_size;
			auto* buf = g_load->file_buffer;

			*outstanding = 0;
			g_load->offset += stage_read_size;
			g_load->stream.next_in = buf;
			g_load->start_in = buf;
			g_load->read_size = (stage_read_size == active_read_stage) ? (g_load->read_size - active_read_stage) : 0;
			g_load->completed_size = stage_read_size;
			g_load->stream.avail_in = static_cast<std::uint32_t>(stage_read_size);
			g_load->file_buffer = (buf == large_read_buf) ? (large_read_buf + active_read_stage) : large_read_buf;

			if (g_load->reading_resident != 0)
			{
				game::mp::LoadBar_ReadResident(stage_read_size);
			}

			if (prof)
			{
				profile.io_wait_ns.fetch_add(ns_since(t0), std::memory_order_relaxed);
				profile.io_bytes.fetch_add(stage_read_size, std::memory_order_relaxed);
			}
		}

		aes_ni_ctx_t aes_ctx;

		bool decompress_zlib_block_tls(const void* src, void* dst, const int comp_size, const int uncomp_size)
		{
			struct tls_zlib_t
			{
				z_stream strm{};
				bool initialized = false;

				~tls_zlib_t()
				{
					if (initialized)
					{
						inflateEnd(&tls_strm());
					}
				}

				z_stream& tls_strm() { return strm; }
			};

			thread_local tls_zlib_t tls;
			if (!tls.initialized)
			{
				if (inflateInit(&tls.strm) != Z_OK)
				{
					return false;
				}
				tls.initialized = true;
			}
			else if (inflateReset(&tls.strm) != Z_OK)
			{
				return false;
			}

			tls.strm.next_in = static_cast<Bytef*>(const_cast<void*>(src));
			tls.strm.avail_in = static_cast<uInt>(comp_size);
			tls.strm.next_out = static_cast<Bytef*>(dst);
			tls.strm.avail_out = static_cast<uInt>(uncomp_size);

			return inflate(&tls.strm, Z_FINISH) == Z_STREAM_END;
		}

		struct pak_cache_entry_t
		{
			std::uint64_t file_size = 0;
			std::uint64_t write_time = 0;
			std::uint32_t entry_count = 0;
			std::vector<std::uint8_t> data;
		};

		struct pak_header_cache_t
		{
			static constexpr std::uint32_t magic = 0x314B5048; // HPK1
			std::mutex mutex;
			std::unordered_map<std::string, pak_cache_entry_t> entries;
			bool loaded = false;
			bool dirty = false;

			static std::filesystem::path cache_path()
			{
				return utils::properties::get_appdata_path() / "pak_headers.bin";
			}

			void ensure_loaded_locked()
			{
				if (loaded)
				{
					return;
				}
				loaded = true;

				const auto path = cache_path();
				HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
					FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
				if (h == INVALID_HANDLE_VALUE)
				{
					return;
				}

				LARGE_INTEGER li{};
				if (!GetFileSizeEx(h, &li) || li.QuadPart < 8 || li.QuadPart > 64 * 1024 * 1024)
				{
					CloseHandle(h);
					return;
				}

				std::vector<std::uint8_t> buf(static_cast<std::size_t>(li.QuadPart));
				DWORD bytes_read = 0;
				const bool ok = ReadFile(h, buf.data(), static_cast<DWORD>(buf.size()), &bytes_read, nullptr) &&
					bytes_read == buf.size();
				CloseHandle(h);
				if (!ok)
				{
					return;
				}

				std::size_t pos = 0;
				auto read_val = [&](auto& out) -> bool
				{
					if (pos + sizeof(out) > buf.size())
					{
						return false;
					}
					std::memcpy(&out, buf.data() + pos, sizeof(out));
					pos += sizeof(out);
					return true;
				};

				std::uint32_t file_magic = 0;
				std::uint32_t count = 0;
				if (!read_val(file_magic) || file_magic != magic || !read_val(count) || count > 512)
				{
					return;
				}

				for (std::uint32_t i = 0; i < count; ++i)
				{
					std::uint16_t name_len = 0;
					if (!read_val(name_len) || name_len == 0 || name_len > 255 || pos + name_len > buf.size())
					{
						entries.clear();
						return;
					}
					std::string name(reinterpret_cast<const char*>(buf.data() + pos), name_len);
					pos += name_len;

					pak_cache_entry_t e{};
					if (!read_val(e.file_size) || !read_val(e.write_time) || !read_val(e.entry_count))
					{
						entries.clear();
						return;
					}

					const std::size_t data_bytes = static_cast<std::size_t>(e.entry_count) * 16;
					if (data_bytes > 16 * 1024 * 1024 || pos + data_bytes > buf.size())
					{
						entries.clear();
						return;
					}

					e.data.resize(data_bytes);
					if (data_bytes > 0)
					{
						std::memcpy(e.data.data(), buf.data() + pos, data_bytes);
						pos += data_bytes;
					}
					entries.emplace(std::move(name), std::move(e));
				}
			}

			bool get_stamp(const db_file_t& file, std::uint64_t& out_size, std::uint64_t& out_time)
			{
				if (file.dcache_file != 0 || file.handle == nullptr)
				{
					return false;
				}
				const auto* disk = reinterpret_cast<const disk_file_layout_t*>(file.handle);
				if (disk->handle == nullptr || disk->handle == INVALID_HANDLE_VALUE)
				{
					return false;
				}
				BY_HANDLE_FILE_INFORMATION info{};
				if (!GetFileInformationByHandle(disk->handle, &info))
				{
					return false;
				}
				out_size = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
				out_time = (static_cast<std::uint64_t>(info.ftLastWriteTime.dwHighDateTime) << 32) |
					info.ftLastWriteTime.dwLowDateTime;
				return out_size >= 316;
			}

			bool lookup(const db_file_t& file, std::uint32_t& out_count, void*& out_entries)
			{
				std::uint64_t size = 0;
				std::uint64_t mtime = 0;
				if (!get_stamp(file, size, mtime))
				{
					return false;
				}

				std::lock_guard _(mutex);
				ensure_loaded_locked();

				const auto it = entries.find(file.name);
				if (it == entries.end())
				{
					return false;
				}
				const auto& e = it->second;
				if (e.file_size != size || e.write_time != mtime ||
					e.data.size() != static_cast<std::size_t>(e.entry_count) * 16)
				{
					return false;
				}

				out_count = e.entry_count;
				auto* dst = game::mp::Z_MallocInternal(e.data.size());
				if (dst && !e.data.empty())
				{
					std::memcpy(dst, e.data.data(), e.data.size());
				}
				out_entries = dst;
				return true;
			}

			void store(const db_file_t& file, const std::uint32_t count, const std::uint8_t* data)
			{
				std::uint64_t size = 0;
				std::uint64_t mtime = 0;
				if (!get_stamp(file, size, mtime))
				{
					return;
				}

				const std::size_t data_bytes = static_cast<std::size_t>(count) * 16;
				if (data_bytes > 16 * 1024 * 1024)
				{
					return;
				}

				std::lock_guard _(mutex);
				ensure_loaded_locked();

				pak_cache_entry_t e{};
				e.file_size = size;
				e.write_time = mtime;
				e.entry_count = count;
				if (data_bytes > 0 && data)
				{
					e.data.assign(data, data + data_bytes);
				}
				entries[file.name] = std::move(e);
				dirty = true;
			}

			void flush()
			{
				std::lock_guard _(mutex);
				if (!dirty)
				{
					return;
				}
				dirty = false;

				const auto path = cache_path();
				std::error_code ec{};
				std::filesystem::create_directories(path.parent_path(), ec);

				std::vector<std::uint8_t> buf;
				buf.reserve(64 * 1024);
				auto write_bytes = [&](const void* src, const std::size_t len)
				{
					const auto* p = static_cast<const std::uint8_t*>(src);
					buf.insert(buf.end(), p, p + len);
				};

				const std::uint32_t hdr_magic = magic;
				const std::uint32_t count = static_cast<std::uint32_t>(entries.size());
				write_bytes(&hdr_magic, sizeof(hdr_magic));
				write_bytes(&count, sizeof(count));

				for (const auto& [name, e] : entries)
				{
					const auto name_len = static_cast<std::uint16_t>(std::min<std::size_t>(name.size(), 255));
					write_bytes(&name_len, sizeof(name_len));
					write_bytes(name.data(), name_len);
					write_bytes(&e.file_size, sizeof(e.file_size));
					write_bytes(&e.write_time, sizeof(e.write_time));
					write_bytes(&e.entry_count, sizeof(e.entry_count));
					if (!e.data.empty())
					{
						write_bytes(e.data.data(), e.data.size());
					}
				}

				const auto tmp = path.wstring() + L".tmp";
				HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
				if (h == INVALID_HANDLE_VALUE)
				{
					return;
				}
				DWORD written = 0;
				const bool ok = WriteFile(h, buf.data(), static_cast<DWORD>(buf.size()), &written, nullptr) &&
					written == buf.size();
				CloseHandle(h);
				if (ok)
				{
					MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
				}
				else
				{
					DeleteFileW(tmp.c_str());
				}
			}
		};

		pak_header_cache_t& pak_header_cache = *new pak_header_cache_t();

		void db_parse_image_file_headers_stub()
		{
			if (!is_enabled(db_fast_pak_headers))
			{
				game::mp::DB_ParseImageFileHeaders();
				return;
			}

			auto* slots = reinterpret_cast<image_stream_file_t*>(addr_image_stream_files);

			int pending_indices[97]{};
			int pending_count = 0;
			const bool use_cache = is_enabled(db_pak_header_cache);
			const auto prof = is_enabled(db_profile_loads);
			const auto t0 = prof ? load_clock::now() : load_clock::time_point{};

			for (int i = 0; i < 97; ++i)
			{
				if (slots[i].file.handle != nullptr && slots[i].entry_count == 0)
				{
					if (use_cache && pak_header_cache.lookup(slots[i].file, slots[i].entry_count, slots[i].entries))
					{
						continue;
					}
					pending_indices[pending_count++] = i;
				}
			}

			if (pending_count == 0)
			{
				if (prof)
				{
					profile.pak_ns.fetch_add(ns_since(t0), std::memory_order_relaxed);
				}
				return;
			}

			aes_ctx.init();

			const auto db_fs = *game::db_fs;
			const auto magic_signed = *reinterpret_cast<const std::uint64_t*>(addr_fastfile_magic_signed);
			const auto magic_unsigned = *reinterpret_cast<const std::uint64_t*>(addr_fastfile_magic_unsigned);

			static std::uint8_t* first_pages = nullptr;
			if (!first_pages)
			{
				first_pages = static_cast<std::uint8_t*>(
					VirtualAlloc(nullptr, 97 * sector_size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
			}

			if (!first_pages)
			{
				game::mp::DB_ParseImageFileHeaders();
				return;
			}

			for (int k = 0; k < pending_count; ++k)
			{
				auto& slot = slots[pending_indices[k]];
				console::info("Loading fastfile %s\n", slot.file.name);
				db_fs->vftbl->Read(db_fs, slot.file.handle, 0, sector_size, first_pages + k * sector_size);
			}

			std::uint8_t* bulk_buf = nullptr;
			std::size_t bulk_cap = 0;

			for (int k = 0; k < pending_count; ++k)
			{
				auto& slot = slots[pending_indices[k]];
				auto* page = first_pages + k * sector_size;

				std::uint64_t bytes_read = 0;
				db_fs->vftbl->Tell(db_fs, slot.file.handle, &bytes_read);
				if (bytes_read < 316)
				{
					game::mp::DB_DirtyDiscError();
					continue;
				}

				const auto magic = *reinterpret_cast<const std::uint64_t*>(page);
				if (magic != magic_signed && magic != magic_unsigned)
				{
					game::mp::DB_DirtyDiscError();
					continue;
				}

				alignas(16) std::uint8_t dec_count[16]{};
				aes_ctx.decrypt_block(page + 12, dec_count);
				const auto count = *reinterpret_cast<const std::uint32_t*>(dec_count);
				slot.entry_count = count;

				if (count == 0)
				{
					slot.entries = game::mp::Z_MallocInternal(0);
					if (use_cache)
					{
						pak_header_cache.store(slot.file, 0, nullptr);
					}
					continue;
				}

				const std::size_t table_bytes = static_cast<std::size_t>(count) * 16;
				auto* entries = static_cast<std::uint8_t*>(game::mp::Z_MallocInternal(table_bytes));
				slot.entries = entries;

				constexpr std::size_t header_end = 316;
				const std::size_t in_first_page = bytes_read > header_end
					? std::min<std::size_t>(bytes_read - header_end, table_bytes)
					: 0;
				const std::size_t remaining = table_bytes - in_first_page;

				std::uint8_t* enc_tail = nullptr;
				if (remaining > 0)
				{
					const auto aligned_rem = static_cast<std::size_t>(align_up(remaining, sector_size));
					if (aligned_rem > bulk_cap)
					{
						if (bulk_buf)
						{
							VirtualFree(bulk_buf, 0, MEM_RELEASE);
						}
						bulk_cap = static_cast<std::size_t>(align_up(aligned_rem, 0x10000));
						bulk_buf = static_cast<std::uint8_t*>(
							VirtualAlloc(nullptr, bulk_cap, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
						if (!bulk_buf)
						{
							bulk_cap = 0;
							game::mp::DB_DirtyDiscError();
							continue;
						}
					}

					std::uint64_t tail_read = 0;
					db_fs->vftbl->Read(db_fs, slot.file.handle, sector_size, aligned_rem, bulk_buf);
					db_fs->vftbl->Tell(db_fs, slot.file.handle, &tail_read);
					if (tail_read < remaining)
					{
						game::mp::DB_DirtyDiscError();
						continue;
					}
					enc_tail = bulk_buf;
				}

				for (std::uint32_t e = 0; e < count; ++e)
				{
					const std::size_t off = static_cast<std::size_t>(e) * 16;
					if (off + 16 <= in_first_page)
					{
						aes_ctx.decrypt_block(page + header_end + off, entries + off);
					}
					else if (off >= in_first_page)
					{
						aes_ctx.decrypt_block(enc_tail + (off - in_first_page), entries + off);
					}
					else
					{
						alignas(16) std::uint8_t tmp[16]{};
						const std::size_t part1 = in_first_page - off;
						std::memcpy(tmp, page + header_end + off, part1);
						std::memcpy(tmp + part1, enc_tail, 16 - part1);
						aes_ctx.decrypt_block(tmp, entries + off);
					}
				}

				if (use_cache)
				{
					pak_header_cache.store(slot.file, count, entries);
				}
			}

			if (bulk_buf)
			{
				VirtualFree(bulk_buf, 0, MEM_RELEASE);
			}

			if (use_cache)
			{
				pak_header_cache.flush();
			}

			if (prof)
			{
				profile.pak_ns.fetch_add(ns_since(t0), std::memory_order_relaxed);
				profile.pak_count.fetch_add(static_cast<std::uint32_t>(pending_count), std::memory_order_relaxed);
			}
		}

		zone_prefault_t& zone_prefault = *new zone_prefault_t();

		std::uint64_t pmem_commit_memory_stub(game::PMemRange* range)
		{
			const auto result = pmem_commit_memory_hook.invoke<std::uint64_t>(range);
			if (result)
			{
				console::error("Failed to commit 0x%llX bytes of zone memory at %p (error %lu)\n",
					static_cast<std::uint64_t>(range->blocks) << 16, range->base, GetLastError());
			}
			else if (zone_prefault.loader_id == GetCurrentThreadId())
			{
				zone_prefault.add(range->base, static_cast<std::size_t>(range->blocks) << 16);
			}

			return result;
		}

		std::uint64_t pmem_decommit_memory_stub(const std::uint64_t a1, const std::uint64_t a2,
		                                        const std::uint64_t a3, const std::uint64_t a4)
		{
			zone_prefault.stop();
			return pmem_decommit_memory_hook.invoke<std::uint64_t>(a1, a2, a3, a4);
		}

		zone_pipeline_t& zone_pipeline = *new zone_pipeline_t();

		shader_system_t& shader_sys = *new shader_system_t();

		void load_create_ps_stub(std::uint64_t* bytecode, void* shader)
		{
			if (!shader_sys.defer(game::ASSET_TYPE_PIXELSHADER, bytecode, shader, true))
			{
				game::mp::Load_CreatePixelShaderProgram(bytecode, shader);
			}
		}

		void load_create_vs_stub(std::uint64_t* bytecode, void* shader)
		{
			if (!shader_sys.defer(game::ASSET_TYPE_VERTEXSHADER, bytecode, shader, true))
			{
				game::mp::Load_CreateVertexShaderProgram(bytecode, shader);
			}
		}

		void load_create_hs_stub(std::uint64_t* bytecode, void* shader)
		{
			if (!shader_sys.defer(game::ASSET_TYPE_HULLSHADER, bytecode, shader, true))
			{
				game::mp::Load_CreateHullShaderProgram(bytecode, shader);
			}
		}

		void load_create_ds_stub(std::uint64_t* bytecode, void* shader)
		{
			if (!shader_sys.defer(game::ASSET_TYPE_DOMAINSHADER, bytecode, shader, true))
			{
				game::mp::Load_CreateDomainShaderProgram(bytecode, shader);
			}
		}

		void load_create_cs_stub(std::uint64_t* bytecode, void* shader)
		{
			if (!shader_sys.defer(game::ASSET_TYPE_COMPUTESHADER, bytecode, shader, false))
			{
				game::mp::Load_CreateComputeShaderProgram(bytecode, shader);
			}
		}

		void db_free_x_zone_temp_memory_stub(const char* name, void* zone_mem)
		{
			shader_sys.flush();
			game::mp::DB_FreeXZoneTempMemory(name, zone_mem);
		}

		void db_post_load_x_zone_stub(const int transient_only_load)
		{
			if (!transient_only_load)
			{
				shader_sys.wait_all();
			}
			db_post_load_x_zone_hook.invoke<void>(transient_only_load);
		}

		sound_window_t build_sound_window(game::PackedLoadedSound* const* sounds, const int count,
		                                  const int start_idx, const std::uint64_t max_window_bytes,
		                                  const std::uint64_t file_base_offset = 0)
		{
			const auto* first = sounds[start_idx];
			const int key = make_sound_pak_key(first);

			sound_window_t w{};
			w.first = start_idx;
			w.start_offset = first->offset;
			std::uint64_t window_end = first->offset + first->length;

			int last = start_idx + 1;
			const std::uint64_t max_span = max_window_bytes - sector_size;
			if (first->length <= max_span)
			{
				while (last < count)
				{
					const auto* next = sounds[last];
					if (make_sound_pak_key(next) != key ||
						next->offset < w.start_offset ||
						next->offset > window_end + sound_read_max_gap ||
						std::max(window_end, next->offset + next->length) - w.start_offset > max_span)
					{
						break;
					}
					window_end = std::max(window_end, next->offset + next->length);
					++last;
				}
			}

			w.last = last;
			w.length = window_end - w.start_offset;

			const std::uint64_t abs_start = file_base_offset + w.start_offset;
			w.aligned_offset = align_down(abs_start, sector_size);
			w.skip = abs_start - w.aligned_offset;
			w.aligned_size = align_up(w.skip + w.length, sector_size);
			return w;
		}

		async_sound_reader_t& async_sounds = *new async_sound_reader_t();

		std::uint64_t read_sound_window_sync(game::StreamFile& file, const std::uint64_t offset,
		                                     const std::uint64_t size, char* buffer)
		{
			const auto aligned_offset = align_down(offset, sector_size);
			const auto skip = offset - aligned_offset;
			const auto aligned_size = align_up(skip + size, sector_size);

			const auto db_fs = *game::db_fs;
			db_fs->vftbl->Read(db_fs, file.handle, aligned_offset, aligned_size, buffer);
			std::uint64_t bytes_read = 0;
			db_fs->vftbl->Tell(db_fs, file.handle, &bytes_read);

			return bytes_read > skip ? std::min(bytes_read - skip, size) : 0;
		}

		void read_packed_loaded_sounds_sync(game::PackedLoadedSound* const* sounds, const int count, char* buffer)
		{
			game::StreamFile file{};
			int current_key = -1;
			std::uint64_t total_bytes = 0;

			int i = 0;
			while (i < count)
			{
				auto* first = sounds[i];
				const int key = make_sound_pak_key(first);
				if (key != current_key)
				{
					if (file.handle)
					{
						game::mp::StreamFileClose(&file);
					}

					std::int16_t file_name[0x24]{};
					file_name[0] = first->isLocalized;
					file_name[1] = static_cast<std::int16_t>(first->fileIndex);

					file = {};
					game::mp::StreamFileOpen(&file, file_name);
					current_key = key;
				}

				if (!file.handle)
				{
					++i;
					continue;
				}

				if (first->length > sound_read_window - sector_size)
				{
					std::uint64_t done = 0;
					while (done < first->length)
					{
						const auto piece = std::min(first->length - done, sound_read_window - sector_size);
						const auto abs_off = file.startOffset + first->offset + done;
						const auto got = read_sound_window_sync(file, abs_off, piece, buffer);
						if (!got)
						{
							break;
						}

						std::memcpy(first->dest + done, buffer + (abs_off & sector_mask), got);
						done += got;
						total_bytes += got;
					}

					std::atomic_ref<std::uint16_t>(first->fileIndex).store(0, std::memory_order_release);
					++i;
					continue;
				}

				const auto w = build_sound_window(sounds, count, i, sound_read_window, file.startOffset);
				const auto got = read_sound_window_sync(file, file.startOffset + w.start_offset, w.length, buffer);
				const char* data = buffer + w.skip;

				for (int j = w.first; j < w.last; ++j)
				{
					auto* snd = sounds[j];
					const auto rel = snd->offset - w.start_offset;
					if (rel < got && snd->length)
					{
						const auto copy_len = std::min(snd->length, got - rel);
						std::memcpy(snd->dest, data + rel, copy_len);
						total_bytes += copy_len;
					}
					std::atomic_ref<std::uint16_t>(snd->fileIndex).store(0, std::memory_order_release);
				}

				i = w.last;
			}

			if (file.handle)
			{
				game::mp::StreamFileClose(&file);
			}

			profile.sound_bytes.fetch_add(total_bytes, std::memory_order_relaxed);
		}

		void db_read_packed_loaded_sounds_stub(const int unused)
		{
			if (db_coalesce_sound_reads && !db_coalesce_sound_reads->current.enabled)
			{
				game::mp::DB_ReadPackedLoadedSounds(unused);
				return;
			}

			const auto count = *game::mp::db_packedLoadedSoundCount;
			if (count <= 0)
			{
				return;
			}

			if (is_enabled(db_async_sound_reads) && !game::environment::is_dedi())
			{
				async_sounds.enqueue(*game::g_zoneIndex, game::mp::db_packedLoadedSounds.get(), count);
				return;
			}

			const bool prof = is_enabled(db_profile_loads);
			const auto t0 = prof ? load_clock::now() : load_clock::time_point{};

			async_sounds.ensure_buffers();
			if (!async_sounds.bufs[0])
			{
				game::mp::DB_ReadPackedLoadedSounds(unused);
				return;
			}

			read_packed_loaded_sounds_sync(
				game::mp::db_packedLoadedSounds.get(), count, reinterpret_cast<char*>(async_sounds.bufs[0]));

			if (prof)
			{
				profile.sound_ns.fetch_add(ns_since(t0), std::memory_order_relaxed);
			}
		}

		std::uint64_t sd_start_alias_stub(void* channel, const int index, const unsigned int start_msec)
		{
			if (async_sounds.has_pending() && channel != nullptr)
			{
				auto* alias = *reinterpret_cast<std::uint8_t**>(channel);
				if (alias != nullptr)
				{
					const bool is_ram = static_cast<unsigned int>(index - 0x60) > 0xD;
					const bool is_primed = !is_ram &&
						((*reinterpret_cast<std::uint32_t*>(alias + 0x64) & 0x30000) == 0x30000) &&
						start_msec == 0;

					if (is_ram || is_primed)
					{
						const auto* sound_file = *reinterpret_cast<std::uint8_t* const*>(alias + 0x20);
						if (sound_file != nullptr)
						{
							auto* load_snd = *reinterpret_cast<game::PackedLoadedSound* const*>(sound_file + 0x8);
							if (load_snd != nullptr &&
								std::atomic_ref<std::uint16_t>(load_snd->fileIndex).load(std::memory_order_acquire) != 0)
							{
								return 0xFFFFFFFFULL;
							}
						}
					}
				}
			}

			return sd_start_alias_hook.invoke<std::uint64_t>(channel, index, start_msec);
		}

		void sys_temp_priority_begin_stub(void* temp_priority)
		{
			if (GetCurrentThreadId() == loader_thread.load(std::memory_order_relaxed))
			{
				*reinterpret_cast<void**>(temp_priority) = nullptr;
				*reinterpret_cast<int*>(static_cast<std::uint8_t*>(temp_priority) + 8) = 0;
				return;
			}

			sys_temp_priority_begin_hook.invoke<void>(temp_priority);
		}

		void reset_xblock_state()
		{
			auto* state = reinterpret_cast<xblock_state_t*>(addr_g_lzxDecmpContext);
			state->uncomp_size_left = 0;
			state->current_uncomp_data_size = 0;
			state->current_uncomp_data_ptr = 0;
			state->pending_size = 0;
			state->pending_padding = 0;
			state->header_compressed_size = 0;
			state->header_uncompressed_size = 0;
		}

		void db_load_x_file_stub(const char* name, void* zone, void* memory, const bool flag)
		{
			const bool prefault = is_enabled(db_prefault_zone_memory);
			zone_prefault.armed = prefault;
			zone_prefault.body_left = 0;
			zone_prefault.loader_id = prefault ? GetCurrentThreadId() : 0;
			in_db_load_x_file.store(true, std::memory_order_release);
			if (std::strncmp(current_zone, "techsets_", 9) == 0)
			{
				shader_sys.wait_all();
				shader_sys.compiled_count.store(0, std::memory_order_relaxed);
				strncpy_s(shader_sys.arena_zone, current_zone, _TRUNCATE);
			}
			reset_xblock_state();
			active_read_stage = compute_read_stage();
			zone_prefetch.bind_active(static_cast<db_file_t*>(zone));

			game::mp::DB_LoadXFile(name, zone, memory, flag);

			shader_sys.flush();
			zone_pipeline.stop();
			zone_prefetch.release_active();
			reset_xblock_state();
			in_db_load_x_file.store(false, std::memory_order_release);
			zone_prefault.armed = false;
			zone_prefault.stop();
		}

		unsigned int db_read_x_file_stub(unsigned char* pos, const std::uint64_t size, const int image_copy)
		{
			const bool is_loader = (GetCurrentThreadId() == loader_thread.load(std::memory_order_relaxed));

			if (is_loader && zone_pipeline.active.load(std::memory_order_acquire) && !image_copy)
			{
				const auto cur_c = zone_pipeline.consumed.load(std::memory_order_relaxed);
				const auto rem = zone_pipeline.total_size - cur_c;
				const auto take = static_cast<std::size_t>(std::min<std::uint64_t>(size, rem));
				if (take > 0)
				{
					zone_pipeline.read(pos, take);
				}

				if (cur_c + take >= zone_pipeline.total_size ||
					zone_pipeline.error.load(std::memory_order_acquire))
				{
					zone_pipeline.stop();
					zone_prefault.stop();
				}

				if (size > take)
				{
					return db_read_x_file_hook.invoke<unsigned int>(pos + take, size - take, image_copy);
				}

				return 0;
			}

			const auto result = db_read_x_file_hook.invoke<unsigned int>(pos, size, image_copy);
			if (is_loader && zone_prefault.body_left)
			{
				zone_prefault.body_left -= std::min(size, zone_prefault.body_left);
				if (!zone_prefault.body_left)
				{
					zone_prefault.stop();
				}
			}

			return result;
		}

		unsigned int db_read_xfile_header_stub(unsigned char* pos, const std::uint64_t size, const int image_copy)
		{
			const auto result = db_read_x_file_hook.invoke<unsigned int>(pos, size, image_copy);

			if (size == xfile_header_size && !image_copy)
			{
				const auto body_size = *reinterpret_cast<const std::uint64_t*>(pos);
				if (zone_prefault.armed)
				{
					zone_prefault.armed = false;
					zone_prefault.body_left = body_size;
				}

				auto* g_load = reinterpret_cast<db_load_data_t*>(addr_g_load);
				if (is_enabled(db_parallel_zone_load) &&
					body_size >= zone_pipeline_t::min_zone_bytes &&
					body_size < (1ULL << 36) &&
					g_load->file != nullptr && g_load->file->handle != nullptr &&
					*game::g_compressor == 4)
				{
					zone_pipeline.start(body_size);
				}
			}

			return result;
		}

		bool is_boot_finishing_zone(const char* name)
		{
			return std::strcmp(name, "mp_vlobby_room") == 0 ||
				std::strcmp(name, "mp_vlobby_room_path") == 0 ||
				(std::strncmp(name, "mp_", 3) == 0 &&
					std::strstr(name, "_tr") == nullptr &&
					std::strstr(name, "_load") == nullptr);
		}

		void db_begin_zone_batch_stub(const int count)
		{
			utils::hook::invoke<void>(0x1402C5BB0);
			if (is_enabled(db_prefetch_zones) && count > 1)
			{
				zone_prefetch.enqueue_batch(count);
			}
		}

		void* db_begin_zone_batch_asm()
		{
			return utils::hook::assemble([](utils::hook::assembler& a)
			{
				a.pushad64();
				a.mov(ecx, esi);
				a.call_aligned(db_begin_zone_batch_stub);
				a.popad64();
				a.ret();
			});
		}

		int db_refresh_transient_batch_stub()
		{
			const auto count = utils::hook::invoke<int>(0x1402BE6F0);
			if (is_enabled(db_prefetch_zones) && count > 1)
			{
				zone_prefetch.enqueue_batch(count);
			}
			return count;
		}
	}

	void zone_prefetch_t::ensure_started()
	{
		if (started)
		{
			return;
		}
		started = true;
		std::thread([this]() { worker_loop(); }).detach();
	}

	void zone_prefetch_t::worker_loop()
	{
		struct inflight_t
		{
			HANDLE handle = INVALID_HANDLE_VALUE;
			HANDLE event = nullptr;
			OVERLAPPED ov{};
			std::shared_ptr<prefetched_file_t> entry;
			std::size_t expected_size = 0;
		};

		std::vector<inflight_t> inflight;
		inflight.reserve(max_concurrent_reads);

		auto complete_one = [&](inflight_t& req, const bool wait_io)
		{
			DWORD transferred = 0;
			const bool ok = wait_io &&
				GetOverlappedResult(req.handle, &req.ov, &transferred, TRUE) &&
				transferred == req.expected_size;
			CloseHandle(req.handle);
			CloseHandle(req.event);

			if (ok)
			{
				req.entry->ready.store(true, std::memory_order_release);
			}
			else
			{
				req.entry->data.clear();
				req.entry->data.shrink_to_fit();
				req.entry->failed.store(true, std::memory_order_release);
				std::lock_guard _(mutex);
				if (cached_bytes >= req.expected_size)
				{
					cached_bytes -= req.expected_size;
				}
			}
			cv.notify_all();
		};

		while (true)
		{
			std::pair<std::string, std::string> item;
			{
				std::unique_lock lock(mutex);
				if (queue.empty() && inflight.empty())
				{
					skipped.clear();
				}
				while (queue.empty() && inflight.empty())
				{
					cv.wait(lock, [this] { return !queue.empty(); });
				}

				const auto limit = std::max<std::size_t>(1, max_concurrent_reads);
				if (inflight.size() >= limit || (queue.empty() && !inflight.empty()))
				{
					lock.unlock();
					std::vector<HANDLE> wait_handles;
					wait_handles.reserve(inflight.size());
					for (const auto& req : inflight)
					{
						wait_handles.push_back(req.event);
					}
					const DWORD res = WaitForMultipleObjects(
						static_cast<DWORD>(wait_handles.size()), wait_handles.data(), FALSE, INFINITE);
					const auto idx = (res >= WAIT_OBJECT_0 && res < WAIT_OBJECT_0 + inflight.size())
						? static_cast<std::size_t>(res - WAIT_OBJECT_0)
						: 0;
					auto req = std::move(inflight[idx]);
					inflight.erase(inflight.begin() + static_cast<std::ptrdiff_t>(idx));
					complete_one(req, true);
					continue;
				}

				item = std::move(queue.front());
				queue.pop_front();
				if (skipped.contains(item.first))
				{
					skipped.erase(item.first);
					continue;
				}
			}

			HANDLE h = CreateFileA(item.second.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
				FILE_FLAG_OVERLAPPED | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
			if (h == INVALID_HANDLE_VALUE)
			{
				continue;
			}

			LARGE_INTEGER li{};
			if (!GetFileSizeEx(h, &li) || li.QuadPart <= 0 ||
				static_cast<std::uint64_t>(li.QuadPart) > max_file_bytes)
			{
				CloseHandle(h);
				continue;
			}

			const auto size = static_cast<std::size_t>(li.QuadPart);
			std::shared_ptr<prefetched_file_t> entry;
			{
				std::lock_guard _(mutex);
				if (cache.contains(item.first) || cached_bytes + size > max_cache_bytes)
				{
					CloseHandle(h);
					continue;
				}
				entry = std::make_shared<prefetched_file_t>();
				entry->name = item.first;
				entry->data.resize(size);
				cached_bytes += size;
				cache.emplace(item.first, entry);
			}

			HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
			if (!ev)
			{
				CloseHandle(h);
				std::lock_guard _(mutex);
				cache.erase(item.first);
				cached_bytes -= size;
				continue;
			}

			inflight_t req{};
			req.handle = h;
			req.event = ev;
			req.entry = entry;
			req.expected_size = size;
			req.ov.hEvent = ev;

			const BOOL issued = ReadFile(h, entry->data.data(), static_cast<DWORD>(size), nullptr, &req.ov);
			const DWORD err = issued ? ERROR_SUCCESS : GetLastError();
			if (issued || err == ERROR_IO_PENDING)
			{
				inflight.push_back(std::move(req));
			}
			else
			{
				complete_one(req, false);
			}
		}
	}

	void zone_prefetch_t::enqueue_batch(const int count)
	{
		if (count <= 1)
		{
			return;
		}

		const int max_mb = db_prefetch_max_mb ? std::clamp(db_prefetch_max_mb->current.integer, 1, 64) : 16;
		const int conc = db_prefetch_concurrent ? std::clamp(db_prefetch_concurrent->current.integer, 1, 8) : 1;
		max_file_bytes = static_cast<std::size_t>(max_mb) * 1024 * 1024;
		max_concurrent_reads = static_cast<std::size_t>(conc);

		const auto* list = reinterpret_cast<const std::uint8_t*>(addr_zone_load_list);
		std::vector<std::pair<std::string, std::string>> resolved;
		resolved.reserve(static_cast<std::size_t>(count - 1));

		for (int i = 1; i < count; ++i)
		{
			const char* name = reinterpret_cast<const char*>(list + i * zone_load_entry_size);
			if (!name[0] || std::strcmp(name, "ffotd_mp") == 0 ||
				std::strncmp(name, "cache_", 6) == 0 || std::strncmp(name, "eng_cache_", 10) == 0)
			{
				continue;
			}

			std::string path;
			if (fastfiles::resolve_fastfile_path(std::string(name) + ".ff", true, &path))
			{
				resolved.emplace_back(name, std::move(path));
			}
		}

		if (resolved.empty())
		{
			return;
		}

		{
			std::lock_guard _(mutex);
			ensure_started();
			for (auto& pair : resolved)
			{
				skipped.erase(pair.first);
				if (!cache.contains(pair.first))
				{
					queue.push_back(std::move(pair));
				}
			}
		}
		cv.notify_one();
	}

	void zone_prefetch_t::bind_active(db_file_t* file)
	{
		active_file.reset();
		active_db_file = nullptr;

		if (!file || !file->name[0] || file->dcache_file != 0 || file->memory_buffer != nullptr)
		{
			return;
		}

		std::shared_ptr<prefetched_file_t> entry;
		const bool prof = is_enabled(db_profile_loads);
		const auto t0 = prof ? load_clock::now() : load_clock::time_point{};
		{
			std::unique_lock lock(mutex);
			const auto it = cache.find(file->name);
			if (it == cache.end())
			{
				if (!queue.empty())
				{
					skipped.insert(file->name);
				}
				return;
			}
			entry = it->second;
			cv.wait(lock, [&] {
				return entry->ready.load(std::memory_order_acquire) ||
					entry->failed.load(std::memory_order_acquire);
			});
			cache.erase(it);
			if (cached_bytes >= entry->data.size())
			{
				cached_bytes -= entry->data.size();
			}
		}

		if (entry->ready.load(std::memory_order_acquire) && !entry->data.empty())
		{
			if (prof)
			{
				profile.prefetch_hit.store(true, std::memory_order_relaxed);
				profile.prefetch_wait_ns.fetch_add(ns_since(t0), std::memory_order_relaxed);
			}
			active_file = std::move(entry);
			active_db_file = file;
		}
	}

	void zone_prefetch_t::release_active()
	{
		active_file.reset();
		active_db_file = nullptr;
	}

	void zone_prefetch_t::clear()
	{
		std::lock_guard _(mutex);
		queue.clear();
		cache.clear();
		skipped.clear();
		cached_bytes = 0;
	}

	void worker_pool_t::ensure_started()
	{
		std::lock_guard _(mutex);
		if (started)
		{
			return;
		}

		const auto hw = std::thread::hardware_concurrency();
		const auto base = hw > 1 ? hw - 1 : 2;
		const auto count = std::clamp<std::size_t>(base, 2, max_threads);
		worker_count = count;
		const int prio = thread_priority;
		for (std::size_t i = 0; i < count; ++i)
		{
			std::thread([this, prio]()
			{
				if (prio != THREAD_PRIORITY_NORMAL)
				{
					SetThreadPriority(GetCurrentThread(), prio);
				}
				while (true)
				{
					std::function<void()> job;
					{
						std::unique_lock lock(mutex);
						cv.wait(lock, [this] { return !tasks.empty(); });
						job = std::move(tasks.front());
						tasks.pop_front();
					}
					job();
				}
			}).detach();
		}
		started = true;
	}

	void worker_pool_t::enqueue(std::function<void()> job)
	{
		ensure_started();
		{
			std::lock_guard _(mutex);
			tasks.push_back(std::move(job));
		}
		cv.notify_one();
	}

	void worker_pool_t::dispatch_parallel(const std::size_t count, void* ctx, void (*invoke)(void*, std::size_t))
	{
		if (count <= 1)
		{
			if (count == 1)
			{
				invoke(ctx, 0);
			}
			return;
		}

		ensure_started();

		const std::size_t num_helpers = std::min(worker_count, count - 1);
		parallel_batch_t batch{};
		batch.count = count;
		batch.invoke = invoke;
		batch.ctx = ctx;
		batch.remaining = num_helpers + 1;

		auto run_worker = [&batch]()
		{
			while (true)
			{
				const auto idx = batch.next.fetch_add(1, std::memory_order_relaxed);
				if (idx >= batch.count)
				{
					break;
				}
				batch.invoke(batch.ctx, idx);
			}

			std::lock_guard lock(batch.done_mutex);
			if (--batch.remaining == 0)
			{
				batch.done_cv.notify_one();
			}
		};

		{
			std::lock_guard _(mutex);
			for (std::size_t w = 0; w < num_helpers; ++w)
			{
				tasks.push_front(run_worker);
			}
		}
		cv.notify_all();

		while (true)
		{
			const auto idx = batch.next.fetch_add(1, std::memory_order_relaxed);
			if (idx >= batch.count)
			{
				break;
			}
			batch.invoke(batch.ctx, idx);
		}

		std::unique_lock lock(batch.done_mutex);
		if (--batch.remaining > 0)
		{
			batch.done_cv.wait(lock, [&batch] { return batch.remaining == 0; });
		}
	}

	void aes_ni_ctx_t::init()
	{
		if (initialized)
		{
			return;
		}
		initialized = true;

		int cpu_info[4]{};
		__cpuid(cpu_info, 1);
		if ((cpu_info[2] & (1 << 25)) == 0)
		{
			return;
		}

		const auto* skey = reinterpret_cast<const std::uint8_t*>(addr_rijndael_skey);
		const auto* dK = reinterpret_cast<const std::uint32_t*>(skey + 0xF0);
		const int nr = *reinterpret_cast<const int*>(skey + 0x1E0);
		if (nr != 10 && nr != 12 && nr != 14)
		{
			return;
		}

		rounds = nr;
		for (int r = 0; r <= nr; ++r)
		{
			const auto w0 = _byteswap_ulong(dK[r * 4 + 0]);
			const auto w1 = _byteswap_ulong(dK[r * 4 + 1]);
			const auto w2 = _byteswap_ulong(dK[r * 4 + 2]);
			const auto w3 = _byteswap_ulong(dK[r * 4 + 3]);
			dec_rk[r] = _mm_set_epi32(
				static_cast<int>(w3), static_cast<int>(w2),
				static_cast<int>(w1), static_cast<int>(w0));
		}

		alignas(16) std::uint8_t test_in[16]{
			0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF,
			0xFE, 0xDC, 0xBA, 0x98, 0x76, 0x54, 0x32, 0x10
		};
		alignas(16) std::uint8_t ref_out[16]{};
		alignas(16) std::uint8_t simd_out[16]{};

		if (game::mp::rijndael_ecb_decrypt(test_in, ref_out, skey) != 0)
		{
			return;
		}

		decrypt_block_raw(test_in, simd_out);
		available = (std::memcmp(ref_out, simd_out, 16) == 0);
	}

	void aes_ni_ctx_t::decrypt_block_raw(const std::uint8_t* ct, std::uint8_t* pt) const
	{
		__m128i m = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ct));
		m = _mm_xor_si128(m, dec_rk[0]);
		for (int r = 1; r < rounds; ++r)
		{
			m = _mm_aesdec_si128(m, dec_rk[r]);
		}
		m = _mm_aesdeclast_si128(m, dec_rk[rounds]);
		_mm_storeu_si128(reinterpret_cast<__m128i*>(pt), m);
	}

	void aes_ni_ctx_t::decrypt_block(const std::uint8_t* ct, std::uint8_t* pt) const
	{
		const auto* q = reinterpret_cast<const std::uint64_t*>(ct);
		if (q[0] == 0 && q[1] == 0)
		{
			std::memset(pt, 0, 16);
			return;
		}

		if (available)
		{
			decrypt_block_raw(ct, pt);
		}
		else
		{
			game::mp::rijndael_ecb_decrypt(ct, pt, reinterpret_cast<const void*>(addr_rijndael_skey));
		}
	}

	void zone_prefault_t::add(char* base, const std::size_t size)
	{
		std::lock_guard _(mutex);
		if (!started)
		{
			std::thread([this]() { worker_loop(); }).detach();
			started = true;
		}

		ranges.emplace_back(base, size);
		cv.notify_one();
	}

	void zone_prefault_t::stop()
	{
		loader_id = 0;

		std::unique_lock lock(mutex);
		ranges.clear();
		cancel = true;
		cv.wait(lock, [this] { return !busy; });
		cancel = false;
	}

	void zone_prefault_t::worker_loop()
	{
		while (true)
		{
			std::pair<volatile char*, std::size_t> range{};
			{
				std::unique_lock lock(mutex);
				busy = false;
				cv.notify_all();
				cv.wait(lock, [this] { return !ranges.empty(); });
				range = ranges.front();
				ranges.pop_front();
				busy = true;
			}

			for (std::size_t off = 0; off < range.second && !cancel.load(std::memory_order_relaxed); off += sector_size)
			{
				_InterlockedOr8(const_cast<char*>(range.first + off), 0);
			}
		}
	}

	void zone_pipeline_t::ensure_buffers()
	{
		if (!ring)
		{
			ring = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, ring_size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
		}
		if (!comp_stage)
		{
			comp_stage = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, comp_stage_size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
		}
		if (!wrap_scratch)
		{
			wrap_scratch = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, max_uncomp_block, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
		}
	}

	void zone_pipeline_t::publish_produced(const std::uint64_t new_pos)
	{
		produced.store(new_pos, std::memory_order_seq_cst);
		if (consumer_waiting.load(std::memory_order_seq_cst))
		{
			produced.notify_one();
		}
	}

	bool zone_pipeline_t::refill_raw_stage(db_load_data_t* g_load)
	{
		if (g_load->stream.avail_in > 0)
		{
			return true;
		}
		if (*reinterpret_cast<volatile int*>(addr_g_loadOutstandingRead) == 0)
		{
			return false;
		}

		db_wait_x_file_stage_stub();
		if (g_load->read_size != 0)
		{
			db_read_x_file_stage_stub();
		}
		return g_load->stream.avail_in > 0;
	}

	bool zone_pipeline_t::pull_verified_bytes(std::uint8_t* dst, std::size_t need)
	{
		auto* g_load = reinterpret_cast<db_load_data_t*>(addr_g_load);
		auto* auth = reinterpret_cast<db_auth_state_t*>(addr_g_dbAuthState);

		while (need > 0)
		{
			if (auth->inflate_active == 0)
			{
				if (!refill_raw_stage(g_load))
				{
					return false;
				}
				const auto take = std::min<std::size_t>(need, g_load->stream.avail_in);
				std::memcpy(dst, g_load->stream.next_in, take);
				g_load->stream.next_in += take;
				g_load->stream.avail_in -= static_cast<std::uint32_t>(take);
				g_load->stream.total_in += static_cast<std::uint32_t>(take);
				dst += take;
				need -= take;
				continue;
			}

			while (auth->auth_stream.avail_in == 0)
			{
				// Fast path: verify a batch of full 16 KB chunks in parallel directly inside the raw read stage
				if (auth->accum == 0 && auth->hash_table_index != 0 && auth->block_hash_index >= 1)
				{
					if (g_load->stream.avail_in >= 0x4000)
					{
						const std::size_t chunks_in_stage = g_load->stream.avail_in / 0x4000;
						const std::size_t chunks_in_table = 513 - auth->block_hash_index;
						const std::size_t batch_chunks = std::min(chunks_in_stage, chunks_in_table);

						if (!is_enabled(db_verify_zone_hashes) || batch_chunks >= 4)
						{
							const auto* base = g_load->stream.next_in;
							const std::uint32_t start_idx = auth->block_hash_index - 1;
							const bool verify = is_enabled(db_verify_zone_hashes);

							if (verify)
							{
								const auto prof = is_enabled(db_profile_loads);
								const auto t0 = prof ? load_clock::now() : load_clock::time_point{};
								std::atomic<bool> failed{false};

								worker_pool.parallel_for(batch_chunks, [&](const std::size_t i)
								{
									const auto* expected = auth->block_table + 32 * (start_idx + i);
									const auto* chunk = base + i * 0x4000;
									std::uint8_t digest[32]{};
									if (!compute_sha256_cng(chunk, 0x4000, digest))
									{
										alignas(16) std::uint8_t state[0x100]{};
										game::mp::sha256_init(state);
										game::mp::sha256_process(state, chunk, 0x4000);
										game::mp::sha256_done(state, digest);
									}
									if (std::memcmp(expected, digest, sizeof(digest)) != 0)
									{
										failed.store(true, std::memory_order_relaxed);
									}
								});

								if (prof)
								{
									profile.hash_ns.fetch_add(ns_since(t0), std::memory_order_relaxed);
								}

								if (failed.load(std::memory_order_relaxed))
								{
									return false;
								}
							}

							const auto verified_bytes = static_cast<std::uint32_t>(batch_chunks * 0x4000);
							g_load->stream.next_in += verified_bytes;
							g_load->stream.avail_in -= verified_bytes;
							g_load->stream.total_in += verified_bytes;

							auth->block_hash_index += static_cast<std::uint32_t>(batch_chunks);
							if (auth->block_hash_index == 513)
							{
								++auth->hash_table_index;
								auth->block_hash_index = 0;
							}

							auth->auth_stream.next_in = const_cast<std::uint8_t*>(base);
							auth->auth_stream.avail_in = verified_bytes;
							auth->accum = 0x4000;
							break;
						}
					}
				}

				if (auth->accum < 0x4000)
				{
					if (!refill_raw_stage(g_load))
					{
						return false;
					}
					const auto take = std::min<std::size_t>(0x4000 - auth->accum, g_load->stream.avail_in);
					std::memcpy(auth->in + auth->accum, g_load->stream.next_in, take);
					g_load->stream.next_in += take;
					g_load->stream.avail_in -= static_cast<std::uint32_t>(take);
					g_load->stream.total_in += static_cast<std::uint32_t>(take);
					auth->accum += static_cast<std::uint32_t>(take);
					if (auth->accum < 0x4000)
					{
						continue;
					}
				}

				if (auth->hash_table_index == 0)
				{
					return false;
				}

				if (auth->block_hash_index == 0)
				{
					const auto* expected = auth->master_table + 32 * (auth->hash_table_index - 1);
					if (verify_zone_chunk(expected, auth->in) != 0)
					{
						return false;
					}
					std::memcpy(auth->block_table, auth->in, 0x4000);
					auth->block_hash_index = 1;
					auth->accum = 0;
					continue;
				}

				const auto* expected = auth->block_table + 32 * (auth->block_hash_index - 1);
				if (verify_zone_chunk(expected, auth->in) != 0)
				{
					return false;
				}
				if (++auth->block_hash_index == 513)
				{
					++auth->hash_table_index;
					auth->block_hash_index = 0;
				}

				auth->auth_stream.next_in = auth->in;
				auth->auth_stream.avail_in = 0x4000;
				auth->accum = 0x4000;
			}

			const auto take = std::min<std::size_t>(need, auth->auth_stream.avail_in);
			std::memcpy(dst, auth->auth_stream.next_in, take);
			auth->auth_stream.next_in += take;
			auth->auth_stream.avail_in -= static_cast<std::uint32_t>(take);
			if (auth->auth_stream.avail_in == 0)
			{
				auth->auth_stream.next_in = nullptr;
				auth->accum = 0;
			}
			dst += take;
			need -= take;
		}

		return true;
	}

	void zone_pipeline_t::write_to_ring(const std::uint8_t* src, const std::size_t len, const std::uint64_t pos)
	{
		const auto idx = static_cast<std::size_t>(pos & ring_mask);
		const auto first = std::min(len, ring_size - idx);
		std::memcpy(ring + idx, src, first);
		if (len > first)
		{
			std::memcpy(ring, src + first, len - first);
		}
	}

	void zone_pipeline_t::wait_for_ring_space(const std::uint64_t need)
	{
		const auto cur_p = produced.load(std::memory_order_relaxed);
		while (!cancel.load(std::memory_order_relaxed))
		{
			auto cur_c = consumed.load(std::memory_order_acquire);
			if (ring_size - (cur_p - cur_c) >= need)
			{
				return;
			}

			producer_waiting.store(true, std::memory_order_seq_cst);
			cur_c = consumed.load(std::memory_order_seq_cst);
			if (ring_size - (cur_p - cur_c) < need && !cancel.load(std::memory_order_relaxed))
			{
				consumed.wait(cur_c, std::memory_order_relaxed);
			}
			producer_waiting.store(false, std::memory_order_relaxed);
		}
	}

	void zone_pipeline_t::signal_error()
	{
		error.store(true, std::memory_order_seq_cst);
		produced.notify_all();
	}

	void zone_pipeline_t::run_job()
	{
		auto* g_load = reinterpret_cast<db_load_data_t*>(addr_g_load);
		auto* state = reinterpret_cast<xblock_state_t*>(addr_g_lzxDecmpContext);
		auto* auth = reinterpret_cast<db_auth_state_t*>(addr_g_dbAuthState);
		const auto lz4_fn = game::mp::DB_Block_DecompressLZ4;
		const auto zlib_fn = reinterpret_cast<int (*)(const void*, void*, int, int)>(addr_db_block_decompress_zlib);
		const bool prof = is_enabled(db_profile_loads);

		struct block_desc_t
		{
			std::uint32_t comp_offset;
			std::uint32_t comp_size;
			std::uint32_t uncomp_size;
			std::uint64_t ring_pos;
		};
		block_desc_t batch[max_batch_blocks]{};

		while (!cancel.load(std::memory_order_relaxed))
		{
			const auto cur_p = produced.load(std::memory_order_relaxed);
			if (cur_p >= total_size)
			{
				break;
			}

			const std::uint64_t left = total_size - cur_p;

			if (state->current_uncomp_data_ptr < state->current_uncomp_data_size)
			{
				const std::size_t avail = state->current_uncomp_data_size - state->current_uncomp_data_ptr;
				const auto take = static_cast<std::size_t>(std::min<std::uint64_t>(avail, left));
				wait_for_ring_space(take);
				if (cancel.load(std::memory_order_relaxed))
				{
					break;
				}

				write_to_ring(state->current_uncomp_data + state->current_uncomp_data_ptr, take, cur_p);
				state->current_uncomp_data_ptr += static_cast<std::uint32_t>(take);
				state->uncomp_size_left -= static_cast<std::int64_t>(take);
				publish_produced(cur_p + take);
				continue;
			}

			const bool is_lz4 = (state->decompression_func == lz4_fn);
			const bool is_zlib = (state->decompression_func == zlib_fn);
			const bool can_batch =
				*game::g_compressor == 4 &&
				(is_lz4 || is_zlib) &&
				state->pending_size == 0 &&
				state->header_compressed_size == 0 &&
				state->uncomp_size_left > 0 &&
				left >= max_uncomp_block;

			if (can_batch)
			{
				std::size_t batch_count = 0;
				std::size_t stage_off = 0;
				std::uint64_t batch_uncomp = 0;
				std::int64_t sim_left = state->uncomp_size_left;
				bool ok = true;

				while (batch_count < max_batch_blocks && sim_left > 0 && cur_p + batch_uncomp < total_size)
				{
					std::uint32_t hdr[2]{};
					if (!pull_verified_bytes(reinterpret_cast<std::uint8_t*>(hdr), 8))
					{
						ok = false;
						break;
					}

					const std::uint32_t comp_size = hdr[0];
					const std::uint32_t uncomp_size = hdr[1];
					const std::uint32_t padded = (comp_size + 3u) & ~3u;

					if (comp_size == 0 || padded > max_comp_block || uncomp_size == 0 || uncomp_size > max_uncomp_block ||
						static_cast<std::int64_t>(uncomp_size) > sim_left ||
						cur_p + batch_uncomp + uncomp_size > total_size ||
						stage_off + padded > comp_stage_size)
					{
						std::memcpy(state->pending_data, hdr, 8);
						state->pending_size = 8;
						state->header_compressed_size = 0;
						state->header_uncompressed_size = 0;
						break;
					}

					if (!pull_verified_bytes(comp_stage + stage_off, padded))
					{
						ok = false;
						break;
					}

					batch[batch_count++] = {
						static_cast<std::uint32_t>(stage_off),
						comp_size,
						uncomp_size,
						cur_p + batch_uncomp
					};

					stage_off += padded;
					batch_uncomp += uncomp_size;
					sim_left -= static_cast<std::int64_t>(uncomp_size);
				}

				if (batch_count > 0)
				{
					wait_for_ring_space(batch_uncomp);
					if (cancel.load(std::memory_order_relaxed))
					{
						break;
					}

					const auto t0 = prof ? load_clock::now() : load_clock::time_point{};
					std::atomic<bool> block_failed{false};

					worker_pool.parallel_for(batch_count, [&](const std::size_t idx)
					{
						const auto& b = batch[idx];
						const auto ridx = static_cast<std::size_t>(b.ring_pos & ring_mask);
						const bool wraps = (ridx + b.uncomp_size) > ring_size;
						std::uint8_t* dst = wraps ? wrap_scratch : (ring + ridx);

						const bool ok_block = is_lz4
							? (lz4_fn(comp_stage + b.comp_offset, dst, static_cast<int>(b.comp_size), static_cast<int>(b.uncomp_size)) != 0)
							: decompress_zlib_block_tls(comp_stage + b.comp_offset, dst, static_cast<int>(b.comp_size), static_cast<int>(b.uncomp_size));

						if (!ok_block)
						{
							block_failed.store(true, std::memory_order_relaxed);
							return;
						}

						if (wraps)
						{
							write_to_ring(wrap_scratch, b.uncomp_size, b.ring_pos);
						}
					});

					if (prof)
					{
						if (is_lz4)
						{
							profile.lz4_ns.fetch_add(ns_since(t0), std::memory_order_relaxed);
						}
						else
						{
							profile.zlib_ns.fetch_add(ns_since(t0), std::memory_order_relaxed);
						}
					}

					if (block_failed.load(std::memory_order_relaxed))
					{
						signal_error();
						break;
					}

					state->uncomp_size_left -= static_cast<std::int64_t>(batch_uncomp);
					publish_produced(cur_p + batch_uncomp);
					continue;
				}

				if (!ok)
				{
					signal_error();
					break;
				}
			}

			if (g_load->stream.avail_in == 0 &&
				*reinterpret_cast<volatile int*>(addr_g_loadOutstandingRead) == 0 &&
				state->current_uncomp_data_ptr >= state->current_uncomp_data_size &&
				(auth->inflate_active == 0 || auth->auth_stream.avail_in == 0))
			{
				signal_error();
				break;
			}

			const auto max_fb = (state->decompression_func == nullptr) ? max_uncomp_block : fallback_chunk;
			const auto chunk = static_cast<std::size_t>(std::min<std::uint64_t>(left, max_fb));
			wait_for_ring_space(chunk);
			if (cancel.load(std::memory_order_relaxed))
			{
				break;
			}

			const auto ridx = static_cast<std::size_t>(cur_p & ring_mask);
			const auto contiguous = std::min(chunk, ring_size - ridx);

			const auto fb_t0 = prof ? load_clock::now() : load_clock::time_point{};
			db_read_x_file_hook.invoke<unsigned int>(ring + ridx, contiguous, 0);
			if (prof)
			{
				profile.fallback_ns.fetch_add(ns_since(fb_t0), std::memory_order_relaxed);
				profile.fallback_bytes.fetch_add(contiguous, std::memory_order_relaxed);
			}
			publish_produced(cur_p + contiguous);
		}
	}

	void zone_pipeline_t::worker_loop()
	{
		pipeline_thread_id.store(GetCurrentThreadId(), std::memory_order_release);

		while (true)
		{
			{
				std::unique_lock lock(mutex);
				worker_busy = false;
				cv.notify_all();
				cv.wait(lock, [this] { return running; });
				worker_busy = true;
			}

			run_job();

			{
				std::lock_guard _(mutex);
				running = false;
				worker_busy = false;
				cv.notify_all();
			}
			produced.notify_all();
		}
	}

	void zone_pipeline_t::start(const std::uint64_t body_size)
	{
		ensure_buffers();
		if (!ring || !comp_stage || !wrap_scratch)
		{
			return;
		}

		std::lock_guard _(mutex);
		if (!started)
		{
			std::thread([this]() { worker_loop(); }).detach();
			started = true;
		}

		total_size = body_size;
		cached_produced = 0;
		produced.store(0, std::memory_order_relaxed);
		consumed.store(0, std::memory_order_relaxed);
		producer_waiting.store(false, std::memory_order_relaxed);
		consumer_waiting.store(false, std::memory_order_relaxed);
		cancel.store(false, std::memory_order_relaxed);
		error.store(false, std::memory_order_relaxed);
		active.store(true, std::memory_order_release);
		running = true;
		cv.notify_one();
	}

	void zone_pipeline_t::stop()
	{
		std::unique_lock lock(mutex);
		if (!active.load(std::memory_order_relaxed) && !running && !worker_busy)
		{
			return;
		}

		cancel.store(true, std::memory_order_relaxed);
		active.store(false, std::memory_order_release);
		consumed.store(total_size, std::memory_order_seq_cst);
		consumed.notify_all();
		cv.notify_all();
		cv.wait(lock, [this] { return !running && !worker_busy; });
		cancel.store(false, std::memory_order_relaxed);
	}

	void zone_pipeline_t::read(std::uint8_t* dst, const std::size_t size)
	{
		auto cur_c = consumed.load(std::memory_order_relaxed);
		std::size_t left = size;

		if (cur_c + left <= cached_produced)
		{
			const auto ridx = static_cast<std::size_t>(cur_c & ring_mask);
			const auto first = std::min(left, ring_size - ridx);
			std::memcpy(dst, ring + ridx, first);
			if (left > first)
			{
				std::memcpy(dst + first, ring, left - first);
			}

			consumed.store(cur_c + left, std::memory_order_seq_cst);
			if (producer_waiting.load(std::memory_order_seq_cst))
			{
				consumed.notify_one();
			}
			return;
		}

		while (left > 0)
		{
			auto cur_p = produced.load(std::memory_order_acquire);
			while (cur_p == cur_c)
			{
				if (error.load(std::memory_order_acquire) || !active.load(std::memory_order_acquire))
				{
					return;
				}

				consumer_waiting.store(true, std::memory_order_seq_cst);
				cur_p = produced.load(std::memory_order_seq_cst);
				if (cur_p == cur_c && !error.load(std::memory_order_acquire) && active.load(std::memory_order_acquire))
				{
					produced.wait(cur_p, std::memory_order_relaxed);
					cur_p = produced.load(std::memory_order_acquire);
				}
				consumer_waiting.store(false, std::memory_order_relaxed);
			}

			cached_produced = cur_p;

			const auto avail = static_cast<std::size_t>(cur_p - cur_c);
			const auto take = std::min(left, avail);
			const auto ridx = static_cast<std::size_t>(cur_c & ring_mask);
			const auto first = std::min(take, ring_size - ridx);

			std::memcpy(dst, ring + ridx, first);
			if (take > first)
			{
				std::memcpy(dst + first, ring, take - first);
			}

			dst += take;
			left -= take;
			cur_c += take;
			consumed.store(cur_c, std::memory_order_seq_cst);
			if (producer_waiting.load(std::memory_order_seq_cst))
			{
				consumed.notify_one();
			}
		}
	}

	std::uint8_t* bytecode_arena_t::copy(const void* src, const std::size_t size)
	{
		const auto aligned = static_cast<std::size_t>(align_up(size, 16));
		if (aligned > chunk_size)
		{
			return nullptr;
		}

		if (current_chunk >= chunks.size() || current_offset + aligned > chunk_size)
		{
			if (current_chunk < chunks.size() && current_offset > 0)
			{
				++current_chunk;
			}
			current_offset = 0;

			if (current_chunk >= chunks.size())
			{
				auto* mem = static_cast<std::uint8_t*>(
					VirtualAlloc(nullptr, chunk_size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
				if (!mem)
				{
					return nullptr;
				}
				chunks.push_back(mem);
			}
		}

		auto* dst = chunks[current_chunk] + current_offset;
		current_offset += aligned;
		std::memcpy(dst, src, size);
		return dst;
	}

	void bytecode_arena_t::reset()
	{
		current_chunk = 0;
		current_offset = 0;
	}

	void shader_system_t::compile_sync(const game::XAssetType type, const void* bytecode,
	                         const std::uint32_t size, void** out_prog)
	{
		auto* device = *game::d3d11_device;
		if (!device || !bytecode || size == 0)
		{
			*out_prog = nullptr;
			return;
		}

		switch (type)
		{
		case game::ASSET_TYPE_VERTEXSHADER:
			device->CreateVertexShader(bytecode, size, nullptr, reinterpret_cast<ID3D11VertexShader**>(out_prog));
			break;
		case game::ASSET_TYPE_PIXELSHADER:
			device->CreatePixelShader(bytecode, size, nullptr, reinterpret_cast<ID3D11PixelShader**>(out_prog));
			break;
		case game::ASSET_TYPE_HULLSHADER:
			device->CreateHullShader(bytecode, size, nullptr, reinterpret_cast<ID3D11HullShader**>(out_prog));
			break;
		case game::ASSET_TYPE_DOMAINSHADER:
			device->CreateDomainShader(bytecode, size, nullptr, reinterpret_cast<ID3D11DomainShader**>(out_prog));
			break;
		case game::ASSET_TYPE_COMPUTESHADER:
			device->CreateComputeShader(bytecode, size, nullptr, reinterpret_cast<ID3D11ComputeShader**>(out_prog));
			break;
		default:
			*out_prog = nullptr;
			break;
		}
	}

	void shader_system_t::flush_pending_sync()
	{
		if (!pending.active)
		{
			return;
		}

		const auto p = pending;
		pending.active = false;
		auto** out_prog = reinterpret_cast<void**>(static_cast<std::uint8_t*>(p.temp_shader) + 8);
		compile_sync(p.type, p.bytecode, p.size, out_prog);
	}

	void shader_system_t::flush_staged_batch()
	{
		if (staged_jobs.empty())
		{
			return;
		}

		auto batch = std::make_shared<std::vector<shader_job_t>>(std::move(staged_jobs));
		staged_jobs.clear();
		staged_jobs.reserve(batch_size);

		in_flight.fetch_add(1, std::memory_order_acq_rel);
		shader_pool.enqueue([this, batch = std::move(batch)]()
		{
			for (const auto& job : *batch)
			{
				compile_sync(job.type, job.bytecode, job.size, job.out_prog);
			}

			if (in_flight.fetch_sub(1, std::memory_order_acq_rel) == 1)
			{
				std::lock_guard _(mutex);
				cv.notify_all();
			}
		});
	}

	bool shader_system_t::defer(const game::XAssetType type, std::uint64_t* bytecode_ptr, void* shader, const bool check_renderer)
	{
		if (!is_enabled(db_parallel_shaders) ||
			game::environment::is_dedi() ||
			!in_db_load_x_file.load(std::memory_order_relaxed) ||
			GetCurrentThreadId() != loader_thread.load(std::memory_order_relaxed) ||
			*game::d3d11_device == nullptr ||
			std::strncmp(current_zone, "techsets_", 9) != 0)
		{
			return false;
		}

		if (pending.active)
		{
			flush_pending_sync();
		}

		auto** out_prog = reinterpret_cast<void**>(static_cast<std::uint8_t*>(shader) + 8);
		*out_prog = nullptr;

		if (!bytecode_ptr || *bytecode_ptr == 0)
		{
			return true;
		}

		if (check_renderer)
		{
			const auto* r_load = *reinterpret_cast<game::dvar_t**>(addr_r_loadForRenderer);
			if (!r_load || !r_load->current.enabled)
			{
				return true;
			}
		}

		pending.active = true;
		pending.type = type;
		pending.temp_shader = shader;
		pending.bytecode = reinterpret_cast<const void*>(*bytecode_ptr);
		pending.size = *reinterpret_cast<const std::uint32_t*>(static_cast<std::uint8_t*>(shader) + 24);
		return true;
	}

	void shader_system_t::on_linked(const game::XAssetType type, void* pre_header_data, game::XAssetHeader* post_header)
	{
		if (!pending.active || pending.type != type || pre_header_data != pending.temp_shader)
		{
			return;
		}

		const auto p = pending;
		pending.active = false;

		if (!post_header || !post_header->data)
		{
			return;
		}

		auto* dst = static_cast<std::uint8_t*>(post_header->data);
		auto** out_prog = reinterpret_cast<void**>(dst + 8);
		const void* bc = *reinterpret_cast<const void**>(dst + 16);
		const auto sz = *reinterpret_cast<const std::uint32_t*>(dst + 24);

		if (*out_prog != nullptr || bc != p.bytecode || sz != p.size)
		{
			return;
		}

		compiled_count.fetch_add(1, std::memory_order_relaxed);

		const auto* bc_copy = arena.copy(bc, sz);
		if (!bc_copy)
		{
			compile_sync(type, bc, sz, out_prog);
			return;
		}

		if (staged_jobs.capacity() < batch_size)
		{
			staged_jobs.reserve(batch_size);
		}
		staged_jobs.push_back({type, bc_copy, sz, out_prog});

		if (staged_jobs.size() >= batch_size)
		{
			flush_staged_batch();
		}
	}

	void shader_system_t::flush()
	{
		flush_pending_sync();
		flush_staged_batch();
		if (is_enabled(db_profile_loads) && std::strncmp(current_zone, "techsets_", 9) == 0)
		{
			profile.shaders_compiled.store(compiled_count.load(std::memory_order_relaxed), std::memory_order_relaxed);
		}
	}

	void shader_system_t::wait_all()
	{
		flush_pending_sync();
		flush_staged_batch();

		const bool prof = is_enabled(db_profile_loads);
		if (in_flight.load(std::memory_order_acquire) > 0)
		{
			const auto t0 = prof ? load_clock::now() : load_clock::time_point{};

			std::unique_lock lock(mutex);
			cv.wait(lock, [this] { return in_flight.load(std::memory_order_acquire) == 0; });

			if (prof)
			{
				profile.shader_wait_ns.fetch_add(ns_since(t0), std::memory_order_relaxed);
			}
		}

		arena.reset();
	}

	void async_sound_reader_t::ensure_buffers()
	{
		for (int i = 0; i < 2; ++i)
		{
			if (!bufs[i])
			{
				bufs[i] = static_cast<std::uint8_t*>(
					VirtualAlloc(nullptr, sound_read_window + sector_size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
			}
			if (!ov_events[i])
			{
				ov_events[i] = CreateEventW(nullptr, TRUE, FALSE, nullptr);
			}
		}
	}

	game::DB_IFileSysFile* async_sound_reader_t::open_private_pak(const std::uint8_t is_localized, const std::uint16_t file_index)
	{
		const int loc_idx = is_localized ? 1 : 0;
		if (!pak_tables[loc_idx])
		{
			pak_tables[loc_idx] = static_cast<game::DB_IFileSysFile**>(
				VirtualAlloc(nullptr, 0x10000 * sizeof(game::DB_IFileSysFile*), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
			if (!pak_tables[loc_idx])
			{
				return nullptr;
			}
		}

		return game::mp::StreamFile_OpenPak(pak_tables[loc_idx], 0x10000, 0, file_index, is_localized ? 1 : 0);
	}

	void async_sound_reader_t::close_private_paks()
	{
		const auto db_fs = *game::db_fs;
		for (int loc = 0; loc < 2; ++loc)
		{
			if (!pak_tables[loc])
			{
				continue;
			}
			for (int i = 0; i < 0x10000; ++i)
			{
				if (pak_tables[loc][i] != nullptr)
				{
					db_fs->vftbl->Close(db_fs, pak_tables[loc][i]);
					pak_tables[loc][i] = nullptr;
				}
			}
		}
	}

	void async_sound_reader_t::mark_sound_done(game::PackedLoadedSound* sound)
	{
		std::atomic_ref<std::uint16_t>(sound->fileIndex).store(0, std::memory_order_release);
		std::lock_guard _(mutex);
		queued_set.erase(sound);
	}

	bool async_sound_reader_t::submit_overlapped_read(HANDLE file_handle, const std::uint64_t offset, const std::uint64_t size,
	                                   void* dst, OVERLAPPED& ov, HANDLE ev)
	{
		ResetEvent(ev);
		std::memset(&ov, 0, sizeof(ov));
		ov.Offset = static_cast<DWORD>(offset & 0xFFFFFFFFULL);
		ov.OffsetHigh = static_cast<DWORD>(offset >> 32);
		ov.hEvent = ev;

		if (!ReadFile(file_handle, dst, static_cast<DWORD>(size), nullptr, &ov))
		{
			const auto err = GetLastError();
			return err == ERROR_IO_PENDING || err == ERROR_HANDLE_EOF;
		}
		return true;
	}

	bool async_sound_reader_t::should_yield_to_zone_loads()
	{
		if (zone_loads_in_flight.load(std::memory_order_acquire) > 0)
		{
			return true;
		}

		const auto quiet_ms = initial_boot_done.load(std::memory_order_acquire) ? 2000LL : 6000LL;
		const auto last_end = last_zone_end_ms.load(std::memory_order_acquire);
		return last_end != 0 && (now_ms() - last_end) < quiet_ms;
	}

	void async_sound_reader_t::drain_window_copy(const std::vector<game::PackedLoadedSound*>& sounds,
	                       const sound_window_t& w, const std::uint8_t* buf, const std::uint64_t bytes_read)
	{
		const std::uint64_t got = bytes_read > w.skip ? std::min(bytes_read - w.skip, w.length) : 0;
		const std::uint8_t* data = buf + w.skip;
		for (int j = w.first; j < w.last; ++j)
		{
			auto* snd = sounds[j];
			const auto rel = snd->offset - w.start_offset;
			if (rel < got && snd->length)
			{
				std::memcpy(snd->dest, data + rel, std::min(snd->length, got - rel));
			}
			mark_sound_done(snd);
		}
	}

	void async_sound_reader_t::read_large_sound(const std::shared_ptr<sound_batch_t>& batch,
	                      game::PackedLoadedSound* snd, game::DB_IFileSysFile* handle)
	{
		const auto db_fs = *game::db_fs;
		std::uint64_t done = 0;

		while (done < snd->length && !batch->cancelled.load(std::memory_order_acquire))
		{
			const auto piece = std::min(snd->length - done, async_sound_window - sector_size);
			const auto abs_off = snd->offset + done;
			const auto aligned_off = align_down(abs_off, sector_size);
			const auto skip = abs_off - aligned_off;
			const auto aligned_sz = align_up(skip + piece, sector_size);

			db_fs->vftbl->Read(db_fs, handle, aligned_off, aligned_sz, bufs[0]);
			std::uint64_t bytes_read = 0;
			db_fs->vftbl->Tell(db_fs, handle, &bytes_read);
			const auto got = bytes_read > skip ? std::min(bytes_read - skip, piece) : 0;
			if (!got)
			{
				break;
			}

			std::memcpy(snd->dest + done, bufs[0] + skip, got);
			done += got;
		}
		mark_sound_done(snd);
	}

	void async_sound_reader_t::process_batch(const std::shared_ptr<sound_batch_t>& batch)
	{
		ensure_buffers();
		if (!bufs[0])
		{
			return;
		}

		const auto& sounds = batch->sounds;
		const int count = static_cast<int>(sounds.size());
		const bool can_double_buf = (bufs[1] != nullptr && ov_events[0] != nullptr && ov_events[1] != nullptr);
		const auto db_fs = *game::db_fs;

		int i = 0;
		int current_key = -1;
		game::DB_IFileSysFile* current_handle = nullptr;

		OVERLAPPED ovs[2]{};
		sound_window_t wins[2]{};
		int pending_slot = -1;
		HANDLE pending_handle = INVALID_HANDLE_VALUE;

		auto finish_pending = [&]()
		{
			if (pending_slot < 0)
			{
				return;
			}
			DWORD transferred = 0;
			GetOverlappedResult(pending_handle, &ovs[pending_slot], &transferred, TRUE);
			drain_window_copy(sounds, wins[pending_slot], bufs[pending_slot], transferred);
			pending_slot = -1;
		};

		while (i < count)
		{
			if (batch->cancelled.load(std::memory_order_acquire))
			{
				finish_pending();
				{
					std::lock_guard _(mutex);
					for (int k = i; k < count; ++k)
					{
						queued_set.erase(sounds[k]);
					}
				}
				break;
			}

			if (should_yield_to_zone_loads())
			{
				finish_pending();
				std::unique_lock lock(zone_load_mutex);
				while (should_yield_to_zone_loads() && !batch->cancelled.load(std::memory_order_acquire))
				{
					zone_load_cv.wait_for(lock, std::chrono::milliseconds(200));
				}
				continue;
			}

			auto* first = sounds[i];
			const int key = make_sound_pak_key(first);
			if (key != current_key)
			{
				finish_pending();
				current_handle = open_private_pak(first->isLocalized, first->fileIndex);
				current_key = key;
			}

			if (!current_handle)
			{
				mark_sound_done(first);
				++i;
				continue;
			}

			if (first->length > async_sound_window - sector_size)
			{
				finish_pending();
				read_large_sound(batch, first, current_handle);
				++i;
				continue;
			}

			auto* disk = reinterpret_cast<disk_file_layout_t*>(current_handle);
			const int cur_slot = (pending_slot == 0) ? 1 : 0;
			wins[cur_slot] = build_sound_window(sounds.data(), count, i, async_sound_window);

			if (can_double_buf && disk->handle != INVALID_HANDLE_VALUE && disk->handle != nullptr)
			{
				const bool issued = submit_overlapped_read(
					disk->handle, wins[cur_slot].aligned_offset, wins[cur_slot].aligned_size,
					bufs[cur_slot], ovs[cur_slot], ov_events[cur_slot]);
				finish_pending();

				if (issued)
				{
					pending_slot = cur_slot;
					pending_handle = disk->handle;
				}
				else
				{
					for (int j = wins[cur_slot].first; j < wins[cur_slot].last; ++j)
					{
						mark_sound_done(sounds[j]);
					}
				}
			}
			else
			{
				db_fs->vftbl->Read(db_fs, current_handle, wins[cur_slot].aligned_offset, wins[cur_slot].aligned_size, bufs[cur_slot]);
				std::uint64_t bytes_read = 0;
				db_fs->vftbl->Tell(db_fs, current_handle, &bytes_read);
				drain_window_copy(sounds, wins[cur_slot], bufs[cur_slot], bytes_read);
			}

			i = wins[cur_slot].last;
		}

		finish_pending();
	}

	void async_sound_reader_t::worker_loop()
	{
		if (!SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN))
		{
			SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
		}

		while (true)
		{
			std::shared_ptr<sound_batch_t> batch;
			{
				std::unique_lock lock(mutex);
				active_batch.reset();
				busy = false;
				cv.notify_all();
				if (queue.empty())
				{
					lock.unlock();
					close_private_paks();
					lock.lock();
				}
				cv.wait(lock, [this] { return !queue.empty(); });
				batch = std::move(queue.front());
				queue.pop_front();
				active_batch = batch;
				busy = true;
			}

			process_batch(batch);
			queued_count.fetch_sub(1, std::memory_order_release);
		}
	}

	void async_sound_reader_t::enqueue(const std::uint16_t zone_index, game::PackedLoadedSound* const* sounds, const int count)
	{
		auto batch = std::make_shared<sound_batch_t>();
		batch->zone_index = zone_index;
		batch->sounds.reserve(count);

		std::uint64_t total_bytes = 0;
		{
			std::lock_guard _(mutex);
			if (!started)
			{
				std::thread([this]() { worker_loop(); }).detach();
				started = true;
			}

			for (int i = 0; i < count; ++i)
			{
				auto* snd = sounds[i];
				if (snd && snd->fileIndex != 0 && queued_set.insert(snd).second)
				{
					batch->sounds.push_back(snd);
					total_bytes += snd->length;
				}
			}

			if (batch->sounds.empty())
			{
				return;
			}

			queued_count.fetch_add(1, std::memory_order_release);
			queue.push_back(std::move(batch));
		}

		profile.sound_bg_bytes.fetch_add(total_bytes, std::memory_order_relaxed);
		cv.notify_one();
	}

	void async_sound_reader_t::cancel_and_wait_zones(const unsigned short* unload_zones, const unsigned int unload_count)
	{
		if (queued_count.load(std::memory_order_acquire) == 0)
		{
			return;
		}

		auto matches = [&](const std::uint16_t z) -> bool
		{
			for (unsigned int i = 0; i < unload_count; ++i)
			{
				if (unload_zones[i] == z)
				{
					return true;
				}
			}
			return false;
		};

		std::unique_lock lock(mutex);
		for (auto it = queue.begin(); it != queue.end();)
		{
			if (matches((*it)->zone_index))
			{
				(*it)->cancelled.store(true, std::memory_order_release);
				for (auto* snd : (*it)->sounds)
				{
					queued_set.erase(snd);
				}
				it = queue.erase(it);
				queued_count.fetch_sub(1, std::memory_order_release);
			}
			else
			{
				++it;
			}
		}

		if (active_batch && matches(active_batch->zone_index))
		{
			active_batch->cancelled.store(true, std::memory_order_release);
			const auto target = active_batch;

			lock.unlock();
			{
				std::lock_guard _z(zone_load_mutex);
				zone_load_cv.notify_all();
			}
			lock.lock();
			cv.wait(lock, [&] { return !busy || active_batch != target; });
		}
	}

	bool async_sound_reader_t::has_pending() const
	{
		return queued_count.load(std::memory_order_acquire) > 0;
	}

	void begin_zone_load(const char* zone_name)
	{
		strncpy_s(current_zone, zone_name, _TRUNCATE);

		profile.reset();
		shader_sys.compiled_count.store(0, std::memory_order_relaxed);
		loader_thread = GetCurrentThreadId();
		zone_load_start = load_clock::now();
		last_zone_end_ms.store(now_ms(), std::memory_order_release);
		zone_loads_in_flight.fetch_add(1, std::memory_order_release);
	}

	void end_zone_load()
	{
		last_zone_end_ms.store(now_ms(), std::memory_order_release);
		if (!initial_boot_done.load(std::memory_order_relaxed) && is_boot_finishing_zone(current_zone))
		{
			initial_boot_done.store(true, std::memory_order_release);
		}

		const auto remaining = zone_loads_in_flight.fetch_sub(1, std::memory_order_acq_rel) - 1;
		loader_thread = 0;

		if (remaining <= 0)
		{
			std::lock_guard _(zone_load_mutex);
			zone_load_cv.notify_all();
		}

		const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(load_clock::now() - zone_load_start).count();
		if (is_enabled(db_profile_loads) && ms >= 5)
		{
			const auto io_ms = profile.io_wait_ns.load(std::memory_order_relaxed) / 1'000'000;
			const auto io_mb = profile.io_bytes.load(std::memory_order_relaxed) / (1024.0 * 1024.0);
			const auto hash_ms = profile.hash_ns.load(std::memory_order_relaxed) / 1'000'000;
			const auto lz4_ms = profile.lz4_ns.load(std::memory_order_relaxed) / 1'000'000;
			const auto zlib_ms = profile.zlib_ns.load(std::memory_order_relaxed) / 1'000'000;
			const auto fb_ms = profile.fallback_ns.load(std::memory_order_relaxed) / 1'000'000;
			const auto fb_mb = profile.fallback_bytes.load(std::memory_order_relaxed) / (1024.0 * 1024.0);
			const auto sh_cnt = profile.shaders_compiled.load(std::memory_order_relaxed);
			const auto sh_ms = profile.shader_wait_ns.load(std::memory_order_relaxed) / 1'000'000;
			const auto pak_cnt = profile.pak_count.load(std::memory_order_relaxed);
			const auto pak_ms = profile.pak_ns.load(std::memory_order_relaxed) / 1'000'000;
			const auto snd_ms = profile.sound_ns.load(std::memory_order_relaxed) / 1'000'000;
			const auto snd_mb = profile.sound_bytes.load(std::memory_order_relaxed) / (1024.0 * 1024.0);
			const auto snd_bg_mb = profile.sound_bg_bytes.load(std::memory_order_relaxed) / (1024.0 * 1024.0);

			char extra[160]{};
			int epos = 0;
			if (zlib_ms > 0 || fb_ms >= 5)
			{
				epos += snprintf(extra + epos, sizeof(extra) - epos, ", zlib %llims, fb %llims/%.1fMB", zlib_ms, fb_ms, fb_mb);
			}
			if (profile.prefetch_hit.load(std::memory_order_relaxed))
			{
				const auto pf_ms = profile.prefetch_wait_ns.load(std::memory_order_relaxed) / 1'000'000;
				epos += snprintf(extra + epos, sizeof(extra) - epos, ", pf %llims", pf_ms);
			}

			if (snd_bg_mb > 0.0)
			{
				console::info(
					"Loaded fastfile %s (took %lli ms | io %llims/%.1fMB, hash %llims, lz4 %llims%s, shaders %u/%llims, paks %u/%llims, sounds %llims [bg %.1fMB])\n",
					current_zone, ms, io_ms, io_mb, hash_ms, lz4_ms, extra, sh_cnt, sh_ms, pak_cnt, pak_ms, snd_ms, snd_bg_mb);
			}
			else
			{
				console::info(
					"Loaded fastfile %s (took %lli ms | io %llims/%.1fMB, hash %llims, lz4 %llims%s, shaders %u/%llims, paks %u/%llims, sounds %llims/%.1fMB)\n",
					current_zone, ms, io_ms, io_mb, hash_ms, lz4_ms, extra, sh_cnt, sh_ms, pak_cnt, pak_ms, snd_ms, snd_mb);
			}
		}
		else
		{
			console::info("Loaded fastfile %s (took %lli ms)\n", current_zone, ms);
		}
	}

	bool throttle_streaming()
	{
		return zone_loads_in_flight.load(std::memory_order_relaxed) > 0 &&
			is_enabled(db_throttle_streaming_on_load);
	}

	bool is_zone_loading()
	{
		return zone_loads_in_flight.load(std::memory_order_acquire) > 0;
	}

	void on_asset_linked(const game::XAssetType type, void* pre_header_data,
	                     game::XAssetHeader* post_header, game::XAssetEntry* /*entry*/)
	{
		if (!game::environment::is_sp())
		{
			shader_sys.on_linked(type, pre_header_data, post_header);
		}
	}

	void before_unload_zones(const unsigned short* unload_zones, const unsigned int unload_count)
	{
		if (!game::environment::is_sp())
		{
			shader_sys.wait_all();
			async_sounds.cancel_and_wait_zones(unload_zones, unload_count);
		}
	}

	class component final : public component_interface
	{
	public:
		void post_unpack() override
		{
			if (game::environment::is_sp())
			{
				return;
			}

			db_verify_zone_hashes = dvars::register_bool("db_verifyZoneHashes",
				true, game::DVAR_ARCHIVE, "Verify the SHA-256 of every 16 KB chunk of signed fastfiles while loading");

			db_coalesce_sound_reads = dvars::register_bool("db_coalesceSoundReads",
				true, game::DVAR_ARCHIVE, "Read packed loaded sounds in large batched reads instead of one blocking read per sound");

			db_prefault_zone_memory = dvars::register_bool("db_prefaultZoneMemory",
				true, game::DVAR_ARCHIVE, "Touch newly committed zone memory on a second thread so the loader takes fewer page faults");

			db_throttle_streaming_on_load = dvars::register_bool("db_throttleStreamingOnLoad",
				true, game::DVAR_ARCHIVE, "Pause non-urgent image streaming while a fastfile is loading (faster loads, blurry textures meanwhile)");

			db_large_read_buffers = dvars::register_bool("db_largeReadBuffers",
				true, game::DVAR_ARCHIVE, "Use double-buffered unbuffered read stages instead of 256 KB");

			db_read_stage_mb = dvars::register_int("db_readStageMB",
				2, 1, 16, game::DVAR_ARCHIVE, "Size in MB of each double-buffered fastfile read stage");

			db_prefetch_zones = dvars::register_bool("db_prefetchZones",
				true, game::DVAR_ARCHIVE, "Concurrently prefetch queued small and transient fastfiles off disk");

			db_prefetch_max_mb = dvars::register_int("db_prefetchMaxMB",
				16, 1, 64, game::DVAR_ARCHIVE, "Maximum fastfile size in MB eligible for background prefetch");

			db_prefetch_concurrent = dvars::register_int("db_prefetchConcurrent",
				1, 1, 8, game::DVAR_ARCHIVE, "Maximum concurrent background fastfile prefetch reads");

			shader_pool.thread_priority = THREAD_PRIORITY_BELOW_NORMAL;
			shader_pool.max_threads = 3;

			db_parallel_zone_load = dvars::register_bool("db_parallelZoneLoad",
				true, game::DVAR_ARCHIVE, "Pipeline fastfile reading, hashing, and parallel LZ4 decompression ahead of asset loading");

			db_async_sound_reads = dvars::register_bool("db_asyncSoundReads",
				true, game::DVAR_ARCHIVE, "Stream packed loaded sounds in the background with double-buffered overlapped reads");

			db_parallel_shaders = dvars::register_bool("db_parallelShaders",
				true, game::DVAR_ARCHIVE, "Compile D3D11 shaders in parallel across worker threads during fastfile load");

			db_fast_pak_headers = dvars::register_bool("db_fastPakHeaders",
				true, game::DVAR_ARCHIVE, "Decrypt imagefile pak headers using AES-NI with exact-sized reads");

			db_pak_header_cache = dvars::register_bool("db_pakHeaderCache",
				true, game::DVAR_ARCHIVE, "Cache decrypted imagefile pak headers on disk to avoid HDD seeks on boot");

			db_profile_loads = dvars::register_bool("db_profileLoads",
				true, game::DVAR_ARCHIVE, "Print per-zone timing breakdown (io, hash, lz4, shaders, paks, sounds)");

			large_read_buf = static_cast<std::uint8_t*>(
				VirtualAlloc(nullptr, 2 * max_read_stage, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));

			utils::hook::call(0x1402BF965, db_begin_zone_batch_asm());
			utils::hook::call(0x1402BF9AF, db_refresh_transient_batch_stub);

			// 4 MB double-buffered read stages
			db_read_x_file_stage_hook.create(game::mp::DB_ReadXFileStage, db_read_x_file_stage_stub);
			db_wait_x_file_stage_hook.create(game::mp::DB_WaitXFileStage, db_wait_x_file_stage_stub);

			// streaming coalescing gap and lookahead
			if (*reinterpret_cast<std::uint16_t*>(0x14028E029) == 0x0548 &&
				*reinterpret_cast<std::uint32_t*>(0x14028E02B) == 0x80000)
			{
				utils::hook::set<std::uint32_t>(0x14028E02B, 0x200000);
			}
			if (*reinterpret_cast<std::uint16_t*>(0x1402C694B) == 0x0548 &&
				*reinterpret_cast<std::uint32_t*>(0x1402C694D) == 0x40000)
			{
				utils::hook::set<std::uint32_t>(0x1402C694D, 0x400000);
			}

			// signed zone chunk verification
			utils::hook::jump(0x14028C70C, verify_zone_chunk_stub(0x14028C746), true);
			utils::hook::jump(0x14028C7D1, verify_zone_chunk_stub(0x14028C811), true);

			// imagefile pak header parsing
			utils::hook::call(0x14028DAC5, db_parse_image_file_headers_stub);

			// zone body reads
			utils::hook::call(0x1402C03BD, db_load_x_file_stub); // DB_LoadXFile
			utils::hook::call(0x14028D91A, db_read_xfile_header_stub);
			db_read_x_file_hook.create(game::mp::DB_ReadXFile, db_read_x_file_stub);

			// zone memory prefaulting
			pmem_commit_memory_hook.create(game::mp::PMem_CommitMemory, pmem_commit_memory_stub);
			pmem_decommit_memory_hook.create(game::mp::PMem_DecommitMemory, pmem_decommit_memory_stub);

			// packed loaded sounds
			utils::hook::call(0x1402C0438, db_read_packed_loaded_sounds_stub); // DB_ReadPackedLoadedSounds
			sd_start_alias_hook.create(game::mp::SD_StartAlias, sd_start_alias_stub);

			// parallel shader compilation
			if (!game::environment::is_dedi())
			{
				utils::hook::call(0x14029594D, load_create_ps_stub);
				utils::hook::call(0x140296529, load_create_vs_stub);
				utils::hook::call(0x140294A6D, load_create_hs_stub);
				utils::hook::call(0x14029496D, load_create_ds_stub);
				utils::hook::call(0x14029486D, load_create_cs_stub);
				utils::hook::call(0x14028DA91, db_free_x_zone_temp_memory_stub);
				db_post_load_x_zone_hook.create(0x1402BE3B0, db_post_load_x_zone_stub); // DB_PostLoadXZone
			}

			// skip temp priority syscalls on the db thread
			sys_temp_priority_begin_hook.create(game::mp::Sys_TempPriorityAtLeastNormalBegin, sys_temp_priority_begin_stub);
		}
	};
}

REGISTER_COMPONENT(optimization::component)
