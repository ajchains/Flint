#include "StorageEngine.hpp"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstring>
#include <memory>

namespace storage_engine {

namespace {

constexpr int      MAX_FLUSH_BATCH = 64;  
constexpr int      MAX_POLL_BATCH  = 128; 
constexpr uint32_t FIBER_WINDOW    = 24;  

inline void cpu_relax() noexcept {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#else
    std::this_thread::yield();
#endif
}

inline Page* untag_page(Page* p) noexcept {
    return reinterpret_cast<Page*>(reinterpret_cast<uintptr_t>(p) & ~uintptr_t(0xFFFu));
}

struct IoThreadCtx {
    DiskBackend* backend{nullptr};
    uint32_t     lba_size{0};
    uint32_t*    in_flight_io{nullptr};
};
thread_local IoThreadCtx tl_io{};
thread_local uint32_t    tl_slot_cursor = 0;

} // namespace

StorageEngine::StorageEngine(const EngineConfig& cfg)
    : cfg_(cfg),
      epoch_(),
      log_pool_(PAGE_SIZE, static_cast<int>(cfg.log_pool_bytes)),
      gc_pool_(PAGE_SIZE, static_cast<int>(cfg.gc_pool_bytes)),
      cache_pool_(PAGE_SIZE, static_cast<int>(cfg.cache_pool_bytes)),
      log_(log_pool_, epoch_, /*start_page=*/0),
      index_(cfg.index_buckets),
      read_cache_(cache_pool_),
      io_thread_(&StorageEngine::io_worker_loop, this) {}

StorageEngine::~StorageEngine() {
    running_.store(false, std::memory_order_release);
    if (io_thread_.joinable()) {
        io_thread_.join();
    }
}

bool StorageEngine::put(const void* key, uint16_t klen, const void* val, uint16_t vlen) {
    const uint32_t rec_bytes = sizeof(RecordHeader) + klen + vlen;
    assert(rec_bytes <= MAX_RECORD_BYTES);

    const uint64_t h = hash64(key, klen);

    EpochGuard guard(epoch_);

    auto lk = index_.lookup(h);
    if (lk.found) {
        const uint64_t safe_mutable_floor =
            flush_submitted_addr_.load(std::memory_order_acquire) +
            (static_cast<uint64_t>(MAX_FLUSH_BATCH) << PAGE_SHIFT);
        if (lk.addr >= safe_mutable_floor) {
            if (const uint8_t* cptr = log_.read(lk.addr)) {
                auto* ptr = const_cast<uint8_t*>(cptr);
                const auto* hdr = reinterpret_cast<const RecordHeader*>(ptr);
                if (hdr->key_len == klen && hdr->val_len == vlen &&
                    std::memcmp(ptr + sizeof(RecordHeader), key, klen) == 0) {
                    std::memcpy(ptr + sizeof(RecordHeader) + klen, val, vlen);
                    return true;
                }
            }
        }
    }

    LogBuffer::Reservation res;
    while ((res = log_.allocate(rec_bytes)).status == LogBuffer::Status::RETRY) {
        epoch_.refresh();
        cpu_relax();
    }

    auto* hdr = reinterpret_cast<RecordHeader*>(res.ptr);
    hdr->key_len = klen;
    hdr->val_len = vlen;
    std::memcpy(res.ptr + sizeof(RecordHeader), key, klen);
    std::memcpy(res.ptr + sizeof(RecordHeader) + klen, val, vlen);

    log_.commit(res);

    return index_.upsert(h, res.addr, rec_bytes);
}

bool StorageEngine::del(const void* key, uint16_t klen) {
    const uint32_t rec_bytes = sizeof(RecordHeader) + klen;
    assert(rec_bytes <= MAX_RECORD_BYTES);

    EpochGuard guard(epoch_);

    LogBuffer::Reservation res;
    while ((res = log_.allocate(rec_bytes)).status == LogBuffer::Status::RETRY) {
        epoch_.refresh();
        cpu_relax();
    }

    auto* hdr = reinterpret_cast<RecordHeader*>(res.ptr);
    hdr->key_len = klen;
    hdr->val_len = 0;
    std::memcpy(res.ptr + sizeof(RecordHeader), key, klen);

    log_.commit(res);

    const uint64_t h = hash64(key, klen);
    return index_.remove(h, res.addr, rec_bytes);
}

bool StorageEngine::get(const void* key, uint16_t klen,
                        void* val_out, uint16_t max_vlen, uint16_t* actual_vlen) {
    const uint64_t h = hash64(key, klen);

    uint64_t addr = 0;
    {
        //Tier 1: LogBuffer RAM
        EpochGuard guard(epoch_);
        auto lk = index_.lookup(h);
        if (!lk.found) return false;
        addr = lk.addr;

        // Tier 1: Hot LogBuffer RAM (addr >= head)
        if (const uint8_t* ptr = log_.read(addr)) {
            const auto* hdr = reinterpret_cast<const RecordHeader*>(ptr);
            if (hdr->key_len != klen) return false;
            if (std::memcmp(ptr + sizeof(RecordHeader), key, klen) != 0) return false;

            if (actual_vlen) *actual_vlen = hdr->val_len;
            if (val_out && max_vlen > 0) {
                std::memcpy(val_out,
                            ptr + sizeof(RecordHeader) + klen,
                            std::min<uint16_t>(hdr->val_len, max_vlen));
            }
            return true;
        }
    }

    // Tier 2: Read-OnlyCache 
    if (read_cache_.try_read(addr, key, klen, val_out, max_vlen, actual_vlen)) {
        return true;
    }

    // Tier 3: Cold NVMe Read 
    return read_cold_record(addr, key, klen, val_out, max_vlen, actual_vlen);
}

uint32_t StorageEngine::try_begin_cold_read(uint64_t page_no, uint32_t* out_cache_frame) {
    *out_cache_frame = ~0u;

    // 1. Claim a slot first (bounded scan, never spin forever)
    uint32_t slot = tl_slot_cursor & (MAX_COLD_READS - 1);
    uint32_t tries = 0;
    for (;;) {
        uint8_t expected = 0;
        if (cold_reads_[slot].state.compare_exchange_strong(
                expected, 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            break;
        }
        slot = (slot + 1) & (MAX_COLD_READS - 1);
        if (++tries == MAX_COLD_READS) return ~0u;
    }
    tl_slot_cursor = (slot + 1) & (MAX_COLD_READS - 1);

    // 2. Only now pin a cache frame (may be nullptr -> fall back to gc_pool page)
    Page* dma_dst = read_cache_.acquire_slot(page_no, out_cache_frame);

    cold_reads_[slot].page    = dma_dst;
    cold_reads_[slot].buf_idx = (dma_dst != nullptr) ? 2 : 1;
    cold_reads_[slot].page_no.store(page_no, std::memory_order_relaxed);
    cold_reads_[slot].state.store(2, std::memory_order_release);

    cold_ready_mask_[slot >> 6].fetch_or(1ULL << (slot & 63), std::memory_order_release);
    return slot;
}

bool StorageEngine::finish_cold_read(uint32_t slot, uint64_t page_no, uint32_t offset,
                                     uint32_t cache_frame, const void* key, uint16_t klen,
                                     void* val_out, uint16_t max_vlen, uint16_t* actual_vlen) {
    Page* p = cold_reads_[slot].page;
    const auto* hdr = reinterpret_cast<const RecordHeader*>(
        reinterpret_cast<const uint8_t*>(p) + offset);

    bool matched = false;
    if (p->hdr.magic == PAGE_MAGIC) {
        if (hdr->key_len == klen &&
            std::memcmp(reinterpret_cast<const uint8_t*>(hdr + 1), key, klen) == 0) {
            if (actual_vlen) *actual_vlen = hdr->val_len;
            if (val_out && max_vlen > 0) {
                std::memcpy(val_out,
                            reinterpret_cast<const uint8_t*>(hdr + 1) + klen,
                            std::min<uint16_t>(hdr->val_len, max_vlen));
            }
            matched = true;
        }
        if (cache_frame != ~0u) {
            read_cache_.complete_load(cache_frame, page_no);
        }
    } else if (cache_frame != ~0u) {
        read_cache_.cancel_load(cache_frame);
    }

    if (cache_frame != ~0u) {
        cold_reads_[slot].page = nullptr;
        cold_reads_[slot].page_no.store(~0ull, std::memory_order_relaxed);
        cold_reads_[slot].state.store(0, std::memory_order_release);
    } else {
        cold_reads_[slot].state.store(5, std::memory_order_release);
        cold_reclaim_mask_[slot >> 6].fetch_or(1ULL << (slot & 63), std::memory_order_release);
    }

    return matched;
}

bool StorageEngine::read_cold_record(uint64_t addr, const void* key, uint16_t klen,
                                     void* val_out, uint16_t max_vlen, uint16_t* actual_vlen) {
    const uint64_t page_no = addr >> PAGE_SHIFT;
    const uint32_t offset  = static_cast<uint32_t>(addr & (PAGE_SIZE - 1));

    uint32_t cache_frame = ~0u;
    uint32_t slot;
    while ((slot = try_begin_cold_read(page_no, &cache_frame)) == ~0u) cpu_relax();

    while (cold_reads_[slot].state.load(std::memory_order_acquire) != 4) {
        cpu_relax();
    }

    return finish_cold_read(slot, page_no, offset, cache_frame,
                            key, klen, val_out, max_vlen, actual_vlen);
}

uint64_t StorageEngine::get_batch(GetReq* reqs, size_t count, bool sample_lat) {
    using Clock = std::chrono::steady_clock;

    struct ColdFiber {
        size_t            req_idx;
        uint64_t          page_no;
        uint32_t          offset;
        uint32_t          slot;
        uint32_t          cache_frame;
        Clock::time_point t0;
    };

    ColdFiber fibers[FIBER_WINDOW];
    uint32_t  active_fibers = 0;
    uint64_t  total_found   = 0;

    auto reap_fibers = [&](bool wait_for_one) {
        while (active_fibers > 0) {
            bool reaped_any = false;
            for (uint32_t f = 0; f < active_fibers; ) {
                const uint32_t s = fibers[f].slot;
                if (cold_reads_[s].state.load(std::memory_order_acquire) == 4) {
                    GetReq& r = reqs[fibers[f].req_idx];
                    r.found = finish_cold_read(
                        s, fibers[f].page_no, fibers[f].offset, fibers[f].cache_frame,
                        r.key, r.klen, r.val_out, r.max_vlen, &r.actual_vlen);
                    total_found += r.found;

                    if (sample_lat) {
                        auto t1 = Clock::now();
                        r.lat_ns = static_cast<uint32_t>(
                            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - fibers[f].t0).count());
                    }

                    fibers[f] = fibers[--active_fibers];
                    reaped_any = true;
                } else {
                    f++;
                }
            }
            if (!wait_for_one || reaped_any) break;
            cpu_relax();
        }
    };

    for (size_t i = 0; i < count; i++) {
        if (active_fibers > 0 && (i & 7) == 0) {
            reap_fibers(/*wait_for_one=*/false);
        }

        Clock::time_point t0{};
        if (sample_lat) t0 = Clock::now();

        GetReq& r = reqs[i];
        const uint64_t h = hash64(r.key, r.klen);

        uint64_t addr = 0;
        bool in_log = false;
        {
            EpochGuard guard(epoch_);
            auto lk = index_.lookup(h);
            if (!lk.found) {
                r.found = false;
                if (sample_lat) {
                    r.lat_ns = static_cast<uint32_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count());
                }
                continue;
            }
            addr = lk.addr;

            // Tier 1: Hot LogBuffer RAM
            if (const uint8_t* ptr = log_.read(addr)) {
                const auto* hdr = reinterpret_cast<const RecordHeader*>(ptr);
                if (hdr->key_len == r.klen &&
                    std::memcmp(ptr + sizeof(RecordHeader), r.key, r.klen) == 0) {
                    r.actual_vlen = hdr->val_len;
                    if (r.val_out && r.max_vlen > 0) {
                        std::memcpy(r.val_out,
                                    ptr + sizeof(RecordHeader) + r.klen,
                                    std::min<uint16_t>(hdr->val_len, r.max_vlen));
                    }
                    r.found = true;
                    total_found++;
                } else {
                    r.found = false;
                }
                in_log = true;
            }
        }

        if (in_log) {
            if (sample_lat) {
                r.lat_ns = static_cast<uint32_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count());
            }
            continue;
        }

