#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <thread>

#include "backend.hpp"
#include "BufferPool.hpp"
#include "Hash.hpp"
#include "LogBuffer.hpp"
#include "Page.hpp"
#include "ReadCache.hpp"

namespace storage_engine {

struct EngineConfig {
    BackendConfig backend_cfg;
    uint64_t      log_pool_bytes;               
    uint64_t      gc_pool_bytes;                
    uint32_t      index_buckets;               
    uint32_t      keep_flushed_pages;           
    uint64_t      cache_pool_bytes = 32ULL << 20; 
};

struct GetReq {
    const void* key{nullptr};
    uint16_t    klen{0};
    void*       val_out{nullptr};
    uint16_t    max_vlen{0};
    uint16_t    actual_vlen{0};
    bool        found{false};
    uint32_t    lat_ns{0};
};

class StorageEngine {
public:
    explicit StorageEngine(const EngineConfig& cfg);
    ~StorageEngine();

    StorageEngine(const StorageEngine&) = delete;
    StorageEngine& operator=(const StorageEngine&) = delete;

    bool put(const void* key, uint16_t klen, const void* val, uint16_t vlen);
    bool del(const void* key, uint16_t klen);
    bool get(const void* key, uint16_t klen,
             void* val_out, uint16_t max_vlen, uint16_t* actual_vlen = nullptr);

    // Batched / sliding-window coroutine-style lookup (up to 24 in-flight NVMe reads/thread)
    uint64_t get_batch(GetReq* reqs, size_t count, bool sample_lat = false);

    void wait_for_flush();

private:
    // State machine: 0=free, 1=claimed, 2=ready, 3=in_flight, 4=done, 5=reclaim_gc
    struct alignas(CACHELINE) ColdReadReq {
        std::atomic<uint64_t> page_no{~0ull};
        std::atomic<uint8_t>  state{0};
        Page*                 page{nullptr};
        uint8_t               buf_idx{1};
    };
    static constexpr uint32_t MAX_COLD_READS = 128;

    void io_worker_loop();
    void drain_flushes(DiskBackend* backend, int& queued, uint32_t lba_size);
    void drain_cold_reads(DiskBackend* backend, int& queued, uint32_t lba_size);
    void maybe_schedule_gc(DiskBackend* backend, int& queued, uint32_t lba_size);
    void compact_page(Page* gc_page);

    uint32_t try_begin_cold_read(uint64_t page_no, uint32_t* out_cache_frame);
    bool finish_cold_read(uint32_t slot, uint64_t page_no, uint32_t offset, uint32_t cache_frame,
                          const void* key, uint16_t klen,
                          void* val_out, uint16_t max_vlen, uint16_t* actual_vlen);
    bool read_cold_record(uint64_t addr, const void* key, uint16_t klen,
                          void* val_out, uint16_t max_vlen, uint16_t* actual_vlen);

    EngineConfig  cfg_;
    Epoch         epoch_;
    BufferPool    log_pool_;
    BufferPool    gc_pool_;
    BufferPool    cache_pool_;
    LogBuffer     log_;
    HashIndex     index_;
    ReadCache     read_cache_;

    Page*         active_gc_page_{nullptr};
    uint64_t      disk_head_page_{0};
    uint64_t      gc_read_page_{0};
    uint32_t      cold_in_flight_{0};
    std::atomic<uint64_t> flush_submitted_addr_{0};

    ColdReadReq           cold_reads_[MAX_COLD_READS];
    Page*                 cold_inflight_page_[MAX_COLD_READS]{};
    alignas(CACHELINE) std::atomic<uint64_t> cold_ready_mask_[2]{0, 0};
    alignas(CACHELINE) std::atomic<uint64_t> cold_reclaim_mask_[2]{0, 0};

    std::atomic<bool> running_{true};
    std::thread       io_thread_;
};

} 