#ifndef _UTILS_FS_H
#define _UTILS_FS_H

#include <gflux/base.h>
#include <utils/base.h>

/*
 * Directory iteration state used by gFlux's userspace directory helpers.
 *
 * The backing buffer stores raw getdents64 output and is intentionally opaque
 * to callers.
 */
struct gflux_dir {
	int fd;
	char buf[1024];
	char *pos;
	int len;
};

struct gflux_mount_spec {
	const char *source;
	const char *target;
	const char *type;
	const char *data;
	gflux_mode_t mode;
	unsigned long flags;
};

/* Open a directory by path and return a reusable gFlux directory iterator. */
struct gflux_dir *gflux_opendir(const char *path, int *err);

/* Adopt an existing fd as a gFlux directory iterator. */
struct gflux_dir *gflux_fdopendir(int fd, int *err);

/* Reset iteration so the next gflux_readdir() returns the first entry again. */
void gflux_rewinddir(struct gflux_dir *dir);

/* Close a directory iterator and release its host-side resources. */
int gflux_closedir(struct gflux_dir *dir);

/*
 * Read the next directory entry.
 *
 * Returns NULL on end-of-stream or error. Call gflux_errdir() to tell those
 * cases apart.
 */
struct gflux_linux_dirent64 *gflux_readdir(struct gflux_dir *dir);

/* Remove a directory tree recursively. */
int gflux_removedir(const char *path);

/* Retrieve the error recorded by the last gflux_readdir() call. */
int gflux_errdir(struct gflux_dir *dir);

/* Return the underlying gFlux file descriptor backing the iterator. */
int gflux_dirfd(struct gflux_dir *dir);

/*
 * Mount a pseudo filesystem such as proc or sys.
 *
 * Returns 0 on success, 1 if the mount already exists, or a negative error.
 */
int gflux_mount_fs(char *fstype);

/* Recursively create a directory path inside the gFlux filesystem. */
int gflux_mkdir_p(const char *path, gflux_mode_t mode);

/* Ensure the target exists, then perform the mount. */
int gflux_mount_with_mkdir(const struct gflux_mount_spec *mount);

/* Shared default for hostfs mounts: read-only unless explicitly enabled. */
unsigned long gflux_hostfs_mount_flags(void);

#endif /* _UTILS_FS_H */
