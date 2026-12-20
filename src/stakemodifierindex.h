#ifndef KUMACOIN_STAKEMODIFIERINDEX_H
#define KUMACOIN_STAKEMODIFIERINDEX_H

#include "uint256.h"
#include <map>

class CBlockIndex;

// Scoped to one staking attempt. Call only while holding cs_main.
class StakeModifierIndex
{
public:
    ~StakeModifierIndex();
    bool lookup(const uint256 &source, uint64 &value, int &height, int64 &time);
    uint64 walked = 0, jumps = 0, verified = 0, mismatches = 0;
    int64 verificationMicros = 0;

private:
    struct Span
    {
        int firstHeight;
        const CBlockIndex *nextModifier;
    };
    std::map<int, Span> spans;
    const CBlockIndex *tip = nullptr;
    int64 selectionInterval = 0;
    uint64 lookups = 0;
    uint64 missingSource = 0, mainChainEnd = 0, sideChainEnd = 0;
    uint64 mainChainEndCacheHits = 0;
    bool disabled = false;

    const CBlockIndex *next(const CBlockIndex *from);
};

#endif
