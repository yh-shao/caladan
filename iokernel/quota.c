#include <base/log.h>
#include "defs.h"
#include <iokernel/quota.h>
#include <math.h>

static GlobalQuotaPool* global_pool;

static inline double quota_runtime_hardware_cap(QuotaInfo* Quota, int type)
{
    int64_t cap = type == 0 ? Quota->hardware_iops_cap : Quota->hardware_bytes_cap;
    if (cap < 1)
        cap = (int64_t)((type == 0 ? HARDWARE_IOPS : HARDWARE_BW) * REFILL_TIME);
    return (double)cap;
}

static inline double quota_runtime_allocable_cap(QuotaInfo* Quota, int type)
{
    return quota_runtime_hardware_cap(Quota, type) * (1.0 - GLOBALPOOL_RATIO);
}

void initGlobalQuotaPool(GlobalQuotaPool* gp)
{
    spin_lock_init(&gp->l);
    gp->iops  = HARDWARE_IOPS * REFILL_TIME;
    gp->bytes = HARDWARE_BW   * REFILL_TIME;

    global_pool = gp;
}

static double my_gamma(double R)   // 计算动态扩缩容系数 Gamma
{
    if (R > R2)       // 激进扩容: G_max * ((R - R2)/(1 - R2))^2
    {
        double x = (R - R2) / (1.0 - R2);
        if (x > 1.0) x = 1.0;
        return G_MAX * x * x;
    }
    else if (R < R1)  // 缓慢缩容: G_min * ((R1 - R)/R1)^2
    {
        double x = (R1 - R) / R1;
        if (x > 1.0) x = 1.0;
        return G_MIN * x * x;
    }
        
    return 0.0;       // 稳定区
}

double calc_target(int type, QuotaInfo* Quota, double MaxAvailable)  // 计算 task 在下一周期的理想配额，type 为 0 表示 IOPS, 1 表示 Byte
{
    QuotaDim* q         = (type == 0) ? &Quota->iops         : &Quota->bytes;
    int64_t demand;

    if (q->init == 0) 
    {
        demand = __atomic_exchange_n(&q->demand, 0, __ATOMIC_SEQ_CST);
        __atomic_store_n(&q->last_demand, demand, __ATOMIC_RELAXED);
        q->ewma = demand > 0 ? demand : MaxAvailable * DEFAULT_RATIO;
        q->target = MAX(q->ewma, MaxAvailable * DEFAULT_RATIO);
        q->init = 1;
    }
    else
    {
        int64_t oldQuota = __atomic_load_n(&q->quota, __ATOMIC_RELAXED);        // 上轮分配的 quota 值
        demand = __atomic_exchange_n(&q->demand, 0, __ATOMIC_SEQ_CST);  // 原子读取并清零
        __atomic_store_n(&q->last_demand, demand, __ATOMIC_RELAXED);
        q->ewma = (1.0 - ALPHA) * demand + ALPHA * q->ewma;                     // EWMA 更新
        if (oldQuota <= 0) 
            q->target = MAX(q->ewma, MaxAvailable * DEFAULT_RATIO); // 或者 MAX(ewma, 1)
        else 
        {
            double R = q->ewma / oldQuota;
            q->target = q->ewma * (1.0 + my_gamma(R));
        }
    }

    return q->target;
}

static void quota_assign_dim(QuotaDim* q, int64_t assign)
{
    if (assign < 1) assign = 1;
    __atomic_store_n(&q->bucket, assign, __ATOMIC_RELEASE);
    __atomic_store_n(&q->quota, assign, __ATOMIC_RELEASE);
    __atomic_add_fetch(&q->epoch, 1, __ATOMIC_RELEASE);
}

static inline int64_t quota_apply_cap(QuotaInfo* Quota, int type, int64_t assign)
{
    if (atomic64_read(&Quota->mode) != STORAGE_QUOTA_MODE_HARD_CAP) return assign;

    QuotaDim* q = type == 0 ? &Quota->iops : &Quota->bytes;
    int64_t cap = type == 0 ? Quota->iops_cap : Quota->bytes_cap;
    if (cap < 1) cap = 1;
    if (__atomic_load_n(&q->last_demand, __ATOMIC_RELAXED) > 0) return cap;
    return MIN(assign, cap);
}

