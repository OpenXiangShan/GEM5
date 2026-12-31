/*
 * Copyright (c) 2024 The Regents of The University of Michigan
 * All rights reserved.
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

#ifndef __CPU_O3_TRACE_TRACE_INSTRUCTION_HH__
#define __CPU_O3_TRACE_TRACE_INSTRUCTION_HH__

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

#include "base/types.hh"

namespace gem5
{
namespace o3
{

/**
 * Trivially-copyable fixed-capacity inline vector for bounded register arrays
 * (srcRegs / dstRegs are capped at MAX_SRC_REGS / MAX_DST_REGS = 4).
 */
template <typename T, size_t Cap>
class TraceFixedVec
{
    static_assert(Cap <= std::numeric_limits<uint8_t>::max(),
                  "TraceFixedVec capacity exceeds uint8_t count");

  private:
    std::array<T, Cap> inlineData;
    uint8_t count = 0;

  public:
    using value_type = T;
    using size_type = size_t;
    using iterator = T*;
    using const_iterator = const T*;

    TraceFixedVec() = default;
    TraceFixedVec(const TraceFixedVec &) = default;
    TraceFixedVec &operator=(const TraceFixedVec &) = default;
    TraceFixedVec(TraceFixedVec &&) noexcept = default;
    TraceFixedVec &operator=(TraceFixedVec &&) noexcept = default;

    size_t size() const { return count; }
    bool empty() const { return count == 0; }
    void clear() { count = 0; }

    void push_back(const T &val)
    {
        if (count < Cap) {
            inlineData[count++] = val;
        }
    }

    const T *data() const { return inlineData.data(); }
    T *data() { return inlineData.data(); }

    const T &operator[](size_t idx) const { return inlineData[idx]; }
    T &operator[](size_t idx) { return inlineData[idx]; }

    const T &front() const { return inlineData[0]; }
    const T &back() const { return inlineData[count - 1]; }

    iterator begin() { return inlineData.data(); }
    iterator end() { return inlineData.data() + count; }
    const_iterator begin() const { return inlineData.data(); }
    const_iterator end() const { return inlineData.data() + count; }

    bool operator==(const TraceFixedVec &rhs) const
    {
        if (count != rhs.count) {
            return false;
        }
        for (uint8_t i = 0; i < count; ++i) {
            if (inlineData[i] != rhs.inlineData[i]) {
                return false;
            }
        }
        return true;
    }

    bool operator!=(const TraceFixedVec &rhs) const { return !(*this == rhs); }

    bool operator==(const std::vector<T> &rhs) const
    {
        if (count != rhs.size()) {
            return false;
        }
        for (uint8_t i = 0; i < count; ++i) {
            if (inlineData[i] != rhs[i]) {
                return false;
            }
        }
        return true;
    }

    bool operator!=(const std::vector<T> &rhs) const { return !(*this == rhs); }

    friend bool operator==(const std::vector<T> &lhs, const TraceFixedVec &rhs)
    {
        return rhs == lhs;
    }

    friend bool operator!=(const std::vector<T> &lhs, const TraceFixedVec &rhs)
    {
        return !(rhs == lhs);
    }
};

/**
 * Compact inline-buffered vector for per-instruction trace metadata arrays.
 * Avoids heap allocations in the common case (size <= InlineCap) while keeping
 * full std::vector compatibility and unbounded fallback overflow storage.
 */
template <typename T, size_t InlineCap>
class TraceSmallVec
{
  private:
    std::array<T, InlineCap> inlineData;
    uint32_t count = 0;
    std::unique_ptr<std::vector<T>> overflow;

  public:
    using value_type = T;
    using size_type = size_t;
    using iterator = T*;
    using const_iterator = const T*;

    TraceSmallVec() = default;

    TraceSmallVec(const TraceSmallVec &other)
        : count(other.overflow ? 0 : other.count)
    {
        if (__builtin_expect(other.overflow != nullptr, 0)) {
            overflow = std::make_unique<std::vector<T>>(*other.overflow);
        } else if (count != 0) {
            for (uint32_t i = 0; i < count; ++i) {
                inlineData[i] = other.inlineData[i];
            }
        }
    }

