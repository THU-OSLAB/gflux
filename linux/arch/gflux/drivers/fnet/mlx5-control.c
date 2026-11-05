// SPDX-License-Identifier: GPL-2.0
/* Native mlx5 control plane for the retained Flux direct CQ/WQ dataplane.
 * Queues own coherent DMA arenas and PD/MKEYs; no host pointers or DEVX umem
 * descriptors cross the guest attachment ABI. Active workers poll their CQs;
 * a one-shot notification wakes an idle worker without a second RX path.
 */
#define pr_fmt(fmt) "gflux-direct: " fmt

#include <linux/bitmap.h>
#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/interrupt.h>
#include <linux/mm.h>
#include <linux/mlx5/cq.h>
#include <linux/mlx5/driver.h>
#include <linux/mlx5/fs.h>
#include <linux/mlx5/transobj.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sizes.h>
#include <uapi/gflux/fnet.h>

#include "core.h"
#include "fnet.h"
#include "mlx5.h"

#define DIRECT_ARENA_SIZE (4UL << 20)
#define DIRECT_RING_SIZE 256
#define DIRECT_RX_STRIDE 2048
#define DIRECT_RX_HEADROOM 256
#define DIRECT_TX_STRIDE 2048
#define DIRECT_MAX_CPUS GFLUX_FNET_MLX5_MAX_QUEUES

/* Permanently resident, contiguous DMA regions. CPU access uses the huge
 * direct map; NIC queue PAS and packet MTT choose their own page sizes.
 */
struct direct_dma {
	void *address;
	size_t size;
	dma_addr_t dma;
	bool mapped;
};

struct direct_queue {
	struct mlx5_core_cq rx, tx;
	u32 rq, sq;
	bool rq_ready, sq_ready;
	struct fnet_cpu *owner;
};

struct fnet_direct {
	struct mlx5_core_dev *mdev;
	struct device *dma_dev;
	struct direct_dma arena;
	struct direct_dma rx, tx;
	struct gflux_fnet_mlx5_spec *spec;
	struct gflux_fnet_mlx5_shared_state *state;
	struct direct_queue queues[DIRECT_MAX_CPUS];
	unsigned int count;
	u32 pd, td, tis, tir, rqt, uar;
	bool pd_valid, td_valid, uar_valid;
	void __iomem *uar_map;
	struct mlx5_flow_table *table;
	struct mlx5_flow_handle *rule;
	unsigned long *tx_used;
	spinlock_t tx_lock;
	size_t offset;
};

static void rx_completion(struct mlx5_core_cq *cq, struct mlx5_eqe *eqe)
{
	struct direct_queue *queue = container_of(cq, struct direct_queue, rx);
	struct task_struct *thread = READ_ONCE(queue->owner->thread);

	/* Hardirq wakeup only: CQ draining and TCP stay in the polling path. */
	queue->owner->rx_wakes++;
#ifdef CONFIG_GFLUX_FNET_WAKE_PROFILE
	{
		u32 low, high;

		asm volatile("lfence; rdtsc" : "=a"(low), "=d"(high) :: "memory");
		cmpxchg(&queue->owner->wake_tsc, 0, ((u64)high << 32) | low);
	}
#endif
	if (thread)
		wake_up_process(thread);
}

static void unexpected_cq(struct mlx5_core_cq *cq, struct mlx5_eqe *eqe)
{
	/* The TX CQ remains polling-only. Async errors are reported below. */
	pr_warn_ratelimited("unexpected completion event on polling CQ %u\n", cq->cqn);
}

static void cq_error(struct mlx5_core_cq *cq, enum mlx5_event event)
{
	pr_err("CQ %u event %u\n", cq->cqn, event);
}

static u64 reserve(struct fnet_direct *direct, size_t size, size_t alignment)
{
	u64 offset = ALIGN(direct->offset, alignment);

	if (offset + size > direct->arena.size)
		return U64_MAX;
	direct->offset = offset + size;
	return offset;
}

static dma_addr_t dma_offset(struct direct_dma *dma, size_t offset)
{
	return dma->dma + offset;
}

static void fill_pas(__be64 *pas, struct direct_dma *dma, size_t offset, size_t size)
{
	unsigned int i;

	for (i = 0; i < DIV_ROUND_UP(size, PAGE_SIZE); i++)
		pas[i] = cpu_to_be64(dma_offset(dma, offset + i * PAGE_SIZE));
}

