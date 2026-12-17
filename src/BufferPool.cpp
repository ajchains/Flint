#include "BufferPool.hpp"
#include <cstdlib>
#include <iostream>


namespace storage_engine {

BufferPool::BufferPool(int alignment, size_t pool_sz) :
    alignment(alignment),
    pool_sz(pool_sz)
    {
        base = aligned_alloc(alignment, pool_sz);
        int pages = pool_sz/PAGE_SIZE; 

        free_list = static_cast<Page*>(base);
        Page* current = free_list;
        for (int i = 0; i < pages-1; i++) {
            current->next = reinterpret_cast<Page*>(
                reinterpret_cast<uintptr_t>(current) + PAGE_SIZE
            );
            current = current->next;  
        }
        current->next = nullptr;
    }

Page* BufferPool::get_page() {
    if(free_list){
        Page *page = free_list;
        free_list = free_list->next;
        return page;
    }
    return nullptr;
}

void BufferPool::free_page(Page* page) {
    page->next = free_list;
    free_list = page;
}

}