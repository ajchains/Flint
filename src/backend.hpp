#pragma once
#include <liburing.h>
#include <cstdint>

#include "BufferPool.hpp"

namespace storage_engine {

#define NVME_CMD_READ  0x02
#define NVME_CMD_WRITE 0x01

struct BackendConfig {
    const char* dev_path;
    uint64_t base_lba;
    uint64_t nlba;
    uint32_t queue_depth;
};

enum class Op : uint8_t {
    READ,
    WRITE
};

struct Completion {
    Page*   page;
    int32_t res;
    uint32_t num_pages;
};

class DiskBackend { 
public:
    static DiskBackend* create(const BackendConfig& config, BufferPool& log_pool,BufferPool& gc_pool,BufferPool& read_pool);
    ~DiskBackend();

    DiskBackend(const DiskBackend&) = delete;
    DiskBackend& operator=(const DiskBackend&) = delete;

    int prepare_io(uint64_t slba, Page* page, Op opcode, uint32_t num_pages = 1,uint8_t buf_idx = 0);
    void submit();
    int poll(Completion *out, int max);

    uint16_t get_lba_size(){return lba_size;}

    
private:
    DiskBackend(BufferPool& log_pool, BufferPool& gc_pool,BufferPool& read_pool): log_pool(log_pool), gc_pool(gc_pool), read_pool(read_pool){};
   
    BufferPool& log_pool;
    BufferPool& gc_pool;
    BufferPool& read_pool;
    io_uring ring;
    uint32_t  nsid;
    uint32_t  lba_size;
    uint64_t  base_lba, num_lbas;
};

}