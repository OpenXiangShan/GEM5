// Copyright (c) 2026. All rights reserved.
// Shared, value-only descriptors for the IQ/Cache LLDP interfaces.
#ifndef __MEM_LLDP_HH__
#define __MEM_LLDP_HH__

#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <vector>

namespace gem5
{
namespace lldp
{
// Exact byte-address keys for the LLDP address tables. The low index bits
// are recovered through the existing XOR fold, without changing placement.
constexpr unsigned
addressIndexBits(unsigned sets)
{
    return sets <= 1 ? 0 : 1 + addressIndexBits(sets / 2);
}

template <unsigned Sets> constexpr uint64_t
addressTag(uint64_t address)
{
    static_assert(Sets && !(Sets & (Sets - 1)),
                  "LLDP address tables require power-of-two sets");
    return address >> addressIndexBits(Sets);
}

template <unsigned Sets> constexpr unsigned
addressSet(uint64_t address)
{
    static_assert(Sets && !(Sets & (Sets - 1)),
                  "LLDP address tables require power-of-two sets");
    return (address ^ (address >> 6)) & (Sets - 1);
}

template <unsigned Sets> constexpr uint64_t
restoreAddressTag(uint64_t tag, unsigned set, uint64_t salt = 0)
{
    static_assert(Sets && !(Sets & (Sets - 1)) &&
                  addressIndexBits(Sets) <= 12,
                  "Address recovery needs a new proof for more index bits");
    const auto high = tag << addressIndexBits(Sets);
    const auto folded = set ^ addressSet<Sets>(high ^ salt);
    // For up to twelve index bits, (I + shift6)^-1 = I + shift6.
    return high | (folded ^ (folded >> 6));
}

enum class SourceForm : uint8_t { SingleImmediate, DualRegister, Other };

struct LoadInfo
{
    uint8_t size{0};
    bool signExtend{false};
    bool floating{false};
};

// RISC-V internal mnemonics include compressed forms, including Zcb loads.
inline LoadInfo
decodeLoad(const std::string &name)
{
    const bool floating = name == "fld" || name == "c_fld" ||
        name == "c_fldsp" || name == "flw" || name == "c_flw" ||
        name == "c_flwsp";
    const uint8_t size =
        (name == "ld" || name == "c_ld" || name == "c_ldsp") ? 8 :
        (name == "lw" || name == "lwu" || name == "c_lw" ||
         name == "c_lwsp") ? 4 :
        (name == "lh" || name == "lhu" || name == "c_lh" ||
         name == "c_lhu") ? 2 :
        (name == "lb" || name == "lbu" || name == "c_lbu") ? 1 :
        (name == "fld" || name == "c_fld" || name == "c_fldsp") ? 8 :
        (name == "flw" || name == "c_flw" || name == "c_flwsp") ? 4 : 0;
    const bool sign = name == "lb" || name == "lh" || name == "lw" ||
        name == "c_lh" || name == "c_lw" || name == "c_lwsp";
    return {size, sign, floating};
}

inline SourceForm sourceForm(unsigned registers, bool immediate)
{
    if (registers == 2 && !immediate)
        return SourceForm::DualRegister;
    if (registers == 1 && immediate)
        return SourceForm::SingleImmediate;
    return SourceForm::Other;
}

enum class Op : uint8_t
{
    Other, Add, Sub, Shl, Shr, Sar, And, Or, Xor, Mul, Div, Rem, ShAdd
};

struct Operation
{
    Op op{Op::Other};
    int64_t imm{0};
    bool word{false};
    bool replayable{false};
    bool operator==(const Operation &b) const
    {
        return op == b.op && imm == b.imm && word == b.word &&
            replayable == b.replayable;
    }
    bool operator!=(const Operation &b) const { return !(*this == b); }
};

inline unsigned category(Op op)
{
    switch (op) {
      case Op::Add: case Op::Sub: return 0;
      case Op::Shl: case Op::Shr: case Op::Sar: case Op::ShAdd: return 1;
      case Op::And: case Op::Or: case Op::Xor: return 2;
      case Op::Mul: case Op::Div: case Op::Rem: return 3;
      default: return 4;
    }
}

// Decode immediate operations. Scaled register adds need both input chains.
inline Operation decodeOperation(std::string name, int64_t imm)
{
    if (name.compare(0, 2, "c_") == 0)
        name = name.substr(2);
    Operation result;
    result.imm = imm;
    result.word = !name.empty() && name.back() == 'w';
    if (name.compare(0, 3, "add") == 0) result.op = Op::Add;
    else if (name.compare(0, 3, "sub") == 0) result.op = Op::Sub;
    else if (name.compare(0, 3, "sll") == 0) result.op = Op::Shl;
    else if (name.compare(0, 3, "srl") == 0) result.op = Op::Shr;
    else if (name.compare(0, 3, "sra") == 0) result.op = Op::Sar;
    else if (name.compare(0, 3, "and") == 0) result.op = Op::And;
    else if (name.compare(0, 2, "or") == 0) result.op = Op::Or;
    else if (name.compare(0, 3, "xor") == 0) result.op = Op::Xor;
    else if (name.compare(0, 3, "mul") == 0) result.op = Op::Mul;
    else if (name.compare(0, 3, "div") == 0) result.op = Op::Div;
    else if (name.compare(0, 3, "rem") == 0) result.op = Op::Rem;
    result.replayable = name == "addi" || name == "addiw" ||
        name == "addi4spn" || name == "addi16sp" || name == "slli" ||
        name == "slliw" || name == "srli" || name == "srliw" ||
        name == "srai" || name == "sraiw" || name == "andi" ||
        name == "ori" || name == "xori";
    return result;
}

// Both the IQ and the stored rule execute the same RV64 operation. Training
// uses rs2 = 0 for the terminal SHxADD to isolate the known contribution.
template <typename Step>
inline bool apply(const Step &op, uint64_t &value, uint64_t base = 0)
{
    if (!op.replayable)
        return false;
    if (op.word)
        value = uint32_t(value);
    const unsigned bits = op.word ? 32 : 64;
    const unsigned shift = uint64_t(op.imm) & (bits - 1);
    switch (op.op) {
      case Op::Add: value += uint64_t(op.imm); break;
      case Op::Sub: value -= uint64_t(op.imm); break;
      case Op::Shl: value <<= shift; break;
      case Op::ShAdd: value = (value << shift) + base; break;
      case Op::Shr: value >>= shift; break;
      case Op::Sar:
        if (shift) {
            const bool negative = value & (uint64_t(1) << (bits - 1));
            value >>= shift;
            if (negative)
                value |= (~uint64_t(0)) << (bits - shift);
        }
        break;
      case Op::And: value &= uint64_t(op.imm); break;
      case Op::Or: value |= uint64_t(op.imm); break;
      case Op::Xor: value ^= uint64_t(op.imm); break;
      default: return false;
    }
    if (op.word) {
        value = uint32_t(value);
        if (value & (uint64_t(1) << 31))
            value |= 0xffffffff00000000ULL;
    }
    return true;
}

template <typename Step>
inline bool
hasScaledTail(const std::array<Step, 2> &ops, unsigned length)
{
    // Length includes the producer load. SHxADD may only be the final step.
    return (length == 2 && ops[0].op == Op::ShAdd) ||
        (length == 3 && ops[0].op != Op::ShAdd && ops[1].op == Op::ShAdd);
}

template <typename Step>
inline bool
applySteps(const std::array<Step, 2> &ops, unsigned length, uint64_t &value,
           uint64_t base)
{
    if (length < 1 || length > ops.size() + 1)
        return false;
    for (unsigned i = 0; i + 1 < length; ++i) {
        if (!apply(ops[i], value, base))
            return false;
    }
    return true;
}

struct Chain
{
    bool valid{false};
    bool replayable{true};
    bool producerFloating{false};
    uint64_t producerPC{0};
    // Dynamic identity for training only. Never copied to the replay table.
    uint64_t producerLq{0};
    uint64_t producerSeq{0};
    uint32_t length{0};
    std::array<Operation, 2> ops{};
    // Count all operations, including those beyond the two replay slots.
    std::array<uint32_t, 5> categories{};
    uint32_t singleSrcImmediateOps{0};
    uint32_t dualSrcRegisterOps{0};

