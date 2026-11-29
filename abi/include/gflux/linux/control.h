#ifndef _GFLUX_LINUX_CONTROL_H
#define _GFLUX_LINUX_CONTROL_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdint.h>
#endif

#include <gflux/linux/signal.h>

#define GFLUX_EXEC_RING_SLOTS 8U
#define GFLUX_EXEC_INLINE_BYTES 3072U
#define GFLUX_EXEC_RING_MAP_ADDR 0x380000000000ULL

enum gflux_exec_slot_state {
	GFLUX_EXEC_SLOT_FREE = 0,
	GFLUX_EXEC_SLOT_READY = 1,
	GFLUX_EXEC_SLOT_RUNNING = 2,
	GFLUX_EXEC_SLOT_DONE = 3,
	GFLUX_EXEC_SLOT_ERROR = 4,
};

enum gflux_exec_request_flags {
	GFLUX_EXEC_F_DETACH = 1U << 0,
	GFLUX_EXEC_F_HAS_CWD = 1U << 1,
	GFLUX_EXEC_F_HAS_ENV = 1U << 2,
	GFLUX_EXEC_F_HAS_USER = 1U << 3,
};

enum gflux_exec_session_id {
	GFLUX_EXEC_SESSION_NONE = 0,
	GFLUX_EXEC_SESSION_DYNAMIC_STDIO_BASE = 0x10000000u,
	GFLUX_EXEC_SESSION_DYNAMIC_TTY_BASE = 0x20000000u,
};

/*
 * exec requests are written by the host-side runtime and consumed by the
 * guest exec task. `head` is the next slot the consumer will inspect,
 * `tail` is the next slot the producer may publish, and `next_seq` gives each
 * published request a monotonically increasing identity for doorbell payloads
 * and result correlation.
 */
struct gflux_exec_ring_hdr {
	uint32_t head;
	uint32_t tail;
	uint32_t size;
	int32_t init_status;
	uint64_t next_seq;
};

enum gflux_resource_op {
	GFLUX_RESOURCE_OP_NONE = 0,
	GFLUX_RESOURCE_OP_UPDATE = 1,
	GFLUX_RESOURCE_OP_STATS = 2,
};

enum gflux_resource_limit_flag {
	GFLUX_RESOURCE_F_MEMORY_MAX = 1ULL << 0,
	GFLUX_RESOURCE_F_MEMORY_LOW = 1ULL << 1,
	GFLUX_RESOURCE_F_MEMORY_SWAP_MAX = 1ULL << 2,
	GFLUX_RESOURCE_F_CPU_WEIGHT = 1ULL << 3,
	GFLUX_RESOURCE_F_CPU_MAX = 1ULL << 4,
	GFLUX_RESOURCE_F_CPU_BURST = 1ULL << 5,
	GFLUX_RESOURCE_F_CPU_IDLE = 1ULL << 6,
	GFLUX_RESOURCE_F_PIDS_MAX = 1ULL << 7,
};

struct gflux_resource_limits {
	uint64_t flags;
	int64_t memory_max;
	int64_t memory_low;
	int64_t memory_swap_max;
	uint64_t cpu_weight;
	int64_t cpu_quota;
	uint64_t cpu_period;
	uint64_t cpu_burst;
	int64_t cpu_idle;
	int64_t pids_max;
};

struct gflux_resource_stats {
	uint64_t memory_current;
	uint64_t memory_max;
	uint64_t memory_events_low;
	uint64_t memory_events_high;
	uint64_t memory_events_max;
	uint64_t memory_events_oom;
	uint64_t memory_events_oom_kill;
	uint64_t cpu_usage_usec;
	uint64_t cpu_user_usec;
	uint64_t cpu_system_usec;
	uint64_t cpu_nr_periods;
	uint64_t cpu_nr_throttled;
	uint64_t cpu_throttled_usec;
	uint64_t pids_current;
	uint64_t pids_max;
	uint64_t pids_events_max;
	uint64_t io_read_bytes;
	uint64_t io_write_bytes;
	uint64_t io_read_ops;
	uint64_t io_write_ops;
};

struct gflux_resource_ctrl {
	uint64_t request_seq;
	uint64_t response_seq;
	uint32_t op;
	int32_t status;
	struct gflux_resource_limits limits;
	struct gflux_resource_stats stats;
};

