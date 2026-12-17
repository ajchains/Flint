#pragma once

#include "../src/StorageEngine.hpp"

#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

class MyEngineStore {
public:
    MyEngineStore(uint64_t table_buckets, uint64_t /*unused_log_sz*/,
                  const std::string&, double /*unused_mutable_frac*/ = 0.4)
        : engine_(make_cfg(table_buckets)) {}

    Guid StartSession() noexcept { return Guid{}; }

    void StopSession() noexcept {
        CompletePending(true);
    }

    void Refresh() noexcept {}

    bool CompletePending(bool = false) noexcept {
        auto& b = tl_batch();
        if (b.count > 0) {
            engine_.get_batch(b.reqs, b.count, false);
            if (b.is_rmw) {
                for (size_t i = 0; i < b.count; i++) {
                    engine_.put(b.keys[i], sizeof(Key), b.vals[i], sizeof(Value));
                }
                b.is_rmw = false;
            }
            b.count = 0;
        }
        return true;
    }

    void CompletePendingCompactions() noexcept {
        engine_.wait_for_flush();
    }

    void DumpDistribution() noexcept {}
    uint64_t Size() const noexcept { return 0; }

    template <class... Args>
    bool Checkpoint(Args&&...) noexcept { return false; }

    template <class Ctx, class Cb>
    inline Status Upsert(Ctx& ctx, Cb /*callback*/, uint64_t /*monotonic_serial_num*/) {
        const auto& k = ctx.key();
        Value v{};
        ctx.Put(v);
        engine_.put(&k, sizeof(k), &v, sizeof(v));
        return Status::Ok;
    }

    template <class Ctx, class Cb>
    inline Status Read(Ctx& ctx, Cb /*callback*/, uint64_t /*monotonic_serial_num*/) const {
        auto& b = tl_batch();
        const size_t i = b.count++;
        std::memcpy(b.keys[i], &ctx.key(), sizeof(Key));
        b.reqs[i] = make_req(b.keys[i], static_cast<uint16_t>(sizeof(Key)),
                             b.vals[i], static_cast<uint16_t>(sizeof(Value)), &b.lens[i]);
        if (b.count == ReadBatch::CAPACITY) {
            const_cast<storage_engine::StorageEngine&>(engine_).get_batch(b.reqs, b.count, false);
            b.count = 0;
        }
        return Status::Ok;
    }

    template <class Ctx, class Cb>
    inline Status Rmw(Ctx& ctx, Cb /*callback*/, uint64_t /*monotonic_serial_num*/) {
        auto& b = tl_batch();
        if (b.count > 0 && !b.is_rmw) {
            CompletePending(true);
        }
        b.is_rmw = true;
        const size_t i = b.count++;
        std::memcpy(b.keys[i], &ctx.key(), sizeof(Key));
        b.reqs[i] = make_req(b.keys[i], static_cast<uint16_t>(sizeof(Key)),
                             b.vals[i], static_cast<uint16_t>(sizeof(Value)), &b.lens[i]);
        if (b.count == ReadBatch::CAPACITY) {
            engine_.get_batch(b.reqs, b.count, false);
            for (size_t j = 0; j < b.count; j++) {
                Value old_v{};
                Value new_v{};
                std::memcpy(&old_v, b.vals[j], sizeof(Value));
                if (b.reqs[j].found) {
                    ctx.RmwCopy(old_v, new_v);
                } else {
                    ctx.RmwInitial(new_v);
                }
                engine_.put(b.keys[j], sizeof(Key), &new_v, sizeof(Value));
            }
            b.count  = 0;
            b.is_rmw = false;
        }
        return Status::Ok;
    }

private:
    static uint64_t require_env_u64(const char* name) {
        const char* val = std::getenv(name);
        if (!val || *val == '\0') {
            std::cerr << "[fatal] missing required env var: " << name << '\n';
            std::abort();
        }
        uint64_t out = 0;
        const char* end = val + std::strlen(val);
        auto [ptr, ec] = std::from_chars(val, end, out);
        if (ec != std::errc{} || ptr != end) {
            std::cerr << "[fatal] invalid uint64 for " << name << ": " << val << '\n';
            std::abort();
        }
        return out;
    }

    static uint64_t optional_env_u64(const char* name, uint64_t fallback) {
        const char* val = std::getenv(name);
        if (!val || *val == '\0') return fallback;
        return require_env_u64(name);
    }

    template <typename Req = storage_engine::GetReq>
    static inline Req make_req(const void* k, uint16_t klen, void* v, uint16_t vlen, uint16_t* plen) noexcept {
        if constexpr (requires { Req{k, klen, v, vlen, plen}; }) {
            return Req{k, klen, v, vlen, plen};
        } else if constexpr (requires { Req{k, v, plen, klen, vlen}; }) {
            return Req{k, v, plen, klen, vlen};
        } else if constexpr (requires { Req{k, v, klen, vlen, plen}; }) {
            return Req{k, v, klen, vlen, plen};
        } else if constexpr (requires { Req{k, klen, v, vlen}; }) {
            return Req{k, klen, v, vlen};
        } else if constexpr (requires { Req{k, v, klen, vlen}; }) {
            return Req{k, v, klen, vlen};
        }
    }

    struct ReadBatch {
        static constexpr size_t CAPACITY = 64;
        alignas(8) uint8_t keys[CAPACITY][sizeof(Key)];
        alignas(8) uint8_t vals[CAPACITY][sizeof(Value)];
        uint16_t lens[CAPACITY];
        storage_engine::GetReq reqs[CAPACITY];
        size_t count = 0;
        bool is_rmw = false;
    };

    static ReadBatch& tl_batch() noexcept {
        thread_local ReadBatch b{};
        return b;
    }

    static storage_engine::EngineConfig make_cfg(uint64_t buckets) {
        const char* dev = std::getenv("ENGINE_DEV");
        if (!dev || *dev == '\0') {
            std::cerr << "[fatal] missing required env var: ENGINE_DEV\n";
            std::abort();
        }

        storage_engine::EngineConfig cfg{};
        cfg.backend_cfg.dev_path    = dev;
        cfg.backend_cfg.base_lba    = require_env_u64("ENGINE_BASE_LBA");
        cfg.backend_cfg.nlba        = require_env_u64("ENGINE_NLBA");
        cfg.backend_cfg.queue_depth = static_cast<uint32_t>(optional_env_u64("ENGINE_QUEUE_DEPTH", 256));
        cfg.log_pool_bytes          = optional_env_u64("ENGINE_LOG_MIB", 256) << 20;
        cfg.cache_pool_bytes        = optional_env_u64("ENGINE_CACHE_MIB", 256) << 20;
        cfg.gc_pool_bytes           = optional_env_u64("ENGINE_GC_MIB", 16) << 20;
        cfg.index_buckets           = static_cast<uint32_t>(buckets);
        cfg.keep_flushed_pages      = optional_env_u64("ENGINE_KEEP_FLUSHED_PAGES", 32768);

        if (cfg.backend_cfg.nlba == 0) {
            std::cerr << "[fatal] ENGINE_NLBA must be greater than 0\n";
            std::abort();
        }
        return cfg;
    }

    storage_engine::StorageEngine engine_;
};