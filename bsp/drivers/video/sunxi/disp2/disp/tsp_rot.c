// SPDX-License-Identifier: GPL-2.0-only
/* TrimUI Smart Pro: G2D converts landscape KMS frames into portrait DE pages. */
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/dma-mapping.h>
#include <linux/iommu.h>
#include <linux/of_platform.h>
#include <uapi/linux/sunxi-g2d.h>

#include "tsp_rot.h"

#define TSP_WIDTH 1280
#define TSP_HEIGHT 720
#define TSP_BYTES (TSP_WIDTH * TSP_HEIGHT * 4)

/* The legacy BSP exports these to in-kernel clients without a shared header. */
extern int g2d_open(struct inode *inode, struct file *file);
extern int g2d_release(struct inode *inode, struct file *file);
extern int g2d_ioctl_mutex_lock(void);
extern int g2d_ioctl_mutex_unlock(void);
extern int g2d_bsp_blit_h(g2d_blt_h *info);

int tsp_rot_link(struct device *dev)
{
	struct platform_device *pdev;
	struct device_node *node;
	int ret = 0;

	node = of_find_compatible_node(NULL, NULL, "allwinner,sunxi-g2d");
	if (!node)
		return -ENODEV;
	pdev = of_find_device_by_node(node);
	of_node_put(node);
	if (!pdev)
		return -EPROBE_DEFER;

	/*
	 * disp2 normally probes first. Never touch G2D's mutex or clocks
	 * before its probe, and order suspend/resume and removal with it.
	 * Both endpoints must share the same Sunxi DMA address space.
	 */
	device_lock(&pdev->dev);
	if (!device_is_bound(&pdev->dev))
		ret = -EPROBE_DEFER;
	else if (iommu_get_domain_for_dev(dev) != iommu_get_domain_for_dev(&pdev->dev))
		ret = -EXDEV;
	else if (!device_link_add(dev, &pdev->dev, DL_FLAG_AUTOREMOVE_CONSUMER))
		ret = -ENODEV;
	device_unlock(&pdev->dev);
	put_device(&pdev->dev);
	return ret;
}

void tsp_rot_fini(struct device *dev, struct tsp_rot *rot)
{
	unsigned int i;

	if (rot->opened) {
		g2d_release(NULL, NULL);
		rot->opened = false;
	}
	for (i = 0; i < ARRAY_SIZE(rot->cpu); i++) {
		if (rot->cpu[i]) {
			dma_free_coherent(dev, TSP_BYTES, rot->cpu[i], rot->dma[i]);
			rot->cpu[i] = NULL;
		}
	}
}

int tsp_rot_init(struct device *dev, struct tsp_rot *rot)
{
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(rot->cpu); i++) {
		rot->cpu[i] = dma_alloc_coherent(dev, TSP_BYTES, &rot->dma[i], GFP_KERNEL);
		if (!rot->cpu[i]) {
			ret = -ENOMEM;
			goto err;
		}
		if (!rot->dma[i] || rot->dma[i] > U32_MAX - TSP_BYTES + 1) {
			ret = -ERANGE;
			goto err;
		}
	}
	ret = g2d_open(NULL, NULL);
	if (ret)
		goto err;
	rot->opened = true;
	return 0;
err:
	tsp_rot_fini(dev, rot);
	return ret;
}

static g2d_image_enh tsp_image(u32 addr, u32 width, u32 height)
{
	return (g2d_image_enh) {
		.format = G2D_FORMAT_XRGB8888,
		.laddr[0] = addr,
		.width = width, .height = height,
		.clip_rect = { .w = width, .h = height },
		.alpha = 255, .mode = G2D_GLOBAL_ALPHA,
		.use_phy_addr = 1,
	};
}

int tsp_rot_blit(u32 src, u32 dst)
{
	g2d_blt_h info = {
		.flag_h = G2D_ROT_270,
		.src_image_h = tsp_image(src, TSP_WIDTH, TSP_HEIGHT),
		.dst_image_h = tsp_image(dst, TSP_HEIGHT, TSP_WIDTH),
	};
	int ret;

	/* Synchronous: wait for the rotator IRQ before staging a DE flip. */
	ret = g2d_ioctl_mutex_lock();
	if (ret)
		return ret;
	ret = g2d_bsp_blit_h(&info);
	g2d_ioctl_mutex_unlock();
	return ret;
}
