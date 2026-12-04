/* SPDX-License-Identifier: GPL-2.0 */
/* Tracepoints: strela:strela_job_done, one event per job that ran on the
 * device, with the cycles its runs took. Read it through tracefs or with
 * `perf record -e strela:strela_job_done`. */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM strela

#if !defined(STRELA_TRACE_H) || defined(TRACE_HEADER_MULTI_READ)
#define STRELA_TRACE_H

#include <linux/tracepoint.h>

#include "strela_job.h"

TRACE_EVENT(strela_job_done,
	TP_PROTO(const struct strela_job *job, u64 ns),
	TP_ARGS(job, ns),
	TP_STRUCT__entry(
		__string(dev, dev_name(job->sdev->drm.dev))
		__field(u64, id)
		__field(u32, runs)
		__field(u64, ns)
		__field(u64, exec)
		__field(u64, stall)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->id = job->base.id;
		__entry->runs = job->run_count;
		__entry->ns = ns;
		__entry->exec = job->exec_cycles;
		__entry->stall = job->stall_cycles;
	),
	TP_printk("dev=%s id=%llu runs=%u ns=%llu exec=%llu stall=%llu",
		  __get_str(dev), __entry->id, __entry->runs, __entry->ns,
		  __entry->exec, __entry->stall)
);

#endif /* STRELA_TRACE_H */

#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH .
#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE strela_trace
#include <trace/define_trace.h>