        // Tier 2: Warm ReadCache RAM
        if (read_cache_.try_read(addr, r.key, r.klen, r.val_out, r.max_vlen, &r.actual_vlen)) {
            r.found = true;
            total_found++;
            if (sample_lat) {
                r.lat_ns = static_cast<uint32_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count());
            }
            continue;
        }

        // Tier 3: Cold NVMe Miss -> Suspend into sliding-window fiber ring
        if (active_fibers == FIBER_WINDOW) {
            reap_fibers(/*wait_for_one=*/true);
        }

        const uint64_t page_no = addr >> PAGE_SHIFT;
        const uint32_t offset  = static_cast<uint32_t>(addr & (PAGE_SIZE - 1));
        uint32_t cache_frame   = ~0u;
        uint32_t slot;
        while ((slot = try_begin_cold_read(page_no, &cache_frame)) == ~0u) {
            if (active_fibers > 0) reap_fibers(/*wait_for_one=*/true);
            else cpu_relax();
        }

        fibers[active_fibers++] = {i, page_no, offset, slot, cache_frame, t0};
    }

    while (active_fibers > 0) {
        reap_fibers(/*wait_for_one=*/true);
    }

    return total_found;
}

void StorageEngine::wait_for_flush() {
    log_.seal_current_page();
    const uint64_t mutable_bytes = ((cfg_.keep_flushed_pages * 3) / 4) << PAGE_SHIFT;
    for (;;) {
        const uint64_t ro = log_.read_only();
        const uint64_t target = (ro > mutable_bytes) ? (ro - mutable_bytes) : 0;
        if (log_.flushed_until() >= target) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void StorageEngine::io_worker_loop() {
    std::unique_ptr<DiskBackend> backend(
        DiskBackend::create(cfg_.backend_cfg, log_pool_, gc_pool_, cache_pool_));
    assert(backend != nullptr && "Failed to initialize DiskBackend");

    const uint32_t lba_size = backend->get_lba_size();
    Completion completions[MAX_POLL_BATCH];

    auto is_log_frame = [this](const Page* p) noexcept -> bool {
        const auto addr = reinterpret_cast<uintptr_t>(p);
        const auto base = reinterpret_cast<uintptr_t>(log_pool_.base);
        return addr >= base && (addr - base) < log_pool_.pool_sz;
    };

    uint32_t in_flight_io = 0;
    uint32_t idle_spins   = 0;

    tl_io = {backend.get(), lba_size, &in_flight_io};

    while (running_.load(std::memory_order_relaxed)) {
        int queued = 0;

        if ((cold_reclaim_mask_[0].load(std::memory_order_relaxed) |
             cold_reclaim_mask_[1].load(std::memory_order_relaxed)) != 0) {
            for (uint32_t w = 0; w < 2; w++) {
                uint64_t m = cold_reclaim_mask_[w].exchange(0, std::memory_order_acquire);
                while (m != 0) {
                    uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(m));
                    m &= (m - 1);
                    uint32_t i = (w << 6) | bit;
                    if (cold_reads_[i].state.load(std::memory_order_acquire) == 5) {
                        gc_pool_.free_page(cold_reads_[i].page);
                        cold_reads_[i].page = nullptr;
                        cold_reads_[i].page_no.store(~0ull, std::memory_order_relaxed);
                        cold_reads_[i].state.store(0, std::memory_order_release);
                    }
                }
            }
        }

        // Prioritize foreground cold reads ahead of background flushes
        drain_cold_reads(backend.get(), queued, lba_size);
        drain_flushes(backend.get(), queued, lba_size);
        maybe_schedule_gc(backend.get(), queued, lba_size);

        if (queued > 0) {
            backend->submit();
            in_flight_io += static_cast<uint32_t>(queued);
        }

        int reaped = (in_flight_io > 0) ? backend->poll(completions, MAX_POLL_BATCH) : 0;
        Page* pending_gc_page = nullptr;

        for (int i = 0; i < reaped; i++) {
            assert(completions[i].res >= 0 && "NVMe I/O error");
            in_flight_io--;

            Page* page = untag_page(completions[i].page);
            if (is_log_frame(page)) {
                log_.on_flush_complete(log_.page_no_of(page));
            } else if (page == active_gc_page_) {
                active_gc_page_ = nullptr;
                pending_gc_page = page;
            } else {
                for (uint32_t s = 0; s < MAX_COLD_READS; s++) {
                    if (cold_inflight_page_[s] == page) {
                        cold_inflight_page_[s] = nullptr;
                        if (cold_in_flight_ > 0) cold_in_flight_--;
                        cold_reads_[s].state.store(4, std::memory_order_release);
                        break;
                    }
                }
            }
        }

        // log_.reclaim(cfg_.keep_flushed_pages);
        const uint64_t mutable_pages   = (cfg_.keep_flushed_pages * 3) / 4;
        const uint64_t immutable_pages = cfg_.keep_flushed_pages - mutable_pages;
        log_.reclaim(immutable_pages);

        if (pending_gc_page != nullptr) {
            compact_page(pending_gc_page);
            gc_pool_.free_page(pending_gc_page);
            disk_head_page_++;
        }

        if (queued == 0 && reaped == 0) {
            if (in_flight_io == 0 && ++idle_spins > 1000) {
                std::this_thread::sleep_for(std::chrono::microseconds(50));
            } else {
                cpu_relax();
            }
        } else {
            idle_spins = 0;
        }
    }

    // shutdown
    log_.seal_current_page();
    cold_in_flight_ = 0;
    for (;;) {
        int queued = 0;
        drain_flushes(backend.get(), queued, lba_size);
        if (queued > 0) {
            backend->submit();
            in_flight_io += static_cast<uint32_t>(queued);
        }

        int reaped = (in_flight_io > 0) ? backend->poll(completions, MAX_POLL_BATCH) : 0;
        for (int i = 0; i < reaped; i++) {
            assert(completions[i].res >= 0);
            in_flight_io--;

            Page* page = untag_page(completions[i].page);
            if (is_log_frame(page)) {
                log_.on_flush_complete(log_.page_no_of(page));
            } else if (page == active_gc_page_) {
                active_gc_page_ = nullptr;
                gc_pool_.free_page(page);
            }
        }

        log_.reclaim(cfg_.keep_flushed_pages);

        if (queued == 0 && reaped == 0 && in_flight_io == 0 &&
            log_.flushed_until() == log_.read_only()) {
            break;
        }
        cpu_relax();
    }
}

void StorageEngine::drain_flushes(DiskBackend* backend, int& queued, uint32_t lba_size) {
    const bool is_running = running_.load(std::memory_order_relaxed);
    const uint64_t mutable_pages = is_running ? ((cfg_.keep_flushed_pages * 3) / 4) : 0;

    const uint64_t ro_pages        = log_.read_only() >> PAGE_SHIFT;
    const uint64_t submitted_pages = flush_submitted_addr_.load(std::memory_order_relaxed) >> PAGE_SHIFT;

    // Keep the newest `mutable_pages` sealed pages unflushed in RAM
    if (ro_pages <= submitted_pages + mutable_pages) {
        return;
    }
    uint64_t flushable_budget = ro_pages - (submitted_pages + mutable_pages);

    if (cold_in_flight_ > 0 && is_running) {
        const uint64_t runway_pages = (log_.num_frames() > cfg_.keep_flushed_pages)
            ? (log_.num_frames() - cfg_.keep_flushed_pages)
            : (log_.num_frames() >> 1);
        // flushable_budget already excludes mutable_pages; hold off writes while >50% runway is free
        if (flushable_budget < (runway_pages >> 1)) {
            return;
        }
    }

    uint64_t flush_pn = 0;
    while (queued < MAX_FLUSH_BATCH && flushable_budget > 0) {
        Page* page = log_.next_flushable(&flush_pn);
        if (!page) break;

        flush_submitted_addr_.store((flush_pn + 1) << PAGE_SHIFT, std::memory_order_release);
        flushable_budget--;

        uint64_t lba = log_.lba_of(flush_pn, lba_size, cfg_.backend_cfg.nlba);
        while (backend->prepare_io(lba, page, Op::WRITE, 1, /*buf_idx=*/0) == -EAGAIN) {
            backend->submit();
        }
        queued++;
    }
}

void StorageEngine::drain_cold_reads(DiskBackend* backend, int& queued, uint32_t lba_size) {
    if ((cold_ready_mask_[0].load(std::memory_order_relaxed) |
         cold_ready_mask_[1].load(std::memory_order_relaxed)) == 0) {
        return;
    }

    for (uint32_t w = 0; w < 2 && queued < MAX_POLL_BATCH; w++) {
        uint64_t m = cold_ready_mask_[w].exchange(0, std::memory_order_acquire);
        if (m == 0) continue;
        uint64_t retry_mask = 0;

        while (m != 0) {
            uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(m));
            uint64_t mask_bit = 1ULL << bit;
            m &= ~mask_bit;

            if (queued >= MAX_POLL_BATCH) {
                retry_mask |= mask_bit | m;
                break;
            }

            uint32_t s = (w << 6) | bit;
            if (cold_reads_[s].state.load(std::memory_order_acquire) != 2) {
                continue;
            }

            Page* buf       = cold_reads_[s].page;
            uint8_t buf_idx = cold_reads_[s].buf_idx;

            if (!buf) {
                buf = gc_pool_.get_page();
                if (!buf) {
                    retry_mask |= mask_bit;
                    continue;
                }
                cold_reads_[s].page    = buf;
                cold_reads_[s].buf_idx = 1;
                buf_idx                = 1;
            }

            uint64_t pn = cold_reads_[s].page_no.load(std::memory_order_relaxed);
            cold_inflight_page_[s] = buf;
            cold_in_flight_++;
            cold_reads_[s].state.store(3, std::memory_order_release);

            uint64_t lba = log_.lba_of(pn, lba_size, cfg_.backend_cfg.nlba);
            while (backend->prepare_io(lba, buf, Op::READ, 1, buf_idx) == -EAGAIN) {
                backend->submit();
            }
            queued++;
        }

        if (retry_mask != 0) {
            cold_ready_mask_[w].fetch_or(retry_mask, std::memory_order_release);
        }
    }
}

