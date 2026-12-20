#pragma once
#include "game/game.hpp"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <immintrin.h>
#include <memory>
#include <mutex>
#include <unordered_set>
#include <vector>

namespace optimization
{
	struct db_z_stream_t
	{
		std::uint8_t* next_in;
		std::uint32_t avail_in;
		std::uint32_t total_in;
		std::uint8_t* next_out;
		std::uint32_t avail_out;
		std::uint32_t total_out;
		char* msg;
		void* state;
		void* zalloc;
		void* zfree;
		void* opaque;
		int data_type;
		std::uint32_t adler;
		std::uint32_t reserved;
	};
	static_assert(sizeof(db_z_stream_t) == 0x58);

	struct db_file_t
	{
		game::DB_IFileSysFile* handle;
		std::uint64_t memory_buffer_size;
		std::uint8_t* memory_buffer;
		std::int64_t dcache_file;
		char name[64];
	};

	struct db_load_data_t
	{
		db_file_t* file;
		std::uint8_t* file_buffer;
		std::uint64_t read_size;
		std::uint64_t completed_size;
		std::uint64_t offset;
		std::uint8_t* start_in;
		int read_error;
		int pad0;
		db_z_stream_t stream;
		int reading_resident;
	};
	static_assert(offsetof(db_load_data_t, stream) == 0x38);
	static_assert(offsetof(db_load_data_t, reading_resident) == 0x90);

	struct db_auth_state_t
	{
		int inflate_active;
		char pad0[0x170];
		std::uint8_t master_table[0x1E8C];
		std::uint8_t block_table[0x4000];
		std::uint32_t hash_table_index;
		std::uint32_t block_hash_index;
		db_z_stream_t auth_stream;
		std::uint32_t accum;
		char pad1[0x8];
		std::uint8_t in[0x4000];
	};
	static_assert(offsetof(db_auth_state_t, master_table) == 0x174);
	static_assert(offsetof(db_auth_state_t, block_table) == 0x2000);
	static_assert(offsetof(db_auth_state_t, hash_table_index) == 0x6000);
	static_assert(offsetof(db_auth_state_t, block_hash_index) == 0x6004);
	static_assert(offsetof(db_auth_state_t, auth_stream) == 0x6008);
	static_assert(offsetof(db_auth_state_t, accum) == 0x6060);
	static_assert(offsetof(db_auth_state_t, in) == 0x606C);

	struct xblock_state_t
	{
		std::int64_t uncomp_size_left;
		std::uint8_t current_uncomp_data[0x10000];
		std::uint32_t current_uncomp_data_size;
		std::uint32_t current_uncomp_data_ptr;
		std::uint8_t pending_data[0x12800];
		std::uint32_t pending_size;
		std::uint32_t pending_padding;
		int (*decompression_func)(const void*, void*, int, int);
		std::uint32_t header_compressed_size;
		std::uint32_t header_uncompressed_size;
	};
	static_assert(offsetof(xblock_state_t, pending_size) == 0x22810);
	static_assert(offsetof(xblock_state_t, decompression_func) == 0x22818);
	static_assert(offsetof(xblock_state_t, header_compressed_size) == 0x22820);
	static_assert(offsetof(xblock_state_t, header_uncompressed_size) == 0x22824);

	struct image_stream_file_t
	{
		db_file_t file;
		std::uint32_t entry_count;
		std::uint32_t pad0;
		void* entries;
		std::uint8_t used;
		char pad1[7];
	};
	static_assert(sizeof(image_stream_file_t) == 0x78);

	struct disk_file_layout_t
	{
		int state;
		int pad;
		HANDLE handle;
		OVERLAPPED overlapped;
	};
	static_assert(offsetof(disk_file_layout_t, handle) == 0x08);
	static_assert(offsetof(disk_file_layout_t, overlapped) == 0x10);

	struct zone_profile_t
	{
		std::atomic<std::int64_t> io_wait_ns{0};
		std::atomic<std::uint64_t> io_bytes{0};
		std::atomic<std::int64_t> hash_ns{0};
		std::atomic<std::int64_t> lz4_ns{0};
		std::atomic<std::int64_t> zlib_ns{0};
		std::atomic<std::int64_t> fallback_ns{0};
		std::atomic<std::uint64_t> fallback_bytes{0};
		std::atomic<std::int64_t> prefetch_wait_ns{0};
		std::atomic<bool> prefetch_hit{false};
		std::atomic<std::int64_t> shader_wait_ns{0};
		std::atomic<std::uint32_t> shaders_compiled{0};
		std::atomic<std::int64_t> pak_ns{0};
		std::atomic<std::uint32_t> pak_count{0};
		std::atomic<std::int64_t> sound_ns{0};
		std::atomic<std::uint64_t> sound_bytes{0};
		std::atomic<std::uint64_t> sound_bg_bytes{0};

