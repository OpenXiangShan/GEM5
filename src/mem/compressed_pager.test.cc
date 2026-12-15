#include <gtest/gtest.h>

#include "mem/compressed_pager.hh"

#if defined(__linux__) && !defined(NO_ZSTD_COMPRESSION) && \
    __has_include(<linux/userfaultfd.h>)
#include <linux/userfaultfd.h>

#endif

#if defined(UFFD_USER_MODE_ONLY) && defined(UFFD_FEATURE_MINOR_SHMEM) && \
    defined(UFFDIO_REGISTER_MODE_MINOR) && defined(UFFDIO_CONTINUE)
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <zstd.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

namespace gem5
{
namespace mem_util
{

TEST(CompressedPager, FirstFaultAndPartialRestorer)
{
    if (sysconf(_SC_PAGESIZE) != 4096)
        GTEST_SKIP() << "Requires 4 KiB pages";
    const int fd = syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK |
                          UFFD_USER_MODE_ONLY);
    if (fd < 0)
        GTEST_SKIP() << "userfaultfd unavailable";
    uffdio_api api{};
    api.api = UFFD_API;
    api.features = UFFD_FEATURE_MISSING_SHMEM | UFFD_FEATURE_MINOR_SHMEM;
    const int result = ioctl(fd, UFFDIO_API, &api);
    close(fd);
    if (result)
        GTEST_SKIP() << "Requires shmem missing and minor faults";

    namespace fs = std::filesystem;
    auto name = (fs::temp_directory_path() / "gem5-pager-XXXXXX").string();
    ASSERT_NE(mkdtemp(name.data()), nullptr);
    struct TempDir
    {
        fs::path path;
        ~TempDir()
        {
            std::error_code error;
            fs::remove_all(path, error);
            EXPECT_FALSE(error) << error.message();
        }
    } temp{name};
    const auto &dir = temp.path;
    const auto index = dir / "memory.rtlcmp";
    constexpr uint64_t page = 4096;
    constexpr uint64_t chunk = 64 * 1024;
    std::vector<uint8_t> data(chunk);
    std::fill_n(data.begin(), page, 0x5a);
    std::vector<char> frame(ZSTD_compressBound(chunk));
    const auto bytes = ZSTD_compress(frame.data(), frame.size(),
                                     data.data(), data.size(), 1);
    ASSERT_FALSE(ZSTD_isError(bytes));
    // One RTLCMPV2 chunk followed by its single frame descriptor.
    struct Header
    {
        char magic[8];
        uint64_t chunkSize, length, count, offset;
        uint32_t compressed, decoded;
    } header{{'R', 'T', 'L', 'C', 'M', 'P', 'V', '2'},
             chunk, chunk, 1, 0, static_cast<uint32_t>(bytes), chunk};
    ASSERT_TRUE(std::ofstream(index, std::ios::binary).write(
        reinterpret_cast<const char *>(&header), sizeof(header)));
    ASSERT_TRUE(std::ofstream(dir / "frames.zst", std::ios::binary).write(
        frame.data(), bytes));

    CompressedPager pager(index.c_str(), chunk);
    auto branch = [&] {
        return static_cast<uint8_t *>(pager.mapPrivateBranch());
    };
    auto *dut = branch();
    EXPECT_EQ(dut[page], 0);
    EXPECT_EQ(dut[0], 0x5a);

    // Publish a restorer that touches part of each kind of page.
    const std::array<uint8_t, 4> patch{1, 2, 3, 4};
    const auto offset = page - 2;
    std::memcpy(dut + offset, patch.data(), patch.size());
    pager.write(offset, patch.data(), patch.size());
    auto *ref = branch();
    auto *golden = branch();
    for (auto *mem : {dut, ref, golden}) {
        EXPECT_EQ(mem[offset - 1], 0x5a);
        EXPECT_EQ(std::memcmp(mem + offset, patch.data(), patch.size()), 0);
        EXPECT_EQ(mem[offset + patch.size()], 0);
    }
    dut[offset] = 9;
    ref[page] = 8;
    EXPECT_EQ(ref[offset], 1);
    EXPECT_EQ(dut[page], 3);
    EXPECT_EQ(golden[offset], 1);
    EXPECT_EQ(golden[page], 3);
    for (auto *mem : {dut, ref, golden})
        EXPECT_EQ(munmap(mem, chunk), 0);
}

} // namespace mem_util
} // namespace gem5
#endif
