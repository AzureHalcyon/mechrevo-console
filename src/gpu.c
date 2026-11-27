// SPDX-License-Identifier: GPL-2.0-only
/*
 * gpu.c - NVIDIA readout and power mode for the MECHREVO panel
 *
 * Two different kernel/user interfaces, both in-process:
 *   - NVML (libnvidia-ml.so.1) for temperature / clocks / power / memory /
 *     utilisation.  dlopen()ed so the panel still starts without the driver.
 *   - NV-CONTROL (libXNVCtrl.so.0, X extension) for the PowerMizer mode, which
 *     is the closest Linux equivalent of the vendor's "graphics power
 *     management mode" (NVAPI on Windows).  nvidia-smi refuses -pl on this
 *     laptop and the real TGP switch lives in the EC/NPCF path on Windows.
 */
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

#include <X11/Xlib.h>

#include "gpu.h"

/* ---------------------------------------------------------------- NVML ABI */
/* Kept local: the panel only needs a handful of calls, and dlopen() means no
 * build-time dependency on the CUDA headers. */

typedef int nvmlReturn_t;

typedef struct nvmlDevice_st *nvmlDevice_t;

typedef struct {
	unsigned int gpu;
	unsigned int memory;
} nvmlUtilization_t;

typedef struct {
	unsigned long long total;
	unsigned long long free;
	unsigned long long used;
} nvmlMemory_t;

#define NVML_SUCCESS 0
#define NVML_ERROR_GPU_IS_LOST 3	/* enum nvmlReturn_enum */
#define NVML_TEMPERATURE_GPU 0
#define NVML_CLOCK_GRAPHICS 0
#define NVML_CLOCK_MEM 2

static void *nvml;
static nvmlDevice_t nvml_dev;
static nvmlReturn_t (*p_nvmlInit)(void);
static nvmlReturn_t (*p_nvmlDeviceGetHandleByIndex)(unsigned int, nvmlDevice_t *);
static nvmlReturn_t (*p_nvmlDeviceGetTemperature)(nvmlDevice_t, int, unsigned int *);
static nvmlReturn_t (*p_nvmlDeviceGetClockInfo)(nvmlDevice_t, int, unsigned int *);
static nvmlReturn_t (*p_nvmlDeviceGetPowerUsage)(nvmlDevice_t, unsigned int *);
static nvmlReturn_t (*p_nvmlDeviceGetPowerManagementDefaultLimit)(nvmlDevice_t, unsigned int *);
static nvmlReturn_t (*p_nvmlDeviceGetUtilizationRates)(nvmlDevice_t, nvmlUtilization_t *);
static nvmlReturn_t (*p_nvmlDeviceGetMemoryInfo)(nvmlDevice_t, nvmlMemory_t *);
static nvmlReturn_t (*p_nvmlDeviceGetName)(nvmlDevice_t, char *, unsigned int);
static nvmlReturn_t (*p_nvmlShutdown)(void);

/* ------------------------------------------------------------- NV-CONTROL */
/* values from NVCtrl.h (nvidia-settings 510 / 595) */
#define NV_CTRL_TARGET_TYPE_GPU 1
#define NV_CTRL_GPU_POWER_MIZER_MODE 334
#define NV_CTRL_GPU_POWER_MIZER_MODE_PREFER_MAXIMUM_PERFORMANCE 1
#define NV_CTRL_GPU_POWER_MIZER_MODE_AUTO 2

static void *nvctrl;
static Display *dpy;
static int screen;
static int nvctrl_ok;
static Bool (*p_XNVCTRLQueryExtension)(Display *, int *, int *);
static Bool (*p_XNVCTRLQueryTargetAttribute)(Display *, int, int, unsigned int,
					    unsigned int, int *);
static Bool (*p_XNVCTRLSetTargetAttribute)(Display *, int, int, unsigned int,
					   unsigned int, int);

/* The driver can be reloaded under us (module unload on resume, nvidia
 * update); NVML then keeps returning NVML_ERROR_GPU_IS_LOST on a dead handle. */
static gint64 nvml_retry_at;

static void nvml_reset(void)
{
	if (!nvml)
		return;
	if (nvml_dev && p_nvmlShutdown)
		p_nvmlShutdown();
	dlclose(nvml);
	nvml = NULL;
	nvml_dev = NULL;
}

