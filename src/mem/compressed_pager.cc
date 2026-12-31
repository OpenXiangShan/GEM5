/***************************************************************************************
* Copyright (c) 2026 Beijing Institute of Open Source Chip
*
* DiffTest is licensed under Mulan PSL v2.
* You can use this software according to the terms and conditions of the Mulan PSL v2.
* You may obtain a copy of Mulan PSL v2 at:
*          http://license.coscl.org.cn/MulanPSL2
*
* THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
* EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
* MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
*
* See the Mulan PSL v2 for more details.
***************************************************************************************/

#include "mem/compressed_pager.hh"

#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace gem5
{
namespace mem_util
{

bool
CompressedPager::hasMagic(int fd)
{
    char magic[8];
    return pread(fd, magic, sizeof(magic), 0) == sizeof(magic) &&
           !memcmp(magic, "RTLCMPV2", sizeof(magic));
}

} // namespace mem_util
} // namespace gem5

#if defined(__linux__) && !defined(NO_ZSTD_COMPRESSION) && \
    __has_include(<linux/userfaultfd.h>)
#include <linux/userfaultfd.h>
#endif

#if defined(UFFD_USER_MODE_ONLY) && defined(UFFD_FEATURE_MINOR_SHMEM) && \
    defined(UFFDIO_REGISTER_MODE_MINOR) && defined(UFFDIO_CONTINUE)
#include <fcntl.h>
#include <linux/memfd.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <zstd.h>

#include <algorithm>
#include <cerrno>
#include <string>

namespace gem5
{
namespace mem_util
{
namespace
{
[[noreturn]] void
fail(const char *what)
{
    perror(what);
    exit(EXIT_FAILURE);
}

void
readExact(int fd, void *dest, size_t size, uint64_t offset)
{
    auto *p = static_cast<uint8_t *>(dest);
    while (size) {
        ssize_t n = pread(fd, p, size, offset);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            if (n == 0)
                errno = EIO;
            fail("read compressed RAM");
        }
        p += n;
        offset += n;
        size -= n;
    }
}
} // namespace

CompressedPager::CompressedPager(const char *path, uint64_t expectedSize)
{
    static_assert(sizeof(Entry) == 16, "RTLCMPV2 entry layout");
    int index = open(path, O_RDONLY | O_CLOEXEC);
    if (index < 0)
        fail("open compressed RAM index");
    struct
    {
        char magic[8];
        uint64_t chunk, bytes, count;
    } header;
    readExact(index, &header, sizeof(header), 0);
    pageSize = sysconf(_SC_PAGESIZE);
    if (memcmp(header.magic, "RTLCMPV2", 8) || header.bytes != expectedSize || header.chunk != chunkSize ||
            !header.bytes || pageSize != 4096 || header.bytes % pageSize ||
            header.count != (header.bytes + chunkSize - 1) / chunkSize) {
        fprintf(stderr, "Invalid RTLCMPV2 RAM index or RAM size\n");
        exit(EXIT_FAILURE);
    }
    length = header.bytes;
    entries.resize(header.count);
    pageState.resize((length / pageSize + 3) / 4);
    readExact(index, entries.data(), entries.size() * sizeof(Entry), sizeof(header));
    close(index);
    std::string name(path);
    name = name.substr(0, name.find_last_of('/') + 1) + "frames.zst";
    dataFd = open(name.c_str(), O_RDONLY | O_CLOEXEC);
    if (dataFd < 0)
        fail("open compressed RAM frames");
    rootFd = memfd_create("gem5-ram-compressed", MFD_CLOEXEC);
    if (rootFd < 0 || ftruncate(rootFd, length))
        fail("create compressed RAM backing");
    canonical = static_cast<uint8_t *>(mmap(nullptr, length, PROT_READ | PROT_WRITE, MAP_SHARED, rootFd, 0));
    if (canonical == MAP_FAILED)
        fail("map compressed RAM backing");
    if (madvise(canonical, length, MADV_NOHUGEPAGE))
        fail("disable compressed RAM huge pages");
    faultFd = syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY);
    if (faultFd < 0)
        fail("create compressed RAM userfaultfd");
    uffdio_api api{};
    api.api = UFFD_API;
    api.features = UFFD_FEATURE_MISSING_SHMEM | UFFD_FEATURE_MINOR_SHMEM;
    if (ioctl(faultFd, UFFDIO_API, &api))
        fail("initialize compressed RAM userfaultfd");
    worker = std::thread(&CompressedPager::serve, this);
}

void *
CompressedPager::mapPrivateBranch()
{
    void *p = mmap(nullptr, length, PROT_READ | PROT_WRITE, MAP_PRIVATE, rootFd, 0);
    if (p == MAP_FAILED)
        fail("map compressed RAM branch");
    std::lock_guard<std::mutex> guard(lock);
    aliases.push_back(reinterpret_cast<uint64_t>(p));
    uffdio_register reg{};
    reg.range.start = reinterpret_cast<uint64_t>(p);
    reg.range.len = length;
    reg.mode = UFFDIO_REGISTER_MODE_MISSING | UFFDIO_REGISTER_MODE_MINOR;
    if (ioctl(faultFd, UFFDIO_REGISTER, &reg))
        fail("register compressed RAM branch");
    return p;
}

