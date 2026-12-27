#ifndef __MEM_CACHE_PREFETCH_HINT_POLICY_LINK_HH__
#define __MEM_CACHE_PREFETCH_HINT_POLICY_LINK_HH__

namespace gem5::prefetch
{

class HintPolicyLink
{
  public:
    virtual ~HintPolicyLink() = default;
    virtual unsigned hintMode(bool scan) const = 0;
    virtual unsigned hintTier(bool scan) const = 0;
};

} // namespace gem5::prefetch

#endif