static bool dma_huge_mapped(struct direct_dma *pool)
{
	unsigned long addr = (unsigned long)pool->address;
	unsigned long end = addr + pool->size;

	for (; addr < end; addr += SZ_2M) {
		pgd_t *pgd = pgd_offset_k(addr);
		p4d_t *p4d;
		pud_t *pud;
		pmd_t *pmd;

		if (pgd_none(*pgd) || pgd_bad(*pgd))
			return false;
		p4d = p4d_offset(pgd, addr);
		if (p4d_none(*p4d) || p4d_bad(*p4d))
			return false;
		pud = pud_offset(p4d, addr);
		if (pud_none(*pud) || pud_bad(*pud))
			return false;
		pmd = pmd_offset(pud, addr);
		if (!pmd_present(*pmd) || !pmd_leaf(*pmd) ||
		    (pmd_pfn(*pmd) << PAGE_SHIFT) != __pa(addr))
			return false;
	}
	return true;
}

static void free_dma(struct fnet_direct *direct, struct direct_dma *pool)
{
	if (!pool->address)
		return;
	if (pool->mapped)
		dma_unmap_single(direct->dma_dev, pool->dma, pool->size, DMA_BIDIRECTIONAL);
	free_contig_range(page_to_pfn(virt_to_page(pool->address)), pool->size >> PAGE_SHIFT);
	memset(pool, 0, sizeof(*pool));
}

static int alloc_dma(struct fnet_direct *direct, struct direct_dma *pool, size_t bytes)
{
	int ret = -ENOMEM;

	pool->size = roundup_pow_of_two(max_t(size_t, bytes, SZ_2M));
	if (get_order(pool->size) <= MAX_ORDER)
		pool->address = alloc_pages_exact(pool->size, GFP_KERNEL);
#ifdef CONFIG_CONTIG_ALLOC
	if (!pool->address) {
		int node = dev_to_node(direct->dma_dev);
		struct page *first;

		if (node == NUMA_NO_NODE)
			node = numa_node_id();
		first = alloc_contig_pages(pool->size >> PAGE_SHIFT, GFP_KERNEL, node, NULL);
		if (first)
			pool->address = page_address(first);
	}
#endif
	if (!pool->address)
		return -ENOMEM;
	/* Populate and zero every page before registering it or posting buffers. */
	memset(pool->address, 0, pool->size);
	ret = -EOPNOTSUPP;
	if (!IS_ALIGNED((unsigned long)pool->address, SZ_2M) || !dma_huge_mapped(pool))
		goto fail;
	pool->dma = dma_map_single(direct->dma_dev, pool->address, pool->size, DMA_BIDIRECTIONAL);
	ret = -EIO;
	if (dma_mapping_error(direct->dma_dev, pool->dma))
		goto fail;
	pool->mapped = true;
	if (!IS_ALIGNED(pool->dma, SZ_2M))
		goto fail;
	return 0;
fail:
	pr_err("2-MiB DMA region allocation/mapping failed: %d\n", ret);
	free_dma(direct, pool);
	return ret;
}

static int create_mkey(struct fnet_direct *direct, struct direct_dma *pool, u32 *key)
{
	size_t size = pool->size;
	unsigned int pages = size / SZ_2M, octwords = DIV_ROUND_UP(pages, 2), i;
	size_t len = MLX5_ST_SZ_BYTES(create_mkey_in) + octwords * 16;
	void *in = kvzalloc(len, GFP_KERNEL), *mkc;
	int ret;

	if (!in)
		return -ENOMEM;
	mkc = MLX5_ADDR_OF(create_mkey_in, in, memory_key_mkey_entry);
	MLX5_SET(mkc, mkc, access_mode_1_0, 1); /* MTT */
	MLX5_SET(mkc, mkc, lr, 1);
	MLX5_SET(mkc, mkc, lw, 1);
	MLX5_SET(mkc, mkc, qpn, 0xffffff);
	MLX5_SET(mkc, mkc, pd, direct->pd);
	MLX5_SET(mkc, mkc, log_page_size, 21);
	MLX5_SET64(mkc, mkc, start_addr, (unsigned long)pool->address);
	MLX5_SET64(mkc, mkc, len, size);
	MLX5_SET(mkc, mkc, translations_octword_size, octwords);
	MLX5_SET(create_mkey_in, in, translations_octword_actual_size, octwords);
	for (i = 0; i < pages; i++)
		((__be64 *)MLX5_ADDR_OF(create_mkey_in, in, klm_pas_mtt))[i] =
			cpu_to_be64(pool->dma + (u64)i * SZ_2M);
	ret = mlx5_core_create_mkey(direct->mdev, key, in, len);
	kvfree(in);
	return ret;
}