static void load_nvml(void)
{
	const char *names[] = { "libnvidia-ml.so.1", "libnvidia-ml.so", NULL };

	if (nvml && nvml_dev)
		return;
	if (nvml && !nvml_dev) {
		if (p_nvmlDeviceGetHandleByIndex(0, &nvml_dev) != NVML_SUCCESS) {
			nvml_dev = NULL;
			nvml_reset();
		}
		return;
	}
	for (int i = 0; names[i] && !nvml; i++)
		nvml = dlopen(names[i], RTLD_NOW);
	if (!nvml)
		return;

	p_nvmlInit = (void *)dlsym(nvml, "nvmlInit_v2");
	p_nvmlDeviceGetHandleByIndex = (void *)dlsym(nvml, "nvmlDeviceGetHandleByIndex_v2");
	p_nvmlDeviceGetTemperature = (void *)dlsym(nvml, "nvmlDeviceGetTemperature");
	p_nvmlDeviceGetClockInfo = (void *)dlsym(nvml, "nvmlDeviceGetClockInfo");
	p_nvmlDeviceGetPowerUsage = (void *)dlsym(nvml, "nvmlDeviceGetPowerUsage");
	p_nvmlDeviceGetPowerManagementDefaultLimit =
		(void *)dlsym(nvml, "nvmlDeviceGetPowerManagementDefaultLimit");
	p_nvmlDeviceGetUtilizationRates = (void *)dlsym(nvml, "nvmlDeviceGetUtilizationRates");
	p_nvmlDeviceGetMemoryInfo = (void *)dlsym(nvml, "nvmlDeviceGetMemoryInfo");
	p_nvmlDeviceGetName = (void *)dlsym(nvml, "nvmlDeviceGetName");
	p_nvmlShutdown = (void *)dlsym(nvml, "nvmlShutdown");

	/* every pointer used later must be resolved here: gpu_sample() calls
	 * them unconditionally and a missing symbol would jump through NULL */
	if (!p_nvmlInit || !p_nvmlDeviceGetHandleByIndex || !p_nvmlShutdown ||
	    !p_nvmlDeviceGetTemperature || !p_nvmlDeviceGetClockInfo ||
	    !p_nvmlDeviceGetPowerUsage ||
	    !p_nvmlDeviceGetPowerManagementDefaultLimit ||
	    !p_nvmlDeviceGetUtilizationRates || !p_nvmlDeviceGetMemoryInfo ||
	    !p_nvmlDeviceGetName) {
		fprintf(stderr, "nvml: missing symbols (%s)\n", dlerror() ?: "?");
		dlclose(nvml);
		nvml = NULL;
		return;
	}
	if (p_nvmlInit() != NVML_SUCCESS) {
		fprintf(stderr, "nvml: init failed (driver not loaded?)\n");
		dlclose(nvml);
		nvml = NULL;
		return;
	}
	if (p_nvmlDeviceGetHandleByIndex(0, &nvml_dev) != NVML_SUCCESS) {
		p_nvmlShutdown();
		dlclose(nvml);
		nvml = NULL;
		nvml_dev = NULL;
	}
}

static void load_nvctrl(void)
{
	if (nvctrl || nvctrl_ok < 0)
		return;
	nvctrl = dlopen("libXNVCtrl.so.0", RTLD_NOW);
	if (!nvctrl) {
		nvctrl_ok = -1;
		return;
	}
	p_XNVCTRLQueryExtension = (void *)dlsym(nvctrl, "XNVCTRLQueryExtension");
	p_XNVCTRLQueryTargetAttribute = (void *)dlsym(nvctrl, "XNVCTRLQueryTargetAttribute");
	p_XNVCTRLSetTargetAttribute = (void *)dlsym(nvctrl, "XNVCTRLSetTargetAttribute");
	if (!p_XNVCTRLQueryExtension || !p_XNVCTRLQueryTargetAttribute ||
	    !p_XNVCTRLSetTargetAttribute) {
		nvctrl_ok = -1;
		return;
	}

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		nvctrl_ok = -1;
		return;
	}
	screen = DefaultScreen(dpy);
	int event = 0, error = 0;

	if (!p_XNVCTRLQueryExtension(dpy, &event, &error)) {
		XCloseDisplay(dpy);
		dpy = NULL;
		nvctrl_ok = -1;
		return;
	}
	nvctrl_ok = 1;
}

