/*
 * Copyright (c) 2012, 2014, 2018 ARM Limited
 * All rights reserved
 *
 * The license below extends only to copyright in the software and shall
 * not be construed as granting a license to any other intellectual
 * property including but not limited to intellectual property relating
 * to a hardware implementation of the functionality of the software
 * licensed hereunder.  You may use the software subject to the license
 * terms below provided that you ensure that this notice is replicated
 * unmodified and in its entirety in all distributions of the software,
 * modified or unmodified, in source code or in binary form.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met: redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer;
 * redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution;
 * neither the name of the copyright holders nor the names of its
 * contributors may be used to endorse or promote products derived from
 * this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "mem/physical.hh"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/user.h>
#include <unistd.h>
#include <zlib.h>
#include <zstd.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>

#include "base/intmath.hh"
#include "base/logging.hh"
#include "base/trace.hh"
#include "debug/AddrRanges.hh"
#include "debug/Checkpoint.hh"
#include "mem/abstract_mem.hh"
#include "mem/mem_util.hh"
#include "mem/packet.hh"
#include "sim/byteswap.hh"
#include "sim/serialize.hh"
#include "sim/sim_exit.hh"

/**
 * On Linux, MAP_NORESERVE allow us to simulate a very large memory
 * without committing to actually providing the swap space on the
 * host. On FreeBSD or OSX the MAP_NORESERVE flag does not exist,
 * so simply make it 0.
 */
#if defined(__APPLE__) || defined(__FreeBSD__)
#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0
#endif
#endif

uint8_t *pmemStart;
uint64_t pmemSize;