		void reset()
		{
			io_wait_ns = 0;
			io_bytes = 0;
			hash_ns = 0;
			lz4_ns = 0;
			zlib_ns = 0;
			fallback_ns = 0;
			fallback_bytes = 0;
			prefetch_wait_ns = 0;
			prefetch_hit = false;
			shader_wait_ns = 0;
			shaders_compiled = 0;
			pak_ns = 0;
			pak_count = 0;
			sound_ns = 0;
			sound_bytes = 0;
			sound_bg_bytes = 0;
		}
	};

	struct shader_job_t
	{
		game::XAssetType type;
		const std::uint8_t* bytecode;
		std::uint32_t size;
		void** out_prog;
	};

	struct pending_shader_t
	{
		bool active = false;
		game::XAssetType type = game::ASSET_TYPE_PIXELSHADER;
		void* temp_shader = nullptr;
		const void* bytecode = nullptr;
		std::uint32_t size = 0;
	};

	struct sound_window_t
	{
		int first = 0;
		int last = 0;
		std::uint64_t start_offset = 0;
		std::uint64_t length = 0;
		std::uint64_t aligned_offset = 0;
		std::uint64_t aligned_size = 0;
		std::uint64_t skip = 0;
	};

	struct sound_batch_t
	{
		std::uint16_t zone_index = 0;
		std::atomic<bool> cancelled{false};
		std::vector<game::PackedLoadedSound*> sounds;
	};

	struct worker_pool_t
	{
		struct parallel_batch_t
		{
			std::atomic<std::size_t> next{0};
			std::size_t remaining = 0;
			std::size_t count = 0;
			void (*invoke)(void*, std::size_t) = nullptr;
			void* ctx = nullptr;
			std::mutex done_mutex;
			std::condition_variable done_cv;
		};

		std::mutex mutex;
		std::condition_variable cv;
		std::deque<std::function<void()>> tasks;
		std::size_t worker_count = 0;
		bool started = false;
		int thread_priority = THREAD_PRIORITY_NORMAL;
		std::size_t max_threads = 8;

		void ensure_started();

		void enqueue(std::function<void()> job);

		void dispatch_parallel(std::size_t count, void* ctx, void (*invoke)(void*, std::size_t));

		template <typename Fn>
		void parallel_for(const std::size_t count, Fn&& fn)
		{
			auto thunk = [](void* ctx, const std::size_t idx)
			{
				(*static_cast<std::remove_reference_t<Fn>*>(ctx))(idx);
			};
			dispatch_parallel(count, &fn, thunk);
		}
	};

	struct aes_ni_ctx_t
	{
		alignas(16) __m128i dec_rk[15]{};
		int rounds = 0;
		bool initialized = false;
		bool available = false;

		void init();

		void decrypt_block_raw(const std::uint8_t* ct, std::uint8_t* pt) const;

		void decrypt_block(const std::uint8_t* ct, std::uint8_t* pt) const;
	};

	struct zone_prefault_t
	{
		std::mutex mutex;
		std::condition_variable cv;
		std::deque<std::pair<volatile char*, std::size_t>> ranges;
		bool started = false;
		bool busy = false;
		bool armed = false;
		std::uint64_t body_left = 0;
		std::atomic_bool cancel{false};
		std::atomic<DWORD> loader_id{0};

		void add(char* base, const std::size_t size);

		void stop();

	private:
		void worker_loop();
	};

	struct zone_pipeline_t
	{
		static constexpr std::size_t ring_size = 32 * 1024 * 1024;
		static constexpr std::size_t ring_mask = ring_size - 1;
		static constexpr std::uint64_t min_zone_bytes = 2 * 1024 * 1024;
		static constexpr std::size_t fallback_chunk = 1024 * 1024;
		static constexpr std::size_t max_batch_blocks = 32;
		static constexpr std::size_t max_comp_block = 0x12800;
		static constexpr std::size_t max_uncomp_block = 0x10000;
		static constexpr std::size_t comp_stage_size = max_batch_blocks * max_comp_block;

		std::uint8_t* ring = nullptr;
		std::uint8_t* comp_stage = nullptr;
		std::uint8_t* wrap_scratch = nullptr;

		std::mutex mutex;
		std::condition_variable cv;
		bool started = false;
		bool running = false;
		bool worker_busy = false;

		std::atomic<bool> active{false};
		std::atomic<bool> cancel{false};
		std::atomic<bool> error{false};

		std::uint64_t total_size = 0;
		std::uint64_t cached_produced = 0;
		std::atomic<std::uint64_t> produced{0};
		std::atomic<std::uint64_t> consumed{0};
		std::atomic<bool> producer_waiting{false};
		std::atomic<bool> consumer_waiting{false};

		void ensure_buffers();

