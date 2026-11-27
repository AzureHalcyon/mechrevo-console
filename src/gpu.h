// SPDX-License-Identifier: GPL-2.0-only
/* gpu.h - NVIDIA readout + PowerMizer mode (see gpu.c) */
#ifndef MECHREVO_GPU_H
#define MECHREVO_GPU_H

#include <glib.h>

struct gpu_sample {
	int temp_c;
	unsigned int core_mhz, mem_mhz;
	double power_w;		/* current draw */
	double limit_w;		/* default (platform) limit */
	unsigned int util_gpu, util_mem;
	unsigned long long mem_used_mb, mem_total_mb;
};

gboolean gpu_init(void);
gboolean gpu_available(void);
gboolean gpu_power_mode_available(void);
gboolean gpu_sample(struct gpu_sample *out);

void gpu_name(char *buf, size_t len);

int gpu_power_mode_get(void);				/* -1 on error */
gboolean gpu_power_mode_set(gboolean max_performance);

#endif
