#include <assert.h>
#include <dirent.h>
#include <drm/drm.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/sync_file.h>
#include <poll.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "strela.h"
#include "strela_drm.h"

#include "allocators.c"

#define COUNTOF(x) (sizeof (x) / sizeof *(x))

enum {
	STRELA_DEVICE_MAX = 8,
	STRELA_JOBS_MAX = 16,
	STRELA_KERNEL_MEMORY_SIZE = sizeof (strela_word)*STRELA_KERNEL_SIZE*128,
	STRELA_TENSOR_MEMORY_SIZE = 1024*1024*32,
	CACHELINE_SIZE = 64,
};

enum strela_job_phase {
	STRELA_JOB_FREE,        /* slot not in use */
	STRELA_JOB_SUBMITTED,   /* in the driver */
	STRELA_JOB_DONE,        /* status is final */
};

struct strela_job_slot {
	enum strela_job_phase phase;
	__u32 kernel_offset;    /* of its kernel in the kernels buffer, in words */
	int fence_fd;           /* the job's fence, a sync_file */
	/* Valid when DONE: 1, or the job's negative errno. Per job, so a
	 * timeout does not touch the device's sticky error. */
	int status;
};

struct strela_dev {
	int fd;

	unsigned tensors_bo_handle;
	void *tensors_bo_map;
	unsigned kernels_bo_handle;
	void *kernels_bo_map;

	bool initialized;
	strela_res res;
	/* NULL, or the device whose tensors buffer this one imported: then all
	 * buffers are made, mapped and synced through that one. */
	strela_dev *owner;
	Pool kernel_pool;
	/* Which kernel slots are handed out: the pool keeps its free list inside
	 * the slots themselves, so it cannot tell. */
	bool kernel_allocated[128];
	Free_List buffer_free_list;

	struct strela_job_slot jobs[STRELA_JOBS_MAX];
};

static bool
is_aligned(uintptr_t ptr, size_t align) { return ptr % align == 0; }

/* The kernel has a limit of ACCEL_MAX_MINORS shared with other kind of
 * accelerators. Counting them and opening the n-th, ignoring the unavoidable
 * TOCTOU preoblems, needs to do a linear search in /dev/accel.
 */
static strela_dev devices[STRELA_DEVICE_MAX];

typedef struct accel_fd accel_fd;
struct accel_fd {
	int fd;
	char drm_name[16];
};

static accel_fd
accel_openat(int dirfd, const char *name) {
	// NOTE(Diego): Here it is fine but in general FDs should be initialized to -1
	accel_fd fd = {0};

	fd.fd = openat(dirfd, name, O_RDWR | O_CLOEXEC);
	if (fd.fd == -1) {
		perror("openat");
	}

	/* The kernel does not zero terminate. We set the buffer length to one less
	 * of its actual size to guarantee it. */
	struct drm_version version = {
		.name = fd.drm_name,
		.name_len = sizeof fd.drm_name - 1,
	};

	if (fd.fd != -1 && ioctl(fd.fd, DRM_IOCTL_VERSION, &version) == -1) {
		perror("DRM_IOCTL_VERSION");
		close(fd.fd);
		fd.fd = -1;
	}

	bool has_been_truncated = version.name_len > sizeof fd.drm_name - 1;
	if (has_been_truncated) {
		// TODO: maybe emit warning.
	}

	return fd;
}

typedef struct accel_iter accel_iter;
struct accel_iter {
	DIR *dir;
	int myerrno; /* Stupid errno macro... */
	bool valid;
	const char *ent_name;
};
/* TODO: write an invariant for accel_iter. */

static void
accel_iter_next(accel_iter *iter);

/* TODO: The iterator should take a DIR * as an argument wich shuold be closed
 * outside the loop
 * dir = opendir();
 * for () {}
 * closedir(dir); */
static accel_iter
accel_iter_make() {
	accel_iter iter = {0};
	iter.dir = opendir("/dev/accel");
	bool valid = true;
	if (!iter.dir) {
		valid = false;
		if (errno != ENOENT) {
			perror("opendir(\"/dev/accel\")");
			iter.myerrno = errno;
		} else {
			/* No directory at all means no accel devices, which is not an
			 * error. */
			iter.myerrno = 0;
		}
	}
	iter.valid = valid;

	/* Finishes the initialzation. */
	accel_iter_next(&iter);

	return iter;
}

static bool
accel_iter_is_valid(accel_iter *iter) {
	return iter->valid;
}

