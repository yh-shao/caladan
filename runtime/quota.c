#include <stdint.h>

#include "defs.h"

/* Both directions share the conservative PM9A3 write limits per device. */
#define SHAOFS_PM9A3_WRITE_IOPS 368000ULL
#define SHAOFS_PM9A3_WRITE_BW   (1437ULL * 1024 * 1024)

bool cfg_storage_app_quota_enabled;
uint64_t cfg_storage_app_quota_mode = STORAGE_APP_QUOTA_MODE_ELASTIC;
uint64_t cfg_storage_app_quota_refill_us = QUOTA_DEFAULT_REFILL_US;
/* cfg.c accepts only positive rates, so zero means use device capacity. */
uint64_t cfg_storage_app_quota_iops;
uint64_t cfg_storage_app_quota_bytes;

static int64_t rate_to_epoch(uint64_t rate, uint64_t refill_us)
{
    __uint128_t tokens = ((__uint128_t)rate * refill_us + ONE_SECOND - 1) /
                         ONE_SECOND;
    return tokens > INT64_MAX ? INT64_MAX : (int64_t)tokens;
}

/* ioqueues_init zeroes runtime_info. SPDK attaches before registration with
 * the IOKernel, so the control block can be initialized once, without locks. */
void storage_app_quota_update_storage_capacity(unsigned int dev_count)
{
    struct uproc_quota_control *control = &runtime_info->uproc_quota;
    uint64_t hardware_iops = SHAOFS_PM9A3_WRITE_IOPS * dev_count;
    uint64_t hardware_bytes = SHAOFS_PM9A3_WRITE_BW * dev_count;
    uint64_t iops = cfg_storage_app_quota_iops ?: hardware_iops;
    uint64_t bytes = cfg_storage_app_quota_bytes ?: hardware_bytes;

    control->refill_us = cfg_storage_app_quota_refill_us;
    control->hardware_iops_cap = rate_to_epoch(hardware_iops, control->refill_us);
    control->hardware_bytes_cap = rate_to_epoch(hardware_bytes, control->refill_us);
    control->configured_iops_cap = cfg_storage_app_quota_iops ?
        rate_to_epoch(iops, control->refill_us) : control->hardware_iops_cap;
    control->configured_bytes_cap = cfg_storage_app_quota_bytes ?
        rate_to_epoch(bytes, control->refill_us) : control->hardware_bytes_cap;
    atomic64_write(&control->mode, cfg_storage_app_quota_mode);
    atomic64_write(&control->enabled, cfg_storage_app_quota_enabled);
    spin_lock_init(&control->global_pool.lock);
    for (unsigned int i = 0; i < SHAOFS_APP_QUOTA_MAX_PROCS; i++)
        spin_lock_init(&control->slots[i].lock);

    log_info("storage app quota capacity: devs=%u hardware_iops=%lu "
             "hardware_bytes=%lu app_quota_iops=%lu%s app_quota_bytes=%lu%s",
             dev_count, hardware_iops, hardware_bytes,
             iops, cfg_storage_app_quota_iops ? " explicit" : " default",
             bytes, cfg_storage_app_quota_bytes ? " explicit" : " default");
}