static int create_cq(struct fnet_direct *direct, struct mlx5_core_cq *cq,
		     struct gflux_fnet_mlx5_ring_spec *ring, unsigned int cpu, bool rx)
{
	unsigned int pages = DIRECT_RING_SIZE * 64 / PAGE_SIZE;
	size_t len = MLX5_ST_SZ_BYTES(create_cq_in) + pages * sizeof(__be64);
	u32 out[MLX5_ST_SZ_DW(create_cq_out)] = {};
	void *in = kvzalloc(len, GFP_KERNEL), *cqc;
	int eqn, ret;

	if (!in)
		return -ENOMEM;
	if (cpu >= mlx5_comp_vectors_max(direct->mdev)) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	ret = mlx5_comp_eqn_get(direct->mdev, cpu, &eqn);
	if (ret)
		goto out;
	ring->buf_offset = reserve(direct, DIRECT_RING_SIZE * 64, PAGE_SIZE);
	ring->dbr_offset = reserve(direct, 8, 64);
	ring->nr_entries = DIRECT_RING_SIZE;
	ring->stride = 64;
	if (ring->buf_offset == U64_MAX || ring->dbr_offset == U64_MAX) {
		ret = -ENOMEM;
		goto out;
	}
	cqc = MLX5_ADDR_OF(create_cq_in, in, cq_context);
	MLX5_SET(cqc, cqc, log_cq_size, ilog2(DIRECT_RING_SIZE));
	MLX5_SET(cqc, cqc, uar_page, direct->uar);
	MLX5_SET(cqc, cqc, c_eqn_or_apu_element, eqn);
	MLX5_SET64(cqc, cqc, dbr_addr, dma_offset(&direct->arena, ring->dbr_offset));
	fill_pas(MLX5_ADDR_OF(create_cq_in, in, pas), &direct->arena, ring->buf_offset,
		 DIRECT_RING_SIZE * 64);
	cq->comp = rx ? rx_completion : unexpected_cq;
	cq->event = cq_error;
	cq->set_ci_db = direct->arena.address + ring->dbr_offset;
	cq->arm_db = direct->arena.address + ring->dbr_offset + 4;
	ret = mlx5_core_create_cq(direct->mdev, cq, in, len, out, sizeof(out));
	if (!ret) {
		ret = irq_set_affinity(cq->irqn, cpumask_of(cpu));
		if (ret && !mlx5_core_destroy_cq(direct->mdev, cq))
			cq->cqn = 0;
	}
out:
	kvfree(in);
	return ret;
}

static int create_wq(struct fnet_direct *direct, unsigned int index, bool tx)
{
	struct direct_queue *queue = &direct->queues[index];
	struct gflux_fnet_mlx5_queue_spec *spec = &direct->spec->queues[index];
	struct gflux_fnet_mlx5_ring_spec *ring = tx ? &spec->tx_wq : &spec->rx_wq;
	unsigned int stride = tx ? 64 : 16, bytes = DIRECT_RING_SIZE * stride;
	size_t len = (tx ? MLX5_ST_SZ_BYTES(create_sq_in) : MLX5_ST_SZ_BYTES(create_rq_in)) +
		DIV_ROUND_UP(bytes, PAGE_SIZE) * sizeof(__be64);
	void *in = kvzalloc(len, GFP_KERNEL), *ctx, *wq;
	int ret;

	if (!in)
		return -ENOMEM;
	ring->buf_offset = reserve(direct, bytes, PAGE_SIZE);
	ring->dbr_offset = reserve(direct, 8, 64);
	ring->nr_entries = DIRECT_RING_SIZE;
	ring->stride = stride;
	if (ring->buf_offset == U64_MAX || ring->dbr_offset == U64_MAX) {
		ret = -ENOMEM;
		goto out;
	}
	if (tx) {
		ctx = MLX5_ADDR_OF(create_sq_in, in, ctx);
		MLX5_SET(sqc, ctx, cqn, queue->tx.cqn);
		MLX5_SET(sqc, ctx, tis_lst_sz, 1);
		MLX5_SET(sqc, ctx, tis_num_0, direct->tis);
		MLX5_SET(sqc, ctx, flush_in_error_en, 1);
		wq = MLX5_ADDR_OF(sqc, ctx, wq);
	} else {
		ctx = MLX5_ADDR_OF(create_rq_in, in, ctx);
		MLX5_SET(rqc, ctx, cqn, queue->rx.cqn);
		wq = MLX5_ADDR_OF(rqc, ctx, wq);
	}
	MLX5_SET(wq, wq, wq_type, 1); /* cyclic WQ */
	MLX5_SET(wq, wq, pd, direct->pd);
	if (tx)
		MLX5_SET(wq, wq, uar_page, direct->uar);
	MLX5_SET(wq, wq, log_wq_stride, ilog2(stride));
	MLX5_SET(wq, wq, log_wq_sz, ilog2(DIRECT_RING_SIZE));
	MLX5_SET64(wq, wq, dbr_addr, dma_offset(&direct->arena, ring->dbr_offset));
	fill_pas(MLX5_ADDR_OF(wq, wq, pas), &direct->arena, ring->buf_offset, bytes);
	if (tx) {
		ret = mlx5_core_create_sq(direct->mdev, in, len, &queue->sq);
		spec->sqn = queue->sq;
	} else {
		ret = mlx5_core_create_rq(direct->mdev, in, len, &queue->rq);
		spec->rqn = queue->rq;
	}
out:
	kvfree(in);
	return ret;
}

