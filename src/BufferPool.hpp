#pragma once 

#include <cstdint>
#include <cstdlib>

#include "Page.hpp"

namespace storage_engine {

class BufferPool{
public:
    void* base;
    uint64_t pool_sz;

    BufferPool(int alignment, size_t pool_sz);
    Page* get_page();
    void free_page(Page* page);
    ~BufferPool() { std::free(base); }

private:
    int alignment;
    Page* free_list; 
};


}