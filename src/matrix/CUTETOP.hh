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

#ifndef __MATRIX_CUTE_TOP_HH__
#define __MATRIX_CUTE_TOP_HH__

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <vector>

#include "matrix/LocalMMUModel.hh"
#include "matrix/MRegFile.hh"
#include "matrix/MatrixTypes.hh"
#include "matrix/MemoryLoader.hh"
#include "matrix/Scoreboard.hh"
#include "sim/stats.hh"

namespace gem5
{

namespace matrix
{

class DetailedCuteBackend
{
  public:
    enum class MicroTaskKind : uint8_t
    {
        AML = 0,
        BML,
        CML,
        Compute,
        Release,
        Count
    };

    struct TimingConfig
    {
        unsigned localMmuMaxOutstanding = 64;
        unsigned matrixL2FillTableEntries = 4;
        unsigned matrixL2FillBankFifoDepth = 2;
        unsigned matrixCZeroLoadLatencyCycles = 256;
    };

    explicit DetailedCuteBackend(
        size_t fifo_depth = 8,
        size_t ab_reg_count = MatrixRegFile::DefaultAbRegCount,
        size_t c_reg_count = MatrixRegFile::DefaultCRegCount,
        statistics::Group *stats_parent = nullptr);
    DetailedCuteBackend(size_t fifo_depth,
                        size_t ab_reg_count,
                        size_t c_reg_count,
                        TimingConfig timing_config,
                        statistics::Group *stats_parent = nullptr);

    bool canAccept(const CuteRequest &req) const;
    void submit(const CuteRequest &req);
    bool hasWork() const
    {
        return !fifo.empty() || !issueWindow.empty();
    }
    void step();

    bool hasCompletion() const { return !completions.empty(); }
    CuteCompletion popCompletion();
    bool hasArchitecturalState() const
    {
        return regFile.hasAllocatedState();
    }

    void setTimingMemoryAdapter(MatrixTimingMemoryAdapter *adapter)
    {
        timingMemory = adapter;
    }
    bool completeTimingMemoryResponse(
        uint32_t source_id, const uint8_t *data = nullptr,
        uint32_t size = 0);

  private:
    enum class TaskStage : uint8_t
    {
        Accepted = 0,
        FillPending,
        RegWrite,
        RegRead,
        StorePending,
        TerminalPending
    };

    enum class TaskEventKind : uint8_t
    {
        ReadFinish = 0,
        ComputeReadAFinish,
        ComputeReadBFinish,
        ComputeReadCFinish,
        WriteFinish,
        TerminalCompletion
    };

    enum class LocalMmuResponseResult : uint8_t
    {
        NoMatch,
        Blocked,
        Serviced
    };

    static constexpr size_t ComputeReadCount = 3;

    struct TaskSlot
    {
        DecodedFifoEntry entry = {};
        TaskStage stage = TaskStage::Accepted;
        CuteCompletion bufferedCompletion = {};
        bool lsuBeatsEnqueued = false;
        bool lsuLoadFinalized = false;
        unsigned lsuTotalBeats = 0;
        unsigned lsuResponsesReceived = 0;
        TimingLoadPlan lsuLoadPlan;
        std::vector<uint8_t> lsuLoadBytes;
        TimingStorePlan lsuStorePlan;
        bool lsuStorePlanInitialized = false;
        MatrixTensor bufferedTensor = {};
        bool hasBufferedTensor = false;
        unsigned zeroCyclesRemaining = 0;
    };

    struct CutePhaseStats : public statistics::Group
    {
        CutePhaseStats(statistics::Group *parent);

        statistics::Scalar matrixLocalMmuOutstandingMax;
        statistics::Scalar matrixLocalMmuOutstandingFullCycles;
        statistics::Scalar matrixL2FillTableReservedMax;
        statistics::Scalar matrixL2FillBankFifoOccupancyMax;
        statistics::Scalar matrixL2FillAcceptedResponses;
        statistics::Scalar matrixL2FillAcceptedChunks;
        statistics::Scalar matrixL2FillDrainCycles;
        statistics::Scalar matrixL2FillDrainChunks;
        statistics::Scalar matrixL2FillDrainChunksPerCycleMax;
        statistics::Scalar matrixCuteALoadFillTableFullBlocked;
        statistics::Scalar matrixCuteBLoadFillTableFullBlocked;
        statistics::Scalar matrixCuteALoadFillBankFifoFullBlocked;
        statistics::Scalar matrixCuteBLoadFillBankFifoFullBlocked;
        statistics::Scalar matrixCuteALoadMatrixRegWriteBlocked;
        statistics::Scalar matrixCuteBLoadMatrixRegWriteBlocked;
    };

