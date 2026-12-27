#include <math.h>
#include <stdint.h>

#include <base/time.h>
#include "defs.h"

#define DEFAULT_RATIO     0.001
#define GLOBALPOOL_RATIO  0.2
#define ALPHA             0.4
#define R1                0.6
#define R2                0.85
#define G_MAX             1.0
#define G_MIN            -0.5
#define THETA             0.2

struct quota_slot_ref {
    struct uproc_quota_slot *slot;
    uint64_t slot_gen;
};

/* Per-dimension totals for this refill only. */
struct quota_budget {
    int64_t remaining;
    double allocable;
    double lc_target, be_target;
    double lc_scale, be_scale;
};

static double quota_gamma(double ratio)
{
    if (ratio > R2) {
        double x = fmin(1.0, (ratio - R2) / (1.0 - R2));
        return G_MAX * x * x;
    }
    if (ratio < R1) {
        double x = fmin(1.0, (R1 - ratio) / R1);
        return G_MIN * x * x;
    }
    return 0.0;
}

static void collect_target(struct quota_budget *budget, QuotaDim *dim,
                           bool lc, bool waiting)
{
    double demand = dim->last_demand;
    if (waiting)
        demand = fmax(demand, dim->quota);

    if (!dim->init) {
        dim->ewma = demand > 0 ? demand : budget->allocable * DEFAULT_RATIO;
        dim->target = fmax(dim->ewma, budget->allocable * DEFAULT_RATIO);
        dim->init = 1;
    } else {
        dim->ewma = (1.0 - ALPHA) * demand + ALPHA * dim->ewma;
        dim->target = dim->quota > 0 ?
            dim->ewma * (1.0 + quota_gamma(dim->ewma / dim->quota)) :
            fmax(dim->ewma, budget->allocable * DEFAULT_RATIO);
        dim->target = fmax(1.0, dim->target);
    }

    if (lc)
        budget->lc_target += dim->target;
    else
        budget->be_target += dim->target;
}

/* Compute each group's proportional scale once, outside the slot loop. */
static void scale_groups(struct quota_budget *budget)
{
    double lc = budget->lc_target, be = budget->be_target;
    double capacity = budget->allocable;

    budget->lc_scale = budget->be_scale = 1.0;
    if (lc + be <= capacity)
        return;

    double lc_grant = fmin(lc, capacity - fmin(be, capacity * THETA));
    if (lc > 0)
        budget->lc_scale = lc_grant / lc;
    if (be > 0)
        budget->be_scale = fmin(be, capacity - lc_grant) / be;
}

static int64_t elastic_grant(struct quota_budget *budget, double target, bool lc)
{
    double grant = ceil(target * (lc ? budget->lc_scale : budget->be_scale));
    /* Rounding many small grants up must not create extra tokens. */
    int64_t tokens = grant >= budget->remaining ? budget->remaining : (int64_t)grant;
    budget->remaining -= tokens;
    return tokens;
}

static void refill_dim(QuotaDim *dim, int64_t grant, bool waiting, uint64_t epoch)
{
    dim->quota = grant;
    if (waiting && dim->bucket > INT64_MAX - grant)
        dim->bucket = INT64_MAX;
    else
        dim->bucket = waiting ? dim->bucket + grant : grant;
    __atomic_store_n(&dim->epoch, epoch, __ATOMIC_RELEASE);
}

static void refill_slot(struct uproc_quota_slot *slot, int64_t iops,
                        int64_t bytes, uint64_t epoch)
{
    bool waiting = atomic64_read(&slot->waiting_count) > 0;
    refill_dim(&slot->bytes, bytes, waiting, epoch);
    /* A single acquire of iops.epoch invalidates both local balances. */
    refill_dim(&slot->iops, iops, waiting, epoch);
}

static void quota_refill_runtime(struct uproc_quota_control *control)
{
    struct quota_slot_ref refs[SHAOFS_APP_QUOTA_MAX_PROCS];
    size_t nr = 0;
    bool elastic = atomic64_read(&control->mode) == STORAGE_APP_QUOTA_MODE_ELASTIC;
    uint64_t epoch = ++control->epoch;
    struct quota_budget iops = { .remaining = control->configured_iops_cap };
    struct quota_budget bytes = { .remaining = control->configured_bytes_cap };

    if (elastic) {
        iops.allocable = iops.remaining * (1.0 - GLOBALPOOL_RATIO);
        bytes.allocable = bytes.remaining * (1.0 - GLOBALPOOL_RATIO);
    }

    for (unsigned int i = 0; i < SHAOFS_APP_QUOTA_MAX_PROCS; i++) {
        struct uproc_quota_slot *slot = &control->slots[i];
        if (atomic64_read(&slot->state) != UPROC_QUOTA_SLOT_ACTIVE)
            continue;

        spin_lock(&slot->lock);
        if (atomic64_read(&slot->state) != UPROC_QUOTA_SLOT_ACTIVE) {
            spin_unlock(&slot->lock);
            continue;
        }

        bool waiting = atomic64_read(&slot->waiting_count) > 0;
        slot->iops.last_demand = __atomic_exchange_n(&slot->iops.demand, 0, __ATOMIC_RELAXED);
        slot->bytes.last_demand = __atomic_exchange_n(&slot->bytes.demand, 0, __ATOMIC_RELAXED);
        if (!waiting && !slot->iops.last_demand && !slot->bytes.last_demand) {
            /* Invalidate shared and per-core leftovers once on becoming idle. */
            if (slot->last_active_epoch == epoch - 1)
                refill_slot(slot, 0, 0, epoch);
        } else {
            slot->last_active_epoch = epoch;
            if (elastic) {
                bool lc = slot->priority == SCHED_PRIO_LC;
                collect_target(&iops, &slot->iops, lc, waiting);
                collect_target(&bytes, &slot->bytes, lc, waiting);
                refs[nr++] = (struct quota_slot_ref){slot, slot->slot_gen};
            } else {
                refill_slot(slot, iops.remaining, bytes.remaining, epoch);
            }
        }
        spin_unlock(&slot->lock);
    }

    if (elastic) {
        scale_groups(&iops);
        scale_groups(&bytes);
        for (size_t i = 0; i < nr; i++) {
            /* Rotate who gets the last indivisible token at very low caps. */
            struct quota_slot_ref ref = refs[(epoch + i) % nr];
            struct uproc_quota_slot *slot = ref.slot;

            spin_lock(&slot->lock);
            if (atomic64_read(&slot->state) == UPROC_QUOTA_SLOT_ACTIVE &&
                slot->slot_gen == ref.slot_gen) {
                bool lc = slot->priority == SCHED_PRIO_LC;
                refill_slot(slot, elastic_grant(&iops, slot->iops.target, lc),
                            elastic_grant(&bytes, slot->bytes.target, lc), epoch);
            }
            spin_unlock(&slot->lock);
        }

        GlobalQuotaPool *pool = &control->global_pool;
        spin_lock(&pool->lock);
        pool->iops = nr ? iops.remaining : 0;
        pool->bytes = nr ? bytes.remaining : 0;
        spin_unlock(&pool->lock);
    }
    atomic64_inc(&control->wake_epoch);
}

void quota_refill_if_due(struct uproc_quota_control *control)
{
    uint64_t now = microtime();
    if (control->last_refill_us &&
        now - control->last_refill_us < control->refill_us)
        return;
    control->last_refill_us = now;
    quota_refill_runtime(control);
}