namespace gem5
{

namespace memory
{

PhysicalMemory::PhysicalMemory(const std::string& _name,
                               const std::vector<AbstractMemory*>& _memories,
                               bool mmap_using_noreserve,
                               const std::string& shared_backstore,
                               bool enable_h_gcpt,
                               bool restore_from_gcpt,
                               const std::string& gcpt_restorer_path,
                               const std::string& gcpt_path,
                               bool map_to_raw_cpt,
                               bool auto_unlink_shared_backstore,
                               unsigned gcpt_restorer_size_limit,
                               mem_util::DedupMemory *dedup_mem_manager,
                               bool enable_mem_dedup) :
    _name(_name), size(0), mmapUsingNoReserve(mmap_using_noreserve),
    sharedBackstore(shared_backstore), sharedBackstoreSize(0),
    pageSize(sysconf(_SC_PAGE_SIZE)),
    enableHGcpt(enable_h_gcpt),
    restoreFromXiangshanCpt(restore_from_gcpt),
    gCptRestorerPath(gcpt_restorer_path),
    xsCptPath(gcpt_path), mapToRawCpt(map_to_raw_cpt), gcptRestorerSizeLimit(gcpt_restorer_size_limit),
    enableDedup(enable_mem_dedup),
    dedupMemManager(dedup_mem_manager)
{
    // Register cleanup callback if requested.
    if (auto_unlink_shared_backstore && !sharedBackstore.empty()) {
        registerExitCallback([=]() { shm_unlink(shared_backstore.c_str()); });
    }

    if (mmap_using_noreserve)
        warn("Not reserving swap space. May cause SIGSEGV on actual usage\n");

    // add the memories from the system to the address map as
    // appropriate
    for (const auto& m : _memories) {
        // only add the memory if it is part of the global address map
        if (m->isInAddrMap()) {
            memories.push_back(m);

            // calculate the total size once and for all
            size += m->size();

            // add the range to our interval tree and make sure it does not
            // intersect an existing range
            fatal_if(addrMap.insert(m->getAddrRange(), m) == addrMap.end(),
                     "Memory address range for %s is overlapping\n",
                     m->name());
        } else {
            // this type of memory is used e.g. as reference memory by
            // Ruby, and they also needs a backing store, but should
            // not be part of the global address map
            DPRINTF(AddrRanges,
                    "Skipping memory %s that is not in global address map\n",
                    m->name());

            // sanity check
            fatal_if(m->getAddrRange().interleaved(),
                     "Memory %s that is not in the global address map cannot "
                     "be interleaved\n", m->name());

            // simply do it independently, also note that this kind of
            // memories are allowed to overlap in the logic address
            // map
            std::vector<AbstractMemory*> unmapped_mems{m};
            createBackingStore(m->getAddrRange(), unmapped_mems,
                               m->isConfReported(), m->isInAddrMap(),
                               m->isKvmMap());
        }
    }

    // iterate over the increasing addresses and chunks of contiguous
    // space to be mapped to backing store, create it and inform the
    // memories
    std::vector<AddrRange> intlv_ranges;
    std::vector<AbstractMemory*> curr_memories;
    for (const auto& r : addrMap) {
        // simply skip past all memories that are null and hence do
        // not need any backing store
        if (!r.second->isNull()) {
            // if the range is interleaved then save it for now
            if (r.first.interleaved()) {
                if (enableDedup) {
                    panic("Dedup mem only support one continuous range!");
                }

                // if we already got interleaved ranges that are not
                // part of the same range, then first do a merge
                // before we add the new one
                if (!intlv_ranges.empty() &&
                    !intlv_ranges.back().mergesWith(r.first)) {
                    AddrRange merged_range(intlv_ranges);

                    AbstractMemory *f = curr_memories.front();
                    for (const auto& c : curr_memories)
                        if (f->isConfReported() != c->isConfReported() ||
                            f->isInAddrMap() != c->isInAddrMap() ||
                            f->isKvmMap() != c->isKvmMap())
                            fatal("Inconsistent flags in an interleaved "
                                  "range\n");

                    createBackingStore(merged_range, curr_memories,
                                       f->isConfReported(), f->isInAddrMap(),
                                       f->isKvmMap());

                    intlv_ranges.clear();
                    curr_memories.clear();
                }
                intlv_ranges.push_back(r.first);
                curr_memories.push_back(r.second);
            } else {
                std::vector<AbstractMemory*> single_memory{r.second};
                createBackingStore(r.first, single_memory,
                                   r.second->isConfReported(),
                                   r.second->isInAddrMap(),
                                   r.second->isKvmMap());
            }
        }
    }

    // if there is still interleaved ranges waiting to be merged, go
    // ahead and do it
    if (!intlv_ranges.empty()) {
        AddrRange merged_range(intlv_ranges);

        AbstractMemory *f = curr_memories.front();
        for (const auto& c : curr_memories)
            if (f->isConfReported() != c->isConfReported() ||
                f->isInAddrMap() != c->isInAddrMap() ||
                f->isKvmMap() != c->isKvmMap())
                fatal("Inconsistent flags in an interleaved "
                      "range\n");

        createBackingStore(merged_range, curr_memories,
                           f->isConfReported(), f->isInAddrMap(),
                           f->isKvmMap());
    }
}

void
PhysicalMemory::createBackingStore(
        AddrRange range, const std::vector<AbstractMemory*>& _memories,
        bool conf_table_reported, bool in_addr_map, bool kvm_map)
{
    panic_if(range.interleaved(),
             "Cannot create backing store for interleaved range %s\n",
              range.to_string());

    // perform the actual mmap
    DPRINTF(AddrRanges, "Creating backing store for range %s with size %d\n",
            range.to_string(), range.size());

    int shm_fd;
    int map_flags;
    off_t map_offset;

    if (sharedBackstore.empty()) {
        shm_fd = -1;
        map_flags =  MAP_ANON | MAP_PRIVATE;
        map_offset = 0;
    } else {
        // Newly create backstore will be located after previous one.
        map_offset = sharedBackstoreSize;
        // mmap requires the offset to be multiple of page, so we need to
        // upscale the range size.
        sharedBackstoreSize += roundUp(range.size(), pageSize);
        DPRINTF(AddrRanges, "Sharing backing store as %s at offset %llu\n",
                sharedBackstore.c_str(), (uint64_t)map_offset);
        shm_fd = shm_open(sharedBackstore.c_str(), O_CREAT | O_RDWR, 0666);
        if (shm_fd == -1)
               panic("Shared memory failed");
        if (ftruncate(shm_fd, sharedBackstoreSize))
               panic("Setting size of shared memory failed");
        map_flags = MAP_SHARED;
    }

    // to be able to simulate very large memories, the user can opt to
    // pass noreserve to mmap
    if (mmapUsingNoReserve) {
        map_flags |= MAP_NORESERVE;
    }
    uint8_t* pmem = nullptr;
    if (!mapToRawCpt) {
        if (enableDedup) {
            if (shm_fd != -1) {
                panic(
                    "Dedup mem treates shared backstore as a read-only checkpoint, while original shared backstore is "
                    "read-write which intends to persist updates from GEM5. They are mutually exclusive.");
                pmem = (uint8_t*)MAP_FAILED;
            } else {
                // Create a common ``root'' memory
                warn("creating backingstore: Creating a shared read-only root memory for dedup\n");
                pmem = dedupMemManager->createSharedReadOnlyRoot(range.size());
            }
        } else {
            pmem = (uint8_t*)mmap(NULL, range.size(), PROT_READ | PROT_WRITE, map_flags, shm_fd, map_offset);
        }

        if (pmem == (uint8_t*)MAP_FAILED) {
            perror("mmap");
            fatal("Could not mmap %d bytes for range %s!\n", range.size(),
                  range.to_string());
        }
        // For Difftest copy memory
        pmemStart = pmem;
        pmemSize = range.size();
    }

    // remember this backing store so we can checkpoint it and unmap
    // it appropriately
    backingStore.emplace_back(range, pmem,
                              conf_table_reported, in_addr_map, kvm_map,
                              shm_fd, map_offset, enableDedup);

    if (!mapToRawCpt) {
        assert(pmem);
        // point the memories to their backing store
        for (const auto& m : _memories) {
            DPRINTF(AddrRanges, "Mapping memory %s to backing store\n",
                    m->name());
            m->setBackingStore(pmem);
        }
    } else {
        for (const auto& m : _memories) {
            DPRINTF(AddrRanges, "Do not create backing store for mmaped memory %s\n", m->name());
        }
    }
}

PhysicalMemory::~PhysicalMemory()
{
    // unmap the backing store
    for (auto& s : backingStore) {
        // If it is managed by dedup, then it will be unmapped by dedup
        if (!s.isDedupManaged) {
            munmap((char*)s.pmem, s.range.size());
        }
    }
}

bool
PhysicalMemory::isMemAddr(Addr addr) const
{
    return addrMap.contains(addr) != addrMap.end();
}

Addr
PhysicalMemory::getStartaddr() const
{
    return addrMap.begin()->first.start();
}

AddrRangeList
PhysicalMemory::getConfAddrRanges() const
{
    // this could be done once in the constructor, but since it is unlikely to
    // be called more than once the iteration should not be a problem
    AddrRangeList ranges;
    std::vector<AddrRange> intlv_ranges;
    for (const auto& r : addrMap) {
        if (r.second->isConfReported()) {
            // if the range is interleaved then save it for now
            if (r.first.interleaved()) {
                // if we already got interleaved ranges that are not
                // part of the same range, then first do a merge
                // before we add the new one
                if (!intlv_ranges.empty() &&
                    !intlv_ranges.back().mergesWith(r.first)) {
                    ranges.push_back(AddrRange(intlv_ranges));
                    intlv_ranges.clear();
                }
                intlv_ranges.push_back(r.first);
            } else {
                // keep the current range
                ranges.push_back(r.first);
            }
        }
    }

    // if there is still interleaved ranges waiting to be merged,
    // go ahead and do it
    if (!intlv_ranges.empty()) {
        ranges.push_back(AddrRange(intlv_ranges));
    }

    return ranges;
}

void
PhysicalMemory::access(PacketPtr pkt)
{
    assert(pkt->isRequest());
    const auto& m = addrMap.contains(pkt->getAddrRange());
    assert(m != addrMap.end());
    m->second->access(pkt);
}

void
PhysicalMemory::functionalAccess(PacketPtr pkt)
{
    assert(pkt->isRequest());
    const auto& m = addrMap.contains(pkt->getAddrRange());
    assert(m != addrMap.end());
    m->second->functionalAccess(pkt);
}

void
PhysicalMemory::serialize(CheckpointOut &cp) const
{
    // serialize all the locked addresses and their context ids
    std::vector<Addr> lal_addr;
    std::vector<ContextID> lal_cid;

    for (auto& m : memories) {
        const std::list<LockedAddr>& locked_addrs = m->getLockedAddrList();
        for (const auto& l : locked_addrs) {
            lal_addr.push_back(l.addr);
            lal_cid.push_back(l.contextId);
        }
    }

    SERIALIZE_CONTAINER(lal_addr);
    SERIALIZE_CONTAINER(lal_cid);

    // serialize the backing stores
    unsigned int nbr_of_stores = backingStore.size();
    SERIALIZE_SCALAR(nbr_of_stores);

    unsigned int store_id = 0;
    // store each backing store memory segment in a file
    for (auto& s : backingStore) {
        ScopedCheckpointSection sec(cp, csprintf("store%d", store_id));
        serializeStore(cp, store_id++, s.range, s.pmem);
    }
}

void
PhysicalMemory::serializeStore(CheckpointOut &cp, unsigned int store_id,
                               AddrRange range, uint8_t* pmem) const
{
    // we cannot use the address range for the name as the
    // memories that are not part of the address map can overlap
    std::string filename =
        name() + ".store" + std::to_string(store_id) + ".pmem";
    long range_size = range.size();

    DPRINTF(Checkpoint, "Serializing physical memory %s with size %d\n",
            filename, range_size);

    SERIALIZE_SCALAR(store_id);
    SERIALIZE_SCALAR(filename);
    SERIALIZE_SCALAR(range_size);

    // write memory file
    std::string filepath = CheckpointIn::dir() + "/" + filename.c_str();
    gzFile compressed_mem = gzopen(filepath.c_str(), "wb");
    if (compressed_mem == NULL)
        fatal("Can't open physical memory checkpoint file '%s'\n",
              filename);

    uint64_t pass_size = 0;

    // gzwrite fails if (int)len < 0 (gzwrite returns int)
    for (uint64_t written = 0; written < range.size();
         written += pass_size) {
        pass_size = (uint64_t)INT_MAX < (range.size() - written) ?
            (uint64_t)INT_MAX : (range.size() - written);

        if (gzwrite(compressed_mem, pmem + written,
                    (unsigned int) pass_size) != (int) pass_size) {
            fatal("Write failed on physical memory checkpoint file '%s'\n",
                  filename);
        }
    }

    // close the compressed stream and check that the exit status
    // is zero
    if (gzclose(compressed_mem))
        fatal("Close failed on physical memory checkpoint file '%s'\n",
              filename);

}

void
PhysicalMemory::unserialize(CheckpointIn &cp)
{
    // unserialize the locked addresses and map them to the
    // appropriate memory controller
    std::vector<Addr> lal_addr;
    std::vector<ContextID> lal_cid;
    UNSERIALIZE_CONTAINER(lal_addr);
    UNSERIALIZE_CONTAINER(lal_cid);
    for (size_t i = 0; i < lal_addr.size(); ++i) {
        const auto& m = addrMap.contains(lal_addr[i]);
        m->second->addLockedAddr(LockedAddr(lal_addr[i], lal_cid[i]));
    }

    // unserialize the backing stores
    unsigned int nbr_of_stores;
    UNSERIALIZE_SCALAR(nbr_of_stores);

    for (unsigned int i = 0; i < nbr_of_stores; ++i) {
        ScopedCheckpointSection sec(cp, csprintf("store%d", i));
        unserializeStore(cp);
    }

}

void
PhysicalMemory::unserializeStore(CheckpointIn &cp)
{
    unsigned int store_id;
    UNSERIALIZE_SCALAR(store_id);

    std::string filename;
    UNSERIALIZE_SCALAR(filename);
    std::string filepath = cp.getCptDir() + "/" + filename;
    long range_size;
    UNSERIALIZE_SCALAR(range_size);

    unserializeStoreFrom(filepath, store_id, range_size);
}
void
PhysicalMemory::unserializeStoreFromFile(std::string filepath)
{
    warn("Unserializing physical memory from file %s\n", filepath.c_str());
    unserializeStoreFrom(filepath, 0, 0);
}

static bool
hasGzipMagic(int fd)
{
    uint8_t buf[2] = {0};
    size_t sz = pread(fd, buf, 2, 0);
    panic_if(sz != 2, "Couldn't read magic bytes from object file");
    return ((buf[0] == 0x1f) && (buf[1] == 0x8b));
}

static bool
hasZSTDMagic(int fd)
{
    uint8_t buf[4];
    size_t sz = pread(fd, buf, 4, 0);
    panic_if(sz != 4, "Couldn't read magic bytes from object file");
    const uint8_t zstd_magic[4] = {0x28, 0xB5, 0x2F, 0xFD};
    return memcmp(buf, zstd_magic, 4) == 0;
}

void
PhysicalMemory::unserializeStoreFrom(std::string filepath,
        unsigned store_id, long range_size)
{

    int fd = open(filepath.c_str(), O_RDONLY);
    fatal_if(fd < 0,
                "Failed to open file %s.\n"
                "This error typically occurs when the file path specified is "
                "incorrect.\n",
                filepath);
    // mmap memoryfile
    bool is_gz = hasGzipMagic(fd);
    bool is_zstd = hasZSTDMagic(fd);
    close(fd);
    if (!is_gz && !is_zstd) {  // Restoring from memory image checkpoint
        fd = open(filepath.c_str(), O_RDONLY);

        assert(mapToRawCpt &&
               "When using raw checkpoint, the memory must be directly mapped "
               "to it to speed up init\n");
        DPRINTF(Checkpoint, "Checkpoint file is not gz, treate it as raw bin, using mmap\n");

        assert(store_id == 0);
        fatal_if(fd < 0,
                 "Failed to open file %s.\n"
                 "This error typically occurs when the file path specified is "
                 "incorrect.\n",
                 filepath);
        // Find the length of the file by seeking to the end.
        off_t off = lseek(fd, 0, SEEK_END);
        fatal_if(off < 0, "Failed to determine size of file %s.\n", filepath);
        auto file_len = static_cast<size_t>(off);

        assert(backingStore[store_id].pmem == nullptr);

        if (file_len < size) {
            // For small file, anonymous map + file copy
            if (enableDedup) {
                // Create a common ``root'' memory
                backingStore[store_id].pmem = dedupMemManager->createSharedReadOnlyRoot(size);
            } else {
                backingStore[store_id].pmem =
                    (uint8_t*)mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            }
            assert(backingStore[store_id].pmem != MAP_FAILED);

            // Then copy file into pmem
            inform("copying %s to pmem %#lx",
                   filepath, (uint64_t)backingStore[store_id].pmem);
            lseek(fd, 0, SEEK_SET);
            auto bytes = read(fd, backingStore[store_id].pmem, file_len);
            assert(bytes == file_len);
            if (enableDedup) {
                backingStore[store_id].pmem = dedupMemManager->createCopyOnWriteBranch();
            }
        } else {
            // For large file, map to file directly
            if (enableDedup) {
                // Firstly, create a shared map to this file; then pmem and other branch memories will be created based
                // on this shared map
                dedupMemManager->initRootFromExistingFile(fd, filepath.c_str());
                // Then map pmem to one of a branch memory, whose update is not visable to other branches (PRIVATE) and
                // not to the backed file
                backingStore[store_id].pmem = dedupMemManager->createCopyOnWriteBranch();
            } else {
                backingStore[store_id].pmem =
                    (uint8_t*)mmap(NULL, file_len, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
            }
            assert(backingStore[store_id].pmem != MAP_FAILED);
            inform("mmap %s to %#lx, setting backing store pointer to it",
                   filepath, (uint64_t)backingStore[store_id].pmem);
        }

        // For Difftest copy memory
        pmemStart = backingStore[store_id].pmem;
        pmemSize = std::max<uint64_t>(file_len, size);

        inform("First 4 bytes are 0x%x 0x%x 0x%x 0x%x\n",
            pmemStart[0],pmemStart[1],pmemStart[2],pmemStart[3]);

        close(fd);
        // point the memories to their backing store
        for (const auto& m : memories) {
            DPRINTF(AddrRanges, "Mapping memory %s to backing store %#lx\n",
                    m->name(), (uint64_t)backingStore[store_id].pmem);
            m->setBackingStore(backingStore[store_id].pmem);
        }
        return;
    }

    // Validate and read any external GCPT override before touching guest RAM.
    const auto gcpt_restorer = loadGCptRestorer(store_id);

    if (is_gz) {
        unserializeFromGz(filepath, store_id, range_size);
    } else {  // is zstd
        unserializeFromZstd(filepath, store_id, range_size);
    }

    if (!gcpt_restorer.empty()) {
        std::memcpy(backingStore[store_id].pmem,
                    gcpt_restorer.data(), gcpt_restorer.size());
        warn("gcpt restore size: %u\n",
             static_cast<uint32_t>(gcpt_restorer.size()));
    }

    if (enableDedup) {
        // After restore and overriding, map pmem to one of a branch memory, whose update is not visable to other
        // branches (PRIVATE)
        warn("Checkpoint restored, switch the memory array used for real simulation to PRIVATE");
        dedupMemManager->syncRootUpdates();
        backingStore[store_id].pmem = dedupMemManager->createCopyOnWriteBranch();

        warn("Has created a copy-on-write branch for the restored memory\n");
        for (const auto& m : memories) {
            DPRINTF(AddrRanges, "Remapping memory %s to backing store %#lx\n",
                    m->name(), (uint64_t)backingStore[store_id].pmem);
            m->setBackingStore(backingStore[store_id].pmem);
        }
    }
}

void
PhysicalMemory::unserializeFromGz(std::string filepath, unsigned store_id, long range_size)
{

    gzFile compressed_mem = gzopen(filepath.c_str(), "rb");

    if (compressed_mem == nullptr)
        fatal("Can't open checkpoint file '%s'", filepath.c_str());

    // we've already got the actual backing store mapped
    uint8_t* pmem = backingStore[store_id].pmem;
    AddrRange range = backingStore[store_id].range;
    assert(pmem);

    if (range_size != 0) {
        DPRINTF(Checkpoint, "Unserializing physical memory %s with size %d\n",
                filepath.c_str(), range_size);

        if (range_size != (long)range.size()) {
            fatal("Memory range size has changed! Saw %lld, expected %lld\n",
                  range_size, range.size());
        }
    }

    uint64_t curr_size = 0;
    const uint32_t chunk_size = 16384;
    long* temp_page = new long[chunk_size];
    assert(temp_page);
    long* pmem_current;
    uint32_t bytes_read;
    while (curr_size < range.size()) {
        bytes_read = gzread(compressed_mem, temp_page, chunk_size);
        if (bytes_read == 0)
            break;

        assert(bytes_read % sizeof(long) == 0);

        for (uint32_t x = 0; x < bytes_read / sizeof(long); x++) {
            // Only copy bytes that are non-zero, so we don't give
            // the VM system hell
            if (*(temp_page + x) != 0) {
                pmem_current = (long*)(pmem + curr_size + x * sizeof(long));
                *pmem_current = *(temp_page + x);
            }
        }
        curr_size += bytes_read;
    }

    delete[] temp_page;

    if (gzclose(compressed_mem))
        fatal("Close failed on physical memory checkpoint file '%s'\n",
              filepath.c_str());
}

static bool
hasGCptSizeHeader(uint32_t entry_inst)
{
    // Headered GCPT binaries begin with `j <entry>` (jal x0, imm) jumping
    // past the 4-byte restore length stored at offset 4.
    if ((entry_inst & 0xfff) != 0x06f) {
        return false;
    }
    const int32_t imm =
        (static_cast<int32_t>(entry_inst & 0x80000000U) >> 11) |
        static_cast<int32_t>(entry_inst & 0x000ff000U) |
        static_cast<int32_t>((entry_inst >> 9) & 0x00000800U) |
        static_cast<int32_t>((entry_inst >> 20) & 0x000007feU);
    return imm >= 8;
}

std::vector<uint8_t>
PhysicalMemory::loadGCptRestorer(unsigned store_id)
{
    if (enableHGcpt && (gCptRestorerPath.empty() || gCptRestorerPath == "None")) {
        inform("Using embedded H checkpoint restorer");
        return {};
    }
    if (restoreFromXiangshanCpt && !gCptRestorerPath.empty()) {
        if (gCptRestorerPath == "None") {
            warn("gcpt restore is None\n");
            return {};
        }
        warn("Overriding Gcpt restorer\n");
        warn("gCptRestorerPath: %s\n", gCptRestorerPath.c_str());

        uint32_t restorer_size;

        FILE *fp = fopen(gCptRestorerPath.c_str(), "rb");
        if (!fp) {
            panic("Can not open '%s'", gCptRestorerPath);
        }
        if (fseek(fp, 0, SEEK_END) != 0) {
            fatal("Cannot seek in '%s'", gCptRestorerPath);
        }
        const long file_len = ftell(fp);
        uint32_t header[2];
        if (file_len < 8 || fseek(fp, 0, SEEK_SET) != 0 ||
            fread(header, sizeof(uint32_t), 2, fp) != 2) {
            fatal("Cannot read GCPT header from '%s'", gCptRestorerPath);
        }
        if (hasGCptSizeHeader(letoh(header[0]))) {
            // Only the prefix specified in the GCPT header may replace guest RAM.
            restorer_size = letoh(header[1]);
            // The legacy 0x700 cap predates Alpha's size header.
            const unsigned limit = gcptRestorerSizeLimit == 0x700 ?
                0x1000 : gcptRestorerSizeLimit;
            if (restorer_size < 8 || restorer_size > file_len ||
                restorer_size > limit) {
                fatal("Invalid GCPT restore size %u in '%s'", restorer_size,
                      gCptRestorerPath);
            }
        } else if (file_len <= gcptRestorerSizeLimit) {
            restorer_size = file_len;
        } else {
            warn("Gcpt restorer file size %ld is larger than limit %u, is partially loaded\n",
                 file_len, gcptRestorerSizeLimit);
            restorer_size = gcptRestorerSizeLimit;
        }
        if (restorer_size > backingStore[store_id].range.size()) {
            fatal("Invalid GCPT restore size %u in '%s'", restorer_size,
                  gCptRestorerPath);
        }
        std::vector<uint8_t> restorer(restorer_size);
        if (fseek(fp, 0, SEEK_SET) != 0 ||
            fread(restorer.data(), 1, restorer_size, fp) != restorer_size) {
            fatal("Short read of GCPT prefix from '%s'", gCptRestorerPath);
        }
        fclose(fp);
        return restorer;
    }
    return {};
}

void
PhysicalMemory::unserializeFromZstd(std::string filepath, unsigned store_id, long range_size)
{
    uint8_t* pmem = backingStore[store_id].pmem;
    AddrRange range = backingStore[store_id].range;

    auto fd = open(filepath.c_str(), O_RDONLY);
    if (fd < 0) {
        fatal("Cannot open compressed file %s\n", filepath.c_str());
    }

    auto file_size = lseek(fd, 0, SEEK_END);
    if (file_size < 0) {
        close(fd);
        fatal("Failed to determine size of compressed file %s\n", filepath.c_str());
    }
    if (file_size == 0) {
        close(fd);
        fatal("File size is zero\n");
    }
    lseek(fd, 0, SEEK_SET);
    warn("Read zstd file size %lu\n", file_size);

    const size_t compress_file_buffer_size = ZSTD_DStreamInSize();
    auto compress_file_buffer = static_cast<uint8_t*>(malloc(compress_file_buffer_size));
    if (!compress_file_buffer) {
        close(fd);
        fatal("Compress file buffer create failed\n");
    }

    // Stream compressed input to avoid large allocations and large single read() calls.
    ZSTD_inBuffer input = {compress_file_buffer, 0, 0};

    constexpr size_t bufferBytes = 128 * 1024;
    auto *decompress_file_buffer = static_cast<uint8_t *>(malloc(bufferBytes));
    if (!decompress_file_buffer) {
        free(compress_file_buffer);
        close(fd);
        fatal("Decompress file creating failed\n");
    }


    // create and init decompress stream object
    ZSTD_DStream* dstream = ZSTD_createDStream();
    if (!dstream) {
        free(compress_file_buffer);
        free(decompress_file_buffer);
        close(fd);
        fatal("Cannot create zstd dstream object\n");
    }

    size_t init_result = ZSTD_initDStream(dstream);
    if (ZSTD_isError(init_result)) {
        ZSTD_freeDStream(dstream);
        free(compress_file_buffer);
        free(decompress_file_buffer);
        close(fd);
        fatal("Cannot init dstream object: %s\n", ZSTD_getErrorName(init_result));
    }

    // A decoder call can stop in the middle of a word. Keep appending
    // across calls and frames so only the end of the image needs a tail.
    ZSTD_outBuffer output = {decompress_file_buffer, bufferBytes, 0};
    uint64_t total_write_size = 0;
    uint64_t nonZeroBytes = 0;
    auto flushOutput = [&]() {
        static constexpr uint8_t zeros[4096] = {};
        for (size_t off = 0; off < output.pos; off += sizeof(zeros)) {
            const size_t len = std::min(sizeof(zeros), output.pos - off);
            const auto *src = decompress_file_buffer + off;
            if (std::memcmp(src, zeros, len) == 0)
                continue;

            // Mixed blocks keep the original sparse, word-sized writes.
            auto *dst = pmem + total_write_size + off;
            const size_t whole = len - len % sizeof(uint64_t);
            size_t written = 0;
            for (size_t i = 0; i < whole; i += sizeof(uint64_t)) {
                uint64_t word;
                std::memcpy(&word, src + i, sizeof(word));
                if (word != 0) {
                    std::memcpy(dst + i, &word, sizeof(word));
                    written += sizeof(word);
                }
            }
            nonZeroBytes += written;
            const size_t tail = len - whole;
            if (tail && std::memcmp(src + whole, zeros, tail) != 0) {
                std::memcpy(dst + whole, src + whole, tail);
                nonZeroBytes += tail;
            }
        }
        total_write_size += output.pos;
        output.pos = 0;
    };

    size_t last_result = 1;

    while (true) {
        ssize_t bytes_read = 0;
        do {
            bytes_read = read(fd, compress_file_buffer, compress_file_buffer_size);
        } while (bytes_read < 0 && errno == EINTR);

        if (bytes_read < 0) {
            ZSTD_freeDStream(dstream);
            free(compress_file_buffer);
            free(decompress_file_buffer);
            close(fd);
            fatal("Compress file read failed\n");
        }

        if (bytes_read == 0) {
            break;
        }

        input.src = compress_file_buffer;
        input.size = static_cast<size_t>(bytes_read);
        input.pos = 0;

        bool full;
        do {
            last_result = ZSTD_decompressStream(dstream, &output, &input);
            if (ZSTD_isError(last_result)) {
                ZSTD_freeDStream(dstream);
                free(compress_file_buffer);
                free(decompress_file_buffer);
                close(fd);
                fatal("Decompress failed: %s\n", ZSTD_getErrorName(last_result));
            }

            if (output.pos > range.size() - total_write_size) {
                ZSTD_freeDStream(dstream);
                free(compress_file_buffer);
                free(decompress_file_buffer);
                close(fd);
                fatal("Decompress failed: No error detected. Binary size is larger than memory!\n");
            }

            // A full buffer can leave decoded bytes inside the stream
            // even after all the input has been consumed.
            full = output.pos == output.size;
            if (full)
                flushOutput();
        } while (input.pos < input.size || (full && last_result != 0));
    }

    if (last_result != 0) {
        ZSTD_freeDStream(dstream);
        free(compress_file_buffer);
        free(decompress_file_buffer);
        close(fd);
        fatal("Decompress failed: unexpected end of compressed input\n");
    }

    flushOutput();
    warn("Total write non-zero bytes: %lu\n", nonZeroBytes);

    ZSTD_freeDStream(dstream);
    free(compress_file_buffer);
    free(decompress_file_buffer);
    close(fd);
}

bool
PhysicalMemory::tryRestoreFromXSCpt()
{
    if (!restoreFromXiangshanCpt) {
        return false;
    }
    unserializeStoreFromFile(xsCptPath);
    return true;
}

} // namespace memory
} // namespace gem5
