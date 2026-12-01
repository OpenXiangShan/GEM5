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

#include "matrix/CUTETOP.hh"

#include <algorithm>
#include <cassert>
#include <optional>
#include <utility>

#include "cpu/thread_context.hh"
#include "matrix/MemoryLoader.hh"
#include "mem/request.hh"
#include "sim/full_system.hh"
#include "sim/process.hh"

namespace gem5
{

namespace matrix
{

namespace
{

// A vector accepted by the PE produces a result six cycles later.
constexpr unsigned FReducePePipelineTailCycles = 6;
constexpr size_t IssueWindowDepth = 8;

MatrixBankKind
lsuMatrixBank(const AmuLsuDesc &desc)
{
    if (desc.isAcc) {
        return MatrixBankKind::C;
    }
    if (desc.isB) {
        return MatrixBankKind::B;
    }
    return MatrixBankKind::A;
}

MatrixL2FillTable::Request
fillTableRequestForResponse(const LocalMmuModel::Response &response,
                            unsigned fill_chunks)
{
    MatrixL2FillTable::Request request;
    request.client = response.client;
    request.destBank = response.destBank;
    request.fillChunks = fill_chunks;
    request.targetBank = response.beatIndex %
                         MatrixRegResource::NumBanks;
    return request;
}

CuteCompletion
makeCompletion(uint64_t seq, CuteRequestKind kind, CuteCompletionStatus status)
{
    CuteCompletion completion;
    completion.seq = seq;
    completion.kind = kind;
    completion.status = status;
    return completion;
}

CuteCompletion
execRelease(uint64_t seq, const AmuReleaseDesc &desc)
{
    CuteCompletion completion =
        makeCompletion(seq, CuteRequestKind::Release,
                       CuteCompletionStatus::Success);
    completion.tokenIdx = desc.tokenIndex;
    return completion;
}

} // anonymous namespace

// Active backend register, memory, and writeback helpers.
DetailedCuteBackend::CutePhaseStats::CutePhaseStats(statistics::Group *parent)
    : statistics::Group(parent, "matrix_cute"),
      ADD_STAT(matrixLocalMmuOutstandingMax,
               statistics::units::Count::get(),
               "Maximum LocalMMU external source occupancy observed by "
               "CUTE"),
      ADD_STAT(matrixLocalMmuOutstandingFullCycles,
               statistics::units::Cycle::get(),
               "CUTE cycles where LocalMMU external source occupancy is "
               "full"),
      ADD_STAT(matrixL2FillTableReservedMax,
               statistics::units::Count::get(),
               "Maximum Matrix L2 fill table entries reserved"),
      ADD_STAT(matrixL2FillBankFifoOccupancyMax,
               statistics::units::Count::get(),
               "Maximum Matrix L2 per-bank fill FIFO occupancy"),
      ADD_STAT(matrixL2FillAcceptedResponses,
               statistics::units::Count::get(),
               "Matrix L2 fill responses accepted into the fill table"),
      ADD_STAT(matrixL2FillAcceptedChunks,
               statistics::units::Count::get(),
               "Matrix L2 fill chunks accepted into the fill table"),
      ADD_STAT(matrixL2FillDrainCycles,
               statistics::units::Cycle::get(),
               "CUTE cycles with at least one Matrix L2 fill chunk drained"),
      ADD_STAT(matrixL2FillDrainChunks,
               statistics::units::Count::get(),
               "Matrix L2 fill chunks drained into matrix registers"),
      ADD_STAT(matrixL2FillDrainChunksPerCycleMax,
               statistics::units::Count::get(),
               "Maximum Matrix L2 fill chunks drained in one CUTE cycle"),
      ADD_STAT(matrixCuteALoadFillTableFullBlocked,
               statistics::units::Count::get(),
               "CUTE ALoad responses blocked by full matrix fill table"),
      ADD_STAT(matrixCuteBLoadFillTableFullBlocked,
               statistics::units::Count::get(),
               "CUTE BLoad responses blocked by full matrix fill table"),
      ADD_STAT(matrixCuteALoadFillBankFifoFullBlocked,
               statistics::units::Count::get(),
               "CUTE ALoad responses blocked by full fill bank FIFO"),
      ADD_STAT(matrixCuteBLoadFillBankFifoFullBlocked,
               statistics::units::Count::get(),
               "CUTE BLoad responses blocked by full fill bank FIFO"),
      ADD_STAT(matrixCuteALoadMatrixRegWriteBlocked,
               statistics::units::Count::get(),
               "CUTE ALoad matrix register write attempts blocked"),
      ADD_STAT(matrixCuteBLoadMatrixRegWriteBlocked,
               statistics::units::Count::get(),
               "CUTE BLoad matrix register write attempts blocked")
{
}

void
DetailedCuteBackend::recordLocalMmuOutstanding()
{
    const auto occupancy = localMmu.outstandingCount();
    if (occupancy > cutePhaseStats.matrixLocalMmuOutstandingMax.value()) {
        cutePhaseStats.matrixLocalMmuOutstandingMax = occupancy;
    }
    if (localMmu.outstandingFull()) {
        ++cutePhaseStats.matrixLocalMmuOutstandingFullCycles;
    }
}

void
DetailedCuteBackend::recordMatrixL2FillOccupancy()
{
    const auto reserved = matrixL2FillTable.reservedCount();
    if (reserved > cutePhaseStats.matrixL2FillTableReservedMax.value()) {
        cutePhaseStats.matrixL2FillTableReservedMax = reserved;
    }

    for (unsigned bank = 0; bank < MatrixRegResource::NumBanks; ++bank) {
        const auto occupancy = matrixL2FillTable.bankFifoOccupancy(bank);
        if (occupancy > cutePhaseStats.matrixL2FillBankFifoOccupancyMax.value()) {
            cutePhaseStats.matrixL2FillBankFifoOccupancyMax = occupancy;
        }
    }
}

CuteCompletion
DetailedCuteBackend::executeZero(const TaskSlot &task)
{
    const auto &entry = task.entry;
    assert(entry.isZero);
    const auto &desc = entry.request.arith;
    MatrixTensor zeros{desc.rows, desc.cols, desc.elemType, {}};
    zeros.elements.resize(size_t(desc.rows) * desc.cols);
    if (desc.rows && desc.cols) {
        regFile.write(desc.bank, desc.reg, zeros);
    }
    return makeCompletion(entry.request.seq, CuteRequestKind::Arith,
                          CuteCompletionStatus::Success);
}

bool
DetailedCuteBackend::advanceZeroDelay(TaskSlot &task)
{
    assert(task.entry.isZero);
    if (destBank(task.entry) == MatrixBankKind::A) {
        const auto write = MatrixRegResource::makeWrite(
            MatrixBankKind::A, MatrixRegResource::Client::MemoryLoader);
        if (!matrixRegResource.arbitrate({write}).front().granted) {
            return false;
        }
    }
    if (task.zeroCyclesRemaining > 1) {
        --task.zeroCyclesRemaining;
        return false;
    }

    task.zeroCyclesRemaining = 0;
    return true;
}

CuteCompletion
DetailedCuteBackend::executeLoadWrite(TaskSlot &task)
{
    assert(task.entry.isLoad);

    if (task.bufferedCompletion.status != CuteCompletionStatus::Success) {
        return task.bufferedCompletion;
    }

    if (!task.hasBufferedTensor) {
        return makeCompletion(task.entry.request.seq, CuteRequestKind::Lsu,
                              CuteCompletionStatus::Unsupported);
    }

    regFile.write(destBank(task.entry), task.entry.writeRegs[0],
                  task.bufferedTensor);
    return makeCompletion(task.entry.request.seq, CuteRequestKind::Lsu,
                          CuteCompletionStatus::Success);
}

CuteCompletion
DetailedCuteBackend::executeStoreWrite(const TaskSlot &task)
{
    assert(task.entry.isStore);

    if (task.bufferedCompletion.status != CuteCompletionStatus::Success) {
        return task.bufferedCompletion;
    }

    if (!useTimingMemory()) {
        return makeCompletion(task.entry.request.seq, CuteRequestKind::Lsu,
                              CuteCompletionStatus::Unsupported);
    }

    return makeCompletion(task.entry.request.seq, CuteRequestKind::Lsu,
                          CuteCompletionStatus::Success);
}

CuteCompletion
DetailedCuteBackend::executeComputeWrite(ComputeTaskState &task)
{
    assert(task.entry.isMma);

    if (task.bufferedCompletion.status != CuteCompletionStatus::Success) {
        return task.bufferedCompletion;
    }

    if (!task.hasBufferedTensor) {
        return makeCompletion(task.entry.request.seq, CuteRequestKind::Mma,
                              CuteCompletionStatus::Unsupported);
    }

    regFile.write(MatrixBankKind::C, task.entry.writeRegs[0],
                  task.bufferedTensor);
    return makeCompletion(task.entry.request.seq, CuteRequestKind::Mma,
                          CuteCompletionStatus::Success);
}

void
DetailedCuteBackend::initializeTimingLoadBuffer(TaskSlot &task)
{
    if (!task.entry.isLoad || !task.lsuLoadBytes.empty()) {
        return;
    }

    const auto &desc = task.entry.request.lsu;
    panic_if(desc.tc && !desc.pageMappings,
             "Committed Matrix load lacks frozen page translations");
    task.lsuLoadPlan = buildTimingLoadPlan(
        desc, frozenMatrixTranslator(desc.pageMappings));
    task.lsuLoadBytes.assign(task.lsuLoadPlan.tensorBytes, 0);
}

void
DetailedCuteBackend::initializeTimingStoreBuffer(TaskSlot &task)
{
    if (!task.entry.isStore || task.lsuStorePlanInitialized) {
        return;
    }

    const auto &desc = task.entry.request.lsu;
    panic_if(desc.tc && !desc.pageMappings,
             "Committed Matrix store lacks frozen page translations");
    if (!task.hasBufferedTensor) {
        task.lsuStorePlan = {};
        task.lsuStorePlanInitialized = true;
        return;
    }

    task.lsuStorePlan = buildTimingStorePlan(
        desc, task.bufferedTensor,
        frozenMatrixTranslator(desc.pageMappings));
    task.lsuStorePlanInitialized = true;
}

bool
DetailedCuteBackend::recordTimingLoadResponse(
    TaskSlot &task, const LocalMmuModel::Response &response)
{
    if (!task.entry.isLoad || !response.hasData) {
        return false;
    }

    initializeTimingLoadBuffer(task);
    if (!scatterTimingLoadResponse(
            task.lsuLoadPlan, response.beatIndex, response.data.data(),
            response.dataSize, task.lsuLoadBytes)) {
        return false;
    }

    return true;
}

bool
DetailedCuteBackend::buildTensorFromTimingLoadData(TaskSlot &task)
{
    assert(task.entry.isLoad);
    if (task.lsuLoadBytes.size() != task.lsuLoadPlan.tensorBytes) {
        return false;
    }

    const auto &desc = task.entry.request.lsu;
    const size_t bytes_per_elem = elemBytes(desc.elemType);
    const size_t element_count =
        static_cast<size_t>(desc.row) * desc.column;
    if (bytes_per_elem == 0 ||
        task.lsuLoadBytes.size() != element_count * bytes_per_elem) {
        return false;
    }

    MatrixTensor tensor;
    tensor.rows = desc.row;
    tensor.cols = desc.column;
    tensor.elemType = desc.elemType;
    tensor.elements.reserve(element_count);

    const auto read_raw = [&](size_t byte_offset) {
        uint64_t raw = 0;
        for (size_t byte = 0; byte < bytes_per_elem; ++byte) {
            raw |= static_cast<uint64_t>(
                       task.lsuLoadBytes[byte_offset + byte])
                   << (byte * 8);
        }
        return raw;
    };

    for (size_t elem = 0; elem < element_count; ++elem) {
        const uint64_t raw = read_raw(elem * bytes_per_elem);
        int64_t value = 0;
        switch (desc.elemType) {
          case MatrixElemType::Int8:
            value = static_cast<int8_t>(raw);
            break;
          case MatrixElemType::Int16:
            value = static_cast<int16_t>(raw);
            break;
          case MatrixElemType::Int32:
            value = static_cast<int32_t>(raw);
            break;
          case MatrixElemType::Int64:
            value = static_cast<int64_t>(raw);
            break;
          case MatrixElemType::Fp16:
          case MatrixElemType::Bf16:
          case MatrixElemType::Tf32:
            value = static_cast<int64_t>(raw);
            break;
        }
        tensor.elements.push_back(value);
    }

    task.bufferedTensor = std::move(tensor);
    task.hasBufferedTensor = true;
    task.bufferedCompletion = makeCompletion(
        task.entry.request.seq, CuteRequestKind::Lsu,
        CuteCompletionStatus::Success);
    task.lsuLoadFinalized = true;
    return true;
}

LocalMmuModel::Client
DetailedCuteBackend::localMmuClient(const TaskSlot &task) const
{
    switch (microTaskKindForEntry(task.entry)) {
      case MicroTaskKind::AML:
        return LocalMmuModel::Client::AML;
      case MicroTaskKind::BML:
        return LocalMmuModel::Client::BML;
      case MicroTaskKind::CML:
        return LocalMmuModel::Client::CML;
      case MicroTaskKind::Compute:
      case MicroTaskKind::Release:
      case MicroTaskKind::Count:
        break;
    }

    return LocalMmuModel::Client::CML;
}

unsigned
DetailedCuteBackend::matrixL2FillChunksForResponse(uint32_t byte_size) const
{
    const unsigned entry_bytes = MatrixRegResource::EntryBytes;
    return std::max(1U, (byte_size + entry_bytes - 1) / entry_bytes);
}

bool
DetailedCuteBackend::useTimingMemory() const
{
    return timingMemory != nullptr && timingMemory->connected();
}

void
DetailedCuteBackend::issueLocalMmuTimingRequest()
{
    if (!useTimingMemory()) {
        return;
    }

    recordLocalMmuOutstanding();

    if (blockedRequest) {
        if (timingMemory->sendTimingRequest(*blockedRequest)) {
            blockedRequest.reset();
        }
        return;
    }

    LocalMmuModel::IssuedRequest issued;
    if (!localMmu.issueExternal(issued)) {
        return;
    }

    MatrixTimingMemoryAdapter::Request request;
    request.seq = issued.request.seq;
    request.isStore = issued.request.isStore;
    request.sourceId = issued.sourceId;

    auto attach_address = [&](std::optional<TaskSlot> &slot) {
        if (!slot.has_value()) {
            return false;
        }
        auto &task = slot.value();
        if (task.entry.request.seq != issued.request.seq ||
            localMmuClient(task) != issued.request.client) {
            return false;
        }

        request.tid = task.entry.request.tid;
        const auto &desc = task.entry.request.lsu;
        if (task.entry.isLoad) {
            initializeTimingLoadBuffer(task);
            if (issued.request.beatIndex >=
                task.lsuLoadPlan.beats.size()) {
                return false;
            }
            const auto &beat =
                task.lsuLoadPlan.beats[issued.request.beatIndex];
            request.paddr = beat.paddr;
            request.packetSize = beat.byteSize;
        } else {
            initializeTimingStoreBuffer(task);
            if (issued.request.beatIndex >=
                task.lsuStorePlan.beats.size()) {
                return false;
            }
            const auto &beat =
                task.lsuStorePlan.beats[issued.request.beatIndex];
            request.paddr = beat.paddr;
            request.packetSize = beat.packetSize;
            request.data = beat.lineData;
            request.byteMask = beat.byteMask;
        }
        if (desc.tc) {
            request.contextId = desc.tc->contextId();
        }
        return true;
    };

    if (!attach_address(amlTask) &&
        !attach_address(bmlTask) &&
        !attach_address(cmlTask)) {
        localMmu.completeExternalResponse(issued.sourceId);
        localMmu.releaseExternalSource(issued.sourceId);
        return;
    }

    if (!timingMemory->sendTimingRequest(request)) {
        blockedRequest = request;
    }
}

bool
DetailedCuteBackend::enqueueLocalMmuBeats(TaskSlot &task)
{
    if (task.lsuBeatsEnqueued) {
        return true;
    }

    const auto &desc = task.entry.request.lsu;
    if (!useTimingMemory()) {
        task.bufferedCompletion = makeCompletion(
            task.entry.request.seq, CuteRequestKind::Lsu,
            CuteCompletionStatus::Unsupported);
        task.lsuBeatsEnqueued = true;
        task.lsuTotalBeats = 0;
        return false;
    }

    if (task.entry.isLoad) {
        initializeTimingLoadBuffer(task);
    } else if (task.entry.isStore) {
        initializeTimingStoreBuffer(task);
    }

    const unsigned timing_beats = task.entry.isLoad ?
        static_cast<unsigned>(task.lsuLoadPlan.beats.size()) :
        static_cast<unsigned>(task.lsuStorePlan.beats.size());
    if (timing_beats == 0) {
        task.bufferedCompletion = makeCompletion(
            task.entry.request.seq, CuteRequestKind::Lsu,
            CuteCompletionStatus::Unsupported);
        task.lsuBeatsEnqueued = true;
        task.lsuTotalBeats = 0;
        return false;
    }

    const MatrixBankKind matrix_bank = lsuMatrixBank(desc);
    for (unsigned beat = 0; beat < timing_beats; ++beat) {
        LocalMmuModel::Request request;
        request.seq = task.entry.request.seq;
        request.client = localMmuClient(task);
        request.isStore = task.entry.isStore;
        request.beatIndex = beat;
        request.byteSize = task.entry.isLoad ?
            task.lsuLoadPlan.beats[beat].byteSize :
            task.lsuStorePlan.beats[beat].packetSize;
        request.destBank = matrix_bank;
        if (!localMmu.enqueue(request)) {
            task.bufferedCompletion = makeCompletion(
                task.entry.request.seq, CuteRequestKind::Lsu,
                CuteCompletionStatus::Unsupported);
            task.lsuBeatsEnqueued = true;
            return false;
        }
    }

    task.lsuTotalBeats = timing_beats;
    task.lsuBeatsEnqueued = true;
    return true;
}

namespace
{

bool
isAmlClient(LocalMmuModel::Client client)
{
    return client == LocalMmuModel::Client::AML;
}

bool
isBmlClient(LocalMmuModel::Client client)
{
    return client == LocalMmuModel::Client::BML;
}

} // anonymous namespace

void
DetailedCuteBackend::serviceLsuMatrixRegWriteChunks()
{
    if (!useTimingMemory()) {
        return;
    }

    unsigned drained_chunks = 0;
    const auto retire_candidate =
        [&](const MatrixL2FillTable::DrainCandidate &candidate) {
            const bool retired = matrixL2FillTable.retireDrain(candidate);
            assert(retired);
            ++cutePhaseStats.matrixL2FillDrainChunks;
            ++drained_chunks;
            recordMatrixL2FillOccupancy();
        };

    for (unsigned bank = 0; bank < MatrixRegResource::NumBanks; ++bank) {
        const auto candidate = matrixL2FillTable.drainCandidate(bank);
        if (!candidate.has_value()) {
            continue;
        }

        auto write_request = MatrixRegResource::makeWrite(
            candidate->destBank, MatrixRegResource::Client::MemoryLoader);
        write_request.bankMask = 1U << candidate->targetBank;

        if (candidate->destBank == MatrixBankKind::C) {
            write_request.reg = cmlTask->entry.request.lsu.ms;
        }
        if (!matrixRegResource.arbitrate({write_request}).front().granted) {
            if (isAmlClient(candidate->client)) {
                ++cutePhaseStats.matrixCuteALoadMatrixRegWriteBlocked;
            } else if (isBmlClient(candidate->client)) {
                ++cutePhaseStats.matrixCuteBLoadMatrixRegWriteBlocked;
            }
            continue;
        }
        retire_candidate(*candidate);
    }

    if (drained_chunks != 0) {
        ++cutePhaseStats.matrixL2FillDrainCycles;
        if (drained_chunks >
            cutePhaseStats.matrixL2FillDrainChunksPerCycleMax.value()) {
            cutePhaseStats.matrixL2FillDrainChunksPerCycleMax =
                drained_chunks;
        }
    }
}

void
DetailedCuteBackend::advanceLoadFill(TaskSlot &task)
{
    assert(task.entry.isLoad);

    if (!task.lsuBeatsEnqueued && !enqueueLocalMmuBeats(task)) {
        return;
    }

    if (task.bufferedCompletion.status != CuteCompletionStatus::Success) {
        return;
    }

    if (matrixL2FillTable.hasPendingFillChunks(localMmuClient(task))) {
        return;
    }

    if (task.lsuResponsesReceived < task.lsuTotalBeats) {
        return;
    }

    if (!task.lsuLoadFinalized) {
        task.hasBufferedTensor = false;
        task.bufferedCompletion = makeCompletion(
            task.entry.request.seq, CuteRequestKind::Lsu,
            CuteCompletionStatus::Success);

        if (buildTensorFromTimingLoadData(task)) {
            return;
        }

        task.bufferedCompletion.status =
            CuteCompletionStatus::Unsupported;
        task.lsuLoadFinalized = true;
    }
}

void
DetailedCuteBackend::advanceStoreRead(TaskSlot &task)
{
    assert(task.entry.isStore);

    task.hasBufferedTensor = false;
    task.bufferedCompletion = makeCompletion(
        task.entry.request.seq, CuteRequestKind::Lsu,
        CuteCompletionStatus::Success);

    const auto &desc = task.entry.request.lsu;
    task.hasBufferedTensor = regFile.read(
        MatrixBankKind::C, task.entry.readRegs[0], desc.row, desc.column,
        desc.elemType, task.bufferedTensor);
    if (!task.hasBufferedTensor) {
        task.bufferedCompletion.status = CuteCompletionStatus::Unsupported;
    }

    enqueueLocalMmuBeats(task);

    enqueueTaskEvent(task.entry, TaskEventKind::ReadFinish);
}

// Active runtime path: task slots, task events, and final completions.
void
DetailedCuteBackend::applyWriteFinish(const DecodedFifoEntry &entry)
{
    if (entry.isLoad) {
        scoreboard.onLoadFinish(entry);
    } else if (entry.isMma) {
        scoreboard.onComputeWriteFinishC(entry);
    } else if (entry.isZero) {
        scoreboard.onArithFinish(entry);
    }

}

void
DetailedCuteBackend::enqueueTaskEvent(const DecodedFifoEntry &entry,
                                      TaskEventKind event_kind,
                                      CuteCompletion completion)
{
    TaskEvent event;
    event.entry = entry;
    event.kind = event_kind;
    completion.tid = entry.request.tid;
    event.completion = completion;
    event.readyStep = backendStep;
    if (entry.isMma &&
        (event_kind == TaskEventKind::WriteFinish ||
         event_kind == TaskEventKind::TerminalCompletion)) {
        event.readyStep = backendStep + 1;
    }
    taskEvents.push_back(event);
}

void
DetailedCuteBackend::retireTaskSlot(MicroTaskKind kind, uint64_t seq)
{
    std::optional<TaskSlot> *slot = nullptr;
    switch (kind) {
      case MicroTaskKind::AML:
        slot = &amlTask;
        break;
      case MicroTaskKind::BML:
        slot = &bmlTask;
        break;
      case MicroTaskKind::CML:
        slot = &cmlTask;
        break;
      case MicroTaskKind::Release:
        return;
      case MicroTaskKind::Compute:
      case MicroTaskKind::Count:
        assert(false && "retireTaskSlot called with unexpected kind");
        return;
    }

    assert(slot != nullptr);
    assert(slot->has_value());
    assert(slot->value().entry.request.seq == seq);
    slot->reset();
}

void
DetailedCuteBackend::processTaskEvents()
{
    while (!taskEvents.empty()) {
        const auto event = taskEvents.front();
        if (event.readyStep > backendStep) {
            break;
        }
        taskEvents.pop_front();

        switch (event.kind) {
          case TaskEventKind::ReadFinish:
            assert(event.entry.isStore);
            scoreboard.onStoreReadFinish(event.entry);
            break;
          case TaskEventKind::ComputeReadAFinish:
            assert(event.entry.isMma);
            scoreboard.onComputeReadFinishA(event.entry);
            break;
          case TaskEventKind::ComputeReadBFinish:
            assert(event.entry.isMma);
            scoreboard.onComputeReadFinishB(event.entry);
            break;
          case TaskEventKind::ComputeReadCFinish:
            assert(event.entry.isMma);
            scoreboard.onComputeReadFinishC(event.entry);
            break;
          case TaskEventKind::WriteFinish:
            applyWriteFinish(event.entry);
            break;
          case TaskEventKind::TerminalCompletion:
            completions.push_back(event.completion);
            if (event.entry.isMma) {
                assert(computeTask && computeTask->terminalIssued);
                computeTask.reset();
            } else {
                retireTaskSlot(microTaskKindForEntry(event.entry),
                               event.entry.request.seq);
            }
            const auto slot = std::find_if(
                issueWindow.begin(), issueWindow.end(), [&](const auto &item) {
                    return item.entry.request.seq == event.entry.request.seq;
                });
            assert(slot != issueWindow.end() && slot->issued);
            slot->completed = true;
            break;
        }
    }
}

void
DetailedCuteBackend::finishTaskSlot(std::optional<TaskSlot> &slot)
{
    assert(slot.has_value());
    auto &task = slot.value();
    const auto &entry = task.entry;
    const auto completion = entry.isLoad ?
        executeLoadWrite(task) :
        (entry.isStore ? executeStoreWrite(task) :
         executeZero(task));

    if (entry.isLoad || entry.isZero) {
        enqueueTaskEvent(task.entry, TaskEventKind::WriteFinish, completion);
    }
    enqueueTaskEvent(task.entry, TaskEventKind::TerminalCompletion, completion);
    task.stage = TaskStage::TerminalPending;
}

// Ready responses can wait on one port while the other is blocked. A/B/C
// advance together only when the PE accepts a complete set of vectors.
bool
DetailedCuteBackend::acceptComputeInputs(ComputeTaskState &task)
{
    static constexpr std::array<MatrixBankKind, ComputeReadCount> banks = {
        MatrixBankKind::A, MatrixBankKind::B, MatrixBankKind::C};
    const auto client = MatrixRegResource::Client::DataController;
    for (size_t i = 0; i < banks.size(); ++i) {
        if (task.reads[i] == ReadState::Pending &&
            matrixRegResource.consumeReadResponse(banks[i], client)) {
            task.reads[i] = ReadState::Ready;
        }
    }

    const bool accepted = std::all_of(task.reads.begin(), task.reads.end(),
        [](ReadState state) { return state == ReadState::Ready; });
    if (accepted) {
        task.reads.fill(ReadState::NotIssued);
        --task.inputsRemaining;
        if (!task.inputsRemaining) {
            enqueueTaskEvent(task.entry, TaskEventKind::ComputeReadAFinish);
            enqueueTaskEvent(task.entry, TaskEventKind::ComputeReadBFinish);
            enqueueTaskEvent(task.entry, TaskEventKind::ComputeReadCFinish);
            return true;
        }
    }
    for (size_t i = 0; i < banks.size(); ++i) {
        if (task.reads[i] != ReadState::NotIssued) {
            continue;
        }
        const auto read = MatrixRegResource::makeRead(banks[i], client);
        if (matrixRegResource.arbitrate({read}).front().granted) {
            task.reads[i] = ReadState::Pending;
        }
    }
    return accepted;
}

void
DetailedCuteBackend::calculateMma(ComputeTaskState &task)
{
    const auto &desc = task.entry.request.mma;
    MatrixTensor a_tensor, b_tensor, c_tensor;
    if (!regFile.read(MatrixBankKind::A, desc.ms1, desc.mtilem, desc.mtilek,
                      desc.lhsElemType, a_tensor) ||
        !regFile.read(MatrixBankKind::B, desc.ms2, desc.mtilek, desc.mtilen,
                      desc.rhsElemType, b_tensor) ||
        !regFile.read(MatrixBankKind::C, desc.md, desc.mtilem, desc.mtilen,
                      desc.dstElemType, c_tensor)) {
        task.bufferedCompletion.status = CuteCompletionStatus::Unsupported;
        return;
    }
    MatrixTensor tensor;
    tensor.rows = desc.mtilem;
    tensor.cols = desc.mtilen;
    tensor.elemType = MatrixElemType::Int32;
    tensor.elements.assign(
        static_cast<size_t>(desc.mtilem) * desc.mtilen, 0);
    for (uint32_t m = 0; m < desc.mtilem; ++m) {
        for (uint32_t n = 0; n < desc.mtilen; ++n) {
            uint32_t acc = c_tensor.elements[size_t(m) * c_tensor.cols + n];
            for (uint32_t k = 0; k < desc.mtilek; ++k) {
                const auto a = a_tensor.elements[
                    static_cast<size_t>(m) * a_tensor.cols + k];
                const auto b = b_tensor.elements[
                    static_cast<size_t>(k) * b_tensor.cols + n];
                const int32_t lhs = desc.types1 & 4 ?
                    static_cast<int8_t>(a) : static_cast<uint8_t>(a);
                const int32_t rhs = desc.types2 & 4 ?
                    static_cast<int8_t>(b) : static_cast<uint8_t>(b);
                acc += static_cast<uint32_t>(lhs * rhs);
            }
            tensor.elements[size_t(m) * desc.mtilen + n] =
                static_cast<int32_t>(acc);
        }
    }
    task.bufferedTensor = std::move(tensor);
    task.hasBufferedTensor = true;
}

void
DetailedCuteBackend::advanceTaskSlot(std::optional<TaskSlot> &slot)
{
    if (!slot.has_value()) {
        return;
    }

    auto &task = slot.value();
    switch (task.stage) {
      case TaskStage::Accepted:
        if (task.entry.isStore) {
            task.stage = TaskStage::RegRead;
        } else if (task.entry.isZero) {
            task.stage = TaskStage::RegWrite;
        } else {
            enqueueLocalMmuBeats(task);
            task.stage = TaskStage::FillPending;
        }
        break;
      case TaskStage::FillPending:
        if (task.entry.isLoad) {
            advanceLoadFill(task);
            if (task.bufferedCompletion.status ==
                    CuteCompletionStatus::Success &&
                !task.lsuLoadFinalized) {
                break;
            }
            if (task.bufferedCompletion.status !=
                CuteCompletionStatus::Success) {
                task.stage = TaskStage::RegWrite;
                break;
            }
        }
        if (task.entry.isLoad && !task.lsuLoadFinalized) {
            break;
        }
        task.stage = TaskStage::RegWrite;
        break;
      case TaskStage::RegWrite:
        if (task.entry.isZero && !advanceZeroDelay(task)) {
            break;
        }
        finishTaskSlot(slot);
        break;
      case TaskStage::StorePending:
        if (task.lsuResponsesReceived < task.lsuTotalBeats) {
            break;
        }
        finishTaskSlot(slot);
        break;
      case TaskStage::TerminalPending:
        break;
      case TaskStage::RegRead:
        advanceStoreRead(task);
        task.stage = TaskStage::StorePending;
        break;
    }
}

void
DetailedCuteBackend::releaseLocalMmuSource(
    const LocalMmuModel::Response &response)
{
    if (useTimingMemory()) {
        localMmu.releaseExternalSource(response.sourceId);
    }
}

DetailedCuteBackend::LocalMmuResponseResult
DetailedCuteBackend::serviceLocalMmuResponse(
    std::optional<TaskSlot> &slot, PendingLocalMmuResponse &pending)
{
    if (!slot.has_value()) {
        return LocalMmuResponseResult::NoMatch;
    }

    const auto &response = pending.response;
    auto &task = slot.value();
    if (task.entry.request.seq != response.seq ||
        localMmuClient(task) != response.client) {
        return LocalMmuResponseResult::NoMatch;
    }

    if (response.isStore) {
        ++task.lsuResponsesReceived;
        releaseLocalMmuSource(response);
        return LocalMmuResponseResult::Serviced;
    }

    if (!pending.timingLoadRecorded) {
        if (!recordTimingLoadResponse(task, response)) {
            task.bufferedCompletion = makeCompletion(
                task.entry.request.seq, CuteRequestKind::Lsu,
                CuteCompletionStatus::Unsupported);
            releaseLocalMmuSource(response);
            ++task.lsuResponsesReceived;
            return LocalMmuResponseResult::Serviced;
        }
        pending.timingLoadRecorded = true;
    }

    if (useTimingMemory()) {
        const auto fill_request = fillTableRequestForResponse(
            response, matrixL2FillChunksForResponse(response.byteSize));
        if (!matrixL2FillTable.canAccept(fill_request)) {
            if (isAmlClient(response.client)) {
                ++cutePhaseStats.matrixCuteALoadFillTableFullBlocked;
            } else if (isBmlClient(response.client)) {
                ++cutePhaseStats.matrixCuteBLoadFillTableFullBlocked;
            }
            return LocalMmuResponseResult::Blocked;
        }
        if (!matrixL2FillTable.canAcceptResponse(fill_request)) {
            if (isAmlClient(response.client)) {
                ++cutePhaseStats.matrixCuteALoadFillBankFifoFullBlocked;
            } else if (isBmlClient(response.client)) {
                ++cutePhaseStats.matrixCuteBLoadFillBankFifoFullBlocked;
            }
            return LocalMmuResponseResult::Blocked;
        }

        const auto fill_handle =
            matrixL2FillTable.acceptResponseToBank(fill_request);
        if (!fill_handle.has_value()) {
            task.bufferedCompletion = makeCompletion(
                task.entry.request.seq, CuteRequestKind::Lsu,
                CuteCompletionStatus::Unsupported);
            releaseLocalMmuSource(response);
            ++task.lsuResponsesReceived;
            return LocalMmuResponseResult::Serviced;
        }

        releaseLocalMmuSource(response);
        ++cutePhaseStats.matrixL2FillAcceptedResponses;
        cutePhaseStats.matrixL2FillAcceptedChunks += fill_request.fillChunks;
        recordMatrixL2FillOccupancy();
    }

    ++task.lsuResponsesReceived;
    return LocalMmuResponseResult::Serviced;
}

void
DetailedCuteBackend::serviceLocalMmuResponses()
{
    const auto ready_responses = localMmu.takeReadyResponses();
    for (const auto &response : ready_responses) {
        PendingLocalMmuResponse pending;
        pending.response = response;
        pendingLocalMmuResponses.push_back(pending);
    }

    while (!pendingLocalMmuResponses.empty()) {
        auto &pending = pendingLocalMmuResponses.front();
        const auto &response = pending.response;
        auto result = serviceLocalMmuResponse(amlTask, pending);
        if (result == LocalMmuResponseResult::NoMatch) {
            result = serviceLocalMmuResponse(bmlTask, pending);
        }
        if (result == LocalMmuResponseResult::NoMatch) {
            result = serviceLocalMmuResponse(cmlTask, pending);
        }

        if (result == LocalMmuResponseResult::Blocked) {
            break;
        }
        if (result == LocalMmuResponseResult::Serviced) {
            pendingLocalMmuResponses.pop_front();
            continue;
        }

        releaseLocalMmuSource(response);
        pendingLocalMmuResponses.pop_front();
    }
}

bool
DetailedCuteBackend::completeTimingMemoryResponse(
    uint32_t source_id, const uint8_t *data, uint32_t size)
{
    if (!useTimingMemory()) {
        return false;
    }

    const bool completed =
        localMmu.completeExternalResponse(source_id, data, size);
    if (!completed) {
        return false;
    }

    serviceLocalMmuResponses();
    return true;
}

void
DetailedCuteBackend::advanceComputeTask()
{
    if (!computeTask || computeTask->terminalIssued) {
        return;
    }

    auto &task = *computeTask;
    auto &results = task.resultReadySteps;
    if (!results.empty() && results.front() <= backendStep) {
        auto write = MatrixRegResource::makeWrite(MatrixBankKind::C,
            MatrixRegResource::Client::DataController);
        write.reg = task.entry.request.mma.md;
        if (matrixRegResource.arbitrate({write}).front().granted) {
            results.pop_front();
        }
    }

    if (task.inputsRemaining && results.size() < FReducePePipelineTailCycles &&
        acceptComputeInputs(task)) {
        results.push_back(backendStep + FReducePePipelineTailCycles);
    }
    if (!task.inputsRemaining && results.empty()) {
        const auto completion = executeComputeWrite(task);
        enqueueTaskEvent(task.entry, TaskEventKind::WriteFinish, completion);
        enqueueTaskEvent(task.entry, TaskEventKind::TerminalCompletion,
                         completion);
        task.terminalIssued = true;
    }
}

void
DetailedCuteBackend::advanceTaskSlots()
{
    advanceTaskSlot(amlTask);
    advanceTaskSlot(bmlTask);
    advanceTaskSlot(cmlTask);
    advanceComputeTask();
}

void
DetailedCuteBackend::issueOldestReady()
{
    for (auto slot = issueWindow.begin(); slot != issueWindow.end(); ++slot) {
        const auto &entry = slot->entry;
        if (slot->issued || !issuePathReady(entry) ||
            scoreboard.blockReason(entry) !=
                DetailedCuteScoreboard::BlockReason::None) {
            continue;
        }
        const bool blocked = std::any_of(issueWindow.begin(), slot,
            [&](const IssueSlot &older) {
                if (older.completed) {
                    return false;
                }
                if (entry.isRelease) {
                    return older.entry.isStore;
                }
                return (!older.issued || older.entry.isStore) &&
                       DetailedCuteScoreboard::conflicts(older.entry, entry);
            });
        if (!blocked) {
            slot->issued = true;
            scoreboard.onIssue(entry);
            dispatchTask(entry);
            break;
        }
    }
}

void
DetailedCuteBackend::step()
{
    ++backendStep;
    matrixRegResource.advanceCycle();
    if (useTimingMemory()) {
        issueLocalMmuTimingRequest();
    }
    serviceLocalMmuResponses();
    serviceLsuMatrixRegWriteChunks();
    issueOldestReady();
    advanceTaskSlots();
    processTaskEvents();

    // One entry can retire and return its slot to the FIFO in the same cycle.
    if (!issueWindow.empty() && issueWindow.front().completed) {
        issueWindow.pop_front();
    }
    if (!fifo.empty() && issueWindow.size() < IssueWindowDepth) {
        issueWindow.push_back({std::move(fifo.front())});
        fifo.pop_front();
    }
}

CuteCompletion
DetailedCuteBackend::popCompletion()
{
    assert(!completions.empty());
    const auto completion = completions.front();
    completions.pop_front();
    return completion;
}

DetailedCuteBackend::DetailedCuteBackend(
    size_t fifo_depth, size_t ab_reg_count, size_t c_reg_count,
    statistics::Group *stats_parent)
    : DetailedCuteBackend(
          fifo_depth, ab_reg_count, c_reg_count, TimingConfig(),
          stats_parent)
{
}

DetailedCuteBackend::DetailedCuteBackend(
    size_t fifo_depth, size_t ab_reg_count, size_t c_reg_count,
    TimingConfig timing_config, statistics::Group *stats_parent)
    : fifoDepth(fifo_depth),
      regFile(ab_reg_count, c_reg_count),
      scoreboard(ab_reg_count, c_reg_count),
      timingConfig(timing_config),
      localMmu(LocalMmuModel::Config{
          timing_config.localMmuMaxOutstanding}),
      matrixL2FillTable(MatrixL2FillTable::Config{
          timing_config.matrixL2FillTableEntries,
          timing_config.matrixL2FillBankFifoDepth}),
      cutePhaseStats(stats_parent)
{
}

bool
DetailedCuteBackend::canAccept(const CuteRequest &)
    const
{
    return fifoDepth == 0 || fifo.size() < fifoDepth;
}

void
DetailedCuteBackend::submit(const CuteRequest &req)
{
    assert(canAccept(req));
    if (validateMatrixRequest(req, regFile.regCount(MatrixBankKind::A),
                              regFile.regCount(MatrixBankKind::C)) !=
        MatrixRequestError::None) {
        auto result = makeCompletion(req.seq, req.kind,
                                     CuteCompletionStatus::Unsupported);
        result.tid = req.tid;
        completions.push_back(result);
        return;
    }
    fifo.push_back(decodeCuteRequest(req));
}

DetailedCuteBackend::MicroTaskKind
DetailedCuteBackend::microTaskKindForEntry(const DecodedFifoEntry &entry) const
{
    if (entry.isLoad) {
        if (entry.request.lsu.isAcc) {
            return MicroTaskKind::CML;
        }
        return entry.request.lsu.isB ? MicroTaskKind::BML :
                                       MicroTaskKind::AML;
    }

    if (entry.isStore) {
        return MicroTaskKind::CML;
    }

    if (entry.isMma) {
        return MicroTaskKind::Compute;
    }

    if (entry.isZero) {
        return destBank(entry) == MatrixBankKind::C ? MicroTaskKind::CML :
                                                      MicroTaskKind::AML;
    }

    return MicroTaskKind::Release;
}

bool
DetailedCuteBackend::issuePathReady(const DecodedFifoEntry &entry) const
{
    switch (microTaskKindForEntry(entry)) {
      case MicroTaskKind::AML:
        return !amlTask.has_value();
      case MicroTaskKind::BML:
        return !bmlTask.has_value();
      case MicroTaskKind::CML:
        return !cmlTask.has_value();
      case MicroTaskKind::Compute:
        return !computeTask;
      case MicroTaskKind::Release:
        return true;
      case MicroTaskKind::Count:
        return false;
    }
    return false;
}

void
DetailedCuteBackend::dispatchTask(const DecodedFifoEntry &entry)
{
    const auto kind = microTaskKindForEntry(entry);
    TaskSlot task;
    task.entry = entry;
    if (entry.isZero) {
        const unsigned bytes_per_beat =
            MatrixRegResource::NumBanks * MatrixRegResource::EntryBytes;
        task.zeroCyclesRemaining = destBank(entry) == MatrixBankKind::C ?
            timingConfig.matrixCZeroLoadLatencyCycles :
            MatrixRegisterRows * TileRowBytes / bytes_per_beat;
    }

    switch (kind) {
      case MicroTaskKind::AML:
        amlTask = task;
        break;
      case MicroTaskKind::BML:
        bmlTask = task;
        break;
      case MicroTaskKind::CML:
        cmlTask = task;
        break;
      case MicroTaskKind::Compute: {
        auto &compute = computeTask.emplace();
        compute.entry = entry;
        compute.bufferedCompletion = makeCompletion(
            entry.request.seq, CuteRequestKind::Mma,
            CuteCompletionStatus::Success);
        // Each 8 x 8 PE group consumes 32 INT8 values per dot product.
        const auto &mma = entry.request.mma;
        compute.inputsRemaining =
            (mma.mtilem / 8) * (mma.mtilen / 8) * (mma.mtilek / 32);
        calculateMma(compute);
        break;
      }
      case MicroTaskKind::Release:
        enqueueTaskEvent(entry, TaskEventKind::TerminalCompletion,
                         execRelease(entry.request.seq, entry.request.release));
        break;
      case MicroTaskKind::Count:
        assert(false && "dispatchTask called with unexpected compute/count task");
    }
}

} // namespace matrix
} // namespace gem5