static void
accel_iter_close(accel_iter *iter) {
	if (iter->dir) {
		closedir(iter->dir);
		iter->dir = NULL;
		iter->valid = 0;
		iter->ent_name = NULL;
	}
}

static void
accel_iter_next(accel_iter *iter) {
	iter->valid = 0;
	while (iter->dir) {
		errno = 0;
		struct dirent *entry = readdir(iter->dir);
		if (!entry) {
			iter->myerrno = errno;
			if (errno) {
				perror("readdir");
			}
			accel_iter_close(iter);
			break;
		}

		/* Skips '.'' and '..', /dev/accel should only contains back-links and
		 * accel files. */
		if(entry->d_name[0] == '.') {
			continue;
		}

		iter->valid = true;
		iter->ent_name = entry->d_name;
		break;
	}
}

int
strela_dev_count(unsigned *count) {
	*count = 0;

	accel_iter iter = accel_iter_make();
	for (;
		accel_iter_is_valid(&iter);
		accel_iter_next(&iter)) {

		accel_fd fd = accel_openat(dirfd(iter.dir), iter.ent_name);

		if (fd.fd != -1) {
			if (strcmp(STRELA_DRM_NAME, fd.drm_name) == 0) {
				(*count)++;
			}
			close(fd.fd);
		}
	}

	return iter.myerrno ? -1 : 0;
}

void
strela_dev_reset_err(strela_dev *dev) {
	if (dev->initialized) {
		dev->res.errnum = STRELA_ERR_OK;
	}
}

strela_res
strela_dev_get_err(strela_dev *dev) {
	return dev->res;
}

bool
strela_dev_initialized(strela_dev *dev) {
	return dev->initialized;
}

bool
strela_dev_ok(strela_dev *dev) {
	return dev->initialized && dev->res.errnum == STRELA_ERR_OK;
}

/* Kernel submodule ***********************************************************/

strela_kernel
strela_kernel_alloc(strela_dev *dev) {
	/* memset and not = {0}: an initializer need not zero the padding, and
	 * handles are meant to be comparable with memcmp. */
	strela_kernel res;
	memset(&res, 0, sizeof res);
	if (strela_dev_ok(dev)) {
		unsigned char *ptr = pool_alloc(&dev->kernel_pool);
		if (ptr) {
			unsigned handle = ((uintptr_t) ptr - (uintptr_t) dev->kernel_pool.buf)
				/ ((uintptr_t) STRELA_KERNEL_SIZE * (uintptr_t) 4);
			assert(handle < COUNTOF(dev->kernel_allocated));
			assert(!dev->kernel_allocated[handle]);
			dev->kernel_allocated[handle] = true;
			res.valid = true;
			res.handle = handle;
		} else {
			dev->res.errnum = -STRELA_ERR_NO_MEM;
		}
	}
	return res;
}

static void
strela_sync(strela_dev *dev, __u32 handle, __u32 flags, size_t offset_words, size_t words) {
	if (strela_dev_ok(dev) && words != 0) {

		struct drm_strela_gem_sync args = {
			.handle = handle, .flags = flags, .offset = offset_words*sizeof(strela_word), .length = words*sizeof(strela_word),
		};
		if (ioctl(dev->fd, DRM_IOCTL_STRELA_GEM_SYNC, &args) == -1) {
			perror("DRM_IOCTL_STRELA_GEM_SYNC");
			dev->res.errnum = errno;
		}
	}
}

/* The handle names a kernel that is allocated now. A handle kept past its free
 * names a slot that may since have been handed out again, which this cannot
 * tell apart. */
static bool
strela_kernel_is_allocated(strela_dev *dev, strela_kernel kernel) {
	return kernel.valid && kernel.handle < COUNTOF(dev->kernel_allocated)
		&& dev->kernel_allocated[kernel.handle];
}

void
strela_kernel_set(strela_dev *dev, strela_kernel kernel, const uint32_t data[STRELA_KERNEL_SIZE]) {
	if (strela_dev_ok(dev)) {
		if (!strela_kernel_is_allocated(dev, kernel)) {
			dev->res.errnum = -STRELA_ERR_BAD_ARG;
		}
	}

	if (strela_dev_ok(dev)) {
		unsigned char *ptr = dev->kernel_pool.buf + kernel.handle * STRELA_KERNEL_SIZE * 4;
		memcpy(ptr, data, STRELA_KERNEL_SIZE * 4);
		strela_sync(
			dev,
			dev->kernels_bo_handle,
			DRM_STRELA_SYNC_FINI | DRM_STRELA_SYNC_WRITE,
			kernel.handle*STRELA_KERNEL_SIZE,
			STRELA_KERNEL_SIZE
		);
	}
}

