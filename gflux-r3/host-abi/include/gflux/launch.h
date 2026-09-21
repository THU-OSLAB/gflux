#ifndef _GFLUX_LAUNCH_H
#define _GFLUX_LAUNCH_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

enum gflux_launch_kind {
	GFLUX_LAUNCH_NATIVE = 0,
	GFLUX_LAUNCH_RUNC_RUN,
};

struct gflux_launch_spec {
	enum gflux_launch_kind kind;
	char *container_id;
	const char *filename;
	char **argv;
	int argc;
	char **extra_envp;
	bool owns_extra_envp;
	bool uses_oci_cfg;
};

bool gflux_launch_should_bootstrap_multiproc(int argc, char **argv);
int gflux_launch_bootstrap_multiproc(char *argv[]);

int gflux_launch_prepare_gflux_cli(struct gflux_launch_spec *spec, int argc,
				 char **argv);
int gflux_launch_ensure_run_cfg_path(void);
int gflux_launch_prepare_runc_container(struct gflux_launch_spec *spec,
				       const char *container_id,
				       const char *bundle_dir,
				       const char *config_path);
int gflux_launch_prepare_runc_run(struct gflux_launch_spec *spec, int argc,
				 char **argv);
int gflux_launch_run(struct gflux_launch_spec *spec);
void gflux_launch_cleanup(struct gflux_launch_spec *spec);

const struct gflux_launch_spec *gflux_launch_get(void);

#ifdef __cplusplus
}
#endif

#endif