static int ready_queue(struct fnet_direct *direct, unsigned int index, bool tx)
{
	struct direct_queue *queue = &direct->queues[index];
	int ret;

	if (tx) {
		u32 in[MLX5_ST_SZ_DW(modify_sq_in)] = {};
		void *ctx = MLX5_ADDR_OF(modify_sq_in, in, ctx);

		MLX5_SET(modify_sq_in, in, sq_state, 0);
		MLX5_SET(sqc, ctx, state, 1);
		ret = mlx5_core_modify_sq(direct->mdev, queue->sq, in);
		if (!ret)
			queue->sq_ready = true;
	} else {
		u32 in[MLX5_ST_SZ_DW(modify_rq_in)] = {};
		void *ctx = MLX5_ADDR_OF(modify_rq_in, in, ctx);

		MLX5_SET(modify_rq_in, in, rq_state, 0);
		MLX5_SET(rqc, ctx, state, 1);
		ret = mlx5_core_modify_rq(direct->mdev, queue->rq, in);
		if (!ret)
			queue->rq_ready = true;
	}
	return ret;
}

static int create_steering(struct fnet_direct *direct, struct fnet_netdev *fnet)
{
	u32 in[MLX5_ST_SZ_DW(create_tir_in)] = {};
	void *ctx = MLX5_ADDR_OF(create_tir_in, in, ctx);
	struct mlx5_flow_table_attr attr = {
		.prio = 0, .max_fte = 1, .autogroup.max_num_groups = 1,
	};
	struct mlx5_flow_destination dest = { .type = MLX5_FLOW_DESTINATION_TYPE_TIR };
	struct mlx5_flow_act act = { .action = MLX5_FLOW_CONTEXT_ACTION_FWD_DEST };
	struct mlx5_flow_namespace *ns;
	struct mlx5_flow_spec *match;
	void *criteria, *value;
	int ret;

	/* Reuse the Flux four-tuple Toeplitz RSS selection and RQT mapping. */
	{
		static const u8 rss_key[40] = {
			0x82, 0x19, 0xfa, 0x80, 0xa4, 0x31, 0x06, 0x59, 0x3e, 0x3f,
			0x9a, 0xac, 0x3d, 0xae, 0xd6, 0xd9, 0xf5, 0xfc, 0x0c, 0x63,
			0x94, 0xbf, 0x8f, 0xde, 0xd2, 0xc5, 0xe2, 0x04, 0xb1, 0xcf,
			0xb1, 0xb1, 0xa1, 0x0d, 0x6d, 0x86, 0xba, 0x61, 0x78, 0xeb,
		};
		unsigned int entries = roundup_pow_of_two(direct->count), i;
		size_t len = MLX5_ST_SZ_BYTES(create_rqt_in) + entries * 4;
		void *rqt_in = kvzalloc(len, GFP_KERNEL), *rqtc, *hash;

		if (!rqt_in)
			return -ENOMEM;
		rqtc = MLX5_ADDR_OF(create_rqt_in, rqt_in, rqt_context);
		MLX5_SET(rqtc, rqtc, rqt_max_size, entries);
		MLX5_SET(rqtc, rqtc, rqt_actual_size, entries);
		for (i = 0; i < entries; i++)
			MLX5_SET(rqtc, rqtc, rq_num[i], direct->queues[i % direct->count].rq);
		ret = mlx5_core_create_rqt(direct->mdev, rqt_in, len, &direct->rqt);
		kvfree(rqt_in);
		if (ret)
			return ret;
		MLX5_SET(tirc, ctx, disp_type, 1);
		MLX5_SET(tirc, ctx, transport_domain, direct->td);
		MLX5_SET(tirc, ctx, indirect_table, direct->rqt);
		MLX5_SET(tirc, ctx, rx_hash_fn, 2);
		memcpy(MLX5_ADDR_OF(tirc, ctx, rx_hash_toeplitz_key), rss_key, sizeof(rss_key));
		hash = MLX5_ADDR_OF(tirc, ctx, rx_hash_field_selector_outer);
		MLX5_SET(rx_hash_field_select, hash, selected_fields, 0xf);
	}
	ret = mlx5_core_create_tir(direct->mdev, in, &direct->tir);
	if (ret)
		return ret;
	ns = mlx5_get_flow_namespace(direct->mdev, MLX5_FLOW_NAMESPACE_BYPASS);
	if (!ns)
		return -EOPNOTSUPP;
	direct->table = mlx5_create_auto_grouped_flow_table(ns, &attr);
	if (IS_ERR(direct->table)) {
		ret = PTR_ERR(direct->table);
		direct->table = NULL;
		return ret;
	}
	match = kzalloc(sizeof(*match), GFP_KERNEL);
	if (!match)
		return -ENOMEM;
	match->match_criteria_enable = MLX5_MATCH_OUTER_HEADERS;
	criteria = MLX5_ADDR_OF(fte_match_param, match->match_criteria, outer_headers);
	value = MLX5_ADDR_OF(fte_match_param, match->match_value, outer_headers);
	MLX5_SET(fte_match_set_lyr_2_4, criteria, ethertype, 0xffff);
	MLX5_SET(fte_match_set_lyr_2_4, value, ethertype, ETH_P_IP);
	MLX5_SET(fte_match_set_lyr_2_4, criteria, ip_protocol, 0xff);
	MLX5_SET(fte_match_set_lyr_2_4, value, ip_protocol, IPPROTO_TCP);
	MLX5_SET(fte_match_set_lyr_2_4, criteria, dst_ipv4_dst_ipv6.ipv4_layout.ipv4, U32_MAX);
	MLX5_SET(fte_match_set_lyr_2_4, value, dst_ipv4_dst_ipv6.ipv4_layout.ipv4, fnet->fast_net_ip);
	dest.tir_num = direct->tir;
	direct->rule = mlx5_add_flow_rules(direct->table, match, &act, &dest, 1);
	kfree(match);
	if (IS_ERR(direct->rule)) {
		ret = PTR_ERR(direct->rule);
		direct->rule = NULL;
		return ret;
	}
	return 0;
}

