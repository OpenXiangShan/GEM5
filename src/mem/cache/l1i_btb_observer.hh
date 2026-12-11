/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __MEM_CACHE_L1I_BTB_OBSERVER_HH__
#define __MEM_CACHE_L1I_BTB_OBSERVER_HH__

#include "mem/cache/prefetch/fdip_types.hh"
#include "mem/request.hh"

namespace gem5
{

enum class PrefetchAdmitStatus
{
    Allocated,
    HitInCache,
    HitInMSHR,
    HitInWB,
    MshrFull
};

class L1IBtbObserver
{
  public:
    virtual ~L1IBtbObserver() = default;

    virtual void onCacheFill(Addr paddr, bool secure, bool resident,
                             bool purePrefetch, PrefetchSourceType source) = 0;
    virtual void onDemandFillError(const RequestPtr &req) = 0;
    virtual void onCacheFillCanceled(Addr paddr, bool secure) = 0;
    virtual void onCacheEvict(Addr paddr, bool secure, bool prefetched) = 0;
    virtual void onDemandTagResult(const RequestPtr &req, bool cacheHit,
                                   bool prefetchHit) = 0;
};

class InstPrefetchLineObserver
{
  public:
    virtual ~InstPrefetchLineObserver() = default;

    virtual void onReady(uint64_t id,
                         const prefetch::ExternalInstPrefetchReq &req,
                         Addr paddr, bool secure, bool hitInCache) = 0;
    virtual void onFailed(uint64_t id,
                          const prefetch::ExternalInstPrefetchReq &req) = 0;
    virtual void onCanceled(uint64_t id,
                            const prefetch::ExternalInstPrefetchReq &req) = 0;
    virtual void onFdipLine(const prefetch::FdipTargetContext &context,
                            Addr paddr, bool secure, bool hitInCache) = 0;
    virtual void onPrefetchFill(const prefetch::ExternalInstPrefetchReq &req,
                                Addr paddr, bool secure, bool pure) = 0;
    virtual void onPrefetchFill(const prefetch::FdipTargetContext &context,
                                Addr paddr, bool secure, bool pure) = 0;
};

} // namespace gem5

#endif // __MEM_CACHE_L1I_BTB_OBSERVER_HH__
