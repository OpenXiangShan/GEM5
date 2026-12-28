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

#include <gtest/gtest.h>

#include "matrix/MRegFile.hh"
#include "matrix/Scoreboard.hh"

namespace gem5
{
namespace matrix
{
namespace
{

TEST(CuteRequestTest, TileRowFitsBothElementWidthsAndLayouts)
{
    for (auto type : {MatrixElemType::Int8, MatrixElemType::Fp16}) {
        for (bool is_b : {false, true}) {
            CuteRequest request;
            request.kind = CuteRequestKind::Lsu;
            auto &load = request.lsu;
            load.isA = !is_b;
            load.isB = is_b;
            load.elemType = type;
            load.widths = type == MatrixElemType::Fp16 ? 1 : 0;
            const unsigned k = TileRowBytes / elemBytes(type);
            load.row = is_b ? k : MatrixRegisterRows;
            load.column = is_b ? MatrixRegisterRows : k;
            EXPECT_EQ(validateMatrixRequest(request), MatrixRequestError::None);
            ++(is_b ? load.row : load.column);
            EXPECT_EQ(validateMatrixRequest(request),
                      MatrixRequestError::UnsupportedLsu);
        }
    }
}

TEST(CuteRequestTest, CheckEachOperandAgainstItsOwnBank)
{
    auto mma = CuteRequest::makeMma(1, 3, 7, 7, 8, 128, 32);
    EXPECT_EQ(validateMatrixRequest(mma, 8, 4), MatrixRequestError::None);
    EXPECT_EQ(validateMatrixRequest(mma, 4, 8),
              MatrixRequestError::UnsupportedMma);
    EXPECT_EQ(validateMatrixRequest(mma, 8, 3),
              MatrixRequestError::UnsupportedMma);
    mma.mma.ms2 = 8;
    EXPECT_EQ(validateMatrixRequest(mma), MatrixRequestError::UnsupportedMma);

    auto zero = CuteRequest::makeArithZero(2, MatrixBankKind::A, 0, 1, 1,
                                           MatrixElemType::Int32);
    EXPECT_EQ(validateMatrixRequest(zero),
              MatrixRequestError::UnsupportedArith);
    zero.arith.elemType = MatrixElemType::Int8;
    EXPECT_EQ(validateMatrixRequest(zero), MatrixRequestError::None);
}

TEST(CuteRequestTest, UnissuedMmaProtectsItsTileOperands)
{
    const auto mma = decodeCuteRequest(CuteRequest::makeMma(
        2, 4, 0, 1, 8, 128, 32));
    auto zero = CuteRequest::makeArithZero(3, MatrixBankKind::A, 1, 128, 64,
                                           MatrixElemType::Int8);
    const auto same_tile = decodeCuteRequest(zero);
    EXPECT_TRUE(DetailedCuteScoreboard::conflicts(mma, same_tile));
    EXPECT_TRUE(DetailedCuteScoreboard::conflicts(same_tile, mma));
    zero.arith.reg = 3;
    const auto other_tile = decodeCuteRequest(zero);
    EXPECT_FALSE(DetailedCuteScoreboard::conflicts(mma, other_tile));
}

TEST(CuteRequestTest, AccumulatorWritePortConflictsByRegisterAndBank)
{
    using Client = MatrixRegResource::Client;
    MatrixRegResource ports;
    auto fill = ports.makeWrite(MatrixBankKind::C, Client::MemoryLoader);
    fill.reg = 4;
    fill.bankMask = 1;
    auto result = ports.makeWrite(MatrixBankKind::C, Client::DataController);
    result.reg = 4;
    ASSERT_TRUE(ports.arbitrate({fill}).front().granted);
    EXPECT_FALSE(ports.arbitrate({result}).front().granted);
    fill.bankMask = 2;
    EXPECT_TRUE(ports.arbitrate({fill}).front().granted);
    result.reg = 5;
    EXPECT_TRUE(ports.arbitrate({result}).front().granted);
    ports.advanceCycle();
    result.reg = 4;
    EXPECT_TRUE(ports.arbitrate({result}).front().granted);
}

} // anonymous namespace
} // namespace matrix
} // namespace gem5
