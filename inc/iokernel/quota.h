#pragma once
#include <sys/types.h>
#include <base/lock.h>

#define QUOTA_DEFAULT_REFILL_US 100000ULL
#define VIP_RSV                 0.1  /* LC reserve when BE borrows */

enum storage_app_quota_mode {
    STORAGE_APP_QUOTA_MODE_ELASTIC = 0,
    STORAGE_APP_QUOTA_MODE_HARD_CAP = 1,
};

/* The slot lock protects balances. Demand and epoch are accessed atomically. */
typedef struct {
    int64_t bucket;       // 本 uProc 的共享令牌余额
    int64_t quota;        // 当前周期注入额度
    uint64_t epoch;       // 每次 IOKernel 重填后递增
    int64_t demand;       // 本周期首次申请的需求，包括等待中的请求
    int64_t last_demand;  // IOKernel 上一次观察到的需求

    /* IOKernel 维护的弹性配额状态 */
    double ewma;                // 历史加权平均需求
    double target;              // 下一周期理想配额
    int    init;                // 是否已初始化
} QuotaDim;

typedef struct {
    spinlock_t lock;
    int64_t iops;
    int64_t bytes;
} GlobalQuotaPool;

#define SHAOFS_APP_QUOTA_MAX_PROCS 256

enum uproc_quota_slot_state {
    UPROC_QUOTA_SLOT_FREE = 0,
    UPROC_QUOTA_SLOT_ACTIVE = 1,
    UPROC_QUOTA_SLOT_RETIRING = 2,
};

struct uproc_quota_slot {
    atomic64_t state;
    pid_t pid;
    uint32_t priority;
    uint64_t slot_gen;
    uint64_t last_active_epoch;
    atomic64_t waiting_count;
    spinlock_t lock;
    QuotaDim iops;
    QuotaDim bytes;
};

struct uproc_quota_control {
    atomic64_t enabled;
    atomic64_t mode;
    uint64_t refill_us;
    uint64_t last_refill_us;  /* IOKernel clock */
    uint64_t epoch;
    /* All caps are tokens per refill period. */
    int64_t configured_iops_cap;
    int64_t configured_bytes_cap;
    int64_t hardware_iops_cap;
    int64_t hardware_bytes_cap;
    atomic64_t wake_epoch;
    GlobalQuotaPool global_pool;
    struct uproc_quota_slot slots[SHAOFS_APP_QUOTA_MAX_PROCS];
};
