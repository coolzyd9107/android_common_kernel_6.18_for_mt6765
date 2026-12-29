// SPDX-License-Identifier: GPL-2.0-only
#include <linux/errno.h>
#include "candidate.h"

/* The admitted hardware set is empty. No DT property or module parameter
 * is authority to override this decision. In particular an off snapshot
 * does not prove ownership of CORE0, stable supplies or a usable clock.
 * A real implementation would have to establish and retain all of these
 * guarantees across runtime PM, failure paths and system sleep.
 */
int c4_establish_ownership(void)
{
	return -EOPNOTSUPP;
}
