<h1 align="center">Flint</h1>

<p align="center">
  <b>An NVMe-native key-value storage engine.</b><br>
  A FASTER-style hybrid log and lock-free index on top of <code>io_uring</code> NVMe passthrough —<br>
  no filesystem, no page cache, no block layer between threads and the SSD.
</p>

<p align="center">
  <img alt="Linux x86-64" src="https://img.shields.io/badge/platform-Linux%20x86--64-informational">
  <img alt="C++20" src="https://img.shields.io/badge/C%2B%2B-20-blue">
  <img alt="Linux 6.6+" src="https://img.shields.io/badge/kernel-%E2%89%A5%206.6-blue">
</p>

<p align="center">
  <a href="#results">Results</a> ·
  <a href="#architecture">Architecture</a> ·
  <a href="#requirements">Requirements</a> ·
  <a href="#using-flint">Usage</a> ·
  <a href="#reproducing-the-benchmarks">Reproduce</a> ·
  <a href="#limitations">Limitations</a>
</p>

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="images/bench-throughput-dark.svg">
    <img alt="Throughput of Flint vs FASTER on YCSB-style workloads, 8 threads" src="images/bench-throughput-light.svg" width="100%">
  </picture>
</p>

> [!WARNING]
> Flint writes **raw LBAs on an NVMe namespace** through `/dev/ngXnY`. It needs a **dedicated, empty partition**, and everything in that range is overwritten. Read [Dedicated partition](#dedicated-partition) before running anything.

## Flint

- **Kernel-bypass I/O path.** Reads and writes are NVMe `Read`/`Write` commands submitted with `IORING_OP_URING_CMD` and fixed buffers. Pages are DMA'd straight to and from memory registered once at startup: no VFS, page cache, filesystem journal, bio layer, or I/O scheduler.
- **Hybrid log.** An append-only log of 4 KiB, CRC32C-protected pages. Recent records live in RAM and are updated *in place*; older pages are flushed to a circular on-disk log and reclaimed by garbage collection.
- **Three-tier reads.** Log memory → a 4-way set-associative, seqlock-protected read cache → NVMe. Cache misses DMA directly into the cache frame, and `get_batch` keeps up to 24 cold reads in flight per thread.
- **Lock-free hot path.** Epoch protection, `fetch_add` tail allocation, and a CAS-based hash index. Worker threads never take a lock on the data path.
- **One ring, one owner.** A single I/O thread owns the `io_uring` instance (`SINGLE_ISSUER` + `DEFER_TASKRUN`), so there is no submission-queue contention.

## Results

Flint compared against [Microsoft FASTER](https://github.com/microsoft/FASTER) using FASTER's own YCSB-style C++ benchmark harness, patched to add a Flint backend ([`bench/engine-hook.patch`](bench/engine-hook.patch)). 40 M keys with 8-byte keys and 8-byte values, 8 threads, 30-second runs.

| keys | workload | FASTER (M ops/s) | Flint (M ops/s) | speedup |
|---|---|--:|--:|--:|
| zipf | A (50% read / 50% upsert) | 4.556 | 6.204 | **1.36×** |
| zipf | RMW (100% read-modify-write) | 0.945 | 3.555 | **3.76×** |
| zipf | B (95% read / 5% upsert) | 0.530 | 0.953 | **1.80×** |
| zipf | C (100% read) | 0.203 | 0.700 | **3.45×** |
| uniform | A (50% read / 50% upsert) | 0.664 | 1.143 | **1.72×** |
| uniform | RMW (100% read-modify-write) | 0.212 | 0.436 | **2.06×** |
| uniform | B (95% read / 5% upsert) | 0.233 | 0.304 | **1.30×** |
| uniform | C (100% read) | 0.217 | 0.279 | **1.29×** |

**Reading the numbers.** The dataset (about 0.8 GB of log for 40 M records, plus a 2 GiB in-memory index) is larger than the data-buffer memory given to either engine, so a large share of reads miss RAM and cost a 4 KiB NVMe read. That is why throughput falls as the read share rises. Flint's lead is largest on skewed read-heavy and read-modify-write workloads (zipf RMW 3.8×, zipf C 3.5×), where in-place updates and the read cache absorb most of the traffic, and smallest on uniform read-heavy ones (1.3×), where little of the working set fits in RAM and both engines are mostly waiting on the SSD.


## Architecture

<p align="center">
  <img alt="Flint architecture: worker threads, in-memory components, I/O subsystem, NVMe device" src="images/architecture.svg" width="640">
</p>

| Component | Role |
|---|---|
| **Storage Engine API** | `put`, `get`, `del`, and batched `get_batch`, callable from any number of application threads. |
| **LogBuffer** | The in-memory head of the hybrid log: a ring of 4 KiB frames. Appends reserve space with a single `fetch_add` on the tail; records in the sealed-but-unflushed window are updated in place. |
| **Lock-free hash index** | Maps a 64-bit key hash to a 64-bit entry packing the log address, record size and a tombstone bit. Updated with CAS; tracks dead bytes to drive GC. |
| **Read cache** | 4-way set-associative, per-slot seqlock, CLOCK eviction. Also the DMA target of cold reads. |
| **Buffer pools** | Pre-registered, pinned slabs for the log, the cache and the garbage collector, so no I/O pays a per-request mapping cost. |
| **I/O thread** | The only submitter and reaper of the `io_uring`. Flushes full pages, serves cold reads (foreground first), schedules GC. |
| **Garbage collector** | Reads the oldest on-disk page into its private registered pool, re-appends still-live records, and CASes the index to the new address. |

### How it works

**Write path.** `put` hashes the key and looks it up in the index. If the record is in the in-place-updatable part of the log and the key and value sizes match, the value is overwritten in place. Otherwise the record is appended: space is reserved at the tail, the record is copied in, committed, and the index is advanced to the new address by CAS (addresses only move forward). `del` appends a tombstone. Writers run inside an epoch, so a frame is never reused while a reader may still be inside it.

**Read path.** A lookup walks three tiers: (1) the in-memory log if the address is at or above the head; (2) the read cache; (3) NVMe. A cold read claims a slot, acquires a cache frame, and hands the request to the I/O thread through a lock-free bitmap. The SSD DMAs the page directly into the cache frame, and the worker validates the page, copies the value, and publishes the frame. `get_batch` overlaps up to 24 such misses per thread.

**Flush.** When enough pages are sealed, the I/O thread finalizes each page header (magic, sequence number, record count, CRC32C), submits a 4 KiB `Write` for it, and later advances `flushed_until` and reclaims frames behind the head. Flushes yield to cold reads so foreground latency comes first.

**Garbage collection.** The on-disk log is circular. When dead bytes exceed about 25% of the data on disk, GC reads the oldest page, re-appends live records at the tail, and moves the index entries with `relocate_if_live`.

## Requirements

- **Linux 6.6 or newer**, x86-64. The ring uses `NO_SQARRAY`, `NO_MMAP`, `REGISTERED_FD_ONLY`, `SINGLE_ISSUER` and `DEFER_TASKRUN`, with 128-byte SQEs and 32-byte CQEs.
- An **NVMe namespace with a generic character device** (`/dev/ngXnY`), and permission to open it (root, or a udev rule granting your user access).
- A **dedicated partition** on that namespace (see below).
- **liburing**, a **C++20** compiler, and **CMake**.
- SSE4.2 for hardware CRC32C. Without it Flint falls back to a table-driven CRC.

## Dedicated partition 

Flint addresses the device by **namespace-absolute LBA** and bypasses the filesystem entirely. Nothing stops it from overwriting a filesystem, and the kernel does not enforce partition boundaries on passthrough I/O. So:

1. Create an **empty partition** that nothing mounts, and that has no filesystem, swap, RAID or LVM signature.
2. Give Flint its **start LBA** and **length in LBAs**. `/sys/class/block/<partition>/start` and `size` report these in **512-byte units regardless of the drive's logical block size**; convert if the namespace uses 4 KiB LBAs.
3. Size it for the live data plus garbage headroom. The on-disk log is circular, so a partition that is too small will wrap onto live data.

```bash
# example: inspect an existing partition (read-only commands)
lsblk -o NAME,SIZE,PARTLABEL,FSTYPE,MOUNTPOINTS /dev/nvme0n1
cat /sys/class/block/nvme0n1p4/start /sys/class/block/nvme0n1p4/size
cat /sys/block/nvme0n1/queue/logical_block_size
```

## Build

```bash
git clone --recurse-submodules https://github.com/ajchains/flint.git
cd flint
cmake -B build
cmake --build build -j
```

## Using Flint

Flint is a library. From CMake:

```cmake
add_subdirectory(flint)
target_link_libraries(my_app PRIVATE flint)
```

A minimal program. It takes the device and LBA range on the command line so that it cannot hit the wrong disk by accident:

```cpp
#include "StorageEngine.hpp"
#include <cstdio>
#include <cstdlib>
using namespace storage_engine;

int main(int argc, char** argv) {
    if (argc != 4) { std::fprintf(stderr, "usage: %s /dev/ngXnY base_lba nlba\n", argv[0]); return 2; }

    EngineConfig cfg{};
    cfg.backend_cfg      = { argv[1], std::strtoull(argv[2], nullptr, 10),
                                      std::strtoull(argv[3], nullptr, 10), /*queue_depth=*/256 };
    cfg.log_pool_bytes   = 256ull << 20;   // in-memory log
    cfg.cache_pool_bytes = 256ull << 20;   // read cache
    cfg.gc_pool_bytes    = 16ull  << 20;   // GC staging
    cfg.index_buckets    = 1u << 22;       // power of two, 64 B per bucket
    cfg.keep_flushed_pages = 32768;        // pages kept in RAM behind the flush point

    StorageEngine db(cfg);

    uint64_t key = 42, val = 7, out = 0;
    uint16_t n = 0;
    db.put(&key, sizeof key, &val, sizeof val);
    if (db.get(&key, sizeof key, &out, sizeof out, &n))
        std::printf("got %llu\n", (unsigned long long)out);
    db.del(&key, sizeof key);

    // Batched reads overlap cold misses (up to 24 in flight per thread).
    GetReq reqs[64]; uint64_t keys[64], vals[64];
    for (int i = 0; i < 64; i++) {
        keys[i] = i;
        reqs[i].key = &keys[i];  reqs[i].klen = sizeof(uint64_t);
        reqs[i].val_out = &vals[i]; reqs[i].max_vlen = sizeof(uint64_t);
    }
    uint64_t found = db.get_batch(reqs, 64);
    std::printf("%llu of 64 found\n", (unsigned long long)found);
}
```

### Configuration reference

| Field | Meaning |
|---|---|
| `backend_cfg.dev_path` | NVMe generic character device, e.g. `/dev/ng0n1` (not the block device). |
| `backend_cfg.base_lba`, `nlba` | First LBA and length of the dedicated partition, in the namespace's LBAs. |
| `backend_cfg.queue_depth` | `io_uring` queue depth. |
| `log_pool_bytes` | In-memory hybrid log. Must give a **power-of-two number of 4 KiB frames**. |
| `cache_pool_bytes` | Read cache. Power-of-two frame count, at least 4. |
| `gc_pool_bytes` | Staging pages for GC and cold-read fallback. |
| `index_buckets` | Hash index size, a power of two. Each bucket is 64 B and holds 4 entries. |
| `keep_flushed_pages` | Pages retained in RAM around the flush point: about ¾ stay mutable and ¼ stay as clean cache. |

## Reproducing the benchmarks

The benchmark is FASTER's own YCSB-style harness (`cc/benchmark-dir` in the FASTER repo), built twice from the same patched sources: once against FASTER and once with `-DUSE_MY_ENGINE` against Flint. The patch lives in [`bench/engine-hook.patch`](bench/engine-hook.patch) and applies cleanly to the pinned `src/third_party/FASTER` submodule.

**Harness invocation**

```
<harness-binary> <workload> <threads> <load_keys.dat> <run_keys.dat>
```
Passing uniform or zipf instead of file paths generates the 40 M keys in memory (bench/bench.sh automates the full run).

| workload id | mix |
|---|---|
| 0 | A: 50% read / 50% upsert |
| 1 | RMW: 100% read-modify-write |
| 2 | B: 95% read / 5% upsert |
| 3 | C: 100% read |

The key files are raw little-endian `uint64` arrays with exactly 40,000,000 entries each. The harness first loads the 40 M keys, then runs for 30 seconds over the run trace (repeating it if it is exhausted) and prints `ops/second/thread`.

**Results format.** The runner writes one CSV row per run:

```
engine,dist,workload_id,workload,threads,rep,ops_per_sec_per_thread,total_ops_per_sec
```

**Charts and the table above** are generated from those CSVs:

```bash
pip install matplotlib pandas
python3 bench/plot.py bench/results/ -o images
```

This writes light and dark SVGs for `images` and prints the markdown table. With several repetitions the bars show the median and the whiskers show min to max. With several thread counts it also writes a scaling chart.

> [!NOTE]
> Benchmark runs overwrite the partition you point them at. The same warning as above applies.

## Limitations

- **Record size.** A record must fit in a 4 KiB page: at most 4072 bytes of header, key and value together.
- **In-place updates** apply only when the new value has the same size as the old one and the record is still in the updatable window; otherwise the update is an append.
- **The index lives entirely in DRAM** (about 16 B per slot) and identifies keys by a 64-bit hash. A hash collision is detected on read by comparing the key, but colliding keys are not both stored.
- **Single I/O thread.** Flushes, GC, and cold-read submission are serialized on one core.
- **Linux, NVMe passthrough, x86-64 only.** There is no filesystem backend.
- **Not persistent (yet).** Currently it has no persistence mechanism and performance remains the primary goal.

## Repository layout

```
src/                         engine sources
src/third_party/FASTER/      Microsoft FASTER 
src/third_party/xxhash.h     xxHash 
bench/                       engine-hook.patch, runner scripts, plot.py, results
images/                      architecture diagram and benchmark charts
```

## Acknowledgements

Flint's design follows [FASTER](https://github.com/microsoft/FASTER) (Chandramouli et al., *FASTER: A Concurrent Key-Value Store with In-Place Updates*, SIGMOD 2018): the hybrid log, epoch protection, and the YCSB-style benchmark used here. FASTER is MIT-licensed. Hashing uses [xxHash](https://github.com/Cyan4973/xxHash) (BSD-2-Clause).
