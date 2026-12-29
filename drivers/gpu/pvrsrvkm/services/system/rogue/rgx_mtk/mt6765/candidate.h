/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef C4_MFG_CANDIDATE_H
#define C4_MFG_CANDIDATE_H
#include <linux/of.h>
struct c4_nodes {
	struct device_node *sleep, *infra, *top, *pd;
};

int c4_establish_ownership(void);
int c4_register_provider(struct c4_nodes *n);
#endif