gboolean gpu_init(void)
{
	load_nvml();
	load_nvctrl();
	return nvml != NULL && nvml_dev != NULL;
}

gboolean gpu_available(void)
{
	return nvml != NULL && nvml_dev != NULL;
}

gboolean gpu_power_mode_available(void)
{
	return nvctrl_ok > 0;
}

int gpu_power_mode_get(void)
{
	int value = -1;

	load_nvctrl();
	if (nvctrl_ok <= 0)
		return -1;
	if (!p_XNVCTRLQueryTargetAttribute(dpy, NV_CTRL_TARGET_TYPE_GPU, 0, 0,
					   NV_CTRL_GPU_POWER_MIZER_MODE, &value))
		return -1;
	return value;
}

gboolean gpu_power_mode_set(gboolean max_performance)
{
	int value = max_performance ? NV_CTRL_GPU_POWER_MIZER_MODE_PREFER_MAXIMUM_PERFORMANCE
				    : NV_CTRL_GPU_POWER_MIZER_MODE_AUTO;

	load_nvctrl();
	if (nvctrl_ok <= 0)
		return FALSE;
	p_XNVCTRLSetTargetAttribute(dpy, NV_CTRL_TARGET_TYPE_GPU, 0, 0,
				    NV_CTRL_GPU_POWER_MIZER_MODE, value);
	return gpu_power_mode_get() == value;
}

void gpu_name(char *buf, size_t len)
{
	char name[96];

	buf[0] = 0;
	if (!nvml || !nvml_dev || !p_nvmlDeviceGetName)
		return;
	if (p_nvmlDeviceGetName(nvml_dev, name, sizeof(name)) != NVML_SUCCESS)
		return;
	name[sizeof(name) - 1] = 0;
	snprintf(buf, len, "%s", name);
}

gboolean gpu_sample(struct gpu_sample *out)
{
	unsigned int t = 0, clk = 0, mclk = 0, mw = 0, limit = 0;
	nvmlUtilization_t util;
	nvmlMemory_t mem;
	int rc;

	memset(out, 0, sizeof(*out));
	if (!nvml || !nvml_dev) {
		gint64 now = g_get_monotonic_time();

		if (now < nvml_retry_at)
			return FALSE;
		nvml_retry_at = now + 30 * G_TIME_SPAN_SECOND;
		load_nvml();
		if (!nvml || !nvml_dev)
			return FALSE;
	}

	rc = p_nvmlDeviceGetTemperature(nvml_dev, NVML_TEMPERATURE_GPU, &t);
	if (rc != NVML_SUCCESS) {
		if (rc == NVML_ERROR_GPU_IS_LOST)
			nvml_reset();
		return FALSE;
	}
	out->temp_c = (int)t;

	if (p_nvmlDeviceGetClockInfo(nvml_dev, NVML_CLOCK_GRAPHICS, &clk) == NVML_SUCCESS)
		out->core_mhz = clk;
	if (p_nvmlDeviceGetClockInfo(nvml_dev, NVML_CLOCK_MEM, &mclk) == NVML_SUCCESS)
		out->mem_mhz = mclk;
	if (p_nvmlDeviceGetPowerUsage(nvml_dev, &mw) == NVML_SUCCESS)
		out->power_w = mw / 1000.0;
	if (p_nvmlDeviceGetPowerManagementDefaultLimit(nvml_dev, &limit) == NVML_SUCCESS)
		out->limit_w = limit / 1000.0;
	if (p_nvmlDeviceGetUtilizationRates(nvml_dev, &util) == NVML_SUCCESS) {
		out->util_gpu = util.gpu;
		out->util_mem = util.memory;
	}
	if (p_nvmlDeviceGetMemoryInfo(nvml_dev, &mem) == NVML_SUCCESS) {
		out->mem_used_mb = mem.used >> 20;
		out->mem_total_mb = mem.total >> 20;
	}
	return TRUE;
}