/*
 * A producer fills one slot, transitions it from FREE to READY, and then
 * raises GFLUX_SIGNAL_CTRL_DOORBELL with an EXEC payload. The consumer
 * transitions READY to RUNNING and finally to DONE or ERROR after the request
 * has completed.
 */
struct gflux_exec_slot {
	uint32_t state;
	uint32_t flags;
	uint64_t seq;
	int32_t status;
	uint32_t argc;
	uint32_t envc;
	uint32_t uid;
	uint32_t gid;
	uint32_t session_id;
	uint32_t filename_off;
	uint32_t cwd_off;
	uint32_t argv_off;
	uint32_t env_off;
	uint32_t data_len;
	uint8_t data[GFLUX_EXEC_INLINE_BYTES];
};

struct gflux_exec_ring {
	struct gflux_exec_ring_hdr hdr;
	struct gflux_resource_ctrl resource;
	struct gflux_exec_slot slots[GFLUX_EXEC_RING_SLOTS];
};

static inline int32_t
gflux_exec_ring_init_status_load(const struct gflux_exec_ring *ring)
{
	return !ring ? -1 :
		       __atomic_load_n(&ring->hdr.init_status, __ATOMIC_ACQUIRE);
}

static inline uint64_t
gflux_resource_request_seq_load(const struct gflux_resource_ctrl *resource)
{
	return !resource ? 0 :
		       __atomic_load_n(&resource->request_seq, __ATOMIC_ACQUIRE);
}

static inline uint64_t
gflux_resource_response_seq_load(const struct gflux_resource_ctrl *resource)
{
	return !resource ? 0 :
		       __atomic_load_n(&resource->response_seq, __ATOMIC_ACQUIRE);
}

static inline void
gflux_resource_request_seq_store(struct gflux_resource_ctrl *resource,
				uint64_t seq)
{
	if (resource)
		__atomic_store_n(&resource->request_seq, seq, __ATOMIC_RELEASE);
}

static inline void
gflux_resource_response_seq_store(struct gflux_resource_ctrl *resource,
				 uint64_t seq)
{
	if (resource)
		__atomic_store_n(&resource->response_seq, seq, __ATOMIC_RELEASE);
}

static inline uint32_t gflux_exec_slot_state_load(const struct gflux_exec_slot *slot)
{
	return !slot ? GFLUX_EXEC_SLOT_FREE :
		       __atomic_load_n(&slot->state, __ATOMIC_ACQUIRE);
}

static inline void gflux_exec_slot_state_store(struct gflux_exec_slot *slot,
					      uint32_t state)
{
	if (!slot)
		return;

	__atomic_store_n(&slot->state, state, __ATOMIC_RELEASE);
}

static inline uint32_t gflux_exec_ring_tail_load(const struct gflux_exec_ring *ring)
{
	return !ring ? 0 : __atomic_load_n(&ring->hdr.tail, __ATOMIC_ACQUIRE);
}

static inline void gflux_exec_ring_tail_store(struct gflux_exec_ring *ring,
					     uint32_t tail)
{
	if (!ring)
		return;

	__atomic_store_n(&ring->hdr.tail, tail, __ATOMIC_RELEASE);
}

static inline uint32_t gflux_exec_ring_next_index(const struct gflux_exec_ring *ring,
						 uint32_t index)
{
	if (!ring || ring->hdr.size == 0)
		return 0;

	index++;
	if (index >= ring->hdr.size)
		index = 0;
	return index;
}

static inline struct gflux_exec_slot *
gflux_exec_ring_slot(struct gflux_exec_ring *ring, uint32_t index)
{
	if (!ring || index >= ring->hdr.size)
		return NULL;

	return &ring->slots[index];
}

static inline const struct gflux_exec_slot *
gflux_exec_ring_slot_const(const struct gflux_exec_ring *ring, uint32_t index)
{
	if (!ring || index >= ring->hdr.size)
		return NULL;

	return &ring->slots[index];
}

static inline int gflux_exec_ring_is_empty(const struct gflux_exec_ring *ring)
{
	return !ring || ring->hdr.head == gflux_exec_ring_tail_load(ring);
}

static inline int gflux_exec_ring_is_full(const struct gflux_exec_ring *ring)
{
	return ring &&
	       gflux_exec_ring_next_index(ring, ring->hdr.tail) == ring->hdr.head;
}

#endif /* _GFLUX_LINUX_CONTROL_H */