int fnet_direct_release(struct fnet_netdev *fnet)
{
	struct fnet_direct *direct = fnet->direct;
	unsigned int i;

	int error = 0, ret;

	if (!direct)
		return 0;
	if (fnet->mlx5)
		fnet_mlx5_deactivate(fnet);
	if (direct->rule)
		mlx5_del_flow_rules(direct->rule);
	if (direct->table)
		mlx5_destroy_flow_table(direct->table);
	if (direct->tir)
		mlx5_core_destroy_tir(direct->mdev, direct->tir);
	if (direct->rqt)
		mlx5_core_destroy_rqt(direct->mdev, direct->rqt);
	for (i = 0; i < direct->count; i++) {
		if (direct->queues[i].sq) {
			u32 in[MLX5_ST_SZ_DW(destroy_sq_in)] = {};

			MLX5_SET(destroy_sq_in, in, opcode, MLX5_CMD_OP_DESTROY_SQ);
			MLX5_SET(destroy_sq_in, in, sqn, direct->queues[i].sq);
			ret = mlx5_cmd_exec_in(direct->mdev, destroy_sq, in);
			if (ret) error = ret;
		}
		if (direct->queues[i].rq) {
			u32 in[MLX5_ST_SZ_DW(destroy_rq_in)] = {};

			MLX5_SET(destroy_rq_in, in, opcode, MLX5_CMD_OP_DESTROY_RQ);
			MLX5_SET(destroy_rq_in, in, rqn, direct->queues[i].rq);
			ret = mlx5_cmd_exec_in(direct->mdev, destroy_rq, in);
			if (ret) error = ret;
		}
	}
	if (error)
		goto quarantine;
	for (i = 0; i < direct->count; i++) {
		if (direct->queues[i].rx.cqn) {
			ret = mlx5_core_destroy_cq(direct->mdev, &direct->queues[i].rx);
			if (ret) error = ret;
		}
		if (direct->queues[i].tx.cqn) {
			ret = mlx5_core_destroy_cq(direct->mdev, &direct->queues[i].tx);
			if (ret) error = ret;
		}
	}
	if (error)
		goto quarantine;
	if (fnet->mlx5) {
		ret = fnet_mlx5_destroy(fnet);
		if (ret) {
			error = ret;
			goto quarantine;
		}
	}
	if (direct->spec) {
		if (direct->spec->rx_lkey) {
			ret = mlx5_core_destroy_mkey(direct->mdev, direct->spec->rx_lkey);
			if (ret) error = ret;
		}
		if (direct->spec->tx_lkey) {
			ret = mlx5_core_destroy_mkey(direct->mdev, direct->spec->tx_lkey);
			if (ret) error = ret;
		}
	}
	if (error)
		goto quarantine;
	if (direct->tis)
		mlx5_core_destroy_tis(direct->mdev, direct->tis);
	if (direct->td_valid)
		mlx5_core_dealloc_transport_domain(direct->mdev, direct->td);
	if (direct->pd_valid)
		mlx5_core_dealloc_pd(direct->mdev, direct->pd);
	if (direct->uar_map)
		iounmap(direct->uar_map);
	if (direct->uar_valid) {
		u32 in[MLX5_ST_SZ_DW(dealloc_uar_in)] = {};

		MLX5_SET(dealloc_uar_in, in, opcode, MLX5_CMD_OP_DEALLOC_UAR);
		MLX5_SET(dealloc_uar_in, in, uar, direct->uar);
		mlx5_cmd_exec_in(direct->mdev, dealloc_uar, in);
	}
	free_dma(direct, &direct->rx);
	free_dma(direct, &direct->tx);
	free_dma(direct, &direct->arena);
	bitmap_free(direct->tx_used);
	kfree(direct);
	fnet->direct = NULL;
	return 0;
quarantine:
	pr_err("device cleanup failed (%d), retaining DMA arenas until VM reset\n", error);
	return error;
}

