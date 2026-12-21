#ifndef KUMACOIN_CHAINLOCKTIMING_H
#define KUMACOIN_CHAINLOCKTIMING_H

#include "util.h"
#include <chrono>

// Declare before the lock guards so the log is written after their release.
class ChainLockTiming
{
public:
    explicit ChainLockTiming(const char* operation, const char* detail = "-") :
        operation(operation), detail(detail), started(Clock::now()), acquired(false),
        totalWait(0), totalHold(0), longestHold(0), secondaryWait(0) {}

    void acquiredChain()
    {
        locked = Clock::now();
        totalWait += millis(locked - started);
        acquired = true;
    }

    void acquiredSecondary()
    {
        secondaryWait += millis(Clock::now() - locked);
    }

    void releasedChain()
    {
        if(!acquired)
            return;
        const int64 hold = millis(Clock::now() - locked);
        totalHold += hold;
        if(hold > longestHold)
            longestHold = hold;
        acquired = false;
    }

    void waitingForChain()
    {
        started = Clock::now();
    }

    ~ChainLockTiming()
    {
        if (!fLogPerformance)
            return;
        releasedChain();
        if(totalWait >= 100 || totalHold >= 100)
            printf("sync-chain-lock operation=%s detail=%s wait_ms=%"PRId64" hold_ms=%"PRId64" max_hold_ms=%"PRId64" secondary_wait_ms=%"PRId64"\n",
                   operation, detail, totalWait, totalHold, longestHold, secondaryWait);
    }

private:
    typedef std::chrono::steady_clock Clock;
    static int64 millis(Clock::duration duration)
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(duration).count();
    }
    const char* operation;
    const char* detail;
    Clock::time_point started;
    Clock::time_point locked;
    bool acquired;
    int64 totalWait;
    int64 totalHold;
    int64 longestHold;
    int64 secondaryWait;
};

#endif