    static Chain start(uint64_t pc)
    {
        Chain c;
        c.valid = true;
        c.producerPC = pc;
        c.length = 1;
        return c;
    }
    Chain extend(const Operation &op) const
    {
        Chain c = *this;
        if (!valid)
            return c;
        if (length >= 1 && length <= 2)
            c.ops[length - 1] = op;
        if (c.length != std::numeric_limits<uint32_t>::max())
            ++c.length;
        ++c.categories[category(op.op)];
        ++c.singleSrcImmediateOps;
        c.replayable &= op.replayable && !needsBase();
        return c;
    }

    // Do not store op/imm or register values for dependency-only operations.
    // Keep the aggregate source-form count needed for complete-chain stats.
    Chain extendDependencyOnly(SourceForm form) const
    {
        Chain c = *this;
        if (!valid)
            return c;
        if (c.length != std::numeric_limits<uint32_t>::max())
            ++c.length;
        if (form == SourceForm::DualRegister)
            ++c.dualSrcRegisterOps;
        else
            ++c.categories[category(Op::Other)];
        c.replayable = false;
        return c;
    }

    bool needsBase() const
    {
        return hasScaledTail(ops, length);
    }

    bool shiftedIndex() const
    {
        if (!trainable() || length < 2)
            return false;
        const auto &last = ops[length - 2];
        return last.op == Op::Shl && !last.word &&
            last.imm >= 1 && last.imm <= 3;
    }