    TraceSmallVec &operator=(const TraceSmallVec &other)
    {
        if (this == &other) {
            return *this;
        }
        if (__builtin_expect(other.overflow != nullptr, 0)) {
            if (overflow) {
                *overflow = *other.overflow;
            } else {
                overflow = std::make_unique<std::vector<T>>(*other.overflow);
            }
            count = 0;
        } else {
            if (__builtin_expect(overflow != nullptr, 0)) {
                overflow.reset();
            }
            count = other.count;
            if (count != 0) {
                for (uint32_t i = 0; i < count; ++i) {
                    inlineData[i] = other.inlineData[i];
                }
            }
        }
        return *this;
    }

    TraceSmallVec(TraceSmallVec &&other) noexcept
        : count(other.count), overflow(std::move(other.overflow))
    {
        if (__builtin_expect(!overflow, 1) && count != 0) {
            for (uint32_t i = 0; i < count; ++i) {
                inlineData[i] = other.inlineData[i];
            }
        }
        other.count = 0;
    }

    TraceSmallVec &operator=(TraceSmallVec &&other) noexcept
    {
        if (this == &other) {
            return *this;
        }
        count = other.count;
        overflow = std::move(other.overflow);
        if (__builtin_expect(!overflow, 1) && count != 0) {
            for (uint32_t i = 0; i < count; ++i) {
                inlineData[i] = other.inlineData[i];
            }
        }
        other.count = 0;
        return *this;
    }

    size_t size() const { return overflow ? overflow->size() : count; }
    bool empty() const { return size() == 0; }

    void clear()
    {
        count = 0;
        if (overflow) {
            overflow.reset();
        }
    }

    void push_back(const T &val)
    {
        if (overflow) {
            overflow->push_back(val);
        } else if (count < InlineCap) {
            inlineData[count++] = val;
        } else {
            overflow = std::make_unique<std::vector<T>>(
                inlineData.begin(), inlineData.end());
            overflow->push_back(val);
            count = 0;
        }
    }

    const T *data() const
    {
        return overflow ? overflow->data() : inlineData.data();
    }
    T *data()
    {
        return overflow ? overflow->data() : inlineData.data();
    }

    const T &operator[](size_t idx) const { return data()[idx]; }
    T &operator[](size_t idx) { return data()[idx]; }

    const T &front() const { return data()[0]; }
    const T &back() const { return data()[size() - 1]; }

    iterator begin() { return data(); }
    iterator end() { return data() + size(); }
    const_iterator begin() const { return data(); }
    const_iterator end() const { return data() + size(); }

    bool operator==(const TraceSmallVec &rhs) const
    {
        const size_t n = size();
        if (n != rhs.size()) {
            return false;
        }
        const T *a = data();
        const T *b = rhs.data();
        for (size_t i = 0; i < n; ++i) {
            if (a[i] != b[i]) {
                return false;
            }
        }
        return true;
    }

    bool operator!=(const TraceSmallVec &rhs) const { return !(*this == rhs); }

    bool operator==(const std::vector<T> &rhs) const
    {
        const size_t n = size();
        if (n != rhs.size()) {
            return false;
        }
        const T *a = data();
        for (size_t i = 0; i < n; ++i) {
            if (a[i] != rhs[i]) {
                return false;
            }
        }
        return true;
    }

    bool operator!=(const std::vector<T> &rhs) const { return !(*this == rhs); }

    friend bool operator==(const std::vector<T> &lhs, const TraceSmallVec &rhs)
    {
        return rhs == lhs;
    }

    friend bool operator!=(const std::vector<T> &lhs, const TraceSmallVec &rhs)
    {
        return !(rhs == lhs);
    }
};

/**
 * Unified instruction representation for trace-driven simulation.
 * This class provides a common interface for instructions read from
 * different trace formats (ChampSim, CBP2025, etc.) to be consumed
 * by the O3CPU fetch stage.
 */
class TraceInstruction
{
  public:
    /** Instruction type enumeration */
    enum class InstType : uint8_t
    {
        ALU = 0,
        LOAD = 1,
        STORE = 2,
        COND_BRANCH = 3,
        UNCOND_DIRECT_BRANCH = 4,
        UNCOND_INDIRECT_BRANCH = 5,
        FP = 6,
        SLOW_ALU = 7,
        CALL_DIRECT = 8,
        CALL_INDIRECT = 9,
        RETURN = 10,
        UNDEFINED = 11
    };