// TODO(Diego): reorganize the code in such a way that this forward declarations
// are not needed.
struct strela_job_slot;
static void strela_job_slot_finish(struct strela_job_slot *slot);

/* Never fails. Freeing an invalid handle, what a failed strela_kernel_alloc
 * returns, or a kernel that is not allocated (a double free) does nothing:
 * the slot must not go into the pool twice, or two later allocations would
 * share it. */
void
strela_kernel_free(strela_dev *dev, strela_kernel kernel) {
	if (strela_dev_ok(dev) && strela_kernel_is_allocated(dev, kernel)) {
		dev->kernel_allocated[kernel.handle] = false;

		__u32 offset = kernel.handle * STRELA_KERNEL_SIZE;
		/* A job names its kernel only by offset, and the driver reads the
		 * kernel when the job runs, so the slot cannot be reused while a job
		 * that names it is still in the driver. */
		for (size_t i = 0; i < COUNTOF(dev->jobs); i++) {
			struct strela_job_slot *slot = &dev->jobs[i];
			if (slot->phase != STRELA_JOB_FREE && slot->kernel_offset == offset)
				strela_job_slot_finish(slot);   /* if submitted */
		}
		pool_free(&dev->kernel_pool, dev->kernel_pool.buf + offset * sizeof(strela_word));
	}
}

void
strela_kernel_free_all(strela_dev *dev) {
	if (strela_dev_ok(dev)) {
		for (size_t i = 0; i < COUNTOF(dev->jobs); i++)
			strela_job_slot_finish(&dev->jobs[i]);   /* if submitted */
		memset(dev->kernel_allocated, 0, sizeof dev->kernel_allocated);
		pool_free_all(&dev->kernel_pool);
	}
}

/* Buffer submodule ***********************************************************/

/* strela_dev_ok, for a device that has buffers of its own: a shared device
 * gets BAD_ARG. */
static bool
strela_buffer_dev_ok(strela_dev *dev) {
	if (strela_dev_ok(dev) && dev->owner) {
		dev->res.errnum = -STRELA_ERR_BAD_ARG;
	}
	return strela_dev_ok(dev);
}

static size_t
internal_ptr_to_buffer_offset(strela_dev *dev, const void *ptr) {
	if (!strela_dev_ok(dev)) abort();
	return ((uintptr_t) ptr - (uintptr_t) dev->tensors_bo_map)
		/ (uintptr_t) sizeof (strela_word);
}

strela_buffer
strela_buffer_alloc(strela_dev *dev, size_t size_words) {
	/* See strela_kernel_alloc. */
	strela_buffer res;
	memset(&res, 0, sizeof res);
	if (strela_buffer_dev_ok(dev)) {
		size_t size_bytes = size_words * sizeof (strela_word);
		if (size_bytes >= size_words) {
			/* The minimal unit for cache synchornization (i.e flushing and
			 * invalidation) should be one cache line (usually 64 byte). */
			size_t page_allignment = 64;
			unsigned char *ptr = free_list_alloc(
				&dev->buffer_free_list, size_bytes, page_allignment
			);
			if (ptr) {
				res.valid = true;
				res.size_words = size_words;
				res.offset_words_from_base = internal_ptr_to_buffer_offset(dev, ptr);
			} else {
				dev->res.errnum = -STRELA_ERR_NO_MEM;
			}
		} else {
			dev->res.errnum = -STRELA_ERR_BAD_ARG;
		}
	}
	return res;
}

strela_word *
strela_buffer_to_ptr(strela_dev *dev, strela_buffer buffer) {
	// We do not want to return null pointers and requiring that this function
	// is used only when no error has ever happened is a reasonable request for
	// the programmer.
	if (!buffer.valid || !strela_dev_ok(dev) || dev->owner) abort();
	return (strela_word *) (
		(uintptr_t) dev->tensors_bo_map
		+ (uintptr_t) (buffer.offset_words_from_base*sizeof (strela_word))
	);
}