    // The selected dependency can be the base. Check both actual sources
    // for ADD, but only rs1 is shifted by a native Zba instruction.
    Chain extendRegister(const std::string &name, const Chain &rs1,
                         const Chain &rs2) const
    {
        unsigned shift = (name == "sh1add" || name == "sll1add") ? 1 :
            (name == "sh2add" || name == "sll2add") ? 2 :
            (name == "sh3add" || name == "sll3add") ? 3 : 0;
        Chain c;
        if (shift && rs1.trainable() && rs1.length <= 2 && !rs1.needsBase()) {
            c = rs1;
            ++c.length;
            ++c.categories[category(Op::ShAdd)];
        } else if ((name == "add" || name == "c_add") &&
                   rs1.shiftedIndex() != rs2.shiftedIndex()) {
            // Replace the trailing SLLI in place, keeping any prefix intact.
            c = rs1.shiftedIndex() ? rs1 : rs2;
            shift = c.ops[c.length - 2].imm;
        } else {
            return extendDependencyOnly(SourceForm::DualRegister);
        }

        c.ops[c.length - 2] = {Op::ShAdd, int64_t(shift), false, true};
        ++c.dualSrcRegisterOps;
        return c;
    }

    bool trainable() const
    {
        return valid && replayable && !producerFloating &&
            (dualSrcRegisterOps == 0 ||
             (dualSrcRegisterOps == 1 && needsBase())) &&
            length >= 1 && length <= 3;
    }
};

// The IQ can wake consumers before data is available. Keep the producer
// writeback in a per-thread LQ-sized side table until its slot is reused.
class ProducerValues
{
    struct Slot
    {
        uint64_t seq;
        uint64_t value;
        bool written;
    };
    std::vector<Slot> slots;

  public:
    explicit ProducerValues(unsigned entries) : slots(entries) {}

    void flush()
    {
        for (auto &slot : slots)
            slot = {};
    }

    void allocate(uint64_t lq, uint64_t seq)
    {
        slots[lq % slots.size()] = {seq, 0, false};
    }

    void write(uint64_t lq, uint64_t seq, uint64_t value)
    {
        auto &slot = slots[lq % slots.size()];
        if (slot.seq == seq) {
            slot.value = value;
            slot.written = true;
        }
    }

    std::optional<uint64_t>
    infer(const Chain &chain, uint64_t effective, int64_t displacement) const
    {
        const auto &slot = slots[chain.producerLq % slots.size()];
        if (!chain.needsBase() || !slot.written ||
            slot.seq != chain.producerSeq)
            return std::nullopt;
        // RTL receives src(0). gem5's effective address includes the load
        // displacement, which must be removed exactly once before training.
        uint64_t known = slot.value;
        if (!applySteps(chain.ops, chain.length, known, 0))
            return std::nullopt;
        return effective - uint64_t(displacement) - known;
    }
};

inline uint64_t
loadValue(const uint8_t *data, unsigned size, bool sign)
{
    uint64_t value = 0;
    for (unsigned byte = 0; byte < size; ++byte)
        value |= uint64_t(data[byte]) << (8 * byte);
    if (sign && size < 8 && (value & (uint64_t(1) << (size * 8 - 1))))
        value |= ~uint64_t(0) << (size * 8);
    return value;
}

// Functional persistent immediate; the complete observation stays separate.
struct ReplayOperation
{
    Op op{Op::Other};
    int16_t imm{0}; // Signed 12-bit payload in a host carrier.
    bool word{false};
    bool replayable{false};

    static bool fits(int64_t value)
    { return value >= -2048 && value <= 2047; }

