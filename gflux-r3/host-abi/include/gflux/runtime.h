#ifndef _GFLUX_RUNTIME_H
#define _GFLUX_RUNTIME_H

#include <gflux/base.h>
#include <kernel/asm/gflux_oci.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GFLUX_RUN_CFG_JSON_TOKEN_MAX 300
#define GFLUX_BOOT_CMDLINE_SIZE 4096

#define GFLUX_SIGNAL_BRIDGE_ENV "GFLUX_SIGNAL_BRIDGE_SIGNALS"
#define GFLUX_DEFAULT_SIGNAL_BRIDGE GFLUX_SIGNAL_CTRL_DOORBELL_STR
#define GFLUX_EXEC_RING_ENV "GFLUX_EXEC_RING_SHM"

/*
 * Runtime inputs loaded from CLI arguments and JSON.
 *
 * Most members stay as strings until startup resolves overrides and validates
 * them in one place.
 */
struct gflux_run_cfg {
	/* Generic startup options. */
	char *debug;
	char *mount;
	char *boot_cmdline;
	char *sysctl;
	char *dump;
	char *mem_size;
	char *dma_size;
	char *nr_cpus;
	char *cpu_set;
	char *cpu_shares;
	char *cpu_quota;
	char *cpu_period;
	char *pid_limit;
	char *blkio_weight;
	char *network_class_id;
	char *network_priority;

	/* SPDK configuration. */
	char **spdk_bdf;
	int spdk_dev_num;
	char *spdk_zero_copy;
	char *spdk_fs_type;
	char *sync_on_shutdown;

	/* Host filesystem and signal policy. */
	char **hostfs_mounts;
	int hostfs_mounts_num;
	char *hostfs_writable;
	char **signals;
	int signals_num;

	/* Process environment inside the runtime. */
	char **env;
	int env_num;
	char *ld_path;

	/* External dataplane configuration. */
	char *nic_ip_addr;
	char *nic_ip_gw;
	char *nic_ip_mask;
	char *iok_sock_path;
};

/*
 * Process-wide runtime state resolved before gFlux startup and then treated as
 * read-mostly by the runtime.
 */
struct gflux_env {
	int debug;
	int dev_fd;
	char *boot_cmdline;
	unsigned long mem_size;
	unsigned long dma_size;

	/* gFlux CPU placement on the host. */
	int nr_cpus;
	int max_cpus;
	int *cpu_list;

	/*
	 * Host CPU reserved for local control-path work such as timer fallback
	 * when an external owner is not used.
	 */
	int ctrl_cpu;

	/* Storage and dataplane feature toggles derived from the run cfg. */
	int spdk_zero_copy;
	int fnet_enabled;
	int malloc_hook_enabled;
};

extern struct gflux_run_cfg *run_cfg;
extern struct gflux_env gflux_env;
extern struct gflux_host_info gflux_host;
extern struct gflux_host_operations gflux_host_ops;
extern struct gflux_spdk gflux_spdk;
extern char **gflux_extra_envp;

/* Run cfg loading and override handling. */
int gflux_run_cfg_parse_args(int argc, char **argv);
struct gflux_run_cfg *gflux_run_cfg_from_args(void);
int gflux_run_cfg_apply_overrides(struct gflux_run_cfg *base,
				 const struct gflux_run_cfg *overrides);
int gflux_run_cfg_load_json(struct gflux_run_cfg *cfg, const char *jstr);
int gflux_run_cfg_save_json(const struct gflux_run_cfg *cfg, const char *path);
void gflux_run_cfg_show(struct gflux_run_cfg *cfg);
void gflux_run_cfg_fini(struct gflux_run_cfg *cfg);
int gflux_run_cfg_apply_pre(struct gflux_run_cfg *cfg);
int gflux_run_cfg_apply_post(struct gflux_run_cfg *cfg);
int gflux_run_cfg_load_current(void);
void gflux_run_cfg_free_current(void);

/* gFlux startup and program loading. */
int gflux_env_set_cpus(const int *cpu_list, int nr_cpus);
int gflux_env_init(int argc, char **argv);
int gflux_stack_init(int (*entry)(int, char **), int argc, char **argv);
int gflux_init_cpus(void);
int gflux_bind_single_cpu(int cpu);
char **gflux_build_envp(void);
void gflux_free_envp(char **envp);
int gflux_fnet_register_dev(void);
void gflux_thread_longjmp(int cpu);

/* Signal handling used by the host runtime. */
int gflux_signal_init(void);
int gflux_signal_init_percpu(void);
void *gflux_signal_stack_base(void);
size_t gflux_signal_stack_slot_size(void);
int gflux_signal_enable_percpu(void);
int gflux_signal_block_current(void);
int gflux_signal_exit_percpu(void);
int gflux_signal_restore_defaults(void);

/* Kernel-module and allocator hooks. */
int gflux_kmod_init(void);
int gflux_kmod_init_percpu(void *handler, void *synthetic_handler,
			  int logical_cpu,
			  unsigned long host_fsbase, void *signal_stack,
			  size_t signal_stack_slot_size);
int gflux_kmod_exit_percpu(void);
int gflux_kmod_disable_mmap_hooks(void);
int gflux_malloc_hooks_init(void);
void gflux_malloc_hooks_enable(void);
void gflux_malloc_hooks_disable(void);

/*
 * Register a signal handler that loads the debug library on Ctrl-Z.
 *
 * Shell wrappers should ignore SIGTSTP themselves if they want Ctrl-Z to
 * reach gFlux directly.
 */
void gflux_register_dbg_handler(void);

int gflux_set_fd_limit(unsigned int fd_limit);
int gflux_init_rootfs(void);
int gflux_init_hostfs(void);

/*
 * Allocate and free DMA-capable memory managed by the SPDK integration.
 *
 * Returns NULL on allocation failure.
 */
void *gflux_spdk_dma_malloc(void *hint, size_t size, size_t align, int flags);
void gflux_spdk_dma_free(void *addr, size_t size);

#ifdef __cplusplus
}
#endif

#endif