void refillQuota(void)
{
    // log_info("Refilling Quotas...");
    double total_D_op = 0, D_H_op = 0, D_L_op = 0;
    double total_D_bw = 0, D_H_bw = 0, D_L_bw = 0;
    double total_iops_allocable = 0;
    double total_bytes_allocable = 0;
    double total_iops_hardware = 0;
    double total_bytes_hardware = 0;

    struct proc *p;
    for (int i = 0; i < dp.nr_clients; i++)   // 遍历所有 task
	{
        p = dp.clients[i];
        if (!p->has_storage) continue;
		if (unlikely(!p->runtime_info)) continue;

        QuotaInfo* Quota = &p->runtime_info->Q;
        if (atomic64_read(&Quota->enabled) == 0) continue;
        double allocable_op = quota_runtime_allocable_cap(Quota, 0);
        double allocable_bw = quota_runtime_allocable_cap(Quota, 1);
        total_iops_allocable += allocable_op;
        total_bytes_allocable += allocable_bw;
        total_iops_hardware += quota_runtime_hardware_cap(Quota, 0);
        total_bytes_hardware += quota_runtime_hardware_cap(Quota, 1);

        double res1 = calc_target(0, Quota, allocable_op);
        double res2 = calc_target(1, Quota, allocable_bw);
        if (p->sched_cfg.priority == SCHED_PRIO_LC)
        {
            D_H_op += res1;
            D_H_bw += res2;
        }
        else
        {
            D_L_op += res1;
            D_L_bw += res2;
        }                    
    }
    if (total_iops_allocable < 1) total_iops_allocable = TOTAL_IOPS_ALLOCABLE;
    if (total_bytes_allocable < 1) total_bytes_allocable = TOTAL_BW_ALLOCABLE;
    if (total_iops_hardware < 1) total_iops_hardware = HARDWARE_IOPS * REFILL_TIME;
    if (total_bytes_hardware < 1) total_bytes_hardware = HARDWARE_BW * REFILL_TIME;

    total_D_op = D_H_op + D_L_op;
    double L_op = total_D_op / total_iops_allocable;
    double Q_H_op = 0, Q_L_op = 0;
    if (L_op > 1.0) 
    {
        Q_H_op = MIN(D_H_op, total_iops_allocable - MIN(D_L_op, total_iops_allocable * THETA));
        Q_L_op = MIN(D_L_op, total_iops_allocable - Q_H_op);
    }
    
    total_D_bw = D_H_bw + D_L_bw;
    double L_bw = total_D_bw / total_bytes_allocable;
    double Q_H_bw = 0, Q_L_bw = 0;
    if (L_bw > 1.0) 
    {
        Q_H_bw = MIN(D_H_bw, total_bytes_allocable - MIN(D_L_bw, total_bytes_allocable * THETA));
        Q_L_bw = MIN(D_L_bw, total_bytes_allocable - Q_H_bw);
    }

    double final_sum_op = 0, final_sum_bw = 0;
    for (int i = 0; i < dp.nr_clients; i++)   // 遍历所有 task
	{
        p = dp.clients[i];
        if (!p->has_storage) continue;
		if (unlikely(!p->runtime_info)) continue;
        
        QuotaInfo* Quota = &p->runtime_info->Q;
        if (atomic64_read(&Quota->enabled) == 0) continue;

        double assign_op = 0;
        if (L_op <= 1.0) assign_op = ceil(Quota->iops.target); 
        else 
        {
            if (p->sched_cfg.priority == SCHED_PRIO_LC) assign_op = (D_H_op > 0) ? ceil((Quota->iops.target / D_H_op) * Q_H_op) : 0;
            else                            assign_op = (D_L_op > 0) ? ceil((Quota->iops.target / D_L_op) * Q_L_op) : 0;
        }
        spin_lock(&Quota->lock);
        int64_t capped_assign_op = quota_apply_cap(Quota, 0, (int64_t)assign_op);
        quota_assign_dim(&Quota->iops, capped_assign_op);
        final_sum_op += capped_assign_op;

        double assign_bw = 0;
        if (L_bw <= 1.0) assign_bw = ceil(Quota->bytes.target);
        else 
        {
            if (p->sched_cfg.priority == SCHED_PRIO_LC) assign_bw = (D_H_bw > 0) ? ceil((Quota->bytes.target / D_H_bw) * Q_H_bw) : 0;
            else                            assign_bw = (D_L_bw > 0) ? ceil((Quota->bytes.target / D_L_bw) * Q_L_bw) : 0;
        }
        int64_t capped_assign_bw = quota_apply_cap(Quota, 1, (int64_t)assign_bw);
        quota_assign_dim(&Quota->bytes, capped_assign_bw);
        spin_unlock(&Quota->lock);
        final_sum_bw += capped_assign_bw;

        atomic64_fetch_and_add(&Quota->wake_epoch, 1);
    }

    double g_ops_val = total_iops_hardware - final_sum_op, g_bw_val = total_bytes_hardware - final_sum_bw;
    if (g_ops_val < 0) g_ops_val = 0;
    if (g_bw_val < 0) g_bw_val = 0;

    spin_lock(&global_pool->l);
    __atomic_store_n(&global_pool->iops,  (int64_t)g_ops_val, __ATOMIC_RELAXED);
    __atomic_store_n(&global_pool->bytes, (int64_t)g_bw_val,  __ATOMIC_RELAXED);
    spin_unlock(&global_pool->l);
    if (final_sum_op > 0 || final_sum_bw > 0) log_debug("Refill done: total assigned IOPS quota = %.0f, BW quota = %.0f", final_sum_op, final_sum_bw);
}
