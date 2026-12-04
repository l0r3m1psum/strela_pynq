/* SPDX-License-Identifier: GPL-2.0 */
/* Jobs: what a submit turns into, and how the scheduler runs it. */
#ifndef STRELA_JOB_H
#define STRELA_JOB_H

#include <linux/dma-fence.h>
#include <linux/types.h>
#include <linux/xarray.h>

#include <drm/drm_gem.h>
#include <drm/gpu_scheduler.h>

#include "strela_drm.h"
#include "strela_device.h"

/* Job timeout. The exec phase of the old driver waited 500ms, the config phase
 * 5ms; keep the largest and let the reset path sort out the difference. */
#define STRELA_JOB_TIMEOUT_MS 500

enum strela_job_phase {
	STRELA_JOB_PHASE_CONFIG,
	/* The configuration pahse can be splitted in two with one parts that
	 * programs the CGRA with a bitstream and another one that configures
	 * the DMA engines. After execution the DMA engines may be reconfigured
	 * to run again with the same bitstream. This could happen multiple
	 * times until a big tensor has been fully processed. */
	STRELA_JOB_PHASE_EXEC,
};

/* TODO(Diego): create a separate type like drm_strela_binding and
 * drm_strela_strided_binding. */
struct strela_binding {
	struct drm_gem_object *obj;
	u32 offset, count;
};

/* One exec run. The objects are borrowed: the job holds the references. */
struct strela_run {
	struct strela_binding inputs[STRELA_NUM_IO_COLS];
	u32 input_strides[STRELA_NUM_IO_COLS];
	struct strela_binding outputs[STRELA_NUM_IO_COLS];
};

/* A configuration load followed by run_count exec runs. */
struct strela_job {
	struct drm_sched_job base;
	struct strela_device *sdev;

	/* Signalled by the completion interrupt. This is what run_job() hands
	 * back to the scheduler; the fence userspace waits on is the
	 * scheduler's own (base.s_fence->finished).
	 *
	 * Allocated separately, not embedded: the scheduler still holds a
	 * reference to it when free_job() frees the job. With no release op,
	 * the last put frees it through dma_fence_free(). */
	struct dma_fence *hw_fence;

	/* One reference per distinct buffer object the bindings name, keyed
	 * by handle. */
	struct xarray bos; /* set of buffers a job uses */

	struct strela_binding config;   /* the bitstream */
	struct strela_run *runs;        /* DMA confs. */
	u32 run_count;

	/* Protected by sdev->lock: the run on the device and its phase. */
	u32 run; /* Counter for the amount of runs made so far. */
	enum strela_job_phase phase;

	/* For the strela_job_done tracepoint (strela_trace.h), also under
	 * sdev->lock. Kept only when the tracepoint was on as the job started,
	 * so an event never carries part of a job, and the counters cost no
	 * register reads otherwise. */
	bool traced;
	u64 started_ns;
	u64 exec_cycles, stall_cycles;

	/* The id of the run (taken from the run counter) the last timeout found on
	 * the device, to tell a long job that makes progress from a hung one. Only
	 * the timeout handler touches it. */
	u32 run_at_timeout; /* it*/
};

static inline struct strela_job *to_strela_job(struct drm_sched_job *base)
{
	return container_of(base, struct strela_job, base);
}

int strela_job_init(struct strela_device *sdev);
void strela_job_fini(struct strela_device *sdev);

void strela_job_phase_done(struct strela_device *sdev,
			   enum strela_job_phase finished_phase);

int strela_submit_ioctl(struct drm_device *drm, void *data,
			struct drm_file *file_priv);

#endif /* STRELA_JOB_H */