int fnet_direct_prepare(struct fnet_netdev *fnet)
{
	struct fnet_mlx5_resources resources;
	struct fnet_direct *direct;
	struct device *parent = fnet->dev->dev.parent;
	struct gflux_fnet_mlx5_spec *spec;
	u32 in[MLX5_ST_SZ_DW(alloc_uar_in)] = {}, out[MLX5_ST_SZ_DW(alloc_uar_out)] = {};
	unsigned int i;
	int ret;

	if (!parent || !dev_is_pci(parent) ||
	    to_pci_dev(parent)->vendor != PCI_VENDOR_ID_MELLANOX ||
	    !parent->driver || strcmp(parent->driver->name, "mlx5_core"))
		return -EOPNOTSUPP;
	direct = kzalloc(sizeof(*direct), GFP_KERNEL);
	if (!direct)
		return -ENOMEM;
	fnet->direct = direct;
	direct->mdev = pci_get_drvdata(to_pci_dev(parent));
	direct->dma_dev = parent;
	direct->count = num_possible_cpus();
	if (!direct->count || direct->count > DIRECT_MAX_CPUS) {
		ret = -E2BIG;
		goto fail;
	}
	spin_lock_init(&direct->tx_lock);
	{
		size_t arena_size = PAGE_ALIGN(8 * PAGE_SIZE + direct->count *
			(DIRECT_RING_SIZE * (64 * 3 + 16) + 4 * PAGE_SIZE));
		size_t tx_size = PAGE_ALIGN(max_t(size_t, DIRECT_ARENA_SIZE,
			direct->count * DIRECT_RING_SIZE * 2 * DIRECT_TX_STRIDE));

		ret = alloc_dma(direct, &direct->arena, arena_size);
		if (ret)
			goto fail;
		ret = alloc_dma(direct, &direct->rx,
			direct->count * DIRECT_RING_SIZE * 2 * DIRECT_RX_STRIDE);
		if (ret)
			goto fail;
		ret = alloc_dma(direct, &direct->tx, tx_size);
		if (ret)
			goto fail;
		direct->tx_used = bitmap_zalloc(direct->tx.size / DIRECT_TX_STRIDE, GFP_KERNEL);
		if (!direct->tx_used) {
			ret = -ENOMEM;
			goto fail;
		}
	}
	spec = direct->arena.address;
	direct->spec = spec;
	direct->offset = ALIGN(struct_size(spec, queues, direct->count), 64);
	spec->magic = GFLUX_FNET_MLX5_SPEC_MAGIC;
	spec->version = GFLUX_FNET_MLX5_SPEC_VERSION;
	spec->header_len = offsetof(struct gflux_fnet_mlx5_spec, queues);
	spec->total_len = struct_size(spec, queues, direct->count);
	spec->generation = 1;
	spec->nr_queues = direct->count;
	spec->mtu = fnet->dev->mtu;
	spec->queue_mem_len = direct->arena.size;
	spec->capabilities = GFLUX_FNET_MLX5_CAP_REGULAR_RQ | GFLUX_FNET_MLX5_CAP_CQE64 |
		GFLUX_FNET_MLX5_CAP_FIXED_RQT | GFLUX_FNET_MLX5_CAP_DIRECT_HCA_VA |
		GFLUX_FNET_MLX5_CAP_VFIO_BAR;
	spec->state_offset = reserve(direct, sizeof(*direct->state), 64);
	direct->state = (void *)((char *)direct->arena.address + spec->state_offset);
	direct->state->generation = 1;
	ret = mlx5_core_alloc_pd(direct->mdev, &direct->pd);
	if (ret)
		goto fail;
	direct->pd_valid = true;
	ret = mlx5_core_alloc_transport_domain(direct->mdev, &direct->td);
	if (ret)
		goto fail;
	direct->td_valid = true;
	MLX5_SET(alloc_uar_in, in, opcode, MLX5_CMD_OP_ALLOC_UAR);
	ret = mlx5_cmd_exec_inout(direct->mdev, alloc_uar, in, out);
	if (ret)
		goto fail;
	direct->uar = MLX5_GET(alloc_uar_out, out, uar);
	direct->uar_valid = true;
	direct->uar_map = ioremap(direct->mdev->bar_addr + (u64)direct->uar * PAGE_SIZE, PAGE_SIZE);
	if (!direct->uar_map) {
		ret = -ENOMEM;
		goto fail;
	}
	{
		u32 tis[MLX5_ST_SZ_DW(create_tis_in)] = {};
		void *ctx = MLX5_ADDR_OF(create_tis_in, tis, ctx);

		MLX5_SET(tisc, ctx, transport_domain, direct->td);
		ret = mlx5_core_create_tis(direct->mdev, tis, &direct->tis);
	}
	if (ret)
		goto fail;
	for (i = 0; i < direct->count; i++) {
		struct gflux_fnet_mlx5_queue_spec *q = &spec->queues[i];

		q->owner_cpu = i;
		q->uarn = direct->uar;
		q->bf_offset = 0x800;
		q->bf_size = 256;
		direct->queues[i].owner = fnet->cpus[i];
		ret = create_cq(direct, &direct->queues[i].rx, &q->rx_cq, i, true);
		if (ret)
			goto fail;
		q->cqn_rx = direct->queues[i].rx.cqn;
		ret = create_cq(direct, &direct->queues[i].tx, &q->tx_cq, i, false);
		if (ret)
			goto fail;
		q->cqn_tx = direct->queues[i].tx.cqn;
		ret = create_wq(direct, i, false);
		if (ret)
			goto fail;
		ret = create_wq(direct, i, true);
		if (ret)
			goto fail;
	}
	spec->rx_headroom = DIRECT_RX_HEADROOM;
	spec->rx_buf_stride = DIRECT_RX_STRIDE;
	spec->rx_buf_count = direct->count * DIRECT_RING_SIZE * 2;
	spec->rx_buf_len = (u64)spec->rx_buf_count * DIRECT_RX_STRIDE;
	spec->rx_buf_offset = 0;
	ret = create_mkey(direct, &direct->rx, &spec->rx_lkey);
	if (ret)
		goto fail;
	ret = create_mkey(direct, &direct->tx, &spec->tx_lkey);
	if (ret)
		goto fail;
	spec->rx_hca_va = (unsigned long)direct->rx.address;
	spec->rx_mr_len = direct->rx.size;
	spec->tx_hca_va = (unsigned long)direct->tx.address;
	spec->tx_mr_len = direct->tx.size;
	spec->bar_len = PAGE_SIZE;
	resources = (struct fnet_mlx5_resources) {
		.mem_base = direct->arena.address,
		.mem_len = direct->arena.size,
		.rx_base = direct->rx.address,
		.rx_len = direct->rx.size,
		.bar_base = (void __force *)direct->uar_map,
		.bar_len = PAGE_SIZE,
		.spec = spec,
		.nr_queues = direct->count,
		.mtu = fnet->dev->mtu,
	};
	direct->state->state = GFLUX_FNET_MLX5_STATE_TX_MR_READY;
	ret = fnet_mlx5_init(fnet, &resources);
	if (ret)
		goto fail;
	return 0;
fail:
	pr_err("queue preparation failed: %d\n", ret);
	return ret;
}