    struct IssueSlot
    {
        DecodedFifoEntry entry;
        bool issued = false;
        bool completed = false;
    };

    enum class ReadState : uint8_t { NotIssued, Pending, Ready };

    struct ComputeTaskState
    {
        DecodedFifoEntry entry = {};
        CuteCompletion bufferedCompletion = {};
        MatrixTensor bufferedTensor = {};
        bool hasBufferedTensor = false;
        std::array<ReadState, ComputeReadCount> reads = {};
        unsigned inputsRemaining = 0;
        // Each accepted A/B/C vector produces one result after the PE latency.
        std::deque<uint64_t> resultReadySteps;
        bool terminalIssued = false;
    };

    struct TaskEvent
    {
        DecodedFifoEntry entry = {};
        TaskEventKind kind = TaskEventKind::TerminalCompletion;
        CuteCompletion completion = {};
        uint64_t readyStep = 0;
    };

    struct PendingLocalMmuResponse
    {
        LocalMmuModel::Response response = {};
        bool timingLoadRecorded = false;
    };

    bool issuePathReady(const DecodedFifoEntry &entry) const;
    void issueOldestReady();
    void advanceTaskSlots();
    void advanceTaskSlot(std::optional<TaskSlot> &slot);
    void advanceComputeTask();
    void serviceLocalMmuResponses();
    void issueLocalMmuTimingRequest();
    bool useTimingMemory() const;
    void advanceLoadFill(TaskSlot &task);
    void advanceStoreRead(TaskSlot &task);
    void initializeTimingLoadBuffer(TaskSlot &task);
    void initializeTimingStoreBuffer(TaskSlot &task);
    bool recordTimingLoadResponse(
        TaskSlot &task, const LocalMmuModel::Response &response);
    bool buildTensorFromTimingLoadData(TaskSlot &task);
    LocalMmuModel::Client localMmuClient(const TaskSlot &task) const;
    void releaseLocalMmuSource(const LocalMmuModel::Response &response);
    unsigned matrixL2FillChunksForResponse(uint32_t byte_size) const;
    LocalMmuResponseResult serviceLocalMmuResponse(
        std::optional<TaskSlot> &slot, PendingLocalMmuResponse &pending);
    bool enqueueLocalMmuBeats(TaskSlot &task);
    void serviceLsuMatrixRegWriteChunks();
    bool acceptComputeInputs(ComputeTaskState &task);
    void calculateMma(ComputeTaskState &task);
    void enqueueTaskEvent(const DecodedFifoEntry &entry,
                          TaskEventKind event_kind,
                          CuteCompletion completion = {});
    void applyWriteFinish(const DecodedFifoEntry &entry);
    void retireTaskSlot(MicroTaskKind kind, uint64_t seq);
    void processTaskEvents();
    void dispatchTask(const DecodedFifoEntry &entry);
    CuteCompletion executeZero(const TaskSlot &task);
    bool advanceZeroDelay(TaskSlot &task);
    CuteCompletion executeLoadWrite(TaskSlot &task);
    CuteCompletion executeStoreWrite(const TaskSlot &task);
    CuteCompletion executeComputeWrite(ComputeTaskState &task);
    void finishTaskSlot(std::optional<TaskSlot> &slot);
    void recordLocalMmuOutstanding();
    void recordMatrixL2FillOccupancy();
    MicroTaskKind microTaskKindForEntry(const DecodedFifoEntry &entry) const;

  private:
    size_t fifoDepth;
    std::deque<DecodedFifoEntry> fifo;
    std::deque<IssueSlot> issueWindow;
    MatrixRegFile regFile;
    DetailedCuteScoreboard scoreboard;
    std::optional<TaskSlot> amlTask;
    std::optional<TaskSlot> bmlTask;
    std::optional<TaskSlot> cmlTask;
    std::optional<ComputeTaskState> computeTask;
    std::deque<TaskEvent> taskEvents;
    std::deque<CuteCompletion> completions;
    MatrixRegResource matrixRegResource;
    TimingConfig timingConfig;
    LocalMmuModel localMmu;
    MatrixL2FillTable matrixL2FillTable;
    MatrixTimingMemoryAdapter *timingMemory = nullptr;
    std::optional<MatrixTimingMemoryAdapter::Request> blockedRequest;
    std::deque<PendingLocalMmuResponse> pendingLocalMmuResponses;
    uint64_t backendStep = 0;
    CutePhaseStats cutePhaseStats;
};

} // namespace matrix
} // namespace gem5

#endif // __MATRIX_CUTE_TOP_HH__
