#pragma once 

#include "LogBuffer.hpp"
#include <cassert>
#include "./third_party/xxhash.h"

namespace storage_engine {

inline uint64_t hash64(const void* data, size_t len) noexcept {
    uint64_t h = XXH3_64bits(data, len);
    return (h!=0) ? h: 1ull;
}

struct IndexSlot { 
    std::atomic<uint64_t> key_hash{0};
    std::atomic<uint64_t> entry{~0ull};
};

struct alignas(CACHELINE) HashBucket {
    IndexSlot slots[4];
};
static_assert(sizeof(HashBucket) == CACHELINE);

class HashIndex {
public:
    static constexpr uint64_t EMPTY_ENTRY = ~0ull;
    static constexpr uint64_t ADDR_MASK = (1ull << 48) - 1;
    static constexpr uint64_t SIZE_SHIFT = 48;
    static constexpr uint64_t SIZE_MASK = 0xFFFull;
    static constexpr uint64_t TOMBSTONE_BIT = 1ull << 63;

    struct LookupResult {
        bool found;
        uint64_t addr;
        uint32_t rec_bytes;
    };

    explicit HashIndex(uint32_t num_buckets)
        : num_buckets_(num_buckets),
          mask_(num_buckets - 1),
          buckets_(std::make_unique<HashBucket[]>(num_buckets)) {
        assert(num_buckets >= 2 && (num_buckets & (num_buckets - 1)) == 0 && 
            "num_buckets must be a power of two");
    }

    static constexpr uint64_t pack(uint64_t addr, uint32_t rec_bytes, bool tombstone = false) {
        return (addr & ADDR_MASK) | 
                (static_cast<uint64_t>(rec_bytes & SIZE_MASK) << SIZE_SHIFT) |
                (tombstone ? TOMBSTONE_BIT : 0ull);
    }

    bool upsert(uint64_t h, uint64_t new_addr, uint32_t rec_bytes) {
        return write_internal(h, pack(new_addr, rec_bytes, false), new_addr, rec_bytes);
    }

    bool remove(uint64_t h, uint64_t tombstone_addr, uint32_t rec_bytes) {
        return write_internal(h, pack(tombstone_addr, rec_bytes, true), tombstone_addr, rec_bytes);
    }

    LookupResult lookup(uint64_t h) const {
        assert(h != 0);
        for(uint32_t step = 0; step < num_buckets_; step++) {
            uint32_t idx = (static_cast<uint32_t>(h) + step) & mask_;
            for(int s = 0; s < 4; s++) {
                auto& slot = buckets_[idx].slots[s];
                uint64_t cur_h = slot.key_hash.load(std::memory_order_acquire);
                if (cur_h == 0) return {false,0,0};
                if (cur_h != h) continue;

                uint64_t entry = slot.entry.load(std::memory_order_acquire);
                if (entry == EMPTY_ENTRY) return {false, 0, 0};
                if (entry & TOMBSTONE_BIT) return {false, 0, 0};
                return {true, entry & ADDR_MASK, 
                    static_cast<uint32_t>((entry >> SIZE_SHIFT) & SIZE_MASK)};
            }
        }
        return {false,0,0};
    }

    bool relocate_if_live(uint64_t h, uint64_t expected_old_addr, uint64_t new_addr, uint32_t rec_bytes) {
        assert(h != 0);
        const uint64_t new_packed = pack(new_addr,rec_bytes, false);
        
        for(uint32_t step = 0; step < num_buckets_; step++) {
            uint32_t idx = (static_cast<uint32_t>(h) + step) & mask_;
            for(int s = 0; s < 4; s++) {
                auto& slot = buckets_[idx].slots[s];
                uint64_t cur_h = slot.key_hash.load(std::memory_order_acquire);
                if (cur_h == 0) return false;
                if (cur_h != h) continue;

                uint64_t cur_raw = slot.entry.load(std::memory_order_acquire);
                if (cur_raw == EMPTY_ENTRY || (cur_raw & TOMBSTONE_BIT)) return false;
                if ((cur_raw & ADDR_MASK) != expected_old_addr) return false;

                return slot.entry.compare_exchange_strong(
                    cur_raw, new_packed, std::memory_order_acq_rel, std::memory_order_acquire
                );
            }
        }
        return false;
    }

    uint64_t dead_bytes() const { return dead_bytes_.load(std::memory_order_relaxed); }
    void sub_dead_bytes(uint64_t b) {
        uint64_t cur = dead_bytes_.load(std::memory_order_relaxed);
        for (;;) {
            uint64_t next = (cur > b) ? (cur - b) : 0;
            if (dead_bytes_.compare_exchange_weak(cur, next, std::memory_order_relaxed)) {
                break;
            }
        }
    }

private:
    bool write_internal(uint64_t h, uint64_t new_packed, uint64_t new_addr, uint32_t new_rec_bytes){
        assert(h != 0);
        for (uint32_t step = 0; step < num_buckets_; step++) {
            uint32_t idx = (static_cast<uint32_t>(h) + step) & mask_;
            for (int s = 0; s < 4; s++) {
                auto& slot = buckets_[idx].slots[s];
                uint64_t cur_h = slot.key_hash.load(std::memory_order_acquire);

                if(cur_h == 0) {
                    if(!slot.key_hash.compare_exchange_strong(cur_h, h, std::memory_order_acquire)) {
                        if (cur_h != h) continue;
                    }
                    cur_h = h;
                }

                if(cur_h == h) {
                    uint64_t old_raw = slot.entry.load(std::memory_order_acquire);
                    for(;;) {
                        if (old_raw != EMPTY_ENTRY && (old_raw & ADDR_MASK) >= new_addr) {
                            dead_bytes_.fetch_add(new_rec_bytes, std::memory_order_relaxed);
                            return true;
                        }

                        if(slot.entry.compare_exchange_weak(old_raw,new_packed,std::memory_order_acq_rel,std::memory_order_acquire)){
                            if(old_raw != EMPTY_ENTRY) {
                                uint32_t old_size = static_cast<uint32_t>((old_raw >> SIZE_SHIFT) & SIZE_MASK);
                                dead_bytes_.fetch_add(old_size, std::memory_order_relaxed); 
                            }
                            return true;
                        }
                    }
                }
            }
        }
        return false;
    }

    uint32_t num_buckets_;
    uint32_t mask_;
    std::unique_ptr<HashBucket[]> buckets_;
    alignas(CACHELINE) std::atomic<uint64_t> dead_bytes_{0};
};

}