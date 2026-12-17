#include "backend.hpp"
#include <iostream>
#include <fcntl.h>
#include <unistd.h>
#include <cstring>
#include <linux/nvme_ioctl.h>
#include <sys/ioctl.h>
#include <linux/fs.h>
#include <cassert>
#include <cerrno>
#include <vector>

namespace storage_engine {

DiskBackend* DiskBackend::create(const BackendConfig& config, BufferPool& log_pool, BufferPool& gc_pool, BufferPool& read_pool) {
    DiskBackend *db = new DiskBackend(log_pool,gc_pool,read_pool);
    db->base_lba = config.base_lba;
    db->num_lbas = config.nlba;

    io_uring_params params;
    
    int fd = open(config.dev_path,O_RDWR);
    if (fd < 0) {
        std::cerr << "Failed to open "<< config.dev_path << "\n";
        close(fd);
        return nullptr;
    }

    std::string blk_path = config.dev_path;
    const std::string ng_prefix = "/dev/ng";
    if (blk_path.rfind(ng_prefix, 0) == 0) {
        blk_path = "/dev/nvme" + blk_path.substr(ng_prefix.size());
    }

    int bfd = open(blk_path.c_str(), O_RDONLY);
    if (bfd < 0) {
        perror(("open failed for " + blk_path).c_str());
        std::abort();
    }
    int lba_size = 0;
    if (ioctl(bfd, BLKSSZGET, &lba_size) < 0 || lba_size <= 0) {
        perror(("BLKSSZGET failed for " + blk_path).c_str());
        close(bfd);
        std::abort();
    }
    close(bfd);
    db->lba_size = lba_size;

    int nsid = ioctl(fd, NVME_IOCTL_ID);
    db->nsid = nsid;
    int registered_fds[1] = {fd};

    memset(&params, 0, sizeof(params));
    params.flags = IORING_SETUP_NO_SQARRAY          |
                   IORING_SETUP_SINGLE_ISSUER       |
                   IORING_SETUP_DEFER_TASKRUN       |
                   IORING_SETUP_COOP_TASKRUN        |
                   IORING_SETUP_NO_MMAP             |
                   IORING_SETUP_REGISTERED_FD_ONLY  |
                   IORING_SETUP_SUBMIT_ALL          |
                   IORING_SETUP_SQE128              |
                   IORING_SETUP_CQE32;

    ssize_t need = io_uring_memory_size_params(config.queue_depth, &params);
    if (need < 0) {
        std::cerr << "io_uring_memory_size_params: " << strerror(-need) << "\n";
        close(fd);
        delete db;
        return nullptr;
    }

    const size_t page = 4096;
    size_t sz = (static_cast<size_t>(need) + page - 1) & ~(page - 1);
    void* ring_mem = aligned_alloc(page, sz);
    if (!ring_mem) {
        std::cerr << "ring memory alloc failed\n";
        close(fd);
        delete db;
        return nullptr;
    }
    memset(ring_mem, 0, sz);

    int ret = io_uring_queue_init_mem(config.queue_depth, &db->ring, &params,
                                    ring_mem, sz);
    if (ret < 0) {
        std::cerr << "io_uring_queue_init_mem: " << strerror(-ret) << "\n";
        free(ring_mem);
        close(fd);
        delete db;   
        return nullptr;
    }

    ret = io_uring_register_files(&db->ring, registered_fds, 1);
    if (ret < 0) {
        std::cerr<<"io_uring_register_files";
        close(fd);
        io_uring_queue_exit(&db->ring);
        return nullptr;
    }
    close(fd);

    // void *buf = pool.base;
    // struct iovec iov = {
    //     .iov_base = buf,
    //     .iov_len = pool.pool_sz
    // };

    // iovec iovecs[3] = {{.iov_base=log_pool.base, .iov_len=log_pool.pool_sz},
    //                    {.iov_base=gc_pool.base, .iov_len=gc_pool.pool_sz},
    //                    {.iov_base=read_pool.base , .iov_len=read_pool.pool_sz}
    //                   };

    constexpr size_t MAX_IOV_BYTES = 1ULL << 30; 
    std::vector<iovec> iovecs;
    iovecs.push_back({.iov_base = log_pool.base, .iov_len = log_pool.pool_sz}); // buf_idx = 0
    iovecs.push_back({.iov_base = gc_pool.base,  .iov_len = gc_pool.pool_sz});  // buf_idx = 1

    // read_pool may need multiple buffers as io_uring only allows upto 1GB per buffer.
    uint8_t* rp_base = static_cast<uint8_t*>(read_pool.base);
    size_t   rp_rem  = read_pool.pool_sz;
    while (rp_rem > 0) {
        size_t chunk = std::min(rp_rem, MAX_IOV_BYTES);
        iovecs.push_back({.iov_base = rp_base, .iov_len = chunk});
        rp_base += chunk;
        rp_rem  -= chunk;
    }

    ret = io_uring_register_buffers(&db->ring, iovecs.data(), static_cast<unsigned>(iovecs.size()));
    if(ret < 0) {
        std::cerr<<"io_uring_register_buffers";
        io_uring_queue_exit(&db->ring);
        return nullptr;
    }

    return db;
}

DiskBackend::~DiskBackend() {
    io_uring_queue_exit(&ring);
}

int DiskBackend::prepare_io(uint64_t lba, Page* page, Op opcode, uint32_t num_pages, uint8_t buf_idx) {

    const uint64_t io_bytes = static_cast<uint64_t>(num_pages) * PAGE_SIZE;
    if (num_pages == 0 || (io_bytes % lba_size) != 0) {
        std::fprintf(stderr, "[fatal] invalid NVMe I/O byte size: num_pages=%u, lba_size=%d\n",
                    num_pages, lba_size);
        std::abort();
    }

    const uint64_t lbas_needed = io_bytes / static_cast<uint64_t>(lba_size);
    if (lba >= num_lbas || lbas_needed > (num_lbas - lba)) {
        std::fprintf(stderr,
                    "[fatal] NVMe I/O out of bounds: rel_lba=%lu, lbas=%lu, num_lbas=%lu (base_lba=%lu)\n",
                    static_cast<unsigned long>(lba),
                    static_cast<unsigned long>(lbas_needed),
                    static_cast<unsigned long>(num_lbas),
                    static_cast<unsigned long>(base_lba));
        std::abort();
    }

    io_uring_sqe *sqe = io_uring_get_sqe128(&ring);
    if (!sqe) return -EAGAIN; 
    memset(sqe, 0, 128);

    sqe->opcode = IORING_OP_URING_CMD;
    sqe->fd = 0;
    sqe->flags = IOSQE_FIXED_FILE;
    sqe->cmd_op = NVME_URING_CMD_IO;

    sqe->uring_cmd_flags = IORING_URING_CMD_FIXED;
    if (buf_idx >= 2) {
        const size_t offset = reinterpret_cast<uint8_t*>(page) -
                              reinterpret_cast<uint8_t*>(read_pool.base);
        sqe->buf_index = static_cast<uint16_t>(2 + (offset >> 30)); // 1 GiB slice index
    } else {
        sqe->buf_index = buf_idx;
    }
    // sqe->buf_index = buf_idx;

    sqe->user_data = reinterpret_cast<uintptr_t>(page) | (num_pages & 0xFFFu);

    struct nvme_uring_cmd *cmd = (struct nvme_uring_cmd *)sqe->cmd;
    if (opcode == Op::READ) { 
        cmd->opcode = NVME_CMD_READ;
    }
    else {
        cmd->opcode = NVME_CMD_WRITE;
    }

    cmd->nsid = nsid;
    cmd->addr = (__u64) page;
    cmd->data_len = num_pages * PAGE_SIZE;

    uint64_t slba = base_lba + lba;

    uint32_t nlb = ( (num_pages * PAGE_SIZE) / lba_size) - 1;

    cmd->cdw10 = slba & 0xffffffff;
    cmd->cdw11 = slba >> 32;
    cmd->cdw12 = nlb;

    return 0;
}

void DiskBackend::submit() {
    io_uring_submit(&ring);
}

int DiskBackend::poll(Completion *out, int max) {
    io_uring_cqe *cqe;
    io_uring_get_events(&ring);

    unsigned head, count = 0;
    io_uring_for_each_cqe(&ring, head, cqe) {
        if(count >= (unsigned)max) break;
        out[count].page = reinterpret_cast<Page*>(cqe->user_data);
        out[count].num_pages = static_cast<uint32_t>(cqe->user_data & 0xFFFu);
        out[count].res  = cqe->res;
        count++;
    }
    io_uring_cq_advance(&ring, count);
    return static_cast<int>(count);
}

}