#pragma once

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <memory>

#include "BufferPool.hpp"
#include "LogBuffer.hpp"
#include "Page.hpp"

namespace storage_engine {

struct alignas(CACHELINE) CacheSlot {
    std::atomic<uint64_t>        seq{0};       // 0 = empty, odd = DMA in flight, even (>0) = valid
    std::atomic<uint64_t>        page_no{~0ull};
    mutable std::atomic<uint8_t> clock_bit{0};
};

class ReadCache {
public:
    static constexpr uint32_t WAYS = 4;

    explicit ReadCache(BufferPool& pool)
        : base_(static_cast<uint8_t*>(pool.base)),
          num_frames_(static_cast<uint32_t>(pool.pool_sz >> PAGE_SHIFT)),
          num_sets_(num_frames_ / WAYS),
          set_mask_(num_sets_ - 1),
          slots_(std::make_unique<CacheSlot[]>(num_frames_)),
          clock_hands_(std::make_unique<std::atomic<uint8_t>[]>(num_sets_)) {

        assert(base_ != nullptr);
        assert(num_sets_ >= 1 && (num_sets_ & (num_sets_ - 1)) == 0 &&
               "cache_pool_bytes / PAGE_SIZE must be a power of two >= 4");
               
        for (uint32_t i = 0; i < num_sets_; i++) {
            clock_hands_[i].store(0, std::memory_order_relaxed);
        }
    }

    ReadCache(const ReadCache&) = delete;
    ReadCache& operator=(const ReadCache&) = delete;

    // Lock-free optimistic read using per-slot seqlock
    bool try_read(uint64_t addr, const void* key, uint16_t klen,
                  void* val_out, uint16_t max_vlen, uint16_t* actual_vlen) const noexcept {
        const uint64_t pn  = addr >> PAGE_SHIFT;
        const uint32_t off = static_cast<uint32_t>(addr & (PAGE_SIZE - 1));
        if (off + sizeof(RecordHeader) + klen > PAGE_SIZE) return false;

        const uint32_t base_frame = (static_cast<uint32_t>(pn) & set_mask_) * WAYS;

        for (uint32_t w = 0; w < WAYS; w++) {
            const uint32_t f = base_frame + w;
            const CacheSlot& s = slots_[f];

            const uint64_t seq1 = s.seq.load(std::memory_order_acquire);
            if (seq1 == 0 || (seq1 & 1ull)) continue; // Empty or DMA in flight
            if (s.page_no.load(std::memory_order_relaxed) != pn) continue;

            const uint8_t* page_ptr = frame_ptr(f);

            RecordHeader hdr;
            std::memcpy(&hdr, page_ptr + off, sizeof(RecordHeader));
            if (hdr.key_len != klen) continue;
            if (off + sizeof(RecordHeader) + klen + hdr.val_len > PAGE_SIZE) continue;

            if (std::memcmp(page_ptr + off + sizeof(RecordHeader), key, klen) != 0) {
                continue;
            }

            if (val_out && max_vlen > 0) {
                std::memcpy(val_out,
                            page_ptr + off + sizeof(RecordHeader) + klen,
                            std::min<uint16_t>(hdr.val_len, max_vlen));
            }

            // Seqlock validation: ensure the frame wasn't evicted while we copied
            std::atomic_thread_fence(std::memory_order_acquire);
            if (s.seq.load(std::memory_order_relaxed) != seq1) continue;

            // Test-and-set clock bit to avoid cache-line writes when already hot
            if (s.clock_bit.load(std::memory_order_relaxed) == 0) {
                s.clock_bit.store(1, std::memory_order_relaxed);
            }

            if (actual_vlen) *actual_vlen = hdr.val_len;
            return true;
        }
        return false;
    }

    // Lock a victim frame in the 4-way set for direct NVMe DMA (buf_idx = 2)
    Page* acquire_slot(uint64_t pn, uint32_t* out_frame) noexcept {
        const uint32_t set_idx    = static_cast<uint32_t>(pn) & set_mask_;
        const uint32_t base_frame = set_idx * WAYS;

        for (uint32_t attempt = 0; attempt < 2 * WAYS; attempt++) {
            const uint8_t hand = clock_hands_[set_idx].fetch_add(1, std::memory_order_relaxed) % WAYS;
            const uint32_t f   = base_frame + hand;
            CacheSlot& s       = slots_[f];

            uint64_t cur_seq = s.seq.load(std::memory_order_acquire);
            if (cur_seq & 1ull) continue; // Pin: another DMA is currently writing this slot

            if (cur_seq != 0 && s.clock_bit.load(std::memory_order_relaxed) != 0) {
                s.clock_bit.store(0, std::memory_order_relaxed); // Second chance
                continue;
            }

            // Transition seq from even -> odd (pins slot for in-flight NVMe DMA)
            if (s.seq.compare_exchange_strong(
                    cur_seq, cur_seq + 1,
                    std::memory_order_acq_rel, std::memory_order_relaxed)) {
                s.page_no.store(~0ull, std::memory_order_relaxed);
                *out_frame = f;
                return reinterpret_cast<Page*>(frame_ptr(f));
            }
        }
        return nullptr; // All 4 ways in this set currently have in-flight DMAs
    }

    // Publish the frame after NVMe DMA completes
    void complete_load(uint32_t frame, uint64_t pn) noexcept {
        CacheSlot& s = slots_[frame];
        s.page_no.store(pn, std::memory_order_relaxed);
        s.clock_bit.store(1, std::memory_order_relaxed);
        s.seq.fetch_add(1, std::memory_order_release); // odd -> even (valid)
    }

    // Abort an acquired slot if the page header magic was invalid
    void cancel_load(uint32_t frame) noexcept {
        CacheSlot& s = slots_[frame];
        s.page_no.store(~0ull, std::memory_order_relaxed);
        s.clock_bit.store(0, std::memory_order_relaxed);
        s.seq.store(0, std::memory_order_release); // Reset to empty
    }

private:
    uint8_t* frame_ptr(uint32_t frame) const noexcept {
        return base_ + (static_cast<size_t>(frame) << PAGE_SHIFT);
    }

    uint8_t*  base_;
    uint32_t  num_frames_;
    uint32_t  num_sets_;
    uint32_t  set_mask_;
    std::unique_ptr<CacheSlot[]>            slots_;
    std::unique_ptr<std::atomic<uint8_t>[]> clock_hands_;
};

} // namespace storage_engine