strela_buffer
strela_buffer_from_ptr(strela_dev *dev, const void *ptr) {
	/* See strela_kernel_alloc. */
	strela_buffer res;
	memset(&res, 0, sizeof res);
	if (strela_buffer_dev_ok(dev)) {
		if ((uintptr_t) dev->tensors_bo_map <= (uintptr_t) ptr
			&& (uintptr_t) ptr < (uintptr_t) dev->tensors_bo_map + STRELA_TENSOR_MEMORY_SIZE) {
			res.valid = true;
			res.offset_words_from_base = internal_ptr_to_buffer_offset(dev, ptr);
			res.size_words = (
				(Free_List_Allocation_Header *)
				((uintptr_t) ptr - sizeof (Free_List_Allocation_Header))
			)->orig_size;
			// We could also check that the pointer is not part of the free list
			// but assuming that the allocation is valid this is the best we can
			// do.
			if (res.size_words % sizeof (strela_word) != 0) abort();
			res.size_words /= sizeof (strela_word);
		}
	}
	return res;
}

void
strela_buffer_set_data(strela_dev *dev, strela_buffer buffer, const strela_word *ptr) {
	if (strela_buffer_dev_ok(dev)) {
		if (!buffer.valid) {
			dev->res.errnum = -STRELA_ERR_BAD_ARG;
		} else {
			strela_word *strela_buf = strela_buffer_to_ptr(dev, buffer);
			memcpy(strela_buf, ptr, buffer.size_words*sizeof (strela_word));
		}
	}
}

void
strela_buffer_get_data(strela_dev *dev, strela_buffer buffer, strela_word *ptr) {
	if (strela_buffer_dev_ok(dev)) {
		if (!buffer.valid) {
			dev->res.errnum = -STRELA_ERR_BAD_ARG;
		} else {
			const strela_word *strela_buf = strela_buffer_to_ptr(dev, buffer);
			memcpy(ptr, strela_buf, buffer.size_words*sizeof (strela_word));
		}
	}
}

// TODO(Diego): it would be nice to have a system to bind buffers to jobs so
// that before freeing buffers we can wait for the job to finish.

void
strela_buffer_free(strela_dev *dev, strela_buffer buffer) {
	if (strela_buffer_dev_ok(dev)) {
		if (!buffer.valid) {
			dev->res.errnum = -STRELA_ERR_BAD_ARG;
		} else {
			free_list_free(&dev->buffer_free_list, strela_buffer_to_ptr(dev, buffer));
		}
	}
}

void
strela_buffer_free_all(strela_dev *dev) {
	/* A shared device has no buffers to free. */
	if (strela_dev_ok(dev) && !dev->owner) {
		free_list_free_all(&dev->buffer_free_list);
	}
}

static void
strela_buffer_sync(
	strela_dev *dev, strela_buffer buffer, __u32 flags, size_t offset, size_t count
) {
	size_t total = STRELA_TENSOR_MEMORY_SIZE / sizeof(strela_word);
	if (strela_buffer_dev_ok(dev)) {
		if (
			!buffer.valid
			|| offset > buffer.size_words
			|| count > buffer.size_words - offset
			|| buffer.offset_words_from_base > total
			|| buffer.size_words > total - buffer.offset_words_from_base
		) {
			dev->res.errnum = -STRELA_ERR_BAD_ARG;
		}
	}

	if (strela_dev_ok(dev)) {
		strela_sync(dev, dev->tensors_bo_handle, flags, buffer.offset_words_from_base + offset, count);
	}
}

void
strela_buffer_flush(
	strela_dev *dev, strela_buffer buffer, size_t offset, size_t count
) {
	enum { CACHELINE_WORDS = CACHELINE_SIZE / sizeof (strela_word) };

	/* Round down and up respectively. */
	size_t mask  = ~(size_t) (CACHELINE_WORDS - 1);
	size_t start = offset & mask;
	size_t end   = (offset + count + CACHELINE_WORDS - 1) & mask;

	if (count != 0) {
		strela_buffer_sync(
			dev, buffer, DRM_STRELA_SYNC_FINI | DRM_STRELA_SYNC_WRITE, start, end - start /* i.e. count */
		);
	}
}

/* Invalidate marks the cache line as empty without writing its contents back to
 * memory. If the line held data the CPU had written but that had not reached
 * memory yet, that data is gone. Hence it is hazardous to invelidate memory of
 * a neighbour. As in Vulkan's vkInvalidateMappedMemoryRanges we disallow this.
 */