    ReplayOperation() = default;
    explicit ReplayOperation(const Operation &source)
        : op(source.op), imm(fits(source.imm) ? source.imm : 0),
          word(source.word), replayable(source.replayable)
    {}
};

// Persistent replay state excludes IQ propagation and address snapshots.
// Exact length remains an observer; only replayLength controls value replay.
struct ReplayDescriptor
{
    std::array<ReplayOperation, 2> ops{};
    // Statistics only: never read by eligibility or value replay.
    std::array<int64_t, 2> observedImmediates{};
    uint32_t observedLength{0};
    uint8_t replayLength{0}; // 0: dependency only; 1..3: loaded value + ops.
    bool producerFloating{false};

    static bool canEncode(const Chain &chain)
    {
        if (chain.trainable()) {
            for (unsigned i = 0; i + 1 < chain.length; ++i) {
                if (!ReplayOperation::fits(chain.ops[i].imm))
                    return false;
            }
        }
        return true;
    }

    ReplayDescriptor() = default;
    explicit ReplayDescriptor(const Chain &chain)
        : ops{ReplayOperation(chain.ops[0]), ReplayOperation(chain.ops[1])},
          observedImmediates{chain.ops[0].imm, chain.ops[1].imm},
          observedLength(chain.length),
          replayLength(chain.trainable() && canEncode(chain) ? chain.length : 0),
          producerFloating(chain.producerFloating)
    {}

    bool trainable() const { return replayLength != 0; }
    bool needsBase() const
    { return hasScaledTail(ops, replayLength); }
};

// One inferred rs2 per LLDT consumer rule. Zero is a valid base.
struct ScaledBase
{
    uint64_t value{0};
    uint8_t confidence{0};

    bool observe(std::optional<uint64_t> sample, uint8_t threshold)
    {
        if (!sample)
            return false;
        const bool changed = confidence && value != *sample;
        if (changed)
            confidence = 0;
        value = *sample;
        if (confidence < threshold)
            ++confidence;
        return changed;
    }

    bool replay(const ReplayDescriptor &rule, uint8_t threshold,
                uint64_t &address) const
    {
        if (!rule.trainable() || (rule.needsBase() && confidence < threshold))
            return false;
        return applySteps(rule.ops, rule.replayLength, address, value);
    }
};


// Floor division without overflowing when the immediate is INT64_MIN.
inline int64_t immediateLine(int64_t immediate)
{
    return immediate / 64 - (immediate < 0 && (uint64_t(immediate) & 63));
}

inline uint8_t immediateOffset(int64_t immediate)
{
    return uint8_t(uint64_t(immediate) & 63);
}

// Record a scan target once per cache line, including the primary target.
inline bool
markDistinctLine(std::vector<uint64_t> &seen, uint64_t line)
{
    for (const auto previous : seen) {
        if (previous == line)
            return false;
    }
    seen.push_back(line);
    return true;
}

struct Hint
{
    bool valid{false};
    bool valueReplayable{false};
    bool floating{false};
    uint64_t producerPC{0};
    uint64_t generation{0};
    uint32_t offset{0};
    uint8_t size{0};
    bool signExtend{false};
    bool spatial{false};
    bool chained{false};
    unsigned chainDepth{0};
    bool cooperativeReplay{false};
    // Only the first hinted target of a full refill can start a scan.
    bool scanRefill{false};
    uint8_t cooperativeLane{0};
    uint8_t cooperativeRow{0};
    uint8_t cooperativeRef{0};

    unsigned forwardFields(unsigned bytes, unsigned degree) const
    {
        if (!scanRefill || cooperativeReplay || !valueReplayable || floating ||
            !size || size > 8 || offset >= bytes)
            return 0;
        const unsigned fields = (bytes - offset) / size;
        return fields > degree ? degree : (fields ? fields - 1 : 0);
    }
};

// A small binary tree PLRU, also used by the 4-way consumer subtable.
// A bit points at the least recently used subtree.
template <unsigned N> struct PLRU
{
    static_assert(N && !(N & (N - 1)), "PLRU requires power-of-two ways");
    std::array<bool, N - 1> bits{};
    unsigned victim() const
    {
        unsigned node = 0;
        while (node < N - 1)
            node = node * 2 + 1 + unsigned(bits[node]);
        return node - (N - 1);
    }
    void touch(unsigned way)
    {
        unsigned node = way + N - 1;
        while (node) {
            const unsigned parent = (node - 1) / 2;
            bits[parent] = (node == parent * 2 + 1);
            node = parent;
        }
    }
};
} // namespace lldp
} // namespace gem5
#endif // __MEM_LLDP_HH__
