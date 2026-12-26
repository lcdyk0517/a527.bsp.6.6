/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TSP_ROT_H
#define TSP_ROT_H

#include <linux/types.h>

struct device;

struct tsp_rot {
	void *cpu[2];
	dma_addr_t dma[2];
	bool opened;
};

int tsp_rot_link(struct device *dev);
int tsp_rot_init(struct device *dev, struct tsp_rot *rot);
void tsp_rot_fini(struct device *dev, struct tsp_rot *rot);
int tsp_rot_blit(u32 src, u32 dst);

#endif