void StorageEngine::maybe_schedule_gc(DiskBackend* backend, int& queued, uint32_t lba_size) {
    if (queued >= MAX_FLUSH_BATCH || active_gc_page_ != nullptr || cold_in_flight_ > 0) return;

    const uint64_t active_frames = (log_.tail() - log_.safe_head()) >> PAGE_SHIFT;
    if (active_frames + (log_.num_frames() >> 2) >= log_.num_frames()) {
        return;
    }

    const uint64_t head_page = log_.head() >> PAGE_SHIFT;
    if (gc_read_page_ >= head_page) return;

    const uint64_t on_disk_bytes = (head_page > disk_head_page_)
        ? ((head_page - disk_head_page_) << PAGE_SHIFT)
        : 0;
    const uint64_t dead = index_.dead_bytes();

    // Only compact when dead bytes exceed 25% of on-disk data
    const bool paced_trigger = (on_disk_bytes > 0) && (dead * 4 > on_disk_bytes);
    if (!paced_trigger) return;

    if (Page* gc_buf = gc_pool_.get_page()) {
        active_gc_page_ = gc_buf;
        uint64_t lba = log_.lba_of(gc_read_page_++, lba_size, cfg_.backend_cfg.nlba);
        while (backend->prepare_io(lba, gc_buf, Op::READ, 1, /*buf_idx=*/1) == -EAGAIN) {
            backend->submit();
        }
        queued++;
    }
}

