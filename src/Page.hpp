#pragma once
#include <cstdint>

namespace storage_engine {

#define PAGE_SIZE 4096
constexpr uint32_t PAGE_MAGIC = 0x50414745u; // "PAGE"

struct PageHeader {
    uint32_t magic;        // offset 0..3
    uint32_t crc32c;       // offset 4..7 (LogBuffer.cpp hashes bytes 8..4095)
    uint64_t seq_no;       // offset 8..15
    uint16_t record_count; // offset 16..17
    uint16_t used_bytes;   // offset 18..19
    uint32_t flags;        // offset 20..23
};
static_assert(sizeof(PageHeader) == 24);

struct Page {
    union {
        PageHeader hdr;
        struct {
            int      id;
            Page*    next;
            uint16_t free_bytes;
        };
    };
    uint8_t data[PAGE_SIZE - sizeof(PageHeader)];
};
static_assert(sizeof(Page) == PAGE_SIZE);

struct RecordHeader {
    uint16_t key_len;
    uint16_t val_len;
};

inline int append(Page* page, void* key, void* val, uint16_t klen, uint16_t vlen) {
    (void)key;
    (void)val;
    int record_len = sizeof(RecordHeader) + klen + vlen;
    if (page->free_bytes < record_len) return 1;

    int offset = PAGE_SIZE - page->free_bytes;
    (void)offset;
    return 0;
}

} // namespace storage_engine