void
strela_buffer_inval(
	strela_dev *dev, strela_buffer buffer, size_t offset, size_t count
) {
	if (   !is_aligned(offset * sizeof (strela_word), CACHELINE_SIZE)
		|| !is_aligned(count  * sizeof (strela_word), CACHELINE_SIZE)
	) {
		dev->res.errnum = -STRELA_ERR_BAD_ARG;
	}

	strela_buffer_sync(
		dev, buffer, DRM_STRELA_SYNC_PREP | DRM_STRELA_SYNC_READ, offset, count
	);
}

/* Job summodule **************************************************************/

/* The status of a signalled sync_file: 1, or the job's negative errno
 * (-ECANCELED after a timeout). A failed ioctl gives its negative errno. */
static int
sync_file_status(int fence_fd) {
	struct sync_file_info info = { 0 };
	if (ioctl(fence_fd, SYNC_IOC_FILE_INFO, &info) == -1) {
		perror("SYNC_IOC_FILE_INFO");
		return -errno;
	}
	return info.status;
}

////////////////////////////////////////////////////////////////////////////////
// TODO(Diego): we can use handle 0 as always an invalid job this could simplify
// things?
////////////////////////////////////////////////////////////////////////////////

// TODO(Diego): some system call can fail with EINTR and we should decide how to
// handle that case.

/* Blocks until a submitted job is out of the driver. This is a good thing to
 * avoid jobs to bee still running while doing buffer_free and buffer_alloc
 * since if we don't wait the job may still be reading or writning to this
 * locations. */
static void
strela_job_slot_finish(struct strela_job_slot *slot) {
	if (slot->phase != STRELA_JOB_SUBMITTED)
		return;

	struct pollfd pfd = { .fd = slot->fence_fd, .events = POLLIN };
	/* ENOMEM should be impossible. */
	while (poll(&pfd, 1, -1) == -1) {
		perror("poll");
		abort();      /* cannot know it is safe to release */
	}
	/* A DONE job can still be waited on: strela_kernel_free finishes jobs it
	 * does not release. */
	slot->status = sync_file_status(slot->fence_fd);
	slot->phase = STRELA_JOB_DONE;
}

static void
strela_job_slot_release(strela_dev *dev, struct strela_job_slot *slot) {
	assert(strela_dev_initialized(dev));
	strela_job_slot_finish(slot);
	/* A free slot's fence_fd is -1, but it is phase that says whether the
	 * slot holds an fd. */
	if (slot->phase != STRELA_JOB_FREE) {
		if (close(slot->fence_fd) == -1) {
			perror("close");
			abort();
		}
		memset(slot, 0, sizeof *slot);
		slot->fence_fd = -1;
		slot->phase = STRELA_JOB_FREE;
	}
}

// NOTE(Diego): This makes handles to valid jobs invalid. Right now it is hard
// for me to reason about this. Maybe using "generational handles" can solve this problem
// but it is overkill?
// https://floooh.github.io/2018/06/17/handles-vs-pointers.html
void
strela_job_free_all(strela_dev *dev) {
	if (strela_dev_ok(dev)) {
		for (size_t i = 0; i < COUNTOF(dev->jobs); i++) {
			struct strela_job_slot *slot = &dev->jobs[i];
			// NOTE(Diego): check that the invariant we maintain allows for this.
			strela_job_slot_release(dev, slot);
		}
	}
}

static_assert(STRELA_JOB_CONFS_MAX == DRM_STRELA_MAX_RUNS, "the driver's limit");

