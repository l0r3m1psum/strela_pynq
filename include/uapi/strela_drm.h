/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/* UAPI for the STRELA accel driver (driver/strela_drv.c).
 *
 * Shared by the driver and userspace.
 *
 * TODO: move to include/uapi/drm/strela_drm.h if the driver ever goes in-tree.
 */
#ifndef STRELA_DRM_H
#define STRELA_DRM_H

#include <drm/drm.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* Four input and four output columns. */
#define STRELA_NUM_IO_COLS 4

/* Size of a STRELA word in bytes; mirrors the old strela_ioctl.h, which this
 * UAPI replaces. All offsets and counts below are in words. */
#ifndef STRELA_WORD_SIZE
#define STRELA_WORD_SIZE 4
#endif

/* Allocate a contiguous buffer object. Returns a handle and the fake mmap
 * offset to pass to mmap(2). */
struct drm_strela_gem_new {
	__u64 size;
	__u32 flags;    /* must be 0 */
	__u32 handle;   /* out */
	__u64 offset;   /* out: mmap offset */
};

/* Taken from include/uapi/linux/dma-buf.h */
#define DRM_STRELA_SYNC_READ  (1 << 0)
#define DRM_STRELA_SYNC_WRITE (2 << 0)
#define DRM_STRELA_SYNC_RW    (DRM_STRELA_SYNC_READ | DRM_STRELA_SYNC_WRITE)
#define DRM_STRELA_SYNC_PREP  (0 << 2)
#define DRM_STRELA_SYNC_FINI  (1 << 2)

#define DRM_STRELA_SYNC_VALID_FLAGS_MASK \
	(DRM_STRELA_SYNC_RW | DRM_STRELA_SYNC_FINI)

struct drm_strela_gem_sync {
	__u32 handle;
	__u32 flags;
	__u64 offset;
	__u64 length;
};

struct drm_strela_binding {
	__u32 handle;
	__u32 offset; /* In STRELA words. */
	__u32 count; /* In STRELA words. */
};

struct drm_strela_strided_binding {
	__u32 handle;
	__u32 offset; /* In STRELA words. */
	__u32 count; /* In STRELA words. */
	__u32 stride; /* In STRELA words. */
};

/* One exec run: the DMA configuration of the four input and output columns. */
struct drm_strela_run {
	struct drm_strela_strided_binding inputs[STRELA_NUM_IO_COLS];
	struct drm_strela_binding outputs[STRELA_NUM_IO_COLS];
};

/* Bounds what one submit makes the kernel allocate. */
#define DRM_STRELA_MAX_RUNS 16384

/* Submit one job: load config once, then execute every run.
 *
 * Each run reprograms only the I/O columns, so a dispatch with many workgroups
 * costs one submit, one configuration load and one fence.
 *
 * The job times out when no run finishes within the driver's timeout, so a
 * long batch of short runs is fine. A run that fails cancels the rest of the
 * job.
 *
 * Fences are sync_file fds. The job's fence signals after the last run and is
 * returned as a new fd (close-on-exec) in out_fence_fd: poll(2) it, then read
 * the job's status, 1 or a negative errno, with SYNC_IOC_FILE_INFO. Closing it
 * is all the cleanup there is. An fd works on any device, so a job can wait on
 * another job anywhere by passing that job's fence as in_fence_fd; the
 * submitter keeps its own fd.
 *
 * A submit succeeds or fails as a whole: on error no job of it is running and
 * out_fence_fd is -1.
 */
struct drm_strela_submit {
	struct drm_strela_binding config;
	__u32 run_count;        /* at most DRM_STRELA_MAX_RUNS */
	__u64 runs;             /* user pointer to run_count drm_strela_run */
	__s32 in_fence_fd;      /* run once this fence signals, or -1 */
	__s32 out_fence_fd;     /* out: the completion fence */
};

#define DRM_STRELA_GEM_NEW  0x00
#define DRM_STRELA_GEM_SYNC 0x01
#define DRM_STRELA_SUBMIT   0x02

#define DRM_IOCTL_STRELA_GEM_NEW                                               \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_STRELA_GEM_NEW, struct drm_strela_gem_new)
#define DRM_IOCTL_STRELA_GEM_SYNC                                              \
	DRM_IOW(DRM_COMMAND_BASE + DRM_STRELA_GEM_SYNC, struct drm_strela_gem_sync)
#define DRM_IOCTL_STRELA_SUBMIT                                                \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_STRELA_SUBMIT, struct drm_strela_submit)

#if defined(__cplusplus)
}
#endif

#endif /* STRELA_DRM_H */
