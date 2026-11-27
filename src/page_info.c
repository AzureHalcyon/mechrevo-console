// SPDX-License-Identifier: GPL-2.0-only
/* page_info.c - mechrevo-panel: device page (system information) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <gtk/gtk.h>

#include "ui.h"
#include "gpu.h"

static char *read_sys(const char *path);
static void cpu_model_name(char *out, size_t len);

GtkWidget *build_info(void)
{
	GtkWidget *box = page_box();
	GtkWidget *table = info_table();
	char buf[128];
	int row = 0;

	table_heading(table, row++, "系统信息");
	info_row(table, row++, "型号", read_sys("/sys/class/dmi/id/product_name"));
	info_row(table, row++, "板号", read_sys("/sys/class/dmi/id/board_name"));
	cpu_model_name(buf, sizeof(buf));
	info_row(table, row++, "处理器", buf);
	gpu_name(buf, sizeof(buf));
	info_row(table, row++, "显卡", buf[0] ? buf : "—");
	info_row(table, row++, "硬盘 1", read_sys("/sys/class/nvme/nvme0/model"));
	info_row(table, row++, "硬盘 2", read_sys("/sys/class/nvme/nvme1/model"));
	info_row(table, row++, "BIOS", read_sys("/sys/class/dmi/id/bios_version"));
	info_row(table, row++, "EC 固件", read_sys("/sys/class/dmi/id/ec_firmware_release"));
	{
		GtkWidget *sep = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);

		gtk_widget_set_margin_top(sep, 8);
		gtk_widget_set_margin_bottom(sep, 4);
		gtk_grid_attach(GTK_GRID(table), sep, 0, row++, 2, 1);
	}
	table_heading(table, row++, "系统监控");
	ui.mon_cpu_temp = info_row(table, row++, "处理器温度", "—");
	ui.mon_cpu_clock = info_row(table, row++, "处理器频率", "—");
	ui.mon_cpu_util = info_row(table, row++, "处理器利用率", "—");
	table_rule(table, row++);
	ui.mon_mem = info_row(table, row++, "内存占用", "—");
	ui.mon_ram_temp = info_row(table, row++, "内存温度", "—");
	table_rule(table, row++);
	ui.mon_disk_temp = info_row(table, row++, "硬盘温度 1 / 2", "—");
	table_rule(table, row++);
	ui.mon_fan = info_row(table, row++, "风扇转速", "—");
	table_rule(table, row++);
	ui.gpu_temp = info_row(table, row++, "显卡温度", "—");
	ui.gpu_clock = info_row(table, row++, "显卡频率 核心 / 显存", "—");
	ui.gpu_power = info_row(table, row++, "显卡功耗 当前 / 上限", "—");
	ui.gpu_mem = info_row(table, row++, "显存占用", "—");
	ui.gpu_util = info_row(table, row++, "显卡利用率", "—");
	gtk_box_append(GTK_BOX(box), table);
	return box;
}

static char *read_sys(const char *path)
{
	static char buf[128];
	FILE *f = fopen(path, "r");

	snprintf(buf, sizeof(buf), "—");
	if (f) {
		if (fgets(buf, sizeof(buf), f))
			buf[strcspn(buf, "\n")] = 0;
		fclose(f);
	}
	return buf;
}

static void cpu_model_name(char *out, size_t len)
{
	FILE *f = fopen("/proc/cpuinfo", "r");
	char line[256];

	snprintf(out, len, "—");
	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		char *colon;

		if (strncmp(line, "model name", 10))
			continue;
		colon = strchr(line, ':');
		if (!colon)
			continue;
		snprintf(out, len, "%s", colon + 2);
		out[strcspn(out, "\n")] = 0;
		break;
	}
	fclose(f);
}