strela_job
strela_job_submit(strela_dev *dev, strela_kernel kernel, const strela_conf *confs, size_t len) {
	strela_job res = {0};

	if (strela_dev_ok(dev)) {
		if (!strela_kernel_is_allocated(dev, kernel)
			|| len > STRELA_JOB_CONFS_MAX || (len && !confs)) {
			dev->res.errnum = -STRELA_ERR_BAD_ARG;
		}
	}

	size_t i = 0;
	struct strela_job_slot *job = NULL;
	if (strela_dev_ok(dev)) {
		/* There are better ways of doing this, but this works... */
		for (; i < COUNTOF(dev->jobs); i++) {
			if (dev->jobs[i].phase == STRELA_JOB_FREE) {
				job = &dev->jobs[i];
				break;
			}
		}
	}

	if (strela_dev_ok(dev)) {
		if (!job) {
			dev->res.errnum = -STRELA_ERR_NO_MEM;
		}
	}

	struct drm_strela_run *runs = NULL;
	if (strela_dev_ok(dev) && len) {
		runs = malloc(len * sizeof *runs);
		if (!runs) {
			dev->res.errnum = -STRELA_ERR_NO_MEM;
		}
	}

	__u32 kernel_offset = kernel.handle * STRELA_KERNEL_SIZE;
	if (strela_dev_ok(dev)) {
		__u32 tensors = dev->tensors_bo_handle;

		for (size_t k = 0; k < len; k++) {
			const strela_conf *conf = &confs[k];
			runs[k] = (struct drm_strela_run) {
				.inputs = {
					{ tensors, conf->inp0_offset, conf->inp0_count, conf->inp0_stride },
					{ tensors, conf->inp1_offset, conf->inp1_count, conf->inp1_stride },
					{ tensors, conf->inp2_offset, conf->inp2_count, conf->inp2_stride },
					{ tensors, conf->inp3_offset, conf->inp3_count, conf->inp3_stride },
				},
				.outputs = {
					{ tensors, conf->out0_offset, conf->out0_count },
					{ tensors, conf->out1_offset, conf->out1_count },
					{ tensors, conf->out2_offset, conf->out2_count },
					{ tensors, conf->out3_offset, conf->out3_count },
				},
			};
		}

		struct drm_strela_submit submit = {
			.config = {
				.handle = dev->kernels_bo_handle,
				.offset = kernel_offset,
				.count = STRELA_KERNEL_SIZE,
			},
			.run_count = (__u32) len,
			.runs = (__u64)(uintptr_t) runs,
			.in_fence_fd = -1,
		};

		if (ioctl(dev->fd, DRM_IOCTL_STRELA_SUBMIT, &submit) == -1) {
			perror("DRM_IOCTL_STRELA_SUBMIT");
			dev->res.errnum = errno;
		} else {
			*job = (struct strela_job_slot) {
				.phase = STRELA_JOB_SUBMITTED,
				.kernel_offset = kernel_offset,
				.fence_fd = submit.out_fence_fd,
			};
			res.valid = true;
			res.handle = (unsigned) i;
		}
	}

	free(runs); /* the driver has its own copy */

	return res;
}

static unsigned
phase_singleton(enum strela_job_phase phase) { return 1u << phase; }

static bool
phase_is_in(enum strela_job_phase phase, unsigned bit_set) {
	bool membership_test = !(phase_singleton(phase) & bit_set);
	return membership_test;
}

static struct strela_job_slot *
strela_job_slot_get(strela_dev *dev, strela_job job, unsigned valid_phases_set) {
	struct strela_job_slot *slot = NULL;
	if (strela_dev_ok(dev)) {
		if (!job.valid || job.handle >= COUNTOF(dev->jobs)
			|| phase_is_in(dev->jobs[job.handle].phase, valid_phases_set)) {
			dev->res.errnum = -STRELA_ERR_BAD_ARG;
		} else {
			slot = &dev->jobs[job.handle];
		}
	}
	assert((bool) slot == strela_dev_ok(dev));
	return slot;
}

void
strela_job_free(strela_dev *dev, strela_job job) {
	unsigned all_phases = (unsigned)-1;
	struct strela_job_slot *slot = strela_job_slot_get(dev, job, all_phases);

	if (strela_dev_ok(dev)) {
		strela_job_slot_release(dev, slot);
	}
}

/* Waits up to timeout_ms (0: just look, -1: forever). */
static void
strela_job_update(strela_dev *dev, struct strela_job_slot *slot, int timeout_ms) {
	assert(slot->phase != STRELA_JOB_FREE);
	if (slot->phase != STRELA_JOB_DONE) {
		struct pollfd pfd = { .fd = slot->fence_fd, .events = POLLIN };
		int ready = poll(&pfd, 1, timeout_ms);
		if (ready == -1) {
			if (errno != EINTR) {
				perror("poll");
				dev->res.errnum = errno;
			} else {
				/* EINTR: still pending, the caller may retry */
			}
		} else if (ready == 0){
			/* still running */
		} else {
			struct sync_file_info info = { 0 };
			if (ioctl(slot->fence_fd, SYNC_IOC_FILE_INFO, &info) == -1) {
				perror("SYNC_IOC_FILE_INFO");
				dev->res.errnum = errno;
			} else {
				slot->status = info.status;   /* 1, or the job's negative errno */
				slot->phase = STRELA_JOB_DONE;
			}
		}
	}
}

