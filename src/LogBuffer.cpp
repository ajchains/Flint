#include "LogBuffer.hpp"

#include <array>
#include <cassert>
#include <cstring>
#include <thread>

#if defined(__SSE4_2__)
#include <nmmintrin.h>
#endif

namespace storage_engine {

namespace {

inline void cpu_relax() {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#else
    std::this_thread::yield();
#endif
}

// CRC32C (Castagnoli). Hardware path needs -msse4.2 (or -march=native).
uint32_t crc32c(const uint8_t* d, size_t n) {
#if defined(__SSE4_2__)
    uint64_t crc = 0xFFFFFFFFu;
    while (n >= 8) {
        uint64_t v;
        std::memcpy(&v, d, 8);
        crc = _mm_crc32_u64(crc, v);
        d += 8;
        n -= 8;
    }
    while (n--) crc = _mm_crc32_u8(static_cast<uint32_t>(crc), *d++);
    return ~static_cast<uint32_t>(crc);
#else
    static const std::array<uint32_t, 256> table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? (c >> 1) ^ 0x82F63B78u : (c >> 1);
            t[i] = c;
        }
        return t;
    }();
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) crc = table[(crc ^ d[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
#endif
}

// Thread -> epoch slot. The same index is used in every Epoch instance.
thread_local int            tl_slot = -1;
std::atomic<uint32_t>       g_next_slot{0};

}  

Epoch::Epoch() {}

void Epoch::enter() {
    if (tl_slot < 0) {
        uint32_t s = g_next_slot.fetch_add(1);
        assert(s < MAX_THREADS && "too many threads for Epoch");
        tl_slot = static_cast<int>(s);
    }

    for (;;) {
        uint64_t c = current_.load(std::memory_order_seq_cst);
        slots_[tl_slot].local.store(c, std::memory_order_seq_cst);
        if (current_.load(std::memory_order_seq_cst) == c) break;
    }
}

void Epoch::exit() {
    assert(tl_slot >= 0);
    slots_[tl_slot].local.store(0, std::memory_order_release);
}

void Epoch::refresh() {
    enter();  
    drain();
}

void Epoch::defer(Action fn) {

    uint64_t e = current_.fetch_add(1, std::memory_order_seq_cst);
    {
        std::lock_guard<std::mutex> g(pending_mu_);
        pending_.push_back({e, std::move(fn)});
    }
}

uint64_t Epoch::compute_safe() const {
    uint32_t n = std::min<uint32_t>(g_next_slot.load(std::memory_order_acquire), MAX_THREADS);
    uint64_t min_local = ~0ull;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t v = slots_[i].local.load(std::memory_order_seq_cst);
        if (v != 0 && v < min_local) min_local = v;
    }
    if (min_local == ~0ull) return current_.load(std::memory_order_seq_cst) - 1;
    return min_local - 1;
}

void Epoch::drain() {
    uint64_t s = compute_safe();
    uint64_t prev = safe_.load(std::memory_order_relaxed);
    while (prev < s && !safe_.compare_exchange_weak(prev, s, std::memory_order_acq_rel)) {}

    std::vector<Action> ready;
    {
        std::lock_guard<std::mutex> g(pending_mu_);
        size_t keep = 0;
        for (size_t i = 0; i < pending_.size(); i++) {
            if (pending_[i].epoch <= s) ready.push_back(std::move(pending_[i].fn));
            else if (keep++ != i) pending_[keep - 1] = std::move(pending_[i]);
        }
        pending_.resize(keep);
    }
    for (auto& fn : ready) fn();  
}


LogBuffer::LogBuffer(BufferPool& pool, Epoch& epoch, uint64_t start_page)
    : epoch_(epoch),
      base_(static_cast<uint8_t*>(pool.base)),
      num_frames_(static_cast<uint32_t>(pool.pool_sz >> PAGE_SHIFT)),
      frame_mask_(num_frames_ - 1)
{
    assert(base_ != nullptr);
    assert(num_frames_ >= 2 && (num_frames_ & (num_frames_ - 1)) == 0 &&
           "pool_sz / PAGE_SIZE must be a power of two");

    meta_ = std::make_unique<FrameMeta[]>(num_frames_); 

    const uint64_t start_addr = start_page << PAGE_SHIFT;
    head_.store(start_addr);
    safe_head_.store(start_addr);
    flushed_until_.store(start_addr);
    read_only_.store(start_addr);
    next_flush_page_ = start_page;

    meta_[frame_of(start_page)].state.store(PageState::OPEN);
    open_page(start_page);
    tail_.store((start_page << 32) | first_offset(), std::memory_order_release);
}