int fnet_direct_activate(struct fnet_netdev *fnet)
{
	struct fnet_direct *direct = fnet->direct;
	unsigned int i;
	int ret;

	for (i = 0; i < direct->count; i++) {
		ret = ready_queue(direct, i, false);
		if (ret)
			return ret;
		ret = ready_queue(direct, i, true);
		if (ret)
			return ret;
	}
	ret = create_steering(direct, fnet);
	if (ret)
		return ret;
	smp_store_release(&direct->state->state, GFLUX_FNET_MLX5_STATE_ACTIVE);
	pr_info("%u private queues, packet pools: RX=%zu TX=%zu, CPU PMD=2MiB (queues and packets), NIC MTT=2MiB; queue/control PAS=4KiB\n",
		direct->count, direct->rx.size, direct->tx.size);
	return 0;
}

/* Caller owns this queue, has published TASK_INTERRUPTIBLE, and holds local
 * software IRQs/preemption disabled. Arm_sn cannot change under this guard.
 * Recheck after the MMIO arm; a late IRQ is only a harmless wakeup hint.
 */
bool fnet_direct_arm_rx(struct fnet_cpu *cpu)
{
	struct fnet_direct *direct = cpu->fnet->direct;
	struct fnet_mlx5_rxq *rxq = cpu->mlx5.rxq;
	struct mlx5_core_cq *cq;

	if (!READ_ONCE(cpu->init) || !rxq || rxq->stopped)
		return true;
	cq = &direct->queues[rxq->owner_cpu].rx;
	cpu->rx_arms++;
	mlx5_cq_arm(cq, MLX5_CQ_DB_REQ_NOT, direct->uar_map, rxq->cq.head);
	/* Complete the WC doorbell before observing the coherent CQ owner bit. */
	asm volatile("sfence; lfence" ::: "memory");
	return fnet_mlx5_rx_pending(cpu);
}

struct mbuf *fnet_direct_alloc_tx(struct fnet_netdev *fnet)
{
	struct fnet_direct *direct = fnet->direct;
	unsigned long flags, index;

	spin_lock_irqsave(&direct->tx_lock, flags);
	index = find_first_zero_bit(direct->tx_used, direct->tx.size / DIRECT_TX_STRIDE);
	if (index < direct->tx.size / DIRECT_TX_STRIDE)
		__set_bit(index, direct->tx_used);
	spin_unlock_irqrestore(&direct->tx_lock, flags);
	return index == direct->tx.size / DIRECT_TX_STRIDE ? NULL :
		(void *)((char *)direct->tx.address + index * DIRECT_TX_STRIDE);
}

void fnet_direct_free_tx(struct fnet_netdev *fnet, struct mbuf *m)
{
	struct fnet_direct *direct = fnet->direct;
	unsigned long index = ((char *)m - (char *)direct->tx.address) / DIRECT_TX_STRIDE;
	unsigned long flags;

	spin_lock_irqsave(&direct->tx_lock, flags);
	__clear_bit(index, direct->tx_used);
	spin_unlock_irqrestore(&direct->tx_lock, flags);
}