		void publish_produced(const std::uint64_t new_pos);

		bool refill_raw_stage(db_load_data_t* g_load);

		bool pull_verified_bytes(std::uint8_t* dst, std::size_t need);

		void write_to_ring(const std::uint8_t* src, const std::size_t len, const std::uint64_t pos);

		void wait_for_ring_space(const std::uint64_t need);

		void signal_error();

		void run_job();

		void worker_loop();

		void start(const std::uint64_t body_size);

		void stop();

		void read(std::uint8_t* dst, const std::size_t size);
	};

	struct bytecode_arena_t
	{
		static constexpr std::size_t chunk_size = 4 * 1024 * 1024;

		std::vector<std::uint8_t*> chunks;
		std::size_t current_chunk = 0;
		std::size_t current_offset = 0;

		std::uint8_t* copy(const void* src, const std::size_t size);

		void reset();
	};

	struct shader_system_t
	{
		static constexpr std::size_t batch_size = 32;

		pending_shader_t pending;
		bytecode_arena_t arena;
		std::vector<shader_job_t> staged_jobs;
		std::mutex mutex;
		std::condition_variable cv;
		std::atomic<int> in_flight{0};
		std::atomic<std::uint32_t> compiled_count{0};
		char arena_zone[256]{};

		static void compile_sync(const game::XAssetType type, const void* bytecode,
		                         const std::uint32_t size, void** out_prog);

		void flush_pending_sync();

		void flush_staged_batch();

		void flush();

		bool defer(const game::XAssetType type, std::uint64_t* bytecode_ptr, void* shader, const bool check_renderer);

		void on_linked(const game::XAssetType type, void* pre_header_data, game::XAssetHeader* post_header);

		void wait_all();
	};

	struct async_sound_reader_t
	{
		std::mutex mutex;
		std::condition_variable cv;
		std::deque<std::shared_ptr<sound_batch_t>> queue;
		std::shared_ptr<sound_batch_t> active_batch;
		std::unordered_set<game::PackedLoadedSound*> queued_set;
		bool started = false;
		bool busy = false;
		std::atomic<int> queued_count{0};

		game::DB_IFileSysFile** pak_tables[2]{};
		std::uint8_t* bufs[2]{};
		HANDLE ov_events[2]{};

		void ensure_buffers();

		game::DB_IFileSysFile* open_private_pak(const std::uint8_t is_localized, const std::uint16_t file_index);

		void close_private_paks();

		void mark_sound_done(game::PackedLoadedSound* sound);

		static bool submit_overlapped_read(HANDLE file_handle, const std::uint64_t offset, const std::uint64_t size,
		                                   void* dst, OVERLAPPED& ov, HANDLE ev);

		static bool should_yield_to_zone_loads();

		void drain_window_copy(const std::vector<game::PackedLoadedSound*>& sounds,
		                       const sound_window_t& w, const std::uint8_t* buf, const std::uint64_t bytes_read);

		void read_large_sound(const std::shared_ptr<sound_batch_t>& batch,
		                      game::PackedLoadedSound* snd, game::DB_IFileSysFile* handle);

		void process_batch(const std::shared_ptr<sound_batch_t>& batch);

		void worker_loop();

		void enqueue(const std::uint16_t zone_index, game::PackedLoadedSound* const* sounds, const int count);

		void cancel_and_wait_zones(const unsigned short* unload_zones, const unsigned int unload_count);

		bool has_pending() const;
	};

	struct prefetched_file_t
	{
		std::string name;
		std::vector<std::uint8_t> data;
		std::atomic<bool> ready{false};
		std::atomic<bool> failed{false};
	};

	struct zone_prefetch_t
	{
		std::mutex mutex;
		std::condition_variable cv;
		std::unordered_map<std::string, std::shared_ptr<prefetched_file_t>> cache;
		std::unordered_set<std::string> skipped;
		std::deque<std::pair<std::string, std::string>> queue;
		std::size_t cached_bytes = 0;
		std::size_t max_cache_bytes = 128 * 1024 * 1024;
		std::size_t max_file_bytes = 16 * 1024 * 1024;
		std::size_t max_concurrent_reads = 1;
		bool started = false;

		std::shared_ptr<prefetched_file_t> active_file;
		db_file_t* active_db_file = nullptr;

		void ensure_started();
		void worker_loop();
		void enqueue_batch(int count);
		void bind_active(db_file_t* file);
		void release_active();
		void clear();
	};

	void begin_zone_load(const char* zone_name);
	void end_zone_load();
	bool throttle_streaming();
	bool is_zone_loading();
	void on_asset_linked(game::XAssetType type, void* pre_header_data, game::XAssetHeader* post_header, game::XAssetEntry* entry);
	void before_unload_zones(const unsigned short* unload_zones, unsigned int unload_count);
}