    /** Source register ABI tag for TraceStaticInst architectural mapping. */
    enum class RegAbi : uint8_t
    {
        RawRiscv = 0,
        ChampSim = 1,
        CBP2025 = 2
    };

    /** Maximum number of source/destination registers */
    static constexpr size_t MAX_SRC_REGS = 6;
    static constexpr size_t MAX_DST_REGS = 4;

  private:
    /** Program counter */
    Addr pc;
    Addr originalPC = 0;
    bool mappedFallthrough = false;

    /** Instruction type */
    InstType instType;

    /** Branch-specific information */
    bool isBranch;
    bool branchTaken;
    bool hasBranchTarget;
    Addr branchTarget;

    /** Non-branch control-flow change information (e.g., traps/exceptions) */
    bool ctrlFlowChange;
    bool hasCtrlFlowTarget;
    Addr ctrlFlowTarget;

    /** Memory operation information */
    bool isLoad;
    bool isStore;
    TraceSmallVec<Addr, 4> loadAddresses;
    TraceSmallVec<Addr, 2> storeAddresses;
    TraceSmallVec<uint32_t, 4> memSizes;

    /** Memory values from trace for cache simulation trick */
    TraceSmallVec<uint64_t, 2> loadValues;    // Values loaded from memory in trace
    TraceSmallVec<uint64_t, 2> storeValues;   // Values stored to memory in trace

    /** Register dependency information (legacy normalized + lossless raw IDs) */
    TraceFixedVec<uint8_t, MAX_SRC_REGS> srcRegs;
    TraceFixedVec<uint8_t, MAX_DST_REGS> dstRegs;
    TraceFixedVec<uint8_t, MAX_SRC_REGS> rawSrcRegs;
    TraceFixedVec<uint8_t, MAX_DST_REGS> rawDstRegs;
    RegAbi regAbi;

    /** Unique sequence number for tracking */
    uint64_t seqNum;
    uint8_t piece;  // For CBP2025 multi-piece instructions

    /** Additional instruction metadata for O3CPU */
    bool hasImmediateOperand;
    uint64_t immediateValue;

    /** Instruction size in bytes (e.g., 2 for compressed, 4 for standard) */
    uint8_t instSizeBytes;
    uint8_t storeAddrSrcCount = 0;

    /** Raw instruction encoding carried by the trace itself (when
     *  available). Some formats (e.g., TRACERTL/NEMU) record the real
     *  instruction bits; when present these are authoritative and bypass
     *  the synthetic encoding path in TraceFetch. */
    uint32_t instBits;
    bool hasInstBits;

    /** Additional metadata */
    bool valid;

    /** Whether this is the last instruction in the trace stream */
    bool lastInTrace;

  public:
    /** Default constructor */
    TraceInstruction() :
        pc(0), instType(InstType::UNDEFINED), isBranch(false),
        branchTaken(false), hasBranchTarget(false), branchTarget(0),
        ctrlFlowChange(false), hasCtrlFlowTarget(false), ctrlFlowTarget(0),
        isLoad(false), isStore(false), regAbi(RegAbi::RawRiscv),
        seqNum(0), piece(0), hasImmediateOperand(false), immediateValue(0),
        instSizeBytes(4), instBits(0), hasInstBits(false),
        valid(false), lastInTrace(false) {}

    /** Constructor with basic fields */
    TraceInstruction(Addr _pc, InstType _type, uint64_t _seqNum = 0) :
        pc(_pc), originalPC(_pc), instType(_type), isBranch(false), branchTaken(false),
        hasBranchTarget(false), branchTarget(0),
        ctrlFlowChange(false), hasCtrlFlowTarget(false), ctrlFlowTarget(0),
        isLoad(_type == InstType::LOAD),
        isStore(_type == InstType::STORE), regAbi(RegAbi::RawRiscv),
        seqNum(_seqNum), piece(0), hasImmediateOperand(false), immediateValue(0),
        instSizeBytes(4), instBits(0), hasInstBits(false),
        valid(true), lastInTrace(false)
    {
        isBranch = (_type == InstType::COND_BRANCH ||
                   _type == InstType::UNCOND_DIRECT_BRANCH ||
                   _type == InstType::UNCOND_INDIRECT_BRANCH ||
                   _type == InstType::CALL_DIRECT ||
                   _type == InstType::CALL_INDIRECT ||
                   _type == InstType::RETURN);
    }

