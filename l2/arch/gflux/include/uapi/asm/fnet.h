#ifndef _ASM_UAPI_GFLUX_FNET_H
#define _ASM_UAPI_GFLUX_FNET_H

#ifdef __KERNEL__
#include <linux/types.h>
typedef __u16 gflux_fnet_u16;
typedef __u32 gflux_fnet_u32;
typedef __u64 gflux_fnet_u64;
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef uint16_t gflux_fnet_u16;
typedef uint32_t gflux_fnet_u32;
typedef uint64_t gflux_fnet_u64;
#endif

#define GFLUX_FNET_MTU 1500
#define GFLUX_FNET_RX_BURST_SIZE 64
#define GFLUX_FNET_TX_BURST_SIZE 64
#define GFLUX_FNET_RX_RING_SIZE 256
#define GFLUX_FNET_TX_RING_SIZE 256

#define GFLUX_FNET_MLX5_RX_RING_SIZE 2048
#define GFLUX_FNET_MLX5_TX_RING_SIZE 2048

#define GFLUX_FNET_RX_POOL_SIZE (8192 * 16)
#define GFLUX_FNET_TX_POOL_SIZE (8192 * 16)
#define GFLUX_FNET_RX_POOL_CACHE_SIZE 256
#define GFLUX_FNET_TX_POOL_CACHE_SIZE 256

#define GFLUX_FNET_MLX5_SPEC_MAGIC 0x46354d58U
#define GFLUX_FNET_MLX5_SPEC_VERSION 1U
#define GFLUX_FNET_MLX5_MAX_QUEUES 64U

#define GFLUX_FNET_MLX5_CAP_REGULAR_RQ (1U << 0)
#define GFLUX_FNET_MLX5_CAP_CQE64 (1U << 1)
#define GFLUX_FNET_MLX5_CAP_FIXED_RQT (1U << 2)
#define GFLUX_FNET_MLX5_CAP_DIRECT_HCA_VA (1U << 3)
#define GFLUX_FNET_MLX5_CAP_VFIO_BAR (1U << 4)

enum gflux_fnet_mlx5_state {
	GFLUX_FNET_MLX5_STATE_ATTACHED = 0,
	GFLUX_FNET_MLX5_STATE_PREPARED,
	GFLUX_FNET_MLX5_STATE_TX_MR_READY,
	GFLUX_FNET_MLX5_STATE_FNET_READY,
	GFLUX_FNET_MLX5_STATE_ACTIVE,
	GFLUX_FNET_MLX5_STATE_QUIESCING,
	GFLUX_FNET_MLX5_STATE_DEAD,
};

struct gflux_fnet_mlx5_ring_spec {
	gflux_fnet_u64 buf_offset;
	gflux_fnet_u64 dbr_offset;
	gflux_fnet_u32 nr_entries;
	gflux_fnet_u32 stride;
};

struct gflux_fnet_mlx5_queue_spec {
	gflux_fnet_u32 owner_cpu;
	gflux_fnet_u32 cqn_rx;
	gflux_fnet_u32 cqn_tx;
	gflux_fnet_u32 rqn;
	gflux_fnet_u32 sqn;
	gflux_fnet_u32 uarn;
	gflux_fnet_u32 reserved;
	gflux_fnet_u64 bar_page_offset;
	gflux_fnet_u32 bf_offset;
	gflux_fnet_u32 bf_size;
	struct gflux_fnet_mlx5_ring_spec rx_cq;
	struct gflux_fnet_mlx5_ring_spec rx_wq;
	struct gflux_fnet_mlx5_ring_spec tx_cq;
	struct gflux_fnet_mlx5_ring_spec tx_wq;
};

struct gflux_fnet_mlx5_spec {
	gflux_fnet_u32 magic;
	gflux_fnet_u16 version;
	gflux_fnet_u16 header_len;
	gflux_fnet_u32 total_len;
	gflux_fnet_u32 capabilities;
	gflux_fnet_u32 generation;
	gflux_fnet_u32 nr_queues;
	gflux_fnet_u32 mtu;
	gflux_fnet_u64 queue_mem_len;
	gflux_fnet_u64 state_offset;
	gflux_fnet_u64 rx_buf_offset;
	gflux_fnet_u64 rx_buf_len;
	gflux_fnet_u32 rx_buf_stride;
	gflux_fnet_u32 rx_headroom;
	gflux_fnet_u32 rx_buf_count;
	gflux_fnet_u32 reserved_rx;
	gflux_fnet_u64 rx_hca_va;
	gflux_fnet_u64 rx_mr_len;
	gflux_fnet_u32 rx_lkey;
	gflux_fnet_u32 reserved0;
	gflux_fnet_u64 tx_hca_va;
	gflux_fnet_u64 tx_mr_len;
	gflux_fnet_u32 tx_lkey;
	gflux_fnet_u32 reserved1;
	gflux_fnet_u64 bar_offset;
	gflux_fnet_u64 bar_len;
	struct gflux_fnet_mlx5_queue_spec queues[];
};

struct gflux_fnet_mlx5_shared_state {
	gflux_fnet_u32 state;
	gflux_fnet_u32 generation;
	gflux_fnet_u32 last_error;
	gflux_fnet_u32 last_syndrome;
	gflux_fnet_u64 ready_queues;
	gflux_fnet_u64 outstanding_rx;
	gflux_fnet_u64 inflight_tx;
};

enum {
	/*
	 * Hardware did not provide checksum information.
	 */
	GFLUX_CHKSUM_TYPE_NEEDED = 0,

	/*
	 * The checksum was verified by hardware and found to be valid.
	 */
	GFLUX_CHKSUM_TYPE_UNNECESSARY,

	/*
	 * Hardware provided a 16 bit one's complement sum from after the LL
	 * header to the end of the packet. VLAN tags (if present) are included
	 * in the sum. This is the most robust checksum type because it's useful
	 * even if the NIC can't parse the headers.
	 */
	GFLUX_CHKSUM_TYPE_COMPLETE,

	GFLUX_CHKSUM_TYPE_NR,
};

#define GFLUX_OLFLAG_IP_CHKSUM (1 << 0)
#define GFLUX_OLFLAG_L3_CHKSUM (1 << 1)
#define GFLUX_OLFLAG_IPV4 (1 << 2)
#define GFLUX_OLFLAG_IPV6 (1 << 3)

#endif /* _ASM_UAPI_GFLUX_FNET_H */
