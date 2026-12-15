#include "cpu/pred/btb/folded_hist.hh"
// #include "debug/MGSC.hh"

#include "base/logging.hh"

namespace gem5
{

namespace branch_prediction
{

namespace btb_pred
{

uint64_t
FoldedHistBase::fold(const boost::dynamic_bitset<> &ghr) const
{
    // Create ideal folded history from GHR
    uint64_t folded = 0;

    // Create mask for foldedLen bits
    const uint64_t foldedMask = ((1ULL << foldedLen) - 1);

    // Process in chunks of foldedLen bits
    for (size_t startBit = 0; startBit < histLen; startBit += foldedLen) {
        uint64_t chunk = 0;
        size_t chunkSize = std::min(foldedLen, histLen - startBit);

        // Extract chunk from bitset
        for (size_t i = 0; i < chunkSize; i++) {
            chunk |= (uint64_t(ghr[startBit + i]) << lane(startBit + i));
        }

        // XOR this chunk into the ideal folded history
        folded ^= chunk;
    }

    folded &= foldedMask;

    return folded;
}

/**
 * Recover folded history from another instance.
 * Used during branch misprediction recovery.
 */
void
FoldedHistBase::recover(const FoldedHistBase &other)
{
    // Verify both histories have same configuration
    assert(foldedLen == other.foldedLen);
    assert(maxShamt == other.maxShamt);
    assert(histLen == other.histLen);
    assert(twisted == other.twisted);
    // Copy the folded history
    _folded = other._folded;
}

void
FoldedHistBase::recover(FoldedHistSnapshot snapshot)
{
    const auto folded = snapshot.get();
    assert((folded >> foldedLen) == 0);
    _folded = folded;
}

/**
 * Verify that folded history matches with what would be computed from GHR.
 *
 * History folding XORs foldedLen-sized chunks:
 * folded = [foldedLen-1:0] ^ [2*foldedLen-1:foldedLen] ^ [3*foldedLen-1:2*foldedLen] ^ ...
 * This method can be commonly used for checking both GHR and PHR.
 */
void
FoldedHistBase::check(const boost::dynamic_bitset<> &historyBitVec) const
{
    // Verify our folded history matches ideal
    auto expected = fold(historyBitVec);
    if (_folded != expected) {
        std::string hist_str;
        boost::to_string(historyBitVec, hist_str);
        warn(
            "FoldedHist check failed: foldedLen=%d, histLen=%d, \
            expected=0x%lx, actual=0x%lx, history=%s\n",
            foldedLen, histLen, expected, _folded, hist_str.c_str());
    }
    assert(_folded == expected);
}

/**
 * Update the folded history with a new branch outcome for direction histories.
 * This implementation is used for Global, Global Backward, and Local histories.
 *
 * Example:
 * If we have:
 *   histLen = 8 (original history length)
 *   foldedLen = 4 (compressed history length)
 *   maxShamt = 2 (maximum shift amount)
 *
 * Case 1: foldedLen >= histLen (e.g., histLen=4, foldedLen=8)
 * - Simply shift and set new bit
 *
 * Case 2: foldedLen < histLen (e.g., histLen=8, foldedLen=4)
 * - XOR the highest bits that would be lost in shift
 * - Then shift and set new bit
 */
void
DirectionFoldedHist::update(const boost::dynamic_bitset<> &ghr, int shamt, bool taken, Addr pc, Addr target)
{
    assert(shamt >= 0);
    // Create mask for folded length
    const uint64_t foldedMask = ((1ULL << foldedLen) - 1);

    uint64_t temp = _folded;

    // Case 1: shamt >= history length, calculate completely new folded
    if (shamt >= histLen) {
        temp = taken ? 0b1 : 0b0;  // last bit is 1/0 (T/NT), all others are 0
    }
    // Case 2: When folded length >= history length
    else if (foldedLen >= histLen) {
        // Simple shift and set case
        temp <<= shamt;
        // Clear any bits beyond histLen
        temp &= ((1ULL << histLen) - 1);
        // Set the newest bit based on branch outcome
        if (taken) {
            temp |= 1;
        }
    }
    // Case 3: When folded length < history length
    else {
        assert(shamt <= maxShamt);
        // Step 1: Handle the bits that would be lost in shift
        for (int i = 0; i < shamt; i++) {
            // XOR the highest bits from GHR with corresponding positions in folded history
            temp ^= (ghr[posHighestBitsInGhr[i]] << posHighestBitsInOldFoldedHist[i]);
        }

        if (shamt > foldedLen) {
            // A shift wider than the folded history can wrap the retained
            // bits more than once. Rotate by the effective shift instead of
            // using the single-wrap fast path below.
            const auto rotate = shamt % foldedLen;
            if (rotate != 0) {
                temp = ((temp << rotate) |
                        (temp >> (foldedLen - rotate))) & foldedMask;
            }
        } else {
            // Step 2: Perform the shift
            temp <<= shamt;

            // Step 3: Copy the XORed bits back to lower positions
            for (int i = 0; i < shamt; i++) {
                uint64_t highBit = (temp >> (foldedLen + i)) & 1;
                temp |= (highBit << i);
            }
        }

        // Step 4: Add new branch outcome
        if (taken) {
            temp ^= 1;
        }

        // Step 5: Mask to folded length
        temp &= foldedMask;
    }
    _folded = temp;
}

void
ImliFoldedHist::update(const boost::dynamic_bitset<> &ghr, int shamt, bool taken, Addr pc, Addr target)
{
    // IMLI requires folded length >= history length
    assert(foldedLen >= histLen);
    const uint64_t foldedMask = ((1ULL << foldedLen) - 1);
    uint64_t temp = _folded;

    // For IMLI, we treat "taken" as a backward-taken event (i.e., loop continues).
    // Update rule (CBP-like):
    // - backward taken: counter++
    // - otherwise: counter = 0 (loop exits or no backward-taken event)
    if (taken) {
        const uint64_t max = ((1ULL << histLen) - 1);
        if (temp < max) {
            temp++;
        }
    } else {
        temp = 0;
    }
    _folded = temp & foldedMask;
    // DPRINTF(MGSC, "IMLI FoldedHist update: shamt %d, taken %d, folded %ld\n", shamt, taken, _folded);
}

/**
 * Update path history with branch target information.
 * Only updates on taken branches.
 * Uses path hashing instead of branch direction.
 */
void
PathFoldedHist::update(const boost::dynamic_bitset<> &ghr, int shamt, bool taken, Addr pc, Addr target)
{
    if (taken) {
        // Calculate path hash
        uint64_t hash = pathHash(pc, target);

        const uint64_t foldedMask = ((1ULL << foldedLen) - 1);
        uint64_t temp = _folded;

        assert(shamt <= foldedLen);
        assert(shamt <= histLen);

        // Case 1: When folded length >= history length
        if (foldedLen >= histLen) {
            // Simple shift and set case
            temp <<= shamt;
            temp ^= hash;
            // Clear any bits beyond histLen
            temp &= ((1ULL << histLen) - 1);
        }
        // Case 2: When folded length < history length
        else {
            assert(shamt <= maxShamt);
            // Step 1: Handle the bits that would be lost in shift
            for (int i = 0; i < shamt; i++) {
                // XOR the highest bits from GHR with corresponding positions in folded history
                temp ^= (ghr[posHighestBitsInGhr[i]] << posHighestBitsInOldFoldedHist[i]);
            }

            // Step 2: Perform the shift
            temp <<= shamt;

            // Step 3: Copy the XORed bits back to lower positions
            for (int i = 0; i < shamt; i++) {
                uint64_t highBit = (temp >> (foldedLen + i)) & 1;
                temp |= (highBit << (twisted ? (i ^ 1) : i));
            }

            // Step 4: Add new branch outcome
            uint64_t effectiveHash = hash;
            if (histLen < pathHashLength) {
                const uint64_t mask = (1ULL << histLen) - 1;
                effectiveHash &= mask;
            }
            if (twisted) {
                assert(shamt == 2);
                // Match the wrap permutation for every odd hash chunk.
                const uint64_t even = 0x5555555555555555ULL;
                bool swap = false;
                while (effectiveHash) {
                    const uint64_t chunk = effectiveHash & foldedMask;
                    temp ^= swap ? ((chunk & even) << 1) |
                                   ((chunk >> 1) & even) : chunk;
                    effectiveHash >>= foldedLen;
                    swap = !swap;
                }
            } else {
                temp ^= foldHash(effectiveHash, foldedLen);
            }

            // Mask to folded length
            temp &= foldedMask;
        }
        _folded = temp;
    }
}

TageFoldedHist::TageFoldedHist()
    : historyType(HistoryType::PATH),
      directionHist(1, 1, 1),
      pathHist(1, 1, 1)
{
}

TageFoldedHist::TageFoldedHist(int histLen, int foldedLen,
                               int maxShamt,
                               HistoryType historyType, bool twist)
    : historyType(historyType),
      directionHist(histLen, foldedLen, maxShamt),
      pathHist(histLen, foldedLen, maxShamt, twist)
{
    if (historyType != HistoryType::GLOBAL &&
        historyType != HistoryType::PATH) {
        panic("TageFoldedHist only supports GLOBAL and PATH, got %d",
            static_cast<int>(historyType));
    }
}

uint64_t
TageFoldedHist::get() const
{
    return isPathBased() ? pathHist.get() : directionHist.get();
}

boost::dynamic_bitset<>
TageFoldedHist::getAsBitset() const
{
    return isPathBased() ? pathHist.getAsBitset() :
        directionHist.getAsBitset();
}

void
TageFoldedHist::update(const boost::dynamic_bitset<> &history, int shamt,
                       bool taken, Addr pc, Addr target)
{
    if (isPathBased()) {
        pathHist.update(history, shamt, taken, pc, target);
    } else {
        directionHist.update(history, shamt, taken, pc, target);
    }
}

void
TageFoldedHist::recover(FoldedHistSnapshot snapshot)
{
    if (isPathBased()) {
        pathHist.recover(snapshot);
    } else {
        directionHist.recover(snapshot);
    }
}

void
TageFoldedHist::check(const boost::dynamic_bitset<> &history) const
{
    if (isPathBased()) {
        pathHist.check(history);
    } else {
        directionHist.check(history);
    }
}

}  // namespace btb_pred

}  // namespace branch_prediction

}  // namespace gem5
