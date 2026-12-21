#ifndef KUMACOIN_STAKEWORKTIMING_H
#define KUMACOIN_STAKEWORKTIMING_H

#include "util.h"
#include <chrono>

struct StakeWorkTiming
{
    typedef std::chrono::steady_clock Clock;
    const Clock::time_point started = Clock::now();
    int64 balance = 0, selection = 0, snapshot = 0, db = 0, header = 0;
    int64 modifier = 0, kernel = 0, lockWait = 0, recheck = 0, finalize = 0;
    int64 modifierResolve = 0;
    uint64 modifierLookups = 0, modifierHits = 0;
    uint64 walletTxs = 0, selected = 0, candidates = 0, kernelTrials = 0, rechecked = 0;
    uint64 staleCoins = 0, missingIndexes = 0, unreadableHeaders = 0;
    uint64 immatureCoins = 0, missingModifiers = 0, kernelCandidates = 0, kernelHits = 0;
    int64 maxKernel = 0;
    int64 combineFilter = 0, combineSort = 0, combineAdd = 0;
    uint64 combineEligible = 0, combineAdded = 0;
    bool combineAttempted = false;
    uint64 combineSameScript = 0, combineOtherScript = 0;
    uint64 combineTooYoung = 0, combineOldEnough = 0, combineAboveLimit = 0;
    int64 combineOldestSeconds = 0, combineThreshold = 0;
    const char *combinePolicy = nullptr;
    const char *result = "no-stake";

    static int64 micros(Clock::time_point from)
    {
        return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - from).count();
    }

    struct Phase
    {
        explicit Phase(int64 &elapsed) : elapsed(elapsed), started(Clock::now()) {}
        ~Phase() { elapsed += micros(started); }
        int64 &elapsed;
        Clock::time_point started;
    };

    template<typename Function>
    static auto measure(int64 &elapsed, Function fn) -> decltype(fn())
    {
        Phase phase(elapsed);
        return fn();
    }

    void finishKernelSearch(Clock::time_point from)
    {
        const int64 elapsed = micros(from);
        kernel += elapsed;
        if (elapsed > maxKernel)
            maxKernel = elapsed;
    }

    ~StakeWorkTiming()
    {
        if (!fLogPerformance)
            return;
        const int64 total = micros(started);
        if(total < 100000 && result[0] != 's' && !combinePolicy)
            return;
        const int64 other = total - balance - selection - snapshot - db - header -
                            modifier - kernel - lockWait - recheck - finalize -
                            combineFilter - combineSort - combineAdd;
        const double hitRate = modifierLookups ? 100.0 * modifierHits / modifierLookups : 0.0;
        printf("pos-candidate result=%s wallet_txs=%"PRIu64" selected=%"PRIu64" candidates=%"PRIu64" kernel_trials=%"PRIu64" rechecked=%"PRIu64" total_ms=%"PRId64" balance_ms=%"PRId64" select_ms=%"PRId64" snapshot_ms=%"PRId64" tx_index_ms=%"PRId64" block_header_ms=%"PRId64" modifier_ms=%"PRId64" modifier_lookups=%"PRIu64" modifier_hits=%"PRIu64" modifier_hit_pct=%.1f modifier_resolve_ms=%"PRId64" kernel_ms=%"PRId64" lock_wait_ms=%"PRId64" recheck_ms=%"PRId64" finalize_ms=%"PRId64" other_ms=%"PRId64"\n",
               result, walletTxs, selected, candidates, kernelTrials, rechecked,
               total / 1000, balance / 1000, selection / 1000, snapshot / 1000, db / 1000,
               header / 1000, modifier / 1000, modifierLookups, modifierHits, hitRate,
               modifierResolve / 1000, kernel / 1000, lockWait / 1000,
               recheck / 1000, finalize / 1000, other / 1000);
        printf("pos-search stale_coins=%"PRIu64" missing_tx_index=%"PRIu64
               " unreadable_headers=%"PRIu64" immature_coins=%"PRIu64
               " missing_modifiers=%"PRIu64" kernel_candidates=%"PRIu64
               " kernel_hits=%"PRIu64" max_kernel_us=%"PRId64"\n",
               staleCoins, missingIndexes, unreadableHeaders, immatureCoins,
               missingModifiers, kernelCandidates, kernelHits, maxKernel);
        if (combineAttempted)
            printf("pos-combine eligible=%"PRIu64" added=%"PRIu64
                   " filter_us=%"PRId64" sort_us=%"PRId64" add_us=%"PRId64"\n",
                   combineEligible, combineAdded, combineFilter, combineSort, combineAdd);
        if (combinePolicy)
            printf("pos-combine-check mode=%s result=%s threshold_units=%"PRId64
                   " same_script=%"PRIu64" other_script=%"PRIu64
                   " too_young=%"PRIu64" old_enough=%"PRIu64" above_limit=%"PRIu64
                   " oldest_same_script_seconds=%"PRId64"\n",
                   combinePolicy, result, combineThreshold, combineSameScript, combineOtherScript,
                   combineTooYoung, combineOldEnough, combineAboveLimit, combineOldestSeconds);
    }
};

#endif