    // Getters
    Addr getPC() const { return pc; }
    Addr getOriginalPC() const { return originalPC; }
    bool hasMappedFallthrough() const { return mappedFallthrough; }
    InstType getInstType() const { return instType; }
    bool getBranch() const { return isBranch; }
    bool getBranchTaken() const { return branchTaken; }
    bool getHasBranchTarget() const { return hasBranchTarget; }
    Addr getBranchTarget() const { return branchTarget; }
    bool getLoad() const { return isLoad; }
    bool getStore() const { return isStore; }
    const TraceSmallVec<Addr, 4>& getLoadAddresses() const { return loadAddresses; }
    const TraceSmallVec<Addr, 2>& getStoreAddresses() const { return storeAddresses; }
    const TraceSmallVec<uint32_t, 4>& getMemSizes() const { return memSizes; }
    const TraceSmallVec<uint64_t, 2>& getLoadValues() const { return loadValues; }
    const TraceSmallVec<uint64_t, 2>& getStoreValues() const { return storeValues; }
    const TraceFixedVec<uint8_t, MAX_SRC_REGS>& getSrcRegs() const { return srcRegs; }
    const TraceFixedVec<uint8_t, MAX_DST_REGS>& getDstRegs() const { return dstRegs; }
    const TraceFixedVec<uint8_t, MAX_SRC_REGS>& getRawSrcRegs() const { return rawSrcRegs; }
    const TraceFixedVec<uint8_t, MAX_DST_REGS>& getRawDstRegs() const { return rawDstRegs; }
    bool hasRawRegs() const { return !rawSrcRegs.empty() || !rawDstRegs.empty(); }
    RegAbi getRegAbi() const { return regAbi; }
    uint64_t getSeqNum() const { return seqNum; }
    uint8_t getPiece() const { return piece; }
    bool isValid() const { return valid; }
    uint8_t getInstSizeBytes() const { return instSizeBytes; }
    uint8_t getStoreAddrSrcCount() const { return storeAddrSrcCount; }

    // Additional getters for O3CPU
    bool getHasImmediateOperand() const { return hasImmediateOperand; }
    uint64_t getImmediateValue() const { return immediateValue; }

    // Raw instruction encoding carried by the trace (if any)
    bool hasRawInstBits() const { return hasInstBits; }
    uint32_t getInstBits() const { return instBits; }

    bool isLastInTrace() const { return lastInTrace; }

    // Non-branch control-flow change getters
    bool isCtrlFlowChange() const { return ctrlFlowChange; }
    bool getHasCtrlFlowTarget() const { return hasCtrlFlowTarget; }
    Addr getCtrlFlowTarget() const { return ctrlFlowTarget; }

    // Setters
    void setPC(Addr _pc) { setMappedPC(_pc, _pc); }
    void
    setMappedPC(Addr original, Addr mapped)
    {
        originalPC = original;
        pc = mapped;
    }
    void
    setMappedFallthrough(Addr target)
    {
        mappedFallthrough = true;
        setCtrlFlowChange(true);
        setCtrlFlowTarget(target);
    }
    void setInstType(InstType _type) {
        instType = _type;
        isLoad = (_type == InstType::LOAD);
        isStore = (_type == InstType::STORE);
        isBranch = (_type == InstType::COND_BRANCH ||
                   _type == InstType::UNCOND_DIRECT_BRANCH ||
                   _type == InstType::UNCOND_INDIRECT_BRANCH ||
                   _type == InstType::CALL_DIRECT ||
                   _type == InstType::CALL_INDIRECT ||
                   _type == InstType::RETURN);
    }
    void setBranchTaken(bool taken) { branchTaken = taken; }
    void setBranchTarget(Addr target) {
        branchTarget = target;
        hasBranchTarget = true;
    }

