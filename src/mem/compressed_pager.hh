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

#ifndef __MEM_COMPRESSED_PAGER_HH__
#define __MEM_COMPRESSED_PAGER_HH__

#include <atomic>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

namespace gem5
{
namespace mem_util
{

class CompressedPager
{
  private:
    struct Entry
    {
        uint64_t offset;
        uint32_t compressed, decoded;
    };
    int dataFd, rootFd, faultFd;
    uint8_t *canonical;
    uint64_t length, pageSize;
    static constexpr uint64_t chunkSize = 64 * 1024;
    std::vector<Entry> entries;
    // Two bits per page: unknown, canonical, or zero hole.
    std::vector<uint8_t> pageState;
    std::vector<uint64_t> aliases;
    std::mutex lock;
    std::atomic<bool> stop{false};
    std::thread worker;

    void serve();

  public:
    static bool hasMagic(int fd);
    CompressedPager(const char *path, uint64_t expectedSize);
    ~CompressedPager();
    void *mapPrivateBranch();
    // Called only during initialization, before private consumers are created.
    void write(uint64_t offset, const void *data, uint64_t size);
};

} // namespace mem_util
} // namespace gem5

#endif // __MEM_COMPRESSED_PAGER_HH__