// ---------------------------------------------------------------------------
// frame lifecycle
// ---------------------------------------------------------------------------
bool LogBuffer::can_open(uint64_t page_no) const {
    // A frame is FREE only after reclaim()'s epoch action ran for the page that
    // used it, i.e. that page is flushed and no reader can still be inside it.
    return meta_[frame_of(page_no)].state.load(std::memory_order_acquire) == PageState::FREE;
}


void LogBuffer::open_page(uint64_t page_no) {
    // std::memset(frame_ptr(page_no), 0, PAGE_SIZE);
    FrameMeta& m = meta_[frame_of(page_no)];
    m.committed.store(first_offset(), std::memory_order_relaxed);   
    m.filled.store(0, std::memory_order_relaxed);
    m.record_count.store(0, std::memory_order_relaxed);
    m.page_no.store(page_no, std::memory_order_release);            
}

void LogBuffer::seal_page(uint64_t page_no, uint32_t filled) {
    FrameMeta& m = meta_[frame_of(page_no)];
    assert(m.filled.load(std::memory_order_acquire) == filled);
    (void)filled;
    PageState exp = PageState::OPEN;
    if (!m.state.compare_exchange_strong(exp, PageState::SEALED, std::memory_order_acq_rel))
        return;  
    fetch_max(read_only_, (page_no + 1) << PAGE_SHIFT);
}

bool LogBuffer::try_advance_page(uint64_t page) {
    FrameMeta& m = meta_[frame_of(page)];

    uint32_t filled;
    while ((filled = m.filled.load(std::memory_order_acquire)) == 0) cpu_relax();


    if ((tail_.load(std::memory_order_acquire) >> 32) != page) return true;

    seal_page(page, filled);

    const uint64_t next = page + 1;
    FrameMeta& nm = meta_[frame_of(next)];

    PageState exp = PageState::FREE;
    if (nm.state.compare_exchange_strong(exp, PageState::OPEN, std::memory_order_acq_rel)) {
        open_page(next);               
    } else if (nm.page_no.load(std::memory_order_acquire) != next) {
        return (tail_.load(std::memory_order_acquire) >> 32) != page;
    }

    const uint64_t nw = (next << 32) | first_offset();
    uint64_t cur = tail_.load(std::memory_order_acquire);
    while ((cur >> 32) == page) {
        if (tail_.compare_exchange_weak(cur, nw, std::memory_order_acq_rel,
                                        std::memory_order_acquire))
            break;
    }
    return true;
}

LogBuffer::Reservation LogBuffer::allocate(uint32_t rec_bytes) {
    assert(rec_bytes > 0 && rec_bytes <= MAX_RECORD_BYTES);

    for (;;) {

        uint64_t cur = tail_.load(std::memory_order_acquire);
        if (uint32_t(cur) > PAGE_SIZE) {
            if (!try_advance_page(cur >> 32)) return {Status::RETRY, 0, nullptr, 0};
            continue;
        }

        uint64_t old  = tail_.fetch_add(rec_bytes, std::memory_order_acq_rel);
        uint64_t page = old >> 32;
        uint32_t off  = static_cast<uint32_t>(old);

        if (off + rec_bytes <= PAGE_SIZE) {
            uint8_t* p = reinterpret_cast<uint8_t*>(frame_ptr(page)) + off;
            return {Status::OK, (page << PAGE_SHIFT) | off, p, rec_bytes};
        }

        if (off <= PAGE_SIZE)
            meta_[frame_of(page)].filled.store(off, std::memory_order_release);

        if (!try_advance_page(page)) return {Status::RETRY, 0, nullptr, 0};
    }
}

void LogBuffer::commit(const Reservation& r) {
    assert(r.status == Status::OK);
    FrameMeta& m = meta_[frame_of(r.addr >> PAGE_SHIFT)];
    m.record_count.fetch_add(1, std::memory_order_relaxed);
    m.committed.fetch_add(r.size, std::memory_order_release); 
}

