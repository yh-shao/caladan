/*
 * storage.h - Storage
 */

#pragma once

#include <base/stddef.h>

#define STORAGE_MAX_DEVS 8
#define STORAGE_PCI_ADDRS_MAX 512

extern int storage_write(const void* payload, uint64_t lba, uint32_t lba_count);
extern int storage_write_dev(unsigned int dev_id, const void* payload, uint64_t lba, uint32_t lba_count);
extern int storage_write_obj(const void* obj, size_t siz, uint64_t lba_start, off_t oft);
extern int storage_write_obj_dev(unsigned int dev_id, const void* obj, size_t siz, uint64_t lba_start, off_t oft);
extern int storage_write_obj_no_rmw(const void* obj, size_t siz, uint64_t lba_start, off_t oft);
extern int storage_write_obj_no_rmw_dev(unsigned int dev_id, const void* obj, size_t siz, uint64_t lba_start, off_t oft);

extern int storage_read(void* dest, uint64_t lba, uint32_t lba_count);
extern int storage_read_dev(unsigned int dev_id, void* dest, uint64_t lba, uint32_t lba_count);
extern int storage_read_obj(void* obj, size_t siz, uint64_t lba_start, off_t oft);
extern int storage_read_obj_dev(unsigned int dev_id, void* obj, size_t siz, uint64_t lba_start, off_t oft);
extern int storage_prepare_user_dma(void* buf, size_t len);                            // 提前把 4KB 对齐的用户 buffer 子区间变成 SPDK/NVMe 可 DMA 的内存，底层按覆盖的 2MB 区间注册
extern int storage_read_aligned(void* dest, uint64_t lba, uint32_t lba_count);         // 直接用用户 buffer 作为 spdk_nvme_ns_cmd_read() 的 payload，直接把盘上数据读取到 user buffer 里
extern int storage_read_aligned_dev(unsigned int dev_id, void* dest, uint64_t lba, uint32_t lba_count);
extern int storage_write_user_dma(const void* src, uint64_t lba, uint32_t lba_count);  // 直接把用户 buffer 作为 spdk_nvme_ns_cmd_write() 的 payload，直接把用户 buffer 里的数据写到盘上
extern int storage_write_user_dma_dev(unsigned int dev_id, const void* src, uint64_t lba, uint32_t lba_count);

struct storage_async_req;
typedef void (*storage_async_cb_t)(struct storage_async_req *req, void *arg, int status);

struct storage_async_req {
	void *buf;
	uint64_t lba;
	uint32_t lba_count;
	storage_async_cb_t cb;
	void *cb_arg;
};

extern int storage_async_read(struct storage_async_req *req);
extern int storage_async_write(struct storage_async_req *req);
extern int storage_async_read_dev(unsigned int dev_id, struct storage_async_req *req);
extern int storage_async_write_dev(unsigned int dev_id, struct storage_async_req *req);
extern int storage_async_poll(uint32_t max_completions);
extern int storage_async_poll_dev(unsigned int dev_id, uint32_t max_completions);

struct storage_batch_read {
	void*    dest;
	uint64_t lba;
	uint32_t lba_count;
};
extern int storage_read_aligned_batch(struct storage_batch_read *reqs, unsigned int nr);
extern int storage_read_aligned_batch_dev(unsigned int dev_id, struct storage_batch_read *reqs, unsigned int nr);

bool DMA_read_block(void* buf, uint64_t lba);
bool DMA_write_block(const void* buf, uint64_t lba);
bool DMA_read_block_dev(unsigned int dev_id, void* buf, uint64_t lba);
bool DMA_write_block_dev(unsigned int dev_id, const void* buf, uint64_t lba);

extern int read_blocks_from_disk(uint64_t lba_start, uint32_t lba_count, void* blockentries[]);
extern int write_blocks_to_disk(uint64_t lba_start, uint32_t lba_count, void* blockentries[]);
extern int read_blocks_from_disk_dev(unsigned int dev_id, uint64_t lba_start, uint32_t lba_count, void* blockentries[]);
extern int write_blocks_to_disk_dev(unsigned int dev_id, uint64_t lba_start, uint32_t lba_count, void* blockentries[]);

extern int readObj_sync(void* dest, size_t siz, uint64_t lba, uint32_t lba_count);
extern int readObj_sync_dev(unsigned int dev_id, void* dest, size_t siz, uint64_t lba, uint32_t lba_count);
extern unsigned int storage_dev_count(void);
extern uint32_t storage_dev_block_size(unsigned int dev_id);
extern uint64_t storage_dev_num_blocks(unsigned int dev_id);
extern const char *storage_dev_pci_addr(unsigned int dev_id);
extern bool storage_app_quota_enabled(void);
extern uint64_t storage_app_quota_mode(void);
extern uint64_t storage_app_quota_refill_us(void);
extern uint64_t storage_app_quota_iops(void);
extern uint64_t storage_app_quota_bytes(void);
extern bool storage_app_quota_iops_explicit(void);
extern bool storage_app_quota_bytes_explicit(void);

/*
 * storage_block_size - get the size of a block from the nvme device
 */
static inline uint32_t storage_block_size(void)
{
	extern uint32_t block_size;
	return block_size;
}

/*
 * storage_num_blocks - gets the number of blocks from the nvme device
 */
static inline uint64_t storage_num_blocks(void)
{
	extern uint64_t num_blocks;
	return num_blocks;
}