    // Non-branch control-flow change setters
    void setCtrlFlowChange(bool v) { ctrlFlowChange = v; }
    void setCtrlFlowTarget(Addr target)
    {
        ctrlFlowTarget = target;
        hasCtrlFlowTarget = true;
    }
    void addLoadAddress(Addr addr, uint32_t size = 0) {
        loadAddresses.push_back(addr);
        if (size > 0) memSizes.push_back(size);
    }
    void addStoreAddress(Addr addr, uint32_t size = 0) {
        storeAddresses.push_back(addr);
        if (size > 0) memSizes.push_back(size);
    }
    void addLoadValue(uint64_t value) {
        loadValues.push_back(value);
    }
    void addStoreValue(uint64_t value) {
        storeValues.push_back(value);
    }
    void addSrcReg(uint8_t reg) {
        if (srcRegs.size() < MAX_SRC_REGS) srcRegs.push_back(reg);
    }
    void addDstReg(uint8_t reg) {
        if (dstRegs.size() < MAX_DST_REGS) dstRegs.push_back(reg);
    }
    void addRawSrcReg(uint8_t reg) {
        if (rawSrcRegs.size() < MAX_SRC_REGS) rawSrcRegs.push_back(reg);
    }
    void addRawDstReg(uint8_t reg) {
        if (rawDstRegs.size() < MAX_DST_REGS) rawDstRegs.push_back(reg);
    }
    void setRegAbi(RegAbi abi) { regAbi = abi; }
    void setSeqNum(uint64_t _seqNum) { seqNum = _seqNum; }
    void setPiece(uint8_t _piece) { piece = _piece; }
    void setInstSizeBytes(uint8_t size) { instSizeBytes = size; }
    void setStoreAddrSrcCount(uint8_t count) { storeAddrSrcCount = count; }
    void setValid(bool _valid) { valid = _valid; }

    Addr getFallThroughPC() const { return pc + instSizeBytes; }

    void setLastInTrace(bool v) { lastInTrace = v; }

    // Additional setters for O3CPU
    void setImmediateOperand(uint64_t value) {
        immediateValue = value;
        hasImmediateOperand = true;
    }

    /** Attach the real instruction encoding recorded in the trace. */
    void setInstBits(uint32_t bits) {
        instBits = bits;
        hasInstBits = true;
    }

    /** Reset instruction to invalid state */
    void reset() {
        pc = 0;
        originalPC = 0;
        mappedFallthrough = false;
        instType = InstType::UNDEFINED;
        isBranch = false;
        branchTaken = false;
        hasBranchTarget = false;
        branchTarget = 0;
        ctrlFlowChange = false;
        hasCtrlFlowTarget = false;
        ctrlFlowTarget = 0;
        isLoad = false;
        isStore = false;
        loadAddresses.clear();
        storeAddresses.clear();
        memSizes.clear();
        loadValues.clear();
        storeValues.clear();
        srcRegs.clear();
        dstRegs.clear();
        rawSrcRegs.clear();
        rawDstRegs.clear();
        regAbi = RegAbi::RawRiscv;
        seqNum = 0;
        piece = 0;
        hasImmediateOperand = false;
        immediateValue = 0;
        instSizeBytes = 4;
        storeAddrSrcCount = 0;
        instBits = 0;
        hasInstBits = false;
        valid = false;
        lastInTrace = false;
    }

    /** Check if this is a conditional branch */
    bool isConditionalBranch() const {
        return instType == InstType::COND_BRANCH;
    }

    /** Check if this is any type of branch */
    bool isAnyBranch() const {
        return isBranch;
    }

    /** Check if this is a memory operation */
    bool isMemoryOp() const {
        return isLoad || isStore;
    }

    /** Get string representation of instruction type */
    const char* getInstTypeStr() const {
        switch (instType) {
            case InstType::ALU: return "ALU";
            case InstType::LOAD: return "LOAD";
            case InstType::STORE: return "STORE";
            case InstType::COND_BRANCH: return "COND_BRANCH";
            case InstType::UNCOND_DIRECT_BRANCH: return "UNCOND_DIRECT_BRANCH";
            case InstType::UNCOND_INDIRECT_BRANCH: return "UNCOND_INDIRECT_BRANCH";
            case InstType::FP: return "FP";
            case InstType::SLOW_ALU: return "SLOW_ALU";
            case InstType::CALL_DIRECT: return "CALL_DIRECT";
            case InstType::CALL_INDIRECT: return "CALL_INDIRECT";
            case InstType::RETURN: return "RETURN";
            case InstType::UNDEFINED: return "UNDEFINED";
            default: return "UNKNOWN";
        }
    }
};

} // namespace o3
} // namespace gem5

#endif // __CPU_O3_TRACE_TRACE_INSTRUCTION_HH__