const uint8_t* LogBuffer::read(uint64_t addr) const {
    if (addr < head_.load(std::memory_order_seq_cst)) return nullptr;  

    const uint64_t pn  = addr >> PAGE_SHIFT;
    const uint32_t off = static_cast<uint32_t>(addr & (PAGE_SIZE - 1));
    assert(off >= first_offset());

    if (meta_[frame_of(pn)].page_no.load(std::memory_order_acquire) != pn)
        return nullptr;

    return reinterpret_cast<const uint8_t*>(frame_ptr(pn)) + off;
}

// ---------------------------------------------------------------------------
// I/O thread side
// ---------------------------------------------------------------------------
Page* LogBuffer::next_flushable(uint64_t* page_no) {
    const uint64_t pn = next_flush_page_;
    FrameMeta& m = meta_[frame_of(pn)];

    if (m.page_no.load(std::memory_order_acquire) != pn) return nullptr;
    if (m.state.load(std::memory_order_acquire) != PageState::SEALED) return nullptr;

    const uint32_t filled = m.filled.load(std::memory_order_acquire);
    if (m.committed.load(std::memory_order_acquire) != filled) return nullptr;  // writers still copying

    // All writers are done: finalize the header, then checksum.
    Page* p = frame_ptr(pn);
    if (filled < PAGE_SIZE) {
        std::memset(reinterpret_cast<uint8_t*>(p) + filled, 0, PAGE_SIZE - filled);
    }
    p->hdr.magic        = PAGE_MAGIC;
    p->hdr.seq_no       = pn;
    p->hdr.record_count = static_cast<uint16_t>(m.record_count.load(std::memory_order_relaxed));
    p->hdr.used_bytes   = static_cast<uint16_t>(filled);
    p->hdr.flags        = (filled < PAGE_SIZE) ? 1 : 0;   // bit 0: padded
    p->hdr.crc32c       = 0;
    p->hdr.crc32c       = crc32c(reinterpret_cast<const uint8_t*>(p) + 8, PAGE_SIZE - 8);

    m.state.store(PageState::FLUSHING, std::memory_order_release);
    *page_no = pn;
    next_flush_page_++;
    return p;
}

void LogBuffer::on_flush_complete(uint64_t page_no) {
    FrameMeta& m = meta_[frame_of(page_no)];
    assert(m.page_no.load(std::memory_order_acquire) == page_no);
    m.state.store(PageState::FLUSHED, std::memory_order_release);

    // Advance flushed_until over the contiguous run of flushed pages.
    uint64_t fp = flushed_until_.load(std::memory_order_relaxed) >> PAGE_SHIFT;
    for (;;) {
        FrameMeta& f = meta_[frame_of(fp)];
        if (f.page_no.load(std::memory_order_acquire) == fp &&
            f.state.load(std::memory_order_acquire) == PageState::FLUSHED)
            fp++;
        else
            break;
    }
    flushed_until_.store(fp << PAGE_SHIFT, std::memory_order_release);
}

void LogBuffer::reclaim(uint32_t keep_flushed_pages) {
    epoch_.drain();
    const uint64_t fu_page = flushed_until_.load(std::memory_order_acquire) >> PAGE_SHIFT;
    const uint64_t old_head_page = head_.load(std::memory_order_relaxed) >> PAGE_SHIFT;

    if (fu_page <= keep_flushed_pages) return;
    const uint64_t new_head_page = fu_page - keep_flushed_pages;
    if (new_head_page <= old_head_page) return;

    head_.store(new_head_page << PAGE_SHIFT, std::memory_order_seq_cst);

    epoch_.defer([this, old_head_page, new_head_page] {
        for (uint64_t p = old_head_page; p < new_head_page; p++) {
            FrameMeta& f = meta_[frame_of(p)];
            f.page_no.store(~0ull, std::memory_order_relaxed);
            f.state.store(PageState::FREE, std::memory_order_release);
        }
        fetch_max(safe_head_, new_head_page << PAGE_SHIFT);
    });
    epoch_.drain();
}

bool LogBuffer::seal_current_page() {
   
    uint64_t cur = tail_.load(std::memory_order_acquire);
    if (uint32_t(cur) <= first_offset()) return false;     // empty page, or already full
    if (uint32_t(cur) > PAGE_SIZE) return try_advance_page(cur >> 32);

    uint64_t old  = tail_.fetch_add(PAGE_SIZE, std::memory_order_acq_rel);
    uint64_t page = old >> 32;
    uint32_t off  = static_cast<uint32_t>(old);
    if (off <= PAGE_SIZE)
        meta_[frame_of(page)].filled.store(off, std::memory_order_release);
    return try_advance_page(page);
}

}