strela_job_state
strela_job_wait(strela_dev *dev, strela_job job, int timeout_ms) {
	struct strela_job_slot *slot = strela_job_slot_get(
		dev, job,
		phase_singleton(STRELA_JOB_SUBMITTED) | phase_singleton(STRELA_JOB_DONE)
	);

	if (strela_dev_ok(dev)) {
		strela_job_update(dev, slot, timeout_ms);
	}

	strela_job_state state = STRELA_JOB_FAILED;
	if (strela_dev_ok(dev)) {
		if (slot->phase != STRELA_JOB_DONE)
			state = STRELA_JOB_PENDING;
		else
			state = slot->status > 0 ? STRELA_JOB_OK : STRELA_JOB_FAILED;
	}

	return state;
}

/* Device submodule ***********************************************************/

static void
strela_dev_deinit_internal(
	void *tensors_base, size_t tensors_size,
	void *kernels_base, size_t kernels_size,
	int device_fd
) {
	/* Closing the fd after removing the mappings releases both buffer handles.
	 */
	const char *munmap_err_msg = "munmap(2) can only fail because it was passed"
		" bad arguments (EINVAL). This is non recoverable programmer error.";
	if (tensors_base != NULL && tensors_base != MAP_FAILED) {
		if (munmap(tensors_base, tensors_size) == -1) {
			perror(munmap_err_msg);
			abort();
		}
	}
	if (kernels_base != NULL && kernels_base != MAP_FAILED) {
		if (munmap(kernels_base, kernels_size) == -1) {
			perror(munmap_err_msg);
			abort();
		}
	}
	/* TODO(Diego): in twothoussand-never handle EINTR. */
	if (device_fd != -1) {
		if (close(device_fd) == -1) {
			perror("close(2) can only fail because it was passed a bad argument"
				"(EINVAL). This is a not recoverable programmer error.");
			abort();
		}
	}
}

/* Opens the `which`-th STRELA in /dev/accel, or returns -1. */
static int
strela_open(unsigned which) {
	unsigned count = 0;
	for (accel_iter iter = accel_iter_make();
		accel_iter_is_valid(&iter);
		accel_iter_next(&iter)) {

		accel_fd afd = accel_openat(dirfd(iter.dir), iter.ent_name);

		if (afd.fd != -1) {
			if (strcmp(STRELA_DRM_NAME, afd.drm_name) == 0) {
				if (count++ == which) {
					accel_iter_close(&iter);
					return afd.fd;
				}
			}
			close(afd.fd);
		}
	}
	return -1;
}

/* Imports `owner`'s tensors buffer on `fd` through PRIME. Returns 0, or -1
 * with errno set. */
static int
strela_import_tensors(int fd, strela_dev *owner, __u32 *handle) {
	struct drm_prime_handle export = {
		.handle = owner->tensors_bo_handle,
		.flags = DRM_CLOEXEC,
		.fd = -1,
	};
	if (ioctl(owner->fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &export) == -1) {
		perror("DRM_IOCTL_PRIME_HANDLE_TO_FD");
		return -1;
	}
	struct drm_prime_handle import = { .fd = export.fd };
	int ret = ioctl(fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &import);
	int saved_errno = errno;
	if (ret == -1) {
		perror("DRM_IOCTL_PRIME_FD_TO_HANDLE");
	}
	/* The imported handle keeps the dma-buf alive. */
	close(export.fd);
	errno = saved_errno;
	*handle = import.handle;
	return ret;
}

