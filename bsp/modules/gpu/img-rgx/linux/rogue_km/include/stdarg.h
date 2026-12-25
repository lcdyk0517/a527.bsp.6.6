/* SPDX-License-Identifier: GPL-2.0 */
/* Linux 6.6 build shim: kernel builds use -nostdinc and no longer add
 * GCC's internal include directory, so map legacy <stdarg.h> to the
 * kernel's builtin-backed header. */
#ifndef __PVR_STDARG_SHIM_H__
#define __PVR_STDARG_SHIM_H__
#include <linux/stdarg.h>
#endif 
