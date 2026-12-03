/*
 * Copyright (c) 2026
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

#ifndef __CPU_O3_TRACE_TRACE_REG_MAP_HH__
#define __CPU_O3_TRACE_TRACE_REG_MAP_HH__

#include <cstdint>
#include <optional>

#include "cpu/o3/trace/TraceInstruction.hh"
#include "cpu/reg_class.hh"

namespace gem5
{
namespace o3
{

/**
 * Pure, collision-free architectural register mapping for TraceStaticInst.
 *
 * Unlike the legacy 32-bit synthetic RISC-V encoder (which only had x1..x31
 * and had to avoid x1/x5 because RISC-V JALR triggers RAS on rd/rs1 in
 * {x1, x5}), TraceStaticInst sets IsCall/IsReturn directly from trace truth
 * and populates StaticInst's RegId arrays across IntRegClass (1..31),
 * FloatRegClass (0..31), and VecRegClass (0..31).
 *
 * This preserves all AArch64/x86/CBP2025 architectural registers including:
 *   - ChampSim cvp2champsim (IISWC'23):
 *       0       -> unused (skip)
 *       26      -> IP (skip, not a data register)
 *       1..25, 27..31 -> IntRegClass(r) (6=SP, 25=FLAGS; zero collisions)
 *       64      -> IntRegClass(26) (displaced AArch64 X26 returns to slot 26)
 *       32..63  -> FloatRegClass(r - 32) (AArch64 V0..V31 / x86 XMM)
 *       65..96  -> VecRegClass(r - 65) (65=X6, 66=X25, 67=X0, x86 ext regs)
 *       > 96    -> VecRegClass(r & 31) (bounded fallback)
 *   - CBP2025 (AArch64):
 *       65      -> XZR/WZR zero register (skip)
 *       1..31   -> IntRegClass(r) (X1..X30, SP=31; X26/X5 kept intact)
 *       32..63  -> FloatRegClass(r - 32) (V0..V31)
 *       0       -> VecRegClass(0) (AArch64 X0 — real writable GPR!)
 *       64      -> VecRegClass(1) (AArch64 NZCV flags)
 *       >= 66   -> VecRegClass(2 + ((r - 66) % 30)) (bounded fallback)
 *   - RawRiscv:
 *       0       -> RISC-V x0 (skip)
 *       1..31   -> IntRegClass(r)
 *       32..63  -> FloatRegClass(r - 32)
 *       >= 64   -> VecRegClass((r - 64) & 31)
 */
namespace TraceRegMap
{

inline std::optional<RegId>
mapRawReg(TraceInstruction::RegAbi abi, uint8_t raw)
{
    switch (abi) {
      case TraceInstruction::RegAbi::ChampSim:
        if (raw == 0 || raw == 26) {
            return std::nullopt;
        }
        if (raw < 32) {
            return RegId(IntRegClass, raw);
        }
        if (raw < 64) {
            return RegId(FloatRegClass, static_cast<RegIndex>(raw - 32));
        }
        if (raw == 64) {
            return RegId(IntRegClass, 26);
        }
        if (raw <= 96) {
            return RegId(VecRegClass, static_cast<RegIndex>(raw - 65));
        }
        return RegId(VecRegClass, static_cast<RegIndex>(raw & 31));

      case TraceInstruction::RegAbi::CBP2025:
        if (raw == 65) {
            return std::nullopt;
        }
        if (raw == 0) {
            return RegId(VecRegClass, 0);
        }
        if (raw < 32) {
            return RegId(IntRegClass, raw);
        }
        if (raw < 64) {
            return RegId(FloatRegClass, static_cast<RegIndex>(raw - 32));
        }
        if (raw == 64) {
            return RegId(VecRegClass, 1);
        }
        return RegId(VecRegClass, static_cast<RegIndex>(2 + ((raw - 66) % 30)));

      case TraceInstruction::RegAbi::RawRiscv:
      default:
        if (raw == 0) {
            return std::nullopt;
        }
        if (raw < 32) {
            return RegId(IntRegClass, raw);
        }
        if (raw < 64) {
            return RegId(FloatRegClass, static_cast<RegIndex>(raw - 32));
        }
        return RegId(VecRegClass, static_cast<RegIndex>((raw - 64) & 31));
    }
}

/**
 * Pack a mapped RegId (IntRegClass, FloatRegClass, or VecRegClass, index 0..31)
 * into a compact 1-byte key for TraceStaticInst signature caching.
 */
inline uint8_t
packMappedReg(const RegId &reg)
{
    uint8_t cls_bits = 0;
    if (reg.is(IntRegClass)) {
        cls_bits = 1;
    } else if (reg.is(FloatRegClass)) {
        cls_bits = 2;
    } else if (reg.is(VecRegClass)) {
        cls_bits = 3;
    }
    return static_cast<uint8_t>((cls_bits << 5) | (reg.index() & 0x1F));
}

inline RegId
unpackMappedReg(uint8_t packed)
{
    const uint8_t cls_bits = (packed >> 5) & 0x3;
    const RegIndex idx = packed & 0x1F;
    switch (cls_bits) {
      case 1: return RegId(IntRegClass, idx);
      case 2: return RegId(FloatRegClass, idx);
      case 3: return RegId(VecRegClass, idx);
      default: return RegId();
    }
}

} // namespace TraceRegMap
} // namespace o3
} // namespace gem5

#endif // __CPU_O3_TRACE_TRACE_REG_MAP_HH__
