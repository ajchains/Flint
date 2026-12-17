#pragma once

// FASTER-style hybrid log buffer: one shared circular slab of 4 KB frames.
//
//   disk only | in memory, flushed | sealed / flushing | open (mutable)
//             ^head                ^flushed_until      ^read_only   ^tail
//
// Logical address = byte offset into the log.
//   page_no = addr >> 12      offset = addr & 4095
//   frame   = page_no & (num_frames - 1)      (num_frames is a power of two)
//
// Invariant: head <= flushed_until <= read_only <= tail
//
// Threading model
//   * Any number of worker threads call allocate()/commit()/read().
//   * Exactly one I/O thread owns the io_uring ring (SINGLE_ISSUER) and calls
//     next_flushable()/on_flush_complete()/reclaim().
//   * Workers must be inside an Epoch (EpochGuard) while they touch log memory.
//
// Not included here (goes in LogBuffer.cpp): the implementations.

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

#include "BufferPool.hpp"   
#include "Page.hpp"         

namespace storage_engine {

constexpr uint32_t MAX_THREADS = 128;
constexpr uint32_t CACHELINE   = 64;
constexpr uint32_t PAGE_SHIFT  = 12;
static_assert((1u << PAGE_SHIFT) == PAGE_SIZE);

constexpr uint32_t MAX_RECORD_BYTES = PAGE_SIZE - sizeof(PageHeader);

class Epoch {
public:
    using Action = std::function<void()>;

    Epoch();

    void enter();                 
    void exit();
    void refresh();               
    void defer(Action fn);        
    void drain();                 

private:
    struct alignas(CACHELINE) Slot {
        std::atomic<uint64_t> local{0};   
    };
    struct Pending {
        uint64_t epoch;
        Action   fn;
    };

    uint64_t compute_safe() const;        

    std::atomic<uint64_t> current_{1};
    std::atomic<uint64_t> safe_{0};
    Slot                  slots_[MAX_THREADS];

    std::mutex            pending_mu_;    
    std::vector<Pending>  pending_;
};

class EpochGuard {
public:
    explicit EpochGuard(Epoch& e) : e_(e) { e_.enter(); }
    ~EpochGuard() { e_.exit(); }
    EpochGuard(const EpochGuard&) = delete;
    EpochGuard& operator=(const EpochGuard&) = delete;
private:
    Epoch& e_;
};


enum class PageState : uint8_t {
    FREE,       // frame not holding a live page
    OPEN,       // accepting appends
    SEALED,     // no more appends, waiting for in-flight writers / flush
    FLUSHING,   // write submitted to the device
    FLUSHED     // durable; stays in memory as a clean cached page until head passes it
};

struct alignas(CACHELINE) FrameMeta {
    std::atomic<uint64_t>  page_no{~0ull};      
    std::atomic<uint32_t>  committed{0};        
    std::atomic<uint32_t>  filled{0};            
    std::atomic<uint32_t>  record_count{0};
    std::atomic<PageState> state{PageState::FREE};
};


class LogBuffer {
public:
    enum class Status { OK, RETRY };

    struct Reservation {
        Status   status;
        uint64_t addr;     
        uint8_t* ptr;      
        uint32_t size;     
    };

    LogBuffer(BufferPool& pool, Epoch& epoch, uint64_t start_page = 0);


    Reservation allocate(uint32_t rec_bytes);
    void commit(const Reservation& r);
    const uint8_t* read(uint64_t addr) const;
    bool seal_current_page();

    Page* next_flushable(uint64_t* page_no);
    void on_flush_complete(uint64_t page_no);

    void reclaim(uint32_t keep_flushed_pages);

    uint64_t page_no_of(const Page* p) const {
        return meta_[frame_of_ptr(p)].page_no.load(std::memory_order_acquire);
    }
    
    uint64_t lba_of(uint64_t page_no, uint32_t lba_size, uint64_t num_lbas) const {
        const uint64_t lbas_per_page  = PAGE_SIZE / lba_size;
        const uint64_t max_disk_pages = num_lbas / lbas_per_page;
        return (page_no % max_disk_pages) * lbas_per_page;
    }

    uint64_t head()          const { return head_.load(std::memory_order_acquire); }
    uint64_t safe_head()     const { return safe_head_.load(std::memory_order_acquire); }
    uint64_t flushed_until() const { return flushed_until_.load(std::memory_order_acquire); }
    uint64_t read_only()     const { return read_only_.load(std::memory_order_acquire); }
    uint64_t tail() const {
        uint64_t t = tail_.load(std::memory_order_acquire);
        return ((t >> 32) << PAGE_SHIFT) | std::min<uint32_t>(uint32_t(t), PAGE_SIZE);
    }

    uint32_t num_frames() const { return num_frames_; }

    LogBuffer(const LogBuffer&) = delete;
    LogBuffer& operator=(const LogBuffer&) = delete;

private:

    static constexpr uint32_t first_offset() { return sizeof(PageHeader); }

    bool try_advance_page(uint64_t page);

    bool can_open(uint64_t page_no) const;
    void open_page(uint64_t page_no);
    void seal_page(uint64_t page_no, uint32_t filled);

    uint32_t frame_of(uint64_t page_no) const { return uint32_t(page_no) & frame_mask_; }
    uint32_t frame_of_ptr(const Page* p) const {
        return uint32_t(reinterpret_cast<const uint8_t*>(p) - base_) >> PAGE_SHIFT;
    }
    Page* frame_ptr(uint64_t page_no) const {
        return reinterpret_cast<Page*>(base_ + (size_t(frame_of(page_no)) << PAGE_SHIFT));
    }

    static void fetch_max(std::atomic<uint64_t>& a, uint64_t v) {
        uint64_t cur = a.load(std::memory_order_relaxed);
        while (cur < v && !a.compare_exchange_weak(cur, v, std::memory_order_acq_rel)) {}
    }

    Epoch&    epoch_;
    uint8_t*  base_;                       
    uint32_t  num_frames_;
    uint32_t  frame_mask_;
    std::unique_ptr<FrameMeta[]> meta_;    

    alignas(CACHELINE) std::atomic<uint64_t> tail_;            // (page << 32) | offset
    alignas(CACHELINE) std::atomic<uint64_t> read_only_;       // page-aligned addr
    alignas(CACHELINE) std::atomic<uint64_t> flushed_until_;   // page-aligned addr
    alignas(CACHELINE) std::atomic<uint64_t> head_;            // readers: addr >= head => in memory
    alignas(CACHELINE) std::atomic<uint64_t> safe_head_;       // frames below this are reusable

    
    alignas(CACHELINE) uint64_t next_flush_page_;
};

}  // namespace storage_engine