strela_dev *
strela_dev_init(unsigned which_strela, strela_dev *owner) {
	if (which_strela >= STRELA_DEVICE_MAX) {
		/* We consider this an unrecoverable programmer error. Otherwise it
		 * becomes cumbersome to handle this corner case. */
		abort();
	}

	/* We have to pick this and not the accel file index because if it is not
	 * present we need to return an error.  */
	strela_dev *dev = &devices[which_strela];

	if (dev->initialized && dev->owner != owner) {
		/* The tensors buffer it has cannot become another one. */
		dev->res.errnum = -STRELA_ERR_BAD_ARG;
		return dev;
	}

	dev->res.errnum = STRELA_ERR_OK;

	if (!dev->initialized) {
		if (owner && (owner == dev || !owner->initialized || owner->owner)) {
			dev->res.errnum = -STRELA_ERR_BAD_ARG;
			return dev;
		}

		int fd = strela_open(which_strela);
		if (fd == -1) {
			errno = ENODEV;
			perror("STRELA device not found");
			dev->res.errnum = errno;
		}

		// TODO: rename DRM_IOCTL_STRELA_GEM_NEW to DRM_IOCTL_STRELA_CREATE_BO
		// to have a similar name to the Rocket driver.

		struct drm_strela_gem_new gem_new_kernels_args = {
			.size = STRELA_KERNEL_MEMORY_SIZE
		};
		if (dev->res.errnum == STRELA_ERR_OK) {
			if (ioctl(fd, DRM_IOCTL_STRELA_GEM_NEW, &gem_new_kernels_args) == -1) {
				perror("DRM_IOCTL_STRELA_GEM_NEW");
				dev->res.errnum = errno;
			}
		}

		void *kernels_pool_base = NULL;
		if (dev->res.errnum == STRELA_ERR_OK) {
			kernels_pool_base = mmap(
				NULL, gem_new_kernels_args.size, PROT_READ | PROT_WRITE,
				MAP_SHARED, fd, gem_new_kernels_args.offset);
			if (kernels_pool_base == MAP_FAILED) {
				perror("mmap");
				dev->res.errnum = errno;
			}
		}

		/* A shared device names its owner's tensors buffer and never maps
		 * it: buffers are the owner's business. */
		struct drm_strela_gem_new gem_new_tensors_args = {
			.size = STRELA_TENSOR_MEMORY_SIZE,
		};
		if (dev->res.errnum == STRELA_ERR_OK) {
			if (owner) {
				if (strela_import_tensors(fd, owner, &gem_new_tensors_args.handle) == -1) {
					dev->res.errnum = errno;
				}
			} else if (ioctl(fd, DRM_IOCTL_STRELA_GEM_NEW, &gem_new_tensors_args) == -1) {
				perror("DRM_IOCTL_STRELA_GEM_NEW");
				dev->res.errnum = errno;
			}
		}

		void *tensors_free_list_base = NULL;
		if (dev->res.errnum == STRELA_ERR_OK && !owner) {
			tensors_free_list_base = mmap(
				NULL, gem_new_tensors_args.size, PROT_READ | PROT_WRITE,
				MAP_SHARED, fd, gem_new_tensors_args.offset
			);
			if (tensors_free_list_base == MAP_FAILED) {
				perror("mmap");
				dev->res.errnum = errno;
			}
		}

		if (dev->res.errnum == STRELA_ERR_OK) {
			dev->fd = fd;
			dev->initialized = true;
			dev->owner = owner;
			dev->tensors_bo_handle = gem_new_tensors_args.handle;
			dev->tensors_bo_map = tensors_free_list_base;
			dev->kernels_bo_handle = gem_new_kernels_args.handle;
			dev->kernels_bo_map = kernels_pool_base;
			pool_init(
				&dev->kernel_pool,
				dev->kernels_bo_map,
				STRELA_KERNEL_MEMORY_SIZE,
				sizeof (strela_word)*STRELA_KERNEL_SIZE,
				sizeof (strela_word)
			);
			if (!owner) {
				free_list_init(
					&dev->buffer_free_list,
					dev->tensors_bo_map,
					STRELA_TENSOR_MEMORY_SIZE
				);
			}
			/* This should not be needed but we do it just in case... */
			memset(dev->jobs, 0, sizeof dev->jobs);
			for (size_t i = 0; i < COUNTOF(dev->jobs); i++) {
				dev->jobs[i].fence_fd = -1;
			}
		} else {
			assert(!dev->initialized);
			strela_dev_deinit_internal(
				tensors_free_list_base, STRELA_TENSOR_MEMORY_SIZE,
				kernels_pool_base, STRELA_KERNEL_MEMORY_SIZE,
				fd
			);
		}
	}

	if (dev->initialized) {
		assert(dev->res.errnum == STRELA_ERR_OK);
		strela_job_free_all(dev);
		/* There is a bit of work duplication with pool_init nad free_list_init,
		 * the compiler should remove it but a better architecture would be nice.
		 */
		strela_buffer_free_all(dev);
		strela_kernel_free_all(dev);
	}

	/* The device has an error iff it is not initialized. */
	assert((bool) dev->res.errnum == (bool) !dev->initialized);

	return dev;
}

void
strela_dev_deinit(strela_dev *dev) {
	if (dev->initialized) {
		strela_job_free_all(dev);
		strela_dev_deinit_internal(
			dev->tensors_bo_map, STRELA_TENSOR_MEMORY_SIZE,
			dev->kernels_bo_map, STRELA_KERNEL_MEMORY_SIZE,
			dev->fd
		);
		/* No need to free_all the allocators. */
	}
	memset(dev, 0, sizeof *dev);
}
