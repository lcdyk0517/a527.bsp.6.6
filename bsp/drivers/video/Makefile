# SPDX-License-Identifier: GPL-2.0
# Makefile for the Linux video drivers.
# 5 Aug 1999, James Simmons, <mailto:jsimmons@users.sf.net>
# Rewritten to use lists instead of if-statements.

# Each configuration option enables a list of files.

ifeq ($(CONFIG_AW_DISP2_A133_KMS_ONLY),y)
obj-y += sunxi/
else
obj-$(CONFIG_FB)                  += sunxi/
endif