void StorageEngine::compact_page(Page* gc_page) {
    if (gc_page->hdr.magic != PAGE_MAGIC) return;

    auto is_log_frame = [this](const Page* p) noexcept -> bool {
        const auto addr = reinterpret_cast<uintptr_t>(p);
        const auto base = reinterpret_cast<uintptr_t>(log_pool_.base);
        return addr >= base && (addr - base) < log_pool_.pool_sz;
    };

    const uint64_t mutable_pages   = (cfg_.keep_flushed_pages * 3) / 4;
    const uint64_t immutable_pages = cfg_.keep_flushed_pages - mutable_pages;

    const uint64_t page_no = gc_page->hdr.seq_no;
    const uint32_t limit   = gc_page->hdr.used_bytes;
    uint32_t off           = sizeof(PageHeader);
    uint32_t reclaimed_dead = 0;

    for (uint16_t i = 0; i < gc_page->hdr.record_count && off < limit; i++) {
        const uint64_t old_addr = (page_no << PAGE_SHIFT) | off;
        const auto* rec = reinterpret_cast<const RecordHeader*>(
            reinterpret_cast<const uint8_t*>(gc_page) + off);
        const uint32_t rec_bytes = sizeof(RecordHeader) + rec->key_len + rec->val_len;

        const uint8_t* key_ptr = reinterpret_cast<const uint8_t*>(rec + 1);
        const uint64_t h = hash64(key_ptr, rec->key_len);

        auto lk = index_.lookup(h);
        if (lk.found && lk.addr == old_addr) {
            LogBuffer::Reservation res;
            while ((res = log_.allocate(rec_bytes)).status == LogBuffer::Status::RETRY) {
                int q = 0;
                drain_flushes(tl_io.backend, q, tl_io.lba_size);
                if (q > 0) {
                    tl_io.backend->submit();
                    *tl_io.in_flight_io += static_cast<uint32_t>(q);
                }
                if (*tl_io.in_flight_io > 0) {
                    Completion cqe;
                    if (tl_io.backend->poll(&cqe, 1) > 0) {
                        assert(cqe.res >= 0);
                        (*tl_io.in_flight_io)--;
                        Page* p = untag_page(cqe.page);
                        if (is_log_frame(p)) {
                            log_.on_flush_complete(log_.page_no_of(p));
                        } else {
                            for (uint32_t s = 0; s < MAX_COLD_READS; s++) {
                                if (cold_inflight_page_[s] == p) {
                                    cold_inflight_page_[s] = nullptr;
                                    if (cold_in_flight_ > 0) cold_in_flight_--;
                                    cold_reads_[s].state.store(4, std::memory_order_release);
                                    break;
                                }
                            }
                        }
                    }
                }
                log_.reclaim(immutable_pages);
                cpu_relax();
            }

            std::memcpy(res.ptr, rec, rec_bytes);
            log_.commit(res);
            index_.relocate_if_live(h, old_addr, res.addr, rec_bytes);
        } else {
            reclaimed_dead += rec_bytes;
        }

        off += rec_bytes;
    }

    index_.sub_dead_bytes(reclaimed_dead);
}

} // namespace storage_engine