void
CompressedPager::write(uint64_t offset, const void *data, uint64_t size)
{
    // The DUT write has already faulted in every destination page.
    std::lock_guard<std::mutex> guard(lock);
    memcpy(canonical + offset, data, size);
    for (uint64_t page = offset / pageSize; page < (offset + size + pageSize - 1) / pageSize; ++page)
        pageState[page / 4] = (pageState[page / 4] & ~(3U << (2 * (page % 4)))) | (1U << (2 * (page % 4)));
}

void
CompressedPager::serve()
{
    struct DecodedChunk
    {
        uint64_t index = UINT64_MAX;
        uint64_t used = 0;
        std::vector<uint8_t> data;
    };
    std::vector<DecodedChunk> cache(64);
    std::vector<uint8_t> packed(ZSTD_compressBound(chunkSize));
    ZSTD_DCtx *context = ZSTD_createDCtx();
    if (!context)
        fail("create compressed RAM decoder");
    uint64_t clock = 0;
    while (!stop.load()) {
        pollfd p{faultFd, POLLIN, 0};
        int ready = poll(&p, 1, 50);
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            fail("poll compressed RAM faults");
        }
        if (!ready)
            continue;
        uffd_msg msg{};
        ssize_t n = read(faultFd, &msg, sizeof(msg));
        if (n < 0 && (errno == EAGAIN || errno == EINTR))
            continue;
        if (n != sizeof(msg) || msg.event != UFFD_EVENT_PAGEFAULT) {
            fprintf(stderr, "Invalid compressed RAM fault event\n");
            exit(EXIT_FAILURE);
        }
        uint64_t address = msg.arg.pagefault.address & ~(pageSize - 1);
        std::unique_lock<std::mutex> guard(lock);
        auto alias = std::find_if(aliases.begin(), aliases.end(),
            [=](uint64_t base) { return address >= base && address - base < length; });
        if (alias == aliases.end()) {
            fprintf(stderr, "Unknown compressed RAM fault address\n");
            exit(EXIT_FAILURE);
        }
        uint64_t offset = address - *alias;
        uint64_t number = offset / pageSize;
        uint8_t shift = 2 * (number % 4);
        uint8_t state = (pageState[number / 4] >> shift) & 3;
        bool zero = state == 2;
        if (!state) {
            // The decoder and cache belong to this worker; do not block writes or
            // branch registration while reading and decoding the immutable image.
            guard.unlock();
            uint64_t i = offset / chunkSize;
            const auto &entry = entries[i];
            const uint8_t *page = nullptr;
            if (entry.compressed) {
                auto slot = std::find_if(cache.begin(), cache.end(),
                    [=](const DecodedChunk &chunk) { return chunk.index == i; });
                if (slot == cache.end()) {
                    slot = std::min_element(cache.begin(), cache.end(),
                        [](const DecodedChunk &a, const DecodedChunk &b) { return a.used < b.used; });
                    if (entry.compressed > packed.size() ||
                        entry.decoded != std::min(chunkSize, length - i * chunkSize)) {
                        fprintf(stderr, "Invalid compressed RAM frame size\n");
                        exit(EXIT_FAILURE);
                    }
                    slot->data.resize(chunkSize);
                    readExact(dataFd, packed.data(), entry.compressed, entry.offset);
                    size_t size = ZSTD_decompressDCtx(context, slot->data.data(),
                        slot->data.size(), packed.data(), entry.compressed);
                    if (ZSTD_isError(size) || size != entry.decoded) {
                        fprintf(stderr, "Cannot decompress RAM frame %lu\n", i);
                        exit(EXIT_FAILURE);
                    }
                    slot->index = i;
                }
                slot->used = ++clock;
                page = slot->data.data() + offset % chunkSize;
            }
            zero = !page || std::all_of(page, page + pageSize, [](uint8_t byte) { return byte == 0; });
            guard.lock();
            uint8_t current = (pageState[number / 4] >> shift) & 3;
            if (current) {
                zero = current == 2;
            } else {
                if (!zero)
                    memcpy(canonical + offset, page, pageSize);
                pageState[number / 4] |= (zero ? 2U : 1U) << shift;
            }
        }
        if (zero) {
            // Resolve a zero subpage without allocating a page in canonical shmem.
            uffdio_zeropage zp{};
            zp.range.start = address;
            zp.range.len = pageSize;
            if (ioctl(faultFd, UFFDIO_ZEROPAGE, &zp) && errno != EEXIST)
                fail("zero compressed RAM fault");
            continue;
        }
        uffdio_continue cont{};
        cont.range.start = address;
        cont.range.len = pageSize;
        // A queued fault for the same page may already have installed its PTE.
        if (ioctl(faultFd, UFFDIO_CONTINUE, &cont) && errno != EEXIST)
            fail("continue compressed RAM fault");
    }
    ZSTD_freeDCtx(context);
}

CompressedPager::~CompressedPager()
{
    stop.store(true);
    worker.join();
    close(faultFd);
    munmap(canonical, length);
    close(rootFd);
    close(dataFd);
}

} // namespace mem_util
} // namespace gem5
#else
namespace gem5
{
namespace mem_util
{
CompressedPager::CompressedPager(const char *, uint64_t)
{
    fprintf(stderr, "RTLCMPV2 requires Linux userfaultfd and zstd support\n");
    exit(EXIT_FAILURE);
}
CompressedPager::~CompressedPager() {}
void *CompressedPager::mapPrivateBranch() { return nullptr; }
void CompressedPager::write(uint64_t, const void *, uint64_t) {}
} // namespace mem_util
} // namespace gem5
#endif
